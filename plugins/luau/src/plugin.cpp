#include <vise.hpp>
#include <vise_story.hpp>
#include <vise/spawn_intercept.hpp>
#include <vise/text_labels.hpp>
#include <vise_luau.h>

#include "directory_watch.hpp"
#include "guarded_read.hpp"
#include "hot_state.hpp"
#include "input_keys.hpp"
#include "input_pad.hpp"
#include "luau_config.hpp"
#include "native_marshal.hpp"
#include "opus_audio.hpp"
#include "package_watch.hpp"
#include "spatial_audio.hpp"
#include "storage.hpp"

#include <vise/mod_package.hpp>

#include <lua.h>
#include <luacode.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <mutex>
#include <pthread.h>
#endif

namespace {

// Caps the bytes a script's VM gets from Script::allocate. Luau serves objects
// up to 1 KiB from its own pages (16 KiB, 32 KiB above 512 bytes), one page per
// size class for GC objects and another for plain blocks, so this counts pages,
// not live data: one page in every class is ~1.4 MiB by itself. 8 MiB leaves
// room for that plus live data and still stops a runaway script quickly. A
// live-byte cap would need Luau's internal count and a page cap besides.
constexpr std::size_t vm_quota = 8 * 1024 * 1024;
// Luau starts a collection when its heap reaches gcgoal % (LUAI_GCGOAL, 200) of
// what the last one left alive, and nothing collects to make room for an
// allocation: a script with a little over a third of its budget alive is refused
// memory while most of its heap is garbage, and then stays stuck (a refused
// allocation does no GC work). So, between ticks, a heap past half the budget
// gets a lower goal (Luau collects sooner), and one near the budget a full
// collection, at most once for each further 1/32 of the budget it grows.
constexpr int gc_goal_default = 200;
constexpr int gc_goal_tight = 140;
constexpr std::size_t gc_tight_at = vm_quota / 2;
constexpr std::size_t gc_loose_at = vm_quota * 3 / 8;
constexpr std::size_t gc_full_at = vm_quota * 7 / 8;
constexpr std::size_t gc_full_step = vm_quota / 32;
constexpr unsigned gc_full_logged = 3;
constexpr unsigned interrupt_limit = 120000;
constexpr const char* budget_exceeded_message = "Luau execution budget exceeded";
constexpr const char* time_library_key = "vise.time.os";
constexpr std::size_t handler_limit = 8;
constexpr std::size_t log_limit = 16;
constexpr std::size_t log_length = 256;
constexpr std::size_t max_native_name_in_error = 128;
constexpr int color_stack_limit = 64;
constexpr int font_stack_limit = 32;
constexpr int clip_stack_limit = 32;
constexpr std::size_t max_event_name_bytes = 128;
constexpr std::size_t max_event_subs_per_script = 64;
constexpr std::size_t max_exports_per_script = 64;
constexpr std::size_t max_export_name_bytes = 128;
constexpr std::size_t max_export_args = 16;
constexpr std::size_t max_export_results = 16;
constexpr std::size_t max_export_call_depth = 8;
constexpr std::size_t max_export_error_bytes = 512;
constexpr std::size_t max_event_emit_depth = 8;
constexpr std::size_t max_init_queued_events = 32;
constexpr std::size_t max_timers_per_script = 64;
constexpr double max_timer_delay_ms = 86400000.0;
constexpr double min_timer_interval_ms = 1.0;
constexpr std::string_view runtime_version = "0.2.0";
constexpr std::string_view runtime_engine = "luau";

std::filesystem::path utf8_path(std::string_view utf8)
{
    std::u8string bytes;
    bytes.reserve(utf8.size());
    for (unsigned char ch : utf8)
        bytes.push_back(static_cast<char8_t>(ch));
    return std::filesystem::path(bytes);
}

#if defined(_WIN32)
// Local copies so mmsystem.h is not included: that header pulls winmm.lib in
// with a pragma, and vise-luau.asi keeps a KERNEL32-only import table.
constexpr DWORD kSndAsync = 0x0001u;
constexpr DWORD kSndNoDefault = 0x0002u;
constexpr DWORD kSndMemory = 0x0004u;
constexpr DWORD kSndFilename = 0x00020000u;
using PlaySoundWFn = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);

PlaySoundWFn play_sound_fn = nullptr;

BOOL WINAPI load_play_sound_once(PINIT_ONCE, PVOID, PVOID*) noexcept
{
    const HMODULE mod = ::LoadLibraryW(L"winmm.dll");
    if (mod != nullptr)
        play_sound_fn = reinterpret_cast<PlaySoundWFn>(::GetProcAddress(mod, "PlaySoundW"));
    return TRUE;
}

PlaySoundWFn play_sound_w() noexcept
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    ::InitOnceExecuteOnce(&once, load_play_sound_once, nullptr, nullptr);
    return play_sound_fn;
}

// PlaySound reads an SND_MEMORY sound while it plays, so a decoded sound has
// to outlive the call that starts it. The sound before it is kept until the
// next one starts: the player thread may still be letting go of it. Neither
// is freed at unload, for the reason winmm.dll stays loaded.
struct DecodedSounds {
    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<std::uint8_t> playing;
    std::vector<std::uint8_t> previous;
};

// Decodes an Ogg Opus file with the system's decoder and plays the result.
bool play_opus_file(PlaySoundWFn play, const std::filesystem::path& file) noexcept
{
    try {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(file, ec);
        if (ec || size == 0u || size > vise::luau::max_opus_file_bytes)
            return false;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        std::ifstream in(file, std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return false;
        std::optional<std::vector<std::uint8_t>> wav = vise::luau::decode_ogg_opus_to_wav(bytes);
        if (!wav)
            return false;

        static DecodedSounds& sounds = *new DecodedSounds;
        ::AcquireSRWLockExclusive(&sounds.lock);
        sounds.previous = std::move(sounds.playing);
        sounds.playing = std::move(*wav);
        const BOOL played = play(reinterpret_cast<LPCWSTR>(sounds.playing.data()), nullptr,
                                 kSndMemory | kSndAsync | kSndNoDefault);
        ::ReleaseSRWLockExclusive(&sounds.lock);
        return played != FALSE;
    } catch (...) {
        return false;
    }
}
#endif

void stop_script_audio() noexcept
{
#if defined(_WIN32)
    // Playback lives in WinMM. Stop it before the script goes away so the wav
    // is not left locked. The module stays loaded: freeing it under SND_ASYNC
    // would race the player thread.
    if (const PlaySoundWFn play = play_sound_w())
        play(nullptr, nullptr, 0u);
#endif
}

constexpr std::string_view runtime_platform() noexcept
{
#if defined(_WIN32)
    return "windows";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

// Lightweight mutex using SRWLOCK on Windows so vise-luau.asi keeps strictly
// KERNEL32.dll-only static imports and avoids DLL unload destructor ordering issues.
class LightweightMutex {
public:
    void lock() noexcept
    {
#ifdef _WIN32
        ::AcquireSRWLockExclusive(&lock_);
        owner_tid_.store(::GetCurrentThreadId(), std::memory_order_release);
#else
        lock_.lock();
        owner_tid_.store(current_tid(), std::memory_order_release);
        has_owner_.store(true, std::memory_order_release);
#endif
    }

    void unlock() noexcept
    {
#ifdef _WIN32
        owner_tid_.store(0u, std::memory_order_release);
        ::ReleaseSRWLockExclusive(&lock_);
#else
        has_owner_.store(false, std::memory_order_release);
        owner_tid_.store(0u, std::memory_order_release);
        lock_.unlock();
#endif
    }

    bool owned_by_current_thread() const noexcept
    {
#ifdef _WIN32
        const DWORD tid = ::GetCurrentThreadId();
        return tid != 0u && owner_tid_.load(std::memory_order_acquire) == tid;
#else
        return has_owner_.load(std::memory_order_acquire) &&
               owner_tid_.load(std::memory_order_acquire) == current_tid();
#endif
    }

private:
#ifdef _WIN32
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<DWORD> owner_tid_{0u};
#else
    static std::uint64_t current_tid() noexcept
    {
        const pthread_t self = ::pthread_self();
        std::uint64_t tid = 0u;
        constexpr std::size_t n = sizeof(self) < sizeof(tid) ? sizeof(self) : sizeof(tid);
        std::memcpy(&tid, &self, n);
        return tid;
    }

    std::mutex lock_;
    std::atomic<bool> has_owner_{false};
    std::atomic<std::uint64_t> owner_tid_{0u};
#endif
};

std::uint64_t current_thread_token() noexcept
{
#ifdef _WIN32
    return static_cast<std::uint64_t>(::GetCurrentThreadId());
#else
    const pthread_t self = ::pthread_self();
    std::uint64_t tid = 0u;
    constexpr std::size_t n = sizeof(self) < sizeof(tid) ? sizeof(self) : sizeof(tid);
    std::memcpy(&tid, &self, n);
    return tid;
#endif
}

std::atomic<std::uint64_t> g_next_spawn_owner_id{1u};

class ScopedLock {
public:
    explicit ScopedLock(LightweightMutex& mutex) noexcept : mutex_(mutex) { mutex_.lock(); }
    ~ScopedLock() noexcept { mutex_.unlock(); }
    ScopedLock(const ScopedLock&) = delete;
    ScopedLock& operator=(const ScopedLock&) = delete;

private:
    LightweightMutex& mutex_;
};

class ReentrantScopedLock {
public:
    explicit ReentrantScopedLock(LightweightMutex& mutex) noexcept
        : mutex_(mutex), acquired_(!mutex.owned_by_current_thread())
    {
        if (acquired_)
            mutex_.lock();
    }
    ~ReentrantScopedLock() noexcept
    {
        if (acquired_)
            mutex_.unlock();
    }
    ReentrantScopedLock(const ReentrantScopedLock&) = delete;
    ReentrantScopedLock& operator=(const ReentrantScopedLock&) = delete;

private:
    LightweightMutex& mutex_;
    bool acquired_;
};

// Case-insensitive ASCII Jenkins One-At-A-Time hash (RAGE engine convention).
uint32_t compute_joaat(std::string_view text) noexcept
{
    uint32_t hash = 0;
    for (char ch : text) {
        auto byte = static_cast<unsigned char>(ch);
        if (byte >= 'A' && byte <= 'Z')
            byte = static_cast<unsigned char>(byte - 'A' + 'a');
        hash += static_cast<uint32_t>(byte);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

// Case-sensitive raw-byte Jenkins One-At-A-Time hash (parEnumData / literal keys).
uint32_t compute_joaat_lit(std::string_view text) noexcept
{
    uint32_t hash = 0;
    for (char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        hash += static_cast<uint32_t>(byte);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

constexpr uint8_t mm3_model_lower(char ch) noexcept
{
    if (ch == '\\')
        return static_cast<uint8_t>('/');
    const auto byte = static_cast<uint8_t>(static_cast<unsigned char>(ch));
    if (byte >= static_cast<uint8_t>('A') && byte <= static_cast<uint8_t>('Z'))
        return static_cast<uint8_t>(byte - static_cast<uint8_t>('A') + static_cast<uint8_t>('a'));
    return byte;
}

constexpr uint64_t mm3_rotl64(uint64_t x, unsigned r) noexcept
{
    return (x << r) | (x >> (64u - r));
}

constexpr uint64_t mm3_fmix64(uint64_t k) noexcept
{
    k ^= k >> 33u;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33u;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33u;
    return k;
}

// Case-insensitive MurmurHash3_x64_128 low 64-bit hash (seed = 0, A-Z -> a-z, '\\' -> '/'),
// matching GTA VI 1.0.2.1 CModelInfo / sdk/include/vise_game.hpp model_hash64().
uint64_t compute_mm3_64(std::string_view text) noexcept
{
    constexpr uint64_t c1 = 0x87c37b91114253d5ULL;
    constexpr uint64_t c2 = 0x4cf5ad432745937fULL;

    const std::size_t len = text.size();
    const std::size_t nblocks = len / 16u;
    uint64_t h1 = 0u;
    uint64_t h2 = 0u;

    for (std::size_t i = 0u; i < nblocks; ++i) {
        uint64_t k1 = 0u;
        uint64_t k2 = 0u;
        const std::size_t base = i * 16u;
        for (std::size_t b = 0u; b < 8u; ++b) {
            k1 |= static_cast<uint64_t>(mm3_model_lower(text[base + b])) << (b * 8u);
            k2 |= static_cast<uint64_t>(mm3_model_lower(text[base + 8u + b])) << (b * 8u);
        }

        k1 *= c1;
        k1 = mm3_rotl64(k1, 31u);
        k1 *= c2;
        h1 ^= k1;

        h1 = mm3_rotl64(h1, 27u);
        h1 += h2;
        h1 = h1 * 5u + 0x52dce729ULL;

        k2 *= c2;
        k2 = mm3_rotl64(k2, 33u);
        k2 *= c1;
        h2 ^= k2;

        h2 = mm3_rotl64(h2, 31u);
        h2 += h1;
        h2 = h2 * 5u + 0x38495ab5ULL;
    }

    const std::size_t tail = nblocks * 16u;
    uint64_t k1 = 0u;
    uint64_t k2 = 0u;

    switch (len & 15u) {
    case 15u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 14u])) << 48u; [[fallthrough]];
    case 14u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 13u])) << 40u; [[fallthrough]];
    case 13u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 12u])) << 32u; [[fallthrough]];
    case 12u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 11u])) << 24u; [[fallthrough]];
    case 11u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 10u])) << 16u; [[fallthrough]];
    case 10u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 9u])) << 8u; [[fallthrough]];
    case 9u:
        k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 8u]));
        k2 *= c2;
        k2 = mm3_rotl64(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
        [[fallthrough]];
    case 8u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 7u])) << 56u; [[fallthrough]];
    case 7u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 6u])) << 48u; [[fallthrough]];
    case 6u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 5u])) << 40u; [[fallthrough]];
    case 5u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 4u])) << 32u; [[fallthrough]];
    case 4u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 3u])) << 24u; [[fallthrough]];
    case 3u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 2u])) << 16u; [[fallthrough]];
    case 2u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 1u])) << 8u; [[fallthrough]];
    case 1u:
        k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 0u]));
        k1 *= c1;
        k1 = mm3_rotl64(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
        break;
    default:
        break;
    }

    h1 ^= static_cast<uint64_t>(len);
    h2 ^= static_cast<uint64_t>(len);

    h1 += h2;
    h2 += h1;

    h1 = mm3_fmix64(h1);
    h2 = mm3_fmix64(h2);

    h1 += h2;
    return h1;
}

using vise::luau::NativeSlotType;
using vise::luau::ParsedSignature;
using vise::luau::format_hex_u64;
using vise::luau::parse_hex_u64;
using vise::luau::parse_i64_string;
using vise::luau::parse_signature;
using vise::luau::parse_u64_string;

std::string_view lua_string_arg(lua_State* vm, int idx)
{
    std::size_t len = 0;
    const char* text = lua_tolstring(vm, idx, &len);
    return text != nullptr ? std::string_view(text, len) : std::string_view{};
}

int resolve_lua_vk_arg(lua_State* vm, int idx)
{
    const int arg_type = lua_type(vm, idx);
    if (arg_type == LUA_TNUMBER) {
        const double vk = lua_tonumber(vm, idx);
        if (!std::isfinite(vk) || vk < 0.0 || vk > 255.0 || std::trunc(vk) != vk)
            return -1;
        return static_cast<int>(vk);
    }
    if (arg_type == LUA_TSTRING) {
        std::size_t len = 0;
        const char* name = lua_tolstring(vm, idx, &len);
        return vise::luau::resolve_virtual_key(std::string_view(name, len));
    }
    luaL_typeerror(vm, idx, "number or string");
}

// A gamepad button or axis name. Unknown names are not an error: the caller answers
// false / 0 for them, the same as an unknown key name.
std::string_view check_lua_pad_name(lua_State* vm, int idx)
{
    if (lua_type(vm, idx) != LUA_TSTRING)
        luaL_typeerror(vm, idx, "string");
    std::size_t len = 0;
    const char* name = lua_tolstring(vm, idx, &len);
    return std::string_view(name, len);
}

bool lua_to_data_value(lua_State* vm, int idx, vise::luau::DataValue& out, std::size_t depth,
                       std::size_t& nodes, std::size_t max_nodes, std::size_t max_string_bytes,
                       const char*& err_msg)
{
    if (depth > vise::luau::max_data_depth) {
        err_msg = "table nesting depth limit exceeded";
        return false;
    }
    if (++nodes > max_nodes) {
        err_msg = "value exceeds node limit";
        return false;
    }

    const int abs_idx = lua_absindex(vm, idx);
    const int type = lua_type(vm, abs_idx);
    switch (type) {
    case LUA_TNIL:
        out = vise::luau::DataValue(nullptr);
        return true;
    case LUA_TBOOLEAN:
        out = vise::luau::DataValue(lua_toboolean(vm, abs_idx) != 0);
        return true;
    case LUA_TNUMBER: {
        const double num = lua_tonumber(vm, abs_idx);
        if (!std::isfinite(num)) {
            err_msg = "numbers must be finite";
            return false;
        }
        out = vise::luau::DataValue(num);
        return true;
    }
    case LUA_TSTRING: {
        std::size_t len = 0;
        const char* text = lua_tolstring(vm, abs_idx, &len);
        if (len > max_string_bytes) {
            err_msg = "string exceeds size limit";
            return false;
        }
        out = vise::luau::DataValue(std::string(text, len));
        return true;
    }
    case LUA_TTABLE: {
        if (!lua_checkstack(vm, 4)) {
            err_msg = "Luau stack overflow";
            return false;
        }

        bool saw_string = false;
        bool saw_int = false;
        std::size_t int_count = 0;
        std::size_t max_int_key = 0;

        lua_pushnil(vm);
        while (lua_next(vm, abs_idx) != 0) {
            const int kt = lua_type(vm, -2);
            if (kt == LUA_TSTRING) {
                saw_string = true;
            } else if (kt == LUA_TNUMBER) {
                const double k = lua_tonumber(vm, -2);
                if (!std::isfinite(k) || std::trunc(k) != k || k < 1.0 ||
                    k > static_cast<double>(max_nodes)) {
                    lua_pop(vm, 2);
                    err_msg = "table keys must be strings or 1..N array indices";
                    return false;
                }
                const auto idx_val = static_cast<std::size_t>(k);
                saw_int = true;
                ++int_count;
                if (idx_val > max_int_key)
                    max_int_key = idx_val;
            } else {
                lua_pop(vm, 2);
                err_msg = "table keys must be strings or 1..N array indices";
                return false;
            }
            if (saw_string && saw_int) {
                lua_pop(vm, 2);
                err_msg = "table cannot mix string and numeric keys";
                return false;
            }
            lua_pop(vm, 1);
        }

        if (!saw_string && !saw_int) {
            out = vise::luau::DataValue(vise::luau::DataObject{});
            return true;
        }

        if (saw_int) {
            if (max_int_key != int_count) {
                err_msg = "array table indices must be contiguous 1..N";
                return false;
            }
            vise::luau::DataArray arr(int_count);
            for (std::size_t i = 0; i < int_count; ++i) {
                lua_rawgeti(vm, abs_idx, static_cast<int>(i + 1u));
                vise::luau::DataValue elem;
                const bool ok = lua_to_data_value(vm, -1, elem, depth + 1u, nodes, max_nodes,
                                                  max_string_bytes, err_msg);
                lua_pop(vm, 1);
                if (!ok)
                    return false;
                arr[i] = std::move(elem);
            }
            out = vise::luau::DataValue(std::move(arr));
            return true;
        }

        vise::luau::DataObject obj;
        lua_pushnil(vm);
        while (lua_next(vm, abs_idx) != 0) {
            std::size_t klen = 0;
            const char* kstr = lua_tolstring(vm, -2, &klen);
            if (klen > vise::luau::max_storage_key_bytes) {
                lua_pop(vm, 2);
                err_msg = "table key exceeds length limit";
                return false;
            }
            std::string key(kstr, klen);
            vise::luau::DataValue val;
            const bool ok = lua_to_data_value(vm, -1, val, depth + 1u, nodes, max_nodes,
                                              max_string_bytes, err_msg);
            lua_pop(vm, 1);
            if (!ok) {
                lua_pop(vm, 1);
                return false;
            }
            obj.insert_or_assign(std::move(key), std::move(val));
        }
        out = vise::luau::DataValue(std::move(obj));
        return true;
    }
    default:
        err_msg = "unsupported value type (expected nil, boolean, number, string, or table)";
        return false;
    }
}

void push_data_value(lua_State* vm, const vise::luau::DataValue& val)
{
    luaL_checkstack(vm, 4, "data value stack");
    if (val.is_null()) {
        lua_pushnil(vm);
    } else if (val.is_bool()) {
        lua_pushboolean(vm, std::get<bool>(val.value) ? 1 : 0);
    } else if (val.is_number()) {
        lua_pushnumber(vm, std::get<double>(val.value));
    } else if (val.is_string()) {
        const auto& str = std::get<std::string>(val.value);
        lua_pushlstring(vm, str.data(), str.size());
    } else if (val.is_array()) {
        const auto& arr = std::get<vise::luau::DataArray>(val.value);
        lua_createtable(vm, static_cast<int>(arr.size()), 0);
        for (std::size_t i = 0; i < arr.size(); ++i) {
            push_data_value(vm, arr[i]);
            lua_rawseti(vm, -2, static_cast<int>(i + 1u));
        }
    } else if (val.is_object()) {
        const auto& obj = std::get<vise::luau::DataObject>(val.value);
        lua_createtable(vm, 0, static_cast<int>(obj.size()));
        for (const auto& [k, v] : obj) {
            lua_pushlstring(vm, k.data(), k.size());
            push_data_value(vm, v);
            lua_rawset(vm, -3);
        }
    } else {
        lua_pushnil(vm);
    }
}

void open_library(lua_State* vm, const char* name, lua_CFunction loader)
{
    lua_pushcfunction(vm, loader, name);
    lua_pushstring(vm, name);
    lua_call(vm, 1, 0);
}

// vise.time.* call the matching function of Luau's os library (kept in the registry), passing
// every argument and returning every result.
int call_time_library(lua_State* vm, const char* name)
{
    const int args = lua_gettop(vm);
    lua_getfield(vm, LUA_REGISTRYINDEX, time_library_key);
    lua_getfield(vm, -1, name);
    lua_remove(vm, -2);
    lua_insert(vm, 1);
    lua_call(vm, args, LUA_MULTRET);
    return lua_gettop(vm);
}

// Luau's os library casts these numbers to int or time_t without checking them, which is
// undefined behaviour for NaN, infinities and values out of range: refuse those first.
constexpr double max_time_seconds = 1e15;    // ~31 million years either side of 1970
// Luau's os.time works the date out in int arithmetic (365 * year, months folded into the
// year); fields within 10^6 keep that well inside int.
constexpr double max_date_field = 1e6;

void check_time_arg(lua_State* vm, int idx)
{
    if (lua_isnoneornil(vm, idx))
        return;
    const double value = luaL_checknumber(vm, idx);
    if (!std::isfinite(value) || std::fabs(value) > max_time_seconds)
        luaL_argerror(vm, idx, "time out of range");
}

int time_now(lua_State* vm)
{
    if (lua_istable(vm, 1)) {
        for (const char* field : {"year", "month", "day", "hour", "min", "sec"}) {
            lua_rawgetfield(vm, 1, field);
            if (lua_isnumber(vm, -1)) {
                const double value = lua_tonumber(vm, -1);
                if (!std::isfinite(value) || std::fabs(value) > max_date_field)
                    luaL_errorL(vm, "field '%s' is out of range in date table", field);
            }
            lua_pop(vm, 1);
        }
    }
    const int results = call_time_library(vm, "time");
    // Luau reads the fields as UTC and answers nil for a date before 1970, on every system;
    // say so instead of handing back a nil the types do not allow.
    if (results > 0 && lua_isnil(vm, -1))
        luaL_errorL(vm, "vise.time.now: dates before 1970 cannot be turned into a time");
    return results;
}

int time_date(lua_State* vm)
{
    check_time_arg(vm, 2);
    const int results = call_time_library(vm, "date");
    if (results > 0 && lua_isnil(vm, -1))
        luaL_errorL(vm, "vise.time.date: this time cannot be shown as a date on this system");
    return results;
}

int time_clock(lua_State* vm)
{
    return call_time_library(vm, "clock");
}

int time_diff(lua_State* vm)
{
    check_time_arg(vm, 1);
    check_time_arg(vm, 2);
    // Luau's os.difftime cuts both times to whole seconds first; subtract them as given.
    lua_pushnumber(vm, luaL_checknumber(vm, 1) - luaL_optnumber(vm, 2, 0.0));
    return 1;
}

// Calling a nil `print` only says "attempt to call a nil value"; name the replacement instead.
int removed_print(lua_State* vm)
{
    luaL_errorL(vm, "print is not available in VISE Luau; use vise.log(message)");
}

float check_finite_float(lua_State* vm, int idx, const char* err_msg)
{
    const double val = luaL_checknumber(vm, idx);
    const float f = static_cast<float>(val);
    if (!std::isfinite(val) || !std::isfinite(f))
        luaL_argerror(vm, idx, err_msg);
    return f;
}

float opt_finite_float(lua_State* vm, int idx, float fallback, const char* err_msg)
{
    if (lua_isnoneornil(vm, idx))
        return fallback;
    return check_finite_float(vm, idx, err_msg);
}

uint32_t parse_ui_color_target(lua_State* vm, int idx)
{
    const int arg_type = lua_type(vm, idx);
    if (arg_type == LUA_TNUMBER) {
        const double num = lua_tonumber(vm, idx);
        if (!std::isfinite(num) || std::trunc(num) != num || num < 0.0 ||
            num > static_cast<double>(VISE_LUAU_UI_COLOR_TITLE_BG)) {
            luaL_argerror(vm, idx, "UI color target id must be 0..5");
        }
        return static_cast<uint32_t>(num);
    }
    if (arg_type == LUA_TSTRING) {
        std::size_t len = 0;
        const char* name = lua_tolstring(vm, idx, &len);
        const std::string_view key(name, len);
        if (key == "window_bg")
            return VISE_LUAU_UI_COLOR_WINDOW_BG;
        if (key == "text")
            return VISE_LUAU_UI_COLOR_TEXT;
        if (key == "button")
            return VISE_LUAU_UI_COLOR_BUTTON;
        if (key == "button_hover")
            return VISE_LUAU_UI_COLOR_BUTTON_HOVER;
        if (key == "border")
            return VISE_LUAU_UI_COLOR_BORDER;
        if (key == "title_bg")
            return VISE_LUAU_UI_COLOR_TITLE_BG;
        luaL_argerror(vm, idx, "unknown UI color target");
    }
    luaL_typeerror(vm, idx, "number or string");
}

float read_opt_table_float(lua_State* vm, int table_idx, const char* field, float fallback)
{
    lua_getfield(vm, table_idx, field);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return fallback;
    }
    if (!lua_isnumber(vm, -1)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "window option '%s' must be a finite number", field);
    }
    const double val = lua_tonumber(vm, -1);
    lua_pop(vm, 1);
    const float f = static_cast<float>(val);
    if (!std::isfinite(val) || !std::isfinite(f))
        luaL_errorL(vm, "window option '%s' must be a finite number", field);
    return f;
}

bool read_opt_table_bool(lua_State* vm, int table_idx, const char* field)
{
    lua_getfield(vm, table_idx, field);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return false;
    }
    if (!lua_isboolean(vm, -1)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "window option '%s' must be a boolean", field);
    }
    const bool result = lua_toboolean(vm, -1) != 0;
    lua_pop(vm, 1);
    return result;
}

bool read_color_channel(lua_State* vm, int table_idx, const char* key, int index,
                        bool optional, float fallback, float& out)
{
    lua_getfield(vm, table_idx, key);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        lua_rawgeti(vm, table_idx, index);
    }
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        if (optional) {
            out = fallback;
            return true;
        }
        return false;
    }
    if (!lua_isnumber(vm, -1)) {
        lua_pop(vm, 1);
        return false;
    }
    const double val = lua_tonumber(vm, -1);
    lua_pop(vm, 1);
    const float f = static_cast<float>(val);
    if (!std::isfinite(val) || !std::isfinite(f))
        return false;
    out = f;
    return true;
}

bool read_opt_bg_color(lua_State* vm, int table_idx, std::array<float, 4>& rgba)
{
    lua_getfield(vm, table_idx, "bg");
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return false;
    }
    if (!lua_istable(vm, -1)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "window option 'bg' must be a {r, g, b, a} table");
    }
    const int bg_idx = lua_gettop(vm);
    const bool ok = read_color_channel(vm, bg_idx, "r", 1, false, 0.0f, rgba[0]) &&
                    read_color_channel(vm, bg_idx, "g", 2, false, 0.0f, rgba[1]) &&
                    read_color_channel(vm, bg_idx, "b", 3, false, 0.0f, rgba[2]) &&
                    read_color_channel(vm, bg_idx, "a", 4, true, 1.0f, rgba[3]);
    lua_pop(vm, 1);
    if (!ok)
        luaL_errorL(vm, "window option 'bg' requires finite numeric r, g, b[, a]");
    return true;
}

struct FreeDeleter {
    void operator()(char* ptr) const noexcept
    {
        std::free(ptr);
    }
};

struct LuaStateDeleter {
    void operator()(lua_State* vm) const noexcept
    {
        lua_close(vm);
    }
};

class Script;
struct Runtime;

class EventBus {
public:
    struct Subscription {
        uint64_t token = 0;
        std::string name;
        Script* owner = nullptr;
        int fn_ref = LUA_NOREF;
        bool active = false;
    };

    std::size_t emit_depth() const noexcept { return emit_depth_; }

    std::size_t active_listener_count() const noexcept
    {
        std::size_t count = 0;
        for (const auto& sub : subs_) {
            if (sub.active)
                ++count;
        }
        return count;
    }

    bool has_active_listener(std::string_view name) const noexcept
    {
        for (const auto& sub : subs_) {
            if (sub.active && sub.name == name)
                return true;
        }
        return false;
    }

    uint64_t subscribe(Script* owner, std::string name, int fn_ref, bool active)
    {
        std::size_t owned = 0;
        for (const auto& sub : subs_) {
            if (sub.owner == owner)
                ++owned;
        }
        if (owned >= max_event_subs_per_script)
            return 0u;
        const uint64_t token = ++next_token_;
        subs_.push_back({token, std::move(name), owner, fn_ref, active});
        return token;
    }

    bool unsubscribe(Script* owner, uint64_t token, lua_State* vm) noexcept
    {
        for (auto it = subs_.begin(); it != subs_.end(); ++it) {
            if (it->token == token && it->owner == owner) {
                const int ref = it->fn_ref;
                subs_.erase(it);
                if (vm && ref != LUA_NOREF)
                    lua_unref(vm, ref);
                return true;
            }
        }
        return false;
    }

    void activate_owner(Script* owner) noexcept
    {
        for (auto& sub : subs_) {
            if (sub.owner == owner)
                sub.active = true;
        }
        // The previous version of the file has unloaded by now; drop any entry it left.
        std::vector<std::string> mine;
        for (const auto& ex : exports_) {
            if (ex.owner == owner)
                mine.push_back(ex.name);
        }
        std::erase_if(exports_, [&](const Export& other) {
            return other.owner != owner &&
                   std::find(mine.begin(), mine.end(), other.name) != mine.end();
        });
        for (auto& ex : exports_) {
            if (ex.owner == owner)
                ex.active = true;
        }
    }

    void unsubscribe_owner(Script* owner) noexcept
    {
        std::erase_if(subs_, [owner](const Subscription& sub) { return sub.owner == owner; });
        std::erase_if(exports_, [owner](const Export& ex) { return ex.owner == owner; });
    }

    // vise.exports: functions a script offers to the others, by name.
    struct Export {
        std::string name;
        Script* owner = nullptr;
        // The file's name: a new version of the same file may provide a name its running
        // version holds, and takes it over when it activates.
        std::string owner_name;
        int fn_ref = LUA_NOREF;
        bool active = false;
    };

    enum class ProvideResult { ok, taken, limit };

    // `replaced_ref` is the owner's previous function for the name, for the caller to unref.
    ProvideResult provide(Script* owner, std::string_view owner_name, std::string name, int fn_ref,
                          bool active, int& replaced_ref, std::string& taken_by)
    {
        replaced_ref = LUA_NOREF;
        std::size_t owned = 0;
        for (auto& ex : exports_) {
            if (ex.owner == owner) {
                if (ex.name == name) {
                    replaced_ref = std::exchange(ex.fn_ref, fn_ref);
                    return ProvideResult::ok;
                }
                ++owned;
            } else if (ex.name == name && ex.owner_name != owner_name) {
                taken_by = ex.owner_name;
                return ProvideResult::taken;
            }
        }
        if (owned >= max_exports_per_script)
            return ProvideResult::limit;
        exports_.push_back({std::move(name), owner, std::string(owner_name), fn_ref, active});
        return ProvideResult::ok;
    }

    // Returns the revoked function's ref (LUA_NOREF when the owner did not provide `name`).
    int revoke(Script* owner, std::string_view name) noexcept
    {
        for (auto it = exports_.begin(); it != exports_.end(); ++it) {
            if (it->owner == owner && it->name == name) {
                const int ref = it->fn_ref;
                exports_.erase(it);
                return ref;
            }
        }
        return LUA_NOREF;
    }

    // A version that is still loading calls its own new entries; everyone else the active ones.
    const Export* find_export(std::string_view name, const Script* caller) const noexcept
    {
        for (const auto& ex : exports_) {
            if (ex.name == name && ex.owner == caller && !ex.active)
                return &ex;
        }
        for (const auto& ex : exports_) {
            if (ex.name == name && ex.active)
                return &ex;
        }
        return nullptr;
    }

    std::vector<std::string> export_names() const
    {
        std::vector<std::string> names;
        for (const auto& ex : exports_) {
            if (ex.active)
                names.push_back(ex.name);
        }
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        return names;
    }

    std::size_t& export_call_depth() noexcept { return export_call_depth_; }

    std::size_t emit(Script* emitter, std::string_view name, const vise::luau::DataValue& payload,
                     bool allow_natives, bool self_only, bool peers_only);

private:
    uint64_t next_token_ = 0;
    std::size_t emit_depth_ = 0;
    std::vector<Subscription> subs_;
    std::vector<Export> exports_;
    std::size_t export_call_depth_ = 0;
};

// Fingerprint the bytes actually compiled, including equal-size edits on filesystems
// with coarse timestamps. A missing or unreadable dependency can later become usable.
using vise::luau::ModuleVersion;
using vise::luau::ModuleVersions;
using vise::luau::flat_shadow_key;
constexpr std::size_t max_watched_modules_per_script = 64;
// The game's picture dictionary rejects names over this many bytes (game_ui text_max).
constexpr std::size_t max_picture_name_bytes = 255u;

// Module names are compared as file identities: case-insensitive only where the
// filesystem is (Windows), exact on case-sensitive filesystems.
bool same_module_identity(std::string_view lhs, std::string_view rhs) noexcept
{
#ifdef _WIN32
    if (lhs.size() != rhs.size())
        return false;
    for (std::size_t i = 0u; i < lhs.size(); ++i) {
        auto fold = [](char ch) {
            return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
        };
        if (fold(lhs[i]) != fold(rhs[i]))
            return false;
    }
    return true;
#else
    return lhs == rhs;
#endif
}

const char* read_module_file(const std::filesystem::path& path, std::size_t limit,
                             std::string& source)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return "require() could not open module";
    source.clear();
    char block[8192];
    do {
        file.read(block, sizeof(block));
        if (file.bad() || (file.fail() && !file.eof()))
            return "require() failed to read module";
        const auto count = static_cast<std::size_t>(file.gcount());
        if (count > limit - source.size())
            return "require() module exceeds source size limit";
        source.append(block, count);
    } while (!file.eof());
    return nullptr;
}

const char* read_module(const std::filesystem::path& directory, std::string_view name,
                        std::size_t limit, std::string& source, std::string* file_key = nullptr)
{
    const auto path = vise::luau::resolve_module_path(directory, name);
    if (!path)
        return "require() rejected invalid or missing module";
    // One key per file: on Windows "Counter" and "counter" find the same file, and
    // canonical() spells it as it is on disk, so both names share one module.
    if (file_key != nullptr) {
        std::error_code canonical_ec;
        const auto canonical = std::filesystem::canonical(*path, canonical_ec);
        const auto key_utf8 = (canonical_ec ? *path : canonical).generic_u8string();
        file_key->assign(key_utf8.begin(), key_utf8.end());
    }
    return read_module_file(*path, limit, source);
}

// All VMs in a runtime share one mailbox. A script replaces only its own
// pages. Use the chunk name so a successful reload inherits the owner's slot.
class MenuRegistry {
    using Pages = vise::luau::DataArray;
    std::map<std::string, Pages> owners_;
    std::map<std::string, std::string> page_owners_;

public:
    bool accepts(const std::string& owner, std::string_view command) const
    {
        using namespace vise::luau;
        DataValue root;
        if (!parse_json(command, root, max_menu_bridge_bytes) || !root.is_object())
            return false;
        const auto& fields = std::get<DataObject>(root.value);
        const auto id = fields.find("menu_id");
        if (id == fields.end() || !id->second.is_string())
            return false;
        const auto match = page_owners_.find(std::get<std::string>(id->second.value));
        return match != page_owners_.end() && match->second == owner;
    }

    bool update(const std::string& owner, const Pages& pages, bool preview)
    {
        using namespace vise::luau;
        auto next = owners_;
        if (pages.empty())
            next.erase(owner);
        else
            next[owner] = pages;

        DataArray combined;
        std::map<std::string, std::string> ids;
        for (const auto& entry : next) {
            for (const auto& page : entry.second) {
                if (!page.is_object() || combined.size() >= 64u)
                    return false;
                const auto& fields = std::get<DataObject>(page.value);
                const auto it = fields.find("id");
                if (it == fields.end() || !it->second.is_string())
                    return false;
                const auto& raw = std::get<std::string>(it->second.value);
                // Match vise-menu's ID filtering before checking ownership.
                std::string id;
                for (char c : raw) {
                    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
                        id.push_back(c);
                    if (id.size() == 64u)
                        break;
                }
                if (id.empty() || !ids.emplace(id, entry.first).second)
                    return false;
                combined.push_back(page);
            }
        }
        DataObject root;
        root.emplace("menus", std::move(combined));
        std::string json;
        if (!serialize_json(DataValue(std::move(root)), json, max_menu_bridge_bytes))
            return false;
        if (preview) {
            DataValue checked;
            return parse_json(json, checked, max_menu_bridge_bytes);
        }
        if (!write_menu_bridge_json(json))
            return false;
        owners_.swap(next);
        page_owners_.swap(ids);
        return true;
    }

    void release(const std::string& owner, vise::Host host) noexcept
    {
        if (!owners_.contains(owner))
            return;
        try {
            if (update(owner, {}, false))
                return;
        } catch (...) {
        }
        owners_.erase(owner);
        std::erase_if(page_owners_, [&](const auto& entry) { return entry.second == owner; });
        host.log(VISE_LOG_WARN, "Could not remove unloaded script pages from custom_menu.json");
    }
};

class Script {
public:
    struct PerfStats {
        uint64_t ticks = 0;
        double last_ms = 0.0;
        double avg_ms = 0.0;
        double max_ms = 0.0;
        double total_ms = 0.0;
        double memory_kb = 0.0;
        std::size_t handlers = 0;
        std::size_t timers = 0;
    };

    ModuleVersions dependencies;

    Script(vise::Host host, Runtime* runtime_owner, MenuRegistry& menus,
           const std::optional<vise_luau_ui_bridge_v1>* ui_bridge_slot,
           EventBus* event_bus, vise::luau::ScriptStorage* shared_storage,
           std::optional<std::filesystem::path> owned_storage_path,
           bool storage_path_rejected = false,
           std::size_t max_storage_bytes = vise::luau::default_max_storage_bytes,
           bool enable_require = false,
           std::optional<vise::luau::PackageInfo> package = std::nullopt)
        : host_(host), runtime_(runtime_owner), menus_(menus), ui_bridge_slot_(ui_bridge_slot),
          event_bus_(event_bus), storage_path_rejected_(storage_path_rejected),
          enable_require_(enable_require), package_(std::move(package)),
          vm_(lua_newstate(allocate, this))
    {
        menu_handlers_.fill(LUA_NOREF);
        hud_handlers_.fill(LUA_NOREF);
        unload_handlers_.fill(LUA_NOREF);
        spawn_owner_id_ = g_next_spawn_owner_id.fetch_add(1u, std::memory_order_relaxed);
        if (shared_storage) {
            storage_ = shared_storage;
        } else if (owned_storage_path) {
            owned_storage_.emplace(std::move(*owned_storage_path), max_storage_bytes);
            storage_ = &*owned_storage_;
        } else {
            owned_storage_.emplace(std::filesystem::path{}, max_storage_bytes);
            storage_ = &*owned_storage_;
        }
    }

    ~Script() noexcept
    {
        // Failed initializers never enter unload().
        release_texture_sets();
        release_gameui_entries();
        release_spawn_entries();
        release_owned_canvases();
        // Sounds started while loading, by a script whose load then failed.
        vise::luau::spatial_stop_all(this);
        if (event_bus_)
            event_bus_->unsubscribe_owner(this);
    }

    Script(const Script&) = delete;
    Script& operator=(const Script&) = delete;

    // Why a running script is being released. `reload` and `removed` happen on the script
    // tick; `shutdown` does not, so natives stay unavailable there.
    enum class UnloadReason { reload, removed, shutdown };

    bool load(const std::string& source, const char* chunk = "=offline Luau");
    void activate();
    void tick(double dt);
    void report_dropped_logs() noexcept;
    void unload(UnloadReason reason);
    // On a reload: calls this version's vise.hot.keep function and copies what it returns.
    // Null when it has none, or the copy failed (which is logged).
    std::unique_ptr<vise::luau::HotState> capture_hot_state();
    // What vise.hot.take() returns while the next version initializes.
    void set_hot_state(std::unique_ptr<vise::luau::HotState> state) noexcept
    {
        hot_incoming_ = std::move(state);
    }
    void release_owned_canvases() noexcept;
    void release_gameui_entries() noexcept;
    void release_spawn_entries() noexcept;
    void detach_spawn() noexcept { release_spawn_entries(); }
    vise_status_t release_radio_station(uint32_t id, bool discard) noexcept;
    void release_texture_sets() noexcept;
    void detach_gameui() noexcept
    {
        release_gameui_entries();
        release_texture_sets();
        for (const auto& row : gameui_setting_rows_) {
            if (row.callback != LUA_NOREF)
                lua_unref(vm_.get(), row.callback);
        }
        gameui_setting_rows_.clear();
        gameui_text_keys_.clear();
        release_gameui_map_styles();
        release_gameui_map_sprites();
        release_gameui_map_rows();
        gameui_map_rows_.clear();
    }
    // For a new version that failed to start, before it is destroyed.
    void discard_gameui_map_styles(const Script* running) noexcept;
    void discard_gameui_map_sprites(const Script* running) noexcept;
    void release_gameui_map_rows(const Script* restore = nullptr) noexcept;
    void inherit_gameui_map_rows(Script& retiring) noexcept;
    void dispatch_ui(bool overlay_open, const vise_luau_ui_bridge_v1& bridge);
    void invoke_event_listener(int fn_ref, const vise::luau::DataValue& payload,
                               bool allow_natives, bool same_script);
    // Runs one of this script's vise.exports functions for another script (or itself).
    bool invoke_export(int fn_ref, const std::vector<vise::luau::DataValue>& args,
                       std::vector<vise::luau::DataValue>& results, std::string& error,
                       bool allow_natives, bool same_script);
    void publish_init_logs() const noexcept;
    bool is_loading() const noexcept { return loading_; }
    const Runtime* owner_runtime() const noexcept { return runtime_; }
    const vise::luau::PackageInfo* package() const noexcept
    {
        return package_ ? &*package_ : nullptr;
    }
    // "@/<relative>" inside a package script -> the real file inside the package.
    // Returns nothing for flat scripts, non-package paths, and escapes.
    std::optional<std::filesystem::path> package_asset(std::string_view path) const
    {
        if (!package_ || !path.starts_with("@/"))
            return std::nullopt;
        return vise::luau::resolve_package_asset(*package_, path.substr(2u));
    }
    std::string_view display_name() const noexcept
    {
        if (!chunk_.empty() && chunk_.front() == '@')
            return std::string_view(chunk_).substr(1);
        return chunk_;
    }
    PerfStats perf_stats() const noexcept
    {
        PerfStats out{};
        out.ticks = perf_ticks_;
        out.last_ms = perf_last_ms_;
        out.avg_ms = perf_ticks_ > 0 ? (perf_total_ms_ / static_cast<double>(perf_ticks_)) : 0.0;
        out.max_ms = perf_max_ms_;
        out.total_ms = perf_total_ms_;
        out.memory_kb = static_cast<double>(used_) / 1024.0;
        out.handlers = handler_count_;
        out.timers = active_timer_count();
        return out;
    }
    void reset_perf_stats() noexcept
    {
        perf_ticks_ = 0;
        perf_last_ms_ = 0.0;
        perf_max_ms_ = 0.0;
        perf_total_ms_ = 0.0;
    }
    std::size_t storage_key_count() const noexcept { return storage_ ? storage_->size() : 0u; }
    std::size_t active_timer_count() const noexcept
    {
        std::size_t count = 0;
        for (const auto& timer : timers_) {
            if (!timer.cancelled && timer.fn_ref != LUA_NOREF)
                ++count;
        }
        return count;
    }
    const std::filesystem::path* storage_path() const noexcept
    {
        // The temporary initialization store has no file path.
        return owned_storage_ ? &owned_storage_->file_path() : nullptr;
    }

private:
    struct Handler {
        int function = LUA_NOREF;
        int thread_ref = LUA_NOREF;
        lua_State* thread = nullptr;
        double remaining = 0;
    };

    struct LogLine {
        std::array<char, log_length> text{};
        std::size_t length = 0;
    };

    struct QueuedEvent {
        std::string name;
        vise::luau::DataValue payload;
    };

    struct EventCallContext {
        int fn_ref = LUA_NOREF;
        const vise::luau::DataValue* payload = nullptr;
    };

    struct ExportCallContext {
        int fn_ref = LUA_NOREF;
        const std::vector<vise::luau::DataValue>* args = nullptr;
        std::vector<vise::luau::DataValue>* results = nullptr;
        std::string error;
    };

    struct UnloadCallContext {
        int fn_ref = LUA_NOREF;
        std::string_view reason;
    };

    struct Timer {
        uint64_t id = 0;
        int fn_ref = LUA_NOREF;
        double remaining_ms = 0.0;
        double interval_ms = 0.0;
        bool repeating = false;
        bool cancelled = false;
    };

    static Script& script(lua_State* vm)
    {
        return *static_cast<Script*>(lua_callbacks(vm)->userdata);
    }

    static void* allocate(void* userdata, void* block, std::size_t old_size,
                          std::size_t new_size) noexcept;
    static void interrupt(lua_State*, int gc);
    static int install_api(lua_State*);
    static int require_module(lua_State*);
    static int log(lua_State*);
    static int register_tick(lua_State*);
    static int register_unload(lua_State*);
    static int hot_keep(lua_State*);
    static int hot_take(lua_State*);
    static int call_hot_keep_trampoline(lua_State*);
    static int wait(lua_State*);
    static int joaat(lua_State*);
    static int joaat_lit(lua_State*);
    static int mm3_64(lua_State*);
    static int version(lua_State*);
    static int platform(lua_State*);
    static int stats(lua_State*);
    static int perf_stats(lua_State*);
    static int perf_reset(lua_State*);
    static int perf_now_ms(lua_State*);
    static int native_available(lua_State*);
    static int native_resolve(lua_State*);
    static int native_handle_valid(lua_State*);
    static int native_call(lua_State*);
    static int story_run_flow(lua_State*);
    static int story_is_mission_active(lua_State*);
    static int story_list_missions(lua_State*);
    static int story_flow_status(lua_State*);
    static int native_interface_call(lua_State*);
    static int memory_read(lua_State*);
    static int memory_read_string(lua_State*);
    static int input_is_key_down(lua_State*);
    static int input_is_down(lua_State*);
    static int input_just_pressed(lua_State*);
    static int input_pad_connected(lua_State*);
    static int input_pad_is_down(lua_State*);
    static int input_pad_just_pressed(lua_State*);
    static int input_pad_axis(lua_State*);
    static int input_pad_type(lua_State*);
    static int input_pad_name(lua_State*);
    static int input_pad_backend(lua_State*);
    static int events_on(lua_State*);
    static int events_off(lua_State*);
    static int events_emit(lua_State*);
    static int exports_provide(lua_State*);
    static int exports_revoke(lua_State*);
    static int exports_has(lua_State*);
    static int exports_call(lua_State*);
    static int exports_list(lua_State*);
    static int call_export_trampoline(lua_State*);
    void forward_event_to_host(std::string_view name,
                               const vise::luau::DataValue& payload) const noexcept;
    static int timer_after(lua_State*);
    static int timer_every(lua_State*);
    static int timer_cancel(lua_State*);
    static int timer_clear(lua_State*);
    static int storage_get(lua_State*);
    static int storage_set(lua_State*);
    static int storage_remove(lua_State*);
    static int storage_clear(lua_State*);
    static int storage_keys(lua_State*);
    static int menu_sync(lua_State*);
    static int menu_poll_cmd(lua_State*);
    static int ui_available(lua_State*);
    static int ui_on_menu(lua_State*);
    static int ui_on_hud(lua_State*);
    static int ui_window(lua_State*);
    static int ui_text(lua_State*);
    static int ui_button(lua_State*);
    static int ui_checkbox(lua_State*);
    static int ui_slider_float(lua_State*);
    static int ui_slider_int(lua_State*);
    static int ui_separator(lua_State*);
    static int ui_same_line(lua_State*);
    static int ui_push_color(lua_State*);
    static int ui_pop_color(lua_State*);
    static int ui_draw_rect(lua_State*);
    static int ui_draw_text(lua_State*);
    static int ui_draw_line(lua_State*);
    static int ui_draw_image(lua_State*);
    static int ui_load_font(lua_State*);
    static int ui_push_font(lua_State*);
    static int ui_pop_font(lua_State*);
    static int ui_measure_text(lua_State*);
    static int ui_canvas_create(lua_State*);
    static int ui_canvas_update(lua_State*);
    static int ui_canvas_draw(lua_State*);
    static int ui_canvas_destroy(lua_State*);
    static int ui_viewport_size(lua_State*);
    static int ui_push_clip_rect(lua_State*);
    static int ui_pop_clip_rect(lua_State*);
    static int ui_draw_rect_outline(lua_State*);
    static int gameui_available(lua_State*);
    static int gameui_generation(lua_State*);
    static int gameui_status(lua_State*);
    static int gameui_notice(lua_State*);
    static int gameui_cancel(lua_State*);
    static int gameui_hud(lua_State*);
    static int gameui_hud_poll(lua_State*);
    static int gameui_prompt(lua_State*);
    static int gameui_prompt_pressed(lua_State*);
    static int gameui_prompt_hide(lua_State*);
    static int gameui_group(lua_State*);
    static int gameui_group_poll(lua_State*);
    static int gameui_group_close(lua_State*);
    static int gameui_page(lua_State*);
    static int gameui_page_close(lua_State*);
    static int gameui_page_update(lua_State*);
    static int gameui_page_poll(lua_State*);
    static int gameui_mission_flag(lua_State*);
    static int gameui_save_get(lua_State*);
    static int gameui_save_set(lua_State*);
    static int gameui_phone_app_add(lua_State*);
    static int gameui_phone_app_remove(lua_State*);
    static int gameui_phone_app_poll(lua_State*);
    static int gameui_phone_app_lock(lua_State*);
    static int gameui_phone_label_watch(lua_State*);
    static int gameui_phone_label_show(lua_State*);
    static int gameui_phone_label_rows(lua_State*);
    static int gameui_phone_contact_add(lua_State*);
    static int gameui_phone_contact_remove(lua_State*);
    static int gameui_phone_contact_poll(lua_State*);
    static int gameui_phone_reminder_add(lua_State*);
    static int gameui_phone_message_send(lua_State*);
    static int gameui_phone_feed_post(lua_State*);
    static int gameui_phone_wallpaper_set(lua_State*);
    static int gameui_phone_picture_set(lua_State*);
    static int gameui_phone_is_open(lua_State*);
    static int gameui_phone_screen_rect(lua_State*);
    static int gameui_phone_set_screen_rect(lua_State*);
    static int gameui_phone_call_show(lua_State*);
    static int gameui_phone_call_update(lua_State*);
    static int gameui_phone_call_end(lua_State*);
    static int gameui_phone_call_state(lua_State*);
    static int gameui_pause_row_add(lua_State*);
    static int gameui_pause_row_remove(lua_State*);
    static int gameui_settings_section_add(lua_State*);
    static int gameui_settings_section_remove(lua_State*);
    static int gameui_settings_row_add(lua_State*);
    static int gameui_settings_row_remove(lua_State*);
    static int gameui_radio_station_add(lua_State*);
    static int gameui_radio_station_remove(lua_State*);
    static int gameui_radio_tile_set(lua_State*);
    static int gameui_picture_load(lua_State*);
    static int gameui_picture_release(lua_State*);
    static int gameui_picture_bind(lua_State*);
    static int gameui_game_atlas(lua_State*);
    static int gameui_texture_set(lua_State*);
    static int gameui_texture_set_release(lua_State*);
    static int gameui_text_key(lua_State*);
    static int gameui_text_key_release(lua_State*);
    static int gameui_map_style_add(lua_State*);
    static int gameui_map_style_remove(lua_State*);
    static int gameui_map_sprite_add(lua_State*);
    static int gameui_map_sprite_remove(lua_State*);
    static int gameui_map_row_add(lua_State*);
    static int gameui_map_row_remove(lua_State*);
    static int spawn_available(lua_State*);
    static int spawn_is_enabled(lua_State*);
    static int spawn_set_enabled(lua_State*);
    static int spawn_stats(lua_State*);
    static int spawn_add_rule(lua_State*);
    static int spawn_on_ped(lua_State*);
    static int spawn_on_vehicle(lua_State*);
    static int spawn_on_spawn(lua_State*);
    static int spawn_remove(lua_State*);
    static int spawn_clear(lua_State*);
    static int spawn_register_callback_impl(lua_State* vm, uint32_t kind_mask, int fn_idx,
                                            int prio_idx);
    static int32_t VISE_CALL spawn_filter_trampoline(void* user,
                                                     vise_spawn_request_v1* request) noexcept;
    static int call_spawn_filter_trampoline(lua_State*);
    int32_t invoke_spawn_filter(int fn_ref, vise_spawn_request_v1& request) noexcept;
    static const vise_spawn_intercept_api_v1* spawn_bridge(lua_State* vm);
    static int audio_play(lua_State*);
    static int audio_play_at(lua_State*);
    static int audio_move(lua_State*);
    static int audio_stop(lua_State*);
    static int audio_playing(lua_State*);
    static int audio_listener(lua_State*);
    static std::optional<std::filesystem::path> audio_file(lua_State* vm, const char* api);
    static int prepare_thread(lua_State*);
    static int call_event_trampoline(lua_State*);
    static int call_unload_trampoline(lua_State*);
    const vise_luau_ui_bridge_v1& require_ui_bridge(lua_State* vm, const char* fn_name) const;
    const vise_luau_ui_bridge_v1* bound_ui_bridge() const noexcept;
    static const vise_gameui_api_v1* gameui_bridge(lua_State* vm);
    const vise_gameui_api_v1* bound_gameui() const noexcept;
    void release_gameui_map_styles() noexcept;
    void release_gameui_map_sprites() noexcept;
    void step(Handler& handler, double dt);
    void tick_timers(double elapsed_ms);
    bool invoke_timer_callback(int fn_ref);
    int schedule_timer(lua_State* vm, double delay_ms, double interval_ms, bool repeating);
    void compact_timers() noexcept;
    void run_ui_handler(int& handler_ref, const vise_luau_ui_bridge_v1& bridge);
    void release_thread(Handler& handler);
    // Logs a failure; true when it also logged where an over-budget callback was.
    bool report(lua_State* vm, std::string_view phase);
    void log_trace(std::string_view trace);
    void reset_execution() noexcept;
    void keep_heap_room() noexcept;
    void pump_gameui_settings();

    vise::Host host_;
    Runtime* runtime_ = nullptr;
    MenuRegistry& menus_;
    std::optional<vise::luau::DataArray> pending_pages_;
    bool menu_publisher_ = false;
    const std::optional<vise_luau_ui_bridge_v1>* ui_bridge_slot_ = nullptr;
    const vise_luau_ui_bridge_v1* ui_bridge_active_ = nullptr;
    EventBus* event_bus_ = nullptr;
    std::optional<vise::luau::ScriptStorage> owned_storage_;
    vise::luau::ScriptStorage* storage_ = nullptr;
    bool storage_path_rejected_ = false;
    bool enable_require_ = false;
    std::optional<vise::luau::PackageInfo> package_;
    std::size_t used_ = 0;
    bool allocation_denied_ = false;
    int gc_goal_ = gc_goal_default;      // the goal keep_heap_room last gave Luau
    std::size_t gc_full_floor_ = 0;      // the heap after the last full collection
    unsigned gc_full_count_ = 0;
    std::unique_ptr<lua_State, LuaStateDeleter> vm_;
    std::array<Handler, handler_limit> handlers_{};
    std::size_t handler_count_ = 0;
    std::array<int, handler_limit> menu_handlers_{};
    std::size_t menu_handler_count_ = 0;
    std::array<int, handler_limit> hud_handlers_{};
    std::size_t hud_handler_count_ = 0;
    std::array<int, handler_limit> unload_handlers_{};
    std::size_t unload_handler_count_ = 0;
    int hot_keep_fn_ = LUA_NOREF;
    std::unique_ptr<vise::luau::HotState> hot_incoming_;
    bool unloading_ = false;
    bool storage_frozen_ = false;
    Handler* current_ = nullptr;
    bool in_tick_event_ = false;
    unsigned interrupts_ = 0;
    std::string budget_trace_; // where the script was when it ran out of steps
    unsigned export_calls_ = 0; // vise.exports functions of this script running now
    int color_stack_depth_ = 0;
    int color_stack_floor_ = 0;
    int font_stack_depth_ = 0;
    int font_stack_floor_ = 0;
    int clip_stack_depth_ = 0;
    int clip_stack_floor_ = 0;
    std::vector<uint32_t> owned_canvases_;
    std::vector<uint32_t> owned_prompts_;
    std::vector<uint32_t> owned_pause_rows_;
    std::vector<uint32_t> owned_groups_;
    std::vector<uint64_t> owned_pages_;
    std::vector<uint32_t> owned_phone_apps_;
    // Label watches this script holds. The core counts holders and puts forced
    // rows back when the last one lets go, so a reloaded script keeps them.
    std::vector<uint32_t> owned_label_watches_;
    std::vector<uint32_t> owned_phone_contacts_;
    uint32_t owned_phone_call_id_ = 0u;
    bool loading_ = true;
    std::string chunk_; // "@<file>.luau" for a watched script.
    std::array<uint8_t, 256> input_watched_{};
    std::array<uint8_t, 256> input_prev_{};
    std::array<uint8_t, 256> input_curr_{};
    bool pad_watched_ = false;
    // Unknown key / button / axis names this script was told about (a few, once each).
    std::set<std::string, std::less<>> warned_input_names_;
    void warn_unknown_input_name(std::string_view kind, std::string_view name) noexcept;
    uint32_t pad_prev_ = 0;
    uint32_t pad_curr_ = 0;
    std::vector<QueuedEvent> init_events_;
    std::vector<Timer> timers_;
    uint64_t next_timer_id_ = 0;
    bool iterating_timers_ = false;
    struct GameUiSettingCallback {
        uint32_t section = 0u;
        uint32_t id = 0u;
        int callback = LUA_NOREF;
    };
    std::vector<GameUiSettingCallback> gameui_setting_rows_;
    std::vector<uint64_t> texture_sets_used_; // game texture sets this script asked for
    vise_status_t release_texture_set(uint64_t key, bool discard) noexcept;
    std::map<uint32_t, uint32_t> gameui_text_keys_;
    // A map style this script holds: its holds, and the name and fields of its
    // last add, to put back if a new version that changed them fails to start.
    struct GameUiMapStyleHold {
        uint32_t holds = 0u;
        std::string name;
        vise_gameui_map_style_v1 style{};
    };
    std::map<uint32_t, GameUiMapStyleHold> gameui_map_styles_;
    struct GameUiMapSpriteHold {
        uint32_t holds = 0u;
        std::string name;
        uint32_t revision = 0u;
    };
    std::map<uint32_t, GameUiMapSpriteHold> gameui_map_sprites_;
    struct GameUiMapRowHold {
        uint32_t holds = 0u;
        std::string name;
        std::string label;
        std::string image_path;
        uint32_t parent = 0u;
        uint32_t flags = 0u;
    };
    std::map<uint32_t, GameUiMapRowHold> gameui_map_rows_;
    // The chunk name, the same for every version of a script: its map style
    // names are joined to it, so two scripts' names never meet.
    std::string identity_;
    std::array<LogLine, log_limit> init_logs_{};
    std::size_t init_log_count_ = 0;
    std::size_t tick_log_count_ = 0;
    std::size_t ui_log_count_ = 0;
    std::size_t dropped_logs_ = 0; // vise.log lines past a budget, reported on the next tick
    uint64_t perf_ticks_ = 0;
    double perf_last_ms_ = 0.0;
    double perf_max_ms_ = 0.0;
    double perf_total_ms_ = 0.0;
    struct SpawnFilterEntry {
        uint64_t token = 0u;
        vise_handle_t handle{};
        int fn_ref = LUA_NOREF;
        bool is_rule = false;
        Script* owner = nullptr;
    };
    uint64_t spawn_owner_id_ = 0u;
    uint64_t next_spawn_token_ = 1u;
    bool in_spawn_filter_ = false;
    std::vector<std::unique_ptr<SpawnFilterEntry>> spawn_filters_;
    std::map<std::string, int> module_cache_;         // by the name passed to require()
    std::map<std::string, int> module_file_cache_;    // by the module file (see read_module)
    std::vector<std::string> module_loading_stack_;   // module files being loaded
};

std::size_t EventBus::emit(Script* emitter, std::string_view name,
                           const vise::luau::DataValue& payload, bool allow_natives,
                           bool self_only, bool peers_only)
{
    struct DepthGuard {
        std::size_t& depth;
        explicit DepthGuard(std::size_t& d) noexcept : depth(d) { ++depth; }
        ~DepthGuard() noexcept { --depth; }
    };

    DepthGuard guard(emit_depth_);
    std::vector<uint64_t> snapshot;
    snapshot.reserve(subs_.size());
    for (const auto& sub : subs_) {
        if (sub.name != name)
            continue;
        if (self_only) {
            if (sub.owner != emitter)
                continue;
        } else if (peers_only) {
            if (!sub.active || sub.owner == emitter)
                continue;
        } else {
            if (!sub.active)
                continue;
        }
        snapshot.push_back(sub.token);
    }

    std::size_t delivered = 0;
    for (uint64_t token : snapshot) {
        Script* target = nullptr;
        int fn_ref = LUA_NOREF;
        for (const auto& sub : subs_) {
            if (sub.token == token) {
                target = sub.owner;
                fn_ref = sub.fn_ref;
                break;
            }
        }
        if (!target || fn_ref == LUA_NOREF)
            continue;
        target->invoke_event_listener(fn_ref, payload, allow_natives, target == emitter);
        ++delivered;
    }
    return delivered;
}

void* Script::allocate(void* userdata, void* block, std::size_t old_size,
                       std::size_t new_size) noexcept
{
    auto& self = *static_cast<Script*>(userdata);
    const auto retained = self.used_ - (block ? old_size : 0);
    if (new_size == 0) {
        std::free(block);
        self.used_ = retained;
        return nullptr;
    }
    if (new_size > vm_quota - retained) {
        self.allocation_denied_ = true;
        return nullptr;
    }

    void* result = std::realloc(block, new_size);
    if (result)
        self.used_ = retained + new_size;
    return result;
}

void Script::interrupt(lua_State* vm, int gc)
{
    auto& self = script(vm);
    if (gc < 0 && ++self.interrupts_ >= interrupt_limit) {
        // A timer or event callback runs under lua_cpcall, whose frames are gone by the time
        // the error is reported, so keep where the script was now.
        if (self.budget_trace_.empty())
            self.budget_trace_ = lua_debugtrace(vm);
        luaL_errorL(vm, "%s", budget_exceeded_message);
    }
}

void Script::reset_execution() noexcept
{
    interrupts_ = 0;
    allocation_denied_ = false;
    budget_trace_.clear();
}

void Script::keep_heap_room() noexcept
{
    auto* vm = vm_.get();
    if (!vm)
        return;
    const int goal = used_ >= gc_tight_at ? gc_goal_tight
                     : used_ < gc_loose_at ? gc_goal_default
                                           : gc_goal_;
    if (goal != gc_goal_) {
        lua_gc(vm, LUA_GCSETGOAL, goal);
        gc_goal_ = goal;
    }
    if (used_ < gc_full_at) {
        gc_full_floor_ = 0;
        return;
    }
    if (gc_full_floor_ != 0 && used_ < gc_full_floor_ + gc_full_step)
        return;
    const std::size_t before = used_;
    lua_gc(vm, LUA_GCCOLLECT, 0);
    gc_full_floor_ = used_;
    if (++gc_full_count_ <= gc_full_logged) {
        std::array<char, 160> text{};
        const int length = std::snprintf(text.data(), text.size(),
                                         "Luau heap near its %zu KiB budget: a full collection took it from %zu to %zu KiB",
                                         vm_quota / 1024, before / 1024, used_ / 1024);
        if (length > 0)
            host_.log(VISE_LOG_INFO,
                      std::string_view(text.data(), std::min<std::size_t>(static_cast<std::size_t>(length),
                                                                          text.size() - 1)));
    }
}

bool Script::load(const std::string& source, const char* chunk)
{
    if (!vm_) {
        host_.log(VISE_LOG_ERROR, "Luau reload rejected: cannot create VM");
        return false;
    }

    if (storage_path_rejected_) {
        host_.log(VISE_LOG_WARN, "Luau storage path unsafe; using isolated in-memory storage");
    } else if (owned_storage_ && owned_storage_->disk_backed() && !owned_storage_->load()) {
        // The first write would replace the whole file with only the new keys: keep it intact.
        host_.log(VISE_LOG_WARN,
                  "Luau storage file unreadable, corrupt or over max_storage_bytes; "
                  "storage is read-only this session so the file is kept");
        storage_frozen_ = true;
    }

    identity_ = chunk;
    std::size_t length = 0;
    const std::unique_ptr<char, FreeDeleter> bytecode(
        luau_compile(source.data(), source.size(), nullptr, &length));
    if (!bytecode) {
        host_.log(VISE_LOG_ERROR, "Luau reload rejected: cannot allocate bytecode");
        return false;
    }

    chunk_ = chunk;
    auto* vm = vm_.get();
    auto* callbacks = lua_callbacks(vm);
    callbacks->userdata = this;
    callbacks->interrupt = interrupt;
    reset_execution();
    // Module initializers and self-delivered events see the same staged writes
    // as the entry script. No failed candidate can overwrite the running save.
    auto staged = storage_->stage();
    auto* destination = std::exchange(storage_, &staged);
    const bool initialized = lua_cpcall(vm, install_api, nullptr) == LUA_OK &&
                             luau_load(vm, chunk, bytecode.get(), length, 0) == LUA_OK &&
                             lua_pcall(vm, 0, 0, 0) == LUA_OK;
    storage_ = destination;
    if (!initialized) {
        report(vm, "Luau reload rejected");
        return false;
    }
    if (!storage_->commit(std::move(staged))) {
        host_.log(VISE_LOG_ERROR, "Luau reload rejected: failed to commit script storage");
        return false;
    }
    std::erase_if(gameui_map_styles_, [](const auto& entry) { return entry.second.holds == 0u; });
    std::erase_if(gameui_map_sprites_, [](const auto& entry) { return entry.second.holds == 0u; });
    std::erase_if(gameui_map_rows_, [](const auto& entry) { return entry.second.holds == 0u; });
    loading_ = false;
    return true;
}

void Script::activate()
{
    if (pending_pages_) {
        if (!menus_.update(chunk_, *pending_pages_, false)) {
            host_.log(VISE_LOG_WARN, "Could not publish initial Luau menus");
            menus_.release(chunk_, host_);
        }
        pending_pages_.reset();
    } else {
        menus_.release(chunk_, host_);
    }
    if (!event_bus_)
        return;
    event_bus_->activate_owner(this);
    auto queued = std::move(init_events_);
    init_events_.clear();
    for (const auto& ev : queued) {
        if (event_bus_->emit_depth() < max_event_emit_depth) {
            event_bus_->emit(this, ev.name, ev.payload, false, false, true);
            forward_event_to_host(ev.name, ev.payload);
        }
    }
}

int Script::install_api(lua_State* vm)
{
    open_library(vm, "", luaopen_base);
    // Keep host log sink as the sole output channel.
    lua_pushcfunction(vm, removed_print, "print");
    lua_setglobal(vm, "print");
    open_library(vm, LUA_MATHLIBNAME, luaopen_math);
    open_library(vm, LUA_STRLIBNAME, luaopen_string);
    open_library(vm, LUA_TABLIBNAME, luaopen_table);
    open_library(vm, LUA_BITLIBNAME, luaopen_bit32);
    open_library(vm, LUA_BUFFERLIBNAME, luaopen_buffer);
    // Luau's os library is only time, date, clock and difftime. Scripts get them as vise.time;
    // the os global stays absent, so the table moves to the registry for the wrappers.
    open_library(vm, LUA_OSLIBNAME, luaopen_os);
    lua_getglobal(vm, LUA_OSLIBNAME);
    lua_setfield(vm, LUA_REGISTRYINDEX, time_library_key);
    lua_pushnil(vm);
    lua_setglobal(vm, LUA_OSLIBNAME);

    lua_createtable(vm, 0, 16);
    lua_pushcfunction(vm, log, "vise.log");
    lua_setfield(vm, -2, "log");
    lua_pushcfunction(vm, register_tick, "vise.on_tick");
    lua_setfield(vm, -2, "on_tick");
    lua_pushcfunction(vm, register_unload, "vise.on_unload");
    lua_setfield(vm, -2, "on_unload");
    lua_pushcfunction(vm, wait, "WAIT");
    lua_pushvalue(vm, -1);
    lua_setglobal(vm, "WAIT");
    lua_setfield(vm, -2, "wait");
    lua_pushcfunction(vm, joaat, "vise.joaat");
    lua_setfield(vm, -2, "joaat");
    lua_pushcfunction(vm, joaat_lit, "vise.joaat_lit");
    lua_setfield(vm, -2, "joaat_lit");
    lua_pushcfunction(vm, mm3_64, "vise.mm3_64");
    lua_setfield(vm, -2, "mm3_64");
    lua_pushcfunction(vm, version, "vise.version");
    lua_setfield(vm, -2, "version");
    lua_pushcfunction(vm, platform, "vise.platform");
    lua_setfield(vm, -2, "platform");
    lua_pushcfunction(vm, stats, "vise.stats");
    lua_setfield(vm, -2, "stats");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, time_now, "vise.time.now");
    lua_setfield(vm, -2, "now");
    lua_pushcfunction(vm, time_date, "vise.time.date");
    lua_setfield(vm, -2, "date");
    lua_pushcfunction(vm, time_clock, "vise.time.clock");
    lua_setfield(vm, -2, "clock");
    lua_pushcfunction(vm, time_diff, "vise.time.diff");
    lua_setfield(vm, -2, "diff");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "time");

    lua_createtable(vm, 0, 3);
    lua_pushcfunction(vm, perf_stats, "vise.perf.stats");
    lua_setfield(vm, -2, "stats");
    lua_pushcfunction(vm, perf_reset, "vise.perf.reset");
    lua_setfield(vm, -2, "reset");
    lua_pushcfunction(vm, perf_now_ms, "vise.perf.now_ms");
    lua_setfield(vm, -2, "now_ms");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "perf");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, hot_keep, "vise.hot.keep");
    lua_setfield(vm, -2, "keep");
    lua_pushcfunction(vm, hot_take, "vise.hot.take");
    lua_setfield(vm, -2, "take");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "hot");

    lua_createtable(vm, 0, 5);
    lua_pushcfunction(vm, native_available, "vise.native.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, native_resolve, "vise.native.resolve");
    lua_setfield(vm, -2, "resolve");
    lua_pushcfunction(vm, native_handle_valid, "vise.native.handle_valid");
    lua_setfield(vm, -2, "handle_valid");
    lua_pushcfunction(vm, native_call, "vise.native.call");
    lua_setfield(vm, -2, "call");
    lua_pushcfunction(vm, native_interface_call, "vise.native.interface_call");
    lua_setfield(vm, -2, "interface_call");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "native");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, story_run_flow, "vise.story.run_flow");
    lua_setfield(vm, -2, "run_flow");
    lua_pushcfunction(vm, story_is_mission_active, "vise.story.is_mission_active");
    lua_setfield(vm, -2, "is_mission_active");
    lua_pushcfunction(vm, story_list_missions, "vise.story.list_missions");
    lua_setfield(vm, -2, "list_missions");
    lua_pushcfunction(vm, story_flow_status, "vise.story.flow_status");
    lua_setfield(vm, -2, "flow_status");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "story");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, memory_read, "vise.memory.read");
    lua_setfield(vm, -2, "read");
    lua_pushcfunction(vm, memory_read_string, "vise.memory.read_string");
    lua_setfield(vm, -2, "read_string");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "memory");

    lua_createtable(vm, 0, 10);
    lua_pushcfunction(vm, input_is_key_down, "vise.input.is_key_down");
    lua_setfield(vm, -2, "is_key_down");
    lua_pushcfunction(vm, input_is_down, "vise.input.is_down");
    lua_setfield(vm, -2, "is_down");
    lua_pushcfunction(vm, input_just_pressed, "vise.input.just_pressed");
    lua_setfield(vm, -2, "just_pressed");
    lua_pushcfunction(vm, input_pad_connected, "vise.input.pad_connected");
    lua_setfield(vm, -2, "pad_connected");
    lua_pushcfunction(vm, input_pad_is_down, "vise.input.pad_is_down");
    lua_setfield(vm, -2, "pad_is_down");
    lua_pushcfunction(vm, input_pad_just_pressed, "vise.input.pad_just_pressed");
    lua_setfield(vm, -2, "pad_just_pressed");
    lua_pushcfunction(vm, input_pad_axis, "vise.input.pad_axis");
    lua_setfield(vm, -2, "pad_axis");
    lua_pushcfunction(vm, input_pad_type, "vise.input.pad_type");
    lua_setfield(vm, -2, "pad_type");
    lua_pushcfunction(vm, input_pad_name, "vise.input.pad_name");
    lua_setfield(vm, -2, "pad_name");
    lua_pushcfunction(vm, input_pad_backend, "vise.input.pad_backend");
    lua_setfield(vm, -2, "pad_backend");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "input");

    lua_createtable(vm, 0, 3);
    lua_pushcfunction(vm, events_on, "vise.events.on");
    lua_setfield(vm, -2, "on");
    lua_pushcfunction(vm, events_off, "vise.events.off");
    lua_setfield(vm, -2, "off");
    lua_pushcfunction(vm, events_emit, "vise.events.emit");
    lua_setfield(vm, -2, "emit");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "events");

    lua_createtable(vm, 0, 5);
    lua_pushcfunction(vm, exports_provide, "vise.exports.provide");
    lua_setfield(vm, -2, "provide");
    lua_pushcfunction(vm, exports_revoke, "vise.exports.revoke");
    lua_setfield(vm, -2, "revoke");
    lua_pushcfunction(vm, exports_has, "vise.exports.has");
    lua_setfield(vm, -2, "has");
    lua_pushcfunction(vm, exports_call, "vise.exports.call");
    lua_setfield(vm, -2, "call");
    lua_pushcfunction(vm, exports_list, "vise.exports.list");
    lua_setfield(vm, -2, "list");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "exports");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, timer_after, "vise.timer.after");
    lua_setfield(vm, -2, "after");
    lua_pushcfunction(vm, timer_every, "vise.timer.every");
    lua_setfield(vm, -2, "every");
    lua_pushcfunction(vm, timer_cancel, "vise.timer.cancel");
    lua_setfield(vm, -2, "cancel");
    lua_pushcfunction(vm, timer_clear, "vise.timer.clear");
    lua_setfield(vm, -2, "clear");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "timer");

    lua_createtable(vm, 0, 5);
    lua_pushcfunction(vm, storage_get, "vise.storage.get");
    lua_setfield(vm, -2, "get");
    lua_pushcfunction(vm, storage_set, "vise.storage.set");
    lua_setfield(vm, -2, "set");
    lua_pushcfunction(vm, storage_remove, "vise.storage.remove");
    lua_setfield(vm, -2, "remove");
    lua_pushcfunction(vm, storage_clear, "vise.storage.clear");
    lua_setfield(vm, -2, "clear");
    lua_pushcfunction(vm, storage_keys, "vise.storage.keys");
    lua_setfield(vm, -2, "keys");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "storage");

    lua_createtable(vm, 0, 6);
    lua_pushcfunction(vm, audio_play, "vise.audio.play");
    lua_setfield(vm, -2, "play");
    lua_pushcfunction(vm, audio_play_at, "vise.audio.play_at");
    lua_setfield(vm, -2, "play_at");
    lua_pushcfunction(vm, audio_move, "vise.audio.move");
    lua_setfield(vm, -2, "move");
    lua_pushcfunction(vm, audio_stop, "vise.audio.stop");
    lua_setfield(vm, -2, "stop");
    lua_pushcfunction(vm, audio_playing, "vise.audio.playing");
    lua_setfield(vm, -2, "playing");
    lua_pushcfunction(vm, audio_listener, "vise.audio.listener");
    lua_setfield(vm, -2, "listener");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "audio");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, menu_sync, "vise.menu.sync");
    lua_setfield(vm, -2, "sync");
    lua_pushcfunction(vm, menu_poll_cmd, "vise.menu.poll_cmd");
    lua_setfield(vm, -2, "poll_cmd");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "menu");

    lua_createtable(vm, 0, 29);
    lua_pushcfunction(vm, ui_available, "vise.ui.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, ui_on_menu, "vise.ui.on_menu");
    lua_setfield(vm, -2, "on_menu");
    lua_pushcfunction(vm, ui_on_hud, "vise.ui.on_hud");
    lua_setfield(vm, -2, "on_hud");
    lua_pushcfunction(vm, ui_window, "vise.ui.window");
    lua_setfield(vm, -2, "window");
    lua_pushcfunction(vm, ui_text, "vise.ui.text");
    lua_setfield(vm, -2, "text");
    lua_pushcfunction(vm, ui_button, "vise.ui.button");
    lua_setfield(vm, -2, "button");
    lua_pushcfunction(vm, ui_checkbox, "vise.ui.checkbox");
    lua_setfield(vm, -2, "checkbox");
    lua_pushcfunction(vm, ui_slider_float, "vise.ui.slider_float");
    lua_setfield(vm, -2, "slider_float");
    lua_pushcfunction(vm, ui_slider_int, "vise.ui.slider_int");
    lua_setfield(vm, -2, "slider_int");
    lua_pushcfunction(vm, ui_separator, "vise.ui.separator");
    lua_setfield(vm, -2, "separator");
    lua_pushcfunction(vm, ui_same_line, "vise.ui.same_line");
    lua_setfield(vm, -2, "same_line");
    lua_pushcfunction(vm, ui_push_color, "vise.ui.push_color");
    lua_setfield(vm, -2, "push_color");
    lua_pushcfunction(vm, ui_pop_color, "vise.ui.pop_color");
    lua_setfield(vm, -2, "pop_color");
    lua_pushcfunction(vm, ui_draw_rect, "vise.ui.draw_rect");
    lua_setfield(vm, -2, "draw_rect");
    lua_pushcfunction(vm, ui_draw_text, "vise.ui.draw_text");
    lua_setfield(vm, -2, "draw_text");
    lua_pushcfunction(vm, ui_draw_line, "vise.ui.draw_line");
    lua_setfield(vm, -2, "draw_line");
    lua_pushcfunction(vm, ui_draw_image, "vise.ui.draw_image");
    lua_setfield(vm, -2, "draw_image");
    lua_pushcfunction(vm, ui_load_font, "vise.ui.load_font");
    lua_setfield(vm, -2, "load_font");
    lua_pushcfunction(vm, ui_push_font, "vise.ui.push_font");
    lua_setfield(vm, -2, "push_font");
    lua_pushcfunction(vm, ui_pop_font, "vise.ui.pop_font");
    lua_setfield(vm, -2, "pop_font");
    lua_pushcfunction(vm, ui_measure_text, "vise.ui.measure_text");
    lua_setfield(vm, -2, "measure_text");
    lua_pushcfunction(vm, ui_canvas_create, "vise.ui.canvas_create");
    lua_setfield(vm, -2, "canvas_create");
    lua_pushcfunction(vm, ui_canvas_update, "vise.ui.canvas_update");
    lua_setfield(vm, -2, "canvas_update");
    lua_pushcfunction(vm, ui_canvas_draw, "vise.ui.canvas_draw");
    lua_setfield(vm, -2, "canvas_draw");
    lua_pushcfunction(vm, ui_canvas_destroy, "vise.ui.canvas_destroy");
    lua_setfield(vm, -2, "canvas_destroy");
    lua_pushcfunction(vm, ui_viewport_size, "vise.ui.viewport_size");
    lua_setfield(vm, -2, "viewport_size");
    lua_pushcfunction(vm, ui_push_clip_rect, "vise.ui.push_clip_rect");
    lua_setfield(vm, -2, "push_clip_rect");
    lua_pushcfunction(vm, ui_pop_clip_rect, "vise.ui.pop_clip_rect");
    lua_setfield(vm, -2, "pop_clip_rect");
    lua_pushcfunction(vm, ui_draw_rect_outline, "vise.ui.draw_rect_outline");
    lua_setfield(vm, -2, "draw_rect_outline");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "ui");

    lua_createtable(vm, 0, 9);
    lua_pushcfunction(vm, gameui_available, "vise.gameui.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, gameui_generation, "vise.gameui.generation");
    lua_setfield(vm, -2, "generation");
    lua_pushcfunction(vm, gameui_status, "vise.gameui.status");
    lua_setfield(vm, -2, "status");
    lua_pushcfunction(vm, gameui_notice, "vise.gameui.notice");
    lua_setfield(vm, -2, "notice");
    lua_pushcfunction(vm, gameui_cancel, "vise.gameui.cancel");
    lua_setfield(vm, -2, "cancel");
    lua_pushcfunction(vm, gameui_hud, "vise.gameui.hud");
    lua_setfield(vm, -2, "hud");
    lua_pushcfunction(vm, gameui_hud_poll, "vise.gameui.hud_poll");
    lua_setfield(vm, -2, "hud_poll");
    lua_pushcfunction(vm, gameui_prompt, "vise.gameui.prompt");
    lua_setfield(vm, -2, "prompt");
    lua_pushcfunction(vm, gameui_prompt_pressed, "vise.gameui.prompt_pressed");
    lua_setfield(vm, -2, "prompt_pressed");
    lua_pushcfunction(vm, gameui_prompt_hide, "vise.gameui.prompt_hide");
    lua_setfield(vm, -2, "prompt_hide");
    lua_pushcfunction(vm, gameui_group, "vise.gameui.group");
    lua_setfield(vm, -2, "group");
    lua_pushcfunction(vm, gameui_group_poll, "vise.gameui.group_poll");
    lua_setfield(vm, -2, "group_poll");
    lua_pushcfunction(vm, gameui_group_close, "vise.gameui.group_close");
    lua_setfield(vm, -2, "group_close");
    lua_pushcfunction(vm, gameui_page, "vise.gameui.page");
    lua_setfield(vm, -2, "page");
    lua_pushcfunction(vm, gameui_page_close, "vise.gameui.page_close");
    lua_setfield(vm, -2, "page_close");
    lua_pushcfunction(vm, gameui_page_update, "vise.gameui.page_update");
    lua_setfield(vm, -2, "page_update");
    lua_pushcfunction(vm, gameui_page_poll, "vise.gameui.page_poll");
    lua_setfield(vm, -2, "page_poll");
    lua_pushcfunction(vm, gameui_mission_flag, "vise.gameui.mission_flag");
    lua_setfield(vm, -2, "mission_flag");
    lua_pushcfunction(vm, gameui_phone_contact_add, "vise.gameui.phone_contact_add");
    lua_setfield(vm, -2, "phone_contact_add");
    lua_pushcfunction(vm, gameui_phone_contact_remove, "vise.gameui.phone_contact_remove");
    lua_setfield(vm, -2, "phone_contact_remove");
    lua_pushcfunction(vm, gameui_phone_contact_poll, "vise.gameui.phone_contact_poll");
    lua_setfield(vm, -2, "phone_contact_poll");
    lua_pushcfunction(vm, gameui_save_get, "vise.gameui.save_get");
    lua_setfield(vm, -2, "save_get");
    lua_pushcfunction(vm, gameui_save_set, "vise.gameui.save_set");
    lua_setfield(vm, -2, "save_set");

    lua_createtable(vm, 0, 19);
    lua_pushcfunction(vm, gameui_phone_app_add, "vise.gameui.phone.app_add");
    lua_setfield(vm, -2, "app_add");
    lua_pushcfunction(vm, gameui_phone_app_remove, "vise.gameui.phone.app_remove");
    lua_setfield(vm, -2, "app_remove");
    lua_pushcfunction(vm, gameui_phone_app_poll, "vise.gameui.phone.app_poll");
    lua_setfield(vm, -2, "app_poll");
    lua_pushcfunction(vm, gameui_phone_app_lock, "vise.gameui.phone.app_lock");
    lua_setfield(vm, -2, "app_lock");
    lua_pushcfunction(vm, gameui_phone_label_watch, "vise.gameui.phone.label_watch");
    lua_setfield(vm, -2, "label_watch");
    lua_pushcfunction(vm, gameui_phone_label_show, "vise.gameui.phone.label_show");
    lua_setfield(vm, -2, "label_show");
    lua_pushcfunction(vm, gameui_phone_label_rows, "vise.gameui.phone.label_rows");
    lua_setfield(vm, -2, "label_rows");
    lua_pushcfunction(vm, gameui_phone_reminder_add, "vise.gameui.phone.reminder_add");
    lua_setfield(vm, -2, "reminder_add");
    lua_pushcfunction(vm, gameui_phone_message_send, "vise.gameui.phone.message_send");
    lua_setfield(vm, -2, "message_send");
    lua_pushcfunction(vm, gameui_phone_feed_post, "vise.gameui.phone.feed_post");
    lua_setfield(vm, -2, "feed_post");
    lua_pushcfunction(vm, gameui_phone_wallpaper_set, "vise.gameui.phone.wallpaper_set");
    lua_setfield(vm, -2, "wallpaper_set");
    lua_pushcfunction(vm, gameui_phone_picture_set, "vise.gameui.phone.picture_set");
    lua_setfield(vm, -2, "picture_set");
    lua_pushcfunction(vm, gameui_phone_is_open, "vise.gameui.phone.is_open");
    lua_setfield(vm, -2, "is_open");
    lua_pushcfunction(vm, gameui_phone_screen_rect, "vise.gameui.phone.screen_rect");
    lua_setfield(vm, -2, "screen_rect");
    lua_pushcfunction(vm, gameui_phone_set_screen_rect, "vise.gameui.phone.set_screen_rect");
    lua_setfield(vm, -2, "set_screen_rect");
    lua_pushcfunction(vm, gameui_phone_call_show, "vise.gameui.phone.call_show");
    lua_setfield(vm, -2, "call_show");
    lua_pushcfunction(vm, gameui_phone_call_update, "vise.gameui.phone.call_update");
    lua_setfield(vm, -2, "call_update");
    lua_pushcfunction(vm, gameui_phone_call_end, "vise.gameui.phone.call_end");
    lua_setfield(vm, -2, "call_end");
    lua_pushcfunction(vm, gameui_phone_call_state, "vise.gameui.phone.call_state");
    lua_setfield(vm, -2, "call_state");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "phone");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, gameui_pause_row_add, "vise.gameui.pause.row_add");
    lua_setfield(vm, -2, "row_add");
    lua_pushcfunction(vm, gameui_pause_row_remove, "vise.gameui.pause.row_remove");
    lua_setfield(vm, -2, "row_remove");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "pause");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, gameui_settings_section_add, "vise.gameui.settings.section_add");
    lua_setfield(vm, -2, "section_add");
    lua_pushcfunction(vm, gameui_settings_section_remove, "vise.gameui.settings.section_remove");
    lua_setfield(vm, -2, "section_remove");
    lua_pushcfunction(vm, gameui_settings_row_add, "vise.gameui.settings.row_add");
    lua_setfield(vm, -2, "row_add");
    lua_pushcfunction(vm, gameui_settings_row_remove, "vise.gameui.settings.row_remove");
    lua_setfield(vm, -2, "row_remove");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "settings");

    lua_createtable(vm, 0, 3);
    lua_pushcfunction(vm, gameui_radio_station_add, "vise.gameui.radio.station_add");
    lua_setfield(vm, -2, "station_add");
    lua_pushcfunction(vm, gameui_radio_station_remove, "vise.gameui.radio.station_remove");
    lua_setfield(vm, -2, "station_remove");
    lua_pushcfunction(vm, gameui_radio_tile_set, "vise.gameui.radio.tile_set");
    lua_setfield(vm, -2, "tile_set");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "radio");

    lua_pushcfunction(vm, gameui_picture_load, "vise.gameui.picture_load");
    lua_setfield(vm, -2, "picture_load");
    lua_pushcfunction(vm, gameui_picture_release, "vise.gameui.picture_release");
    lua_setfield(vm, -2, "picture_release");
    lua_pushcfunction(vm, gameui_picture_bind, "vise.gameui.picture_bind");
    lua_setfield(vm, -2, "picture_bind");
    lua_pushcfunction(vm, gameui_game_atlas, "vise.gameui.game_atlas");
    lua_setfield(vm, -2, "game_atlas");
    lua_pushcfunction(vm, gameui_texture_set, "vise.gameui.texture_set");
    lua_setfield(vm, -2, "texture_set");
    lua_pushcfunction(vm, gameui_texture_set_release, "vise.gameui.texture_set_release");
    lua_setfield(vm, -2, "texture_set_release");
    lua_pushcfunction(vm, gameui_text_key, "vise.gameui.text_key");
    lua_setfield(vm, -2, "text_key");
    lua_pushcfunction(vm, gameui_text_key_release, "vise.gameui.text_key_release");
    lua_setfield(vm, -2, "text_key_release");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, gameui_map_style_add, "vise.gameui.map.style_add");
    lua_setfield(vm, -2, "style_add");
    lua_pushcfunction(vm, gameui_map_style_remove, "vise.gameui.map.style_remove");
    lua_setfield(vm, -2, "style_remove");
    lua_pushcfunction(vm, gameui_map_sprite_add, "vise.gameui.map.sprite_add");
    lua_setfield(vm, -2, "sprite_add");
    lua_pushcfunction(vm, gameui_map_sprite_remove, "vise.gameui.map.sprite_remove");
    lua_setfield(vm, -2, "sprite_remove");
    lua_pushcfunction(vm, gameui_map_row_add, "vise.gameui.map.row_add");
    lua_setfield(vm, -2, "row_add");
    lua_pushcfunction(vm, gameui_map_row_remove, "vise.gameui.map.row_remove");
    lua_setfield(vm, -2, "row_remove");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "map");

    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "gameui");

    lua_createtable(vm, 0, 10);
    lua_pushcfunction(vm, spawn_available, "vise.spawn.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, spawn_is_enabled, "vise.spawn.is_enabled");
    lua_setfield(vm, -2, "is_enabled");
    lua_pushcfunction(vm, spawn_set_enabled, "vise.spawn.set_enabled");
    lua_setfield(vm, -2, "set_enabled");
    lua_pushcfunction(vm, spawn_stats, "vise.spawn.stats");
    lua_setfield(vm, -2, "stats");
    lua_pushcfunction(vm, spawn_add_rule, "vise.spawn.add_rule");
    lua_setfield(vm, -2, "add_rule");
    lua_pushcfunction(vm, spawn_on_ped, "vise.spawn.on_ped");
    lua_setfield(vm, -2, "on_ped");
    lua_pushcfunction(vm, spawn_on_vehicle, "vise.spawn.on_vehicle");
    lua_setfield(vm, -2, "on_vehicle");
    lua_pushcfunction(vm, spawn_on_spawn, "vise.spawn.on_spawn");
    lua_setfield(vm, -2, "on_spawn");
    lua_pushcfunction(vm, spawn_remove, "vise.spawn.remove");
    lua_setfield(vm, -2, "remove");
    lua_pushcfunction(vm, spawn_clear, "vise.spawn.clear");
    lua_setfield(vm, -2, "clear");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "spawn");

    // A package's identity is fixed for the life of every version of its entry:
    // reading it from the manifest is the script's only view of the folder.
    if (const auto* package = script(vm).package()) {
        lua_createtable(vm, 0, 4);
        const auto field = [vm](const char* name, const std::string& value) {
            lua_pushlstring(vm, value.data(), value.size());
            lua_setfield(vm, -2, name);
        };
        field("id", package->id);
        field("name", package->name);
        field("version", package->version);
        field("entry", package->entry);
        lua_setreadonly(vm, -1, true);
        lua_setfield(vm, -2, "mod");
    }
    lua_setreadonly(vm, -1, true);
    lua_setglobal(vm, "vise");
    if (script(vm).enable_require_) {
        lua_pushcfunction(vm, require_module, "require");
        lua_setglobal(vm, "require");
    }
    luaL_sandbox(vm);
    return 0;
}

int Script::log(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    length = std::min(length, log_length);

    if (self.loading_) {
        if (self.init_log_count_ < self.init_logs_.size()) {
            auto& line = self.init_logs_[self.init_log_count_++];
            std::copy_n(text, length, line.text.data());
            line.length = length;
        } else {
            ++self.dropped_logs_;
        }
    } else if (self.ui_bridge_active_ != nullptr) {
        if (self.ui_log_count_ < log_limit) {
            ++self.ui_log_count_;
            self.host_.log(VISE_LOG_INFO, std::string_view(text, length));
        } else {
            ++self.dropped_logs_;
        }
    } else if (self.tick_log_count_ < log_limit) {
        ++self.tick_log_count_;
        self.host_.log(VISE_LOG_INFO, std::string_view(text, length));
    } else {
        ++self.dropped_logs_;
    }
    return 0;
}

int Script::register_tick(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (!self.loading_)
        luaL_errorL(vm, "register tick handlers during initialization");
    if (self.handler_count_ == self.handlers_.size())
        luaL_errorL(vm, "Luau tick handler limit exceeded");

    self.handlers_[self.handler_count_].function = lua_ref(vm, 1);
    ++self.handler_count_;
    return 0;
}

int Script::register_unload(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (self.unloading_)
        luaL_errorL(vm, "unload handlers cannot be registered while unloading");
    if (self.unload_handler_count_ == self.unload_handlers_.size())
        luaL_errorL(vm, "Luau unload handler limit exceeded");

    self.unload_handlers_[self.unload_handler_count_] = lua_ref(vm, 1);
    ++self.unload_handler_count_;
    return 0;
}

int Script::wait(lua_State* vm)
{
    auto* handler = script(vm).current_;
    if (!handler || handler->thread != vm) {
        if (script(vm).export_calls_ > 0)
            luaL_errorL(vm, "WAIT cannot pause a function offered with vise.exports.provide: it must "
                            "return without waiting (use vise.timer.after for later work)");
        luaL_errorL(vm, "WAIT requires a running tick handler");
    }
    const auto milliseconds = luaL_checknumber(vm, 1);
    if (!std::isfinite(milliseconds) || milliseconds < 0 || milliseconds > 60000)
        luaL_errorL(vm, "WAIT expects 0 to 60000 milliseconds");

    handler->remaining = milliseconds / 1000.0;
    return lua_yield(vm, 0);
}

int Script::joaat(lua_State* vm)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    const uint32_t hash = compute_joaat(std::string_view(text, length));
    lua_pushnumber(vm, static_cast<double>(hash));
    return 1;
}

int Script::joaat_lit(lua_State* vm)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    const uint32_t hash = compute_joaat_lit(std::string_view(text, length));
    lua_pushnumber(vm, static_cast<double>(hash));
    return 1;
}

int Script::mm3_64(lua_State* vm)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    const uint64_t hash = compute_mm3_64(std::string_view(text, length));
    std::array<char, 18> hex{};
    format_hex_u64(hash, hex);
    lua_pushlstring(vm, hex.data(), hex.size());
    return 1;
}

int Script::version(lua_State* vm)
{
    lua_createtable(vm, 0, 4);
    lua_pushlstring(vm, runtime_version.data(), runtime_version.size());
    lua_setfield(vm, -2, "version");
    lua_pushnumber(vm, static_cast<double>(VISE_ABI_MAJOR));
    lua_setfield(vm, -2, "abi_major");
    lua_pushnumber(vm, static_cast<double>(VISE_ABI_MINOR));
    lua_setfield(vm, -2, "abi_minor");
    lua_pushlstring(vm, runtime_engine.data(), runtime_engine.size());
    lua_setfield(vm, -2, "engine");
    return 1;
}

int Script::platform(lua_State* vm)
{
    constexpr std::string_view name = runtime_platform();
    lua_pushlstring(vm, name.data(), name.size());
    return 1;
}

int Script::native_available(lua_State* vm)
{
    lua_pushboolean(vm, script(vm).host_.has_natives() ? 1 : 0);
    return 1;
}

int Script::native_resolve(lua_State* vm)
{
    std::size_t length = 0;
    const char* name = luaL_checklstring(vm, 1, &length);
    uint64_t hash = 0;
    if (script(vm).host_.resolve_native_name(std::string_view(name, length), &hash) != VISE_OK) {
        lua_pushnil(vm);
        return 1;
    }
    std::array<char, 18> hex{};
    format_hex_u64(hash, hex);
    lua_pushlstring(vm, hex.data(), hex.size());
    return 1;
}

int Script::native_handle_valid(lua_State* vm)
{
    if (lua_type(vm, 1) != LUA_TSTRING) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    std::size_t length = 0;
    const char* bytes = lua_tolstring(vm, 1, &length);
    if (length != 16u || !bytes) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    bool non_zero = false;
    for (std::size_t i = 0; i < 16u; ++i) {
        if (bytes[i] != 0) {
            non_zero = true;
            break;
        }
    }
    lua_pushboolean(vm, non_zero ? 1 : 0);
    return 1;
}

// Game code reads and writes vector arguments with aligned 16-byte moves (movaps), which
// fault on anything less, and a Luau buffer's bytes are only 8-byte aligned. A buf argument
// that is not 16-byte aligned therefore reaches the native as an aligned copy, which goes
// back into the Luau buffer after the call.
constexpr std::uintptr_t native_buffer_alignment = 16u;

struct BufferCopies {
    struct Copy {
        void* luau = nullptr;
        const void* passed = nullptr;
        std::size_t len = 0;
    };
    std::array<Copy, VISE_NATIVE_MAX_ARGS> items{};
    std::size_t count = 0;

    // The address already passed for this buffer, if it came before in the same call (a copy,
    // or the buffer itself when it needed none): one buffer passed twice must stay one
    // address, or the second copy would undo writes to the first.
    [[nodiscard]] const void* find(const void* luau) const noexcept
    {
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].luau == luau)
                return items[i].passed;
        }
        return nullptr;
    }

    void copy_back() const noexcept
    {
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].passed != items[i].luau)
                std::memcpy(items[i].luau, items[i].passed, items[i].len);
        }
    }
};

void pack_native_args(lua_State* vm, const ParsedSignature& sig, int first_arg,
                      vise::NativeCall& call, BufferCopies& copies)
{
    const int provided = lua_gettop(vm) - (first_arg - 1);
    if (provided != static_cast<int>(sig.arg_lua_count)) {
        luaL_errorL(vm, "native signature expects %d arguments, got %d",
                   static_cast<int>(sig.arg_lua_count), provided);
    }

    int arg_idx = first_arg;
    for (std::size_t i = 0; i < sig.arg_type_count; ++i) {
        switch (sig.args[i]) {
        case NativeSlotType::i32: {
            const double val = luaL_checknumber(vm, arg_idx);
            if (!std::isfinite(val) || val < -2147483648.0 || val > 2147483647.0)
                luaL_argerror(vm, arg_idx, "i32 argument out of range");
            call.push_i32(static_cast<int32_t>(val));
            arg_idx += 1;
            break;
        }
        case NativeSlotType::u32: {
            const double val = luaL_checknumber(vm, arg_idx);
            if (!std::isfinite(val) || val < 0.0 || val > 4294967295.0)
                luaL_argerror(vm, arg_idx, "u32 argument out of range");
            call.push_u32(static_cast<uint32_t>(val));
            arg_idx += 1;
            break;
        }
        case NativeSlotType::boolean: {
            call.push_bool(luaL_checkboolean(vm, arg_idx) != 0);
            arg_idx += 1;
            break;
        }
        case NativeSlotType::f32: {
            const double val = luaL_checknumber(vm, arg_idx);
            const float f = static_cast<float>(val);
            if (!std::isfinite(val) || !std::isfinite(f))
                luaL_argerror(vm, arg_idx, "f32 argument must be finite");
            call.push_f32(f);
            arg_idx += 1;
            break;
        }
        case NativeSlotType::i64: {
            const int arg_type = lua_type(vm, arg_idx);
            if (arg_type == LUA_TSTRING) {
                std::size_t len = 0;
                const char* text = lua_tolstring(vm, arg_idx, &len);
                int64_t parsed = 0;
                if (!parse_i64_string(std::string_view(text, len), parsed))
                    luaL_argerror(vm, arg_idx, "invalid i64 string");
                call.push_i64(parsed);
            } else if (arg_type == LUA_TNUMBER) {
                const double val = lua_tonumber(vm, arg_idx);
                if (!std::isfinite(val) || val < -9223372036854775808.0 ||
                    val >= 9223372036854775808.0) {
                    luaL_argerror(vm, arg_idx, "i64 argument out of range");
                }
                call.push_i64(static_cast<int64_t>(val));
            } else {
                luaL_typeerror(vm, arg_idx, "number or string");
            }
            arg_idx += 1;
            break;
        }
        case NativeSlotType::u64: {
            const int arg_type = lua_type(vm, arg_idx);
            if (arg_type == LUA_TSTRING) {
                std::size_t len = 0;
                const char* text = lua_tolstring(vm, arg_idx, &len);
                uint64_t parsed = 0;
                if (!parse_u64_string(std::string_view(text, len), parsed))
                    luaL_argerror(vm, arg_idx, "invalid u64 string");
                call.push_u64(parsed);
            } else if (arg_type == LUA_TNUMBER) {
                const double val = lua_tonumber(vm, arg_idx);
                if (!std::isfinite(val) || val < 0.0 || val >= 18446744073709551616.0)
                    luaL_argerror(vm, arg_idx, "u64 argument out of range");
                call.push_u64(static_cast<uint64_t>(val));
            } else {
                luaL_typeerror(vm, arg_idx, "number or string");
            }
            arg_idx += 1;
            break;
        }
        case NativeSlotType::handle: {
            std::size_t len = 0;
            const char* bytes = luaL_checklstring(vm, arg_idx, &len);
            if (len != 16u)
                luaL_argerror(vm, arg_idx, "handle must be a 16-byte string");
            uint64_t lo = 0;
            uint64_t hi = 0;
            std::memcpy(&lo, bytes, sizeof(lo));
            std::memcpy(&hi, bytes + sizeof(lo), sizeof(hi));
            call.push_handle({lo, hi});
            arg_idx += 1;
            break;
        }
        case NativeSlotType::vec3: {
            const double dx = luaL_checknumber(vm, arg_idx);
            const double dy = luaL_checknumber(vm, arg_idx + 1);
            const double dz = luaL_checknumber(vm, arg_idx + 2);
            const float x = static_cast<float>(dx);
            const float y = static_cast<float>(dy);
            const float z = static_cast<float>(dz);
            if (!std::isfinite(dx) || !std::isfinite(x))
                luaL_argerror(vm, arg_idx, "vec3 x argument must be finite");
            if (!std::isfinite(dy) || !std::isfinite(y))
                luaL_argerror(vm, arg_idx + 1, "vec3 y argument must be finite");
            if (!std::isfinite(dz) || !std::isfinite(z))
                luaL_argerror(vm, arg_idx + 2, "vec3 z argument must be finite");
            call.push_vec3({x, y, z});
            arg_idx += 3;
            break;
        }
        case NativeSlotType::buffer:
        case NativeSlotType::script_struct: {
            // The buffer is an argument on the Luau stack, so it stays alive (and Luau's
            // collector never moves it) until the native returns.
            // A script struct starts with an 8-byte header and its fields are 16-byte aligned
            // after it (TASK_FOLLOW_NAV_MESH_TO_COORD reads its target with vmovaps at +0x08).
            const std::uintptr_t offset =
                sig.args[i] == NativeSlotType::script_struct ? 8u : 0u;
            std::size_t len = 0;
            void* bytes = luaL_checkbuffer(vm, arg_idx, &len);
            if (len == 0u || !bytes)
                luaL_argerror(vm, arg_idx, "buf argument must not be empty");
            auto address = reinterpret_cast<std::uintptr_t>(bytes);
            const void* copied = copies.find(bytes);
            if (copied != nullptr &&
                reinterpret_cast<std::uintptr_t>(copied) % native_buffer_alignment == offset) {
                address = reinterpret_cast<std::uintptr_t>(copied);
            } else if (copied != nullptr) {
                luaL_argerror(vm, arg_idx, "one buffer passed as buf and sbuf");
            } else if (address % native_buffer_alignment == offset) {
                copies.items[copies.count] = {bytes, bytes, len};
                copies.count += 1u;
            } else {
                // The copy is a Luau buffer left on the stack, like a str argument's copy: it
                // stays alive and in place until the native returns, and it counts against
                // the script's memory limit.
                luaL_checkstack(vm, 1, "native buf argument");
                auto* room = static_cast<char*>(
                    lua_newbuffer(vm, len + native_buffer_alignment - 1u + offset));
                address = ((reinterpret_cast<std::uintptr_t>(room) + native_buffer_alignment - 1u) &
                           ~(native_buffer_alignment - 1u)) +
                          offset;
                auto* aligned = reinterpret_cast<void*>(address);
                std::memcpy(aligned, bytes, len);
                copies.items[copies.count] = {bytes, aligned, len};
                copies.count += 1u;
            }
            call.push_u64(static_cast<uint64_t>(address));
            arg_idx += 1;
            break;
        }
        case NativeSlotType::string: {
            // Numbers are not coerced: a count passed where text belongs is a mistake.
            if (lua_type(vm, arg_idx) != LUA_TSTRING)
                luaL_typeerror(vm, arg_idx, "string");
            std::size_t len = 0;
            const char* text = lua_tolstring(vm, arg_idx, &len);
            if (std::memchr(text, 0, len) != nullptr)
                luaL_argerror(vm, arg_idx, "str argument must not contain a NUL byte");
            // The native gets its own copy, in a Luau buffer left on the stack: it stays
            // alive and in place until the native returns, it counts against the script's
            // memory limit, and a native that writes to it cannot reach the Luau string.
            luaL_checkstack(vm, 1, "native string argument");
            auto* copy = static_cast<char*>(lua_newbuffer(vm, len + 1u));
            std::memcpy(copy, text, len);
            copy[len] = '\0';
            call.push_u64(static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(copy)));
            arg_idx += 1;
            break;
        }
        }
    }
}

int push_native_returns(lua_State* vm, const ParsedSignature& sig, const vise::NativeCall& call)
{
    if (sig.ret_lua_count > 0u)
        luaL_checkstack(vm, static_cast<int>(sig.ret_lua_count), "native return stack");

    uint32_t slot = 0;
    for (std::size_t i = 0; i < sig.ret_type_count; ++i) {
        switch (sig.rets[i]) {
        case NativeSlotType::i32:
            lua_pushnumber(vm, static_cast<double>(call.return_i32(slot)));
            slot += 1u;
            break;
        case NativeSlotType::u32:
            lua_pushnumber(vm, static_cast<double>(static_cast<uint32_t>(call.return_u64(slot))));
            slot += 1u;
            break;
        case NativeSlotType::boolean:
            lua_pushboolean(vm, call.return_bool(slot) ? 1 : 0);
            slot += 1u;
            break;
        case NativeSlotType::f32:
            lua_pushnumber(vm, static_cast<double>(call.return_f32(slot)));
            slot += 1u;
            break;
        case NativeSlotType::i64:
            lua_pushnumber(vm, static_cast<double>(static_cast<int64_t>(call.return_u64(slot))));
            slot += 1u;
            break;
        case NativeSlotType::u64: {
            std::array<char, 18> hex{};
            format_hex_u64(call.return_u64(slot), hex);
            lua_pushlstring(vm, hex.data(), hex.size());
            slot += 1u;
            break;
        }
        case NativeSlotType::handle: {
            const vise::NativeHandle handle = call.return_handle(slot);
            char bytes[16]{};
            std::memcpy(bytes, &handle.lo, sizeof(handle.lo));
            std::memcpy(bytes + sizeof(handle.lo), &handle.hi, sizeof(handle.hi));
            lua_pushlstring(vm, bytes, sizeof(bytes));
            slot += 2u;
            break;
        }
        case NativeSlotType::vec3: {
            const vise::Vec3 v = call.return_vec3(slot);
            lua_pushnumber(vm, static_cast<double>(v.x));
            lua_pushnumber(vm, static_cast<double>(v.y));
            lua_pushnumber(vm, static_cast<double>(v.z));
            slot += 2u;
            break;
        }
        case NativeSlotType::buffer:
        case NativeSlotType::script_struct:
            // parse_signature() rejects buf returns.
            slot += 1u;
            break;
        case NativeSlotType::string: {
            // The cell is whatever the native left there; read it without trusting it.
            std::array<char, vise::luau::max_native_string_bytes> text;
            const vise::luau::CStringRead read =
                vise::luau::read_c_string(call.return_u64(slot), text.data(), text.size());
            if (read.ok)
                lua_pushlstring(vm, text.data(), read.length);
            else
                lua_pushnil(vm);
            slot += 1u;
            break;
        }
        }
    }
    return static_cast<int>(sig.ret_lua_count);
}

int Script::native_call(lua_State* vm)
{
    auto& self = script(vm);

    std::size_t target_len = 0;
    const char* target_str = luaL_checklstring(vm, 1, &target_len);
    const std::string_view target(target_str, target_len);
    if (target.empty())
        luaL_argerror(vm, 1, "native target must not be empty");

    std::size_t sig_len = 0;
    const char* sig_str = luaL_checklstring(vm, 2, &sig_len);

    ParsedSignature sig{};
    const char* parse_err = nullptr;
    if (!parse_signature(std::string_view(sig_str, sig_len), sig, parse_err))
        luaL_argerror(vm, 2, parse_err);

    vise::NativeCall call{};
    BufferCopies copies{};
    pack_native_args(vm, sig, 3, call, copies);

    uint64_t hash = 0;
    if (target.size() >= 2u && target[0] == '0' && (target[1] == 'x' || target[1] == 'X')) {
        if (!parse_hex_u64(target, hash) || hash == 0u)
            luaL_argerror(vm, 1, "invalid 64-bit hex native hash");
    } else {
        const vise_status_t resolve_status = self.host_.resolve_native_name(target, &hash);
        if (resolve_status != VISE_OK) {
            luaL_errorL(vm, "vise.native.call resolve failed for '%.*s': %s",
                        static_cast<int>(std::min(target.size(), max_native_name_in_error)),
                        target.data(), vise_status_name(resolve_status));
        }
    }

    if (self.loading_ || (!self.current_ && !self.in_tick_event_))
        luaL_errorL(vm, "vise.native.call failed: %s", vise_status_name(VISE_ERR_UNAVAILABLE));

    // The host receives a pointer and a size, so validate the size against the
    // real Luau buffer before calling the getter by name or by hash.
    if (hash == vise::core::text_label_get_native_hash) {
        if (sig.arg_type_count != vise::core::text_label_get_native_args ||
            sig.args[0] != NativeSlotType::u32 || sig.args[1] != NativeSlotType::buffer ||
            sig.args[2] != NativeSlotType::i32) {
            luaL_argerror(vm, 2, "VISE::_GET_TEXT_LABEL requires u32,buf,i32 arguments");
        }
        std::size_t capacity = 0u;
        (void)luaL_checkbuffer(vm, 4, &capacity);
        const auto size = static_cast<int32_t>(static_cast<uint32_t>(call.ctx.args[2]));
        if (size < 1 || static_cast<std::size_t>(size) > capacity)
            luaL_argerror(vm, 5, "text label size must be within the output buffer length");
    }

    const vise_status_t status = self.host_.invoke_native(hash, call);
    copies.copy_back();
    if (status != VISE_OK)
        luaL_errorL(vm, "vise.native.call failed: %s", vise_status_name(status));

    return push_native_returns(vm, sig, call);
}

namespace {

int story_error(lua_State* vm, const char* message)
{
    lua_pushnil(vm);
    lua_pushstring(vm, message);
    return 2;
}

} // namespace

int Script::story_run_flow(lua_State* vm)
{
    auto& self = script(vm);
    if (self.loading_ || (!self.current_ && !self.in_tick_event_))
        return story_error(vm, "run_flow requires a script tick");

    const vise::story::Mission* mission = nullptr;
    if (lua_type(vm, 1) == LUA_TNUMBER) {
        const double node = lua_tonumber(vm, 1);
        if (!std::isfinite(node) || node <= 0.0 || node > 4294967295.0 || std::trunc(node) != node)
            return story_error(vm, "expected a uint32 flow node");
        mission = vise::story::find(static_cast<uint32_t>(node));
    } else if (lua_type(vm, 1) == LUA_TSTRING) {
        std::size_t size = 0;
        const char* name = lua_tolstring(vm, 1, &size);
        bool ambiguous = false;
        mission = vise::story::find(std::string_view(name, size), ambiguous);
        if (ambiguous)
            return story_error(vm, "ambiguous mission name; use the flow node hash");
    }
    if (!mission)
        return story_error(vm, "unknown story flow node");

    vise::NativeCall call{};
    call.push_u32(mission->node);
    const auto status = self.host_.invoke_native(vise::story::flow_run_hash, call);
    if (status != VISE_OK)
        return story_error(vm, vise_status_name(status));
    lua_pushboolean(vm, call.return_bool());
    if (!call.return_bool()) {
        lua_pushliteral(vm, "active mission, flow request or teardown cooldown");
        return 2;
    }
    return 1;
}

int Script::story_is_mission_active(lua_State* vm)
{
    vise::NativeCall call{};
    const auto status = script(vm).host_.invoke_native(vise::story::mission_active_hash, call);
    if (status != VISE_OK)
        return story_error(vm, vise_status_name(status));
    lua_pushboolean(vm, call.return_bool());
    return 1;
}

int Script::story_flow_status(lua_State* vm)
{
    vise::NativeCall call{};
    const auto status = script(vm).host_.invoke_native(vise::story::flow_status_hash, call);
    if (status != VISE_OK) {
        lua_pushnil(vm);
        lua_pushnil(vm);
        lua_pushstring(vm, vise_status_name(status));
        return 3;
    }
    lua_pushstring(vm, vise::story::status_name(static_cast<vise::story::FlowStatus>(call.return_i32(1))));
    lua_pushnumber(vm, static_cast<double>(call.return_u64()));
    return 2;
}

int Script::story_list_missions(lua_State* vm)
{
    lua_createtable(vm, static_cast<int>(vise::story::missions.size()), 0);
    int index = 1;
    for (const auto& mission : vise::story::missions) {
        lua_createtable(vm, 0, 6);
        lua_pushnumber(vm, mission.node);
        lua_setfield(vm, -2, "node");
        if (mission.title[0] != '\0') {
            lua_pushstring(vm, mission.title);
            lua_setfield(vm, -2, "title");
        }
        if (mission.id[0] != '\0') {
            lua_pushstring(vm, mission.id);
            lua_setfield(vm, -2, "id");
        }
        lua_pushstring(vm, vise::story::category_name(mission.category));
        lua_setfield(vm, -2, "category");
        lua_pushinteger(vm, mission.chapter);
        lua_setfield(vm, -2, "chapter");
        lua_pushboolean(vm, mission.self_start);
        lua_setfield(vm, -2, "self_start");
        lua_rawseti(vm, -2, index++);
    }
    return 1;
}

int Script::native_interface_call(lua_State* vm)
{
    auto& self = script(vm);

    const double type_id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(type_id_num) || type_id_num < 0.0 || type_id_num > 4294967295.0 ||
        std::trunc(type_id_num) != type_id_num) {
        luaL_argerror(vm, 1, "type_id must be a uint32");
    }
    const double slot_num = luaL_checknumber(vm, 2);
    if (!std::isfinite(slot_num) || slot_num < 0.0 || slot_num > 4294967295.0 ||
        std::trunc(slot_num) != slot_num) {
        luaL_argerror(vm, 2, "method_slot must be a uint32");
    }

    std::size_t sig_len = 0;
    const char* sig_str = luaL_checklstring(vm, 3, &sig_len);

    ParsedSignature sig{};
    const char* parse_err = nullptr;
    if (!parse_signature(std::string_view(sig_str, sig_len), sig, parse_err))
        luaL_argerror(vm, 3, parse_err);

    vise::NativeCall call{};
    BufferCopies copies{};
    pack_native_args(vm, sig, 4, call, copies);

    if (self.loading_ || (!self.current_ && !self.in_tick_event_)) {
        luaL_errorL(vm, "vise.native.interface_call failed: %s",
                   vise_status_name(VISE_ERR_UNAVAILABLE));
    }

    const vise_status_t status = self.host_.invoke_interface(
        static_cast<uint32_t>(type_id_num), static_cast<uint32_t>(slot_num), call);
    copies.copy_back();
    if (status != VISE_OK)
        luaL_errorL(vm, "vise.native.interface_call failed: %s", vise_status_name(status));

    return push_native_returns(vm, sig, call);
}

namespace {

// An address as scripts hold it: the hex string a `u64` return gives, or a number.
uint64_t check_address_arg(lua_State* vm, int idx)
{
    const int type = lua_type(vm, idx);
    if (type == LUA_TSTRING) {
        std::size_t len = 0;
        const char* text = lua_tolstring(vm, idx, &len);
        uint64_t parsed = 0;
        if (!parse_u64_string(std::string_view(text, len), parsed))
            luaL_argerror(vm, idx, "invalid address string");
        return parsed;
    }
    if (type == LUA_TNUMBER) {
        const double value = lua_tonumber(vm, idx);
        if (!std::isfinite(value) || value < 0.0 || value >= 18446744073709551616.0 ||
            value != std::floor(value)) {
            luaL_argerror(vm, idx, "address out of range");
        }
        return static_cast<uint64_t>(value);
    }
    luaL_typeerror(vm, idx, "number or string");
}

} // namespace

int Script::memory_read(lua_State* vm)
{
    const uint64_t address = check_address_arg(vm, 1);
    // A number and nothing else: the address may be a string, so a string here is far more
    // likely the two arguments swapped than a size.
    luaL_checktype(vm, 2, LUA_TNUMBER);
    const double size = lua_tonumber(vm, 2);
    if (!(size >= 1.0) || size > static_cast<double>(vise::luau::max_memory_read_bytes) ||
        size != std::floor(size)) {
        luaL_argerror(vm, 2, "size must be a whole number from 1 to 4096");
    }
    // Read into scratch first, so an unreadable address leaves no buffer behind.
    std::array<char, vise::luau::max_memory_read_bytes> bytes;
    const auto count = static_cast<std::size_t>(size);
    if (!vise::luau::read_bytes(address, bytes.data(), count)) {
        lua_pushnil(vm);
        return 1;
    }
    std::memcpy(lua_newbuffer(vm, count), bytes.data(), count);
    return 1;
}

int Script::memory_read_string(lua_State* vm)
{
    const uint64_t address = check_address_arg(vm, 1);
    std::array<char, vise::luau::max_native_string_bytes> text;
    const vise::luau::CStringRead read = vise::luau::read_c_string(address, text.data(), text.size());
    if (read.ok)
        lua_pushlstring(vm, text.data(), read.length);
    else
        lua_pushnil(vm);
    return 1;
}

// An unknown name reads as not pressed (or 0), as documented. Say so once per name so a
// typo in a key name does not fail silently; a handful of names per script at most.
void Script::warn_unknown_input_name(std::string_view kind, std::string_view name) noexcept
{
    constexpr std::size_t max_warned_names = 16u;
    constexpr std::size_t max_shown_bytes = 32u;
    try {
        std::string key(kind);
        key += ':';
        key.append(name.substr(0, max_shown_bytes));
        if (warned_input_names_.size() >= max_warned_names || warned_input_names_.contains(key))
            return;
        warned_input_names_.insert(key);
        std::string shown;
        for (const char ch : name.substr(0, max_shown_bytes))
            shown += (ch >= 0x20 && ch < 0x7F) ? ch : '?';
        if (name.size() > max_shown_bytes)
            shown += "...";
        const bool axis = kind == "axis";
        host_.log(VISE_LOG_WARN, std::string(display_name()) + ": vise.input does not know the " + std::string(kind) +
                                     " name '" + shown + "'; it always reads as " +
                                     (axis ? "0" : "not pressed") + " (see the names in docs/modding-guide.md)");
    } catch (...) {
    }
}

int Script::input_is_key_down(lua_State* vm)
{
    const double vk = luaL_checknumber(vm, 1);
    if (!std::isfinite(vk) || vk < 0.0 || vk > 255.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    lua_pushboolean(vm, vise::luau::is_virtual_key_down_foreground(static_cast<int>(vk)) ? 1 : 0);
    return 1;
}

int Script::input_is_down(lua_State* vm)
{
    const int vk = resolve_lua_vk_arg(vm, 1);
    if (vk < 0) {
        if (lua_type(vm, 1) == LUA_TSTRING)
            script(vm).warn_unknown_input_name("key", lua_string_arg(vm, 1));
        lua_pushboolean(vm, 0);
        return 1;
    }
    lua_pushboolean(vm, vise::luau::is_virtual_key_down_foreground(vk) ? 1 : 0);
    return 1;
}

int Script::input_just_pressed(lua_State* vm)
{
    auto& self = script(vm);
    const int vk = resolve_lua_vk_arg(vm, 1);
    if (vk < 0 && lua_type(vm, 1) == LUA_TSTRING)
        self.warn_unknown_input_name("key", lua_string_arg(vm, 1));
    if (vk < 0 || self.loading_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto idx = static_cast<std::size_t>(vk);
    if (self.input_watched_[idx] == 0u) {
        self.input_watched_[idx] = 1u;
        self.input_prev_[idx] = 0u;
        self.input_curr_[idx] = vise::luau::is_virtual_key_down_foreground(vk) ? 1u : 0u;
    }
    const bool pressed = (self.input_curr_[idx] != 0u) && (self.input_prev_[idx] == 0u);
    lua_pushboolean(vm, pressed ? 1 : 0);
    return 1;
}

int Script::input_pad_connected(lua_State* vm)
{
    vise::luau::request_pad_polling();
    lua_pushboolean(vm, vise::luau::current_pad_state().connected ? 1 : 0);
    return 1;
}

int Script::input_pad_is_down(lua_State* vm)
{
    const std::string_view name = check_lua_pad_name(vm, 1);
    const uint32_t mask = vise::luau::resolve_pad_button(name);
    if (mask == 0u)
        script(vm).warn_unknown_input_name("button", name);
    vise::luau::request_pad_polling();
    lua_pushboolean(vm, (vise::luau::current_pad_state().buttons & mask) != 0u ? 1 : 0);
    return 1;
}

int Script::input_pad_just_pressed(lua_State* vm)
{
    auto& self = script(vm);
    const std::string_view name = check_lua_pad_name(vm, 1);
    const uint32_t mask = vise::luau::resolve_pad_button(name);
    if (mask == 0u)
        self.warn_unknown_input_name("button", name);
    vise::luau::request_pad_polling();
    if (mask == 0u || self.loading_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    // Buttons are sampled once per tick for each script that asks, so a press is seen by
    // every script and stays "just pressed" for the whole tick.
    if (!self.pad_watched_) {
        self.pad_watched_ = true;
        self.pad_prev_ = 0u;
        self.pad_curr_ = vise::luau::current_pad_state().buttons;
    }
    const bool pressed = (self.pad_curr_ & mask) != 0u && (self.pad_prev_ & mask) == 0u;
    lua_pushboolean(vm, pressed ? 1 : 0);
    return 1;
}

int Script::input_pad_axis(lua_State* vm)
{
    const std::string_view name = check_lua_pad_name(vm, 1);
    const int axis = vise::luau::resolve_pad_axis(name);
    if (axis < 0)
        script(vm).warn_unknown_input_name("axis", name);
    vise::luau::request_pad_polling();
    const double value =
        axis < 0 ? 0.0
                 : static_cast<double>(
                       vise::luau::current_pad_state().axes[static_cast<std::size_t>(axis)]);
    lua_pushnumber(vm, value);
    return 1;
}

int Script::input_pad_type(lua_State* vm)
{
    vise::luau::request_pad_polling();
    const std::string_view kind = vise::luau::current_pad_type();
    lua_pushlstring(vm, kind.data(), kind.size());
    return 1;
}

int Script::input_pad_name(lua_State* vm)
{
    vise::luau::request_pad_polling();
    const std::string_view name = vise::luau::current_pad_name();
    if (name.empty()) {
        lua_pushnil(vm);
    } else {
        lua_pushlstring(vm, name.data(), name.size());
    }
    return 1;
}

int Script::input_pad_backend(lua_State* vm)
{
    vise::luau::request_pad_polling();
    const std::string_view backend = vise::luau::current_pad_backend();
    lua_pushlstring(vm, backend.data(), backend.size());
    return 1;
}

namespace {

std::string_view check_export_name(lua_State* vm, int idx)
{
    std::size_t len = 0;
    const char* ptr = luaL_checklstring(vm, idx, &len);
    const std::string_view name(ptr, len);
    if (name.empty() || name.size() > max_export_name_bytes ||
        name.find('\0') != std::string_view::npos) {
        luaL_argerror(vm, idx, "export name must be 1..128 bytes without NUL");
    }
    return name;
}

} // namespace

int Script::exports_provide(lua_State* vm)
{
    auto& self = script(vm);
    const std::string_view name = check_export_name(vm, 1);
    luaL_checktype(vm, 2, LUA_TFUNCTION);
    if (!self.event_bus_)
        luaL_errorL(vm, "vise.exports unavailable");

    const int fn_ref = lua_ref(vm, 2);
    int replaced_ref = LUA_NOREF;
    std::string taken_by;
    const auto result = self.event_bus_->provide(&self, self.display_name(), std::string(name),
                                                 fn_ref, !self.loading_, replaced_ref, taken_by);
    if (result != EventBus::ProvideResult::ok) {
        lua_unref(vm, fn_ref);
        if (result == EventBus::ProvideResult::limit)
            luaL_errorL(vm, "vise.exports.provide: limit of %d names per script reached",
                        static_cast<int>(max_exports_per_script));
        luaL_errorL(vm, "vise.exports.provide: '%.*s' is already provided by %s",
                    static_cast<int>(name.size()), name.data(), taken_by.c_str());
    }
    if (replaced_ref != LUA_NOREF)
        lua_unref(vm, replaced_ref);
    return 0;
}

int Script::exports_revoke(lua_State* vm)
{
    auto& self = script(vm);
    const std::string_view name = check_export_name(vm, 1);
    const int ref = self.event_bus_ ? self.event_bus_->revoke(&self, name) : LUA_NOREF;
    if (ref != LUA_NOREF)
        lua_unref(vm, ref);
    lua_pushboolean(vm, ref != LUA_NOREF ? 1 : 0);
    return 1;
}

int Script::exports_has(lua_State* vm)
{
    auto& self = script(vm);
    const std::string_view name = check_export_name(vm, 1);
    const bool found = self.event_bus_ && self.event_bus_->find_export(name, &self) != nullptr;
    lua_pushboolean(vm, found ? 1 : 0);
    return 1;
}

int Script::exports_list(lua_State* vm)
{
    auto& self = script(vm);
    const auto names = self.event_bus_ ? self.event_bus_->export_names() : std::vector<std::string>{};
    lua_createtable(vm, static_cast<int>(names.size()), 0);
    for (std::size_t i = 0; i < names.size(); ++i) {
        lua_pushlstring(vm, names[i].data(), names[i].size());
        lua_rawseti(vm, -2, static_cast<int>(i + 1u));
    }
    return 1;
}

int Script::exports_call(lua_State* vm)
{
    auto& self = script(vm);
    const std::string_view name = check_export_name(vm, 1);
    if (!self.event_bus_)
        luaL_errorL(vm, "vise.exports unavailable");
    const auto* entry = self.event_bus_->find_export(name, &self);
    if (!entry)
        luaL_errorL(vm, "vise.exports.call: no script provides '%.*s'",
                    static_cast<int>(name.size()), name.data());
    if (self.event_bus_->export_call_depth() >= max_export_call_depth)
        luaL_errorL(vm, "vise.exports.call('%.*s'): call depth limit of %d reached",
                    static_cast<int>(name.size()), name.data(),
                    static_cast<int>(max_export_call_depth));
    Script* callee = entry->owner;
    const int fn_ref = entry->fn_ref;

    const int arg_count = lua_gettop(vm) - 1;
    if (arg_count > static_cast<int>(max_export_args))
        luaL_errorL(vm, "vise.exports.call: at most %d arguments", static_cast<int>(max_export_args));
    // One value limit for all the arguments together: a table passed twice is copied twice.
    std::vector<vise::luau::DataValue> args(static_cast<std::size_t>(arg_count));
    std::size_t nodes = 0;
    for (int i = 0; i < arg_count; ++i) {
        const char* err_msg = nullptr;
        if (!lua_to_data_value(vm, i + 2, args[static_cast<std::size_t>(i)], 0u, nodes,
                               vise::luau::max_storage_value_nodes,
                               vise::luau::max_data_string_bytes, err_msg)) {
            luaL_argerror(vm, i + 2, err_msg ? err_msg : "cannot pass this value");
        }
    }

    std::vector<vise::luau::DataValue> results;
    std::string error;
    bool ok = false;
    {
        struct DepthGuard {
            std::size_t& depth;
            explicit DepthGuard(std::size_t& d) noexcept : depth(d) { ++depth; }
            ~DepthGuard() noexcept { --depth; }
        } guard(self.event_bus_->export_call_depth());
        // Natives work in the provided function when they would work for the caller: in a
        // tick handler, timer or event callback, not during init or from a UI callback.
        const bool allow_natives = (self.ui_bridge_active_ == nullptr) &&
                                   (self.current_ != nullptr || self.in_tick_event_);
        ok = callee->invoke_export(fn_ref, args, results, error, allow_natives,
                                   callee == &self);
    }
    if (!ok) {
        const std::size_t shown = std::min(error.size(), max_export_error_bytes);
        // An error from a nested call already names the call that failed: pass it on as is.
        if (error.find("vise.exports.call(") != std::string::npos)
            luaL_errorL(vm, "%.*s", static_cast<int>(shown), error.data());
        luaL_errorL(vm, "vise.exports.call('%.*s') failed: %.*s", static_cast<int>(name.size()),
                    name.data(), static_cast<int>(shown), error.data());
    }
    luaL_checkstack(vm, static_cast<int>(results.size()) + 4, "vise.exports.call results");
    for (const auto& value : results)
        push_data_value(vm, value);
    return static_cast<int>(results.size());
}

int Script::call_export_trampoline(lua_State* vm)
{
    auto& ctx = *static_cast<ExportCallContext*>(lua_touserdata(vm, 1));
    const int base = lua_gettop(vm);
    lua_getref(vm, ctx.fn_ref);
    luaL_checkstack(vm, static_cast<int>(ctx.args->size()) + 4, "vise.exports arguments");
    for (const auto& arg : *ctx.args)
        push_data_value(vm, arg);
    lua_call(vm, static_cast<int>(ctx.args->size()), LUA_MULTRET);
    const int count = lua_gettop(vm) - base;
    if (count > static_cast<int>(max_export_results)) {
        ctx.error = "it returned more than " + std::to_string(max_export_results) + " values";
        return 0;
    }
    // One value limit for all the results together: a table returned twice is copied twice.
    ctx.results->assign(static_cast<std::size_t>(count), vise::luau::DataValue(nullptr));
    std::size_t nodes = 0;
    for (int i = 0; i < count; ++i) {
        const char* err_msg = nullptr;
        if (!lua_to_data_value(vm, base + 1 + i, (*ctx.results)[static_cast<std::size_t>(i)], 0u,
                               nodes, vise::luau::max_storage_value_nodes,
                               vise::luau::max_data_string_bytes, err_msg)) {
            ctx.error = "return value " + std::to_string(i + 1) + ": " +
                        (err_msg ? err_msg : "cannot pass this value");
            break;
        }
    }
    return 0;
}

bool Script::invoke_export(int fn_ref, const std::vector<vise::luau::DataValue>& args,
                           std::vector<vise::luau::DataValue>& results, std::string& error,
                           bool allow_natives, bool same_script)
{
    if (!vm_ || fn_ref == LUA_NOREF) {
        error = "the providing script is not running";
        return false;
    }
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    const unsigned prev_interrupts = interrupts_;
    const bool prev_alloc_denied = allocation_denied_;
    if (!same_script)
        reset_execution();
    in_tick_event_ = allow_natives;

    ExportCallContext ctx{fn_ref, &args, &results, {}};
    ++export_calls_;
    const int status = lua_cpcall(vm, call_export_trampoline, &ctx);
    --export_calls_;
    in_tick_event_ = prev_in_tick_event;
    if (status != LUA_OK) {
        if (allocation_denied_) {
            error = "Luau VM memory budget exceeded";
        } else if (lua_type(vm, -1) == LUA_TSTRING) {
            std::size_t length = 0;
            const char* text = lua_tolstring(vm, -1, &length);
            error.assign(text, length);
        } else {
            error = std::string("it raised a ") + luaL_typename(vm, -1) +
                    " instead of a message (pass a string to error())";
        }
    } else {
        error = std::move(ctx.error);
    }
    lua_settop(vm, saved_top);
    if (!same_script) {
        interrupts_ = prev_interrupts;
        allocation_denied_ = prev_alloc_denied;
    }
    return status == LUA_OK && error.empty();
}

int Script::events_on(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t name_len = 0;
    const char* name_ptr = luaL_checklstring(vm, 1, &name_len);
    const std::string_view name(name_ptr, name_len);
    if (name.empty() || name.size() > max_event_name_bytes ||
        name.find('\0') != std::string_view::npos) {
        luaL_argerror(vm, 1, "event name must be 1..128 bytes without NUL");
    }
    luaL_checktype(vm, 2, LUA_TFUNCTION);

    if (!self.event_bus_)
        luaL_errorL(vm, "vise.events unavailable");

    const int fn_ref = lua_ref(vm, 2);
    const uint64_t token =
        self.event_bus_->subscribe(&self, std::string(name), fn_ref, !self.loading_);
    if (token == 0u) {
        lua_unref(vm, fn_ref);
        luaL_errorL(vm, "Luau event subscription limit exceeded");
    }
    lua_pushnumber(vm, static_cast<double>(token));
    return 1;
}

int Script::events_off(lua_State* vm)
{
    auto& self = script(vm);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || std::trunc(raw) != raw ||
        raw > 9007199254740992.0 || !self.event_bus_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const bool removed =
        self.event_bus_->unsubscribe(&self, static_cast<uint64_t>(raw), self.vm_.get());
    lua_pushboolean(vm, removed ? 1 : 0);
    return 1;
}

void Script::forward_event_to_host(std::string_view name,
                                   const vise::luau::DataValue& payload) const noexcept
{
    if (!host_.has_events() || name.empty() || name == "*")
        return;
    try {
        if (payload.is_null()) {
            (void)host_.emit_event(name, {}, VISE_EVENT_EMIT_EXCLUDE_SELF);
            return;
        }
        std::string json;
        if (!vise::luau::serialize_json(payload, json, VISE_EVENT_MAX_PAYLOAD_BYTES)) {
            host_.log(VISE_LOG_WARN,
                      "Luau event '" + std::string(name) +
                          "' exceeded host payload limit; not forwarded to native plugins");
            return;
        }
        (void)host_.emit_event(name, json, VISE_EVENT_EMIT_EXCLUDE_SELF);
    } catch (...) {
        host_.log(VISE_LOG_WARN, "Failed to forward Luau event to host event bus");
    }
}

int Script::events_emit(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t name_len = 0;
    const char* name_ptr = luaL_checklstring(vm, 1, &name_len);
    const std::string_view name(name_ptr, name_len);
    if (name.empty() || name.size() > max_event_name_bytes ||
        name.find('\0') != std::string_view::npos) {
        luaL_argerror(vm, 1, "event name must be 1..128 bytes without NUL");
    }
    if (!self.event_bus_)
        luaL_errorL(vm, "vise.events unavailable");
    if (self.event_bus_->emit_depth() >= max_event_emit_depth)
        luaL_errorL(vm, "vise.events.emit recursion limit exceeded");

    vise::luau::DataValue payload(nullptr);
    if (!lua_isnoneornil(vm, 2)) {
        std::size_t nodes = 0;
        const char* err_msg = nullptr;
        if (!lua_to_data_value(vm, 2, payload, 0u, nodes, vise::luau::max_data_nodes,
                               vise::luau::max_event_string_bytes, err_msg)) {
            luaL_argerror(vm, 2, err_msg ? err_msg : "invalid event payload");
        }
    }

    if (self.loading_) {
        const std::size_t self_delivered =
            self.event_bus_->emit(&self, name, payload, false, true, false);
        if (self.init_events_.size() < max_init_queued_events)
            self.init_events_.push_back({std::string(name), std::move(payload)});
        lua_pushnumber(vm, static_cast<double>(self_delivered));
        return 1;
    }

    const bool allow_natives =
        (self.ui_bridge_active_ == nullptr) && (self.current_ != nullptr || self.in_tick_event_);
    const std::size_t delivered =
        self.event_bus_->emit(&self, name, payload, allow_natives, false, false);
    self.forward_event_to_host(name, payload);
    lua_pushnumber(vm, static_cast<double>(delivered));
    return 1;
}

int Script::schedule_timer(lua_State* vm, double delay_ms, double interval_ms, bool repeating)
{
    if (active_timer_count() >= max_timers_per_script)
        luaL_errorL(vm, "Luau timer limit exceeded");

    const int fn_ref = lua_ref(vm, 2);
    const uint64_t id = ++next_timer_id_;
    timers_.push_back({id, fn_ref, delay_ms, interval_ms, repeating, false});
    lua_pushnumber(vm, static_cast<double>(id));
    return 1;
}

void Script::compact_timers() noexcept
{
    std::erase_if(timers_, [](const Timer& timer) {
        return timer.cancelled || timer.fn_ref == LUA_NOREF;
    });
}

int Script::timer_after(lua_State* vm)
{
    auto& self = script(vm);
    const double delay_ms = luaL_checknumber(vm, 1);
    if (!std::isfinite(delay_ms) || delay_ms < 0.0 || delay_ms > max_timer_delay_ms)
        luaL_argerror(vm, 1, "delay_ms must be a finite number between 0 and 86400000");
    luaL_checktype(vm, 2, LUA_TFUNCTION);
    return self.schedule_timer(vm, delay_ms, 0.0, false);
}

int Script::timer_every(lua_State* vm)
{
    auto& self = script(vm);
    double interval_ms = luaL_checknumber(vm, 1);
    if (!std::isfinite(interval_ms) || interval_ms < 0.0 || interval_ms > max_timer_delay_ms)
        luaL_argerror(vm, 1, "interval_ms must be a finite number between 0 and 86400000");
    luaL_checktype(vm, 2, LUA_TFUNCTION);
    if (interval_ms < min_timer_interval_ms)
        interval_ms = min_timer_interval_ms;
    return self.schedule_timer(vm, interval_ms, interval_ms, true);
}

int Script::timer_cancel(lua_State* vm)
{
    auto& self = script(vm);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || std::trunc(raw) != raw ||
        raw > 9007199254740992.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto target_id = static_cast<uint64_t>(raw);
    for (auto& timer : self.timers_) {
        if (timer.id == target_id && !timer.cancelled && timer.fn_ref != LUA_NOREF) {
            const int ref = timer.fn_ref;
            timer.fn_ref = LUA_NOREF;
            timer.cancelled = true;
            if (self.vm_)
                lua_unref(self.vm_.get(), ref);
            if (!self.iterating_timers_)
                self.compact_timers();
            lua_pushboolean(vm, 1);
            return 1;
        }
    }
    lua_pushboolean(vm, 0);
    return 1;
}

int Script::timer_clear(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t cancelled_count = 0;
    for (auto& timer : self.timers_) {
        if (!timer.cancelled && timer.fn_ref != LUA_NOREF) {
            const int ref = timer.fn_ref;
            timer.fn_ref = LUA_NOREF;
            timer.cancelled = true;
            if (self.vm_)
                lua_unref(self.vm_.get(), ref);
            ++cancelled_count;
        }
    }
    if (!self.iterating_timers_)
        self.timers_.clear();
    lua_pushnumber(vm, static_cast<double>(cancelled_count));
    return 1;
}

int Script::storage_get(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t key_len = 0;
    const char* key_ptr = luaL_checklstring(vm, 1, &key_len);
    const std::string_view key(key_ptr, key_len);
    if (!vise::luau::is_valid_storage_key(key))
        luaL_argerror(vm, 1, "storage key must be 1..128 bytes without NUL");
    if (!self.storage_) {
        lua_pushnil(vm);
        return 1;
    }
    const vise::luau::DataValue* value = self.storage_->get(key);
    if (!value) {
        lua_pushnil(vm);
        return 1;
    }
    push_data_value(vm, *value);
    return 1;
}

int Script::storage_set(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t key_len = 0;
    const char* key_ptr = luaL_checklstring(vm, 1, &key_len);
    const std::string_view key(key_ptr, key_len);
    if (!vise::luau::is_valid_storage_key(key))
        luaL_argerror(vm, 1, "storage key must be 1..128 bytes without NUL");
    if (!self.storage_ || self.storage_frozen_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    if (lua_isnoneornil(vm, 2)) {
        const bool ok = (self.storage_->get(key) == nullptr) || self.storage_->remove(key);
        lua_pushboolean(vm, ok ? 1 : 0);
        return 1;
    }
    vise::luau::DataValue value;
    std::size_t nodes = 0;
    const char* err_msg = nullptr;
    if (!lua_to_data_value(vm, 2, value, 0u, nodes, vise::luau::max_storage_value_nodes,
                           vise::luau::max_data_string_bytes, err_msg))
        luaL_argerror(vm, 2, err_msg ? err_msg : "invalid storage value");
    if (vise::luau::contains_nul_string(value))
        luaL_argerror(vm, 2, "strings in vise.storage cannot hold NUL bytes (\\0)");

    const bool ok = self.storage_->set(key, std::move(value));
    lua_pushboolean(vm, ok ? 1 : 0);
    return 1;
}

int Script::storage_remove(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t key_len = 0;
    const char* key_ptr = luaL_checklstring(vm, 1, &key_len);
    const std::string_view key(key_ptr, key_len);
    if (!vise::luau::is_valid_storage_key(key))
        luaL_argerror(vm, 1, "storage key must be 1..128 bytes without NUL");
    const bool removed =
        (self.storage_ && !self.storage_frozen_) ? self.storage_->remove(key) : false;
    lua_pushboolean(vm, removed ? 1 : 0);
    return 1;
}

int Script::storage_clear(lua_State* vm)
{
    auto& self = script(vm);
    const bool ok = (self.storage_ && !self.storage_frozen_) ? self.storage_->clear() : false;
    lua_pushboolean(vm, ok ? 1 : 0);
    return 1;
}

int Script::storage_keys(lua_State* vm)
{
    auto& self = script(vm);
    if (!self.storage_) {
        lua_createtable(vm, 0, 0);
        return 1;
    }
    const auto keys = self.storage_->keys();
    lua_createtable(vm, static_cast<int>(keys.size()), 0);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        lua_pushlstring(vm, keys[i].data(), keys[i].size());
        lua_rawseti(vm, -2, static_cast<int>(i + 1u));
    }
    return 1;
}

int Script::menu_sync(lua_State* vm)
{
    std::size_t len = 0;
    const char* text = luaL_checklstring(vm, 1, &len);
    auto& self = script(vm);
    self.menu_publisher_ = true;
    bool ok = false;
    try {
        using namespace vise::luau;
        DataValue root;
        if (!self.unloading_ && parse_json({text, len}, root, max_menu_bridge_bytes) &&
            root.is_object()) {
            auto& fields = std::get<DataObject>(root.value);
            const auto it = fields.find("menus");
            if (it != fields.end() && it->second.is_array()) {
                auto& pages = std::get<DataArray>(it->second.value);
                ok = self.menus_.update(self.chunk_, pages, self.loading_);
                if (ok && self.loading_)
                    self.pending_pages_ = std::move(pages);
            }
        }
    } catch (...) {
        ok = false;
    }
    lua_pushboolean(vm, ok ? 1 : 0);
    return 1;
}

int Script::menu_poll_cmd(lua_State* vm)
{
    const auto& self = script(vm);
    const auto cmd = vise::luau::read_menu_bridge_cmd_json();
    // Read-only listeners and initial stale-click snapshots see the raw mailbox.
    // Once live, publishers only receive commands for pages they actually own.
    if (!cmd || (self.menu_publisher_ && !self.loading_ &&
                 !self.menus_.accepts(self.chunk_, *cmd))) {
        lua_pushnil(vm);
        return 1;
    }
    lua_pushlstring(vm, cmd->data(), cmd->size());
    return 1;
}

const vise_luau_ui_bridge_v1& Script::require_ui_bridge(lua_State* vm, const char* fn_name) const
{
    if (!ui_bridge_active_)
        luaL_errorL(vm, "vise.ui.%s requires an active UI callback", fn_name);
    return *ui_bridge_active_;
}

const vise_luau_ui_bridge_v1* Script::bound_ui_bridge() const noexcept
{
    if (ui_bridge_slot_ == nullptr || !ui_bridge_slot_->has_value())
        return nullptr;
    return &ui_bridge_slot_->value();
}

bool ui_bridge_has(const vise_luau_ui_bridge_v1& bridge, std::size_t offset, std::size_t width)
{
    return static_cast<std::size_t>(bridge.size) >= offset + width;
}

int Script::ui_available(lua_State* vm)
{
    const auto& self = script(vm);
    const bool available = self.ui_bridge_slot_ != nullptr && self.ui_bridge_slot_->has_value();
    lua_pushboolean(vm, available ? 1 : 0);
    return 1;
}

int Script::ui_on_menu(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (!self.loading_)
        luaL_errorL(vm, "register UI menu handlers during initialization");
    if (self.menu_handler_count_ == self.menu_handlers_.size())
        luaL_errorL(vm, "Luau UI handler limit exceeded");

    self.menu_handlers_[self.menu_handler_count_++] = lua_ref(vm, 1);
    return 0;
}

int Script::ui_on_hud(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (!self.loading_)
        luaL_errorL(vm, "register UI HUD handlers during initialization");
    if (self.hud_handler_count_ == self.hud_handlers_.size())
        luaL_errorL(vm, "Luau UI handler limit exceeded");

    self.hud_handlers_[self.hud_handler_count_++] = lua_ref(vm, 1);
    return 0;
}

int Script::ui_window(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "window");
    const char* title = luaL_checkstring(vm, 1);
    luaL_checktype(vm, 2, LUA_TFUNCTION);

    float x = -1.0f;
    float y = -1.0f;
    float w = -1.0f;
    float h = -1.0f;
    uint32_t flags = VISE_LUAU_UI_WINDOW_NONE;
    bool has_bg = false;
    std::array<float, 4> bg{0.0f, 0.0f, 0.0f, 1.0f};

    if (!lua_isnoneornil(vm, 3)) {
        luaL_checktype(vm, 3, LUA_TTABLE);
        x = read_opt_table_float(vm, 3, "x", x);
        y = read_opt_table_float(vm, 3, "y", y);
        w = read_opt_table_float(vm, 3, "w", w);
        h = read_opt_table_float(vm, 3, "h", h);
        if (read_opt_table_bool(vm, 3, "no_title"))
            flags |= VISE_LUAU_UI_WINDOW_NO_TITLE;
        if (read_opt_table_bool(vm, 3, "no_resize"))
            flags |= VISE_LUAU_UI_WINDOW_NO_RESIZE;
        if (read_opt_table_bool(vm, 3, "no_move"))
            flags |= VISE_LUAU_UI_WINDOW_NO_MOVE;
        if (read_opt_table_bool(vm, 3, "no_bg"))
            flags |= VISE_LUAU_UI_WINDOW_NO_BG;
        if (read_opt_table_bool(vm, 3, "auto_resize"))
            flags |= VISE_LUAU_UI_WINDOW_AUTO_RESIZE;
        has_bg = read_opt_bg_color(vm, 3, bg);
    }

    const int depth_before_bg = self.color_stack_depth_;
    bool pushed_bg = false;
    if (has_bg && bridge.push_color) {
        if (self.color_stack_depth_ >= color_stack_limit)
            luaL_errorL(vm, "UI color stack overflow");
        bridge.push_color(bridge.ctx, VISE_LUAU_UI_COLOR_WINDOW_BG, bg[0], bg[1], bg[2], bg[3]);
        ++self.color_stack_depth_;
        pushed_bg = true;
    }

    const int depth_after_bg = self.color_stack_depth_;
    const int font_depth_before_window = self.font_stack_depth_;
    const int clip_depth_before_window = self.clip_stack_depth_;
    const int open =
        bridge.begin_window ? bridge.begin_window(bridge.ctx, title, x, y, w, h, flags) : 0;

    int status = LUA_OK;
    if (open != 0) {
        const int saved_floor = self.color_stack_floor_;
        const int saved_font_floor = self.font_stack_floor_;
        const int saved_clip_floor = self.clip_stack_floor_;
        self.color_stack_floor_ = depth_after_bg;
        self.font_stack_floor_ = font_depth_before_window;
        self.clip_stack_floor_ = clip_depth_before_window;
        lua_pushvalue(vm, 2);
        status = lua_pcall(vm, 0, 0, 0);
        self.color_stack_floor_ = saved_floor;
        self.font_stack_floor_ = saved_font_floor;
        self.clip_stack_floor_ = saved_clip_floor;
    }

    if (self.clip_stack_depth_ > clip_depth_before_window) {
        const int leaked_clips = self.clip_stack_depth_ - clip_depth_before_window;
        if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_clip_rect),
                          sizeof(bridge.pop_clip_rect)) &&
            bridge.pop_clip_rect != nullptr) {
            for (int i = 0; i < leaked_clips; ++i)
                bridge.pop_clip_rect(bridge.ctx);
        }
        self.clip_stack_depth_ = clip_depth_before_window;
    }

    if (self.font_stack_depth_ > font_depth_before_window) {
        const int leaked_fonts = self.font_stack_depth_ - font_depth_before_window;
        if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_font),
                          sizeof(bridge.pop_font)) &&
            bridge.pop_font != nullptr) {
            for (int i = 0; i < leaked_fonts; ++i)
                bridge.pop_font(bridge.ctx);
        }
        self.font_stack_depth_ = font_depth_before_window;
    }

    if (self.color_stack_depth_ > depth_after_bg) {
        const int leaked = self.color_stack_depth_ - depth_after_bg;
        if (bridge.pop_color)
            bridge.pop_color(bridge.ctx, leaked);
        self.color_stack_depth_ = depth_after_bg;
    }

    if (bridge.begin_window && bridge.end_window)
        bridge.end_window(bridge.ctx);

    if (pushed_bg && self.color_stack_depth_ > depth_before_bg) {
        if (bridge.pop_color)
            bridge.pop_color(bridge.ctx, 1);
        --self.color_stack_depth_;
    }

    if (status != LUA_OK)
        lua_error(vm);
    return 0;
}

int Script::ui_text(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "text");
    const char* text = luaL_checkstring(vm, 1);
    if (bridge.text)
        bridge.text(bridge.ctx, text);
    return 0;
}

int Script::ui_button(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "button");
    const char* label = luaL_checkstring(vm, 1);
    const int clicked = bridge.button ? bridge.button(bridge.ctx, label) : 0;
    lua_pushboolean(vm, clicked != 0 ? 1 : 0);
    return 1;
}

int Script::ui_checkbox(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "checkbox");
    const char* label = luaL_checkstring(vm, 1);
    int checked = luaL_checkboolean(vm, 2) != 0 ? 1 : 0;
    const int changed = bridge.checkbox ? bridge.checkbox(bridge.ctx, label, &checked) : 0;
    lua_pushboolean(vm, checked != 0 ? 1 : 0);
    lua_pushboolean(vm, changed != 0 ? 1 : 0);
    return 2;
}

int Script::ui_slider_float(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "slider_float");
    const char* label = luaL_checkstring(vm, 1);
    float value = check_finite_float(vm, 2, "slider_float value must be finite");
    const float min_v = check_finite_float(vm, 3, "slider_float min must be finite");
    const float max_v = check_finite_float(vm, 4, "slider_float max must be finite");
    const int changed =
        bridge.slider_float ? bridge.slider_float(bridge.ctx, label, &value, min_v, max_v) : 0;
    lua_pushnumber(vm, static_cast<double>(value));
    lua_pushboolean(vm, changed != 0 ? 1 : 0);
    return 2;
}

int Script::ui_slider_int(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "slider_int");
    const char* label = luaL_checkstring(vm, 1);
    const double val_d = luaL_checknumber(vm, 2);
    const double min_d = luaL_checknumber(vm, 3);
    const double max_d = luaL_checknumber(vm, 4);
    constexpr double kMinInt = static_cast<double>(std::numeric_limits<int>::min());
    constexpr double kMaxInt = static_cast<double>(std::numeric_limits<int>::max());
    if (!std::isfinite(val_d) || val_d < kMinInt || val_d > kMaxInt)
        luaL_argerror(vm, 2, "slider_int value out of range");
    if (!std::isfinite(min_d) || min_d < kMinInt || min_d > kMaxInt)
        luaL_argerror(vm, 3, "slider_int min out of range");
    if (!std::isfinite(max_d) || max_d < kMinInt || max_d > kMaxInt)
        luaL_argerror(vm, 4, "slider_int max out of range");

    int value = static_cast<int>(val_d);
    const int min_v = static_cast<int>(min_d);
    const int max_v = static_cast<int>(max_d);
    const int changed =
        bridge.slider_int ? bridge.slider_int(bridge.ctx, label, &value, min_v, max_v) : 0;
    lua_pushnumber(vm, static_cast<double>(value));
    lua_pushboolean(vm, changed != 0 ? 1 : 0);
    return 2;
}

int Script::ui_separator(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "separator");
    if (bridge.separator)
        bridge.separator(bridge.ctx);
    return 0;
}

int Script::ui_same_line(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "same_line");
    if (bridge.same_line)
        bridge.same_line(bridge.ctx);
    return 0;
}

int Script::ui_push_color(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "push_color");
    const uint32_t target = parse_ui_color_target(vm, 1);
    const float r = check_finite_float(vm, 2, "color r must be finite");
    const float g = check_finite_float(vm, 3, "color g must be finite");
    const float b = check_finite_float(vm, 4, "color b must be finite");
    const float a = check_finite_float(vm, 5, "color a must be finite");
    if (self.color_stack_depth_ >= color_stack_limit)
        luaL_errorL(vm, "UI color stack overflow");
    if (bridge.push_color) {
        bridge.push_color(bridge.ctx, target, r, g, b, a);
        ++self.color_stack_depth_;
    }
    return 0;
}

int Script::ui_pop_color(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "pop_color");
    int count = 1;
    if (!lua_isnoneornil(vm, 1)) {
        const double num = luaL_checknumber(vm, 1);
        if (!std::isfinite(num) || std::trunc(num) != num || num < 0.0 ||
            num > static_cast<double>(color_stack_limit)) {
            luaL_argerror(vm, 1, "pop_color count must be a non-negative integer");
        }
        count = static_cast<int>(num);
    }
    const int available = std::max(0, self.color_stack_depth_ - self.color_stack_floor_);
    const int to_pop = std::min(count, available);
    if (to_pop > 0 && bridge.pop_color) {
        bridge.pop_color(bridge.ctx, to_pop);
        self.color_stack_depth_ -= to_pop;
    }
    return 0;
}

int Script::ui_draw_rect(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_rect");
    const float x = check_finite_float(vm, 1, "draw_rect x must be finite");
    const float y = check_finite_float(vm, 2, "draw_rect y must be finite");
    const float w = check_finite_float(vm, 3, "draw_rect w must be finite");
    const float h = check_finite_float(vm, 4, "draw_rect h must be finite");
    const float r = check_finite_float(vm, 5, "draw_rect r must be finite");
    const float g = check_finite_float(vm, 6, "draw_rect g must be finite");
    const float b = check_finite_float(vm, 7, "draw_rect b must be finite");
    const float a = check_finite_float(vm, 8, "draw_rect a must be finite");
    const float rounding = opt_finite_float(vm, 9, 0.0f, "draw_rect rounding must be finite");
    if (bridge.draw_rect)
        bridge.draw_rect(bridge.ctx, x, y, w, h, r, g, b, a, rounding);
    return 0;
}

int Script::ui_draw_text(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_text");
    const float x = check_finite_float(vm, 1, "draw_text x must be finite");
    const float y = check_finite_float(vm, 2, "draw_text y must be finite");
    const char* text = luaL_checkstring(vm, 3);
    const float r = check_finite_float(vm, 4, "draw_text r must be finite");
    const float g = check_finite_float(vm, 5, "draw_text g must be finite");
    const float b = check_finite_float(vm, 6, "draw_text b must be finite");
    const float a = check_finite_float(vm, 7, "draw_text a must be finite");
    uint32_t font_id = 0u;
    if (!lua_isnoneornil(vm, 8)) {
        const double id = luaL_checknumber(vm, 8);
        if (!std::isfinite(id) || std::trunc(id) != id || id < 0.0 || id > 4294967295.0)
            luaL_argerror(vm, 8, "draw_text font_id must be a non-negative integer");
        font_id = static_cast<uint32_t>(id);
    }
    if (font_id != 0u &&
        ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, draw_text_ex),
                      sizeof(bridge.draw_text_ex)) &&
        bridge.draw_text_ex != nullptr) {
        bridge.draw_text_ex(bridge.ctx, x, y, text, r, g, b, a, font_id);
    } else if (bridge.draw_text) {
        bridge.draw_text(bridge.ctx, x, y, text, r, g, b, a);
    }
    return 0;
}

int Script::ui_draw_line(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_line");
    const float x1 = check_finite_float(vm, 1, "draw_line x1 must be finite");
    const float y1 = check_finite_float(vm, 2, "draw_line y1 must be finite");
    const float x2 = check_finite_float(vm, 3, "draw_line x2 must be finite");
    const float y2 = check_finite_float(vm, 4, "draw_line y2 must be finite");
    const float r = check_finite_float(vm, 5, "draw_line r must be finite");
    const float g = check_finite_float(vm, 6, "draw_line g must be finite");
    const float b = check_finite_float(vm, 7, "draw_line b must be finite");
    const float a = check_finite_float(vm, 8, "draw_line a must be finite");
    const float thickness = opt_finite_float(vm, 9, 1.0f, "draw_line thickness must be finite");
    if (bridge.draw_line)
        bridge.draw_line(bridge.ctx, x1, y1, x2, y2, r, g, b, a, thickness);
    return 0;
}

int Script::ui_draw_image(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "draw_image");
    std::size_t length = 0;
    const char* path = luaL_checklstring(vm, 1, &length);
    if (length == 0 || length > 1024)
        luaL_errorL(vm, "draw_image path must be 1 to 1024 bytes");
    if (std::memchr(path, '\0', length) != nullptr)
        luaL_errorL(vm, "draw_image path must not contain NUL bytes");
    const std::string_view path_view(path, length);
    std::string resolved_path;
    if (self.package() && path_view.starts_with("@/")) {
        const auto asset = self.package_asset(path_view);
        if (!asset) {
            // A package path that leaves the package draws nothing; the
            // declared Boolean result still tells the caller so.
            lua_pushboolean(vm, 0);
            return 1;
        }
        const std::u8string utf8 = asset->u8string();
        resolved_path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        path = resolved_path.c_str();
    }
    const float x = check_finite_float(vm, 2, "draw_image x must be finite");
    const float y = check_finite_float(vm, 3, "draw_image y must be finite");
    const float w = check_finite_float(vm, 4, "draw_image w must be finite");
    const float h = check_finite_float(vm, 5, "draw_image h must be finite");
    const float r = check_finite_float(vm, 6, "draw_image r must be finite");
    const float g = check_finite_float(vm, 7, "draw_image g must be finite");
    const float b = check_finite_float(vm, 8, "draw_image b must be finite");
    const float a = check_finite_float(vm, 9, "draw_image a must be finite");
    const bool drawn = (bridge.draw_image != nullptr) &&
        bridge.draw_image(bridge.ctx, path, x, y, w, h, r, g, b, a) != 0;
    lua_pushboolean(vm, drawn ? 1 : 0);
    return 1;
}

bool Script::report(lua_State* vm, std::string_view phase)
{
    host_.log(VISE_LOG_ERROR, phase);
    bool traced = false;
    if (allocation_denied_) {
        host_.log(VISE_LOG_ERROR, "Luau VM memory budget exceeded");
    } else if (lua_type(vm, -1) == LUA_TSTRING) {
        std::size_t length = 0;
        const char* text = lua_tolstring(vm, -1, &length);
        const std::string_view message(text, length);
        host_.log(VISE_LOG_ERROR, message.substr(0, std::min(length, log_length)));
        if (!budget_trace_.empty() &&
            message.find(budget_exceeded_message) != std::string_view::npos) {
            host_.log(VISE_LOG_ERROR, "a callback ran past " + std::to_string(interrupt_limit) +
                                          " steps; split long work across ticks with "
                                          "vise.wait(0) or vise.timer.after");
            log_trace(budget_trace_);
            traced = true;
        }
    }
    budget_trace_.clear();
    return traced;
}

void Script::log_trace(std::string_view trace)
{
    while (!trace.empty()) {
        const std::size_t end = std::min(trace.find('\n'), trace.size());
        if (end > 0)
            host_.log(VISE_LOG_ERROR, "  at " + std::string(trace.substr(0, end)));
        trace.remove_prefix(std::min(end + 1, trace.size()));
    }
}

void Script::publish_init_logs() const noexcept
{
    for (std::size_t i = 0; i < init_log_count_; ++i) {
        const auto& line = init_logs_[i];
        host_.log(VISE_LOG_INFO, std::string_view(line.text.data(), line.length));
    }
}

int Script::prepare_thread(lua_State* parent)
{
    auto& handler = *static_cast<Handler*>(lua_touserdata(parent, 1));
    auto* thread = lua_newthread(parent);
    handler.thread_ref = lua_ref(parent, -1);
    handler.thread = thread;
    lua_getref(thread, handler.function);
    return 0;
}

void Script::release_thread(Handler& handler)
{
    if (handler.thread_ref != LUA_NOREF)
        lua_unref(vm_.get(), handler.thread_ref);
    handler.thread_ref = LUA_NOREF;
    handler.thread = nullptr;
    handler.remaining = 0;
}

void Script::step(Handler& handler, double dt)
{
    if (handler.function == LUA_NOREF)
        return;
    if (handler.remaining > dt) {
        handler.remaining -= dt;
        return;
    }
    handler.remaining = 0;

    reset_execution();
    auto* parent = vm_.get();
    const bool starting = handler.thread == nullptr;
    if (starting && lua_cpcall(parent, prepare_thread, &handler) != LUA_OK) {
        report(parent, "Luau tick failed");
        lua_pop(parent, 1);
    } else {
        if (starting)
            lua_pushnumber(handler.thread, dt);

        current_ = &handler;
        const int status = lua_resume(handler.thread, parent, starting ? 1 : 0);
        current_ = nullptr;
        if (status == LUA_YIELD)
            return;
        if (status == LUA_OK) {
            release_thread(handler);
            return;
        }
        // A failed resume keeps the coroutine's frames, so the trace shows where it failed;
        // an over-budget handler has already logged the same trace.
        if (!report(handler.thread, "Luau tick failed"))
            log_trace(lua_debugtrace(handler.thread));
        if (chunk_.starts_with('@'))
            host_.log(VISE_LOG_ERROR, "on_tick handler stopped; edit and save " +
                                          chunk_.substr(1) + " to reload it");
        else
            host_.log(VISE_LOG_ERROR, "on_tick handler stopped until the script is reloaded");
    }

    release_thread(handler);
    lua_unref(parent, handler.function);
    handler.function = LUA_NOREF;
}

int Script::call_event_trampoline(lua_State* vm)
{
    const auto& ctx = *static_cast<const EventCallContext*>(lua_touserdata(vm, 1));
    lua_getref(vm, ctx.fn_ref);
    push_data_value(vm, *ctx.payload);
    lua_call(vm, 1, 0);
    return 0;
}

void Script::invoke_event_listener(int fn_ref, const vise::luau::DataValue& payload,
                                   bool allow_natives, bool same_script)
{
    if (!vm_ || fn_ref == LUA_NOREF)
        return;
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    const unsigned prev_interrupts = interrupts_;
    const bool prev_alloc_denied = allocation_denied_;

    if (!same_script)
        reset_execution();
    in_tick_event_ = allow_natives;

    EventCallContext ctx{fn_ref, &payload};
    const int status = lua_cpcall(vm, call_event_trampoline, &ctx);

    in_tick_event_ = prev_in_tick_event;
    if (status != LUA_OK)
        report(vm, "Luau event handler failed");
    lua_settop(vm, saved_top);
    if (!same_script) {
        interrupts_ = prev_interrupts;
        allocation_denied_ = prev_alloc_denied;
    }
}

bool Script::invoke_timer_callback(int fn_ref)
{
    if (!vm_ || fn_ref == LUA_NOREF)
        return false;
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    reset_execution();
    in_tick_event_ = true;

    lua_getref(vm, fn_ref);
    const int status = lua_pcall(vm, 0, 0, 0);

    in_tick_event_ = prev_in_tick_event;
    if (status != LUA_OK)
        report(vm, "Luau timer failed");
    lua_settop(vm, saved_top);
    return status == LUA_OK;
}

void Script::tick_timers(double elapsed_ms)
{
    if (timers_.empty())
        return;

    struct IterateGuard {
        bool& flag;
        explicit IterateGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~IterateGuard() noexcept { flag = false; }
    };

    IterateGuard guard(iterating_timers_);
    const std::size_t initial_count = timers_.size();
    std::array<uint64_t, max_timers_per_script> due_ids{};
    std::size_t due_count = 0;

    for (std::size_t i = 0; i < initial_count; ++i) {
        auto& timer = timers_[i];
        if (timer.cancelled || timer.fn_ref == LUA_NOREF)
            continue;
        timer.remaining_ms -= elapsed_ms;
        if (timer.remaining_ms <= 0.0 && due_count < due_ids.size())
            due_ids[due_count++] = timer.id;
    }

    for (std::size_t idx = 0; idx < due_count; ++idx) {
        const uint64_t id = due_ids[idx];
        int fn_ref = LUA_NOREF;
        bool repeating = false;
        for (auto& timer : timers_) {
            if (timer.id == id && !timer.cancelled && timer.fn_ref != LUA_NOREF) {
                fn_ref = timer.fn_ref;
                repeating = timer.repeating;
                if (repeating) {
                    timer.remaining_ms += timer.interval_ms;
                    if (timer.remaining_ms <= 0.0)
                        timer.remaining_ms = timer.interval_ms;
                } else {
                    timer.fn_ref = LUA_NOREF;
                    timer.cancelled = true;
                }
                break;
            }
        }
        if (fn_ref == LUA_NOREF)
            continue;

        const bool ok = invoke_timer_callback(fn_ref);
        if (!repeating) {
            if (vm_)
                lua_unref(vm_.get(), fn_ref);
        } else if (!ok) {
            for (auto& timer : timers_) {
                if (timer.id == id && !timer.cancelled && timer.fn_ref != LUA_NOREF) {
                    const int ref = timer.fn_ref;
                    timer.fn_ref = LUA_NOREF;
                    timer.cancelled = true;
                    if (vm_)
                        lua_unref(vm_.get(), ref);
                    break;
                }
            }
        }
    }

    compact_timers();
}

int Script::hot_keep(lua_State* vm)
{
    auto& self = script(vm);
    const bool clear = lua_isnoneornil(vm, 1);
    if (!clear)
        luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (self.hot_keep_fn_ != LUA_NOREF)
        lua_unref(vm, std::exchange(self.hot_keep_fn_, LUA_NOREF));
    if (!clear)
        self.hot_keep_fn_ = lua_ref(vm, 1);
    return 0;
}

int Script::hot_take(lua_State* vm)
{
    auto& self = script(vm);
    // Only the version being loaded has incoming state, and only until it is taken.
    const auto state = std::move(self.hot_incoming_);
    if (!state || !self.loading_)
        lua_pushnil(vm);
    else
        state->push(vm);
    return 1;
}

struct HotKeepContext {
    int fn_ref = LUA_NOREF;
    vise::luau::HotState* state = nullptr;
    std::string error;
};

int Script::call_hot_keep_trampoline(lua_State* vm)
{
    auto& ctx = *static_cast<HotKeepContext*>(lua_touserdata(vm, 1));
    lua_getref(vm, ctx.fn_ref);
    lua_call(vm, 0, 1);
    ctx.state->capture(vm, -1, ctx.error);
    return 0;
}

std::unique_ptr<vise::luau::HotState> Script::capture_hot_state()
{
    if (!vm_ || loading_ || unloading_ || hot_keep_fn_ == LUA_NOREF)
        return nullptr;
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    const unsigned prev_interrupts = interrupts_;
    const bool prev_alloc_denied = allocation_denied_;
    reset_execution();
    // The keep function only reads state: no natives, as in UI callbacks.
    in_tick_event_ = false;

    auto state = std::make_unique<vise::luau::HotState>();
    HotKeepContext ctx{hot_keep_fn_, state.get(), {}};
    const int status = lua_cpcall(vm, call_hot_keep_trampoline, &ctx);
    if (status != LUA_OK) {
        report(vm, "Luau hot state not kept");
        state.reset();
    } else if (!ctx.error.empty()) {
        host_.log(VISE_LOG_ERROR, "Luau hot state not kept");
        host_.log(VISE_LOG_ERROR, ctx.error);
        state.reset();
    }
    in_tick_event_ = prev_in_tick_event;
    lua_settop(vm, saved_top);
    interrupts_ = prev_interrupts;
    allocation_denied_ = prev_alloc_denied;
    return state;
}

int Script::call_unload_trampoline(lua_State* vm)
{
    const auto& ctx = *static_cast<const UnloadCallContext*>(lua_touserdata(vm, 1));
    lua_getref(vm, ctx.fn_ref);
    lua_pushlstring(vm, ctx.reason.data(), ctx.reason.size());
    lua_call(vm, 1, 0);
    return 0;
}

void Script::unload(UnloadReason reason)
{
    // A script that never finished initializing was never running: nothing to clean up.
    if (!vm_ || loading_ || unloading_)
        return;
    unloading_ = true;
    if (reason != UnloadReason::reload)
        menus_.release(chunk_, host_);

    std::string_view reason_name = "shutdown";
    if (reason == UnloadReason::reload)
        reason_name = "reload";
    else if (reason == UnloadReason::removed)
        reason_name = "removed";

    // On a reload in a watched folder the next version has already loaded the storage file
    // into its own copy. A write from here would be overwritten by that copy's next write,
    // so refuse it instead of losing it silently. A file that failed to load stays frozen.
    storage_frozen_ = storage_frozen_ ||
                      (reason == UnloadReason::reload && owned_storage_ &&
                       storage_ == &*owned_storage_ && owned_storage_->disk_backed());

    auto* vm = vm_.get();
    const bool prev_in_tick_event = in_tick_event_;
    in_tick_event_ = reason != UnloadReason::shutdown;
    tick_log_count_ = 0;

    // Newest first, like deferred cleanup: later registrations may depend on earlier ones.
    for (std::size_t i = unload_handler_count_; i-- > 0;) {
        const int fn_ref = std::exchange(unload_handlers_[i], LUA_NOREF);
        if (fn_ref == LUA_NOREF)
            continue;
        reset_execution();
        const int saved_top = lua_gettop(vm);
        UnloadCallContext ctx{fn_ref, reason_name};
        if (lua_cpcall(vm, call_unload_trampoline, &ctx) != LUA_OK)
            report(vm, "Luau unload failed");
        lua_settop(vm, saved_top);
        lua_unref(vm, fn_ref);
    }
    unload_handler_count_ = 0;
    release_gameui_entries();
    release_texture_sets();
    release_spawn_entries();
    release_gameui_map_styles();
    release_gameui_map_sprites();
    release_gameui_map_rows();

    // The cleanup is done, but the VM lives until every script leaving in this pass has
    // unloaded. Stop listening now, so an event a later script emits from its own handler
    // cannot restart work here that nothing would clean up.
    if (event_bus_)
        event_bus_->unsubscribe_owner(this);

    in_tick_event_ = prev_in_tick_event;
    storage_frozen_ = false;
    release_owned_canvases();
    stop_script_audio();
    vise::luau::spatial_stop_all(this);
}

void Script::report_dropped_logs() noexcept
{
    if (dropped_logs_ == 0)
        return;
    std::string_view name = chunk_;
    if (!name.empty() && (name.front() == '@' || name.front() == '='))
        name.remove_prefix(1);
    char message[256];
    const int written = std::snprintf(
        message, sizeof(message),
        "%.*s%svise.log dropped %zu line%s: a script may log %zu lines per tick (and %zu while loading, %zu per UI frame)",
        static_cast<int>(std::min<std::size_t>(name.size(), 96)), name.data(), name.empty() ? "" : ": ",
        dropped_logs_, dropped_logs_ == 1 ? "" : "s", log_limit, init_logs_.size(), log_limit);
    dropped_logs_ = 0;
    if (written > 0)
        host_.log(VISE_LOG_WARN,
                  std::string_view(message, std::min(static_cast<std::size_t>(written), sizeof(message) - 1)));
}

void Script::tick(double dt)
{
    const auto perf_start = std::chrono::steady_clock::now();
    report_dropped_logs();
    tick_log_count_ = 0;
    keep_heap_room();
    for (std::size_t vk = 0; vk < input_watched_.size(); ++vk) {
        if (input_watched_[vk] != 0u) {
            input_prev_[vk] = input_curr_[vk];
            input_curr_[vk] =
                vise::luau::is_virtual_key_down_foreground(static_cast<int>(vk)) ? 1u : 0u;
        }
    }
    if (pad_watched_) {
        pad_prev_ = pad_curr_;
        pad_curr_ = vise::luau::current_pad_state().buttons;
    }
    const double elapsed = std::isfinite(dt) && dt > 0 ? dt : 0;
    tick_timers(elapsed * 1000.0);
    pump_gameui_settings();
    for (std::size_t i = 0; i < handler_count_; ++i)
        step(handlers_[i], elapsed);
    const auto perf_end = std::chrono::steady_clock::now();
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(perf_end - perf_start).count();
    if (std::isfinite(elapsed_ms) && elapsed_ms >= 0.0) {
        ++perf_ticks_;
        perf_last_ms_ = elapsed_ms;
        perf_total_ms_ += elapsed_ms;
        if (elapsed_ms > perf_max_ms_)
            perf_max_ms_ = elapsed_ms;
    }
}

void Script::pump_gameui_settings()
{
    if (gameui_setting_rows_.empty())
        return;
    auto* vm = vm_.get();
    const auto* bridge = gameui_bridge(vm);
    if (!bridge || !bridge->settings_row_poll)
        return;
    // A handler can remove itself, close a section or append rows. Removals
    // invalidate refs in place until the pass ends. Never retain a vector
    // reference across a callback, even when it reports an error.
    const auto count = gameui_setting_rows_.size();
    for (std::size_t i = 0; i < count; ++i) {
        const auto entry = gameui_setting_rows_[i];
        if (entry.callback == LUA_NOREF)
            continue;
        int32_t value = 0;
        int32_t changed = 0;
        const auto status = bridge->settings_row_poll(bridge->ctx, entry.id, &value, &changed);
        if (status == VISE_ERR_NOT_FOUND) {
            lua_unref(vm, entry.callback);
            gameui_setting_rows_[i].callback = LUA_NOREF;
        }
        if (status != VISE_OK || !changed)
            continue;
        const int saved_top = lua_gettop(vm);
        reset_execution();
        lua_getref(vm, entry.callback);
        lua_pushboolean(vm, value != 0);
        const bool previous = std::exchange(in_tick_event_, true);
        const int result = lua_pcall(vm, 1, 0, 0);
        in_tick_event_ = previous;
        if (result != LUA_OK) {
            report(vm, "settings row callback failed");
            auto& ref = gameui_setting_rows_[i].callback;
            if (ref != LUA_NOREF)
                lua_unref(vm, std::exchange(ref, LUA_NOREF));
        }
        lua_settop(vm, saved_top);
    }
    std::erase_if(gameui_setting_rows_, [](const auto& entry) { return entry.callback == LUA_NOREF; });
}

void Script::release_owned_canvases() noexcept
{
    if (owned_canvases_.empty())
        return;
    const vise_luau_ui_bridge_v1* bridge = bound_ui_bridge();
    if (bridge != nullptr &&
        ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, destroy_canvas),
                      sizeof(bridge->destroy_canvas)) &&
        bridge->destroy_canvas != nullptr) {
        for (uint32_t id : owned_canvases_)
            bridge->destroy_canvas(bridge->ctx, id);
    }
    owned_canvases_.clear();
}

void Script::run_ui_handler(int& handler_ref, const vise_luau_ui_bridge_v1& bridge)
{
    if (handler_ref == LUA_NOREF)
        return;

    reset_execution();
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    ui_bridge_active_ = &bridge;
    color_stack_depth_ = 0;
    color_stack_floor_ = 0;
    font_stack_depth_ = 0;
    font_stack_floor_ = 0;
    clip_stack_depth_ = 0;
    clip_stack_floor_ = 0;

    lua_getref(vm, handler_ref);
    const int status = lua_pcall(vm, 0, 0, 0);

    if (color_stack_depth_ > 0 && bridge.pop_color)
        bridge.pop_color(bridge.ctx, color_stack_depth_);
    color_stack_depth_ = 0;
    color_stack_floor_ = 0;
    if (font_stack_depth_ > 0 &&
        ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_font), sizeof(bridge.pop_font)) &&
        bridge.pop_font != nullptr) {
        for (int i = 0; i < font_stack_depth_; ++i)
            bridge.pop_font(bridge.ctx);
    }
    font_stack_depth_ = 0;
    font_stack_floor_ = 0;
    if (clip_stack_depth_ > 0 &&
        ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_clip_rect),
                      sizeof(bridge.pop_clip_rect)) &&
        bridge.pop_clip_rect != nullptr) {
        for (int i = 0; i < clip_stack_depth_; ++i)
            bridge.pop_clip_rect(bridge.ctx);
    }
    clip_stack_depth_ = 0;
    clip_stack_floor_ = 0;
    ui_bridge_active_ = nullptr;

    if (status != LUA_OK) {
        report(vm, "Luau UI failed");
        lua_unref(vm, handler_ref);
        handler_ref = LUA_NOREF;
    }
    lua_settop(vm, saved_top);
}

void Script::dispatch_ui(bool overlay_open, const vise_luau_ui_bridge_v1& bridge)
{
    ui_log_count_ = 0;
    if (overlay_open) {
        for (std::size_t i = 0; i < menu_handler_count_; ++i)
            run_ui_handler(menu_handlers_[i], bridge);
    }
    for (std::size_t i = 0; i < hud_handler_count_; ++i)
        run_ui_handler(hud_handlers_[i], bridge);
}

struct Runtime {
    struct StatsSnapshot {
        double uptime_ms = 0.0;
        uint64_t ticks = 0;
        std::size_t scripts_loaded = 0;
        std::size_t active_listeners = 0;
        std::size_t active_timers = 0;
        std::size_t storage_keys = 0;
        double last_tick_us = 0.0;
        double max_tick_us = 0.0;
    };

    struct PerfScriptEntry {
        std::string name;
        Script::PerfStats stats{};
    };

    struct PerfSnapshot {
        uint64_t ticks = 0;
        double total_last_ms = 0.0;
        double total_avg_ms = 0.0;
        double total_max_ms = 0.0;
        std::vector<PerfScriptEntry> scripts;
    };

    explicit Runtime(const vise_host_api_v1* api) : host(api) {}

    static void VISE_CALL tick(void* userdata, double dt) noexcept;
    static void VISE_CALL on_host_event(void* userdata, vise_str_view_t name,
                                        vise_str_view_t payload_json) noexcept;

    StatsSnapshot snapshot_stats(const Script* caller) const noexcept
    {
        StatsSnapshot out{};
        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(now - start_time).count();
        out.uptime_ms = (std::isfinite(elapsed_ms) && elapsed_ms > 0.0) ? elapsed_ms : 0.0;
        out.ticks = ticks;

        if (active) {
            ++out.scripts_loaded;
            out.active_timers += active->active_timer_count();
        }
        for (const auto& entry : watched) {
            if (entry.second.active) {
                ++out.scripts_loaded;
                out.active_timers += entry.second.active->active_timer_count();
            }
        }

        out.active_listeners = event_bus.active_listener_count();

        if (!directory) {
            out.storage_keys = caller && caller->is_loading() ? caller->storage_key_count()
                                                              : queued_storage.size();
        } else {
            const std::filesystem::path* caller_path =
                (caller && caller->is_loading()) ? caller->storage_path() : nullptr;
            bool caller_accounted = false;
            for (const auto& entry : watched) {
                if (!entry.second.active)
                    continue;
                const std::filesystem::path* entry_path = entry.second.active->storage_path();
                if (caller_path && !caller_path->empty() && entry_path &&
                    *caller_path == *entry_path) {
                    out.storage_keys += caller->storage_key_count();
                    caller_accounted = true;
                } else {
                    out.storage_keys += entry.second.active->storage_key_count();
                }
            }
            if (caller && caller->is_loading() && !caller_accounted)
                out.storage_keys += caller->storage_key_count();
        }

        out.last_tick_us = last_tick_us;
        out.max_tick_us = max_tick_us;
        return out;
    }

    double now_ms() const noexcept
    {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(now - start_time).count();
        return (std::isfinite(elapsed_ms) && elapsed_ms > 0.0) ? elapsed_ms : 0.0;
    }

    PerfSnapshot snapshot_perf() const
    {
        PerfSnapshot out{};
        out.ticks = perf_ticks;
        out.total_last_ms = perf_last_ms;
        out.total_avg_ms =
            perf_ticks > 0 ? (perf_total_ms / static_cast<double>(perf_ticks)) : 0.0;
        out.total_max_ms = perf_max_ms;

        if (active) {
            out.scripts.push_back(
                PerfScriptEntry{std::string(active->display_name()), active->perf_stats()});
        }
        for (const auto& entry : watched) {
            if (entry.second.active) {
                out.scripts.push_back(PerfScriptEntry{
                    std::string(entry.second.active->display_name()),
                    entry.second.active->perf_stats(),
                });
            }
        }
        std::sort(out.scripts.begin(), out.scripts.end(),
                  [](const PerfScriptEntry& a, const PerfScriptEntry& b) {
                      if (a.stats.avg_ms != b.stats.avg_ms)
                          return a.stats.avg_ms > b.stats.avg_ms;
                      return a.name < b.name;
                  });
        return out;
    }

    void reset_perf() noexcept
    {
        perf_ticks = 0;
        perf_last_ms = 0.0;
        perf_max_ms = 0.0;
        perf_total_ms = 0.0;
        if (active)
            active->reset_perf_stats();
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->reset_perf_stats();
        }
    }

    void tick_locked(double dt) noexcept
    {
        const auto tick_start = std::chrono::steady_clock::now();
        ++ticks;
        try {
            if (directory) {
                poll_directory(dt);
                poll_packages(dt);
            } else if (pending) {
                auto source = std::move(*pending);
                pending.reset();
                replace(active, source, "=offline Luau", &queued_storage, std::nullopt, false);
            }
        } catch (const std::bad_alloc&) {
            host.log(VISE_LOG_ERROR, "Luau reload rejected: allocation failed");
        } catch (const std::filesystem::filesystem_error&) {
            host.log(VISE_LOG_ERROR, "Luau directory scan failed");
        }
        if (active)
            active->tick(dt);
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->tick(dt);
        }
        const auto tick_end = std::chrono::steady_clock::now();
        const double elapsed_us =
            std::chrono::duration<double, std::micro>(tick_end - tick_start).count();
        if (std::isfinite(elapsed_us) && elapsed_us >= 0.0) {
            last_tick_us = elapsed_us;
            if (elapsed_us > max_tick_us)
                max_tick_us = elapsed_us;
            const double elapsed_ms = elapsed_us / 1000.0;
            ++perf_ticks;
            perf_last_ms = elapsed_ms;
            perf_total_ms += elapsed_ms;
            if (elapsed_ms > perf_max_ms)
                perf_max_ms = elapsed_ms;
        }
    }

    void dispatch_ui_locked(bool overlay_open) noexcept
    {
        if (!ui_bridge)
            return;
        const vise_luau_ui_bridge_v1 bridge = *ui_bridge;
        if (active)
            active->dispatch_ui(overlay_open, bridge);
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->dispatch_ui(overlay_open, bridge);
        }
    }

    bool replace(std::unique_ptr<Script>& script, const std::string& source, const char* chunk,
                 vise::luau::ScriptStorage* shared_storage,
                 std::optional<std::filesystem::path> owned_storage_path,
                 bool storage_path_rejected, ModuleVersions* candidate_modules = nullptr,
                 std::optional<vise::luau::PackageInfo> package = std::nullopt)
    {
        auto candidate = std::make_unique<Script>(
            host, this, menus, &ui_bridge, &event_bus, shared_storage, std::move(owned_storage_path),
            storage_path_rejected, limits.max_storage_bytes, directory.has_value(),
            std::move(package));
        // Ask the running version for its state first: the candidate's top level may take it.
        if (script)
            candidate->set_hot_state(script->capture_hot_state());
        struct CandidateRollbackGuard {
            Script* candidate_ptr = nullptr;
            Script* running_ptr = nullptr;
            ~CandidateRollbackGuard() noexcept
            {
                if (!candidate_ptr)
                    return;
                candidate_ptr->set_hot_state(nullptr);
                candidate_ptr->release_gameui_map_rows(running_ptr);
                if (running_ptr)
                    running_ptr->inherit_gameui_map_rows(*candidate_ptr);
                candidate_ptr->discard_gameui_map_styles(running_ptr);
                candidate_ptr->discard_gameui_map_sprites(running_ptr);
            }
        } rollback_guard{candidate.get(), script.get()};
        const bool loaded = candidate->load(source, chunk);
        candidate->set_hot_state(nullptr);
        if (!loaded) {
            // CandidateRollbackGuard restores the running VM's rows, styles and
            // sprites on return and during stack unwinding if the copy below throws.
            if (candidate_modules)
                *candidate_modules = candidate->dependencies;
            return false;
        }
        // Prepare the dependency snapshot while rollback is still armed: an
        // allocation failure here must still restore rows/styles/sprites.
        if (candidate_modules)
            *candidate_modules = candidate->dependencies;
        rollback_guard.candidate_ptr = nullptr;

        // The candidate initialized, so the running version is going away: let it clean up
        // while its VM, timers and event subscriptions are still intact.
        if (script) {
            script->unload(Script::UnloadReason::reload);
            candidate->inherit_gameui_map_rows(*script);
        }

        // Destroy the prior VM first so its event subscriptions are unregistered
        // before activating the replacement and flushing queued init events.
        script.reset();
        script = std::move(candidate);
        script->activate();
        script->publish_init_logs();
        return true;
    }

    void poll_directory(double dt)
    {
        const bool was_unavailable = directory->unavailable();
        const auto* sources = directory->poll(dt, true);
        if (!was_unavailable && directory->unavailable())
            report_directory_unavailable();
        if (!sources)
            return;

        // A file over the source limit is not in `sources`. Treat it like an edit that fails
        // to load: the version that is running keeps running. A kept version gives its slot
        // only after a loadable replacement actually initializes (enforce_slot_limit).
        const auto& oversized = directory->oversized();
        for (auto& entry : watched) {
            if (entry.second.package || !entry.second.active || sources->contains(entry.first))
                continue;
            if (oversized.contains(entry.first))
                continue;
            entry.second.active->unload(Script::UnloadReason::removed);
        }
        std::erase_if(watched, [&](const auto& entry) {
            if (entry.second.package)
                return false;
            if (sources->contains(entry.first))
                return false;
            return !(entry.second.active && oversized.contains(entry.first));
        });
        // Resolve shared dependencies once per poll. Keep failed candidates separate
        // so fixing a newly introduced import retries the edit without losing the live VM.
        ModuleVersions current;
        std::string buffer;
        for (const auto& [name, source] : *sources) {
            auto& entry = watched[name];
            const bool running = entry.loaded_source == source;
            const bool rejected_edit = entry.rejected_source == source;
            if (running || rejected_edit) {
                auto version_for = [&](const std::string& key) {
                    auto [it, inserted] = current.try_emplace(key);
                    if (inserted && !read_module(directory->directory(), key,
                                                 limits.max_source_bytes, buffer))
                        it->second = std::hash<std::string>{}(buffer);
                    return it->second;
                };
                auto matches = [&](const ModuleVersions& dependencies) {
                    for (const auto& [key, version] : dependencies) {
                        if (version_for(key) != version)
                            return false;
                    }
                    return true;
                };
                if (running && matches(entry.active->dependencies)) {
                    entry.rejected_source.reset();
                    entry.rejected_modules.clear();
                    entry.pending_modules.clear();
                    continue;
                }
                if (rejected_edit && matches(entry.rejected_modules)) {
                    entry.pending_modules.clear();
                    continue;
                }
                // Only edits need a private snapshot for the second poll.
                ModuleVersions observed;
                auto remember = [&](const ModuleVersions& dependencies) {
                    for (const auto& dependency : dependencies)
                        observed.emplace(dependency.first, version_for(dependency.first));
                };
                if (running)
                    remember(entry.active->dependencies);
                if (rejected_edit)
                    remember(entry.rejected_modules);
                if (entry.pending_modules != observed) {
                    entry.pending_modules = std::move(observed);
                    continue;
                }
            }
            entry.pending_modules.clear();

            // One flat script occupies one max_scripts slot, shared with package entries.
            // Kept oversized versions are only retired after a replacement initializes.
            if (!entry.active &&
                active_script_count() - oversized_active_count() >= limits.max_scripts) {
                if (flat_slot_reported.insert(flat_shadow_key(name)).second) {
                    host.log(VISE_LOG_WARN,
                             "Luau script '" + std::string(name.begin(), name.end()) +
                                 "' not loaded: max_scripts = " +
                                 std::to_string(limits.max_scripts) +
                                 " is already in use by flat scripts and packages");
                }
                continue;
            }

            std::string candidate_source = source;
            const std::string chunk = "@" + std::string(name.begin(), name.end());
            const auto stem_u8 = std::filesystem::path(name).stem().u8string();
            const std::string stem(stem_u8.begin(), stem_u8.end());
            auto storage_path = vise::luau::resolve_storage_path(directory->directory(), stem);
            const bool rejected = !storage_path.has_value();
            if (replace(entry.active, source, chunk.c_str(), nullptr, std::move(storage_path),
                        rejected, &entry.rejected_modules)) {
                flat_slot_reported.erase(flat_shadow_key(name));
                enforce_slot_limit();
                entry.rejected_modules.clear();
                entry.loaded_source = std::move(candidate_source);
                entry.rejected_source.reset();
            } else {
                entry.rejected_source = std::move(candidate_source);
            }
        }
        // Blocked flat names that disappear stop being reported so a later refusal warns again.
        std::set<std::u8string> source_keys;
        for (const auto& [name, source] : *sources)
            source_keys.insert(flat_shadow_key(name));
        std::erase_if(flat_slot_reported, [&source_keys](const std::u8string& key) {
            return !source_keys.contains(key);
        });
        report_oversized(oversized);
        directory->accept();
    }

    // One flat script or one package entry occupies exactly one max_scripts slot.
    std::size_t active_script_count() const noexcept
    {
        return active_flat_count() + active_package_count();
    }

    std::size_t active_flat_count() const noexcept
    {
        std::size_t count = active ? 1u : 0u;
        for (const auto& entry : watched) {
            if (!entry.second.package && entry.second.active)
                ++count;
        }
        return count;
    }

    std::size_t active_package_count() const noexcept
    {
        std::size_t count = 0u;
        for (const auto& entry : watched) {
            if (entry.second.package && entry.second.active)
                ++count;
        }
        return count;
    }

    // Active last-good versions kept past a source-limit edit. They hold a slot
    // only until a loadable replacement actually needs it.
    std::size_t oversized_active_count() const noexcept
    {
        std::size_t count = 0u;
        for (const auto& entry : watched) {
            if (!entry.second.active)
                continue;
            if (entry.second.package) {
                if (packages && packages->oversized().contains(entry.first))
                    ++count;
            } else if (directory && directory->oversized().contains(entry.first)) {
                ++count;
            }
        }
        return count;
    }

    bool retire_oversized_flat()
    {
        if (!directory)
            return false;
        const auto& oversized = directory->oversized();
        for (auto it = watched.begin(); it != watched.end(); ++it) {
            if (it->second.package || !it->second.active || !oversized.contains(it->first))
                continue;
            it->second.active->unload(Script::UnloadReason::removed);
            watched.erase(it);
            return true;
        }
        return false;
    }

    bool retire_oversized_package()
    {
        if (!packages)
            return false;
        const auto& oversized = packages->oversized();
        for (auto it = watched.begin(); it != watched.end(); ++it) {
            if (!it->second.package || !it->second.active || !oversized.contains(it->first))
                continue;
            it->second.active->unload(Script::UnloadReason::removed);
            watched.erase(it);
            return true;
        }
        return false;
    }

    void enforce_slot_limit()
    {
        while (active_script_count() > limits.max_scripts) {
            if (!retire_oversized_flat() && !retire_oversized_package())
                break;
        }
    }

    void report_package_oversized(const std::set<std::u8string>& oversized)
    {
        std::erase_if(package_oversized_reported, [&oversized](const auto& entry) {
            return !oversized.contains(entry.first);
        });
        for (const auto& key : oversized) {
            const auto running = watched.find(key);
            const bool has_version = running != watched.end() && running->second.active;
            const bool kept = has_version;
            const auto reported = package_oversized_reported.find(key);
            const bool first_report = reported == package_oversized_reported.end();
            if (!first_report && !(reported->second && !kept))
                continue;

            std::string line = "Luau package ";
            if (first_report && !has_version)
                line += "not loaded: ";
            else if (kept)
                line += "not reloaded: ";
            else
                line += "unloaded: ";
            line.append(key.begin(), key.end());
            line += " is over the " + std::to_string(packages->max_source_bytes()) +
                    "-byte source limit";
            if (kept)
                line += "; its last working version keeps running";
            line += " (raise max_source_bytes in vise.ini or move code into modules)";
            host.log(VISE_LOG_WARN, line);
            package_oversized_reported.insert_or_assign(key, kept);
        }
    }

    void poll_packages(double dt)
    {
        if (!packages)
            return;
        const auto* snapshot = packages->poll(dt, true);
        if (!snapshot)
            return;

        const auto& oversized = packages->oversized();

        auto shared_dependencies = [](const ModuleVersions& deps) {
            ModuleVersions shared;
            for (const auto& [key, version] : deps) {
                if (!std::string_view(key).starts_with("@/"))
                    shared.emplace(key, version);
            }
            return shared;
        };
        std::string shared_buffer;
        // Several packages may import the same shared module: cache its
        // fingerprint for the duration of this poll only.
        ModuleVersions shared_current;
        auto shared_version = [&](const std::string& key) {
            auto [it, inserted] = shared_current.try_emplace(key);
            if (inserted) {
                ModuleVersion current;
                if (!read_module(directory->directory(), key, limits.max_source_bytes,
                                 shared_buffer))
                    current = std::hash<std::string>{}(shared_buffer);
                it->second = current;
            }
            return it->second;
        };
        auto shared_matches = [&](const ModuleVersions& deps) {
            for (const auto& [key, version] : deps) {
                if (shared_version(key) != version)
                    return false;
            }
            return true;
        };
        // require() compiles the bytes it read, which can differ from the
        // watcher's earlier read. Record the compiled version for package-local
        // modules so a later edit is not lost; shared modules are tracked
        // separately through the live dependency set.
        auto compiled_module_versions = [](const ModuleVersions& watched_modules,
                                           const ModuleVersions& dependencies) {
            ModuleVersions merged = watched_modules;
            for (const auto& [key, version] : dependencies) {
                std::string_view name(key);
                if (!name.starts_with("@/") || !version)
                    continue;
                const std::string local(name.substr(2u));
                for (auto& [watched_key, watched_version] : merged) {
                    if (!same_module_identity(watched_key, local))
                        continue;
                    watched_version = version;
                    break;
                }
            }
            return merged;
        };

        std::set<std::u8string> present;
        for (const auto& item : snapshot->scripts)
            present.insert(vise::luau::PackageWatch::identity(item.package));
        // Slot refusals for candidates that have disappeared no longer apply.
        std::erase_if(package_slot_reported, [&present](const std::u8string& key) {
            return !present.contains(key);
        });

        for (auto& entry : watched) {
            if (!entry.second.package || !entry.second.active)
                continue;
            if (present.contains(entry.first))
                continue;
            if (oversized.contains(entry.first))
                continue;
            entry.second.active->unload(Script::UnloadReason::removed);
        }
        std::erase_if(watched, [&](const auto& entry) {
            if (!entry.second.package)
                return false;
            if (present.contains(entry.first))
                return false;
            return !(entry.second.active && oversized.contains(entry.first));
        });

        for (const auto& item : snapshot->scripts) {
            const std::u8string key = vise::luau::PackageWatch::identity(item.package);
            auto& entry = watched[key];
            entry.package = item.package;
            // The watcher defers a package whose current files fail the caps or
            // cannot be scanned completely: keep the last working VM untouched.
            if (snapshot->cap_rejected.contains(key)) {
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
                continue;
            }
            const bool running = entry.active && entry.loaded_source == item.source;
            const bool rejected_edit = entry.rejected_source == item.source;
            // Shared modules can be first required from on_tick, after load, so
            // compare the live VM's dependency set, not a load-time copy.
            ModuleVersions live_shared;
            if (running)
                live_shared = shared_dependencies(entry.active->dependencies);
            if (running && entry.loaded_modules == item.modules && shared_matches(live_shared)) {
                entry.rejected_source.reset();
                entry.rejected_modules.clear();
                entry.rejected_shared.clear();
                entry.pending_modules.clear();
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
                continue;
            }
            if (rejected_edit && entry.rejected_modules == item.modules &&
                shared_matches(entry.rejected_shared)) {
                entry.pending_modules.clear();
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
                continue;
            }
            entry.pending_modules.clear();

            // A shared-module change needs the same second matching observation as
            // a flat consumer, for both the running VM and a rejected candidate
            // whose shared repair is being retried.
            if (running && entry.loaded_modules == item.modules) {
                ModuleVersions observed;
                for (const auto& [name, version] : live_shared)
                    observed.emplace(name, shared_version(name));
                if (entry.pending_shared != observed) {
                    entry.pending_shared = std::move(observed);
                    entry.pending_rejected_shared.clear();
                    continue;
                }
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
            } else if (rejected_edit && entry.rejected_modules == item.modules) {
                ModuleVersions observed;
                for (const auto& [name, version] : entry.rejected_shared)
                    observed.emplace(name, shared_version(name));
                if (entry.pending_rejected_shared != observed) {
                    entry.pending_rejected_shared = std::move(observed);
                    entry.pending_shared.clear();
                    continue;
                }
                entry.pending_rejected_shared.clear();
                entry.pending_shared.clear();
            } else {
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
            }

            if (!entry.active &&
                active_script_count() - oversized_active_count() >= limits.max_scripts) {
                if (package_slot_reported.insert(key).second) {
                    host.log(VISE_LOG_WARN,
                             "Luau package '" + item.package.id + "' not loaded: max_scripts = " +
                                 std::to_string(limits.max_scripts) +
                                 " is already in use by flat scripts and other packages");
                }
                continue;
            }

            std::string chunk = "@" + item.package.id + "/" + item.package.entry;
            auto storage_path =
                vise::luau::resolve_storage_path(directory->directory(), item.package.id);
            const bool rejected = !storage_path.has_value();
            ModuleVersions candidate_modules;
            if (replace(entry.active, item.source, chunk.c_str(), nullptr,
                        std::move(storage_path), rejected, &candidate_modules,
                        item.package)) {
                package_slot_reported.erase(key);
                enforce_slot_limit();
                entry.loaded_source = item.source;
                entry.loaded_modules = compiled_module_versions(item.modules, candidate_modules);
                entry.rejected_source.reset();
                entry.rejected_modules.clear();
                entry.rejected_shared.clear();
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
            } else {
                entry.rejected_source = item.source;
                entry.rejected_modules = compiled_module_versions(item.modules, candidate_modules);
                entry.rejected_shared = shared_dependencies(candidate_modules);
                entry.pending_shared.clear();
                entry.pending_rejected_shared.clear();
            }
        }
        report_package_oversized(oversized);
        packages->accept();
    }

    // Scripts that are running keep running; new files and edits wait until the folder is usable.
    void report_directory_unavailable()
    {
        using Unavailable = vise::luau::DirectoryWatch::Unavailable;
        std::string line;
        switch (directory->unavailable_reason()) {
        case Unavailable::too_many_scripts:
            line = "Luau scripts folder has " + std::to_string(directory->scripts_found()) +
                   " .luau scripts, over max_scripts = " +
                   std::to_string(directory->max_scripts()) +
                   ", so new scripts and edits are not loaded; raise max_scripts under [luau] "
                   "in vise.ini (up to " + std::to_string(vise::luau::upper_max_scripts) +
                   ") or run 'vise-manage scripts disable <name> --target <game folder>'";
            break;
        case Unavailable::too_many_entries:
            line = "Luau scripts folder has more than " +
                   std::to_string(directory->entry_limit()) +
                   " entries, so new scripts and edits are not loaded; move files that are not "
                   "scripts out of it or raise max_scripts under [luau] in vise.ini (the folder "
                   "may hold 4 entries per script)";
            break;
        default:
            line = "Luau scripts folder is missing or unreadable, so new scripts and edits are "
                   "not loaded";
            break;
        }
        host.log(VISE_LOG_WARN, line);
    }

    // Says once per file why a script over the source limit is not (re)loaded, and once
    // more if the version kept for it has to be retired.
    void report_oversized(const vise::luau::DirectoryWatch::Names& oversized)
    {
        std::erase_if(oversized_reported, [&oversized](const auto& entry) {
            return !oversized.contains(entry.first);
        });
        for (const auto& name : oversized) {
            const auto running = watched.find(name);
            const bool has_version = running != watched.end() && running->second.active;
            const bool kept = has_version;
            const auto reported = oversized_reported.find(name);
            const bool first_report = reported == oversized_reported.end();
            if (!first_report && !(reported->second && !kept))
                continue;

            std::string line = "Luau script ";
            if (first_report && !has_version)
                line += "not loaded: ";
            else if (kept)
                line += "not reloaded: ";
            else
                line += "unloaded: ";
            line.append(name.begin(), name.end());
            line += " is over the " + std::to_string(directory->max_source_bytes()) +
                    "-byte source limit";
            if (kept)
                line += "; its last working version keeps running";
            else if (!first_report && reported->second)
                line += " and the folder is at its max_scripts limit";
            line += " (raise max_source_bytes in vise.ini or move code into require() modules)";
            host.log(VISE_LOG_WARN, line);
            oversized_reported.insert_or_assign(name, kept);
        }
    }

    void release_all_owned_canvases() noexcept
    {
        if (active)
            active->release_owned_canvases();
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->release_owned_canvases();
        }
    }

    void release_gameui_resources() noexcept
    {
        if (active)
            active->detach_gameui();
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->detach_gameui();
        }
    }

    void release_spawn_resources() noexcept
    {
        if (active)
            active->detach_spawn();
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->detach_spawn();
        }
    }

    void unload_all(Script::UnloadReason reason) noexcept
    {
        if (active)
            active->unload(reason);
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->unload(reason);
        }
    }

    struct WatchedScript {
        std::optional<std::string> loaded_source;
        std::optional<std::string> rejected_source;
        ModuleVersions rejected_modules;
        ModuleVersions pending_modules;
        // Package entries reload on any entry or scripts/lib change, so their whole
        // module version map is the dependency set.
        ModuleVersions loaded_modules;
        ModuleVersions pending_shared;
        ModuleVersions pending_rejected_shared;
        ModuleVersions rejected_shared;
        std::optional<vise::luau::PackageInfo> package;
        std::unique_ptr<Script> active;
    };

    vise::Host host;
    vise_handle_t tick_handle{};
    vise_handle_t event_handle{};
    bool shutting_down = false;
    std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
    uint64_t ticks = 0;
    double last_tick_us = 0.0;
    double max_tick_us = 0.0;
    uint64_t perf_ticks = 0;
    double perf_last_ms = 0.0;
    double perf_max_ms = 0.0;
    double perf_total_ms = 0.0;
    std::optional<vise_luau_ui_bridge_v1> ui_bridge;
    std::atomic<const vise_gameui_api_v1*> gameui{nullptr};
    uint32_t gameui_generation = 0u; // serialized with dispatch by runtime_mutex
    std::atomic<const vise_spawn_intercept_api_v1*> spawn_bridge{nullptr};
    std::atomic<std::uint64_t> script_thread_token{0u};
    // How many scripts use each game texture set VISE holds: the hold goes
    // back to the game only when the last of them releases it.
    mutable std::mutex texture_set_users_mutex;
    mutable std::map<uint64_t, uint32_t> texture_set_users;
    // The host deduplicates stations by name. A candidate and the outgoing
    // script may both hold the same ID. Access is serialized by runtime_mutex.
    using StationOwner = std::pair<const Script*, uint32_t>;
    mutable std::vector<StationOwner> station_owners;
    MenuRegistry menus;
    EventBus event_bus;
    vise::luau::ScriptStorage queued_storage;
    std::optional<std::string> pending;
    std::unique_ptr<Script> active;
    std::optional<vise::luau::DirectoryWatch> directory;
    std::optional<vise::luau::PackageWatch> packages;
    vise::luau::LuauLimits limits;
    std::map<std::u8string, WatchedScript> watched;
    std::set<std::u8string> package_slot_reported;
    std::set<std::u8string> flat_slot_reported;
    // Oversized files already reported; the value is whether a running version was kept.
    std::map<std::u8string, bool> oversized_reported;
    std::map<std::u8string, bool> package_oversized_reported;
};

// A file's extension in lower case, dot included.
std::string lowercase_extension(const std::filesystem::path& file)
{
    const std::u8string ext_u8 = file.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

// A whole sound file, when it is 1 byte to `limit` bytes and can be read.
std::optional<std::vector<std::uint8_t>> read_sound_file(const std::filesystem::path& file,
                                                         std::size_t limit)
{
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec || size == 0u || size > limit)
        return std::nullopt;
    try {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        std::ifstream in(file, std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return std::nullopt;
        return bytes;
    } catch (const std::bad_alloc&) {
        return std::nullopt; // play_at gives nil, as for any file it cannot play
    }
}

// x, y and z of a place in the world, from three finite numbers at `first`.
std::array<double, 3> check_sound_place(lua_State* vm, int first, const char* api)
{
    std::array<double, 3> at{};
    for (int i = 0; i < 3; ++i) {
        at[static_cast<std::size_t>(i)] = luaL_checknumber(vm, first + i);
        if (!std::isfinite(at[static_cast<std::size_t>(i)]))
            luaL_errorL(vm, "%s x, y and z must be finite numbers", api);
    }
    return at;
}

// A sound id from argument 1: empty when it is no id play_at gives (it errors
// only when the argument is not a number).
std::optional<std::uint32_t> check_sound_id(lua_State* vm)
{
    const double id = luaL_checknumber(vm, 1);
    if (!std::isfinite(id) || std::trunc(id) != id || id < 1.0 || id > 4294967295.0)
        return std::nullopt;
    return static_cast<std::uint32_t>(id);
}

// One number from play_at's option table, or `fallback` when it is not there.
double read_sound_option(lua_State* vm, int table_idx, const char* field, double fallback)
{
    lua_getfield(vm, table_idx, field);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return fallback;
    }
    const bool is_number = lua_isnumber(vm, -1) != 0;
    const double value = is_number ? lua_tonumber(vm, -1) : 0.0;
    lua_pop(vm, 1);
    if (!is_number || !std::isfinite(value))
        luaL_errorL(vm, "audio.play_at option '%s' must be a finite number", field);
    return value;
}

bool is_relative_asset_subpath(std::string_view path, std::filesystem::path& out_rel)
{
    if (path.empty() || path.size() > 1024u || path.find('\0') != std::string_view::npos)
        return false;
    if (path.size() >= 2u &&
        std::isalpha(static_cast<unsigned char>(path[0])) != 0 &&
        path[1] == ':') {
        return false;
    }
    if (path.size() >= 2u &&
        ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/'))) {
        return false;
    }
    out_rel = utf8_path(path);
    return !out_rel.empty() && !out_rel.is_absolute() &&
           !out_rel.has_root_name() && !out_rel.has_root_directory();
}

bool script_font_file_ok(const Runtime* runtime, std::string_view path)
{
    if (runtime == nullptr || !runtime->directory.has_value())
        return false;
    std::filesystem::path rel_input;
    if (!is_relative_asset_subpath(path, rel_input))
        return false;
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::weakly_canonical(runtime->directory->directory(), ec);
    if (ec || root.empty())
        return false;
    const std::filesystem::path target =
        std::filesystem::weakly_canonical(root / rel_input, ec);
    if (ec || target == root)
        return false;
    const std::filesystem::path rel = std::filesystem::relative(target, root, ec);
    if (ec || rel.empty() || rel == "." || rel.is_absolute())
        return false;
    for (const auto& part : rel) {
        if (part == "..")
            return false;
    }
    const std::u8string ext_u8 = target.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".ttf" && ext != ".otf")
        return false;
    if (!std::filesystem::is_regular_file(target, ec) || ec)
        return false;
    const auto file_size = std::filesystem::file_size(target, ec);
    return !ec && file_size > 0u && file_size <= 32ull * 1024ull * 1024ull;
}

// A font a package resolves itself: the resolved file still has to be a real
// .ttf/.otf of 1 byte..32 MiB, exactly like a scripts-relative one.
bool font_file_ok(const std::filesystem::path& target)
{
    const std::u8string ext_u8 = target.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".ttf" && ext != ".otf")
        return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(target, ec) || ec)
        return false;
    const auto file_size = std::filesystem::file_size(target, ec);
    return !ec && file_size > 0u && file_size <= 32ull * 1024ull * 1024ull;
}

int Script::ui_load_font(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t length = 0;
    const char* path = luaL_checklstring(vm, 1, &length);
    if (length == 0 || length > 1024 || std::memchr(path, '\0', length) != nullptr) {
        lua_pushnil(vm);
        return 1;
    }
    const double size_px = luaL_checknumber(vm, 2);
    if (!std::isfinite(size_px) || size_px < 6.0 || size_px > 128.0) {
        lua_pushnil(vm);
        return 1;
    }
    const std::string_view path_view(path, length);
    std::string resolved_path;
    bool font_ok = false;
    if (self.package() && path_view.starts_with("@/")) {
        const auto asset = self.package_asset(path_view);
        if (asset) {
            const std::u8string utf8 = asset->u8string();
            resolved_path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
            path = resolved_path.c_str();
            font_ok = font_file_ok(*asset);
        }
    } else {
        font_ok = script_font_file_ok(self.runtime_, path_view);
    }
    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge == nullptr ||
        !ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, load_font),
                       sizeof(bridge->load_font)) ||
        bridge->load_font == nullptr || !font_ok) {
        lua_pushnil(vm);
        return 1;
    }
    const uint32_t handle = bridge->load_font(bridge->ctx, path, static_cast<float>(size_px));
    if (handle == 0u)
        lua_pushnil(vm);
    else
        lua_pushnumber(vm, static_cast<double>(handle));
    return 1;
}

int Script::ui_push_font(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "push_font");
    const double id = luaL_checknumber(vm, 1);
    if (!std::isfinite(id) || std::trunc(id) != id || id < 1.0 || id > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    if (self.font_stack_depth_ >= font_stack_limit ||
        !ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, push_font),
                       sizeof(bridge.push_font)) ||
        bridge.push_font == nullptr) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const int pushed = bridge.push_font(bridge.ctx, static_cast<uint32_t>(id));
    if (pushed == 0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    ++self.font_stack_depth_;
    lua_pushboolean(vm, 1);
    return 1;
}

int Script::ui_pop_font(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "pop_font");
    if (self.font_stack_depth_ <= self.font_stack_floor_)
        return 0;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_font), sizeof(bridge.pop_font)) &&
        bridge.pop_font != nullptr)
        bridge.pop_font(bridge.ctx);
    --self.font_stack_depth_;
    return 0;
}

int Script::ui_measure_text(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "measure_text");
    const char* text = luaL_checkstring(vm, 1);
    uint32_t font_id = 0u;
    if (!lua_isnoneornil(vm, 2)) {
        const double id = luaL_checknumber(vm, 2);
        if (!std::isfinite(id) || std::trunc(id) != id || id < 0.0 || id > 4294967295.0)
            luaL_argerror(vm, 2, "measure_text font_id must be a non-negative integer");
        font_id = static_cast<uint32_t>(id);
    }
    float width = 0.0f;
    float height = 0.0f;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, measure_text),
                      sizeof(bridge.measure_text)) &&
        bridge.measure_text != nullptr) {
        bridge.measure_text(bridge.ctx, text, font_id, &width, &height);
    }
    lua_pushnumber(vm, static_cast<double>(width));
    lua_pushnumber(vm, static_cast<double>(height));
    return 2;
}

int Script::ui_canvas_create(lua_State* vm)
{
    auto& self = script(vm);
    const double w_num = luaL_checknumber(vm, 1);
    const double h_num = luaL_checknumber(vm, 2);
    if (!std::isfinite(w_num) || std::trunc(w_num) != w_num || w_num < 1.0 || w_num > 4294967295.0)
        luaL_argerror(vm, 1, "canvas width must be a positive integer");
    if (!std::isfinite(h_num) || std::trunc(h_num) != h_num || h_num < 1.0 || h_num > 4294967295.0)
        luaL_argerror(vm, 2, "canvas height must be a positive integer");

    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge == nullptr ||
        !ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, create_canvas),
                       sizeof(bridge->create_canvas)) ||
        bridge->create_canvas == nullptr) {
        lua_pushnil(vm);
        return 1;
    }

    const uint32_t handle = bridge->create_canvas(
        bridge->ctx, static_cast<uint32_t>(w_num), static_cast<uint32_t>(h_num));
    if (handle == 0u) {
        lua_pushnil(vm);
        return 1;
    }
    self.owned_canvases_.push_back(handle);
    lua_pushnumber(vm, static_cast<double>(handle));
    return 1;
}

int Script::ui_canvas_update(lua_State* vm)
{
    auto& self = script(vm);
    const double id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(id_num) || std::trunc(id_num) != id_num || id_num < 1.0 ||
        id_num > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto id = static_cast<uint32_t>(id_num);

    std::size_t byte_len = 0u;
    const void* pixels = luaL_checkbuffer(vm, 2, &byte_len);
    uint32_t stride = 0u;
    if (!lua_isnoneornil(vm, 3)) {
        const double stride_num = luaL_checknumber(vm, 3);
        if (!std::isfinite(stride_num) || std::trunc(stride_num) != stride_num ||
            stride_num < 0.0 || stride_num > 4294967295.0) {
            luaL_argerror(vm, 3, "canvas stride must be a non-negative integer");
        }
        stride = static_cast<uint32_t>(stride_num);
    }

    const bool owned = std::find(self.owned_canvases_.begin(), self.owned_canvases_.end(), id) !=
                       self.owned_canvases_.end();
    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (!owned || pixels == nullptr || byte_len == 0u || bridge == nullptr ||
        !ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, update_canvas),
                       sizeof(bridge->update_canvas)) ||
        bridge->update_canvas == nullptr) {
        lua_pushboolean(vm, 0);
        return 1;
    }

    const int ok = bridge->update_canvas(
        bridge->ctx, id, static_cast<const uint8_t*>(pixels), byte_len, stride);
    lua_pushboolean(vm, ok != 0 ? 1 : 0);
    return 1;
}

int Script::ui_canvas_draw(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "canvas_draw");
    const double id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(id_num) || std::trunc(id_num) != id_num || id_num < 1.0 ||
        id_num > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto id = static_cast<uint32_t>(id_num);
    const float x = check_finite_float(vm, 2, "canvas_draw x must be finite");
    const float y = check_finite_float(vm, 3, "canvas_draw y must be finite");
    const float w = check_finite_float(vm, 4, "canvas_draw w must be finite");
    const float h = check_finite_float(vm, 5, "canvas_draw h must be finite");
    const float r = opt_finite_float(vm, 6, 1.0f, "canvas_draw r must be finite");
    const float g = opt_finite_float(vm, 7, 1.0f, "canvas_draw g must be finite");
    const float b = opt_finite_float(vm, 8, 1.0f, "canvas_draw b must be finite");
    const float a = opt_finite_float(vm, 9, 1.0f, "canvas_draw a must be finite");

    const bool owned = std::find(self.owned_canvases_.begin(), self.owned_canvases_.end(), id) !=
                       self.owned_canvases_.end();
    if (!owned || w <= 0.0f || h <= 0.0f ||
        !ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, draw_canvas),
                       sizeof(bridge.draw_canvas)) ||
        bridge.draw_canvas == nullptr) {
        lua_pushboolean(vm, 0);
        return 1;
    }

    const int drawn = bridge.draw_canvas(bridge.ctx, id, x, y, w, h, r, g, b, a);
    lua_pushboolean(vm, drawn != 0 ? 1 : 0);
    return 1;
}

int Script::ui_canvas_destroy(lua_State* vm)
{
    auto& self = script(vm);
    const double id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(id_num) || std::trunc(id_num) != id_num || id_num < 1.0 ||
        id_num > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto id = static_cast<uint32_t>(id_num);
    const auto it = std::find(self.owned_canvases_.begin(), self.owned_canvases_.end(), id);
    if (it == self.owned_canvases_.end()) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    self.owned_canvases_.erase(it);

    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge != nullptr &&
        ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, destroy_canvas),
                      sizeof(bridge->destroy_canvas)) &&
        bridge->destroy_canvas != nullptr) {
        bridge->destroy_canvas(bridge->ctx, id);
    }
    lua_pushboolean(vm, 1);
    return 1;
}

int Script::ui_viewport_size(lua_State* vm)
{
    const auto& self = script(vm);
    float width = 0.0f;
    float height = 0.0f;
    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge != nullptr &&
        ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, get_viewport_size),
                      sizeof(bridge->get_viewport_size)) &&
        bridge->get_viewport_size != nullptr) {
        bridge->get_viewport_size(bridge->ctx, &width, &height);
    }
    lua_pushnumber(vm, static_cast<double>(width));
    lua_pushnumber(vm, static_cast<double>(height));
    return 2;
}

int Script::ui_push_clip_rect(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "push_clip_rect");
    const float x = check_finite_float(vm, 1, "push_clip_rect x must be finite");
    const float y = check_finite_float(vm, 2, "push_clip_rect y must be finite");
    const float w = check_finite_float(vm, 3, "push_clip_rect w must be finite");
    const float h = check_finite_float(vm, 4, "push_clip_rect h must be finite");
    if (w < 0.0f)
        luaL_argerror(vm, 3, "push_clip_rect w must be non-negative");
    if (h < 0.0f)
        luaL_argerror(vm, 4, "push_clip_rect h must be non-negative");
    if (self.clip_stack_depth_ >= clip_stack_limit)
        luaL_errorL(vm, "UI clip stack overflow");
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, push_clip_rect),
                      sizeof(bridge.push_clip_rect)) &&
        bridge.push_clip_rect != nullptr) {
        bridge.push_clip_rect(bridge.ctx, x, y, w, h);
        ++self.clip_stack_depth_;
    }
    return 0;
}

int Script::ui_pop_clip_rect(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "pop_clip_rect");
    if (self.clip_stack_depth_ <= self.clip_stack_floor_)
        return 0;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_clip_rect),
                      sizeof(bridge.pop_clip_rect)) &&
        bridge.pop_clip_rect != nullptr) {
        bridge.pop_clip_rect(bridge.ctx);
    }
    --self.clip_stack_depth_;
    return 0;
}

int Script::ui_draw_rect_outline(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_rect_outline");
    const float x = check_finite_float(vm, 1, "draw_rect_outline x must be finite");
    const float y = check_finite_float(vm, 2, "draw_rect_outline y must be finite");
    const float w = check_finite_float(vm, 3, "draw_rect_outline w must be finite");
    const float h = check_finite_float(vm, 4, "draw_rect_outline h must be finite");
    const float r = check_finite_float(vm, 5, "draw_rect_outline r must be finite");
    const float g = check_finite_float(vm, 6, "draw_rect_outline g must be finite");
    const float b = check_finite_float(vm, 7, "draw_rect_outline b must be finite");
    const float a = check_finite_float(vm, 8, "draw_rect_outline a must be finite");
    const float rounding =
        opt_finite_float(vm, 9, 0.0f, "draw_rect_outline rounding must be finite");
    const float thickness =
        opt_finite_float(vm, 10, 1.0f, "draw_rect_outline thickness must be finite");
    if (w <= 0.0f || h <= 0.0f)
        return 0;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, draw_rect_outline),
                      sizeof(bridge.draw_rect_outline)) &&
        bridge.draw_rect_outline != nullptr) {
        bridge.draw_rect_outline(bridge.ctx, x, y, w, h, r, g, b, a, rounding, thickness);
    }
    return 0;
}

// The sound file a script names: a .wav or .opus file inside its scripts
// directory. Errors for a path that is not a string, empty, over 1024 bytes or
// with a NUL byte; empty for any other path that is no such file.
std::optional<std::filesystem::path> Script::audio_file(lua_State* vm, const char* api)
{
    auto& self = script(vm);
    std::size_t length = 0;
    const char* path = luaL_checklstring(vm, 1, &length);
    if (length == 0 || length > 1024)
        luaL_errorL(vm, "%s path must be 1 to 1024 bytes", api);
    if (std::memchr(path, '\0', length) != nullptr)
        luaL_errorL(vm, "%s path must not contain NUL bytes", api);
    if (!self.runtime_ || !self.runtime_->directory.has_value())
        return std::nullopt;

    const std::string_view path_view(path, length);
    std::optional<std::filesystem::path> target;
    if (self.package() && path_view.starts_with("@/")) {
        target = self.package_asset(path_view);
    } else {
        std::filesystem::path rel_input;
        if (!is_relative_asset_subpath(path_view, rel_input))
            return std::nullopt;
        std::error_code ec;
        const std::filesystem::path root =
            std::filesystem::weakly_canonical(self.runtime_->directory->directory(), ec);
        if (ec || root.empty())
            return std::nullopt;
        const std::filesystem::path candidate =
            std::filesystem::weakly_canonical(root / rel_input, ec);
        if (ec || candidate == root)
            return std::nullopt;
        const std::filesystem::path rel = std::filesystem::relative(candidate, root, ec);
        if (ec || rel.empty() || rel == "." || rel.is_absolute())
            return std::nullopt;
        for (const auto& part : rel) {
            if (part == "..")
                return std::nullopt;
        }
        target = candidate;
    }
    if (!target)
        return std::nullopt;
    const std::string ext = lowercase_extension(*target);
    std::error_code ec;
    if ((ext != ".wav" && ext != ".opus") || !std::filesystem::is_regular_file(*target, ec) ||
        ec) {
        return std::nullopt;
    }
    return target;
}

int Script::audio_play(lua_State* vm)
{
    const std::optional<std::filesystem::path> target = audio_file(vm, "audio.play");
    if (!target) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const bool is_opus = lowercase_extension(*target) == ".opus";

#if defined(_WIN32)
    const PlaySoundWFn play = play_sound_w();
    BOOL played = FALSE;
    if (play != nullptr) {
        // A .wav goes to WinMM as a file. An .opus file is decoded first and played from memory.
        played = is_opus ? (play_opus_file(play, *target) ? TRUE : FALSE)
                         : play(target->c_str(), nullptr, kSndFilename | kSndAsync | kSndNoDefault);
    }
    lua_pushboolean(vm, played ? 1 : 0);
#else
    (void)is_opus;
    lua_pushboolean(vm, 0);
#endif
    return 1;
}

int Script::audio_play_at(lua_State* vm)
{
    auto& self = script(vm);
    const std::optional<std::filesystem::path> target = audio_file(vm, "audio.play_at");
    const std::array<double, 3> at = check_sound_place(vm, 2, "audio.play_at");
    vise::luau::Reach reach;
    if (!lua_isnoneornil(vm, 5)) {
        luaL_checktype(vm, 5, LUA_TTABLE);
        reach.volume = read_sound_option(vm, 5, "volume", reach.volume);
        reach.inner = read_sound_option(vm, 5, "near", reach.inner);
        reach.outer = read_sound_option(vm, 5, "far", reach.outer);
        if (reach.volume < 0.0 || reach.volume > 4.0)
            luaL_errorL(vm, "audio.play_at volume must be 0 to 4");
        if (reach.inner <= 0.0 || reach.outer <= reach.inner)
            luaL_errorL(vm, "audio.play_at needs 0 < near < far");
    }
    std::optional<std::vector<std::uint8_t>> wav;
    // No file is read or decoded while every place is taken.
    if (target && vise::luau::spatial_has_room()) {
        if (lowercase_extension(*target) == ".opus") {
            const auto file = read_sound_file(*target, vise::luau::max_opus_file_bytes);
            if (file)
                wav = vise::luau::decode_ogg_opus_to_wav(*file);
        } else {
            wav = read_sound_file(*target, vise::luau::max_spatial_wav_bytes);
        }
    }
    const std::uint32_t id =
        wav ? vise::luau::spatial_play(&self, std::move(*wav), at[0], at[1], at[2], reach) : 0u;
    if (id == 0u)
        lua_pushnil(vm);
    else
        lua_pushnumber(vm, static_cast<double>(id));
    return 1;
}

int Script::audio_move(lua_State* vm)
{
    auto& self = script(vm);
    const std::optional<std::uint32_t> id = check_sound_id(vm);
    const std::array<double, 3> at = check_sound_place(vm, 2, "audio.move");
    lua_pushboolean(vm, id && vise::luau::spatial_move(&self, *id, at[0], at[1], at[2]) ? 1 : 0);
    return 1;
}

int Script::audio_stop(lua_State* vm)
{
    auto& self = script(vm);
    const std::optional<std::uint32_t> id = check_sound_id(vm);
    lua_pushboolean(vm, id && vise::luau::spatial_stop(&self, *id) ? 1 : 0);
    return 1;
}

int Script::audio_playing(lua_State* vm)
{
    auto& self = script(vm);
    const std::optional<std::uint32_t> id = check_sound_id(vm);
    lua_pushboolean(vm, id && vise::luau::spatial_playing(&self, *id) ? 1 : 0);
    return 1;
}

int Script::audio_listener(lua_State* vm)
{
    auto& self = script(vm);
    const std::array<double, 3> at = check_sound_place(vm, 1, "audio.listener");
    const double heading = luaL_checknumber(vm, 4);
    if (!std::isfinite(heading))
        luaL_errorL(vm, "audio.listener heading must be a finite number");
    vise::luau::spatial_set_ears(&self, vise::luau::Ears{at[0], at[1], at[2], heading});
    return 0;
}

int Script::require_module(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t name_len = 0;
    const char* name_ptr = luaL_checklstring(vm, 1, &name_len);
    const std::string_view name_view(name_ptr, name_len);

    if (!self.runtime_ || !self.runtime_->directory.has_value())
        luaL_errorL(vm, "require() is unavailable without a watched scripts directory");

    const std::string module_key(name_view);
    if (const auto it = self.module_cache_.find(module_key); it != self.module_cache_.end()) {
        lua_getref(vm, it->second);
        return 1;
    }

    if (self.module_loading_stack_.size() >= vise::luau::max_require_depth)
        luaL_errorL(vm, "require() nesting depth limit exceeded");

    std::string source;
    std::string file_key;
    std::string chunk_name;
    const bool package_module = name_view.starts_with("@/");
    try {
        const char* error = nullptr;
        if (package_module) {
            if (!self.package_)
                luaL_errorL(vm, "require() package modules are only available inside a package");
            const std::string_view local_name = name_view.substr(2u);
            const auto path =
                vise::luau::resolve_package_module_path(self.package_->root, local_name);
            if (!path) {
                error = "require() rejected invalid or missing package module";
            } else {
                // The file cache key is the canonical package module path, so two
                // spellings of one module share the loaded copy here as well.
                std::error_code canonical_ec;
                const auto canonical = std::filesystem::canonical(*path, canonical_ec);
                const auto key_utf8 = (canonical_ec ? *path : canonical).generic_u8string();
                file_key.assign(key_utf8.begin(), key_utf8.end());
                error = read_module_file(*path, self.runtime_->limits.max_source_bytes, source);
            }
            chunk_name = "@" + self.package_->id + "/scripts/lib/" +
                         std::string(local_name) + ".luau";
        } else {
            error = read_module(self.runtime_->directory->directory(), name_view,
                                self.runtime_->limits.max_source_bytes, source, &file_key);
            chunk_name = "@lib/" + module_key + ".luau";
        }
        // Package-local names are validated without the two-byte `@/` prefix,
        // and they get their own budget so local imports cannot crowd out the
        // shared modules the package poll watches.
        const std::size_t local_name_len = package_module ? name_len - 2u : name_len;
        if (local_name_len <= vise::luau::max_module_name_bytes) {
            const auto same_kind = std::count_if(
                self.dependencies.begin(), self.dependencies.end(),
                [package_module](const auto& dependency) {
                    return std::string_view(dependency.first).starts_with("@/") ==
                           package_module;
                });
            if (static_cast<std::size_t>(same_kind) < max_watched_modules_per_script) {
                ModuleVersion version;
                if (!error)
                    version = std::hash<std::string>{}(source);
                self.dependencies.try_emplace(module_key, version);
            }
        }
        if (error)
            luaL_errorL(vm, "%s", error);
    } catch (const std::bad_alloc&) {
        luaL_errorL(vm, "require() out of memory");
    }

    // The same file under another spelling of its name: hand back the module already loaded.
    if (const auto it = self.module_file_cache_.find(file_key); it != self.module_file_cache_.end()) {
        try {
            self.module_cache_.insert_or_assign(module_key, it->second);
        } catch (const std::bad_alloc&) {
            luaL_errorL(vm, "require() out of memory");
        }
        lua_getref(vm, it->second);
        return 1;
    }
    for (const auto& loading_file : self.module_loading_stack_) {
        if (loading_file == file_key)
            luaL_errorL(vm, "circular require detected: %s", module_key.c_str());
    }

    std::size_t bytecode_len = 0;
    const std::unique_ptr<char, FreeDeleter> bytecode(
        luau_compile(source.data(), source.size(), nullptr, &bytecode_len));
    if (!bytecode)
        luaL_errorL(vm, "require() failed to compile module");

    if (luau_load(vm, chunk_name.c_str(), bytecode.get(), bytecode_len, 0) != LUA_OK)
        lua_error(vm);

    self.module_loading_stack_.push_back(file_key);
    const int status = lua_pcall(vm, 0, 1, 0);
    self.module_loading_stack_.pop_back();

    if (status != LUA_OK)
        lua_error(vm);

    const int ref = lua_ref(vm, -1);
    self.module_cache_.insert_or_assign(module_key, ref);
    self.module_file_cache_.insert_or_assign(file_key, ref);
    return 1;
}

int Script::stats(lua_State* vm)
{
    const auto& self = script(vm);
    Runtime::StatsSnapshot snap{};
    if (self.runtime_)
        snap = self.runtime_->snapshot_stats(&self);

    lua_createtable(vm, 0, 8);
    lua_pushnumber(vm, snap.uptime_ms);
    lua_setfield(vm, -2, "uptime_ms");
    lua_pushnumber(vm, static_cast<double>(snap.ticks));
    lua_setfield(vm, -2, "ticks");
    lua_pushnumber(vm, static_cast<double>(snap.scripts_loaded));
    lua_setfield(vm, -2, "scripts_loaded");
    lua_pushnumber(vm, static_cast<double>(snap.active_listeners));
    lua_setfield(vm, -2, "active_listeners");
    lua_pushnumber(vm, static_cast<double>(snap.active_timers));
    lua_setfield(vm, -2, "active_timers");
    lua_pushnumber(vm, static_cast<double>(snap.storage_keys));
    lua_setfield(vm, -2, "storage_keys");
    lua_pushnumber(vm, snap.last_tick_us);
    lua_setfield(vm, -2, "last_tick_us");
    lua_pushnumber(vm, snap.max_tick_us);
    lua_setfield(vm, -2, "max_tick_us");
    return 1;
}

int Script::perf_stats(lua_State* vm)
{
    const auto& self = script(vm);
    Runtime::PerfSnapshot snap{};
    if (self.runtime_)
        snap = self.runtime_->snapshot_perf();

    lua_createtable(vm, 0, 5);
    lua_pushnumber(vm, static_cast<double>(snap.ticks));
    lua_setfield(vm, -2, "ticks");
    lua_pushnumber(vm, snap.total_last_ms);
    lua_setfield(vm, -2, "total_last_ms");
    lua_pushnumber(vm, snap.total_avg_ms);
    lua_setfield(vm, -2, "total_avg_ms");
    lua_pushnumber(vm, snap.total_max_ms);
    lua_setfield(vm, -2, "total_max_ms");

    lua_createtable(vm, static_cast<int>(snap.scripts.size()), 0);
    for (std::size_t i = 0; i < snap.scripts.size(); ++i) {
        const auto& item = snap.scripts[i];
        lua_createtable(vm, 0, 9);
        lua_pushlstring(vm, item.name.data(), item.name.size());
        lua_setfield(vm, -2, "name");
        lua_pushnumber(vm, static_cast<double>(item.stats.ticks));
        lua_setfield(vm, -2, "ticks");
        lua_pushnumber(vm, item.stats.last_ms);
        lua_setfield(vm, -2, "last_ms");
        lua_pushnumber(vm, item.stats.avg_ms);
        lua_setfield(vm, -2, "avg_ms");
        lua_pushnumber(vm, item.stats.max_ms);
        lua_setfield(vm, -2, "max_ms");
        lua_pushnumber(vm, item.stats.total_ms);
        lua_setfield(vm, -2, "total_ms");
        lua_pushnumber(vm, item.stats.memory_kb);
        lua_setfield(vm, -2, "memory_kb");
        lua_pushnumber(vm, static_cast<double>(item.stats.handlers));
        lua_setfield(vm, -2, "handlers");
        lua_pushnumber(vm, static_cast<double>(item.stats.timers));
        lua_setfield(vm, -2, "timers");
        lua_rawseti(vm, -2, static_cast<int>(i + 1));
    }
    lua_setfield(vm, -2, "scripts");
    return 1;
}

int Script::perf_reset(lua_State* vm)
{
    auto& self = script(vm);
    if (self.runtime_)
        self.runtime_->reset_perf();
    return 0;
}

int Script::perf_now_ms(lua_State* vm)
{
    const auto& self = script(vm);
    lua_pushnumber(vm, self.runtime_ ? self.runtime_->now_ms() : 0.0);
    return 1;
}

// ---------------------------------------------------------------------------
// vise.gameui: thin wrappers over the native Game UI table (vise/game_ui.hpp).
// Success returns the id (or true); a refusal returns false and the status
// name. Every surface exists; unimplemented ones answer "not_supported".
// ---------------------------------------------------------------------------

bool gameui_bridge_has(const vise_gameui_api_v1& bridge, std::size_t offset, std::size_t width)
{
    return static_cast<std::size_t>(bridge.size) >= offset + width;
}

bool gameui_has_text_keys(const vise_gameui_api_v1& bridge)
{
    return gameui_bridge_has(bridge, offsetof(vise_gameui_api_v1, text_key_release),
                             sizeof(bridge.text_key_release)) &&
           bridge.text_key && bridge.text_key_release;
}

bool gameui_has_map_styles(const vise_gameui_api_v1& bridge)
{
    return gameui_bridge_has(bridge, offsetof(vise_gameui_api_v1, map_style_remove),
                             sizeof(bridge.map_style_remove)) &&
           bridge.map_style_add && bridge.map_style_remove;
}

bool gameui_has_map_sprites(const vise_gameui_api_v1& bridge)
{
    return gameui_bridge_has(bridge, offsetof(vise_gameui_api_v1, map_sprite_remove),
                             sizeof(bridge.map_sprite_remove)) &&
           bridge.map_sprite_add && bridge.map_sprite_remove;
}

bool gameui_has_map_rows(const vise_gameui_api_v1& bridge)
{
    return gameui_bridge_has(bridge, offsetof(vise_gameui_api_v1, map_row_remove),
                             sizeof(bridge.map_row_remove)) &&
           bridge.map_row_add && bridge.map_row_remove;
}

const vise_gameui_api_v1* Script::bound_gameui() const noexcept
{
    const auto* bridge = runtime_ ? runtime_->gameui.load(std::memory_order_acquire) : nullptr;
    if (!bridge || bridge->size < offsetof(vise_gameui_api_v1, game_atlas) ||
        bridge->version != VISE_GAMEUI_API_VERSION || !bridge->ctx)
        return nullptr;
    return bridge;
}

const vise_gameui_api_v1* Script::gameui_bridge(lua_State* vm)
{
    return script(vm).bound_gameui();
}

// A restarted core clears its holds if the bridge was unbound first.
void Script::release_gameui_map_styles() noexcept
{
    const auto* bridge = bound_gameui();
    if (bridge && gameui_has_map_styles(*bridge)) {
        for (const auto& [hash, hold] : gameui_map_styles_) {
            for (uint32_t i = 0; i < hold.holds; ++i)
                (void)bridge->map_style_remove(bridge->ctx, hash);
        }
    }
    gameui_map_styles_.clear();
}

void Script::discard_gameui_map_styles(const Script* running) noexcept
{
    const auto* bridge = bound_gameui();
    if (running && bridge && gameui_has_map_styles(*bridge)) {
        for (const auto& entry : gameui_map_styles_) {
            const auto kept = running->gameui_map_styles_.find(entry.first);
            if (kept == running->gameui_map_styles_.end())
                continue;
            auto style = kept->second.style;
            style.name = kept->second.name.c_str();
            uint32_t hash = 0u;
            if (bridge->map_style_add(bridge->ctx, &style, &hash) == VISE_OK)
                (void)bridge->map_style_remove(bridge->ctx, hash);
        }
    }
    release_gameui_map_styles();
}

void Script::release_gameui_map_sprites() noexcept
{
    const auto* bridge = bound_gameui();
    if (bridge && gameui_has_map_sprites(*bridge)) {
        for (const auto& [hash, hold] : gameui_map_sprites_) {
            for (uint32_t i = 0; i < hold.holds; ++i)
                (void)bridge->map_sprite_remove(bridge->ctx, hash);
        }
    }
    gameui_map_sprites_.clear();
}

void Script::discard_gameui_map_sprites(const Script* running) noexcept
{
    const auto* bridge = bound_gameui();
    if (running && bridge && gameui_has_map_sprites(*bridge)) {
        for (const auto& entry : gameui_map_sprites_) {
            const auto kept = running->gameui_map_sprites_.find(entry.first);
            if (kept == running->gameui_map_sprites_.end() || kept->second.revision == 0u)
                continue;
            vise_gameui_map_sprite_v1 restore{};
            restore.size = sizeof(restore);
            restore.flags = VISE_GAMEUI_MAP_SPRITE_RESTORE;
            restore.name = kept->second.name.c_str();
            restore.restore_revision = kept->second.revision;
            uint32_t hash = 0u;
            const vise_status_t restore_status = bridge->map_sprite_add(bridge->ctx, &restore, &hash);
            if (restore_status != VISE_OK) {
                host_.log(VISE_LOG_WARN, "Failed to restore previous map sprite revision during reload rollback");
            } else if (bridge->map_sprite_remove(bridge->ctx, hash) != VISE_OK) {
                host_.log(VISE_LOG_WARN, "Failed to release balancing map sprite hold during reload rollback");
            }
        }
    }
    release_gameui_map_sprites();
}

void Script::inherit_gameui_map_rows(Script& retiring) noexcept
{
    for (auto& [hash, hold] : gameui_map_rows_) {
        if (auto prior = retiring.gameui_map_rows_.extract(hash))
            hold.holds += prior.mapped().holds;
    }
    gameui_map_rows_.merge(retiring.gameui_map_rows_);
}

void Script::release_gameui_map_rows(const Script* restore) noexcept
{
    const auto* bridge = bound_gameui();
    if (!bridge || !gameui_has_map_rows(*bridge))
        return;

    const auto apply = [&](const GameUiMapRowHold& saved, uint32_t parent, GameUiMapRowHold& live) {
        vise_gameui_map_row_v1 row{};
        row.size = sizeof(row);
        row.name = saved.name.c_str();
        row.label = saved.label.c_str();
        row.parent = parent;
        if (!parent) {
            row.flags = saved.flags;
            row.image_path = saved.image_path.empty() ? nullptr : saved.image_path.c_str();
        }
        uint32_t hash = 0u;
        const auto status = bridge->map_row_add(bridge->ctx, &row, &hash);
        if (status == VISE_OK) {
            ++live.holds;
            live.parent = parent;
        }
        return status;
    };

    decltype(gameui_map_rows_) restored;
    while (!gameui_map_rows_.empty()) {
        const auto before = gameui_map_rows_.size();
        uint32_t blocked_parent = 0u;
        for (auto it = gameui_map_rows_.begin(); it != gameui_map_rows_.end();) {
            if (restore) {
                const auto kept = restore->gameui_map_rows_.find(it->first);
                if (kept != restore->gameui_map_rows_.end() && kept->second.holds != 0u) {
                    const auto& saved = kept->second;
                    const auto status = apply(saved, saved.parent, it->second);
                    if (status == VISE_OK) {
                        restored.insert(gameui_map_rows_.extract(it++));
                    } else {
                        if (status == VISE_ERR_OUT_OF_MEMORY && !saved.parent && it->second.parent)
                            blocked_parent = it->second.parent;
                        ++it;
                    }
                    continue;
                }
            }
            auto& holds = it->second.holds;
            while (holds && bridge->map_row_remove(bridge->ctx, it->first) == VISE_OK)
                --holds;
            if (holds == 0u)
                it = gameui_map_rows_.erase(it);
            else
                ++it;
        }
        if (gameui_map_rows_.size() < before)
            continue;
        if (!blocked_parent)
            break;

        // A promoted group can occupy its own parent's slot. Group blocked
        // rows under one live parent, preferring a row that won't move.
        uint32_t temporary = blocked_parent;
        for (const auto& [hash, saved] : restore->gameui_map_rows_) {
            if (!saved.parent && !gameui_map_rows_.contains(hash)) {
                temporary = hash;
                break;
            }
        }
        bool moved = false;
        for (auto& [hash, live] : gameui_map_rows_) {
            if (hash == temporary || live.parent == temporary)
                continue;
            const auto kept = restore->gameui_map_rows_.find(hash);
            if (kept != restore->gameui_map_rows_.end() && (live.parent || kept->second.parent) &&
                apply(kept->second, temporary, live) == VISE_OK)
                moved = true;
        }
        if (!moved)
            break;
    }

    if (restore) {
        if (!gameui_map_rows_.empty())
            runtime_->host.log(VISE_LOG_WARN, "failed to restore pause-map rows after rejected reload");
        gameui_map_rows_.merge(restored);
        release_gameui_map_rows();
    }
}

int push_gameui_status(lua_State* vm, vise_status_t status)
{
    lua_pushboolean(vm, 0);
    lua_pushstring(vm, vise_status_name(status));
    return 2;
}

int push_gameui_unavailable(lua_State* vm)
{
    lua_pushboolean(vm, 0);
    lua_pushliteral(vm, "game ui bridge unavailable");
    return 2;
}

int push_gameui_id(lua_State* vm, vise_status_t status, uint32_t id)
{
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(id));
    return 1;
}

int push_gameui_ok(lua_State* vm, vise_status_t status)
{
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushboolean(vm, 1);
    return 1;
}

bool read_gameui_kind(lua_State* vm, int index, int32_t& out)
{
    if (lua_type(vm, index) == LUA_TNUMBER) {
        const double value = lua_tonumber(vm, index);
        if (value < 0.0 || value > static_cast<double>(VISE_GAMEUI_NOTICE_CHOICE) ||
            value != static_cast<double>(static_cast<int32_t>(value)))
            return false;
        out = static_cast<int32_t>(value);
        return true;
    }
    const char* name = luaL_checkstring(vm, index);
    struct Kind {
        const char* name;
        int32_t value;
    };
    static constexpr Kind kinds[] = {
        {"tip", VISE_GAMEUI_NOTICE_TIP},       {"toast", VISE_GAMEUI_NOTICE_TOAST},
        {"banner", VISE_GAMEUI_NOTICE_BANNER}, {"big", VISE_GAMEUI_NOTICE_BIG},
        {"card", VISE_GAMEUI_NOTICE_CARD},     {"choice", VISE_GAMEUI_NOTICE_CHOICE},
    };
    for (const auto& kind : kinds) {
        if (std::strcmp(name, kind.name) == 0) {
            out = kind.value;
            return true;
        }
    }
    return false;
}

bool read_gameui_u64(lua_State* vm, int index, uint64_t& out)
{
    out = 0u;
    if (lua_isnoneornil(vm, index))
        return true;
    if (lua_type(vm, index) == LUA_TSTRING) {
        // The whole string, decimal or 0x hex: no sign, no NUL, no overflow.
        std::size_t len = 0u;
        const char* text = lua_tolstring(vm, index, &len);
        uint64_t value = 0u;
        if (!text || !parse_u64_string(std::string_view(text, len), value))
            return false;
        out = value;
        return true;
    }
    if (lua_type(vm, index) == LUA_TNUMBER) {
        const double value = lua_tonumber(vm, index);
        if (!std::isfinite(value) || value < 0.0 || value > 9007199254740992.0 ||
            value != std::floor(value))
            return false;
        out = static_cast<uint64_t>(value);
        return true;
    }
    return false;
}

const char* optional_gameui_text(lua_State* vm, int index)
{
    return lua_isnoneornil(vm, index) ? "" : luaL_checkstring(vm, index);
}

// Answers and groups allow four labels, pages allow five. `storage` keeps the
// bytes alive while `pointers` are passed to the bridge.
bool read_gameui_strings(
    lua_State* vm,
    int index,
    std::vector<std::string>& storage,
    std::vector<const char*>& pointers,
    int limit = 4)
{
    storage.clear();
    pointers.clear();
    if (lua_isnoneornil(vm, index))
        return true;
    if (lua_type(vm, index) != LUA_TTABLE)
        return false;
    const auto count = static_cast<int>(lua_objlen(vm, index));
    if (count > limit)
        return false;
    storage.reserve(static_cast<std::size_t>(count));
    for (int i = 1; i <= count; ++i) {
        lua_rawgeti(vm, index, i);
        if (lua_type(vm, -1) != LUA_TSTRING) {
            lua_pop(vm, 1);
            return false;
        }
        storage.emplace_back(lua_tostring(vm, -1));
        lua_pop(vm, 1);
    }
    pointers.reserve(storage.size());
    for (const auto& text : storage)
        pointers.push_back(text.c_str());
    return true;
}

int Script::gameui_available(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    lua_pushboolean(vm, bridge && bridge->available != 0u ? 1 : 0);
    return 1;
}

int Script::gameui_generation(lua_State* vm)
{
    const auto* runtime = script(vm).owner_runtime();
    lua_pushnumber(vm, runtime ? runtime->gameui_generation : 0u);
    return 1;
}

int Script::gameui_status(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge) {
        lua_pushliteral(vm, "game ui bridge unavailable");
        return 1;
    }
    const char* text = "";
    if (bridge->status && bridge->status(bridge->ctx, &text) == VISE_OK && text) {
        if (gameui_has_map_styles(*bridge) && gameui_has_map_sprites(*bridge) &&
            gameui_has_map_rows(*bridge)) {
            lua_pushstring(vm, text);
        } else {
            try {
                std::string status(text);
                if (!gameui_has_map_styles(*bridge)) {
                    const std::size_t pos = status.find("map=ready");
                    if (pos != std::string::npos)
                        status.replace(pos, 9u, "map=not_supported");
                }
                if (!gameui_has_map_sprites(*bridge)) {
                    const std::size_t pos = status.find("map_sprites=ready");
                    if (pos != std::string::npos)
                        status.replace(pos, 17u, "map_sprites=not_supported");
                }
                if (!gameui_has_map_rows(*bridge)) {
                    const std::size_t pos = status.find("map_rows=ready");
                    if (pos != std::string::npos)
                        status.replace(pos, 14u, "map_rows=not_supported");
                }
                lua_pushlstring(vm, status.data(), status.size());
            } catch (...) {
                lua_pushstring(vm, text);
            }
        }
    } else {
        lua_pushliteral(vm, "status unavailable");
    }
    return 1;
}

int Script::gameui_notice(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->notice_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    int32_t kind = 0;
    if (!read_gameui_kind(vm, 1, kind)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "bad notice kind");
        return 2;
    }
    const char* title = optional_gameui_text(vm, 2);
    const char* body = optional_gameui_text(vm, 3);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 4, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key (number or decimal/0x string)");
        return 2;
    }
    const double seconds = lua_isnoneornil(vm, 5) ? 0.0 : luaL_checknumber(vm, 5);
    std::vector<std::string> storage;
    std::vector<const char*> answers;
    if (!read_gameui_strings(vm, 6, storage, answers)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "answers must be an array of at most 4 strings");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->notice_show(bridge->ctx, kind, title, body, picture,
                            static_cast<float>(seconds),
                            answers.empty() ? nullptr : answers.data(),
                            static_cast<uint32_t>(answers.size()), &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_hud(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->hud_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const auto type = static_cast<int32_t>(luaL_checkinteger(vm, 1));
    const char* title = optional_gameui_text(vm, 2);
    const char* body = optional_gameui_text(vm, 3);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 4, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key (number or decimal/0x string)");
        return 2;
    }
    const double seconds = lua_isnoneornil(vm, 5) ? 0.0 : luaL_checknumber(vm, 5);
    std::vector<std::string> storage;
    std::vector<const char*> answers;
    if (!read_gameui_strings(vm, 6, storage, answers)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "answers must be an array of at most 4 strings");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->hud_show(bridge->ctx, type, title, body, picture,
                         static_cast<float>(seconds),
                         answers.empty() ? nullptr : answers.data(),
                         static_cast<uint32_t>(answers.size()), &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_hud_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->hud_poll)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    int32_t answer = 0;
    const vise_status_t status = bridge->hud_poll(bridge->ctx, id, &answer);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(answer));
    return 1;
}

int Script::gameui_cancel(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->notice_cancel)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->notice_cancel(bridge->ctx, id));
}

bool read_gameui_id(lua_State* vm, int index, uint32_t& id)
{
    uint64_t value = 0u;
    if (lua_type(vm, index) != LUA_TNUMBER || !read_gameui_u64(vm, index, value) ||
        value == 0u || value > (std::numeric_limits<uint32_t>::max)())
        return false;
    id = static_cast<uint32_t>(value);
    return true;
}

// Reserve before making a host call so allocation failure cannot orphan a handle.
template <typename Add, typename... Args>
int add_gameui_entry(lua_State* vm, std::vector<uint32_t>& owned, Add add, void* ctx, Args... args)
{
    try {
        owned.reserve(owned.size() + 1u);
    } catch (...) {
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    uint32_t id = 0u;
    const auto status = add(ctx, args..., &id);
    if (status != VISE_OK || id == 0u)
        return push_gameui_status(vm, status == VISE_OK ? VISE_ERR_INTERNAL : status);
    owned.push_back(id);
    return push_gameui_id(vm, status, id);
}

template <typename Remove>
int remove_gameui_entry(lua_State* vm, std::vector<uint32_t>& owned, Remove remove, void* ctx)
{
    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const auto it = std::find(owned.begin(), owned.end(), id);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const auto status = remove(ctx, id);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND)
        owned.erase(it);
    return push_gameui_ok(vm, status);
}

int Script::gameui_prompt(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->prompt_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* desc = luaL_checkstring(vm, 1);
    return add_gameui_entry(vm, script(vm).owned_prompts_, bridge->prompt_show, bridge->ctx,
                            desc);
}

int Script::gameui_prompt_pressed(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->prompt_pressed)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& owned = script(vm).owned_prompts_;
    const auto it = std::find(owned.begin(), owned.end(), id);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    int32_t pressed = 0;
    const vise_status_t status = bridge->prompt_pressed(bridge->ctx, id, &pressed);
    if (status == VISE_ERR_NOT_FOUND)
        owned.erase(it);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushboolean(vm, pressed != 0 ? 1 : 0);
    return 1;
}

int Script::gameui_prompt_hide(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->prompt_hide)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    return remove_gameui_entry(vm, script(vm).owned_prompts_, bridge->prompt_hide,
                               bridge->ctx);
}

int Script::gameui_group(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->group_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* heading = optional_gameui_text(vm, 1);
    std::vector<std::string> storage;
    std::vector<const char*> choices;
    if (!read_gameui_strings(vm, 2, storage, choices) || choices.empty()) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "choices must be an array of 1 to 4 strings");
        return 2;
    }
    return add_gameui_entry(vm, script(vm).owned_groups_, bridge->group_show, bridge->ctx,
                            heading, choices.data(), static_cast<uint32_t>(choices.size()));
}

int Script::gameui_group_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->group_poll)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& owned = script(vm).owned_groups_;
    const auto it = std::find(owned.begin(), owned.end(), id);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    int32_t choice = 0;
    const vise_status_t status = bridge->group_poll(bridge->ctx, id, &choice);
    if (status == VISE_ERR_NOT_FOUND || (status == VISE_OK && choice > 0))
        owned.erase(it);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(choice));
    return 1;
}

int Script::gameui_group_close(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->group_close)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    return remove_gameui_entry(vm, script(vm).owned_groups_, bridge->group_close,
                               bridge->ctx);
}

int Script::gameui_page(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->page_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* heading = luaL_checkstring(vm, 1);
    const char* body = luaL_checkstring(vm, 2);
    std::vector<std::string> storage;
    std::vector<const char*> buttons;
    if (!read_gameui_strings(vm, 3, storage, buttons, 5) || buttons.empty()) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "buttons must be an array of 1 to 5 strings");
        return 2;
    }
    uint64_t priority = 0u;
    uint64_t background = 0u;
    if (!read_gameui_u64(vm, 4, priority) || priority > 255u ||
        !read_gameui_u64(vm, 5, background) || background > 6u)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    uint64_t handle = 0u;
    auto& owned = script(vm).owned_pages_;
    try {
        owned.reserve(owned.size() + 1u);
    } catch (...) {
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    const vise_status_t status =
        bridge->page_show(bridge->ctx, heading, body, buttons.data(),
                          static_cast<uint32_t>(buttons.size()), static_cast<uint32_t>(priority),
                          static_cast<uint32_t>(background), &handle);
    if (status != VISE_OK || handle == 0u)
        return push_gameui_status(vm, status == VISE_OK ? VISE_ERR_INTERNAL : status);
    owned.push_back(handle);
    std::array<char, 19> text{};
    std::snprintf(text.data(), text.size(), "0x%016llX",
                  static_cast<unsigned long long>(handle));
    lua_pushstring(vm, text.data());
    return 1;
}

int Script::gameui_page_close(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->page_close)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t handle = 0u;
    if (!read_gameui_u64(vm, 1, handle) || handle == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "handle must be a non-zero 64-bit key");
        return 2;
    }
    auto& owned = script(vm).owned_pages_;
    const auto it = std::find(owned.begin(), owned.end(), handle);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const auto status = bridge->page_close(bridge->ctx, handle);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND)
        owned.erase(it);
    return push_gameui_ok(vm, status);
}

int Script::gameui_page_update(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->page_update)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t handle = 0u;
    if (!read_gameui_u64(vm, 1, handle) || handle == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "handle must be a non-zero 64-bit key");
        return 2;
    }
    auto& owned = script(vm).owned_pages_;
    const auto it = std::find(owned.begin(), owned.end(), handle);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const char* heading = lua_isnoneornil(vm, 2) ? "" : luaL_checkstring(vm, 2);
    const char* body = luaL_checkstring(vm, 3);
    if (!lua_isnoneornil(vm, 4)) {
        if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, page_update_buttons),
                               sizeof(bridge->page_update_buttons)) || !bridge->page_update_buttons)
            return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
        std::vector<std::string> storage;
        std::vector<const char*> buttons;
        if (!read_gameui_strings(vm, 4, storage, buttons, 5) || buttons.empty())
            return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
        return push_gameui_ok(vm, bridge->page_update_buttons(
            bridge->ctx, handle, heading, body, buttons.data(), static_cast<uint32_t>(buttons.size())));
    }
    return push_gameui_ok(vm, bridge->page_update(bridge->ctx, handle, heading, body));
}

int Script::gameui_page_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->page_poll)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t handle = 0u;
    if (!read_gameui_u64(vm, 1, handle) || handle == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "handle must be a non-zero 64-bit key");
        return 2;
    }
    auto& owned = script(vm).owned_pages_;
    const auto it = std::find(owned.begin(), owned.end(), handle);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    int32_t slot = 0;
    const vise_status_t status = bridge->page_poll(bridge->ctx, handle, &slot);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(slot));
    return 1;
}

int Script::gameui_phone_app_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_app_add || !bridge->phone_app_remove)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    uint64_t icon = 0u;
    uint64_t stock_id = 0u;
    if (!read_gameui_u64(vm, 3, icon) || lua_type(vm, 1) != LUA_TSTRING ||
        (!lua_isnoneornil(vm, 2) && lua_type(vm, 2) != LUA_TSTRING) ||
        (!lua_isnoneornil(vm, 4) && lua_type(vm, 4) != LUA_TNUMBER) ||
        !read_gameui_u64(vm, 4, stock_id) || stock_id > (std::numeric_limits<uint32_t>::max)())
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    // A 4th argument makes the tile a clone of that stock app.
    if (stock_id != 0u &&
        (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_app_add_clone),
                            sizeof(bridge->phone_app_add_clone)) ||
         !bridge->phone_app_add_clone))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    std::size_t name_size = 0u;
    std::size_t label_size = 0u;
    const char* name = lua_tolstring(vm, 1, &name_size);
    const char* label = lua_tolstring(vm, 2, &label_size);
    if (!name_size || std::memchr(name, '\0', name_size) ||
        (label && std::memchr(label, '\0', label_size)))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    auto& owned = script(vm).owned_phone_apps_;
    try {
        owned.reserve(owned.size() + 1u);
    } catch (...) {
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    uint32_t id = 0u;
    const auto status =
        stock_id != 0u
            ? bridge->phone_app_add_clone(bridge->ctx, name, label, icon,
                                          static_cast<uint32_t>(stock_id), &id)
            : bridge->phone_app_add(bridge->ctx, name, label, icon, &id);
    if (id != 0u && (status == VISE_OK || status == VISE_ERR_UNAVAILABLE)) {
        // The core returns the allocated id even when the home grid is closed.
        if (std::find(owned.begin(), owned.end(), id) == owned.end())
            owned.push_back(id);
        return push_gameui_id(vm, VISE_OK, id);
    }
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_app_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_app_remove)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& owned = script(vm).owned_phone_apps_;
    const auto it = std::find(owned.begin(), owned.end(), id);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const auto status = bridge->phone_app_remove(bridge->ctx, id);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND)
        owned.erase(it);
    return push_gameui_ok(vm, status);
}

int Script::gameui_phone_app_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_app_poll),
                           sizeof(bridge->phone_app_poll)) || !bridge->phone_app_poll)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const auto& owned = script(vm).owned_phone_apps_;
    if (std::find(owned.begin(), owned.end(), id) == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    uint32_t opened_id = 0u;
    const auto status = bridge->phone_app_poll(bridge->ctx, id, &opened_id);
    return push_gameui_id(vm, status, opened_id);
}

// vise.gameui.phone.app_lock(id, locked) -> true | false, reason
int Script::gameui_phone_app_lock(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_app_lock),
                           sizeof(bridge->phone_app_lock)) || !bridge->phone_app_lock)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id) || lua_type(vm, 2) != LUA_TBOOLEAN)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const auto& owned = script(vm).owned_phone_apps_;
    if (std::find(owned.begin(), owned.end(), id) == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    return push_gameui_ok(vm, bridge->phone_app_lock(bridge->ctx, id, lua_toboolean(vm, 2) ? 1 : 0));
}

// A label hash: a nonzero 32-bit number.
bool read_gameui_hash(lua_State* vm, int index, uint32_t& hash)
{
    uint64_t value = 0u;
    if (lua_type(vm, index) != LUA_TNUMBER || !read_gameui_u64(vm, index, value) ||
        value == 0u || value > (std::numeric_limits<uint32_t>::max)())
        return false;
    hash = static_cast<uint32_t>(value);
    return true;
}

// vise.gameui.phone.label_watch(hash, on?) -> true | false, reason
int Script::gameui_phone_label_watch(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_label_watch),
                           sizeof(bridge->phone_label_watch)) || !bridge->phone_label_watch)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t hash = 0u;
    if (!read_gameui_hash(vm, 1, hash))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const int on = lua_isnoneornil(vm, 2) ? 1 : lua_toboolean(vm, 2);
    auto& owned = script(vm).owned_label_watches_;
    const auto it = std::find(owned.begin(), owned.end(), hash);
    if ((it != owned.end()) == (on != 0))
        return push_gameui_ok(vm, VISE_OK);
    if (on) {
        try {
            owned.reserve(owned.size() + 1u);
        } catch (...) {
            return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
        }
        const vise_status_t status = bridge->phone_label_watch(bridge->ctx, hash, 1);
        if (status == VISE_OK)
            owned.push_back(hash);
        return push_gameui_ok(vm, status);
    }
    // Off always lets go of the hold; a status only tells about the rows.
    owned.erase(it);
    return push_gameui_ok(vm, bridge->phone_label_watch(bridge->ctx, hash, 0));
}

// vise.gameui.phone.label_show(hash, shown_hash) -> true | false, reason
int Script::gameui_phone_label_show(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_label_show),
                           sizeof(bridge->phone_label_show)) || !bridge->phone_label_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t hash = 0u;
    uint32_t shown = 0u;
    if (!read_gameui_hash(vm, 1, hash) || !read_gameui_hash(vm, 2, shown))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    return push_gameui_ok(vm, bridge->phone_label_show(bridge->ctx, hash, shown));
}

// vise.gameui.phone.label_rows(hash, on?) -> true | false, reason
int Script::gameui_phone_label_rows(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_label_rows),
                           sizeof(bridge->phone_label_rows)) || !bridge->phone_label_rows)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t hash = 0u;
    if (!read_gameui_hash(vm, 1, hash))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const int on = lua_isnoneornil(vm, 2) ? 1 : lua_toboolean(vm, 2);
    return push_gameui_ok(vm, bridge->phone_label_rows(bridge->ctx, hash, on));
}

bool gameui_contacts_present(const vise_gameui_api_v1& bridge) noexcept
{
    return gameui_bridge_has(bridge, offsetof(vise_gameui_api_v1, phone_contact_poll),
                             sizeof(bridge.phone_contact_poll)) &&
           bridge.phone_contact_add && bridge.phone_contact_remove && bridge.phone_contact_poll;
}

int Script::gameui_phone_contact_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_contacts_present(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    uint32_t requested_id = 0u;
    uint64_t picture = 0u;
    if ((!lua_isnoneornil(vm, 4) && !read_gameui_id(vm, 4, requested_id)) ||
        !read_gameui_u64(vm, 3, picture) || lua_type(vm, 1) != LUA_TSTRING ||
        (!lua_isnoneornil(vm, 2) && lua_type(vm, 2) != LUA_TSTRING))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    std::size_t name_size = 0u;
    std::size_t subtitle_size = 0u;
    const char* name = lua_tolstring(vm, 1, &name_size);
    const bool has_subtitle = lua_type(vm, 2) == LUA_TSTRING;
    const char* subtitle = has_subtitle ? lua_tolstring(vm, 2, &subtitle_size) : "";
    if (std::memchr(name, '\0', name_size) || std::memchr(subtitle, '\0', subtitle_size))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    auto& owned = script(vm).owned_phone_contacts_;
    if (requested_id != 0u &&
        std::find(owned.begin(), owned.end(), requested_id) == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);

    uint32_t id = 0u;
    if (requested_id == 0u) {
        try {
            owned.reserve(owned.size() + 1u);
        } catch (...) {
            return push_gameui_status(vm, VISE_ERR_UNAVAILABLE);
        }
    }
    const auto status = bridge->phone_contact_add(
        bridge->ctx, requested_id, name, subtitle, picture, &id);
    if (status == VISE_OK && requested_id == 0u)
        owned.push_back(id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_contact_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_contacts_present(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& owned = script(vm).owned_phone_contacts_;
    const auto it = std::find(owned.begin(), owned.end(), id);
    if (it == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);

    const auto status = bridge->phone_contact_remove(bridge->ctx, id);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND)
        owned.erase(it);
    return push_gameui_ok(vm, status);
}

int Script::gameui_phone_contact_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_contacts_present(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const auto& owned = script(vm).owned_phone_contacts_;
    if (std::find(owned.begin(), owned.end(), id) == owned.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);

    uint32_t called_id = 0u;
    const auto status = bridge->phone_contact_poll(bridge->ctx, id, &called_id);
    return push_gameui_id(vm, status, called_id);
}

void Script::release_gameui_entries() noexcept
{
    if (runtime_ && vm_) {
        const auto& owners = runtime_->station_owners;
        for (std::size_t i = owners.size(); i-- > 0;) {
            if (owners[i].first == this)
                (void)release_radio_station(owners[i].second, true);
        }
    }
    if (!vm_ || (owned_prompts_.empty() && owned_pause_rows_.empty() &&
                 owned_groups_.empty() && owned_pages_.empty() &&
                 owned_phone_contacts_.empty() && owned_phone_apps_.empty() &&
                 owned_label_watches_.empty() && owned_phone_call_id_ == 0u))
        return;
    const auto* bridge = gameui_bridge(vm_.get());
    if (bridge && bridge->prompt_hide) {
        for (const auto id : owned_prompts_)
            (void)bridge->prompt_hide(bridge->ctx, id);
    }
    owned_prompts_.clear();
    if (bridge && bridge->pause_row_remove) {
        for (const auto id : owned_pause_rows_)
            (void)bridge->pause_row_remove(bridge->ctx, id);
    }
    owned_pause_rows_.clear();
    if (bridge && bridge->group_close) {
        for (const auto id : owned_groups_)
            (void)bridge->group_close(bridge->ctx, id);
    }
    owned_groups_.clear();
    if (bridge && bridge->page_close) {
        for (const auto handle : owned_pages_)
            (void)bridge->page_close(bridge->ctx, handle);
    }
    owned_pages_.clear();
    if (bridge && bridge->phone_app_remove) {
        for (const auto id : owned_phone_apps_)
            (void)bridge->phone_app_remove(bridge->ctx, id);
    }
    owned_phone_apps_.clear();
    if (bridge && gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_label_watch),
                                    sizeof(bridge->phone_label_watch)) && bridge->phone_label_watch) {
        for (const auto hash : owned_label_watches_)
            (void)bridge->phone_label_watch(bridge->ctx, hash, 0);
    }
    owned_label_watches_.clear();
    if (bridge && gameui_contacts_present(*bridge)) {
        for (const auto id : owned_phone_contacts_)
            (void)bridge->phone_contact_remove(bridge->ctx, id);
    }
    owned_phone_contacts_.clear();
    if (owned_phone_call_id_ != 0u && bridge &&
        gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_call_end),
                          sizeof(bridge->phone_call_end)) &&
        bridge->phone_call_end) {
        (void)bridge->phone_call_end(bridge->ctx, owned_phone_call_id_);
    }
    owned_phone_call_id_ = 0u;
}

int Script::gameui_phone_reminder_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_reminder_add)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* title = luaL_checkstring(vm, 1);
    const char* body = optional_gameui_text(vm, 2);
    uint32_t id = 0u;
    const vise_status_t status = bridge->phone_reminder_add(bridge->ctx, title, body, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_message_send(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_message_send)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* thread = luaL_checkstring(vm, 1);
    const char* body = luaL_checkstring(vm, 2);
    uint32_t id = 0u;
    const vise_status_t status = bridge->phone_message_send(bridge->ctx, thread, body, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_feed_post(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_feed_post)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* title = luaL_checkstring(vm, 1);
    const char* body = optional_gameui_text(vm, 2);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 3, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->phone_feed_post(bridge->ctx, title, body, picture, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_wallpaper_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_wallpaper_set)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 1, picture) || picture == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->phone_wallpaper_set(bridge->ctx, picture));
}

int Script::gameui_phone_picture_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->phone_picture_set)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 1, picture) || picture == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->phone_picture_set(bridge->ctx, picture));
}

int Script::gameui_phone_is_open(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_is_open),
                           sizeof(bridge->phone_is_open)) ||
        !bridge->phone_is_open) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    int32_t open = 0;
    const bool is_open =
        bridge->phone_is_open(bridge->ctx, &open) == VISE_OK && open != 0;
    lua_pushboolean(vm, is_open ? 1 : 0);
    return 1;
}

int Script::gameui_phone_screen_rect(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_screen_rect),
                           sizeof(bridge->phone_screen_rect)) ||
        !bridge->phone_screen_rect) {
        lua_pushnil(vm);
        return 1;
    }
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    if (bridge->phone_screen_rect(bridge->ctx, &x, &y, &w, &h) != VISE_OK) {
        lua_pushnil(vm);
        return 1;
    }
    lua_pushnumber(vm, static_cast<double>(x));
    lua_pushnumber(vm, static_cast<double>(y));
    lua_pushnumber(vm, static_cast<double>(w));
    lua_pushnumber(vm, static_cast<double>(h));
    return 4;
}

int Script::gameui_phone_set_screen_rect(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_set_screen_rect),
                           sizeof(bridge->phone_set_screen_rect)) ||
        !bridge->phone_set_screen_rect) {
        return push_gameui_unavailable(vm);
    }
    const float x = check_finite_float(vm, 1, "phone.set_screen_rect x must be finite");
    const float y = check_finite_float(vm, 2, "phone.set_screen_rect y must be finite");
    const float w = check_finite_float(vm, 3, "phone.set_screen_rect w must be finite");
    const float h = check_finite_float(vm, 4, "phone.set_screen_rect h must be finite");
    return push_gameui_ok(vm, bridge->phone_set_screen_rect(bridge->ctx, x, y, w, h));
}

namespace {

bool read_phone_call_state_arg(
    lua_State* vm, int index, int32_t default_state, int32_t& out) noexcept
{
    if (lua_isnoneornil(vm, index)) {
        out = default_state;
        return true;
    }
    if (lua_type(vm, index) != LUA_TSTRING)
        return false;
    std::size_t len = 0u;
    const char* text = lua_tolstring(vm, index, &len);
    if (!text)
        return false;
    const std::string_view sv(text, len);
    if (sv == "ringing") {
        out = static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_RINGING);
        return true;
    }
    if (sv == "connected") {
        out = static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED);
        return true;
    }
    return false;
}

const char* phone_call_state_name(uint32_t state) noexcept
{
    switch (state) {
    case VISE_GAMEUI_PHONE_CALL_RINGING:
        return "ringing";
    case VISE_GAMEUI_PHONE_CALL_CONNECTED:
        return "connected";
    case VISE_GAMEUI_PHONE_CALL_ENDED:
        return "ended";
    default:
        return "idle";
    }
}

} // namespace

// vise.gameui.phone.call_show(caller, status?, icon_key?, bg_key?, state?) -> id [, "unavailable"] | false, reason
int Script::gameui_phone_call_show(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_call_show),
                           sizeof(bridge->phone_call_show)) ||
        !bridge->phone_call_show)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    if (lua_type(vm, 1) != LUA_TSTRING ||
        (!lua_isnoneornil(vm, 2) && lua_type(vm, 2) != LUA_TSTRING))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    std::size_t caller_len = 0u;
    const char* caller = lua_tolstring(vm, 1, &caller_len);
    std::size_t status_len = 0u;
    const char* status_text = lua_type(vm, 2) == LUA_TSTRING ? lua_tolstring(vm, 2, &status_len) : "";
    if (!caller || caller_len == 0u || std::memchr(caller, '\0', caller_len) ||
        (status_text && std::memchr(status_text, '\0', status_len)))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    uint64_t icon_key = 0u;
    uint64_t background_key = 0u;
    int32_t initial_state = static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_RINGING);
    if (!read_gameui_u64(vm, 3, icon_key) || !read_gameui_u64(vm, 4, background_key) ||
        !read_phone_call_state_arg(vm, 5, static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_RINGING),
                                   initial_state))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    uint32_t id = 0u;
    const vise_status_t status = bridge->phone_call_show(
        bridge->ctx, caller, status_text, icon_key, background_key, initial_state, &id);
    if (id != 0u && (status == VISE_OK || status == VISE_ERR_UNAVAILABLE)) {
        script(vm).owned_phone_call_id_ = id;
        lua_pushnumber(vm, static_cast<double>(id));
        if (status == VISE_ERR_UNAVAILABLE) {
            lua_pushstring(vm, vise_status_name(status));
            return 2;
        }
        return 1;
    }
    return push_gameui_status(vm, status);
}

// vise.gameui.phone.call_update(id, caller?, status?, icon_key?, bg_key?, state?) -> true | false, reason
int Script::gameui_phone_call_update(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_call_update),
                           sizeof(bridge->phone_call_update)) ||
        !bridge->phone_call_update)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id) ||
        (!lua_isnoneornil(vm, 2) && lua_type(vm, 2) != LUA_TSTRING) ||
        (!lua_isnoneornil(vm, 3) && lua_type(vm, 3) != LUA_TSTRING))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    std::size_t caller_len = 0u;
    const char* caller = lua_type(vm, 2) == LUA_TSTRING ? lua_tolstring(vm, 2, &caller_len) : nullptr;
    std::size_t status_len = 0u;
    const char* status_text =
        lua_type(vm, 3) == LUA_TSTRING ? lua_tolstring(vm, 3, &status_len) : nullptr;
    if ((caller && std::memchr(caller, '\0', caller_len)) ||
        (status_text && std::memchr(status_text, '\0', status_len)))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    uint64_t icon_key = 0u;
    uint64_t background_key = 0u;
    int32_t next_state = -1;
    if (!read_gameui_u64(vm, 4, icon_key) || !read_gameui_u64(vm, 5, background_key) ||
        !read_phone_call_state_arg(vm, 6, -1, next_state))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    if (script(vm).owned_phone_call_id_ != id)
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);

    return push_gameui_ok(
        vm, bridge->phone_call_update(bridge->ctx, id, caller, status_text, icon_key,
                                      background_key, next_state));
}

// vise.gameui.phone.call_end(id?) -> true | false, reason
int Script::gameui_phone_call_end(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_call_end),
                           sizeof(bridge->phone_call_end)) ||
        !bridge->phone_call_end)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    auto& owned_id = script(vm).owned_phone_call_id_;
    uint32_t id = 0u;
    if (lua_isnoneornil(vm, 1)) {
        if (owned_id == 0u) {
            lua_pushboolean(vm, 1);
            return 1;
        }
        id = owned_id;
    } else {
        if (!read_gameui_id(vm, 1, id))
            return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
        if (owned_id != id)
            return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    }

    const vise_status_t status = bridge->phone_call_end(bridge->ctx, id);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND)
        owned_id = 0u;
    return push_gameui_ok(vm, status);
}

// vise.gameui.phone.call_state() -> table | false, reason
int Script::gameui_phone_call_state(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_call_state),
                           sizeof(bridge->phone_call_state)) ||
        !bridge->phone_call_state)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    vise_gameui_phone_call_info_t info{};
    info.size = static_cast<uint32_t>(sizeof(info));
    const vise_status_t status = bridge->phone_call_state(bridge->ctx, &info);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);

    lua_createtable(vm, 0, 6);
    lua_pushstring(vm, phone_call_state_name(info.state));
    lua_setfield(vm, -2, "state");
    lua_pushnumber(vm, static_cast<double>(info.active_id));
    lua_setfield(vm, -2, "active_id");
    lua_pushboolean(vm, info.screen_registered != 0u ? 1 : 0);
    lua_setfield(vm, -2, "screen_registered");
    lua_pushboolean(vm, info.applied != 0u ? 1 : 0);
    lua_setfield(vm, -2, "applied");
    lua_pushboolean(vm, info.is_on_call != 0u ? 1 : 0);
    lua_setfield(vm, -2, "is_on_call");
    lua_pushboolean(vm, info.can_launch != 0u ? 1 : 0);
    lua_setfield(vm, -2, "can_launch");
    return 1;
}

int Script::gameui_pause_row_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->pause_row_add)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* label = luaL_checkstring(vm, 1);
    return add_gameui_entry(vm, script(vm).owned_pause_rows_, bridge->pause_row_add, bridge->ctx,
                            label);
}

int Script::gameui_pause_row_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->pause_row_remove)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    return remove_gameui_entry(vm, script(vm).owned_pause_rows_, bridge->pause_row_remove,
                               bridge->ctx);
}

int Script::gameui_settings_section_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->settings_section_add)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* name = luaL_checkstring(vm, 1);
    uint32_t id = 0u;
    const vise_status_t status = bridge->settings_section_add(bridge->ctx, name, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_settings_section_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->settings_section_remove)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    const vise_status_t status = bridge->settings_section_remove(bridge->ctx, id);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND) {
        for (auto& entry : script(vm).gameui_setting_rows_) {
            if (entry.section == id && entry.callback != LUA_NOREF)
                lua_unref(vm, std::exchange(entry.callback, LUA_NOREF));
        }
    }
    return push_gameui_ok(vm, status);
}

int Script::gameui_settings_row_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto section = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    const char* label = luaL_checkstring(vm, 2);

    if (!bridge->settings_row_add_ex || (!lua_isnoneornil(vm, 5) && !bridge->settings_row_poll))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);

    constexpr int32_t kind = 0;
    if (!lua_isnoneornil(vm, 3) &&
        !(lua_type(vm, 3) == LUA_TNUMBER && lua_tonumber(vm, 3) == 0) &&
        !(lua_type(vm, 3) == LUA_TSTRING && lua_objlen(vm, 3) == 4u &&
          std::strcmp(lua_tostring(vm, 3), "bool") == 0)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "kind must be 0 or \"bool\" (the lent row is a switch)");
        return 2;
    }

    int32_t value = 0;
    if (!lua_isnoneornil(vm, 4)) {
        if (lua_isboolean(vm, 4))
            value = lua_toboolean(vm, 4) ? 1 : 0;
        else if (lua_type(vm, 4) == LUA_TNUMBER &&
                 (lua_tonumber(vm, 4) == 0 || lua_tonumber(vm, 4) == 1))
            value = lua_tonumber(vm, 4) == 1 ? 1 : 0;
        else {
            lua_pushboolean(vm, 0);
            lua_pushliteral(vm, "value must be false/0 or true/1");
            return 2;
        }
    }

    int callback_ref = LUA_NOREF;
    if (!lua_isnoneornil(vm, 5)) {
        if (lua_type(vm, 5) != LUA_TFUNCTION) {
            lua_pushboolean(vm, 0);
            lua_pushliteral(vm, "on_change must be a function");
            return 2;
        }
        auto& rows = script(vm).gameui_setting_rows_;
        try {
            rows.reserve(rows.size() + 1u);
        } catch (...) {
            return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
        }
        lua_pushvalue(vm, 5);
        callback_ref = lua_ref(vm, -1);
        lua_pop(vm, 1);
    }

    uint32_t id = 0u;
    const vise_status_t status = bridge->settings_row_add_ex(
        bridge->ctx, section, label, kind, value, &id);
    if (status != VISE_OK) {
        if (callback_ref != LUA_NOREF)
            lua_unref(vm, callback_ref);
        return push_gameui_status(vm, status);
    }
    if (callback_ref != LUA_NOREF)
        script(vm).gameui_setting_rows_.push_back({section, id, callback_ref});
    return push_gameui_id(vm, status, id);
}

int Script::gameui_settings_row_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->settings_row_remove)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    const vise_status_t status = bridge->settings_row_remove(bridge->ctx, id);
    if (status == VISE_OK || status == VISE_ERR_NOT_FOUND) {
        for (auto& entry : script(vm).gameui_setting_rows_) {
            if (entry.id == id && entry.callback != LUA_NOREF)
                lua_unref(vm, std::exchange(entry.callback, LUA_NOREF));
        }
    }
    return push_gameui_ok(vm, status);
}

int Script::gameui_radio_station_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->radio_station_add)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* label = luaL_checkstring(vm, 1);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 2, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key");
        return 2;
    }
    auto& self = script(vm);
    auto& owners = self.runtime_->station_owners;
    try {
        owners.reserve(owners.size() + 1u);
    } catch (...) {
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    uint32_t id = 0u;
    const auto status = bridge->radio_station_add(bridge->ctx, label, picture, &id);
    if (status != VISE_OK || id == 0u)
        return push_gameui_status(vm, status == VISE_OK ? VISE_ERR_INTERNAL : status);
    const Runtime::StationOwner owner{&self, id};
    if (std::find(owners.begin(), owners.end(), owner) == owners.end())
        owners.push_back(owner);
    return push_gameui_id(vm, status, id);
}

vise_status_t Script::release_radio_station(uint32_t id, bool discard) noexcept
{
    auto& owners = runtime_->station_owners;
    const auto it = std::find(owners.begin(), owners.end(), Runtime::StationOwner{this, id});
    if (it == owners.end())
        return VISE_ERR_NOT_FOUND;

    vise_status_t status = VISE_OK;
    const bool shared = std::any_of(owners.begin(), owners.end(), [this, id](const auto& owner) {
        return owner.first != this && owner.second == id;
    });
    if (!shared) {
        const auto* bridge = gameui_bridge(vm_.get());
        status = bridge && bridge->radio_station_remove
                     ? bridge->radio_station_remove(bridge->ctx, id)
                     : VISE_ERR_NOT_SUPPORTED;
    }
    if (discard || status == VISE_OK || status == VISE_ERR_NOT_FOUND)
        owners.erase(it);
    return status;
}

int Script::gameui_radio_station_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->radio_station_remove)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t id = 0u;
    if (!read_gameui_id(vm, 1, id))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    return push_gameui_ok(vm, script(vm).release_radio_station(id, false));
}

int Script::gameui_radio_tile_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->radio_tile_set)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint32_t station = 0u;
    if (!read_gameui_id(vm, 1, station))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    const auto& self = script(vm);
    const auto& owners = self.runtime_->station_owners;
    if (std::find(owners.begin(), owners.end(), Runtime::StationOwner{&self, station}) == owners.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 2, picture) || picture == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->radio_tile_set(bridge->ctx, station, picture));
}

int Script::gameui_picture_load(lua_State* vm)
{
    auto& self = script(vm);
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->picture_load)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const char* path = luaL_checkstring(vm, 1);
    const char* name = lua_isnoneornil(vm, 2) ? nullptr : luaL_checkstring(vm, 2);

    std::string resolved_path;
    std::string prefixed_name;
    const std::string_view path_view(path);
    if (self.package() && path_view.starts_with("@/")) {
        const auto asset = self.package_asset(path_view);
        if (!asset)
            return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
        const std::u8string utf8 = asset->u8string();
        resolved_path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        path = resolved_path.c_str();
    }
    if (const auto* package = self.package()) {
        // The game's picture dictionary is global, so a package's default name lives
        // under its id: two packages may both ship "icon.png". A subdirectory below
        // assets/ is part of the name, so `@/assets/a/icon.png` and
        // `@/assets/b/icon.png` stay distinct. An explicit name is the caller's key
        // for the dictionary and joaat lookup: pass it through unchanged.
        if (name == nullptr) {
            std::string_view identity = path_view;
            if (identity.starts_with("@/")) {
                identity.remove_prefix(2u);
                if (identity.starts_with("assets/"))
                    identity.remove_prefix(7u);
            } else {
                const std::size_t slash = identity.find_last_of("/\\");
                if (slash != std::string_view::npos)
                    identity.remove_prefix(slash + 1u);
            }
            const std::size_t dot = identity.rfind('.');
            std::string extension;
            if (dot != std::string_view::npos && dot > 0u) {
                extension.assign(identity.substr(dot + 1u));
                for (char& c : extension) {
                    if (c >= 'A' && c <= 'Z')
                        c = static_cast<char>(c - 'A' + 'a');
                }
                identity = identity.substr(0u, dot);
            }
            prefixed_name = package->id + "/";
            prefixed_name.append(identity);
            // PNG keeps the documented extension-less default; other supported
            // formats carry their extension so icon.png and icon.jpg can coexist.
            if (!extension.empty() && extension != "png") {
                prefixed_name.push_back('.');
                prefixed_name.append(extension);
            }
            if (prefixed_name.size() > max_picture_name_bytes) {
                // Keep a bounded, deterministic key for deep package paths: the
                // dictionary refuses names over 255 bytes. An explicit name still
                // wins, and short paths keep the documented readable form.
                std::uint64_t hash = 14695981039346656037ull;
                for (const unsigned char byte : prefixed_name) {
                    hash ^= byte;
                    hash *= 1099511628211ull;
                }
                std::array<char, 20> suffix{};
                std::snprintf(suffix.data(), suffix.size(), "/%016llx",
                              static_cast<unsigned long long>(hash));
                prefixed_name.assign(package->id);
                prefixed_name.append(suffix.data());
            }
            name = prefixed_name.c_str();
        }
    }

    uint64_t key = 0u;
    const vise_status_t status = bridge->picture_load(bridge->ctx, path, name, &key);
    if (status == VISE_ERR_NOT_SUPPORTED) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "not_supported: the texture-from-pixels insertion path is "
                            "unverified; see docs/game-ui-native-bridge.md");
        return 2;
    }
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    std::array<char, 19> text{};
    std::snprintf(text.data(), text.size(), "0x%016llX",
                  static_cast<unsigned long long>(key));
    lua_pushstring(vm, text.data());
    return 1;
}

int Script::gameui_picture_release(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->picture_release)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t key = 0u;
    if (!read_gameui_u64(vm, 1, key) || key == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "key must be a non-zero 64-bit key (number or 0x string)");
        return 2;
    }
    return push_gameui_ok(vm, bridge->picture_release(bridge->ctx, key));
}

// vise.gameui.mission_flag() -> true while a mission holds the flag
// SET_MISSION_FLAG sets, false when not, or nil and why.
int Script::gameui_mission_flag(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, mission_flag_get),
                           sizeof(bridge->mission_flag_get)) ||
        !bridge->mission_flag_get) {
        lua_pushnil(vm);
        lua_pushstring(vm, vise_status_name(VISE_ERR_UNAVAILABLE));
        return 2;
    }
    int32_t on = 0;
    const vise_status_t status = bridge->mission_flag_get(bridge->ctx, &on);
    if (status != VISE_OK) {
        lua_pushnil(vm);
        lua_pushstring(vm, vise_status_name(status));
        return 2;
    }
    lua_pushboolean(vm, on != 0);
    return 1;
}

namespace {

// The bridge takes the name NUL-terminated: one with a NUL inside would reach
// it cut short, as another name.
const char* check_save_name(lua_State* vm)
{
    std::size_t length = 0u;
    const char* name = luaL_checklstring(vm, 1, &length);
    if (std::strlen(name) != length)
        luaL_argerror(vm, 1, "a save name holds no NUL");
    return name;
}

} // namespace

// vise.gameui.save_get(name) -> generation, payload (nil when the loaded
// save had none of that name), plus "not_read" when the name could not be
// read for this load (the nil says nothing then); or false and why.
int Script::gameui_save_get(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, save_data_get),
                           sizeof(bridge->save_data_get)) ||
        !bridge->save_data_get)
        return push_gameui_unavailable(vm);
    const char* name = check_save_name(vm);
    char buffer[4096];
    uint64_t generation = 0u;
    uint32_t size = 0u;
    int32_t present = 0;
    const vise_status_t status = bridge->save_data_get(bridge->ctx, name, &generation, buffer,
                                                       sizeof(buffer), &size, &present);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(generation));
    if (present < 0) {
        lua_pushnil(vm);
        lua_pushstring(vm, "not_read");
        return 3;
    }
    if (present)
        lua_pushlstring(vm, buffer, size);
    else
        lua_pushnil(vm);
    return 2;
}

// vise.gameui.save_set(name, generation, payload) -> true, or false and why
// ("not_found": a load came between, or the name was not read at it).
int Script::gameui_save_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, save_data_set),
                           sizeof(bridge->save_data_set)) ||
        !bridge->save_data_set)
        return push_gameui_unavailable(vm);
    const char* name = check_save_name(vm);
    // A rejected reload keeps the old script running; a payload set by its
    // failed candidate would still go into the next save.
    if (script(vm).loading_)
        luaL_errorL(vm, "vise.gameui.save_set is not available while the script loads; call it from a tick");
    const double generation = luaL_checknumber(vm, 2);
    if (!std::isfinite(generation) || generation < 0.0 || generation > 9007199254740992.0 ||
        generation != std::floor(generation))
        luaL_argerror(vm, 2, "expected a generation from save_get");
    std::size_t size = 0u;
    const char* data = luaL_checklstring(vm, 3, &size);
    if (size > 4096u)
        luaL_argerror(vm, 3, "at most 4096 bytes");
    return push_gameui_ok(vm, bridge->save_data_set(bridge->ctx, name, static_cast<uint64_t>(generation),
                                                    data, static_cast<uint32_t>(size)));
}

int Script::gameui_picture_bind(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!bridge->picture_bind)
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    uint64_t asset_key = 0u;
    uint64_t picture_key = 0u;
    // No picture (nil or 0) removes the asset's alias.
    if (!read_gameui_u64(vm, 1, asset_key) || !read_gameui_u64(vm, 2, picture_key) ||
        asset_key == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "asset must be a non-zero 64-bit key, picture a 64-bit key or nil");
        return 2;
    }
    return push_gameui_ok(
        vm, bridge->picture_bind(bridge->ctx, asset_key, picture_key));
}

// vise.gameui.texture_set(key) -> true (loaded), false (loading), or nil and
// why. Asks the game to load one of its texture sets and holds it until
// texture_set_release(key); a set the game has loaded already is not held.
int Script::gameui_texture_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, texture_set_request),
                           sizeof(bridge->texture_set_request)) ||
        !bridge->texture_set_request || !bridge->texture_set_release) {
        lua_pushnil(vm);
        lua_pushliteral(vm, "game ui bridge unavailable");
        return 2;
    }
    uint64_t key = 0u;
    if (!read_gameui_u64(vm, 1, key) || key == 0u) {
        lua_pushnil(vm);
        lua_pushliteral(vm, "key must be a non-zero 64-bit key (number or 0x string)");
        return 2;
    }
    int32_t loaded = 0;
    const vise_status_t status = bridge->texture_set_request(bridge->ctx, key, &loaded);
    if (status != VISE_OK) {
        lua_pushnil(vm);
        lua_pushstring(vm, vise_status_name(status));
        return 2;
    }
    auto& self = script(vm);
    auto& used = self.texture_sets_used_;
    if (std::find(used.begin(), used.end(), key) == used.end()) {
        used.push_back(key);
        if (const Runtime* runtime = self.owner_runtime()) {
            std::lock_guard<std::mutex> guard(runtime->texture_set_users_mutex);
            ++runtime->texture_set_users[key];
        }
    }
    lua_pushboolean(vm, loaded != 0 ? 1 : 0);
    return 1;
}

vise_status_t Script::release_texture_set(uint64_t key, bool discard) noexcept
{
    const auto it = std::find(texture_sets_used_.begin(), texture_sets_used_.end(), key);
    if (it == texture_sets_used_.end())
        return VISE_ERR_NOT_FOUND;

    const Runtime* runtime = owner_runtime();
    if (runtime) {
        std::lock_guard<std::mutex> guard(runtime->texture_set_users_mutex);
        const auto users = runtime->texture_set_users.find(key);
        if (users != runtime->texture_set_users.end() && users->second > 1u) {
            --users->second;
            texture_sets_used_.erase(it);
            return VISE_OK;
        }
    }

    // The host can temporarily refuse an off-thread release. Keep the final
    // owner for a later tick unless the script or bridge is going away.
    const auto* bridge = gameui_bridge(vm_.get());
    const auto status = bridge && bridge->texture_set_release
                            ? bridge->texture_set_release(bridge->ctx, key)
                            : VISE_ERR_UNAVAILABLE;
    if (discard || status == VISE_OK || status == VISE_ERR_NOT_FOUND) {
        texture_sets_used_.erase(it);
        if (runtime) {
            std::lock_guard<std::mutex> guard(runtime->texture_set_users_mutex);
            runtime->texture_set_users.erase(key);
        }
    }
    return status;
}

void Script::release_texture_sets() noexcept
{
    while (!texture_sets_used_.empty())
        (void)release_texture_set(texture_sets_used_.back(), true);
}

int Script::gameui_texture_set_release(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, texture_set_release),
                           sizeof(bridge->texture_set_release)) ||
        !bridge->texture_set_release)
        return push_gameui_unavailable(vm);
    uint64_t key = 0u;
    if (!read_gameui_u64(vm, 1, key) || key == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "key must be a non-zero 64-bit key (number or 0x string)");
        return 2;
    }
    return push_gameui_ok(vm, script(vm).release_texture_set(key, false));
}

// vise.gameui.game_atlas() -> atlas table, or nil and why ("building" while
// VISE draws it). The table: key, name, hash, width, height; fonts = { {face,
// size, line, ascent, descent, pad, cap_top, cap, glyphs = { code, x, y, w,
// h, xoff, advance, ... } } }; shapes and icons = { [name] = { x, y, w, h } }.
int Script::gameui_game_atlas(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, game_atlas),
                           sizeof(bridge->game_atlas)) ||
        !bridge->game_atlas) {
        lua_pushnil(vm);
        lua_pushliteral(vm, "game ui bridge unavailable");
        return 2;
    }
    const vise_gameui_atlas* atlas = nullptr;
    const char* reason = nullptr;
    const vise_status_t status = bridge->game_atlas(bridge->ctx, &atlas, &reason);
    if (status != VISE_OK || !atlas) {
        lua_pushnil(vm);
        if (reason && reason[0])
            lua_pushstring(vm, reason);
        else
            lua_pushstring(vm, status == VISE_OK ? "building" : vise_status_name(status));
        return 2;
    }
    lua_createtable(vm, 0, 8);
    std::array<char, 19> key{};
    std::snprintf(key.data(), key.size(), "0x%016llX", static_cast<unsigned long long>(atlas->key));
    lua_pushstring(vm, key.data());
    lua_setfield(vm, -2, "key");
    lua_pushliteral(vm, "vise_ui_kit_game_atlas");
    lua_setfield(vm, -2, "name");
    lua_pushnumber(vm, static_cast<double>(atlas->texture_hash));
    lua_setfield(vm, -2, "hash");
    lua_pushnumber(vm, static_cast<double>(atlas->width));
    lua_setfield(vm, -2, "width");
    lua_pushnumber(vm, static_cast<double>(atlas->height));
    lua_setfield(vm, -2, "height");

    const uint32_t fonts = atlas->fonts ? atlas->font_count : 0u;
    lua_createtable(vm, static_cast<int>(fonts), 0);
    for (uint32_t i = 0; i < fonts; ++i) {
        const auto& font = atlas->fonts[i];
        lua_createtable(vm, 0, 9);
        lua_pushstring(vm, font.face ? font.face : "");
        lua_setfield(vm, -2, "face");
        const std::pair<const char*, double> metrics[] = {
            {"size", static_cast<double>(font.size)}, {"line", static_cast<double>(font.line)},
            {"ascent", static_cast<double>(font.ascent)}, {"descent", static_cast<double>(font.descent)},
            {"pad", static_cast<double>(font.pad)}, {"cap_top", static_cast<double>(font.cap_top)},
            {"cap", static_cast<double>(font.cap)}};
        for (const auto& [name, value] : metrics) {
            lua_pushnumber(vm, value);
            lua_setfield(vm, -2, name);
        }
        const uint32_t glyphs = font.glyphs ? font.glyph_count : 0u;
        lua_createtable(vm, static_cast<int>(glyphs * 7u), 0);
        int at = 0;
        for (uint32_t g = 0; g < glyphs; ++g) {
            const auto& glyph = font.glyphs[g];
            const double values[] = {static_cast<double>(glyph.code), static_cast<double>(glyph.x),
                                     static_cast<double>(glyph.y), static_cast<double>(glyph.w),
                                     static_cast<double>(glyph.h), static_cast<double>(glyph.xoff),
                                     static_cast<double>(glyph.advance)};
            for (const double value : values) {
                lua_pushnumber(vm, value);
                lua_rawseti(vm, -2, ++at);
            }
        }
        lua_setfield(vm, -2, "glyphs");
        lua_rawseti(vm, -2, static_cast<int>(i + 1u));
    }
    lua_setfield(vm, -2, "fonts");

    const auto rects = [vm](const vise_gameui_atlas_rect* list, uint32_t count, const char* field) {
        lua_createtable(vm, 0, static_cast<int>(list ? count : 0u));
        for (uint32_t i = 0; list && i < count; ++i) {
            if (!list[i].name)
                continue;
            lua_createtable(vm, 4, 0);
            const double values[] = {static_cast<double>(list[i].x), static_cast<double>(list[i].y),
                                     static_cast<double>(list[i].w), static_cast<double>(list[i].h)};
            for (int v = 0; v < 4; ++v) {
                lua_pushnumber(vm, values[v]);
                lua_rawseti(vm, -2, v + 1);
            }
            lua_setfield(vm, -2, list[i].name);
        }
        lua_setfield(vm, -2, field);
    };
    rects(atlas->shapes, atlas->shape_count, "shapes");
    rects(atlas->icons, atlas->icon_count, "icons");
    return 1;
}

int Script::gameui_text_key(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_text_keys(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    if (std::memchr(text, '\0', length) != nullptr)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    uint32_t hash = 0u;
    const vise_status_t status = bridge->text_key(bridge->ctx, text, &hash);
    if (status == VISE_OK && hash != 0u) {
        try {
            ++script(vm).gameui_text_keys_[hash];
        } catch (...) {
            (void)bridge->text_key_release(bridge->ctx, hash);
            return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
        }
    }
    return push_gameui_id(vm, status, hash);
}

int Script::gameui_text_key_release(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_text_keys(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || raw > 4294967295.0 || std::floor(raw) != raw) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "hash must be a non-zero u32");
        return 2;
    }
    auto& held = script(vm).gameui_text_keys_;
    const auto it = held.find(static_cast<uint32_t>(raw));
    if (it == held.end())
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const vise_status_t status = bridge->text_key_release(bridge->ctx, it->first);
    if (status == VISE_OK) {
        if (it->second <= 1u)
            held.erase(it);
        else
            --it->second;
    }
    return push_gameui_ok(vm, status);
}

bool read_gameui_field_u32(lua_State* vm, int index, const char* field, uint32_t& out,
                           bool* present = nullptr)
{
    lua_getfield(vm, index, field);
    bool ok = true;
    const bool given = !lua_isnil(vm, -1);
    if (given) {
        const double value = lua_type(vm, -1) == LUA_TNUMBER ? lua_tonumber(vm, -1) : -1.0;
        ok = value >= 0.0 && value <= 4294967295.0 && value == std::floor(value);
        if (ok)
            out = static_cast<uint32_t>(value);
    }
    lua_pop(vm, 1);
    if (present)
        *present = given;
    return ok;
}

bool read_gameui_map_size(lua_State* vm, float& scale, bool& present)
{
    lua_getfield(vm, 2, "size");
    present = !lua_isnil(vm, -1);
    const double value = lua_type(vm, -1) == LUA_TNUMBER ? lua_tonumber(vm, -1) : 0.0;
    lua_pop(vm, 1);
    if (!present)
        return true;
    if (!(value >= 0.5 && value <= 2.0))
        return false;
    scale = static_cast<float>(value);
    return true;
}

bool read_gameui_field_string(lua_State* vm, int index, const char* field, std::string& out,
                              bool& present)
{
    lua_getfield(vm, index, field);
    bool ok = true;
    present = !lua_isnil(vm, -1);
    if (present) {
        if (lua_type(vm, -1) != LUA_TSTRING) {
            ok = false;
        } else {
            std::size_t len = 0u;
            const char* ptr = lua_tolstring(vm, -1, &len);
            if (!ptr || std::strlen(ptr) != len) {
                ok = false;
            } else {
                try {
                    out.assign(ptr, len);
                } catch (...) {
                    ok = false;
                }
            }
        }
    }
    lua_pop(vm, 1);
    return ok;
}

bool pin_gameui_field_bytes(lua_State* vm, int index, const char* field,
                            const uint8_t*& out_ptr, std::size_t& out_len, bool& out_present,
                            int& pinned_count)
{
    out_ptr = nullptr;
    out_len = 0u;
    out_present = false;
    lua_getfield(vm, index, field);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return true;
    }
    if (lua_type(vm, -1) != LUA_TSTRING) {
        lua_pop(vm, 1);
        return false;
    }
    const char* ptr = lua_tolstring(vm, -1, &out_len);
    if (!ptr) {
        lua_pop(vm, 1);
        return false;
    }
    out_ptr = reinterpret_cast<const uint8_t*>(ptr);
    out_present = true;
    ++pinned_count;
    return true;
}

// vise.gameui.map.style_add(name, { parent?, sprite?, sprite_color?,
// frame_color?, size?, category? }) -> style hash.
int Script::gameui_map_style_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_map_styles(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    std::size_t length = 0u;
    const char* name = luaL_checklstring(vm, 1, &length);
    luaL_checktype(vm, 2, LUA_TTABLE);
    vise_gameui_map_style_v1 style{};
    style.size = sizeof(style);
    bool sprite_color = false;
    bool frame_color = false;
    bool has_size = false;
    bool category = false;
    if (length == 0u || std::strlen(name) != length ||
        !read_gameui_field_u32(vm, 2, "parent", style.parent_style) ||
        !read_gameui_field_u32(vm, 2, "sprite", style.sprite) ||
        !read_gameui_field_u32(vm, 2, "sprite_color", style.sprite_color, &sprite_color) ||
        !read_gameui_field_u32(vm, 2, "frame_color", style.frame_color, &frame_color) ||
        !read_gameui_field_u32(vm, 2, "category", style.category, &category) ||
        !read_gameui_map_size(vm, style.scale, has_size))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    if (category && !gameui_has_map_rows(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    style.flags = (sprite_color ? VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR : 0u) |
                  (frame_color ? VISE_GAMEUI_MAP_STYLE_FRAME_COLOR : 0u) |
                  (has_size ? VISE_GAMEUI_MAP_STYLE_SCALE : 0u) |
                  (category ? VISE_GAMEUI_MAP_STYLE_CATEGORY : 0u);
    auto& self = script(vm);
    std::string scoped;
    try {
        scoped = std::to_string(self.identity_.size()) + ":" + self.identity_;
        scoped.append(name, length);
    } catch (...) {
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    style.name = scoped.c_str();
    uint32_t hash = 0u;
    const vise_status_t status = bridge->map_style_add(bridge->ctx, &style, &hash);
    if (status == VISE_OK) {
        try {
            auto& hold = self.gameui_map_styles_[hash];
            ++hold.holds;
            hold.name = std::move(scoped);
            hold.style = style;
            hold.style.name = nullptr;
        } catch (...) {
            (void)bridge->map_style_remove(bridge->ctx, hash);
            return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
        }
    }
    return push_gameui_id(vm, status, hash);
}

int Script::gameui_map_style_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_map_styles(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || raw > 4294967295.0 || std::floor(raw) != raw)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& self = script(vm);
    auto& held = self.gameui_map_styles_;
    const auto it = held.find(static_cast<uint32_t>(raw));
    if (it == held.end() || it->second.holds == 0u)
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const vise_status_t status = bridge->map_style_remove(bridge->ctx, it->first);
    // A failed reload must restore styles it changed, even after releasing them.
    if (status == VISE_OK && --it->second.holds == 0u && !self.loading_)
        held.erase(it);
    return push_gameui_ok(vm, status);
}

// vise.gameui.map.sprite_add(name, opts) -> sprite hash.
int Script::gameui_map_sprite_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_map_sprites(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    std::size_t length = 0u;
    const char* name = luaL_checklstring(vm, 1, &length);
    luaL_checktype(vm, 2, LUA_TTABLE);
    if (length == 0u || std::strlen(name) != length)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);

    vise_gameui_map_sprite_v1 sprite{};
    sprite.size = sizeof(sprite);
    std::string image_path;
    const uint8_t* rgba_ptr = nullptr;
    std::size_t rgba_len = 0u;
    std::string shape_str;
    std::string frame_str;
    std::string fit_str;
    std::string mask_path;
    const uint8_t* mask_rgba_ptr = nullptr;
    std::size_t mask_rgba_len = 0u;
    bool has_image = false;
    bool has_rgba = false;
    bool has_width = false;
    bool has_height = false;
    bool has_shape = false;
    bool has_frame = false;
    bool has_fit = false;
    bool has_rim = false;
    bool has_rim_color = false;
    bool has_ground = false;
    bool has_mask_rgba = false;
    bool has_mask_width = false;
    bool has_mask_height = false;
    int pinned_bytes = 0;
    const auto fail_invalid = [&]() {
        if (pinned_bytes > 0)
            lua_pop(vm, pinned_bytes);
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    };
    if (!read_gameui_field_string(vm, 2, "image", image_path, has_image) ||
        !pin_gameui_field_bytes(vm, 2, "rgba", rgba_ptr, rgba_len, has_rgba, pinned_bytes) ||
        !read_gameui_field_u32(vm, 2, "width", sprite.width, &has_width) ||
        !read_gameui_field_u32(vm, 2, "height", sprite.height, &has_height) ||
        !read_gameui_field_string(vm, 2, "shape", shape_str, has_shape) ||
        !read_gameui_field_string(vm, 2, "frame", frame_str, has_frame) ||
        !read_gameui_field_string(vm, 2, "fit", fit_str, has_fit) ||
        !read_gameui_field_u32(vm, 2, "rim", sprite.rim_width, &has_rim) ||
        !read_gameui_field_u32(vm, 2, "rim_color", sprite.rim_color, &has_rim_color) ||
        !read_gameui_field_u32(vm, 2, "ground", sprite.ground_color, &has_ground) ||
        !pin_gameui_field_bytes(vm, 2, "mask_rgba", mask_rgba_ptr, mask_rgba_len, has_mask_rgba,
                                pinned_bytes) ||
        !read_gameui_field_u32(vm, 2, "mask_width", sprite.mask_width, &has_mask_width) ||
        !read_gameui_field_u32(vm, 2, "mask_height", sprite.mask_height, &has_mask_height))
        return fail_invalid();

    if (has_image == has_rgba || (has_shape && has_frame))
        return fail_invalid();
    if (has_rgba) {
        if (sprite.width == 0u || sprite.height == 0u || sprite.width > 2048u ||
            sprite.height > 2048u ||
            rgba_len != static_cast<std::size_t>(sprite.width) * sprite.height * 4u)
            return fail_invalid();
    } else if (image_path.empty() || has_width || has_height) {
        return fail_invalid();
    }

    const bool has_any_mask = has_mask_rgba || has_mask_width || has_mask_height;
    if (has_shape) {
        if (shape_str == "circle") {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_CIRCLE;
        } else if (shape_str == "rounded") {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_ROUNDED;
        } else if (shape_str == "diamond") {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_DIAMOND;
        } else if (shape_str == "hexagon") {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_HEXAGON;
        } else if (shape_str == "shield") {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_SHIELD;
        } else if (shape_str == "pin") {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_PIN;
        } else if (shape_str == "silhouette") {
            if (!has_mask_rgba)
                return fail_invalid();
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_SILHOUETTE;
        } else if (!shape_str.empty() && !has_any_mask) {
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_SILHOUETTE;
            mask_path = std::move(shape_str);
        } else {
            return fail_invalid();
        }
    } else if (has_frame) {
        if (frame_str == "safehouse")
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_SAFEHOUSE;
        else if (frame_str == "bank")
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_BANK;
        else if (frame_str == "none")
            sprite.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_NONE;
        else
            return fail_invalid();
    } else {
        sprite.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_SAFEHOUSE;
    }

    if (sprite.shape != VISE_GAMEUI_MAP_SPRITE_SHAPE_SILHOUETTE && has_any_mask)
        return fail_invalid();
    if (has_mask_rgba) {
        if (sprite.mask_width == 0u || sprite.mask_height == 0u || sprite.mask_width > 2048u ||
            sprite.mask_height > 2048u ||
            mask_rgba_len !=
                static_cast<std::size_t>(sprite.mask_width) * sprite.mask_height * 4u)
            return fail_invalid();
    }

    if (has_fit) {
        if (fit_str == "inside")
            sprite.fit = VISE_GAMEUI_MAP_SPRITE_FIT_INSIDE;
        else if (fit_str == "contain")
            sprite.fit = VISE_GAMEUI_MAP_SPRITE_FIT_CONTAIN;
        else if (fit_str == "cover")
            sprite.fit = VISE_GAMEUI_MAP_SPRITE_FIT_COVER;
        else
            return fail_invalid();
    } else {
        sprite.fit = VISE_GAMEUI_MAP_SPRITE_FIT_INSIDE;
    }

    sprite.flags = (has_rim ? VISE_GAMEUI_MAP_SPRITE_RIM : 0u) |
                   (has_rim_color ? VISE_GAMEUI_MAP_SPRITE_RIM_COLOR : 0u) |
                   (has_ground ? VISE_GAMEUI_MAP_SPRITE_GROUND : 0u);

    auto& self = script(vm);
    std::string scoped;
    try {
        scoped = std::to_string(self.identity_.size()) + ":" + self.identity_;
        scoped.append(name, length);
    } catch (...) {
        if (pinned_bytes > 0)
            lua_pop(vm, pinned_bytes);
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    uint32_t revision = 0u;
    sprite.name = scoped.c_str();
    sprite.image_path = has_image ? image_path.c_str() : nullptr;
    sprite.rgba = has_rgba ? rgba_ptr : nullptr;
    sprite.mask_path = mask_path.empty() ? nullptr : mask_path.c_str();
    sprite.mask_rgba = has_mask_rgba ? mask_rgba_ptr : nullptr;
    sprite.out_revision = &revision;

    uint32_t hash = 0u;
    const vise_status_t status = bridge->map_sprite_add(bridge->ctx, &sprite, &hash);
    if (pinned_bytes > 0)
        lua_pop(vm, pinned_bytes);
    if (status == VISE_OK) {
        try {
            auto& hold = self.gameui_map_sprites_[hash];
            ++hold.holds;
            hold.name = std::move(scoped);
            hold.revision = revision;
        } catch (...) {
            (void)bridge->map_sprite_remove(bridge->ctx, hash);
            return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
        }
    }
    return push_gameui_id(vm, status, hash);
}

int Script::gameui_map_sprite_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_map_sprites(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || raw > 4294967295.0 || std::floor(raw) != raw)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& self = script(vm);
    auto& held = self.gameui_map_sprites_;
    const auto it = held.find(static_cast<uint32_t>(raw));
    if (it == held.end() || it->second.holds == 0u)
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const vise_status_t status = bridge->map_sprite_remove(bridge->ctx, it->first);
    if (status == VISE_OK && --it->second.holds == 0u && !self.loading_)
        held.erase(it);
    return push_gameui_ok(vm, status);
}

bool read_gameui_field_bool(lua_State* vm, int index, const char* field, bool& out)
{
    lua_getfield(vm, index, field);
    const bool given = !lua_isnil(vm, -1);
    bool ok = true;
    if (given) {
        if (lua_type(vm, -1) != LUA_TBOOLEAN)
            ok = false;
        else
            out = lua_toboolean(vm, -1) != 0;
    }
    lua_pop(vm, 1);
    return ok;
}

// vise.gameui.map.row_add(name, { label, parent?, image?, glyph? }) -> row hash.
int Script::gameui_map_row_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_map_rows(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    std::size_t length = 0u;
    const char* name = luaL_checklstring(vm, 1, &length);
    luaL_checktype(vm, 2, LUA_TTABLE);
    std::string label;
    std::string image_path;
    uint32_t parent = 0u;
    bool glyph = false;
    bool has_label = false;
    bool has_image = false;
    if (length == 0u || std::strlen(name) != length ||
        !read_gameui_field_string(vm, 2, "label", label, has_label) || label.empty() ||
        !read_gameui_field_u32(vm, 2, "parent", parent) ||
        !read_gameui_field_string(vm, 2, "image", image_path, has_image) ||
        !read_gameui_field_bool(vm, 2, "glyph", glyph))
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    if (has_image && image_path.empty())
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& self = script(vm);
    if (self.unloading_)
        return push_gameui_status(vm, VISE_ERR_UNAVAILABLE);
    if (parent != 0u) {
        const auto pit = self.gameui_map_rows_.find(parent);
        if (pit == self.gameui_map_rows_.end() || pit->second.holds == 0u ||
            pit->second.parent != 0u)
            return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    }
    std::string scoped;
    decltype(self.gameui_map_rows_)::node_type node;
    try {
        scoped = std::to_string(self.identity_.size()) + ":" + self.identity_;
        scoped.append(name, length);
        decltype(self.gameui_map_rows_) pending;
        pending.try_emplace(0u);
        node = pending.extract(pending.begin());
    } catch (...) {
        return push_gameui_status(vm, VISE_ERR_OUT_OF_MEMORY);
    }
    vise_gameui_map_row_v1 row{};
    row.size = sizeof(row);
    row.flags = glyph ? VISE_GAMEUI_MAP_ROW_GLYPH : 0u;
    row.name = scoped.c_str();
    row.label = label.c_str();
    row.parent = parent;
    row.image_path = image_path.empty() ? nullptr : image_path.c_str();
    uint32_t hash = 0u;
    const vise_status_t status = bridge->map_row_add(bridge->ctx, &row, &hash);
    if (status == VISE_OK) {
        node.key() = hash;
        auto& hold = self.gameui_map_rows_.insert(std::move(node)).position->second;
        ++hold.holds;
        hold.name = std::move(scoped);
        hold.label = std::move(label);
        hold.image_path = std::move(image_path);
        hold.parent = parent;
        hold.flags = row.flags;
    }
    return push_gameui_id(vm, status, hash);
}

int Script::gameui_map_row_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    if (!gameui_has_map_rows(*bridge))
        return push_gameui_status(vm, VISE_ERR_NOT_SUPPORTED);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || raw > 4294967295.0 || std::floor(raw) != raw)
        return push_gameui_status(vm, VISE_ERR_INVALID_ARG);
    auto& self = script(vm);
    auto& held = self.gameui_map_rows_;
    const auto it = held.find(static_cast<uint32_t>(raw));
    if (it == held.end() || it->second.holds == 0u)
        return push_gameui_status(vm, VISE_ERR_NOT_FOUND);
    const vise_status_t status = bridge->map_row_remove(bridge->ctx, it->first);
    if (status == VISE_OK && --it->second.holds == 0u && !self.loading_)
        held.erase(it);
    return push_gameui_ok(vm, status);
}

LightweightMutex runtime_mutex;
std::unique_ptr<Runtime> runtime;

namespace {

bool read_spawn_model_hash(lua_State* vm, int idx, uint64_t& out) noexcept
{
    const int abs_idx = lua_absindex(vm, idx);
    const int type = lua_type(vm, abs_idx);
    if (type == LUA_TSTRING) {
        std::size_t len = 0u;
        const char* text = lua_tolstring(vm, abs_idx, &len);
        if (!text || len == 0u)
            return false;
        uint64_t val = 0u;
        if (!parse_u64_string(std::string_view(text, len), val) || val == 0u)
            return false;
        out = val;
        return true;
    }
    if (type == LUA_TNUMBER) {
        const double num = lua_tonumber(vm, abs_idx);
        if (!std::isfinite(num) || num < 1.0 || num > 9007199254740992.0)
            return false;
        const auto whole = static_cast<uint64_t>(num);
        if (static_cast<double>(whole) != num || whole == 0u)
            return false;
        out = whole;
        return true;
    }
    return false;
}

bool read_spawn_model_list(lua_State* vm, int idx, std::vector<uint64_t>& out)
{
    const int abs_idx = lua_absindex(vm, idx);
    if (lua_isnoneornil(vm, abs_idx))
        return true;
    if (lua_istable(vm, abs_idx)) {
        const int len = lua_objlen(vm, abs_idx);
        if (len < 0 || static_cast<std::size_t>(len) > vise::core::SpawnInterceptor::max_rule_models)
            return false;
        out.reserve(static_cast<std::size_t>(len));
        for (int i = 1; i <= len; ++i) {
            lua_rawgeti(vm, abs_idx, i);
            uint64_t h = 0u;
            const bool ok = read_spawn_model_hash(vm, -1, h);
            lua_pop(vm, 1);
            if (!ok)
                return false;
            out.push_back(h);
        }
        return true;
    }
    uint64_t single = 0u;
    if (!read_spawn_model_hash(vm, abs_idx, single))
        return false;
    out.push_back(single);
    return true;
}

bool parse_spawn_kind_mask(const char* text, uint32_t& out_mask) noexcept
{
    if (!text)
        return false;
    const std::string_view sv(text);
    if (sv == "ped") {
        out_mask = VISE_SPAWN_KIND_PED;
        return true;
    }
    if (sv == "vehicle") {
        out_mask = VISE_SPAWN_KIND_VEHICLE;
        return true;
    }
    if (sv == "any" || sv == "all") {
        out_mask = VISE_SPAWN_KIND_ANY;
        return true;
    }
    return false;
}

int push_spawn_unavailable(lua_State* vm)
{
    lua_pushboolean(vm, 0);
    lua_pushliteral(vm, "spawn interception bridge unavailable");
    return 2;
}

struct SpawnFilterCallCtx {
    int fn_ref = LUA_NOREF;
    vise_spawn_request_v1* request = nullptr;
    int32_t action = VISE_SPAWN_ACTION_ALLOW;
};

} // namespace

const vise_spawn_intercept_api_v1* Script::spawn_bridge(lua_State* vm)
{
    const auto& self = script(vm);
    const auto* rt = self.owner_runtime();
    if (!rt)
        return nullptr;
    const auto* bridge = rt->spawn_bridge.load(std::memory_order_acquire);
    if (!bridge || bridge->size < sizeof(vise_spawn_intercept_api_v1) ||
        bridge->version != VISE_SPAWN_INTERCEPT_API_VERSION || !bridge->ctx) {
        return nullptr;
    }
    return bridge;
}

void Script::release_spawn_entries() noexcept
{
    const auto* bridge = runtime_ ? runtime_->spawn_bridge.load(std::memory_order_acquire) : nullptr;
    if (bridge && bridge->ctx && bridge->clear_owner && spawn_owner_id_ != 0u) {
        (void)bridge->clear_owner(bridge->ctx, spawn_owner_id_);
    }
    auto* vm = vm_.get();
    for (auto& entry : spawn_filters_) {
        if (vm && entry && entry->fn_ref != LUA_NOREF)
            lua_unref(vm, entry->fn_ref);
    }
    spawn_filters_.clear();
}

int Script::call_spawn_filter_trampoline(lua_State* vm)
{
    auto* ctx = static_cast<SpawnFilterCallCtx*>(lua_touserdata(vm, 1));
    if (!ctx || !ctx->request || ctx->fn_ref == LUA_NOREF)
        return 0;
    const auto& req = *ctx->request;
    lua_getref(vm, ctx->fn_ref);
    lua_createtable(vm, 0, 8);
    lua_pushstring(vm, req.kind == VISE_SPAWN_KIND_PED
                           ? "ped"
                           : (req.kind == VISE_SPAWN_KIND_VEHICLE ? "vehicle" : "unknown"));
    lua_setfield(vm, -2, "kind");
    lua_pushstring(vm, req.source == VISE_SPAWN_SOURCE_VISE_NATIVE
                           ? "vise_native"
                           : (req.source == VISE_SPAWN_SOURCE_GAME_HOOK ? "game_hook" : "unknown"));
    lua_setfield(vm, -2, "source");
    std::array<char, 18> model_hex{};
    format_hex_u64(req.model_hash, model_hex);
    lua_pushlstring(vm, model_hex.data(), model_hex.size());
    lua_setfield(vm, -2, "model");
    std::array<char, 18> orig_hex{};
    format_hex_u64(req.original_model_hash, orig_hex);
    lua_pushlstring(vm, orig_hex.data(), orig_hex.size());
    lua_setfield(vm, -2, "original_model");
    lua_pushnumber(vm, static_cast<double>(req.x));
    lua_setfield(vm, -2, "x");
    lua_pushnumber(vm, static_cast<double>(req.y));
    lua_setfield(vm, -2, "y");
    lua_pushnumber(vm, static_cast<double>(req.z));
    lua_setfield(vm, -2, "z");
    lua_pushnumber(vm, static_cast<double>(req.heading));
    lua_setfield(vm, -2, "heading");

    lua_call(vm, 1, 1);

    const int ret_type = lua_type(vm, -1);
    if (ret_type == LUA_TNIL || ret_type == LUA_TBOOLEAN) {
        ctx->action = VISE_SPAWN_ACTION_ALLOW;
    } else if (ret_type == LUA_TSTRING) {
        std::size_t len = 0u;
        const char* s = lua_tolstring(vm, -1, &len);
        const std::string_view sv(s ? s : "", len);
        if (sv == "block") {
            ctx->action = VISE_SPAWN_ACTION_BLOCK;
        } else if (sv == "allow" || sv.empty()) {
            ctx->action = VISE_SPAWN_ACTION_ALLOW;
        } else {
            uint64_t replacement = 0u;
            if (parse_u64_string(sv, replacement) && replacement != 0u) {
                ctx->request->model_hash = replacement;
                ctx->action = VISE_SPAWN_ACTION_REPLACE;
            }
        }
    } else if (ret_type == LUA_TNUMBER) {
        uint64_t replacement = 0u;
        if (read_spawn_model_hash(vm, -1, replacement)) {
            ctx->request->model_hash = replacement;
            ctx->action = VISE_SPAWN_ACTION_REPLACE;
        }
    } else if (ret_type == LUA_TTABLE) {
        lua_getfield(vm, -1, "action");
        const char* act = lua_isstring(vm, -1) ? lua_tostring(vm, -1) : nullptr;
        const std::string_view act_sv(act ? act : "");
        lua_pop(vm, 1);
        if (act_sv == "block") {
            ctx->action = VISE_SPAWN_ACTION_BLOCK;
        } else if (act_sv == "replace" || act_sv.empty()) {
            lua_getfield(vm, -1, "model");
            uint64_t replacement = 0u;
            const bool has_model = read_spawn_model_hash(vm, -1, replacement);
            lua_pop(vm, 1);
            if (has_model) {
                ctx->request->model_hash = replacement;
                ctx->action = VISE_SPAWN_ACTION_REPLACE;
            }
        }
    }
    lua_pop(vm, 1);
    return 0;
}

int32_t Script::invoke_spawn_filter(int fn_ref, vise_spawn_request_v1& request) noexcept
{
    if (!vm_ || fn_ref == LUA_NOREF || in_spawn_filter_)
        return VISE_SPAWN_ACTION_ALLOW;
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    const unsigned prev_interrupts = interrupts_;
    const bool prev_alloc_denied = allocation_denied_;

    in_spawn_filter_ = true;
    in_tick_event_ = false;
    reset_execution();

    SpawnFilterCallCtx ctx{fn_ref, &request, VISE_SPAWN_ACTION_ALLOW};
    const int status = lua_cpcall(vm, call_spawn_filter_trampoline, &ctx);

    in_spawn_filter_ = false;
    in_tick_event_ = prev_in_tick_event;
    if (status != LUA_OK) {
        report(vm, "Luau spawn filter failed");
        ctx.action = VISE_SPAWN_ACTION_ALLOW;
    }
    lua_settop(vm, saved_top);
    interrupts_ = prev_interrupts;
    allocation_denied_ = prev_alloc_denied;
    return ctx.action;
}

int32_t VISE_CALL Script::spawn_filter_trampoline(void* user,
                                                  vise_spawn_request_v1* request) noexcept
{
    auto* entry = static_cast<SpawnFilterEntry*>(user);
    if (!entry || !entry->owner || !request)
        return VISE_SPAWN_ACTION_ALLOW;
    if (!runtime || runtime->shutting_down)
        return VISE_SPAWN_ACTION_ALLOW;
    const uint64_t script_tid = runtime->script_thread_token.load(std::memory_order_acquire);
    if (script_tid != 0u && current_thread_token() != script_tid)
        return VISE_SPAWN_ACTION_ALLOW;
    ReentrantScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_SPAWN_ACTION_ALLOW;
    return entry->owner->invoke_spawn_filter(entry->fn_ref, *request);
}

int Script::spawn_available(lua_State* vm)
{
    const auto* bridge = spawn_bridge(vm);
    lua_pushboolean(vm, bridge && bridge->available != 0u ? 1 : 0);
    return 1;
}

int Script::spawn_is_enabled(lua_State* vm)
{
    const auto* bridge = spawn_bridge(vm);
    const bool en = bridge && bridge->is_enabled && bridge->is_enabled(bridge->ctx) != 0;
    lua_pushboolean(vm, en ? 1 : 0);
    return 1;
}

int Script::spawn_set_enabled(lua_State* vm)
{
    const auto* bridge = spawn_bridge(vm);
    if (!bridge || !bridge->set_enabled)
        return push_spawn_unavailable(vm);
    const bool enabled = lua_toboolean(vm, 1) != 0;
    const vise_status_t st = bridge->set_enabled(bridge->ctx, enabled ? 1 : 0);
    lua_pushboolean(vm, st == VISE_OK ? 1 : 0);
    return 1;
}

int Script::spawn_stats(lua_State* vm)
{
    const auto* bridge = spawn_bridge(vm);
    if (!bridge || !bridge->get_stats) {
        lua_pushnil(vm);
        return 1;
    }
    vise_spawn_intercept_stats_v1 st{};
    st.size = static_cast<uint32_t>(sizeof(st));
    if (bridge->get_stats(bridge->ctx, &st) != VISE_OK) {
        lua_pushnil(vm);
        return 1;
    }
    lua_createtable(vm, 0, 14);
    lua_pushnumber(vm, static_cast<double>(st.active_filters));
    lua_setfield(vm, -2, "active_filters");
    lua_pushnumber(vm, static_cast<double>(st.quarantined_filters));
    lua_setfield(vm, -2, "quarantined_filters");
    lua_pushboolean(vm, st.enabled != 0u ? 1 : 0);
    lua_setfield(vm, -2, "enabled");
    lua_pushboolean(vm, st.game_ped_hook_active != 0u ? 1 : 0);
    lua_setfield(vm, -2, "game_ped_hook_active");
    lua_pushboolean(vm, st.game_vehicle_hook_active != 0u ? 1 : 0);
    lua_setfield(vm, -2, "game_vehicle_hook_active");
    lua_pushnumber(vm, static_cast<double>(st.ped_seen));
    lua_setfield(vm, -2, "ped_seen");
    lua_pushnumber(vm, static_cast<double>(st.ped_blocked));
    lua_setfield(vm, -2, "ped_blocked");
    lua_pushnumber(vm, static_cast<double>(st.ped_replaced));
    lua_setfield(vm, -2, "ped_replaced");
    lua_pushnumber(vm, static_cast<double>(st.vehicle_seen));
    lua_setfield(vm, -2, "vehicle_seen");
    lua_pushnumber(vm, static_cast<double>(st.vehicle_blocked));
    lua_setfield(vm, -2, "vehicle_blocked");
    lua_pushnumber(vm, static_cast<double>(st.vehicle_replaced));
    lua_setfield(vm, -2, "vehicle_replaced");
    lua_pushnumber(vm, static_cast<double>(st.filter_faults));
    lua_setfield(vm, -2, "filter_faults");
    lua_pushnumber(vm, static_cast<double>(st.filter_timeouts));
    lua_setfield(vm, -2, "filter_timeouts");
    lua_pushnumber(vm, static_cast<double>(st.recursion_skips));
    lua_setfield(vm, -2, "recursion_skips");
    return 1;
}

int Script::spawn_add_rule(lua_State* vm)
{
    auto& self = script(vm);
    const auto* bridge = spawn_bridge(vm);
    if (!bridge || !bridge->register_rule)
        return push_spawn_unavailable(vm);
    luaL_checktype(vm, 1, LUA_TTABLE);

    uint32_t kind_mask = VISE_SPAWN_KIND_ANY;
    lua_getfield(vm, 1, "kind");
    if (!lua_isnil(vm, -1)) {
        const char* kind_str = luaL_checkstring(vm, -1);
        if (!parse_spawn_kind_mask(kind_str, kind_mask)) {
            lua_pop(vm, 1);
            luaL_errorL(vm, "vise.spawn.add_rule: kind must be 'ped', 'vehicle', or 'any'");
        }
    }
    lua_pop(vm, 1);

    lua_getfield(vm, 1, "action");
    const char* action_str = luaL_checkstring(vm, -1);
    const std::string_view action_sv(action_str ? action_str : "");
    int32_t action = VISE_SPAWN_ACTION_ALLOW;
    if (action_sv == "block") {
        action = VISE_SPAWN_ACTION_BLOCK;
    } else if (action_sv == "replace") {
        action = VISE_SPAWN_ACTION_REPLACE;
    } else {
        lua_pop(vm, 1);
        luaL_errorL(vm, "vise.spawn.add_rule: action must be 'block' or 'replace'");
    }
    lua_pop(vm, 1);

    int32_t priority = 0;
    lua_getfield(vm, 1, "priority");
    if (!lua_isnil(vm, -1))
        priority = static_cast<int32_t>(luaL_checkinteger(vm, -1));
    lua_pop(vm, 1);

    float chance = 1.0f;
    lua_getfield(vm, 1, "chance");
    if (!lua_isnil(vm, -1)) {
        const double ch = luaL_checknumber(vm, -1);
        if (!std::isfinite(ch)) {
            lua_pop(vm, 1);
            luaL_errorL(vm, "vise.spawn.add_rule: chance must be finite");
        }
        chance = static_cast<float>(std::clamp(ch, 0.0, 1.0));
    }
    lua_pop(vm, 1);

    std::vector<uint64_t> match_models;
    lua_getfield(vm, 1, "match");
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        lua_getfield(vm, 1, "model");
    }
    if (!read_spawn_model_list(vm, -1, match_models)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "vise.spawn.add_rule: match/model must be a u64 hash or list of hashes");
    }
    lua_pop(vm, 1);

    std::vector<uint64_t> replace_models;
    lua_getfield(vm, 1, "replace_with");
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        lua_getfield(vm, 1, "replace");
    }
    if (!read_spawn_model_list(vm, -1, replace_models)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "vise.spawn.add_rule: replace_with must be a u64 hash or list of hashes");
    }
    lua_pop(vm, 1);

    if (action == VISE_SPAWN_ACTION_REPLACE && replace_models.empty())
        luaL_errorL(vm, "vise.spawn.add_rule: replace action requires non-empty replace_with");

    vise_spawn_rule_v1 rule{};
    rule.size = static_cast<uint32_t>(sizeof(rule));
    rule.kind_mask = kind_mask;
    rule.priority = priority;
    rule.action = action;
    rule.match_models = match_models.empty() ? nullptr : match_models.data();
    rule.match_count = static_cast<uint32_t>(match_models.size());
    rule.replace_models = replace_models.empty() ? nullptr : replace_models.data();
    rule.replace_count = static_cast<uint32_t>(replace_models.size());
    rule.chance = chance;

    vise_handle_t handle{};
    const vise_status_t st =
        bridge->register_rule(bridge->ctx, self.spawn_owner_id_, &rule, &handle);
    if (st != VISE_OK) {
        lua_pushboolean(vm, 0);
        lua_pushstring(vm, vise_status_name(st));
        return 2;
    }

    auto entry = std::make_unique<SpawnFilterEntry>();
    entry->token = self.next_spawn_token_++;
    entry->handle = handle;
    entry->fn_ref = LUA_NOREF;
    entry->is_rule = true;
    entry->owner = &self;
    const uint64_t token = entry->token;
    self.spawn_filters_.push_back(std::move(entry));

    lua_pushnumber(vm, static_cast<double>(token));
    return 1;
}

int Script::spawn_register_callback_impl(lua_State* vm, uint32_t kind_mask, int fn_idx,
                                         int prio_idx)
{
    auto& self = script(vm);
    const auto* bridge = spawn_bridge(vm);
    if (!bridge || !bridge->register_filter)
        return push_spawn_unavailable(vm);
    luaL_checktype(vm, fn_idx, LUA_TFUNCTION);
    const int32_t priority =
        lua_isnoneornil(vm, prio_idx) ? 0 : static_cast<int32_t>(luaL_checkinteger(vm, prio_idx));

    if (runtime && runtime->script_thread_token.load(std::memory_order_acquire) == 0u) {
        runtime->script_thread_token.store(current_thread_token(), std::memory_order_release);
    }

    lua_pushvalue(vm, fn_idx);
    const int fn_ref = lua_ref(vm, -1);
    lua_pop(vm, 1);

    auto entry = std::make_unique<SpawnFilterEntry>();
    entry->token = self.next_spawn_token_++;
    entry->fn_ref = fn_ref;
    entry->is_rule = false;
    entry->owner = &self;

    vise_handle_t handle{};
    const vise_status_t st = bridge->register_filter(
        bridge->ctx, self.spawn_owner_id_, kind_mask, priority, &Script::spawn_filter_trampoline,
        entry.get(), &handle);
    if (st != VISE_OK) {
        lua_unref(vm, fn_ref);
        lua_pushboolean(vm, 0);
        lua_pushstring(vm, vise_status_name(st));
        return 2;
    }
    entry->handle = handle;
    const uint64_t token = entry->token;
    self.spawn_filters_.push_back(std::move(entry));

    lua_pushnumber(vm, static_cast<double>(token));
    return 1;
}

int Script::spawn_on_ped(lua_State* vm)
{
    return spawn_register_callback_impl(vm, VISE_SPAWN_KIND_PED, 1, 2);
}

int Script::spawn_on_vehicle(lua_State* vm)
{
    return spawn_register_callback_impl(vm, VISE_SPAWN_KIND_VEHICLE, 1, 2);
}

int Script::spawn_on_spawn(lua_State* vm)
{
    uint32_t kind_mask = VISE_SPAWN_KIND_ANY;
    int prio_idx = 3;
    if (!lua_isnoneornil(vm, 2)) {
        if (lua_type(vm, 2) == LUA_TNUMBER) {
            prio_idx = 2;
        } else {
            const char* kind_str = luaL_checkstring(vm, 2);
            if (!parse_spawn_kind_mask(kind_str, kind_mask))
                luaL_errorL(vm, "vise.spawn.on_spawn: kind must be 'ped', 'vehicle', or 'any'");
        }
    }
    return spawn_register_callback_impl(vm, kind_mask, 1, prio_idx);
}

int Script::spawn_remove(lua_State* vm)
{
    auto& self = script(vm);
    const double raw_token = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw_token) || raw_token < 1.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto token = static_cast<uint64_t>(raw_token);
    const auto* bridge = spawn_bridge(vm);
    for (auto it = self.spawn_filters_.begin(); it != self.spawn_filters_.end(); ++it) {
        if ((*it)->token != token)
            continue;
        if (bridge && bridge->unregister)
            (void)bridge->unregister(bridge->ctx, (*it)->handle);
        if ((*it)->fn_ref != LUA_NOREF)
            lua_unref(vm, (*it)->fn_ref);
        self.spawn_filters_.erase(it);
        lua_pushboolean(vm, 1);
        return 1;
    }
    lua_pushboolean(vm, 0);
    return 1;
}

int Script::spawn_clear(lua_State* vm)
{
    auto& self = script(vm);
    const std::size_t count = self.spawn_filters_.size();
    self.release_spawn_entries();
    lua_pushnumber(vm, static_cast<double>(count));
    return 1;
}

void VISE_CALL Runtime::tick(void* userdata, double dt) noexcept
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime.get() != userdata || runtime->shutting_down)
        return;
    runtime->script_thread_token.store(current_thread_token(), std::memory_order_release);
    vise::luau::poll_input_backend();
    vise::luau::poll_pad_backend();
    runtime->tick_locked(dt);
}

void VISE_CALL Runtime::on_host_event(void* userdata, vise_str_view_t name,
                                      vise_str_view_t payload_json) noexcept
{
    ReentrantScopedLock lock(runtime_mutex);
    if (!runtime || runtime.get() != userdata || runtime->shutting_down)
        return;
    const auto name_sv = vise::view(name);
    if (name_sv.empty() || name_sv.size() > max_event_name_bytes ||
        name_sv.find('\0') != std::string_view::npos) {
        return;
    }
    if (!runtime->event_bus.has_active_listener(name_sv))
        return;
    if (runtime->event_bus.emit_depth() >= max_event_emit_depth) {
        runtime->host.log(VISE_LOG_WARN, "Host event dropped: Luau event recursion limit exceeded");
        return;
    }

    try {
        vise::luau::DataValue payload(nullptr);
        const auto payload_sv = vise::view(payload_json);
        if (!payload_sv.empty()) {
            if (!vise::luau::parse_json(payload_sv, payload, VISE_EVENT_MAX_PAYLOAD_BYTES,
                                        vise::luau::max_data_depth, vise::luau::max_data_nodes)) {
                runtime->host.log(
                    VISE_LOG_WARN,
                    "Host event '" + std::string(name_sv) +
                        "' dropped: payload is not valid JSON or exceeds Luau data limits");
                return;
            }
        }
        (void)runtime->event_bus.emit(nullptr, name_sv, payload, true, false, false);
    } catch (...) {
        runtime->host.log(VISE_LOG_WARN, "Host event dropped: failed to dispatch into Luau");
    }
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK)
        return status;
    {
        ScopedLock lock(runtime_mutex);
        if (runtime)
            return VISE_ERR_ALREADY_REGISTERED;
    }
    if (!host->register_tick || !host->unregister_tick || !api.has_capability("script_tick"))
        return VISE_ERR_NOT_SUPPORTED;
    if (const auto status = vise::fill_info(info, "vise-luau", runtime_version, "VISE");
        status != VISE_OK)
        return status;

    auto candidate = std::unique_ptr<Runtime>(new (std::nothrow) Runtime(host));
    if (!candidate)
        return VISE_ERR_OUT_OF_MEMORY;

    Runtime* raw_runtime = candidate.get();
    {
        ScopedLock lock(runtime_mutex);
        if (runtime)
            return VISE_ERR_ALREADY_REGISTERED;
        runtime = std::move(candidate);
    }

    vise_handle_t tick_handle{};
    const auto status = api.register_tick(Runtime::tick, raw_runtime, &tick_handle);
    if (status != VISE_OK) {
        ScopedLock lock(runtime_mutex);
        if (runtime.get() == raw_runtime)
            runtime.reset();
        return status;
    }

    vise_handle_t event_handle{};
    if (api.has_events()) {
        const auto ev_status =
            api.subscribe_event("*", Runtime::on_host_event, raw_runtime, &event_handle);
        if (ev_status != VISE_OK) {
            (void)api.unregister_tick(tick_handle);
            ScopedLock lock(runtime_mutex);
            if (runtime.get() == raw_runtime)
                runtime.reset();
            return ev_status;
        }
    }

    ScopedLock lock(runtime_mutex);
    if (runtime.get() == raw_runtime) {
        runtime->tick_handle = tick_handle;
        runtime->event_handle = event_handle;
    }
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    vise_handle_t tick_handle{};
    vise_handle_t event_handle{};
    {
        ScopedLock lock(runtime_mutex);
        if (!runtime || runtime->host.get() != host || runtime->shutting_down)
            return;
        runtime->shutting_down = true;
        runtime->release_all_owned_canvases();
        runtime->ui_bridge.reset();
        runtime->release_gameui_resources();
        runtime->gameui.store(nullptr, std::memory_order_release);
        runtime->release_spawn_resources();
        runtime->spawn_bridge.store(nullptr, std::memory_order_release);
        tick_handle = runtime->tick_handle;
        event_handle = runtime->event_handle;
    }
    const vise::Host api(host);
    if (vise_handle_valid(event_handle))
        (void)api.unsubscribe_event(event_handle);
    (void)api.unregister_tick(tick_handle);
    {
        ScopedLock lock(runtime_mutex);
        if (runtime && runtime->host.get() == host) {
            runtime->unload_all(Script::UnloadReason::shutdown);
            runtime.reset();
        }
    }
    vise::luau::shutdown_input_backend();
    vise::luau::shutdown_pad_backend();
    // After every script let go of its sounds: XAudio2 and its callbacks into
    // this module go before the module can be unloaded.
    vise::luau::spatial_shutdown();
}

VISE_LUAU_QUEUE_SOURCE(vise_str_view_t source)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (runtime->directory)
        return VISE_ERR_UNAVAILABLE;
    if ((!source.data && source.len) || source.len > runtime->limits.max_source_bytes)
        return VISE_ERR_INVALID_ARG;
    try {
        std::string edit(source.data ? source.data : "", source.len);
        runtime->pending = std::move(edit);
        return VISE_OK;
    } catch (const std::bad_alloc&) {
        return VISE_ERR_OUT_OF_MEMORY;
    }
}

VISE_LUAU_WATCH_DIRECTORY(vise_str_view_t directory)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (runtime->directory)
        return VISE_ERR_ALREADY_REGISTERED;
    if (runtime->pending || runtime->active)
        return VISE_ERR_UNAVAILABLE;
    if (!directory.data || directory.len == 0 || directory.len > 4096)
        return VISE_ERR_INVALID_ARG;

    const auto utf8 = vise::view(directory);
    if (utf8.find('\0') != std::string_view::npos)
        return VISE_ERR_INVALID_ARG;

    try {
        std::filesystem::path path(std::u8string(utf8.begin(), utf8.end()));
        if (!path.is_absolute())
            return VISE_ERR_INVALID_ARG;
#ifdef _WIN32
        const auto drive = path.root_name().native();
        if (drive.size() != 2 || drive[1] != L':')
            return VISE_ERR_INVALID_ARG;
#endif
        std::error_code error;
        const auto scripts_status = std::filesystem::symlink_status(path, error);
        const bool scripts_missing =
            error == std::errc::no_such_file_or_directory ||
            (!error && scripts_status.type() == std::filesystem::file_type::not_found);
        const bool scripts_directory =
            !error && std::filesystem::is_directory(scripts_status);
        if (!scripts_directory && !scripts_missing)
            return VISE_ERR_INVALID_ARG;

        // Packages live beside the scripts root; the same rule in core and here
        // covers a custom `scripts_dir`: `<scripts_dir>/../packages/`.
        const std::u8string scripts_u8 = path.u8string();
        const std::string_view scripts_text(
            reinterpret_cast<const char*>(scripts_u8.data()), scripts_u8.size());
        const std::filesystem::path packages_dir =
            vise::mod_package::packages_root_for_scripts({}, scripts_text);
        std::error_code packages_ec;
        const auto packages_status =
            std::filesystem::symlink_status(packages_dir, packages_ec);
        const bool packages_missing =
            packages_ec == std::errc::no_such_file_or_directory ||
            (!packages_ec && packages_status.type() == std::filesystem::file_type::not_found);
        const bool packages_present =
            !packages_missing && !packages_ec &&
            std::filesystem::is_directory(packages_status) &&
            !vise::mod_package::is_link_or_reparse_point(packages_dir);
        // A package-only install may have no flat scripts folder at all; an
        // existing flat path that is not a directory is still rejected.
        if (scripts_missing && !packages_present)
            return VISE_ERR_INVALID_ARG;

        const vise::luau::LuauLimits limits =
            vise::luau::load_luau_limits_for_scripts_dir(path);
        // Build every piece in local state first: a failure here must leave the
        // runtime unregistered so the host can retry the whole call.
        vise::luau::DirectoryWatch directory_watch(path, limits.max_scripts,
                                                   limits.max_source_bytes);
        std::optional<vise::luau::PackageWatch> packages;
        std::set<std::u8string> shadowed_flat;

        if (packages_present) {
            Runtime* raw = runtime.get();
            packages.emplace(packages_dir, limits.max_source_bytes,
                             [raw](std::string_view line) { raw->host.log(VISE_LOG_WARN, line); });
            for (const auto& package : packages->packages()) {
                const std::string flat = package.id + ".luau";
                shadowed_flat.insert(flat_shadow_key(std::u8string_view(
                    reinterpret_cast<const char8_t*>(flat.data()), flat.size())));
            }
            if (!packages->packages().empty()) {
                const std::u8string packages_u8 = packages_dir.u8string();
                const std::string packages_text(reinterpret_cast<const char*>(packages_u8.data()),
                                                packages_u8.size());
                runtime->host.log(
                    VISE_LOG_INFO,
                    "luau packages discovered: " +
                        std::to_string(packages->packages().size()) +
                        " package(s) under '" + packages_text + "'");
            }
            // One startup line per name the package tree takes over, since the
            // watcher drops those flat files before they are ever read.
            for (const auto& package : packages->packages()) {
                std::error_code flat_ec;
                const std::filesystem::path flat = path / (package.id + ".luau");
                if (std::filesystem::is_regular_file(
                        std::filesystem::symlink_status(flat, flat_ec)) &&
                    !flat_ec) {
                    runtime->host.log(VISE_LOG_WARN,
                                      "Luau package '" + package.id +
                                          "' wins over flat script '" + package.id + ".luau'");
                }
            }
        }
        directory_watch.set_shadowed_names(shadowed_flat);

        runtime->limits = limits;
        runtime->queued_storage.set_max_bytes(limits.max_storage_bytes);
        runtime->directory.emplace(std::move(directory_watch));
        runtime->packages = std::move(packages);
        return VISE_OK;
    } catch (const std::bad_alloc&) {
        return VISE_ERR_OUT_OF_MEMORY;
    } catch (const std::filesystem::filesystem_error&) {
        return VISE_ERR_INVALID_ARG;
    }
}

VISE_LUAU_SET_GAMEUI_BRIDGE(const vise_gameui_api_v1* bridge)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (bridge) {
        if (bridge->size < offsetof(vise_gameui_api_v1, phone_is_open) ||
            bridge->version != VISE_GAMEUI_API_VERSION || !bridge->ctx)
            return VISE_ERR_ABI_MISMATCH;
    }
    if (runtime->gameui.load(std::memory_order_acquire) != bridge) {
        runtime->release_gameui_resources();
        ++runtime->gameui_generation;
        runtime->gameui.store(bridge, std::memory_order_release);
    }
    return VISE_OK;
}

VISE_LUAU_SET_SPAWN_BRIDGE(const vise_spawn_intercept_api_v1* bridge)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (bridge) {
        if (bridge->size < sizeof(vise_spawn_intercept_api_v1) ||
            bridge->version != VISE_SPAWN_INTERCEPT_API_VERSION || !bridge->ctx)
            return VISE_ERR_ABI_MISMATCH;
    }
    if (runtime->spawn_bridge.load(std::memory_order_acquire) != bridge) {
        runtime->release_spawn_resources();
        runtime->spawn_bridge.store(bridge, std::memory_order_release);
    }
    return VISE_OK;
}

VISE_LUAU_SET_UI_BRIDGE(const vise_luau_ui_bridge_v1* bridge)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (!bridge) {
        runtime->release_all_owned_canvases();
        runtime->ui_bridge.reset();
        return VISE_OK;
    }
    const auto min_size = static_cast<uint32_t>(offsetof(vise_luau_ui_bridge_v1, load_font));
    if (bridge->size < min_size)
        return VISE_ERR_ABI_MISMATCH;
    vise_luau_ui_bridge_v1 stored{};
    const std::size_t copy_n = std::min(static_cast<std::size_t>(bridge->size), sizeof(stored));
    std::memcpy(&stored, bridge, copy_n);
    stored.size = static_cast<uint32_t>(copy_n);
    if (runtime->ui_bridge.has_value() &&
        (runtime->ui_bridge->ctx != stored.ctx ||
         runtime->ui_bridge->destroy_canvas != stored.destroy_canvas)) {
        runtime->release_all_owned_canvases();
    }
    runtime->ui_bridge = stored;
    return VISE_OK;
}

VISE_LUAU_SET_TEST_KEY(vise_str_view_t name, int down)
{
    const std::string_view key(name.data != nullptr ? name.data : "", name.data != nullptr ? name.len : 0u);
    if (key.empty()) {
        vise::luau::reset_test_keys();
        return VISE_OK;
    }
    const int vk = vise::luau::resolve_virtual_key(key);
    if (vk < 0)
        return VISE_ERR_INVALID_ARG;
    vise::luau::set_test_key(vk, down != 0);
    return VISE_OK;
}

VISE_LUAU_SET_TEST_PAD(vise_str_view_t name, float value)
{
    const std::string_view control(name.data != nullptr ? name.data : "", name.data != nullptr ? name.len : 0u);
    if (control.empty()) {
        vise::luau::reset_test_pad();
        return VISE_OK;
    }
    return vise::luau::set_test_pad(control, value) ? VISE_OK : VISE_ERR_INVALID_ARG;
}

VISE_LUAU_DISPATCH_UI(int overlay_open)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down || !runtime->ui_bridge)
        return VISE_ERR_UNAVAILABLE;
    runtime->dispatch_ui_locked(overlay_open != 0);
    return VISE_OK;
}
