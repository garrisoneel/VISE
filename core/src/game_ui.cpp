#include <vise/game_ui_runtime.hpp>

#include <vise/fault_guard.hpp>
#include <vise/map_shapes.hpp>
#include <vise/overlay_asset_validation.hpp>
#include <vise/save_blob.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif
#endif

namespace vise::core {
namespace {

// ---------------------------------------------------------------------------
// Address table for game build 1.0.2.1.
//
// Every entry is checked against the running image before the address is
// used. "??" matches any byte (a rel32 or a build-varying immediate). A
// function whose bytes do not match is never called; entries are data
// structures the game owns, and are checked only for lying inside the image.
//
// Source: the integration handbook's preferred-base addresses, converted to
// RVAs (address - 0x140000000), and the bytes read from the 1.0.2.1 image.
// ---------------------------------------------------------------------------

struct SymbolSpec {
    const char* name;
    uint32_t rva;
    const char* pattern;
};

constexpr uint32_t hud_manager_getter_rva = 0x1390610u;
constexpr uint32_t hud_post_rva = 0x1CA1CD0u;
constexpr uint32_t hud_allocate_rva = 0x4F97130u;
constexpr uint32_t hud_set_string_rva = 0xC1B970u;
constexpr uint32_t hud_lock_rva = 0x4B40u;
constexpr uint32_t hud_unlock_rva = 0x4D9DAB0u;
constexpr uint32_t hud_ctor_type0_rva = 0x587B1A0u;
constexpr uint32_t hud_ctor_type1_rva = 0x237E6E0u;
constexpr uint32_t hud_ctor_type3_rva = 0x237F7D0u;
constexpr uint32_t hud_ctor_type4_rva = 0x237EA50u;
constexpr uint32_t hud_ctor_type6_rva = 0x237F6F0u;
constexpr uint32_t hud_ctor_type7_rva = 0x237F610u;
constexpr uint32_t hud_ctor_type8_rva = 0x237E7D0u;
constexpr uint32_t hud_ctor_type11_rva = 0x5A7A130u;
constexpr uint32_t hud_ctor_type12_rva = 0x237F0E0u;
constexpr uint32_t prompt_lookup_rva = 0x29E8D30u;
constexpr uint32_t prompt_set_text_rva = 0x508D30u;
constexpr uint32_t picture_create_texture_rva = 0x34BEB0u;
constexpr uint32_t picture_make_dictionary_rva = 0x1D5A370u;
constexpr uint32_t picture_add_texture_rva = 0x5C061F0u;
constexpr uint32_t picture_register_dictionary_rva = 0x1D5A3E0u;
constexpr uint32_t picture_key_exists_rva = 0x1D5A310u;
constexpr uint32_t picture_slot_holders_rva = 0x503F4F0u;
constexpr uint32_t picture_remove_slot_rva = 0x25EFAF0u;
constexpr uint32_t picture_release_texture_rva = 0x4FB0380u;
constexpr uint32_t picture_store_lookup_rva = 0x1A2FED0u;
constexpr uint32_t picture_wrap_rva = 0x4036F20u;
constexpr uint32_t picture_ready_test_rva = 0x13B8A20u;
constexpr uint32_t picture_natural_size_rva = 0x15BE960u;
constexpr uint32_t radio_parser_rva = 0x5B23F90u;
constexpr uint32_t radio_reader_rva = 0x2462970u;
constexpr uint32_t radio_vtable_rva = 0x61DA110u;
constexpr std::size_t radio_entry_size = 0x18u;
constexpr std::size_t radio_max_entries = 64u;
// audRadioAudioEntity registry, the table the game's wheel draws from.
constexpr uint32_t radio_manager_global_rva = 0x0AB5CDF8u;
constexpr uint32_t radio_station_alloc_rva = 0x4F97130u;
constexpr uint32_t radio_station_ctor_rva = 0x1984410u;
constexpr uint32_t radio_station_init_rva = 0x242ECB0u;
constexpr std::size_t radio_manager_table_offset = 0x40u;
constexpr std::size_t radio_manager_count_offset = 0x840u;
constexpr std::size_t radio_manager_unlocked_offset = 0x964u;
constexpr std::size_t radio_manager_table_capacity =
    (radio_manager_count_offset - radio_manager_table_offset) / sizeof(void*);
constexpr uint32_t radio_stock_count = 141u;
constexpr uint32_t radio_stock_unlocked = 22u;
constexpr std::size_t radio_station_size = 0x660u;
constexpr std::size_t radio_station_metadata_offset = 0x360u;
constexpr std::size_t radio_metadata_size = 80u;
constexpr std::size_t radio_metadata_flags_offset = 1u;
constexpr std::size_t radio_metadata_key_offset = 8u;
constexpr uint32_t radio_metadata_category_mask = 0x3Cu;
constexpr uint8_t radio_metadata_class_id = 0x10u;
constexpr uint32_t picture_store_rva = 0x0AB42E88u;
// Pictures are on for the wallpaper path: texture insertion plus the asset
// override, with the small-element gate hooks deliberately left off. The gate
// hooks faulted at boot; a screen-sized wallpaper does not need them.
constexpr bool enable_picture_path = true;
constexpr uint32_t picture_store_vtable_rva = 0x61CF7C0u;

// Game archives (RPF). The table of open archives is a 0x30-byte object behind
// a global pointer: ids 0..999 in an array at +0x10 (count +0x0C), later ids in
// an array at +0x20 (count +0x1C); empty slots are null. GetCollection does no
// bounds or null check, so the slot is read first. An archive object's vtable
// is checked before each call. Static traces of Open, Read, Size, Close and the
// name getter (depth 4) reach no script-thread lookup.
constexpr uint32_t archive_table_global_rva = 0x098D4B30u;
constexpr uint32_t archive_get_collection_rva = 0x04EFC9F0u;
constexpr uint32_t archive_vtable_rva = 0x062FD480u;
constexpr uint32_t archive_open_rva = 0x028CD2A0u;  // vtable +0x20: (name, readOnly=1) -> handle or -1
constexpr uint32_t archive_read_rva = 0x00314330u;  // vtable +0x50: (handle, buffer, int) -> int
constexpr uint32_t archive_close_rva = 0x009DF730u; // vtable +0x88: (handle)
constexpr uint32_t archive_size_rva = 0x00049180u;  // vtable +0x98: (handle) -> int
// What Open calls once it has found a file: (archive, place) -> handle, 0 when
// the file can't be opened.
constexpr uint32_t archive_open_index_rva = 0x015DBD90u;
constexpr uint32_t archive_name_rva = 0x055B2740u;  // vtable +0x1F0: () -> const char*
constexpr uint32_t archive_first_block = 1000u;
constexpr uint32_t archive_max_later = 0xFFFFu - archive_first_block;

// Game texture sets, as TXD::REQUEST_STREAMED_TXD / SET_STREAMED_TXD_AS_NO_
// LONGER_NEEDED / HAS_STREAMED_TXD_LOADED use them, minus the script's
// resource list. A set's key is looked up in a hash table (a u32 bucket count,
// buckets of u32 entry numbers or ~0, 16-byte entries: u64 key, u32 slot, u32
// next); its index is (module id & 0x3F) << 22 | slot. The natives build a
// 0x38-byte script resource (vtable 0x06309860) for the index: its constructor
// asks the streaming store for the set and sets the script-required flag
// (0x10); its slot 5 clears the flag and lets the set go (the script's list
// calls it when the script lets go; slot 0 with no free flag does nothing). A
// set's streaming index is the module's first index plus the slot, and
// 0x04E51F40 reads its loaded bit. Static traces (depth 6) of the constructor,
// slot 5, the index helper and the loaded read reach no script-thread lookup
// (0x00A54D90); the natives call it only to reach the script's list, which
// VISE does not use. The natives hold the scripts' UI lock around all of it.
// The required flag is a bit, not a count: a hold VISE gives back clears every
// script's hold on that set, as two scripts sharing a set do in the game.
constexpr uint32_t txd_bucket_count_rva = 0x0AB42F20u; // u32
constexpr uint32_t txd_buckets_rva = 0x0AB42F18u;      // u32*
constexpr uint32_t txd_entries_rva = 0x0AB42F08u;      // 16-byte entries
constexpr uint32_t txd_module_id_rva = 0x0AB42E94u;    // u32, low 6 bits
constexpr uint32_t txd_first_index_rva = 0x0AB42E90u;  // u32: the module's first streaming index
constexpr uint32_t txd_lookup_rva = 0x044F4960u;       // the loaded native's core (reads the above)
constexpr uint32_t txd_resource_ctor_rva = 0x05B979E0u;    // (object, index) -> object
constexpr uint32_t txd_resource_vtable_rva = 0x06309860u;
constexpr uint32_t txd_resource_release_rva = 0x029E8D70u; // vtable +0x28: (object)
constexpr uint32_t txd_loaded_rva = 0x04E51F40u;           // (streaming index) -> bool

// Text hook: a reserved hash range ("LARP") and a bounded string map.
constexpr uint32_t text_hash_base = 0x4C415250u;
constexpr uint32_t text_hash_first = text_hash_base + 1u;
constexpr std::size_t text_hook_max_entries = 256u;
// Mods' free-text labels: a range ("LABL") and a pool of their own, so labels
// cannot use up the bridge's words.
constexpr uint32_t label_hash_first = 0x4C41424Cu + 1u;
constexpr std::size_t label_max_entries = 1024u;
constexpr std::size_t page_body_max = 4096u;
constexpr uint64_t text_any_table = 0xFFFFFFFEA5B67FD4ull;
constexpr uint32_t text_fixed_settings_hash = 0x4D214AACu;

// Alert button action hashes -> 1-based slots.
constexpr uint32_t page_action_a = 0xBECD815Au;
constexpr uint32_t page_action_b = 0x946F81F8u;
constexpr uint32_t page_action_x = 0x2C7A6CD3u;
constexpr uint32_t page_action_y = 0x8980CFABu;
constexpr uint32_t page_action_fifth = 0xB93B4F98u;
constexpr uint32_t page_background_hashes[] = {
    0u,         0x0BE3F066u, 0x9E2894F1u, 0x6F1DB6BCu,
    0x5F9E8F30u, 0x87E45FB3u, 0x750CBA04u,
};

constexpr SymbolSpec hud_symbols[] = {
    {"hud.manager_getter", hud_manager_getter_rva, "48 8B 05 ?? ?? ?? ?? C3"},
    {"hud.post", hud_post_rva, "56 57 55 53 48 83 EC 38 4C 89 C6 45 8B 40 34"},
    {"hud.allocate", hud_allocate_rva, "BA 10 00 00 00 E9"},
    {"hud.set_string", hud_set_string_rva,
     "56 57 48 83 EC 28 48 89 CE 48 89 D1 BA FF FF FF FF"},
    {"hud.lock", hud_lock_rva, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {"hud.unlock", hud_unlock_rva,
     "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
    {"hud.ctor_type0", hud_ctor_type0_rva, "56 48 83 EC 20 31 D2 48 89 CE E8"},
    {"hud.ctor_type1", hud_ctor_type1_rva,
     "56 48 83 EC 20 BA 01 00 00 00 48 89 CE E8"},
    {"hud.ctor_type3", hud_ctor_type3_rva,
     "56 48 83 EC 20 BA 03 00 00 00 48 89 CE E8"},
    {"hud.ctor_type4", hud_ctor_type4_rva,
     "56 48 83 EC 20 BA 04 00 00 00 48 89 CE E8"},
    {"hud.ctor_type6", hud_ctor_type6_rva,
     "56 48 83 EC 20 BA 06 00 00 00 48 89 CE E8"},
    {"hud.ctor_type7", hud_ctor_type7_rva,
     "56 48 83 EC 20 BA 07 00 00 00 48 89 CE E8"},
    {"hud.ctor_type8", hud_ctor_type8_rva,
     "56 48 83 EC 20 BA 08 00 00 00 48 89 CE E8"},
    {"hud.ctor_type11", hud_ctor_type11_rva,
     "56 48 83 EC 20 BA 0B 00 00 00 48 89 CE E8"},
    {"hud.ctor_type12", hud_ctor_type12_rva,
     "56 48 83 EC 20 BA 0C 00 00 00 48 89 CE E8"},
};

constexpr SymbolSpec prompt_symbols[] = {
    {"prompt.lookup", prompt_lookup_rva, "56 48 83 EC 20 E8"},
    {"prompt.set_text", prompt_set_text_rva, "48 85 C9 74 12 4D 85 C0 75 05 E9"},
};

constexpr SymbolSpec picture_symbols[] = {
    {"picture.create_texture", picture_create_texture_rva,
     "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 68"},
    {"picture.make_dictionary", picture_make_dictionary_rva,
     "56 48 83 EC 20 48 89 CE E8"},
    {"picture.add_texture", picture_add_texture_rva,
     "56 57 53 48 83 EC 30 48 89 CF 89 54 24 24"},
    {"picture.register_dictionary", picture_register_dictionary_rva,
     "41 57 41 56 56 57 55 53 48 83 EC 28 48 89 CF 48 8B 09"},
    {"picture.key_exists", picture_key_exists_rva,
     "44 8B 91 98 00 00 00 49 89 D0 48 89 D0 31 D2"},
    {"picture.slot_holders", picture_slot_holders_rva,
     "41 56 56 57 53 48 83 EC 28 89 D6 89 CF E8"},
    {"picture.remove_slot", picture_remove_slot_rva,
     "41 56 56 57 53 48 83 EC 28 48 8B 01 48 89 CF"},
    {"picture.release_texture", picture_release_texture_rva,
     "56 48 83 EC 20 66 B8 FF FF 66 F0 0F C1 41 46"},
};

constexpr SymbolSpec override_symbols[] = {
    {"picture.store_lookup", picture_store_lookup_rva,
     "41 56 56 57 55 53 48 83 EC 60"},
    {"picture.store_lookup.wrap", 0x1A2FFF8u, "E8 23 6F 60 02"},
    {"picture.wrap", picture_wrap_rva,
     "41 57 41 56 41 54 56 57 55 53 48 83 EC 60"},
    {"picture.ready_test", picture_ready_test_rva,
     "41 57 41 56 41 55 41 54 56 57 53 48 83 EC 30"},
    {"picture.natural_size", picture_natural_size_rva,
     "56 48 83 EC 20 48 C7 01 00 00 00 00 48 85 D2"},
};

constexpr SymbolSpec archive_symbols[] = {
    {"archive.get_collection", archive_get_collection_rva,
     "48 83 EC 28 E8 ?? ?? ?? ?? 48 85 C0 74 26 48 8B 08"},
    {"archive.name", archive_name_rva, "48 8B 41 08 0F B6 50 47 48 8B 48 38"},
    {"archive.open", archive_open_rva, "56 48 83 EC 20 48 C7 C0 FF FF FF FF 45 84 C0"},
    {"archive.read", archive_read_rva, "41 56 56 57 55 53 48 83 EC 30 44 89 CE 4C 89 C7"},
    {"archive.close", archive_close_rva, "48 83 EC 28 48 89 D1 E8 ?? ?? ?? ?? 31 C0"},
    {"archive.size", archive_size_rva, "E9 0B 00 00 00"},
    {"archive.open_index", archive_open_index_rva, "56 57 48 83 EC 28 48 89 CF E8 42 00 00 00 48 85 C0"},
};

constexpr SymbolSpec texture_set_symbols[] = {
    // The loaded native's core: its RIP-relative loads pin the table globals.
    {"txd.lookup", txd_lookup_rva,
     "56 57 48 83 EC 28 44 8B 0D B3 E5 64 06 48 89 C8 31 D2 4C 8B 05 9F E5 64 06 49 F7 F1"},
    {"txd.lookup.entries", txd_lookup_rva + 0x27u, "48 8B 05 7A E5 64 06"},
    {"txd.lookup.module", txd_lookup_rva + 0x5Du, "8B 35 D1 E4 64 06 83 E6 3F C1 E6 16"},
    {"txd.lookup.first_index", txd_lookup_rva + 0x70u, "8B 0D BA E4 64 06"},
    {"txd.resource", txd_resource_ctor_rva,
     "56 48 83 EC 20 41 89 D1 4C 8D 05 99 B4 FA 04 66 BA 06 00 48 89 CE E8 E5 49 DE FB "
     "48 8D 05 5E 1E 77 00 48 89 06"},
    {"txd.release", txd_resource_release_rva, "56 57 48 83 EC 38 48 8D 7C 24 2C 48 89 CE 48 89 FA"},
    {"txd.loaded", txd_loaded_rva,
     "56 48 83 EC 20 89 CE E8 ?? ?? ?? ?? 81 E6 FF FF FF 0F 81 FE FF FF FF 0F"},
    // Every set call runs under the scripts' UI lock, as the natives do.
    {"txd.lock", hud_lock_rva, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {"txd.unlock", hud_unlock_rva,
     "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
};

constexpr SymbolSpec page_symbols[] = {
    {"text.lookup", 0x37580D0u, "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 78"},
    {"page.alert_manager", 0x53D54B0u, "48 8B 05 41 F9 A4 04 C3"},
    {"page.push", 0x23598B0u, "41 57 41 56 41 54 56 57 55 53 48 83 EC 50"},
    {"page.remove", 0x2358900u, "41 57 41 56 56 57 53 48 83 EC 20"},
    {"page.update", 0x2359A50u, "48 83 EC 28 4C 89 4C 24 20 45 31 C9"},
    {"page.button_event", 0x2358620u,
     "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 38"},
};

// DOES_TEXT_LABEL_EXIST's body: the title's text lock around its lookup, so
// a label slot can be checked against the title's own texts before first use.
constexpr uint32_t text_exists_rva = 0x1CD5270u;
constexpr SymbolSpec label_symbols[] = {
    {"text.exists", text_exists_rva,
     "56 57 53 48 83 EC 30 48 8D 3D ?? ?? ?? ?? 89 CE 48 89 F9 E8 ?? ?? ?? ??"},
};

constexpr SymbolSpec radio_symbols[] = {
    {"radio.parser", radio_parser_rva,
     "56 57 53 48 81 EC C0 00 00 00 48 8D 5C 24 28 48 89 CF"},
    {"radio.reader", radio_reader_rva,
     "66 85 D2 74 11 0F B7 C2 44 39 01 74 12 48 83 C1 18 48 FF C8 75 F2"},
};

// The audRadioAudioEntity registry the wheel draws from: its station
// allocator, constructor and initializer, taken from the working radio mod.
constexpr SymbolSpec radio_registry_symbols[] = {
    {"radio.station_alloc", radio_station_alloc_rva,
     "BA 10 00 00 00 E9 36 50 E0 FF"},
    {"radio.station_ctor", radio_station_ctor_rva,
     "41 56 56 57 53 48 83 EC 38 C5 F8 29 74 24 20 48 89 D7 48 89 CE E8"},
    {"radio.station_init", radio_station_init_rva,
     "41 57 41 56 41 54 56 57 55 53 48 81 EC 80 00 00 00 C5 F9 7F 7C 24 70 C5"},
    {"radio.lock", hud_lock_rva, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {"radio.unlock", hud_unlock_rva,
     "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
};

// Pause list: the layout-source parser path. The first five functions are
// called by us; the last four entries are also detoured (the entry bytes are
// the whole prologue, so nothing relative is moved into a trampoline).
constexpr SymbolSpec pause_symbols[] = {
    {"pause.parse_array", 0x4062610u,
     "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC A8 00 00 00"},
    {"pause.copy_element", 0x40786E0u,
     "41 57 41 56 56 57 53 48 83 EC 20 48 89 CF B9 68 00 00 00"},
    {"pause.insert_after", 0x4FB59E0u,
     "56 57 48 83 EC 28 48 39 CA 74 38 48 89 D6 48 89 CF"},
    {"pause.attach", 0x57E5AB0u,
     "41 57 41 56 56 57 53 48 83 EC 50 80 B9 7E 01 00 00 00"},
    {"pause.send", 0x591110u,
     "56 57 48 83 EC 28 48 8B 01 48 89 D6 48 89 CF"},
    {"pause.route", 0x22BEE30u,
     "56 57 53 48 83 EC 30 48 89 CF 48 89 D6 8B 49 1C"},
    {"pause.is_panel", 0x593240u,
     "56 57 48 83 EC 28 48 8D 7C 24 24 48 89 CE 48 89 F9"},
};

// Settings: the native rows builder.
constexpr SymbolSpec settings_symbols[] = {
    {"settings.section_count", 0x239E0A0u,
     "41 56 56 57 53 48 83 EC 28 48 89 CF 48 8B 89 20 02 00 00"},
    {"settings.row_maker", 0x23A1050u,
     "56 57 53 48 83 EC 20 48 8B 01 48 89 CE 48 85 C0"},
    {"settings.growth", 0x22BE480u,
     "41 56 56 57 53 48 83 EC 28 4C 8D 74 24 20 89 D3"},
    {"settings.section_find", 0x239E120u,
     "56 57 53 48 83 EC 20 48 85 D2 74 0B 48 89 D0"},
    {"settings.value_change", 0x23A7A20u,
     "41 57 41 56 41 55 41 54 56 57 55 53 48 81 EC 38 07 00 00"},
    {"settings.row_refresh", 0x23A39C0u,
     "41 57 41 56 56 57 55 53 48 83 EC 58 48 8B 41 40"},
    {"settings.row_labels", 0x23A36D0u,
     "41 56 56 57 53 48 83 EC 28 48 8B 41 40"},
};

// Data the detours compare pointers against. The first qword at `rva + offset`
// must equal image_base + `value_rva`.
struct DataPointerCheck {
    uint32_t rva;
    uint32_t offset;
    uint32_t value_rva;
};
constexpr DataPointerCheck pause_data_checks[] = {
    {0x6310470u, 0, 0x22CC910u}, // row widget vtable
    {0x6317300u, 0, 0x2A85380u}, // focus gained message vtable
    {0x6317340u, 0, 0x2A853D0u}, // focus lost message vtable
    {0x6318160u, 0, 0x2A506A0u}, // A input event vtable
};
constexpr DataPointerCheck settings_data_checks[] = {
    {0x61CAE80u, 0, 0x239F170u},   // bool switch row vtable
    {0x61CAE80u, 0x38u, 0x23A39C0u}, // row refresh
    {0x61CAE80u, 0x40u, 0x23A36D0u}, // row label/help apply
    {0x61A2C90u, 0, 0x22B8540u},   // text widget vtable
    {0x61A38E0u, 0, 0x22B9440u},   // text widget vtable (derived)
};

constexpr DataPointerCheck archive_data_checks[] = {
    {archive_vtable_rva, 0x20u, archive_open_rva},
    {archive_vtable_rva, 0x50u, archive_read_rva},
    {archive_vtable_rva, 0x88u, archive_close_rva},
    {archive_vtable_rva, 0x98u, archive_size_rva},
    {archive_vtable_rva, 0x1F0u, archive_name_rva},
};

constexpr DataPointerCheck texture_set_data_checks[] = {
    {txd_resource_vtable_rva, 0x28u, txd_resource_release_rva},
};

constexpr uint32_t pause_settings_label = 0x2226FB22u; // the stock Settings row label
constexpr uint32_t pause_find_attribute_rva = 0x44FDF0u; // element+8 attribute lookup
constexpr uint32_t pause_row_vtable_rva = 0x6310470u;
constexpr uint32_t pause_screen_vtable_rva = 0x61A1AC0u;
constexpr uint32_t pause_panel_vtable_rva = 0x631AD00u;
constexpr uint32_t pause_grid_vtable_rva = 0x63100A0u;
constexpr uint32_t pause_extra_a_vtable_rva = 0x61A0F90u;
constexpr uint32_t pause_extra_b_vtable_rva = 0x61A7660u;
constexpr uint32_t pause_focus_gained_rva = 0x6317300u;
constexpr uint32_t pause_focus_lost_rva = 0x6317340u;
constexpr uint32_t pause_event_a_rva = 0x6318160u;
constexpr uint32_t settings_section_title_hash = text_fixed_settings_hash;
constexpr uint32_t settings_display_tab = 0x8CB118F1u;
constexpr uint32_t settings_visual_effects_section = 0x96851F91u;
constexpr uint32_t settings_switch_row_vtable_rva = 0x61CAE80u;
constexpr uint32_t settings_text_vtable_rva = 0x61A2C90u;
constexpr uint32_t settings_text_derived_vtable_rva = 0x61A38E0u;
constexpr std::size_t pause_row_text_label_offset = 0x198u;
constexpr std::size_t pause_row_text_resolved_offset = 0x190u;
constexpr std::size_t row_children_count_offset = 0x16Cu;
constexpr std::size_t row_children_array_offset = 0x170u;
constexpr std::size_t widget_vtable_offset = 0x0u;
constexpr std::size_t settings_row_reference_offset = 0x40u;
constexpr std::size_t settings_row_label_offset = 0x1Cu;
constexpr std::size_t settings_row_help_offset = 0x20u;
constexpr std::size_t settings_row_checked_offset = 0x69u;
constexpr std::size_t settings_rows_tab_offset = 0x22Cu;
constexpr std::size_t settings_sections_count_offset = 0x21Cu;
constexpr std::size_t settings_sections_array_offset = 0x220u;
constexpr std::size_t settings_section_room_offset = 0x0u;
constexpr std::size_t settings_section_count_offset = 0x4u;
constexpr std::size_t settings_section_rows_offset = 0x8u;
constexpr std::size_t settings_section_hash_offset = 0x10u;
constexpr std::size_t settings_section_size = 0x20u;

// The phone's home object is fed by the title's own script, so the core
// watches the VM's binding commands and writes the script heap only inside
// the grid fill window. Handler bytes are checked before any hook is
// installed; the implementations they call are checked before any write.
constexpr SymbolSpec phone_symbols[] = {
    {"phone.register_object", 0x44CCEE0u,
     "56 48 83 EC 30 83 79 10 00 48 89 CE 0F 88 89 00 00 00"},
    {"phone.unregister_object", 0x44CE460u,
     "56 48 83 EC 30 83 79 10 00 48 89 CE 78 7F"},
    {"phone.notify_field", 0x44CC9A0u,
     "56 57 48 83 EC 28 83 79 10 00 48 89 CE 78 28"},
    {"phone.notify_cleared", 0x44CC860u,
     "56 57 48 83 EC 28 83 79 10 00 48 89 CE 78 28"},
    {"phone.create_text", 0x37589B0u,
     "56 57 53 48 83 EC 30 83 79 10 00 48 89 CE 78 44"},
    {"phone.new", 0x7CD470u,
     "56 57 53 48 83 EC 30 48 8D 5C 24 28 48 89 CE 48 89 D7"},
    {"phone.array_store", 0x3DFDBB0u,
     "4C 8B 49 20 48 89 C8 45 8B 51 6C 41 F6 C2 1C 74 50"},
    {"phone.new_array", 0xAEB590u,
     "56 48 83 EC 20 85 D2 89 CE 0F 44 D1 4C 89 C1 E8"},
    {"phone.field_impl", 0x1517F10u, "56 57 53 48 83 EC 30 48 89 CE E8"},
    {"phone.cleared_impl", 0x5A74BB0u,
     "56 48 83 EC 30 48 8D 54 24 20 48 C7 02 00 00 00 00 E8"},
    {"phone.appended_impl", 0x44D1310u,
     "56 57 53 48 83 EC 60 48 8D 54 24 20 48 C7 02 00 00 00 00 E8"},
    {"phone.removed_impl", 0x5E526E0u,
     "41 56 56 57 53 48 83 EC 68 89 D6 48 8D 54 24 28 48 C7 02 00 00 00 00"},
    {"phone.lock", hud_lock_rva, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {"phone.unlock", hud_unlock_rva,
     "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
};

constexpr SymbolSpec phone_contact_symbols[] = {
    {"phone.peek", 0x44CCBA0u,
     "56 57 48 83 EC 28 83 79 10 00 48 89 CE 78 35"},
    {"phone.peek_record", 0x4035F52u,
     "48 8B 48 18 8B 40 10 48 8D 04 40 48 8B 54 C1 10 48 89 57 10 "
     "C5 F8 10 04 C1 C5 F8 11 07"},
    {"phone.binding_table", 0x1A1B1D8u,
     "8B 05 6A 97 40 08 4C 8B 35 6B 97 40 08"},
    {"phone.resolve_binding", 0x1540FD0u,
     "56 48 83 EC 30 85 C9 0F 84 8D 00 00 00 89 CE"},
    {"phone.reference_barrier", 0x3DFDC18u,
     "48 8B 15 59 05 DD 06 4C 8D 8A FF FF 1F 00 4C 39 C2 0F 96 C2 "
     "4D 39 C1 41 0F 93 C0 41 20 D0 41 80 F8 01 75 67 48 8D 44 C8 28 "
     "48 2B 05 A0 05 DD 06 0F 92 C1 48 3D 00 00 00 01 0F 93 C2 08 CA "
     "75 4B 48 8B 0D 99 05 DD 06 48 C1 E8 09 C6 04 01 01"},
};

constexpr uint32_t phone_binding_table_rva = 0x9E24948u;
constexpr uint32_t phone_resolve_binding_rva = 0x1540FD0u;
constexpr uint32_t phone_young_base_rva = 0xABCE178u;
constexpr uint32_t phone_old_base_rva = 0xABCE1E8u;
constexpr uint32_t phone_cards_rva = 0xABCE1F8u;
constexpr uint32_t phone_contacts_name = 0xC863AC9Eu;
constexpr uint32_t phone_contacts_class = 0x3EE8D224u;
constexpr uint32_t phone_contact_row_class = 0xAD18E33Au;
constexpr uint32_t phone_contacts_all_screen = 0xF462DF36u;
constexpr uint32_t phone_standard_row = 0x8C36CF96u;

constexpr uint32_t phone_item_source_request_rva = 0x023039C0u;
constexpr uint32_t phone_item_source_bind_rva = 0x0230E230u;
constexpr uint32_t phone_item_source_reset_rva = 0x0230E4C0u;
constexpr uint32_t phone_item_source_vtable0_rva = 0x06625680u;
constexpr uint32_t phone_item_source_vtable1_rva = 0x066256B0u;
constexpr uint32_t phone_item_source_vtable2_rva = 0x066256E0u;

constexpr SymbolSpec phone_item_source_symbols[] = {
    {"phone.item_source_request", phone_item_source_request_rva,
     "56 57 55 53 48 81 EC F8 00 00 00 83 B9 38 01 00 00 00"},
    {"phone.item_source_bind", phone_item_source_bind_rva,
     "41 57 41 56 41 54 56 57 55 53 48 81 EC 10 01 00 00"},
    {"phone.item_source_reset", phone_item_source_reset_rva,
     "41 57 41 56 56 57 55 53 48 83 EC 28 8B A9 20 01 00 00"},
};

constexpr DataPointerCheck phone_item_source_data_checks[] = {
    {phone_item_source_vtable0_rva, 0x00u, 0x02301960u},
    {phone_item_source_vtable1_rva, 0x20u, phone_item_source_request_rva},
    {phone_item_source_vtable2_rva, 0x28u, 0x01CF33B0u},
};

constexpr uint32_t phone_event_peek_rva = 0x44D1130u;
constexpr SymbolSpec phone_event_symbols[] = {
    {"phone.event_read", phone_event_peek_rva, "56 57 48 83 EC 28 48 85 D2 74 1D"},
    {"phone.event_read.locked_call", 0x44CCBC7u, "E8 64 45 00 00"},
    {"phone.event_read.queue_call", 0x44D1153u, "E9 38 4D B6 FF"},
    {"phone.event_read.payload", 0x4035F5Du, "48 8B 54 C1 10 48 89 57 10 C5 F8 10 04 C1 C5 F8 11 07"},
    {"phone.event_focus.tag", 0x233A72Eu, "81 FD E7 50 47 98"},
    {"phone.event_focus.hash", 0x233A78Cu, "8B 56 44 4C 89 F9 E8 89 49 E9 FE"},
    {"phone.event_accept.tag", 0x232593Du, "BA 8C 98 41 B8 4C 89 F1 E8 26 0C 87 FF"},
};
constexpr uint32_t phone_class_home = 0x910D6A0Fu;
constexpr uint32_t phone_name_home = 0x5AF9E133u;
// UiCallScreen (000175_7ba9590e4eceb520.#mt): registered under case-sensitive
// JOAAT 0xDD4396C6, descriptor 0x31DD38 (class hash 0x15D17818, type 2712).
// Field offsets are from VM field base (native object pointer + 8).
constexpr uint32_t phone_call_screen_name = 0xDD4396C6u;
constexpr uint32_t phone_call_screen_class = 0x15D17818u;
constexpr uint64_t phone_call_field_caller_name = 0x30u; // _callerNameLabel (0xB2A51B8C)
constexpr uint64_t phone_call_field_status = 0x38u;      // _callStatusLabel (0x0D958DF4)
constexpr uint64_t phone_call_field_icon = 0x40u;        // _callIconTiledTextureId (0x0874F7D3)
constexpr uint64_t phone_call_field_background = 0x48u;  // _backgroundTiledTextureId (0x6BDC8A65)
constexpr uint64_t phone_call_field_is_on_call = 0x50u;  // _isOnCall (0x9225F6BC)
constexpr uint64_t phone_field_wallpaper = 0x50u;
constexpr uint64_t phone_field_grid = 0x28u;
constexpr uint32_t phone_class_wrapper = 0x3300F2B0u;
constexpr uint32_t phone_class_grid_item = 0x5E564F80u;
// The script picks the card text by notification count: "No Notifications",
// "1 Notification" or "~1~ Notifications". Any of them ends the fill.
constexpr uint32_t phone_text_card_counts[] = {0xCC808DDDu, 0xB779D600u, 0xA7853678u};
constexpr uint64_t phone_field_enable_inputs = 0x40u;
constexpr uint64_t phone_field_focused_label = 0x44u;
constexpr uint64_t phone_field_narration_label = 0x48u;
constexpr uint64_t phone_field_show_app_name = 0x90u;
// 0 for a focused app the game locks (gamemodes' focus handler), 1 otherwise.
constexpr uint64_t phone_field_app_enabled = 0x98u;
// What that handler writes for a locked app: the lock line ("<lock> not
// available") and a second label.
constexpr uint32_t phone_locked_label = 0x29A913F4u;
constexpr uint32_t phone_locked_narration = 0xFF4552BEu;
constexpr uint32_t phone_event_channel = 0xC44A10D7u;
constexpr uint32_t phone_event_focus = 0x984750E7u;
constexpr uint32_t phone_event_focus_lost = 0xDA4D50F6u;
constexpr uint32_t phone_event_select = 0xB841988Cu;
constexpr uint32_t phone_event_launch = 0xE15DE0A1u;
constexpr uint32_t phone_event_exit = 0xDE4D21CBu;

// Map styles. Adding a blip names a style, which the title finds in its
// sorted table of 0x28-byte entries with the search below (the record at +8,
// or null). Applying a style applies its parent first, then hands each of its
// components to the blip, which keeps the component's address. The map, the
// radar and the map's hover draw a blip only when the style set test finds
// one of the blip's styles in the set the map's filter chose.
constexpr SymbolSpec map_symbols[] = {
    {"map.style_search", 0x13CAC80u,
     "56 66 85 D2 74 4D 0F B7 D2 48 89 C8 49 89 D1 4D 89 CA 49 D1 EA 4F 8D 1C 92 4C 89 D6 "
     "48 F7 D6 4E 8D 5C D8 28 4C 01 CE 45 39 43 D8 49 0F 43 F2 49 0F 42 C3"},
    {"map.style_search_end", 0x13CACB3u,
     "49 89 F1 48 85 F6 7F D4 48 8D 14 92 48 8D 0C D1 48 39 C8 74 0B 44 39 00 75 06 48 83 "
     "C0 08 EB 02 31 C0 5E C3"},
    // adding a blip searches the table at [0x999AA00] for its style
    {"map.blip_add_style", 0x2A575E8u,
     "0F B7 15 19 34 F4 06 48 8B 0D 0A 34 F4 06 41 89 F0 E8 82 36 97 FE"},
    // applying a style reads its parent, then its component count and array
    {"map.style_apply_parent", 0x13CAB8Eu, "4C 89 C3 45 8B 00"},
    {"map.style_apply_components", 0x13CABA2u,
     "44 8B 63 0C 4D 85 E4 0F 84 B1 00 00 00 4C 8B 6B 10"},
    {"map.style_group", 0x2A56E5Du, "83 7B 04 00"},
    // the sprite component's factory (0x1FBDA90), from its allocation after the
    // `sub rsp`: 16 bytes, vtable 0x63161F0, the key at +8
    {"map.sprite_factory", 0x1FBDA94u,
     "B9 10 00 00 00 BA 08 00 00 00 E8 BD E6 DD 02 48 85 C0 74 0E 48 8D 0D 41 87 35 04 48 89 "
     "08 83 60 08 00"},
    {"map.sprite_apply", 0x13016D0u, "8B 49 08 E9 08 00 00 00"},
    // the colour component's factory (0x1FBDAC0), from its allocation after the
    // `sub rsp`: 24 bytes, vtable 0x63163C0, mask +8, colour +0x10, raw +0x14
    {"map.colour_factory", 0x1FBDAC4u,
     "B9 18 00 00 00 BA 08 00 00 00 E8 8D E6 DD 02 48 85 C0 74 16 31 C9 48 8D 15 DF 88 35 04 "
     "88 48 08 48 89 10 83 60 10 00 88 48 14"},
    {"map.colour_apply", 0xC65968u, "FF 90 B8 00 00 00 44 8B 03 8A 57 08"},
    {"map.colour_raw", 0xC65AC6u, "80 79 14 01"},
    {"map.colour_value", 0xC65AF9u, "8B 47 10"},
    // mask bit 3 is the glyph's slot, bit 4 the plate's; the draw tints by them
    {"map.colour_glyph_slot", 0xC65A9Fu, "41 C0 EA 03"},
    {"map.colour_frame_slot", 0xC65AA3u, "41 C0 EB 04"},
    {"map.draw_glyph_tint", 0x6C513Bu, "8A 45 2C 8B 54 24 34 A8 08 75 10"},
    {"map.draw_frame_tint", 0x6C5146u, "8B 54 24 30 A8 10 75 08"},
    // the tint reads RGB in byte order, red in the low byte
    {"map.tint_byte_order", 0xEA847Bu, "C5 F9 6E CF C4 E3 71 20 C8 01 B8 10 08 00 00"},
    // the style set test hands each of the blip's styles and the set to the
    // set's lookup; the map, the radar and the hover call it
    {"map.style_test", 0x2A5D460u,
     "41 56 56 57 53 48 83 EC 28 85 C9 74 31 89 C8 4C 89 C6 48 89 D7 45 31 F6 48 8D 1C 85 "
     "FC FF FF FF 42 8B 14 37 48 89 F1 E8 B4 8E 77 FD"},
    {"map.set_lookup", 0x1D6340u,
     "56 83 79 04 00 74 6A 85 D2 74 6B 44 8B 09 45 85 C9 74 54 48 8B 41 08 41 FF C9 45 89 "
     "C8 41 21 D0 46 8B 14 80 45 85 D2 41 0F 95 C3 41 39 D2 41 0F 95 C2 45 20 DA 41 80 FA "
     "01 75 25 45 89 C9"},
    {"map.set_lookup_end", 0x1D637Eu,
     "4C 8D 50 04 4F 8D 04 82 49 29 C0 49 C1 E8 02 45 21 C8 42 8B 34 80 85 F6 41 0F 95 C3 "
     "74 04 39 D6 75 E2 B0 01 45 84 DB 75 02 31 C0 38 41 10 0F 95 C0 EB 07 8A 41 10 EB 02 "
     "31 C0 5E C3"},
    {"map.style_test_map", 0x2A5D766u, "8B 4E 44 48 8B 56 48 E8 EE FC FF FF"},
    {"map.style_test_radar", 0x535CC03u,
     "8B 41 44 4C 8B 49 48 48 89 CE 48 89 D7 89 C1 4C 89 CA E8 46 08 70 FD"},
    {"map.style_test_hover", 0x2A72C70u, "E9 EB A7 FE FF"},
    {"map.style_test_hover_call", 0x2A72CF7u,
     "48 8B 47 48 8B 4F 44 89 D3 4D 89 C8 48 89 C2 E8 55 A7 FE FF"},
};

constexpr uint32_t map_style_table_rva = 0x999AA00u;
constexpr uint32_t map_sprite_vtable_rva = 0x63161F0u;
constexpr uint32_t map_colour_vtable_rva = 0x63163C0u;
constexpr std::size_t map_style_entry_size = 0x28u;
constexpr uint32_t map_style_first = 0x4D53544Cu; // "MSTL"
constexpr auto map_style_slot_count = std::tuple_size_v<decltype(GameUiRuntime::map_records)>;
constexpr uint32_t map_safehouse_style = 0xFA79D23Fu; // BLIP_STYLE_SAFEHOUSE
constexpr uint8_t map_glyph_slot = 0x08u;
constexpr uint8_t map_frame_slot = 0x10u;
static_assert(sizeof(GameUiMapStyle::Record) == map_style_entry_size - 8u,
              "a style record is a table entry after its key");

// Custom map blip sprites, list head lookup, and blip icon sizing (1.0.2.1).
constexpr SymbolSpec map_sprite_symbols[] = {
    {"map_sprite.lookup_prologue", 0x1CC3750u, "56 0F B7 15 78 72 CD 07"},
    {"map_sprite.lookup_body_a", 0x1CC3758u,
     "48 85 D2 74 51 4C 8B 05 64 72 CD 07 49 89 D1 4C 89 C0 4D 89 CA 49 D1 EA 4D 89 D3 4C 89 "
     "D6 49 C1 E3 04 48 F7 D6 4E 8D 5C 18 10 4C 01 CE"},
    {"map_sprite.lookup_body_b", 0x1CC3785u,
     "41 39 4B F0 49 0F 43 F2 49 0F 42 C3 49 89 F1 48 85 F6 7F D1 C1 E2 04 49 01 D0 4C 39 C0 "
     "74 0A 39 08 75 06 48 8B 40 08 EB 02 31 C0 5E C3"},
    {"map_sprite.ctor_vtable", 0x10BCA33u, "48 8D 0D 46 1B 25 05"},
    {"map_sprite.dtor_size", 0x0EE35BCu, "BA 70 00 00 00"},
    {"map_sprite.set_record", 0x13017B8u, "89 51 40 89 D1 E8 8E 1F 9C 00 48 89 46 20"},
    {"map_sprite.read_size", 0x1301823u, "C5 FA 10 40 20 C5 FA 5F 40 24"},
    {"map_sprite.post_tex", 0x1517C68u, "44 8B 46 40 48 8B 56 08"},
    {"map_sprite.draw_plate_a", 0x06233B8u, "44 8B 7B 54 44 89 F9 E8 8C 03 6A 01"},
    {"map_sprite.draw_second", 0x2A5E200u, "45 8B 67 5C 4C 89 C3 45 85 E4"},
    {"map_sprite.draw_plate_b", 0x2A5E261u, "41 8B 6E 54 89 E9 E8 E4 54 26 FF"},
    {"map_sprite.part_size_alt", 0x2A4A700u, "C5 F8 28 46 30"},
    {"map_sprite.part_size_norm", 0x2A4A749u, "C4 E3 79 4A 76 20 10"},
    {"map_sprite.part_place", 0x2A4A95Fu, "C5 FA 16 DE 48 8D 4C 24 38 48 89 F2 C5 F8 28 D6"},
    {"map_sprite.part_offset", 0x1517C9Bu, "C4 E2 79 A8 4E 10"},
    {"map_sprite.tint_role_a", 0x053082Au, "C1 E7 05 44 0F AB C7"},
    {"map_sprite.tint_role_b", 0x053087Bu, "41 88 7E 24"},
};

constexpr SymbolSpec map_list_sprite_symbols[] = {
    {"map_sprite.list_lookup_call", 0x5A05D8Du, "E8 BE D9 2B FC"},
    {"map_sprite.list_key", 0x5A05D60u, "8B 4A 38"},
    {"map_sprite.list_size", 0x5CDF574u, "C5 FB 10 41 20"},
};

constexpr SymbolSpec map_sizing_symbols[] = {
    {"map_sizing.set_call", 0x13016FCu, "E8 9F 00 00 00"},
    {"map_sizing.blip_style", 0x2A5850Cu, "44 89 81 88 00 00 00"},
    {"map_sizing.blip_handle", 0x2A58495u, "89 8E 40 01 00 00"},
    {"map_sizing.icon_ptr", 0x0420340u, "48 8D 81 C0 00 00 00 C3"},
    {"map_sizing.set_caller", 0x13016EFu, "E8 4C EC 11 FF 48 89 C1 89 DA 48 89 C6"},
    {"map_sizing.setter_entry", 0x13017A0u, "56 57 53 48 83 EC 30"},
    {"map_sizing.scale_clear", 0x13017B3u, "C5 F8 13 41 28"},
    {"map_sizing.scale_store", 0x1301836u, "C5 F0 59 C0 C5 F8 5D C2 C5 F8 13 46 28"},
    {"map_sizing.radar_scale", 0x052FFBEu, "C5 FA 10 86 E8 00 00 00"},
    {"map_sizing.map_scale", 0x2A5DEBEu, "C5 FA 10 86 E8 00 00 00"},
    {"map_sizing.alt_scale", 0x2A525A0u, "C5 FA 10 93 EC 00 00 00"},
};

constexpr uint32_t map_sprite_table_rva = 0x999A9C8u;
constexpr uint32_t map_list_sprite_return_rva = 0x5A05D8Du + 5u;
constexpr uint32_t map_sizing_return_rva = 0x13016FCu + 5u;
constexpr std::size_t map_sprite_entry_size = 0x10u;
constexpr uint32_t map_sprite_first = 0x4D535052u; // "MSPR"
constexpr auto map_sprite_slot_count =
    std::tuple_size_v<decltype(GameUiRuntime::map_sprite_active)>;
constexpr auto map_sprite_pool_count =
    std::tuple_size_v<decltype(GameUiRuntime::map_sprites_made)>;
constexpr uint32_t map_sprite_second_first =
    map_sprite_first + static_cast<uint32_t>(map_sprite_slot_count);
static_assert(map_sprite_second_first + map_sprite_pool_count <= map_style_first,
              "custom sprite keys must stay disjoint from custom style keys");
constexpr std::size_t map_sprite_dict_offset = 0x08u;
constexpr std::size_t map_sprite_tex_offset = 0x40u;
constexpr std::size_t map_sprite_plate_offset = 0x54u;
constexpr std::size_t map_sprite_second_offset = 0x5Cu;
constexpr std::size_t map_blip_style_offset = 0x88u;
constexpr std::size_t map_blip_icon_offset = 0xC0u;
constexpr std::size_t map_blip_sprite_record_offset = 0x20u;
constexpr std::size_t map_blip_scale_offset = 0xE8u;
constexpr std::size_t map_sprite_symbol_count = std::size(map_sprite_symbols);
constexpr std::size_t map_list_sprite_symbol_count = std::size(map_list_sprite_symbols);
constexpr std::size_t map_sizing_symbol_count = std::size(map_sizing_symbols);
static_assert(map_sprite_symbol_count == 17u,
              "the map sprite table covers lookup, record ctor/dtor, setter, post and draws");
static_assert(map_list_sprite_symbol_count == 3u,
              "the map list sprite table covers list lookup call, key and size");
static_assert(map_sizing_symbol_count == 11u,
              "the map sizing table covers setter call, blip offsets and scale stores/reads");

constexpr uint32_t hud_lock_object_rva = 0xAAD44E0u; // the scripts' UI command lock
constexpr std::size_t hud_symbol_count = std::size(hud_symbols);
constexpr std::size_t prompt_symbol_count = std::size(prompt_symbols);
constexpr std::size_t picture_symbol_count = std::size(picture_symbols);
constexpr std::size_t override_symbol_count = std::size(override_symbols);
constexpr std::size_t archive_symbol_count = std::size(archive_symbols);
constexpr std::size_t archive_data_check_count = std::size(archive_data_checks);
constexpr std::size_t texture_set_symbol_count = std::size(texture_set_symbols);
constexpr std::size_t texture_set_data_check_count = std::size(texture_set_data_checks);
constexpr std::size_t page_symbol_count = std::size(page_symbols);
constexpr std::size_t radio_symbol_count = std::size(radio_symbols);
constexpr std::size_t radio_registry_symbol_count = std::size(radio_registry_symbols);
constexpr std::size_t pause_symbol_count = std::size(pause_symbols);
// parse/copy/insert, attach, send and route are required; is_panel is checked
// separately so a mismatch falls back to the container-vtable whitelist.
constexpr std::size_t pause_core_symbol_count = pause_symbol_count - 1u;
constexpr std::size_t settings_symbol_count = std::size(settings_symbols);
constexpr std::size_t phone_symbol_count = std::size(phone_symbols);
constexpr std::size_t map_symbol_count = std::size(map_symbols);
constexpr std::size_t pause_data_check_count = std::size(pause_data_checks);
constexpr std::size_t settings_data_check_count = std::size(settings_data_checks);
static_assert(hud_symbol_count == 15u, "the HUD table must cover manager, post, allocator, "
                                      "string setter, lock, unlock and nine constructors");
static_assert(prompt_symbol_count == 2u, "the prompt table covers lookup and plain-text setter");
static_assert(picture_symbol_count == 8u, "the picture table covers create, dictionary, register, "
                                          "exists, slot holders/remove and texture release");
static_assert(override_symbol_count == 5u, "the override table covers store lookup, its wrap call, "
                                           "the wrapper, ready test and natural size");
static_assert(page_symbol_count == 6u, "the page table covers text lookup, alert manager, push, "
                                       "remove, update and button events");
static_assert(radio_symbol_count == 2u, "the radio table covers the parser and its reader");
static_assert(radio_registry_symbol_count == 5u,
              "the radio registry table covers the station allocator, constructor, initializer, lock and unlock");
static_assert(pause_symbol_count == 7u, "the pause table covers parse/copy/insert, attach, send, "
                                        "route and the panel test");
static_assert(settings_symbol_count == 7u, "the Settings table covers count, maker, growth, "
                                           "section find, value change and the two row slots");
static_assert(phone_symbol_count == 14u,
              "the phone table covers the binding handlers, grid writer, notifies and lock");
static_assert(map_symbol_count == 24u,
              "the map table covers the style search and its caller, the style apply, the "
              "sprite and colour components and their draw, and the style set test");

constexpr uint32_t notice_max_seconds = 60u;
constexpr std::size_t text_max = 255u;

#ifdef _WIN32
constexpr bool picture_decoding_available = true;
#else
constexpr bool picture_decoding_available = false; // WIC is Windows-only
#endif

// HUD record header (all types).
constexpr std::size_t rec_category = 0x34u;
constexpr std::size_t rec_buttons = 0x38u;
constexpr std::size_t rec_sound_a = 0x3Cu;
constexpr std::size_t rec_sound_b = 0x40u;
constexpr std::size_t rec_type = 0x48u;
constexpr std::size_t rec_seconds = 0x4Cu;

// Per-type field offsets (the handbook's section 7, confirmed against the
// code constructors and the script fillers in this image).
constexpr std::size_t type0_picture_a = 0x60u;
constexpr std::size_t type0_picture_b = 0x98u;
constexpr std::size_t type0_title = 0xD0u;
constexpr std::size_t type1_line_below = 0x58u;
constexpr std::size_t type1_title = 0x60u;
constexpr std::size_t type2_text = 0x60u;
constexpr std::size_t type7_title = 0x60u;
constexpr std::size_t type7_line = 0x70u;
constexpr std::size_t type8_title = 0x58u;
constexpr std::size_t type8_body = 0x60u;
constexpr std::size_t type12_picture = 0x58u;
constexpr std::size_t type12_title = 0x98u;
constexpr std::size_t type12_line = 0xA8u;

template <typename T>
void put(uint8_t* record, std::size_t offset, T value) noexcept
{
    std::memcpy(record + offset, &value, sizeof(value));
}

struct MatchContext {
    const uint8_t* address = nullptr;
    const char* pattern = nullptr;
    bool equal = false;
};

bool is_hex_digit(char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c) noexcept
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return c - 'A' + 10;
}

void match_thunk(void* user)
{
    auto& ctx = *static_cast<MatchContext*>(user);
    const char* p = ctx.pattern;
    std::size_t i = 0;
    while (*p) {
        while (*p == ' ')
            ++p;
        if (!*p)
            break;
        if (p[0] == '?' && p[1] == '?') {
            ++i;
            p += 2;
        } else if (is_hex_digit(p[0]) && p[1] && is_hex_digit(p[1])) {
            const auto expected =
                static_cast<uint8_t>((hex_value(p[0]) << 4) | hex_value(p[1]));
            if (ctx.address[i] != expected)
                return;
            ++i;
            p += 2;
        } else {
            return;
        }
    }
    ctx.equal = true;
}

// Pattern length in bytes, or 0 when the pattern is malformed.
std::size_t pattern_length(const char* pattern) noexcept
{
    std::size_t count = 0;
    const char* p = pattern;
    while (*p) {
        while (*p == ' ')
            ++p;
        if (!*p)
            break;
        if (p[0] == '?' && p[1] == '?')
            p += 2;
        else if (is_hex_digit(p[0]) && p[1] && is_hex_digit(p[1]))
            p += 2;
        else
            return 0u;
        ++count;
    }
    return count;
}

bool pattern_matches(const void* address, const char* pattern) noexcept
{
    if (!address || !pattern)
        return false;
    MatchContext ctx{static_cast<const uint8_t*>(address), pattern, false};
    const auto report = invoke_guarded(match_thunk, &ctx);
    return !report.faulted && ctx.equal;
}

struct TextProbe {
    const char* source = nullptr;
    std::array<char, text_max + 1u> bytes{};
    std::size_t length = 0u;
    bool terminated = false;
};

void text_probe_thunk(void* user)
{
    auto& probe = *static_cast<TextProbe*>(user);
    for (std::size_t i = 0; i < probe.bytes.size(); ++i) {
        const char c = probe.source[i];
        if (c == '\0') {
            probe.length = i;
            probe.terminated = true;
            return;
        }
        probe.bytes[i] = c;
    }
}

// Reads NUL-terminated UTF-8 of at most text_max bytes without allocating.
// False for a fault, a missing NUL, an embedded control character, or text
// that is too long. A null pointer or empty string is a valid empty result.
bool probe_text(const char* source, TextProbe& probe) noexcept
{
    probe = {};
    if (!source) {
        probe.terminated = true;
        return true;
    }
    probe.source = source;
    if (invoke_guarded(text_probe_thunk, &probe).faulted || !probe.terminated)
        return false;
    for (std::size_t i = 0; i < probe.length; ++i) {
        const auto c = static_cast<unsigned char>(probe.bytes[i]);
        if (c < 0x20u || c == 0x7Fu)
            return false;
    }
    return true;
}

bool read_text(const char* source, std::string& out) noexcept
{
    out.clear();
    TextProbe probe{};
    if (!probe_text(source, probe))
        return false;
    if (probe.length == 0u)
        return true;
    try {
        out.assign(probe.bytes.data(), probe.length);
    } catch (...) {
        return false;
    }
    return true;
}

struct PathProbe {
    const char* source = nullptr;
    std::array<char, 1024> bytes{};
    std::size_t length = 0u;
    bool terminated = false;
};

void path_probe_thunk(void* user)
{
    auto& probe = *static_cast<PathProbe*>(user);
    for (std::size_t i = 0; i < probe.bytes.size(); ++i) {
        const char c = probe.source[i];
        if (c == '\0') {
            probe.length = i;
            probe.terminated = true;
            return;
        }
        probe.bytes[i] = c;
    }
}

bool read_path_text(const char* source, std::string& out) noexcept
{
    out.clear();
    if (!source)
        return false;
    PathProbe probe{};
    probe.source = source;
    if (invoke_guarded(path_probe_thunk, &probe).faulted || !probe.terminated)
        return false;
    for (std::size_t i = 0; i < probe.length; ++i) {
        const auto c = static_cast<unsigned char>(probe.bytes[i]);
        if (c < 0x20u || c == 0x7Fu)
            return false;
    }
    try {
        out.assign(probe.bytes.data(), probe.length);
    } catch (...) {
        return false;
    }
    return true;
}

// A picture path must be a regular PNG/JPEG/BMP/GIF file inside the scripts
// folder or inside `<packages_dir>/<package id>/assets/`, 1 byte..8 MiB.
// Symlinks are resolved before the containment check, so a link pointing
// outside either root is refused.
bool valid_picture_path(
    const GameUiRuntime& runtime,
    const char* path,
    std::string& canonical_out) noexcept
{
    if (runtime.scripts_dir.empty() && runtime.packages_dir.empty())
        return false;
    std::string text;
    if (!read_path_text(path, text) || text.empty())
        return false;

    const auto dot = text.find_last_of('.');
    if (dot == std::string::npos)
        return false;
    std::string extension = text.substr(dot + 1u);
    for (char& c : extension)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (extension != "png" && extension != "jpg" && extension != "jpeg" &&
        extension != "bmp" && extension != "gif")
        return false;

    try {
        const auto to_path = [](std::string_view text) {
            return std::filesystem::path(
                std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
        };
        std::filesystem::path candidate;
        bool accepted = false;

        // Flat behavior first: relative or scripts-root-absolute paths,
        // resolved and contained exactly as before packages existed.
        if (!runtime.scripts_dir.empty()) {
            const std::filesystem::path base =
                std::filesystem::weakly_canonical(to_path(runtime.scripts_dir));
            std::filesystem::path script_candidate = to_path(text);
            if (script_candidate.is_relative())
                script_candidate = base / script_candidate;
            script_candidate = std::filesystem::weakly_canonical(script_candidate);

            std::error_code ec;
            const auto rel = std::filesystem::relative(script_candidate, base, ec);
            if (!ec && !rel.empty()) {
                bool escaped = false;
                for (const auto& part : rel) {
                    if (part == "..") {
                        escaped = true;
                        break;
                    }
                }
                if (!escaped && std::filesystem::is_regular_file(script_candidate, ec) &&
                    !ec) {
                    candidate = std::move(script_candidate);
                    accepted = true;
                }
            }
        }
        // Package assets: absolute `@/assets/...` paths resolve here.
        if (!accepted && !runtime.packages_dir.empty()) {
            accepted = resolve_contained_package_asset_path(
                to_path(runtime.packages_dir), text, candidate);
        }
        if (!accepted || candidate.empty())
            return false;

        std::error_code ec;
        const auto size = std::filesystem::file_size(candidate, ec);
        if (ec || size == 0u || size > 8u * 1024u * 1024u)
            return false;
        const auto utf8 = candidate.u8string();
        canonical_out.assign(utf8.begin(), utf8.end());
        return true;
    } catch (...) {
        return false;
    }
}



// The title's dictionary key is the low 64-bit half of MurmurHash3 x64-128
// (seed 0, lowercased name with '\\' -> '/'). The known title keys
// (loading_screen_01, app_icon_settings, ...) equal this half exactly.
uint64_t picture_key_for_name(std::string_view name) noexcept
{
    constexpr uint64_t c1 = 0x87C37B91114253D5ull;
    constexpr uint64_t c2 = 0x4CF5AD432745937Full;
    const auto rotl = [](uint64_t x, unsigned r) { return (x << r) | (x >> (64u - r)); };
    const auto fmix = [](uint64_t k) {
        k ^= k >> 33u;
        k *= 0xFF51AFD7ED558CCDull;
        k ^= k >> 33u;
        k *= 0xC4CEB9FE1A85EC53ull;
        k ^= k >> 33u;
        return k;
    };
    const auto byte_at = [name](std::size_t i) -> uint8_t {
        char c = name[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        else if (c == '\\')
            c = '/';
        return static_cast<uint8_t>(c);
    };

    uint64_t h1 = 0u;
    uint64_t h2 = 0u;
    const std::size_t length = name.size();
    const std::size_t blocks = length / 16u;
    for (std::size_t i = 0; i < blocks; ++i) {
        uint64_t k1 = 0u;
        uint64_t k2 = 0u;
        for (std::size_t b = 0; b < 8u; ++b) {
            k1 |= static_cast<uint64_t>(byte_at(i * 16u + b)) << (b * 8u);
            k2 |= static_cast<uint64_t>(byte_at(i * 16u + 8u + b)) << (b * 8u);
        }
        k1 *= c1;
        k1 = rotl(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
        h1 = rotl(h1, 27u);
        h1 += h2;
        h1 = h1 * 5u + 0x52DCE729u;
        k2 *= c2;
        k2 = rotl(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
        h2 = rotl(h2, 31u);
        h2 += h1;
        h2 = h2 * 5u + 0x38495AB5u;
    }

    const std::size_t tail = length - blocks * 16u;
    uint64_t k1 = 0u;
    uint64_t k2 = 0u;
    for (std::size_t i = tail; i > 8u; --i)
        k2 ^= static_cast<uint64_t>(byte_at(blocks * 16u + i - 1u)) << ((i - 9u) * 8u);
    if (tail > 8u) {
        k2 *= c2;
        k2 = rotl(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
    }
    const std::size_t low = tail < 8u ? tail : 8u;
    for (std::size_t i = low; i > 0u; --i)
        k1 ^= static_cast<uint64_t>(byte_at(blocks * 16u + i - 1u)) << ((i - 1u) * 8u);
    if (low > 0u) {
        k1 *= c1;
        k1 = rotl(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
    }

    h1 ^= static_cast<uint64_t>(length);
    h2 ^= static_cast<uint64_t>(length);
    h1 += h2;
    h2 += h1;
    h1 = fmix(h1);
    h2 = fmix(h2);
    h1 += h2;
    h2 += h1;
    return h1;
}

#ifdef _WIN32
bool decode_picture_file(
    const std::string& utf8_path,
    std::vector<uint8_t>& rgba,
    uint32_t& width,
    uint32_t& height) noexcept
{
    rgba.clear();
    width = 0u;
    height = 0u;

    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    struct ComGuard {
        IWICFormatConverter*& converter;
        IWICBitmapFrameDecode*& frame;
        IWICBitmapDecoder*& decoder;
        IWICImagingFactory*& factory;
        ~ComGuard() noexcept
        {
            if (converter)
                converter->Release();
            if (frame)
                frame->Release();
            if (decoder)
                decoder->Release();
            if (factory)
                factory->Release();
        }
    } guard{converter, frame, decoder, factory};

    try {
        static std::once_flag com_once;
        std::call_once(com_once, []() { (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED); });
        const std::filesystem::path native(
            std::u8string(reinterpret_cast<const char8_t*>(utf8_path.data()), utf8_path.size()));
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory))) ||
            !factory)
            return false;
        if (FAILED(factory->CreateDecoderFromFilename(native.c_str(), nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, &decoder)) ||
            !decoder)
            return false;
        if (FAILED(decoder->GetFrame(0u, &frame)) || !frame)
            return false;
        if (FAILED(factory->CreateFormatConverter(&converter)) || !converter)
            return false;
        if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom)))
            return false;
        UINT w = 0u;
        UINT h = 0u;
        if (FAILED(converter->GetSize(&w, &h)) || w == 0u || h == 0u || w > 2048u ||
            h > 2048u)
            return false;
        const UINT stride = w * 4u;
        const UINT size = stride * h;
        rgba.resize(size);
        if (FAILED(converter->CopyPixels(nullptr, stride, size, rgba.data())))
            return false;
        width = w;
        height = h;
        return true;
    } catch (...) {
        return false;
    }
}
#else
bool decode_picture_file(
    const std::string&,
    std::vector<uint8_t>& rgba,
    uint32_t& width,
    uint32_t& height) noexcept
{
    rgba.clear();
    width = 0u;
    height = 0u;
    return false;
}
#endif



// ---------------------------------------------------------------------------
// Text hook: our hashes resolve through a synthetic text entry whose +8
// method writes the string to record +0x18. The hot lookup path reads an
// atomic hash table without a lock; insertion is serialized.
// ---------------------------------------------------------------------------

struct TextEntry {
    const void* const* vtable;
    std::atomic<const char*> text;
};
static_assert(sizeof(TextEntry) == 2u * sizeof(void*),
              "TextEntry must stay pointer-pair sized for the game's text lookup");
static_assert(std::atomic<const char*>::is_always_lock_free,
              "TextEntry::text must be lock-free");

bool VISE_CALL text_entry_get(void* self, int, void* record) noexcept
{
    const auto* entry = static_cast<TextEntry*>(self);
    if (!entry || !record)
        return false;
    const char* const text = entry->text.load(std::memory_order_acquire);
    if (!text)
        return false;
    std::memcpy(static_cast<uint8_t*>(record) + 0x18u, &text, sizeof(text));
    return true;
}

bool VISE_CALL text_entry_other(void*, int, void*) noexcept
{
    return false;
}

const void* const g_text_entry_vtable[6] = {
    reinterpret_cast<const void*>(&text_entry_other),
    reinterpret_cast<const void*>(&text_entry_get),
    reinterpret_cast<const void*>(&text_entry_other),
    reinterpret_cast<const void*>(&text_entry_other),
    reinterpret_cast<const void*>(&text_entry_other),
    reinterpret_cast<const void*>(&text_entry_other),
};

struct TextExistsCall {
    bool (*fn)(uint32_t) = nullptr;
    uint32_t hash = 0u;
    bool exists = false;
};

void text_exists_thunk(void* user)
{
    auto& call = *static_cast<TextExistsCall*>(user);
    call.exists = call.fn(call.hash);
}

enum class AcquireResult { ok, full, fault };

class TextHook {
public:
    static TextHook& instance() noexcept
    {
        static TextHook hook;
        return hook;
    }

    uint32_t add(std::string_view text) noexcept
    {
        if (text.empty() || text.size() > text_max)
            return 0u;
        for (const char c : text) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20u || byte == 0x7Fu)
                return 0u;
        }
        try {
            std::lock_guard<std::mutex> guard(mutex_);
            for (std::size_t i = 0; i < text_hook_max_entries; ++i) {
                const uint32_t hash = hashes_[i].load(std::memory_order_acquire);
                if (hash != 0u && slots_[i].text == text)
                    return hash;
            }
            for (std::size_t i = 0; i < text_hook_max_entries; ++i) {
                if (hashes_[i].load(std::memory_order_acquire) != 0u)
                    continue;
                slots_[i].text.assign(text.begin(), text.end());
                slots_[i].entry.vtable = g_text_entry_vtable;
                slots_[i].entry.text.store(slots_[i].text.c_str(), std::memory_order_release);
                const uint32_t hash = text_hash_first + static_cast<uint32_t>(i);
                hashes_[i].store(hash, std::memory_order_release);
                return hash;
            }
        } catch (...) {
        }
        return 0u;
    }

    // A label's slot is written once and keeps its words for the session: a
    // title thread may still read an entry it looked up, so a slot with no
    // reference left stops being served but is never given other words. A
    // slot whose hash the title has a text under when the slot is first used
    // is skipped for the session, so a label does not hide that text.
    // text must be non-empty and at most text_max bytes, without control
    // characters.
    AcquireResult acquire(
        std::string_view text,
        bool (*title_has)(uint32_t),
        uint32_t& hash_out) noexcept
    {
        try {
            std::lock_guard<std::mutex> guard(mutex_);
            for (std::size_t i = 0; i < label_max_entries; ++i) {
                LabelSlot& slot = labels_[i];
                if (slot.length != text.size() ||
                    std::memcmp(slot.text.data(), text.data(), text.size()) != 0)
                    continue;
                ++slot.refs;
                hash_out = label_hash_first + static_cast<uint32_t>(i);
                label_hashes_[i].store(hash_out, std::memory_order_release);
                return AcquireResult::ok;
            }
            for (std::size_t i = 0; i < label_max_entries; ++i) {
                LabelSlot& slot = labels_[i];
                if (slot.length != 0u || slot.title_owned)
                    continue;
                const uint32_t hash = label_hash_first + static_cast<uint32_t>(i);
                TextExistsCall call{title_has, hash};
                if (invoke_guarded(text_exists_thunk, &call).faulted)
                    return AcquireResult::fault;
                if (call.exists) {
                    slot.title_owned = true;
                    continue;
                }
                std::memcpy(slot.text.data(), text.data(), text.size());
                slot.text[text.size()] = '\0';
                slot.length = text.size();
                slot.refs = 1u;
                slot.entry.vtable = g_text_entry_vtable;
                slot.entry.text.store(slot.text.data(), std::memory_order_release);
                label_hashes_[i].store(hash, std::memory_order_release);
                hash_out = hash;
                return AcquireResult::ok;
            }
        } catch (...) {
        }
        return AcquireResult::full;
    }

    bool release(uint32_t hash) noexcept
    {
        if (hash < label_hash_first || hash >= label_hash_first + label_max_entries)
            return false;
        const std::size_t index = hash - label_hash_first;
        try {
            std::lock_guard<std::mutex> guard(mutex_);
            if (label_hashes_[index].load(std::memory_order_acquire) != hash)
                return false;
            if (--labels_[index].refs == 0u)
                label_hashes_[index].store(0u, std::memory_order_release);
            return true;
        } catch (...) {
        }
        return false;
    }

    void* lookup(uint32_t hash) noexcept
    {
        if (hash == text_fixed_settings_hash) {
            for (std::size_t i = 0; i < fixed_max; ++i) {
                if (fixed_hashes_[i].load(std::memory_order_acquire) == hash)
                    return &fixed_slots_[i].entry;
            }
        }
        if (hash >= label_hash_first && hash < label_hash_first + label_max_entries) {
            const std::size_t index = hash - label_hash_first;
            if (label_hashes_[index].load(std::memory_order_acquire) != hash)
                return nullptr;
            return &labels_[index].entry;
        }
        if (hash < text_hash_first || hash >= text_hash_first + text_hook_max_entries)
            return nullptr;
        const std::size_t index = hash - text_hash_first;
        if (hashes_[index].load(std::memory_order_acquire) != hash)
            return nullptr;
        return &slots_[index].entry;
    }

    bool add_fixed(uint32_t hash, std::string_view text) noexcept
    {
        // Only the one fixed hash the bridge owns is served; title hashes are
        // never intercepted.
        if (hash != text_fixed_settings_hash || text.empty() || text.size() > text_max)
            return false;
        for (const char c : text) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20u || byte == 0x7Fu)
                return false;
        }
        try {
            std::lock_guard<std::mutex> guard(mutex_);
            for (std::size_t i = 0; i < fixed_max; ++i) {
                if (fixed_hashes_[i].load(std::memory_order_acquire) == hash) {
                    // Double-buffer fixed text updates so a concurrent reader never sees
                    // a partially overwritten string while the section is drawn.
                    const std::size_t next = fixed_slots_[i].active ^ 1u;
                    auto& buf = fixed_slots_[i].buffers[next];
                    std::memcpy(buf.data(), text.data(), text.size());
                    buf[text.size()] = '\0';
                    fixed_slots_[i].active = next;
                    fixed_slots_[i].entry.text.store(buf.data(), std::memory_order_release);
                    return true;
                }
            }
            for (std::size_t i = 0; i < fixed_max; ++i) {
                if (fixed_hashes_[i].load(std::memory_order_acquire) != 0u)
                    continue;
                fixed_slots_[i].active = 0u;
                auto& buf = fixed_slots_[i].buffers[0];
                std::memcpy(buf.data(), text.data(), text.size());
                buf[text.size()] = '\0';
                fixed_slots_[i].entry.vtable = g_text_entry_vtable;
                fixed_slots_[i].entry.text.store(buf.data(), std::memory_order_release);
                fixed_hashes_[i].store(hash, std::memory_order_release);
                return true;
            }
        } catch (...) {
        }
        return false;
    }

    bool is_ours(uint32_t hash) noexcept
    {
        return lookup(hash) != nullptr;
    }

    void reset(bool keep_labels = false) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (std::size_t i = 0; i < text_hook_max_entries; ++i) {
            hashes_[i].store(0u, std::memory_order_release);
            slots_[i].entry.text.store(nullptr, std::memory_order_release);
            slots_[i].entry.vtable = nullptr;
            slots_[i].text.clear();
        }
        for (std::size_t i = 0; i < fixed_max; ++i) {
            fixed_hashes_[i].store(0u, std::memory_order_release);
            fixed_slots_[i].entry.text.store(nullptr, std::memory_order_release);
            fixed_slots_[i].entry.vtable = nullptr;
            fixed_slots_[i].active = 0u;
            fixed_slots_[i].buffers[0].fill('\0');
            fixed_slots_[i].buffers[1].fill('\0');
        }
        for (std::size_t i = 0; i < label_max_entries; ++i) {
            label_hashes_[i].store(0u, std::memory_order_release);
            auto& slot = labels_[i];
            slot.refs = 0u;
            if (!keep_labels) {
                slot.entry.text.store(nullptr, std::memory_order_release);
                slot.entry.vtable = nullptr;
                slot.text.fill('\0');
                slot.length = 0u;
                slot.title_owned = false;
            }
        }
    }

private:
    static constexpr std::size_t fixed_max = 2u;
    struct Slot {
        std::string text;
        TextEntry entry{};
    };
    struct FixedSlot {
        std::array<std::array<char, text_max + 1u>, 2> buffers{};
        std::size_t active = 0u;
        TextEntry entry{};
    };
    struct LabelSlot {
        std::array<char, text_max + 1u> text{};
        std::size_t length = 0u;
        uint32_t refs = 0u;
        bool title_owned = false;
        TextEntry entry{};
    };
    std::array<std::atomic<uint32_t>, text_hook_max_entries> hashes_{};
    std::array<Slot, text_hook_max_entries> slots_{};
    std::array<std::atomic<uint32_t>, fixed_max> fixed_hashes_{};
    std::array<FixedSlot, fixed_max> fixed_slots_{};
    std::array<std::atomic<uint32_t>, label_max_entries> label_hashes_{};
    std::array<LabelSlot, label_max_entries> labels_{};
    std::mutex mutex_;
};

// Alert button presses for our handles. The detour records the last action
// and always forwards the event to the title.
constexpr std::size_t page_max_handles = 8u;

struct PageEntry {
    uint64_t handle = 0u;
    uint32_t heading = 0u;
    int32_t action = 0;
    uint64_t live = 0u;
    uint8_t priority = 0u;
    uint32_t background = 0u;
};

class PageEvents {
public:
    static PageEvents& instance() noexcept
    {
        static PageEvents events;
        return events;
    }

    bool add(uint64_t handle, uint32_t heading, uint8_t priority = 0u,
             uint32_t background = 0u) noexcept
    {
        if (handle == 0u)
            return false;
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto& entry : pages_) {
            if (entry.handle == handle) {
                if (entry.live != handle)
                    return false;
                entry = {handle, heading, 0, handle, priority, background};
                return true;
            }
        }
        for (auto& entry : pages_) {
            if (entry.handle == 0u) {
                entry = {handle, heading, 0, handle, priority, background};
                return true;
            }
        }
        return false;
    }

    bool remove(uint64_t handle) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto& entry : pages_) {
            if (entry.handle == handle) {
                entry = {};
                return true;
            }
        }
        return false;
    }

    void record(uint64_t handle, uint32_t action_hash) noexcept
    {
        int32_t slot = 0;
        if (action_hash == page_action_a)
            slot = 1;
        else if (action_hash == page_action_b)
            slot = 2;
        else if (action_hash == page_action_x)
            slot = 3;
        else if (action_hash == page_action_y)
            slot = 4;
        else if (action_hash == page_action_fifth)
            slot = 5;
        else
            return;
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto& entry : pages_) {
            if (entry.live == handle) {
                entry.action = slot;
                return;
            }
        }
    }

    int32_t take(uint64_t handle) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto& entry : pages_) {
            if (entry.handle == handle) {
                const int32_t action = entry.action;
                entry.action = 0;
                return action;
            }
        }
        return -1;
    }

    bool find(uint64_t handle, PageEntry& out) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (const auto& entry : pages_) {
            if (entry.handle == handle) {
                out = entry;
                return true;
            }
        }
        return false;
    }

    void update(uint64_t handle, uint32_t heading, uint64_t live) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto& entry : pages_) {
            if (entry.handle == handle) {
                entry.heading = heading;
                entry.live = live;
                return;
            }
        }
    }

    std::size_t snapshot(uint64_t* out, std::size_t max) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        std::size_t count = 0u;
        for (const auto& entry : pages_) {
            if (entry.handle != 0u && count < max)
                out[count++] = entry.live;
        }
        return count;
    }

    void reset() noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        pages_.fill({});
    }

private:
    std::array<PageEntry, page_max_handles> pages_{};
    std::mutex mutex_;
};

std::atomic<void*> g_text_original{nullptr};
std::atomic<void*> g_button_original{nullptr};

using TextLookupFn = void* (*)(void*, uint32_t, uint8_t, void*);
using ButtonEventFn = void (*)(void*, void*);

struct LongTextProbe {
    const char* source = nullptr;
    std::array<char, page_body_max + 1u> bytes{};
    std::size_t length = 0u;
    bool terminated = false;
};

void long_text_probe_thunk(void* user)
{
    auto& probe = *static_cast<LongTextProbe*>(user);
    for (std::size_t i = 0; i < probe.bytes.size(); ++i) {
        const char c = probe.source[i];
        if (c == '\0') {
            probe.length = i;
            probe.terminated = true;
            return;
        }
        probe.bytes[i] = c;
    }
}

bool read_page_text(const char* source, std::string& out) noexcept
{
    out.clear();
    if (!source)
        return true;
    LongTextProbe probe{};
    probe.source = source;
    if (invoke_guarded(long_text_probe_thunk, &probe).faulted || !probe.terminated)
        return false;
    for (std::size_t i = 0; i < probe.length; ++i) {
        const auto c = static_cast<unsigned char>(probe.bytes[i]);
        if ((c < 0x20u && c != '\t' && c != '\n' && c != '\r') || c == 0x7Fu)
            return false;
    }
    try {
        out.assign(probe.bytes.data(), probe.length);
    } catch (...) {
        return false;
    }
    return true;
}



struct LockCall {
    void (*fn)(void*) = nullptr;
    void* lock = nullptr;
};

void lock_thunk(void* user)
{
    const auto& call = *static_cast<const LockCall*>(user);
    call.fn(call.lock);
}

bool call_lock(const GameUiRuntime& runtime, bool take) noexcept
{
    const auto fn = take ? runtime.game.lock : runtime.game.unlock;
    if (!fn || !runtime.game.native_lock)
        return false;
    LockCall call{fn, runtime.game.native_lock};
    return !invoke_guarded(lock_thunk, &call).faulted;
}

void report(GameUiRuntime& runtime, const char* what) noexcept
{
    if (!runtime.log)
        return;
    try {
        runtime.log(runtime.log_user, what);
    } catch (...) {
    }
}

void refresh_game_ui_status(GameUiRuntime& runtime) noexcept
{
    const bool pause_ready = runtime.pause_ready.load(std::memory_order_acquire);
    const bool settings_ready = runtime.settings_ready.load(std::memory_order_acquire);
    const bool picture_ready = runtime.picture_ready.load(std::memory_order_acquire);
    const bool picture_override = runtime.picture_override.load(std::memory_order_acquire);
    const bool page_ready = runtime.page_ready.load(std::memory_order_acquire);
    const bool radio_ready = runtime.radio_ready.load(std::memory_order_acquire);

    const char* pause_state =
        pause_ready ? "ready" : (runtime.pause_symbols_ok ? "symbols_ok" : "not_supported");
    const char* settings_state =
        settings_ready ? "ready" : (runtime.settings_symbols_ok ? "symbols_ok" : "not_supported");
    const char* override_state =
        picture_override ? "ready"
                         : (runtime.picture_override_symbols_ok ? "symbols_ok" : "unavailable");
    const char* page_state =
        page_ready ? "ready" : (runtime.page_symbols_ok ? "symbols_ok" : "unavailable");
    const char* radio_state =
        radio_ready ? "ready" : (runtime.radio_symbols_ok ? "symbols_ok" : "unavailable");
    char menu_status[96] = {};
    if (std::strcmp(pause_state, "not_supported") == 0 &&
        std::strcmp(settings_state, "not_supported") == 0) {
        // The adapter reads this exact token to mark both surfaces native-off.
        std::snprintf(menu_status, sizeof(menu_status), "pause/settings=not_supported");
    } else if (std::strcmp(pause_state, settings_state) == 0) {
        std::snprintf(menu_status, sizeof(menu_status), "pause/settings=%s", pause_state);
    } else {
        std::snprintf(menu_status, sizeof(menu_status), "pause=%s; settings=%s", pause_state,
                      settings_state);
    }

    const char* phone_call_screen_state =
        runtime.phone_ready.load(std::memory_order_acquire)
            ? "ready"
            : (runtime.phone_symbols_ok ? "symbols_ok" : "not_supported");
    const auto format = [&](std::array<char, 1024>& status, const char* map_state,
                            const char* map_sprites_state) {
        std::snprintf(
            status.data(), status.size(),
            "hud=%s (types 0,1,3,4,6,7,8,11,12; verified %u of %u); "
            "prompt=%s (verified %u of %u); groups=prompts; "
            "pictures=%s (verified %u of %u, override=%s); text=%s; pages=%s (verified %u of %u); "
            "radio=%s (verified %u of %u); phone=%s (verified %u of %u); "
            "phone_app_events=%s; phone_contacts=%s; phone_call_screen=%s; "
            "map=%s (verified %u of %u); map_sprites=%s (verified %u of %u); %s",
            runtime.hud_ready ? "ready" : "unavailable", runtime.status_hud_verified,
            static_cast<unsigned>(hud_symbol_count),
            runtime.prompt_ready ? "ready" : "unavailable", runtime.status_prompt_verified,
            static_cast<unsigned>(prompt_symbol_count),
            picture_ready ? "ready" : "unavailable", runtime.status_picture_verified,
            static_cast<unsigned>(picture_symbol_count), override_state,
            runtime.text_ready.load(std::memory_order_acquire) ? "ready" : "unavailable",
            page_state,
            runtime.status_page_verified, static_cast<unsigned>(page_symbol_count), radio_state,
            runtime.status_radio_verified, static_cast<unsigned>(radio_symbol_count),
            runtime.phone_ready.load(std::memory_order_acquire)
                ? "ready"
                : (runtime.phone_symbols_ok ? "symbols_ok" : "unavailable"),
            runtime.status_phone_verified, static_cast<unsigned>(phone_symbol_count),
            runtime.phone_events_ready.load(std::memory_order_acquire) ? "ready" : "not_supported",
            runtime.phone_contacts_ready.load(std::memory_order_acquire) ? "ready" : "not_supported",
            phone_call_screen_state,
            map_state,
            runtime.status_map_verified, static_cast<unsigned>(map_symbol_count),
            map_sprites_state,
            runtime.status_map_sprites_verified, static_cast<unsigned>(map_sprite_symbol_count),
            menu_status);
    };
    const char* const map_normal =
        runtime.map_ready.load(std::memory_order_acquire)
            ? "ready"
            : (runtime.map_symbols_ok ? "symbols_ok" : "unavailable");
    const char* const sprites_normal =
        (runtime.map_sprites_ready.load(std::memory_order_acquire) && picture_ready)
            ? "ready"
            : (runtime.map_sprites_symbols_ok ? "symbols_ok" : "unavailable");
    format(runtime.status_text, map_normal, sprites_normal);
    format(runtime.status_text_map_off, "disabled", sprites_normal);
    format(runtime.status_text_sprites_off, map_normal, "disabled");
    format(runtime.status_text_map_both_off, "disabled", "disabled");
}

bool hud_usable(const GameUiRuntime& runtime) noexcept
{
    return runtime.hud_ready && !runtime.hud_disabled.load(std::memory_order_acquire) &&
           runtime.thread_ready && runtime.thread_ready();
}

bool prompt_usable(GameUiRuntime& runtime) noexcept
{
    if (!runtime.prompt_ready || runtime.prompt_disabled.load(std::memory_order_acquire) ||
        !runtime.script_ready || !runtime.script_ready() || !runtime.natives)
        return false;
    constexpr uint64_t required[] = {
        gameui_prompt_register_begin_hash,   gameui_prompt_set_control_action_hash,
        gameui_prompt_set_type_hash,         gameui_prompt_set_standard_mode_hash,
        gameui_prompt_end_registration_hash, gameui_prompt_is_just_pressed_hash,
        gameui_prompt_delete_hash,
    };
    for (const uint64_t hash : required) {
        if (!runtime.natives->contains(hash))
            return false;
    }
    return true;
}

vise_status_t invoke_native(
    GameUiRuntime& runtime,
    uint64_t hash,
    NativeCallContext& ctx) noexcept
{
    if (!runtime.natives)
        return VISE_ERR_NOT_SUPPORTED;
    return runtime.natives->invoke(hash, ctx);
}

struct NoticeSpec {
    uint32_t type = 0u;
    uint32_t record_size = 0u;
    float seconds = 0.0f;
    uint32_t category = 0u;
};

bool notice_spec(int32_t kind, NoticeSpec& out) noexcept
{
    switch (kind) {
    case VISE_GAMEUI_NOTICE_TIP:
        out = {4u, 0x68u, 7.5f, 0xEDE11BCFu};
        return true;
    case VISE_GAMEUI_NOTICE_TOAST:
        out = {11u, 0x68u, 5.0f, 0u};
        return true;
    case VISE_GAMEUI_NOTICE_BANNER:
        out = {0u, 0xD8u, 4.0f, 0xB603BEDAu};
        return true;
    case VISE_GAMEUI_NOTICE_BIG:
        out = {1u, 0x70u, 4.0f, 0u};
        return true;
    case VISE_GAMEUI_NOTICE_CARD:
        out = {12u, 0xC8u, 5.0f, 0x33104E7Cu};
        return true;
    case VISE_GAMEUI_NOTICE_CHOICE:
        out = {7u, 0xF8u, 8.0f, 0xF77A5ECEu};
        return true;
    default:
        return false;
    }
}

bool hud_spec(int32_t type, NoticeSpec& out) noexcept
{
    switch (type) {
    case 0: out = {0u, 0xD8u, 4.0f, 0xB603BEDAu}; return true;
    case 1: out = {1u, 0x70u, 4.0f, 0u}; return true;
    case 3: out = {3u, 0x80u, 4.0f, 0u}; return true;
    case 4: out = {4u, 0x68u, 7.5f, 0xEDE11BCFu}; return true;
    case 6: out = {6u, 0x70u, 4.0f, 0u}; return true;
    case 7: out = {7u, 0xF8u, 8.0f, 0xF77A5ECEu}; return true;
    case 8: out = {8u, 0x88u, 4.0f, 0u}; return true;
    case 11: out = {11u, 0x68u, 5.0f, 0u}; return true;
    case 12: out = {12u, 0xC8u, 5.0f, 0x33104E7Cu}; return true;
    default: return false; // 2 filter-refused; 5, 9, 10, 13 have no maker
    }
}

struct BuildNotice {
    const GameUiGame* game = nullptr;
    GameUiRuntime* runtime = nullptr;
    NoticeSpec spec{};
    uint64_t picture = 0u;
    const char* title = nullptr;
    const char* body = nullptr;
    uint32_t id = 0u;
    bool built = false;
};

bool picture_texture_hash(
    GameUiRuntime& runtime,
    uint64_t key,
    uint32_t& texture_hash) noexcept
{
    std::lock_guard<std::mutex> guard(runtime.picture_mutex);
    for (const auto& entry : runtime.pictures) {
        if (entry.key == key) {
            texture_hash = entry.texture_hash;
            return true;
        }
    }
    return false;
}

void build_notice_thunk(void* user)
{
    auto& build = *static_cast<BuildNotice*>(user);
    const GameUiGame& game = *build.game;
    if (!game.message_manager || !game.allocate || !game.set_string || !game.post)
        return;
    void* const manager = game.message_manager();
    if (!manager)
        return;

    void* (*ctor)(void*) = nullptr;
    switch (build.spec.type) {
    case 0u: ctor = game.ctor_type0; break;
    case 1u: ctor = game.ctor_type1; break;
    case 3u: ctor = game.ctor_type3; break;
    case 4u: ctor = game.ctor_type4; break;
    case 6u: ctor = game.ctor_type6; break;
    case 7u: ctor = game.ctor_type7; break;
    case 8u: ctor = game.ctor_type8; break;
    case 11u: ctor = game.ctor_type11; break;
    case 12u: ctor = game.ctor_type12; break;
    default: return;
    }
    if (!ctor)
        return;

    auto* const record = static_cast<uint8_t*>(game.allocate(build.spec.record_size));
    if (!record)
        return;
    ctor(record);

    put<uint32_t>(record, rec_category, build.spec.category);
    put<uint32_t>(record, rec_buttons, 0u);
    put<uint32_t>(record, rec_sound_a, 0u);
    put<uint32_t>(record, rec_sound_b, 0u);
    put<uint32_t>(record, rec_type, build.spec.type);
    put<float>(record, rec_seconds, build.spec.seconds);

    const bool has_title = build.title && build.title[0] != '\0';
    const bool has_body = build.body && build.body[0] != '\0';

    switch (build.spec.type) {
    case 0u: {
        const char* const text = has_title ? build.title : build.body;
        if (text && text[0])
            game.set_string(record + type0_title, text);
        if (build.picture != 0u) {
            put<uint64_t>(record, type0_picture_a, build.picture);
            put<uint64_t>(record, type0_picture_b, build.picture);
        }
        break;
    }
    case 1u: {
        const char* const primary = has_title ? build.title : build.body;
        if (primary && primary[0])
            game.set_string(record + type1_title, primary);
        if (has_title && has_body)
            game.set_string(record + type1_line_below, build.body);
        break;
    }
    case 3u:
    case 4u:
    case 6u:
    case 11u: {
        // One line; type 3 also carries numbers (left 0) and type 6 a leading
        // number (left 0), so only the text field is ours.
        const char* const text = has_body ? build.body : build.title;
        if (text && text[0])
            game.set_string(record + type2_text, text);
        break;
    }
    case 7u: {
        // The band's four input rows are not filled: the handbook's run drew
        // none of them even with valid actions. Answers are prompts instead.
        if (has_title)
            game.set_string(record + type7_title, build.title);
        if (has_body)
            game.set_string(record + type7_line, build.body);
        break;
    }
    case 8u: {
        if (has_title)
            game.set_string(record + type8_title, build.title);
        if (has_body)
            game.set_string(record + type8_body, build.body);
        break;
    }
    case 12u: {
        if (has_title)
            game.set_string(record + type12_title, build.title);
        if (has_body)
            game.set_string(record + type12_line, build.body);
        if (build.picture != 0u) {
            uint32_t texture_hash = 0u;
            if (build.runtime &&
                picture_texture_hash(*build.runtime, build.picture, texture_hash)) {
                // A bridge-owned picture: the card's own "img://" pair path,
                // so no asset override is needed.
                put<uint64_t>(record, type12_picture, 0u);
                put<uint64_t>(record, 0x60u, build.picture);
                put<uint32_t>(record, 0x68u, texture_hash);
            } else {
                put<uint64_t>(record, type12_picture, build.picture);
            }
        }
        break;
    }
    default:
        return;
    }

    build.id = game.post(manager, build.spec.type, record);
    build.built = true;
}

struct CreatedPrompts {
    std::array<uint32_t, 4> ids{};
    uint32_t count = 0u;
};

void delete_created_prompts(GameUiRuntime& runtime, CreatedPrompts& prompts) noexcept;
vise_status_t prompt_create_impl(
    GameUiRuntime& runtime,
    const char* desc,
    bool track,
    uint32_t* out_id,
    uint32_t control_action = gameui_prompt_control_action) noexcept;
vise_status_t prompt_pressed_raw(
    GameUiRuntime& runtime,
    uint32_t id,
    int32_t* out_pressed) noexcept;

// Remembers a posted notice so it can be cancelled and its answers read. The
// title ends most notices by itself and never says so, so an entry is only
// freed by a cancel. A full table therefore gives up its oldest entry that
// holds no answer prompts rather than leave the new notice out. An entry that
// still holds prompts is a choice waiting for its answer and never gives way:
// when every entry is one, the new notice is not remembered and this answers
// false. The caller holds runtime.track_mutex.
bool track_notice(GameUiRuntime& runtime, const GameUiRuntime::NoticeEntry& posted) noexcept
{
    GameUiRuntime::NoticeEntry* slot = nullptr;
    for (auto& entry : runtime.notices) {
        if (entry.id == 0u) {
            slot = &entry;
            break;
        }
        if (entry.prompt_count == 0u && (!slot || entry.order < slot->order))
            slot = &entry;
    }
    if (!slot)
        return false;
    *slot = posted;
    return true;
}

vise_status_t post_notice_impl(
    GameUiRuntime& runtime,
    NoticeSpec spec,
    const char* title,
    const char* body,
    uint64_t picture,
    float seconds,
    const char* const* answers,
    uint32_t answer_count,
    uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;

    std::string title_text;
    std::string body_text;
    if (!read_text(title, title_text) || !read_text(body, body_text))
        return VISE_ERR_INVALID_ARG;
    if (title_text.empty() && body_text.empty())
        return VISE_ERR_INVALID_ARG;

    if (!std::isfinite(seconds) || seconds > static_cast<float>(notice_max_seconds))
        return VISE_ERR_INVALID_ARG;
    if (seconds > 0.0f)
        spec.seconds = seconds;

    if (answer_count > 0u) {
        if (spec.type != 7u || !answers || answer_count > 4u)
            return VISE_ERR_INVALID_ARG;
    }

    if (!hud_usable(runtime))
        return runtime.hud_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    CreatedPrompts prompts{};
    if (answer_count > 0u) {
        if (!prompt_usable(runtime))
            return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
        for (uint32_t i = 0; i < answer_count; ++i) {
            std::string label;
            if (!read_text(answers[i], label) || label.empty()) {
                delete_created_prompts(runtime, prompts);
                return VISE_ERR_INVALID_ARG;
            }
            uint32_t prompt_id = 0u;
            const uint32_t action = gameui_group_control_actions[i % gameui_group_control_actions.size()];
            if (prompt_create_impl(runtime, label.c_str(), false, &prompt_id, action) != VISE_OK) {
                delete_created_prompts(runtime, prompts);
                return VISE_ERR_INTERNAL;
            }
            prompts.ids[prompts.count++] = prompt_id;
        }
    }

    if (!call_lock(runtime, true)) {
        delete_created_prompts(runtime, prompts);
        runtime.hud_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: HUD lock faulted; notices are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }

    BuildNotice build{};
    build.game = &runtime.game;
    build.runtime = &runtime;
    build.spec = spec;
    build.picture = picture;
    build.title = title_text.c_str();
    build.body = body_text.c_str();
    const auto build_report = invoke_guarded(build_notice_thunk, &build);

    if (!call_lock(runtime, false)) {
        delete_created_prompts(runtime, prompts);
        runtime.hud_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: HUD unlock faulted; notices are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (build_report.faulted) {
        delete_created_prompts(runtime, prompts);
        runtime.hud_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: HUD message build faulted; notices are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (!build.built || build.id == 0u) {
        delete_created_prompts(runtime, prompts);
        return VISE_ERR_INTERNAL; // post() owns and frees the record on refusal
    }

    bool tracked = false;
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        tracked = track_notice(runtime, {build.id, spec.type, prompts.count, prompts.ids,
                                         runtime.next_notice_order++});
    }
    if (!tracked)
        delete_created_prompts(runtime, prompts); // shown, but without its answers
    *out_id = build.id;
    return VISE_OK;
}

vise_status_t notice_show_impl(
    GameUiRuntime& runtime,
    int32_t kind,
    const char* title,
    const char* body,
    uint64_t picture,
    float seconds,
    const char* const* answers,
    uint32_t answer_count,
    uint32_t* out_id) noexcept
{
    NoticeSpec spec{};
    if (!notice_spec(kind, spec))
        return VISE_ERR_NOT_SUPPORTED;
    return post_notice_impl(runtime, spec, title, body, picture, seconds, answers, answer_count,
                            out_id);
}

vise_status_t hud_show_impl(
    GameUiRuntime& runtime,
    int32_t type,
    const char* title,
    const char* body,
    uint64_t picture,
    float seconds,
    const char* const* answers,
    uint32_t answer_count,
    uint32_t* out_id) noexcept
{
    if (type == 2)
        return VISE_ERR_NOT_SUPPORTED; // refused by the title's own filter
    NoticeSpec spec{};
    if (!hud_spec(type, spec))
        return VISE_ERR_NOT_SUPPORTED;
    return post_notice_impl(runtime, spec, title, body, picture, seconds, answers, answer_count,
                            out_id);
}

vise_status_t notice_cancel_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;

    uint32_t type = 0u;
    uint64_t order = 0u;
    CreatedPrompts prompts{};
    bool found = false;
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        for (auto& entry : runtime.notices) {
            if (entry.id == id) {
                type = entry.type;
                order = entry.order;
                prompts.count = entry.prompt_count;
                prompts.ids = entry.prompts;
                entry = {};
                found = true;
                break;
            }
        }
    }
    if (found) {
        NativeCallContext ctx{};
        ctx.push_i32(static_cast<int32_t>(type));
        ctx.push_i32(static_cast<int32_t>(id));
        const vise_status_t status =
            invoke_native(runtime, gameui_clear_message_request_hash, ctx);
        if (status == VISE_OK) {
            delete_created_prompts(runtime, prompts);
        } else {
            // Not taken down: remember it again, in its old place in the order.
            std::lock_guard<std::mutex> guard(runtime.track_mutex);
            (void)track_notice(runtime, {id, type, prompts.count, prompts.ids, order});
        }
        return status;
    }
    return VISE_ERR_NOT_FOUND;
}

struct PromptTextCall {
    GameUiGame* game = nullptr;
    int32_t handle = 0;
    const char* text = nullptr;
    bool found = false;
    bool set = false;
};

void prompt_text_thunk(void* user)
{
    auto& call = *static_cast<PromptTextCall*>(user);
    if (!call.game || !call.game->prompt_lookup || !call.game->prompt_set_text)
        return;
    void* const prompt = call.game->prompt_lookup(call.handle);
    if (!prompt)
        return;
    call.found = true;
    call.game->prompt_set_text(prompt, 0u, call.text);
    call.set = true;
}

bool delete_prompt(GameUiRuntime& runtime, uint32_t handle) noexcept
{
    NativeCallContext ctx{};
    ctx.push_i32(static_cast<int32_t>(handle));
    return invoke_native(runtime, gameui_prompt_delete_hash, ctx) == VISE_OK;
}

bool invoke_prompt_int(
    GameUiRuntime& runtime,
    uint64_t hash,
    uint32_t handle,
    int32_t value) noexcept
{
    NativeCallContext ctx{};
    ctx.push_i32(static_cast<int32_t>(handle));
    ctx.push_i32(value);
    return invoke_native(runtime, hash, ctx) == VISE_OK;
}

vise_status_t prompt_create_impl(
    GameUiRuntime& runtime,
    const char* desc,
    bool track,
    uint32_t* out_id,
    uint32_t control_action) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;

    std::string text;
    if (!read_text(desc, text) || text.empty())
        return VISE_ERR_INVALID_ARG;

    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    NativeCallContext begin{};
    if (invoke_native(runtime, gameui_prompt_register_begin_hash, begin) != VISE_OK)
        return VISE_ERR_INTERNAL;
    const int32_t handle = begin.return_i32(0);
    if (handle == 0)
        return VISE_ERR_INTERNAL;

    const auto fail = [&runtime, handle](vise_status_t status) {
        (void)delete_prompt(runtime, static_cast<uint32_t>(handle));
        return status;
    };

    // Types 7 and 17 are what the title's own "Leave" prompt uses; they waive
    // the input test and the global hold, and a prompt with no context shows
    // anywhere.
    if (!invoke_prompt_int(runtime, gameui_prompt_set_type_hash,
                           static_cast<uint32_t>(handle), 7))
        return fail(VISE_ERR_INTERNAL);
    if (!invoke_prompt_int(runtime, gameui_prompt_set_type_hash,
                           static_cast<uint32_t>(handle), 17))
        return fail(VISE_ERR_INTERNAL);
    if (!invoke_prompt_int(runtime, gameui_prompt_set_control_action_hash,
                           static_cast<uint32_t>(handle),
                           static_cast<int32_t>(control_action)))
        return fail(VISE_ERR_INTERNAL);
    if (!invoke_prompt_int(runtime, gameui_prompt_set_standard_mode_hash,
                           static_cast<uint32_t>(handle), 0))
        return fail(VISE_ERR_INTERNAL);

    // The command path sets a label hash; this is the builder's plain-string
    // setter, which writes the literal label at prompt+0xb50.
    if (!call_lock(runtime, true)) {
        runtime.prompt_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: prompt lock faulted; prompts are off until the game restarts");
        return fail(VISE_ERR_INTERNAL);
    }
    PromptTextCall call{&runtime.game, handle, text.c_str(), false, false};
    const auto text_report = invoke_guarded(prompt_text_thunk, &call);
    const bool unlocked = call_lock(runtime, false);
    if (!unlocked || text_report.faulted) {
        runtime.prompt_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: prompt text faulted; prompts are off until the game restarts");
        return fail(VISE_ERR_INTERNAL);
    }
    if (!call.found || !call.set)
        return fail(VISE_ERR_INTERNAL);

    NativeCallContext end{};
    end.push_i32(handle);
    if (invoke_native(runtime, gameui_prompt_end_registration_hash, end) != VISE_OK)
        return fail(VISE_ERR_INTERNAL);

    if (track) {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        auto slot = std::find_if(runtime.prompts.begin(), runtime.prompts.end(),
                                 [](const GameUiRuntime::PromptEntry& entry) {
                                     return entry.id == 0u;
                                 });
        if (slot != runtime.prompts.end())
            *slot = {static_cast<uint32_t>(handle)};
    }
    *out_id = static_cast<uint32_t>(handle);
    return VISE_OK;
}

vise_status_t prompt_show_impl(
    GameUiRuntime& runtime,
    const char* desc,
    uint32_t* out_id) noexcept
{
    return prompt_create_impl(runtime, desc, true, out_id);
}

vise_status_t prompt_pressed_raw(
    GameUiRuntime& runtime,
    uint32_t id,
    int32_t* out_pressed) noexcept
{
    if (!out_pressed || id == 0u)
        return VISE_ERR_INVALID_ARG;
    *out_pressed = 0;
    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    NativeCallContext ctx{};
    ctx.push_i32(static_cast<int32_t>(id));
    if (invoke_native(runtime, gameui_prompt_is_just_pressed_hash, ctx) != VISE_OK)
        return VISE_ERR_INTERNAL;
    *out_pressed = ctx.return_u64(0) != 0u ? 1 : 0;
    return VISE_OK;
}

void delete_created_prompts(GameUiRuntime& runtime, CreatedPrompts& prompts) noexcept
{
    for (uint32_t i = 0; i < prompts.count; ++i) {
        if (prompts.ids[i] != 0u)
            (void)delete_prompt(runtime, prompts.ids[i]);
    }
    prompts = {};
}

bool is_tracked_prompt(GameUiRuntime& runtime, uint32_t id) noexcept
{
    std::lock_guard<std::mutex> guard(runtime.track_mutex);
    return std::any_of(runtime.prompts.begin(), runtime.prompts.end(),
                       [id](const GameUiRuntime::PromptEntry& entry) { return entry.id == id; });
}

void untrack_prompt(GameUiRuntime& runtime, uint32_t id) noexcept
{
    std::lock_guard<std::mutex> guard(runtime.track_mutex);
    for (auto& entry : runtime.prompts) {
        if (entry.id == id)
            entry = {};
    }
}

vise_status_t prompt_pressed_impl(
    GameUiRuntime& runtime,
    uint32_t id,
    int32_t* out_pressed) noexcept
{
    if (!out_pressed || id == 0u)
        return VISE_ERR_INVALID_ARG;
    *out_pressed = 0;
    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (!is_tracked_prompt(runtime, id))
        return VISE_ERR_NOT_FOUND;

    return prompt_pressed_raw(runtime, id, out_pressed);
}

vise_status_t prompt_hide_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (!is_tracked_prompt(runtime, id))
        return VISE_ERR_NOT_FOUND;
    const vise_status_t status = delete_prompt(runtime, id) ? VISE_OK : VISE_ERR_INTERNAL;
    if (status == VISE_OK)
        untrack_prompt(runtime, id);
    return status;
}

// ---------------------------------------------------------------------------
// Interaction groups, as the handbook observed them: one prompt per choice,
// not a title-drawn menu.
// ---------------------------------------------------------------------------

vise_status_t group_show_impl(
    GameUiRuntime& runtime,
    const char* heading,
    const char* const* choices,
    uint32_t choice_count,
    uint32_t* out_id) noexcept
{
    if (!out_id || !choices || choice_count == 0u || choice_count > 4u)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;

    std::string heading_text;
    if (!read_text(heading, heading_text))
        return VISE_ERR_INVALID_ARG;
    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        const bool has_room = std::any_of(runtime.groups.begin(), runtime.groups.end(),
                                          [](const GameUiRuntime::GroupEntry& entry) {
                                              return entry.id == 0u;
                                          });
        if (!has_room)
            return VISE_ERR_OUT_OF_MEMORY;
    }

    CreatedPrompts prompts{};
    for (uint32_t i = 0; i < choice_count; ++i) {
        std::string choice;
        if (!read_text(choices[i], choice) || choice.empty()) {
            delete_created_prompts(runtime, prompts);
            return VISE_ERR_INVALID_ARG;
        }
        std::string label = heading_text.empty() ? choice : heading_text + " " + choice;
        if (label.size() > text_max) {
            delete_created_prompts(runtime, prompts);
            return VISE_ERR_INVALID_ARG;
        }
        uint32_t prompt_id = 0u;
        const uint32_t action = gameui_group_control_actions[i % gameui_group_control_actions.size()];
        if (prompt_create_impl(runtime, label.c_str(), false, &prompt_id, action) != VISE_OK) {
            delete_created_prompts(runtime, prompts);
            return VISE_ERR_INTERNAL;
        }
        prompts.ids[prompts.count++] = prompt_id;
    }

    uint32_t group_id = 0u;
    bool stored = false;
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        const auto slot = std::find_if(runtime.groups.begin(), runtime.groups.end(),
                                       [](const GameUiRuntime::GroupEntry& entry) {
                                           return entry.id == 0u;
                                       });
        if (slot != runtime.groups.end()) {
            group_id = runtime.next_group_id++;
            if (group_id == 0u)
                group_id = runtime.next_group_id++;
            *slot = {group_id, prompts.count, prompts.ids};
            stored = true;
        }
    }
    if (!stored) {
        delete_created_prompts(runtime, prompts);
        return VISE_ERR_OUT_OF_MEMORY;
    }
    *out_id = group_id;
    return VISE_OK;
}

vise_status_t group_poll_impl(
    GameUiRuntime& runtime,
    uint32_t id,
    int32_t* out_choice) noexcept
{
    if (!out_choice || id == 0u)
        return VISE_ERR_INVALID_ARG;
    *out_choice = 0;
    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    GameUiRuntime::GroupEntry group{};
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        const auto it = std::find_if(runtime.groups.begin(), runtime.groups.end(),
                                     [id](const GameUiRuntime::GroupEntry& entry) {
                                         return entry.id == id;
                                     });
        if (it == runtime.groups.end())
            return VISE_ERR_NOT_FOUND;
        group = *it;
        *it = {};
    }

    for (uint32_t i = 0; i < group.prompt_count; ++i) {
        int32_t pressed = 0;
        if (prompt_pressed_raw(runtime, group.prompts[i], &pressed) == VISE_OK && pressed != 0) {
            for (uint32_t p = 0; p < group.prompt_count; ++p)
                (void)delete_prompt(runtime, group.prompts[p]);
            *out_choice = static_cast<int32_t>(i + 1u);
            return VISE_OK;
        }
    }
    // No press: put the group back (it stays open until a choice or close).
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        const auto slot = std::find_if(runtime.groups.begin(), runtime.groups.end(),
                                       [](const GameUiRuntime::GroupEntry& entry) {
                                           return entry.id == 0u;
                                       });
        if (slot != runtime.groups.end())
            *slot = group;
        else
            return VISE_ERR_INTERNAL;
    }
    return VISE_OK;
}

vise_status_t group_close_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    GameUiRuntime::GroupEntry group{};
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        const auto it = std::find_if(runtime.groups.begin(), runtime.groups.end(),
                                     [id](const GameUiRuntime::GroupEntry& entry) {
                                         return entry.id == id;
                                     });
        if (it == runtime.groups.end())
            return VISE_ERR_NOT_FOUND;
        group = *it;
        *it = {};
    }
    for (uint32_t i = 0; i < group.prompt_count; ++i)
        (void)delete_prompt(runtime, group.prompts[i]);
    return VISE_OK;
}

vise_status_t hud_poll_impl(
    GameUiRuntime& runtime,
    uint32_t id,
    int32_t* out_answer) noexcept
{
    if (!out_answer)
        return VISE_ERR_INVALID_ARG;
    *out_answer = 0;
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;

    GameUiRuntime::NoticeEntry entry{};
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        const auto it = std::find_if(runtime.notices.begin(), runtime.notices.end(),
                                     [id](const GameUiRuntime::NoticeEntry& notice) {
                                         return notice.id == id;
                                     });
        if (it == runtime.notices.end())
            return VISE_ERR_NOT_FOUND;
        entry = *it;
    }
    if (entry.type != 7u)
        return VISE_ERR_NOT_SUPPORTED;
    if (entry.prompt_count == 0u)
        return VISE_OK;
    if (!prompt_usable(runtime))
        return runtime.prompt_ready ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    for (uint32_t i = 0; i < entry.prompt_count; ++i) {
        int32_t pressed = 0;
        if (prompt_pressed_raw(runtime, entry.prompts[i], &pressed) == VISE_OK && pressed != 0) {
            for (uint32_t p = 0; p < entry.prompt_count; ++p)
                (void)delete_prompt(runtime, entry.prompts[p]);
            std::lock_guard<std::mutex> guard(runtime.track_mutex);
            for (auto& notice : runtime.notices) {
                if (notice.id == id) {
                    notice.prompt_count = 0u;
                    notice.prompts = {};
                    break;
                }
            }
            *out_answer = static_cast<int32_t>(i + 1u);
            return VISE_OK;
        }
    }
    return VISE_OK;
}

namespace {

// The game's texture description. The game reads 14 bytes of it: its check
// (0x2478140) tests +0xB to +0xD, and the texture copies +0 to +0xD. Every
// byte past `unk10` must be written: left as stack leftovers, a set bit 1 of
// +0xD makes the game refuse every RGBA8 texture.
struct TextureDescBytes {
    uint16_t width = 0u;
    uint16_t height = 0u;
    uint16_t mips = 1u;
    uint8_t unk6 = 1u;
    uint8_t format = 0x1Cu; // DXGI_FORMAT_R8G8B8A8_UNORM
    uint8_t unk8 = 0xFFu;
    uint8_t unk9 = 0u;
    uint8_t unk10 = 1u;
    uint8_t unk11 = 0u;
    uint8_t flags12 = 0u;
    uint8_t flags13 = 0u; // bit 1 set: kept to a few formats (not RGBA8)
    uint8_t reserved14[2]{};
};
static_assert(sizeof(TextureDescBytes) == 16u, "the game reads 14 bytes of a texture description");
static_assert(offsetof(TextureDescBytes, flags13) == 0xDu, "the game's flags byte sits at +0xD");

struct TextureSourceBytes {
    const void* pixels = nullptr;
    uint64_t size = 0u;
    uint64_t reserved[3]{};
};

struct PictureInsert {
    GameUiGame* game = nullptr;
    uint64_t image_base = 0u;
    uint64_t key = 0u;
    uint32_t texture_hash = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    const std::vector<uint8_t>* pixels = nullptr;
    bool store_ok = false;
    bool created = false;
    bool collision = false;
    bool registered = false;
    // What the game refused, for the log ("the game <refused> for ...").
    const char* refused = nullptr;
    void* texture = nullptr;
    void* dictionary = nullptr;
    uint32_t slot = 0x3FFFFFu;
};

void picture_insert_thunk(void* user)
{
    auto& insert = *static_cast<PictureInsert*>(user);
    if (!insert.game || !insert.pixels)
        return;
    GameUiGame& game = *insert.game;
    if (!game.picture_store || !game.key_exists || !game.create_texture || !game.allocate ||
        !game.make_dictionary || !game.add_texture || !game.register_dictionary ||
        !game.release_texture)
        return;

    // The store is constructed during boot; its final vtable pins the object.
    void* const store = game.picture_store;
    const void* const vtable = *reinterpret_cast<void* const*>(store);
    if (vtable != reinterpret_cast<const void*>(
                      static_cast<uintptr_t>(insert.image_base + picture_store_vtable_rva)))
        return;
    insert.store_ok = true;

    if (game.key_exists(store, insert.key)) {
        insert.collision = true;
        return;
    }

    TextureDescBytes desc{};
    desc.width = static_cast<uint16_t>(insert.width);
    desc.height = static_cast<uint16_t>(insert.height);

    TextureSourceBytes source{};
    source.pixels = insert.pixels->data();
    source.size = static_cast<uint64_t>(insert.pixels->size());

    std::array<uint8_t, 0x30> extra{};
    insert.texture = game.create_texture(0u, &desc, 0u, 2u, &source, 8u, 0u, extra.data(),
                                         0u, nullptr);
    if (!insert.texture) {
        // (its texture memory is one block from a game heap: no block, no texture)
        insert.refused = "made no texture";
        return;
    }
    insert.created = true;

    auto* dictionary = static_cast<uint8_t*>(game.allocate(0x40u));
    if (!dictionary) {
        insert.refused = "had no memory for a picture dictionary";
        game.release_texture(insert.texture);
        insert.texture = nullptr;
        insert.created = false;
        return;
    }
    game.make_dictionary(dictionary);
    if (!game.add_texture(dictionary, insert.texture_hash, insert.texture)) {
        insert.refused = "put no texture in its dictionary";
        // The dictionary holds no texture; drop its holder and the texture.
        auto* count = reinterpret_cast<uint32_t*>(dictionary + 0x18u);
        if (std::atomic_ref<uint32_t>(*count).fetch_sub(1, std::memory_order_acq_rel) == 1u) {
            auto* const* const vtable_slots = *reinterpret_cast<void* const* const*>(dictionary);
            reinterpret_cast<void (*)(void*, int)>(vtable_slots[0])(dictionary, 1);
        }
        game.release_texture(insert.texture);
        insert.texture = nullptr;
        insert.created = false;
        return;
    }

    void* store_slot = store;
    uint32_t slot = 0x3FFFFFu;
    game.register_dictionary(&store_slot, &slot, insert.key, dictionary);
    if (slot == 0x3FFFFFu) {
        insert.refused = "had no place in its picture store";
        // Registration refused: the dictionary owns the texture; drop it.
        auto* count = reinterpret_cast<uint32_t*>(dictionary + 0x18u);
        if (std::atomic_ref<uint32_t>(*count).fetch_sub(1, std::memory_order_acq_rel) == 1u) {
            auto* const* const vtable_slots = *reinterpret_cast<void* const* const*>(dictionary);
            reinterpret_cast<void (*)(void*, int)>(vtable_slots[0])(dictionary, 1);
        }
        return;
    }

    insert.dictionary = dictionary;
    insert.slot = slot;
    insert.registered = true;
}

struct PictureRelease {
    GameUiGame* game = nullptr;
    uint64_t image_base = 0u;
    void* texture = nullptr;
    void* dictionary = nullptr;
    uint32_t slot = 0u;
    bool store_ok = false;
    bool busy = false;
    bool removed = false;
};

void picture_release_thunk(void* user)
{
    auto& release = *static_cast<PictureRelease*>(user);
    if (!release.game || !release.texture || !release.dictionary)
        return;
    GameUiGame& game = *release.game;
    if (!game.picture_store || !game.slot_holders || !game.remove_slot)
        return;
    void* const store = game.picture_store;
    const void* const vtable = *reinterpret_cast<void* const*>(store);
    if (vtable != reinterpret_cast<const void*>(
                      static_cast<uintptr_t>(release.image_base + picture_store_vtable_rva)))
        return;
    release.store_ok = true;

    const uint32_t holders = game.slot_holders(store, release.slot);
    const auto texture_holders = *reinterpret_cast<const uint16_t*>(
        static_cast<const uint8_t*>(release.texture) + 0x46u);
    if (holders > 1u || texture_holders > 1u) {
        release.busy = true;
        return;
    }

    auto* count = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(release.dictionary) + 0x18u);
    if (std::atomic_ref<uint32_t>(*count).fetch_sub(1, std::memory_order_acq_rel) == 1u) {
        auto* const* const vtable_slots =
            *reinterpret_cast<void* const* const*>(release.dictionary);
        reinterpret_cast<void (*)(void*, int)>(vtable_slots[0])(release.dictionary, 1);
    }
    void* store_slot = store;
    game.remove_slot(&store_slot, release.slot);
    release.removed = true;
}

} // namespace

namespace {

// Adds RGBA pixels to the game's picture store as `name` and records them in
// the picture table under `key`. The caller has checked that there is room.
// Tracks a picture the game's store already holds under `key`: VISE's own
// (internal) picture, added before a restart in this process.
vise_status_t picture_track_existing(GameUiRuntime& runtime, uint64_t key, const std::string& name,
                                     const std::string& path, uint32_t width, uint32_t height) noexcept
{
    try {
        std::lock_guard<std::mutex> guard(runtime.picture_mutex);
        for (auto& entry : runtime.pictures) {
            if (entry.key != 0u)
                continue;
            entry = {};
            entry.key = key;
            entry.texture_hash = joaat(name);
            entry.width = width;
            entry.height = height;
            entry.path = path;
            entry.name = name;
            entry.internal = true;
            return VISE_OK;
        }
    } catch (...) {
        return VISE_ERR_OUT_OF_MEMORY;
    }
    return VISE_ERR_OUT_OF_MEMORY;
}

void disable_pictures(GameUiRuntime& runtime, const char* what) noexcept
{
    runtime.picture_ready.store(false, std::memory_order_release);
    runtime.picture_disabled.store(true, std::memory_order_release);
    refresh_game_ui_status(runtime);
    report(runtime, what);
}

vise_status_t insert_txd_pixels(
    GameUiRuntime& runtime,
    uint64_t key,
    uint32_t texture_hash,
    const std::string& name,
    uint32_t width,
    uint32_t height,
    const std::vector<uint8_t>& pixels,
    PictureInsert& out_insert) noexcept
{
    if (!call_lock(runtime, true)) {
        disable_pictures(runtime,
                         "game ui: picture lock faulted; pictures are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }

    out_insert = {};
    out_insert.game = &runtime.game;
    out_insert.image_base = runtime.image_base;
    out_insert.key = key;
    out_insert.texture_hash = texture_hash;
    out_insert.width = width;
    out_insert.height = height;
    out_insert.pixels = &pixels;
    const auto insert_report = invoke_guarded(picture_insert_thunk, &out_insert);

    if (!call_lock(runtime, false)) {
        disable_pictures(
            runtime, "game ui: picture unlock faulted; pictures are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (insert_report.faulted) {
        disable_pictures(
            runtime,
            "game ui: picture insertion faulted; pictures are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (!out_insert.store_ok)
        return VISE_ERR_UNAVAILABLE;
    if (out_insert.collision)
        return VISE_ERR_INVALID_ARG;
    if (!out_insert.created || !out_insert.registered) {
        std::array<char, 256> line{};
        std::snprintf(line.data(), line.size(), "game ui picture: the game %s for '%.96s' (%ux%u)",
                      out_insert.refused ? out_insert.refused : "refused the picture", name.c_str(),
                      width, height);
        report(runtime, line.data());
        return VISE_ERR_INTERNAL;
    }
    return VISE_OK;
}

vise_status_t release_txd_picture(
    GameUiRuntime& runtime,
    void* texture,
    void* dictionary,
    uint32_t slot,
    PictureRelease& out_release) noexcept
{
    out_release = {};
    if (!call_lock(runtime, true)) {
        disable_pictures(runtime,
                         "game ui: picture lock faulted; pictures are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }

    out_release.game = &runtime.game;
    out_release.image_base = runtime.image_base;
    out_release.texture = texture;
    out_release.dictionary = dictionary;
    out_release.slot = slot;
    const auto release_report = invoke_guarded(picture_release_thunk, &out_release);

    if (!call_lock(runtime, false)) {
        disable_pictures(
            runtime, "game ui: picture unlock faulted; pictures are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (release_report.faulted) {
        disable_pictures(
            runtime, "game ui: picture release faulted; pictures are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (!out_release.store_ok)
        return VISE_ERR_UNAVAILABLE;
    if (out_release.busy)
        return VISE_ERR_UNAVAILABLE; // still held; retry later
    if (!out_release.removed)
        return VISE_ERR_INTERNAL;
    return VISE_OK;
}

vise_status_t picture_insert_pixels(
    GameUiRuntime& runtime,
    uint64_t key,
    const std::string& name,
    const std::string& path,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& pixels,
    bool internal) noexcept
{
    PictureInsert insert{};
    const vise_status_t status =
        insert_txd_pixels(runtime, key, joaat(name), name, width, height, pixels, insert);
    if (status != VISE_OK)
        return status;

    bool stored = false;
    {
        std::lock_guard<std::mutex> guard(runtime.picture_mutex);
        for (auto& entry : runtime.pictures) {
            if (entry.key == 0u) {
                entry.key = key;
                entry.texture_hash = insert.texture_hash;
                entry.slot = insert.slot;
                entry.width = width;
                entry.height = height;
                entry.dictionary = insert.dictionary;
                entry.texture = insert.texture;
                entry.path = path;
                entry.name = name;
                entry.internal = internal;
                stored = true;
                break;
            }
        }
    }
    if (!stored)
        return VISE_ERR_OUT_OF_MEMORY;
    return VISE_OK;
}

} // namespace

vise_status_t picture_load_impl(
    GameUiRuntime& runtime,
    const char* path,
    const char* name,
    uint64_t* out_key) noexcept
{
    if (!out_key)
        return VISE_ERR_INVALID_ARG;
    *out_key = 0u;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;

    std::string canonical;
    if (!valid_picture_path(runtime, path, canonical))
        return VISE_ERR_INVALID_ARG;

    std::string picture_name;
    if (name && name[0]) {
        if (!read_text(name, picture_name) || picture_name.empty())
            return VISE_ERR_INVALID_ARG;
    } else {
        try {
            const std::filesystem::path candidate(
                std::u8string(reinterpret_cast<const char8_t*>(canonical.data()),
                              canonical.size()));
            const auto stem = candidate.stem().u8string();
            picture_name.assign(stem.begin(), stem.end());
        } catch (...) {
            return VISE_ERR_INVALID_ARG;
        }
    }
    if (picture_name.empty() || picture_name.size() > text_max)
        return VISE_ERR_INVALID_ARG;

    const uint64_t key = picture_key_for_name(picture_name);
    if (key == 0u)
        return VISE_ERR_INVALID_ARG;

    {
        std::lock_guard<std::mutex> guard(runtime.picture_mutex);
        bool has_room = false;
        for (const auto& entry : runtime.pictures) {
            if (entry.key == key) {
                if (entry.path == canonical) {
                    *out_key = key;
                    return VISE_OK;
                }
                return VISE_ERR_INVALID_ARG;
            }
            if (entry.path == canonical)
                return VISE_ERR_INVALID_ARG; // same file under a different name
            if (entry.key == 0u)
                has_room = true;
        }
        if (!has_room)
            return VISE_ERR_OUT_OF_MEMORY;
    }

    if (!runtime.picture_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;

    std::vector<uint8_t> pixels;
    uint32_t width = 0u;
    uint32_t height = 0u;
    if (!decode_picture_file(canonical, pixels, width, height) || pixels.empty() ||
        width == 0u || height == 0u || pixels.size() != static_cast<std::size_t>(width) * height * 4u)
        return VISE_ERR_INVALID_ARG;

    const vise_status_t inserted = picture_insert_pixels(
        runtime, key, picture_name, canonical, width, height, pixels, false);
    if (inserted != VISE_OK)
        return inserted;

    *out_key = key;
    {
        std::array<char, 320> line{};
        std::snprintf(line.data(), line.size(),
                      "game ui picture: loaded '%s' as '%s' %ux%u key=0x%016llX",
                      canonical.c_str(), picture_name.c_str(), width, height,
                      static_cast<unsigned long long>(key));
        report(runtime, line.data());
    }
    {
        uint32_t checksum = 2166136261u;
        for (const uint8_t byte : pixels)
            checksum = (checksum ^ byte) * 16777619u;
        std::array<char, 192> line{};
        std::snprintf(line.data(), line.size(),
                      "game ui picture: decoded first=#%02X%02X%02X%02X checksum=0x%08X (%zu bytes)",
                      pixels[0], pixels[1], pixels[2], pixels[3], checksum, pixels.size());
        report(runtime, line.data());
    }
    return VISE_OK;
}

vise_status_t picture_release_impl(GameUiRuntime& runtime, uint64_t key) noexcept
{
    if (key == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;

    GameUiRuntime::PictureEntry entry{};
    bool found = false;
    {
        std::lock_guard<std::mutex> guard(runtime.picture_mutex);
        for (const auto& picture : runtime.pictures) {
            if (picture.key == key) {
                entry = picture;
                found = true;
                break;
            }
        }
    }
    if (!found)
        return VISE_ERR_NOT_FOUND;
    if (entry.internal)
        return VISE_ERR_INVALID_ARG; // VISE's own (the kit atlas)
    if (!runtime.picture_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;

    PictureRelease release{};
    const vise_status_t release_status =
        release_txd_picture(runtime, entry.texture, entry.dictionary, entry.slot, release);
    if (release_status != VISE_OK)
        return release_status;

    {
        std::lock_guard<std::mutex> guard(runtime.picture_mutex);
        for (auto& picture : runtime.pictures) {
            if (picture.key == key)
                picture = {};
        }
        for (auto& alias : runtime.aliases) {
            if (alias.picture_key == key)
                alias = {};
        }
    }
    return VISE_OK;
}

vise_status_t picture_bind_impl(
    GameUiRuntime& runtime,
    uint64_t asset_key,
    uint64_t picture_key) noexcept
{
    if (asset_key == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.picture_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;

    std::lock_guard<std::mutex> guard(runtime.picture_mutex);
    if (picture_key == 0u) {
        for (auto& alias : runtime.aliases) {
            if (alias.asset_key == asset_key) {
                alias = {};
                return VISE_OK;
            }
        }
        return VISE_ERR_NOT_FOUND;
    }
    bool picture_found = false;
    for (const auto& picture : runtime.pictures) {
        if (picture.key == picture_key) {
            picture_found = true;
            break;
        }
    }
    if (!picture_found)
        return VISE_ERR_NOT_FOUND;
    for (auto& alias : runtime.aliases) {
        if (alias.asset_key == asset_key) {
            alias.picture_key = picture_key;
            return VISE_OK;
        }
    }
    for (auto& alias : runtime.aliases) {
        if (alias.asset_key == 0u) {
            alias = {asset_key, picture_key};
            return VISE_OK;
        }
    }
    return VISE_ERR_OUT_OF_MEMORY;
}


// ---------------------------------------------------------------------------
// Alert-based pages.
// ---------------------------------------------------------------------------

struct AlertButtonConfig {
    uint32_t labels[5]{};
    uint8_t hold_flags = 0u;
    uint8_t pad[3]{};
};
static_assert(sizeof(AlertButtonConfig) == 0x18u);

vise_status_t page_labels(AlertButtonConfig& config, const char* const* buttons,
                          uint32_t button_count) noexcept
{
    if (!buttons || !button_count || button_count > 5u)
        return VISE_ERR_INVALID_ARG;
    for (uint32_t i = 0; i < button_count; ++i) {
        std::string label;
        if (!read_text(buttons[i], label) || label.empty())
            return VISE_ERR_INVALID_ARG;
        const uint32_t hash = TextHook::instance().add(label);
        if (hash == 0u)
            return VISE_ERR_OUT_OF_MEMORY;
        config.labels[i] = hash;
    }

    return VISE_OK;
}

struct PagePushCall {
    GameUiGame* game = nullptr;
    uint32_t heading = 0u;
    const char* body = nullptr;
    const AlertButtonConfig* buttons = nullptr;
    uint8_t priority = 0u;
    uint32_t background = 0u;
    uint64_t handle = 0u;
};

void page_push_thunk(void* user)
{
    auto& call = *static_cast<PagePushCall*>(user);
    if (!call.game || !call.game->alert_manager || !call.game->alert_push)
        return;
    void* const manager = call.game->alert_manager();
    if (!manager)
        return;
    call.handle = call.game->alert_push(manager, call.heading, call.body, call.buttons,
                                       call.priority, call.background);
}

struct PageHandleCall {
    GameUiGame* game = nullptr;
    uint64_t handle = 0u;
    uint32_t heading = 0u;
    const char* body = nullptr;
    bool update = false;
    bool removed = false;
};

void page_handle_thunk(void* user)
{
    auto& call = *static_cast<PageHandleCall*>(user);
    if (!call.game || !call.game->alert_manager)
        return;
    void* const manager = call.game->alert_manager();
    if (!manager)
        return;

    if (call.update) {
        if (!call.game->alert_update)
            return;
        call.game->alert_update(manager, call.handle, call.heading, call.body);
        return;
    }
    if (!call.game->alert_remove)
        return;
    call.game->alert_remove(manager, call.handle);
    call.removed = true;
}

vise_status_t page_show_impl(
    GameUiRuntime& runtime,
    const char* heading,
    const char* body,
    const char* const* buttons,
    uint32_t button_count,
    uint32_t priority,
    uint32_t background,
    uint64_t* out_handle) noexcept
{
    if (!out_handle)
        return VISE_ERR_INVALID_ARG;
    *out_handle = 0u;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.page_ready.load(std::memory_order_acquire))
        return runtime.page_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (!buttons || button_count == 0u || button_count > 5u || priority > 255u ||
        background > 6u)
        return VISE_ERR_INVALID_ARG;

    std::string heading_text;
    std::string body_text;
    if (!read_text(heading, heading_text) || heading_text.empty())
        return VISE_ERR_INVALID_ARG;
    if (!read_page_text(body, body_text) || body_text.empty())
        return VISE_ERR_INVALID_ARG;

    AlertButtonConfig config{};
    const auto status = page_labels(config, buttons, button_count);
    if (status != VISE_OK)
        return status;

    const uint32_t heading_hash = TextHook::instance().add(heading_text);
    if (heading_hash == 0u)
        return VISE_ERR_OUT_OF_MEMORY;

    PagePushCall call{};
    call.game = &runtime.game;
    call.heading = heading_hash;
    call.body = body_text.c_str();
    call.buttons = &config;
    call.priority = static_cast<uint8_t>(priority);
    call.background = page_background_hashes[background];
    const auto fault = invoke_guarded(page_push_thunk, &call);
    if (fault.faulted) {
        runtime.page_ready.store(false, std::memory_order_release);
        report(runtime, "game ui: page push faulted; pages are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    if (call.handle == 0u)
        return VISE_ERR_INTERNAL;
    if (!PageEvents::instance().add(call.handle, heading_hash, call.priority, call.background)) {
        // No room to track it: take it down rather than leave an unclosable page.
        PageHandleCall remove{&runtime.game, call.handle, 0u, nullptr, false, false};
        (void)invoke_guarded(page_handle_thunk, &remove);
        return VISE_ERR_OUT_OF_MEMORY;
    }
    *out_handle = call.handle;
    return VISE_OK;
}

vise_status_t page_close_impl(GameUiRuntime& runtime, uint64_t handle) noexcept
{
    if (handle == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.page_ready.load(std::memory_order_acquire))
        return runtime.page_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    // A hot reload clears the tracking map while the title still owns the
    // alert. Close must be idempotent: always ask the title to remove the
    // handle, and only report failure when the manager is gone.
    PageEntry page{};
    if (PageEvents::instance().find(handle, page)) {
        (void)PageEvents::instance().remove(handle);
        handle = page.live;
    }

    PageHandleCall call{};
    call.game = &runtime.game;
    call.handle = handle;
    const auto fault = invoke_guarded(page_handle_thunk, &call);
    if (fault.faulted) {
        runtime.page_ready.store(false, std::memory_order_release);
        report(runtime,
               "game ui: page remove faulted; pages are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    return call.removed ? VISE_OK : VISE_ERR_UNAVAILABLE;
}

vise_status_t page_update_impl(
    GameUiRuntime& runtime,
    uint64_t handle,
    const char* heading,
    const char* body,
    const char* const* buttons = nullptr,
    uint32_t button_count = 0u) noexcept
{
    if (handle == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.page_ready.load(std::memory_order_acquire))
        return runtime.page_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    PageEntry page{};
    if (!PageEvents::instance().find(handle, page))
        return VISE_ERR_NOT_FOUND;
    uint32_t heading_hash = page.heading;

    std::string body_text;
    if (!read_page_text(body, body_text) || body_text.empty())
        return VISE_ERR_INVALID_ARG;
    if (heading && heading[0]) {
        std::string heading_text;
        if (!read_text(heading, heading_text) || heading_text.empty())
            return VISE_ERR_INVALID_ARG;
        heading_hash = TextHook::instance().add(heading_text);
        if (heading_hash == 0u)
            return VISE_ERR_OUT_OF_MEMORY;
    }

    // The title's alert_update accepts only heading and body. Push first so
    // invalid labels or a refused replacement leave the original page intact.
    if (buttons) {
        AlertButtonConfig config{};
        const auto status = page_labels(config, buttons, button_count);
        if (status != VISE_OK)
            return status;
        PagePushCall push{&runtime.game, heading_hash, body_text.c_str(), &config,
                          page.priority, page.background, 0u};
        if (invoke_guarded(page_push_thunk, &push).faulted) {
            runtime.page_ready.store(false, std::memory_order_release);
            return VISE_ERR_INTERNAL;
        }
        if (!push.handle)
            return VISE_ERR_UNAVAILABLE;
        if (push.handle != page.live) {
            PageHandleCall remove{&runtime.game, page.live, 0u, nullptr, false, false};
            if (invoke_guarded(page_handle_thunk, &remove).faulted || !remove.removed) {
                PageHandleCall rollback{&runtime.game, push.handle, 0u, nullptr, false, false};
                (void)invoke_guarded(page_handle_thunk, &rollback);
                return VISE_ERR_INTERNAL;
            }
        }
        PageEvents::instance().update(handle, heading_hash, push.handle);
        return VISE_OK;
    }

    PageHandleCall call{};
    call.game = &runtime.game;
    call.handle = page.live;
    call.heading = heading_hash;
    call.body = body_text.c_str();
    call.update = true;
    const auto fault = invoke_guarded(page_handle_thunk, &call);
    if (fault.faulted) {
        runtime.page_ready.store(false, std::memory_order_release);
        report(runtime,
                       "game ui: page update faulted; pages are off until the game restarts");
        return VISE_ERR_INTERNAL;
    }
    PageEvents::instance().update(handle, heading_hash, page.live);
    return VISE_OK;
}

vise_status_t page_poll_impl(
    GameUiRuntime& runtime,
    uint64_t handle,
    int32_t* out_slot) noexcept
{
    if (!out_slot)
        return VISE_ERR_INVALID_ARG;
    *out_slot = 0;
    if (handle == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    const int32_t slot = PageEvents::instance().take(handle);
    if (slot < 0)
        return VISE_ERR_NOT_FOUND;
    *out_slot = slot;
    return VISE_OK;
}

bool find_picture_by_key(
    GameUiRuntime& runtime,
    uint64_t key,
    uint64_t& picture_key,
    uint32_t& texture_hash,
    uint32_t& width,
    uint32_t& height) noexcept;
bool rebuild_radio_table_locked(GameUiRuntime& runtime) noexcept;

// One publish attempt against audRadioAudioEntity's station table. The title
// lock is held by the caller. The wheel only draws indices below `unlocked`,
// so this thunk replaces a visible stock slot (count and unlocked unchanged)
// exactly like the working radio mod does; appending past `unlocked` never
// draws. Each add walks down one broadcast slot, WKTT (index 20) first.
struct RadioPublishCall {
    enum class Outcome { ok, unavailable, not_supported, out_of_memory };

    GameUiRuntime* runtime = nullptr;
    uint32_t display_hash = 0u;
    bool text_ready = false;
    Outcome outcome = Outcome::not_supported;
    uint32_t slot = 0u;
    uint32_t key = 0u;
};

void radio_publish_thunk(void* user)
{
    auto& call = *static_cast<RadioPublishCall*>(user);
    GameUiRuntime& runtime = *call.runtime;
    GameUiGame& game = runtime.game;
    if (!game.radio_manager_global) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }
    void* const manager = *game.radio_manager_global;
    if (!manager) {
        call.outcome = RadioPublishCall::Outcome::unavailable;
        return;
    }

    auto* const bytes = static_cast<uint8_t*>(manager);
    uint32_t count = 0u;
    uint32_t unlocked = 0u;
    std::memcpy(&count, bytes + radio_manager_count_offset, sizeof(count));
    std::memcpy(&unlocked, bytes + radio_manager_unlocked_offset, sizeof(unlocked));
    constexpr uint32_t first_slot = radio_stock_unlocked - 2u;
    if (count != radio_stock_count || unlocked > radio_manager_table_capacity ||
        runtime.radio_published > first_slot ||
        first_slot - runtime.radio_published >= unlocked) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }

    auto* const table = reinterpret_cast<void**>(bytes + radio_manager_table_offset);
    for (uint32_t i = 0u; i < count; ++i) {
        if (!table[i]) {
            call.outcome = RadioPublishCall::Outcome::not_supported;
            return;
        }
    }

    const uint32_t slot = first_slot - runtime.radio_published;
    void* const original = table[slot];
    void* metadata = nullptr;
    std::memcpy(&metadata, static_cast<uint8_t*>(original) + radio_station_metadata_offset,
                sizeof(metadata));
    if (!metadata) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }
    uint8_t class_id = 0u;
    std::memcpy(&class_id, metadata, sizeof(class_id));
    if (class_id != radio_metadata_class_id) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }

    std::array<uint8_t, radio_metadata_size> descriptor{};
    std::memcpy(descriptor.data(), metadata, descriptor.size());
    uint32_t flags = 0u;
    uint32_t stock_key = 0u;
    std::memcpy(&flags, descriptor.data() + radio_metadata_flags_offset, sizeof(flags));
    std::memcpy(&stock_key, descriptor.data() + radio_metadata_key_offset, sizeof(stock_key));
    // Only a visible broadcast slot (the same check the mod makes) is replaced.
    if (stock_key == 0u || (flags & radio_metadata_category_mask) != 0u) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }
    // The wheel resolves the label through the stock key's text; keep the stock
    // key and relabel it separately. A text-hook-only key can leave the station
    // entry without a resolved label. Use the broadcast category like the mod.
    const uint32_t key = stock_key;
    flags &= ~radio_metadata_category_mask;
    std::memcpy(descriptor.data() + radio_metadata_flags_offset, &flags, sizeof(flags));
    std::memcpy(descriptor.data() + radio_metadata_key_offset, &key, sizeof(key));

    // Keep the descriptor alive for the process: the station stores the pointer.
    // A game-allocator block can be reused and leaves the wheel with garbage.
    // Use a bounded static pool rather than VirtualAlloc so it works identically
    // on Windows and Linux without leaking under LSan.
    alignas(16) static std::array<std::array<uint8_t, radio_metadata_size>, 64u>
        g_radio_descriptors{};
    static std::atomic<std::size_t> g_radio_descriptor_next{0u};
    const std::size_t pool_index =
        g_radio_descriptor_next.fetch_add(1u, std::memory_order_relaxed);
    if (pool_index >= g_radio_descriptors.size()) {
        call.outcome = RadioPublishCall::Outcome::out_of_memory;
        return;
    }
    void* const descriptor_copy = g_radio_descriptors[pool_index].data();
    std::memcpy(descriptor_copy, descriptor.data(), descriptor.size());

    void* const station = game.radio_station_alloc(radio_station_size);
    if (!station) {
        call.outcome = RadioPublishCall::Outcome::out_of_memory;
        return;
    }
    game.radio_station_ctor(station, descriptor_copy);
    game.radio_station_init(station);

    // The lock was held throughout, but re-read rather than trust the snapshot.
    if (*game.radio_manager_global != manager || table[slot] != original) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }
    uint32_t count_now = 0u;
    uint32_t unlocked_now = 0u;
    std::memcpy(&count_now, bytes + radio_manager_count_offset, sizeof(count_now));
    std::memcpy(&unlocked_now, bytes + radio_manager_unlocked_offset, sizeof(unlocked_now));
    if (count_now != count || unlocked_now != unlocked) {
        call.outcome = RadioPublishCall::Outcome::not_supported;
        return;
    }

    table[slot] = station;
    ++runtime.radio_published;

    call.slot = slot;
    call.key = key;
    call.outcome = RadioPublishCall::Outcome::ok;
}

vise_status_t radio_registry_publish(
    GameUiRuntime& runtime,
    uint32_t display_hash) noexcept
{
    if (!runtime.radio_registry_ok || !runtime.game.radio_manager_global ||
        !runtime.game.radio_station_alloc || !runtime.game.radio_station_ctor ||
        !runtime.game.radio_station_init) {
        return VISE_ERR_NOT_SUPPORTED;
    }
    if (!call_lock(runtime, true))
        return VISE_ERR_UNAVAILABLE;

    RadioPublishCall call{};
    call.runtime = &runtime;
    call.display_hash = display_hash;
    call.text_ready = runtime.page_ready;
    const auto fault = invoke_guarded(radio_publish_thunk, &call);
    const bool released = call_lock(runtime, false);
    if (fault.faulted || !released) {
        runtime.radio_disabled.store(true, std::memory_order_release);
        report(runtime,
               "game ui: radio registry write faulted; radio is off until restart");
        return VISE_ERR_INTERNAL;
    }

    switch (call.outcome) {
    case RadioPublishCall::Outcome::ok: {
        char line[96];
        std::snprintf(line, sizeof(line), "game ui radio: published slot=%u key=0x%08X",
                      call.slot, call.key);
        report(runtime, line);
        return VISE_OK;
    }
    case RadioPublishCall::Outcome::unavailable:
        return VISE_ERR_UNAVAILABLE;
    case RadioPublishCall::Outcome::out_of_memory:
        return VISE_ERR_OUT_OF_MEMORY;
    case RadioPublishCall::Outcome::not_supported:
    default:
        // Not ready yet (registry still initializing) or a layout mismatch. No
        // write happened, so keep the surface enabled and let a later add try.
        return VISE_ERR_NOT_SUPPORTED;
    }
}

vise_status_t radio_station_add_impl(
    GameUiRuntime& runtime,
    const char* label,
    uint64_t picture_key,
    uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.radio_symbols_ok || !runtime.radio_registry_ok)
        return VISE_ERR_NOT_SUPPORTED;
    if (!runtime.radio_ready.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    if (runtime.radio_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    std::string label_text;
    if (!read_text(label, label_text) || label_text.empty())
        return VISE_ERR_INVALID_ARG;

    uint32_t icon_hash = 0u;
    if (picture_key != 0u) {
        uint64_t found_key = 0u;
        uint32_t hash = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (!find_picture_by_key(runtime, picture_key, found_key, hash, width, height))
            return VISE_ERR_NOT_FOUND;
        icon_hash = hash;
    }


    std::lock_guard<std::mutex> guard(runtime.radio_mutex);
    const uint32_t display_hash = TextHook::instance().add(label_text);
    if (display_hash == 0u)
        return VISE_ERR_OUT_OF_MEMORY;

    for (auto& station : runtime.radio_stations) {
        if (station.id != 0u && station.display_name == display_hash) {
            if (picture_key != 0u) {
                const uint64_t prev_key = station.icon_key;
                const uint32_t prev_hash = station.icon_hash;
                station.icon_key = picture_key;
                station.icon_hash = icon_hash;
                if (runtime.radio_object && !rebuild_radio_table_locked(runtime)) {
                    station.icon_key = prev_key;
                    station.icon_hash = prev_hash;
                    return VISE_ERR_INTERNAL;
                }
            }
            *out_id = station.id;
            return VISE_OK;
        }
    }

    auto slot = std::find_if(runtime.radio_stations.begin(), runtime.radio_stations.end(),
                             [](const GameUiRuntime::RadioStation& station) {
                                 return station.id == 0u;
                             });
    if (slot == runtime.radio_stations.end())
        return VISE_ERR_OUT_OF_MEMORY;

    uint32_t id = runtime.next_radio_id++;
    if (id == 0u)
        id = runtime.next_radio_id++;
    slot->id = id;
    slot->station_name = display_hash;
    slot->display_name = display_hash;
    slot->icon_key = picture_key;
    slot->icon_hash = icon_hash;

    // The wheel draws from the audRadioAudioEntity registry, so the station is
    // published there first. The parsed StationList rebuild stays as our own
    // bookkeeping/fallback and is not the draw source.
    const vise_status_t published = radio_registry_publish(runtime, display_hash);
    if (published != VISE_OK) {
        *slot = {};
        return published;
    }
    if (runtime.radio_object && !rebuild_radio_table_locked(runtime)) {
        report(runtime, "game ui: radio parsed table rebuild failed; registry station kept");
    }
    *out_id = id;
    return VISE_OK;
}

vise_status_t radio_station_remove_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.radio_symbols_ok || !runtime.radio_registry_ok)
        return VISE_ERR_NOT_SUPPORTED;
    if (!runtime.radio_ready.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    if (runtime.radio_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    std::lock_guard<std::mutex> guard(runtime.radio_mutex);
    GameUiRuntime::RadioStation* target = nullptr;
    GameUiRuntime::RadioStation saved{};
    for (auto& station : runtime.radio_stations) {
        if (station.id == id) {
            target = &station;
            saved = station;
            station = {};
            break;
        }
    }
    if (!target)
        return VISE_ERR_NOT_FOUND;
    if (runtime.radio_object && !rebuild_radio_table_locked(runtime)) {
        *target = saved;
        return VISE_ERR_INTERNAL;
    }
    return VISE_OK;
}

vise_status_t radio_tile_set_impl(
    GameUiRuntime& runtime,
    uint32_t id,
    uint64_t picture_key) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.radio_symbols_ok || !runtime.radio_registry_ok)
        return VISE_ERR_NOT_SUPPORTED;
    if (!runtime.radio_ready.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    if (runtime.radio_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    uint32_t icon_hash = 0u;
    if (picture_key != 0u) {
        uint64_t found_key = 0u;
        uint32_t hash = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (!find_picture_by_key(runtime, picture_key, found_key, hash, width, height))
            return VISE_ERR_NOT_FOUND;
        icon_hash = hash;
    }

    std::lock_guard<std::mutex> guard(runtime.radio_mutex);
    for (auto& station : runtime.radio_stations) {
        if (station.id == id) {
            const uint64_t prev_key = station.icon_key;
            const uint32_t prev_hash = station.icon_hash;
            station.icon_key = picture_key;
            station.icon_hash = icon_hash;
            if (runtime.radio_object && !rebuild_radio_table_locked(runtime)) {
                station.icon_key = prev_key;
                station.icon_hash = prev_hash;
                return VISE_ERR_INTERNAL;
            }
            return VISE_OK;
        }
    }
    return VISE_ERR_NOT_FOUND;
}

// ---------------------------------------------------------------------------
// Pause menu rows and Settings rows (layout-source / native rows paths).
// ---------------------------------------------------------------------------

constexpr std::size_t pause_max_rows = 4u;
constexpr std::size_t settings_max_rows = 8u;
constexpr std::size_t source_first_child_offset = 0x48u;
constexpr std::size_t source_next_sibling_offset = 0x30u;
constexpr uint32_t source_rows_before_settings = 5u;
constexpr std::size_t widget_child_count_offset = row_children_count_offset;
constexpr std::size_t widget_child_array_offset = row_children_array_offset;
constexpr std::size_t widget_children_limit = 512u;
constexpr std::size_t walk_depth_limit = 32u;
constexpr std::size_t walk_node_limit = 4096u;
constexpr std::size_t pause_body_max = 255u;

void* read_pointer(const void* base, std::size_t offset) noexcept
{
    void* value = nullptr;
    std::memcpy(&value, static_cast<const uint8_t*>(base) + offset, sizeof(value));
    return value;
}

uint32_t read_u32(const void* base, std::size_t offset) noexcept
{
    uint32_t value = 0u;
    std::memcpy(&value, static_cast<const uint8_t*>(base) + offset, sizeof(value));
    return value;
}

uint8_t read_u8(const void* base, std::size_t offset) noexcept
{
    return *(static_cast<const uint8_t*>(base) + offset);
}

void write_u32(void* base, std::size_t offset, uint32_t value) noexcept
{
    std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
}

uint32_t pause_active_count(GameUiRuntime& runtime) noexcept
{
    std::lock_guard<std::mutex> guard(runtime.pause_mutex);
    uint32_t count = 0u;
    for (const auto& row : runtime.pause_rows)
        count += row.active ? 1u : 0u;
    return count;
}

vise_status_t pause_row_add_impl(
    GameUiRuntime& runtime, const char* label, uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    if (!label)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.pause_ready.load(std::memory_order_acquire))
        return runtime.pause_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    std::string text;
    if (!read_text(label, text) || text.empty())
        return VISE_ERR_INVALID_ARG;
    text.resize(std::min(text.size(), pause_body_max));

    std::lock_guard<std::mutex> guard(runtime.pause_mutex);
    GameUiRuntime::PauseRowEntry* free_slot = nullptr;
    for (auto& row : runtime.pause_rows) {
        if (!row.active) {
            if (!free_slot)
                free_slot = &row;
            continue;
        }
        if (row.body == text)
            return VISE_ERR_INVALID_ARG; // the same row twice would confuse A
    }
    if (!free_slot)
        return VISE_ERR_OUT_OF_MEMORY;

    const uint32_t label_hash = TextHook::instance().add(text);
    if (label_hash == 0u)
        return VISE_ERR_OUT_OF_MEMORY;
    uint32_t button_hash = TextHook::instance().add("Back");
    if (button_hash == 0u)
        button_hash = label_hash;

    uint32_t id = runtime.next_pause_id++;
    if (id == 0u)
        id = runtime.next_pause_id++;
    free_slot->active = true;
    free_slot->plugin_owned = false;
    free_slot->custom_page_active = false;
    free_slot->id = id;
    free_slot->label = label_hash;
    free_slot->button = button_hash;
    free_slot->body = text;
    free_slot->widget = nullptr;
    free_slot->page = 0u;
    *out_id = free_slot->id;
    {
        char line[160] = {};
        std::snprintf(line, sizeof(line),
                      "game ui pause row: added id=0x%08X label=0x%08X", id, label_hash);
        report(runtime, line);
    }
    return VISE_OK;
}

vise_status_t pause_row_remove_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.pause_ready.load(std::memory_order_acquire))
        return runtime.pause_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    uint64_t page = 0u;
    int32_t index = -1;
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        for (std::size_t i = 0; i < runtime.pause_rows.size(); ++i) {
            auto& row = runtime.pause_rows[i];
            if (row.active && !row.plugin_owned && row.id == id) {
                page = row.page;
                row.page = 0u;
                row.active = false;
                row.plugin_owned = false;
                row.custom_page_active = false;
                row.body.clear();
                row.widget = nullptr;
                index = static_cast<int32_t>(i);
                break;
            }
        }
        if (index >= 0 && runtime.pause_focused == index)
            runtime.pause_focused = -1;
    }
    if (index < 0)
        return VISE_ERR_NOT_FOUND;

    if (page != 0u) {
        PageEvents::instance().remove(page);
        PageHandleCall call{};
        call.game = &runtime.game;
        call.handle = page;
        if (invoke_guarded(page_handle_thunk, &call).faulted) {
            runtime.page_ready.store(false, std::memory_order_release);
            report(runtime, "game ui: page remove faulted; pages are off until the game restarts");
        }
    }
    return VISE_OK;
}

void pause_open_page(GameUiRuntime& runtime, int32_t index) noexcept
{
    if (!runtime.page_ready.load(std::memory_order_acquire) || index < 0 ||
        static_cast<std::size_t>(index) >= runtime.pause_rows.size())
        return;

    uint32_t heading = 0u;
    uint32_t button = 0u;
    std::array<char, pause_body_max + 1u> body{};
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        auto& row = runtime.pause_rows[static_cast<std::size_t>(index)];
        if (!row.active || row.page != 0u)
            return;
        heading = row.label;
        button = row.button;
        const std::size_t length = std::min(row.body.size(), pause_body_max);
        std::memcpy(body.data(), row.body.data(), length);
        body[length] = '\0';
    }

    AlertButtonConfig config{};
    config.labels[0] = button;
    PagePushCall call{};
    call.game = &runtime.game;
    call.heading = heading;
    call.body = body.data();
    call.buttons = &config;
    call.priority = 0u;
    call.background = 0u;
    const auto fault = invoke_guarded(page_push_thunk, &call);
    if (fault.faulted) {
        runtime.page_ready.store(false, std::memory_order_release);
        report(runtime, "game ui: page push faulted; pages are off until the game restarts");
        return;
    }
    if (call.handle == 0u)
        return;
    if (!PageEvents::instance().add(call.handle, heading)) {
        PageHandleCall remove{};
        remove.game = &runtime.game;
        remove.handle = call.handle;
        (void)invoke_guarded(page_handle_thunk, &remove);
        return;
    }

    bool kept = false;
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        auto& row = runtime.pause_rows[static_cast<std::size_t>(index)];
        if (row.active && row.page == 0u) {
            row.page = call.handle;
            kept = true;
        }
    }
    if (!kept) {
        PageEvents::instance().remove(call.handle);
        PageHandleCall remove{};
        remove.game = &runtime.game;
        remove.handle = call.handle;
        (void)invoke_guarded(page_handle_thunk, &remove);
    }
}

void pause_page_button(GameUiRuntime& runtime, uint64_t handle) noexcept
{
    if (handle == 0u)
        return;
    bool found = false;
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        for (auto& row : runtime.pause_rows) {
            if (row.page == handle) {
                row.page = 0u;
                found = true;
            }
        }
    }
    if (!found)
        return;
    PageEvents::instance().remove(handle);
    PageHandleCall call{};
    call.game = &runtime.game;
    call.handle = handle;
    if (invoke_guarded(page_handle_thunk, &call).faulted) {
        runtime.page_ready.store(false, std::memory_order_release);
        report(runtime, "game ui: page remove faulted; pages are off until the game restarts");
    }
}

// --- Settings ---------------------------------------------------------------

vise_status_t settings_require_ready(GameUiRuntime& runtime) noexcept
{
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.settings_ready.load(std::memory_order_acquire))
        return runtime.settings_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    return VISE_OK;
}

vise_status_t settings_section_add_impl(
    GameUiRuntime& runtime, const char* name, uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    if (!name)
        return VISE_ERR_INVALID_ARG;
    const vise_status_t ready = settings_require_ready(runtime);
    if (ready != VISE_OK)
        return ready;

    std::string text;
    if (!read_text(name, text) || text.empty())
        return VISE_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> guard(runtime.settings_mutex);
    if (!TextHook::instance().add_fixed(settings_section_title_hash, text))
        return VISE_ERR_OUT_OF_MEMORY;
    // One section: a later caller replaces the previous one (and its rows),
    // so a hot reload is not stuck behind stale state.
    uint32_t section_id = runtime.next_settings_id++;
    if (section_id == 0u)
        section_id = runtime.next_settings_id++;
    runtime.settings_section_name = text;
    runtime.settings_section_id = section_id;
    runtime.settings_section_active = true;
    for (auto& row : runtime.settings_rows)
        row = {};
    runtime.settings_values.fill(0u);
    *out_id = runtime.settings_section_id;
    return VISE_OK;
}

vise_status_t settings_section_remove_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    const vise_status_t ready = settings_require_ready(runtime);
    if (ready != VISE_OK)
        return ready;

    std::lock_guard<std::mutex> guard(runtime.settings_mutex);
    if (!runtime.settings_section_active || runtime.settings_section_id != id)
        return VISE_ERR_NOT_FOUND;
    runtime.settings_section_active = false;
    runtime.settings_section_name.clear();
    for (auto& row : runtime.settings_rows)
        row = {};
    runtime.settings_values.fill(0u);
    return VISE_OK;
}

vise_status_t settings_row_add_impl(
    GameUiRuntime& runtime,
    uint32_t section_id,
    const char* label,
    int32_t kind,
    int32_t value,
    uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    if (!label || (value != 0 && value != 1))
        return VISE_ERR_INVALID_ARG;
    if (kind != 0)
        return VISE_ERR_NOT_SUPPORTED; // the lent row is a bool switch only
    const vise_status_t ready = settings_require_ready(runtime);
    if (ready != VISE_OK)
        return ready;

    std::string text;
    if (!read_text(label, text) || text.empty())
        return VISE_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> guard(runtime.settings_mutex);
    if (!runtime.settings_section_active || runtime.settings_section_id != section_id)
        return VISE_ERR_NOT_FOUND;
    std::size_t free_index = runtime.settings_rows.size();
    for (std::size_t i = 0; i < runtime.settings_rows.size(); ++i) {
        if (!runtime.settings_rows[i].active) {
            free_index = i;
            break;
        }
    }
    if (free_index == runtime.settings_rows.size())
        return VISE_ERR_OUT_OF_MEMORY;

    const uint32_t label_hash = TextHook::instance().add(text);
    if (label_hash == 0u)
        return VISE_ERR_OUT_OF_MEMORY;

    uint32_t id = runtime.next_settings_id++;
    if (id == 0u)
        id = runtime.next_settings_id++;
    auto& row = runtime.settings_rows[free_index];
    row = {};
    row.active = true;
    row.id = id;
    row.section = section_id;
    row.label = label_hash;
    row.text = text;
    runtime.settings_values[free_index] = static_cast<uint8_t>(value);
    row.value = runtime.settings_values[free_index];
    row.changed = false;
    *out_id = row.id;
    return VISE_OK;
}

vise_status_t settings_row_remove_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    const vise_status_t ready = settings_require_ready(runtime);
    if (ready != VISE_OK)
        return ready;

    std::lock_guard<std::mutex> guard(runtime.settings_mutex);
    for (std::size_t i = 0; i < runtime.settings_rows.size(); ++i) {
        auto& row = runtime.settings_rows[i];
        if (row.active && row.id == id) {
            row.active = false;
            row.text.clear();
            runtime.settings_values[i] = 0u;
            return VISE_OK;
        }
    }
    return VISE_ERR_NOT_FOUND;
}

vise_status_t settings_row_poll_impl(
    GameUiRuntime& runtime,
    uint32_t id,
    int32_t* out_value,
    int32_t* out_changed) noexcept
{
    if (!out_value || !out_changed)
        return VISE_ERR_INVALID_ARG;
    *out_value = 0;
    *out_changed = 0;
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    const vise_status_t ready = settings_require_ready(runtime);
    if (ready != VISE_OK)
        return ready;

    std::lock_guard<std::mutex> guard(runtime.settings_mutex);
    for (std::size_t i = 0; i < runtime.settings_rows.size(); ++i) {
        auto& row = runtime.settings_rows[i];
        if (row.active && row.id == id) {
            *out_value = static_cast<int32_t>(runtime.settings_values[i]);
            *out_changed = row.changed ? 1 : 0;
            row.changed = false;
            return VISE_OK;
        }
    }
    return VISE_ERR_NOT_FOUND;
}

// --- Pause parser detours ---------------------------------------------------

// Layout-source children: the parser walks the sibling chain at +0x48/+0x30.
// A node with no chain has no child nodes. With flag 0x20 at +0x1A it is an
// array of plain values instead: +0x50 is the raw bytes and +0x58 their size
// (the parser copies them with memcpy), so neither is read here as a child
// list. Both walks follow memory the title owns: run them under the fault
// guard.
uint32_t source_child_count(void* node) noexcept
{
    if (!node)
        return 0u;
    uint32_t linked = 0u;
    for (void* child = read_pointer(node, source_first_child_offset); child && linked < 64u;
         child = read_pointer(child, source_next_sibling_offset))
        ++linked;
    return linked;
}

void* source_child_at(void* node, uint32_t index) noexcept
{
    if (!node || index >= 64u)
        return nullptr;
    void* child = read_pointer(node, source_first_child_offset);
    for (uint32_t i = 0; child && i < index; ++i)
        child = read_pointer(child, source_next_sibling_offset);
    return child;
}

struct PauseAttrCall {
    GameUiRuntime* runtime = nullptr;
    void* element = nullptr;
    bool entry_ok = false;
    bool is_stack = false;
};

void pause_attr_thunk(void* user) noexcept
{
    auto& call = *static_cast<PauseAttrCall*>(user);
    using FindAttribute = void* (*)(void*, const char*);
    FindAttribute find = call.runtime->game.pause_find_attribute;
    if (!find)
        return;
    // The production pointer is the profile's RVA; its entry bytes must match
    // before any call. A test may inject its own lookup instead.
    if (find == reinterpret_cast<FindAttribute>(static_cast<uintptr_t>(
                     call.runtime->image_base) + pause_find_attribute_rva)) {
        const auto* const bytes = static_cast<const uint8_t*>(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(call.runtime->image_base) +
                                          pause_find_attribute_rva));
        if (bytes[0] != 0x48u || bytes[1] != 0x83u || bytes[2] != 0xC1u ||
            bytes[3] != 0x08u || bytes[4] != 0xE9u)
            return;
    }
    call.entry_ok = true;
    void* const attr = find(call.element, "type");
    if (!attr)
        return;
    if (read_u8(attr, 0x10u) != 0u) // 0 = string value, 1 = dword
        return;
    const char* const value =
        static_cast<const char*>(read_pointer(attr, 0x8u));
    if (value && std::strcmp(value, "rage__fwuiStackPanel") == 0)
        call.is_stack = true;
}

bool pause_source_is_stack(GameUiRuntime& runtime, void* element) noexcept
{
    // The title's own attribute lookup at 0x44FDF0 (add rcx,8; jmp) takes the
    // source element and the attribute name. Its entry has the value at +8 and
    // the kind byte at +0x10 (0 string, 1 dword). The whole read runs under
    // the fault guard: a wrong element or a moved string must not crash.
    PauseAttrCall call{&runtime, element};
    const auto report = invoke_guarded(pause_attr_thunk, &call);
    return !report.faulted && call.entry_ok && call.is_stack;
}

// What the parser detour reads from a source element. The detour sits on the
// title's general array reader, which is handed every array in every file
// the title loads, so the element may be no layout source at all.
struct PauseSourceProbe {
    void* element = nullptr;
    uint32_t children = 0u;
    void* settings = nullptr; // the sixth child: the row ours are copied from
    void* stack = nullptr;    // the seventh child, when the six before it are rows
};

void pause_source_probe_thunk(void* user) noexcept
{
    auto& probe = *static_cast<PauseSourceProbe*>(user);
    // The pause list is six row items followed by the hidden stack panel. The
    // six rows are all copied from the Settings row, so they have the same
    // source child count; that homogeneity is a cheap first filter. The real
    // discriminator is the seventh child's `type` attribute: every other
    // seven-child list during boot is seven rows, this one ends in a
    // rage__fwuiStackPanel.
    probe.children = source_child_count(probe.element);
    if (probe.children != 7u)
        return;

    // Six row children; their own child counts vary between builds (5,4,5,5,
    // 5,4,5 here), so only require a real row subtree. The stack-panel type
    // is the discriminator, not homogeneity.
    void* row = nullptr;
    for (uint32_t i = 0; i < source_rows_before_settings + 1u; ++i) {
        row = source_child_at(probe.element, i);
        if (!row || source_child_count(row) == 0u)
            return;
    }
    void* const stack = source_child_at(probe.element, probe.children - 1u);
    if (stack && source_child_count(stack) != 0u) {
        probe.settings = row;
        probe.stack = stack;
    }
}

// A walk that faults means the element is not a layout source: no children.
PauseSourceProbe probe_pause_source(void* element) noexcept
{
    PauseSourceProbe probe{};
    probe.element = element;
    if (invoke_guarded(pause_source_probe_thunk, &probe).faulted) {
        probe.children = 0u;
        probe.settings = nullptr;
        probe.stack = nullptr;
    }
    return probe;
}

bool is_pause_list_shape(GameUiRuntime& runtime, const PauseSourceProbe& probe) noexcept
{
    return probe.stack && pause_source_is_stack(runtime, probe.stack);
}

bool widget_class_is(GameUiRuntime& runtime, void* widget, uint32_t rva) noexcept
{
    return widget && read_pointer(widget, widget_vtable_offset) ==
                        reinterpret_cast<void*>(static_cast<uintptr_t>(runtime.image_base + rva));
}

// Only panel-like widgets carry the child count/array at +0x16C/+0x170; a
// text/leaf widget has arbitrary data there. The title's own test is used when
// its entry bytes matched, otherwise the known container vtables.
bool pause_node_can_hold_children(GameUiRuntime& runtime, void* node) noexcept
{
    if (!node)
        return false;
    if (runtime.game.pause_is_panel)
        return runtime.game.pause_is_panel(node) != nullptr;
    return widget_class_is(runtime, node, pause_row_vtable_rva) ||
           widget_class_is(runtime, node, pause_screen_vtable_rva) ||
           widget_class_is(runtime, node, pause_panel_vtable_rva) ||
           widget_class_is(runtime, node, pause_grid_vtable_rva) ||
           widget_class_is(runtime, node, pause_extra_a_vtable_rva) ||
           widget_class_is(runtime, node, pause_extra_b_vtable_rva);
}

bool find_text_with_hash(
    GameUiRuntime& runtime,
    void* node,
    uint32_t hash,
    std::size_t depth,
    void** out) noexcept
{
    if (!node || depth > 8u)
        return false;
    const bool text = widget_class_is(runtime, node, settings_text_vtable_rva) ||
                      widget_class_is(runtime, node, settings_text_derived_vtable_rva);
    if (text && read_u32(node, pause_row_text_label_offset) == hash) {
        *out = node;
        return true;
    }
    if (!pause_node_can_hold_children(runtime, node))
        return false;
    const uint32_t count = read_u32(node, widget_child_count_offset);
    void* const array = read_pointer(node, widget_child_array_offset);
    if (!array || count == 0u || count > widget_children_limit)
        return false;
    auto* const children = static_cast<void* const*>(array);
    for (uint32_t i = 0; i < count; ++i) {
        if (find_text_with_hash(runtime, children[i], hash, depth + 1u, out))
            return true;
    }
    return false;
}

void set_text_hashes(
    GameUiRuntime& runtime, void* node, uint32_t hash, std::size_t depth) noexcept
{
    if (!node || depth > 8u)
        return;
    const bool text = widget_class_is(runtime, node, settings_text_vtable_rva) ||
                      widget_class_is(runtime, node, settings_text_derived_vtable_rva);
    if (text && read_u32(node, pause_row_text_label_offset) == pause_settings_label) {
        write_u32(node, pause_row_text_label_offset, hash);
        std::memset(static_cast<uint8_t*>(node) + pause_row_text_resolved_offset, 0,
                    sizeof(void*));
    }
    if (!pause_node_can_hold_children(runtime, node))
        return;
    const uint32_t count = read_u32(node, widget_child_count_offset);
    void* const array = read_pointer(node, widget_child_array_offset);
    if (!array || count == 0u || count > widget_children_limit)
        return;
    auto* const children = static_cast<void* const*>(array);
    for (uint32_t i = 0; i < count; ++i)
        set_text_hashes(runtime, children[i], hash, depth + 1u);
}

struct AttachWalk {
    GameUiRuntime* runtime = nullptr;
    std::size_t nodes = 0u;
    bool found_pause_list = false;
    std::array<uint32_t, pause_max_rows> labels{};
    std::size_t label_count = 0u;
};

void attach_walk(AttachWalk& walk, void* node, std::size_t depth) noexcept
{
    if (!node || depth > walk_depth_limit || walk.nodes >= walk_node_limit)
        return;
    ++walk.nodes;

    // A leaf has no child count/array; reading +0x16C/+0x170 on it would
    // dereference an arbitrary value. Stop at every non-container.
    if (!pause_node_can_hold_children(*walk.runtime, node))
        return;

    const uint32_t count = read_u32(node, widget_child_count_offset);
    void* const array = read_pointer(node, widget_child_array_offset);
    if (!array || count == 0u || count > widget_children_limit)
        return;
    auto* const children = static_cast<void* const*>(array);
    std::array<void*, 12> rows{};
    std::size_t row_count = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        void* const child = children[i];
        if (!widget_class_is(*walk.runtime, child, pause_row_vtable_rva))
            continue;
        if (row_count < rows.size())
            rows[row_count] = child;
        ++row_count;
    }
    if (!walk.found_pause_list && row_count >= 6u && rows[5]) {
        void* label_widget = nullptr;
        if (find_text_with_hash(*walk.runtime, rows[5], pause_settings_label, 0u,
                                &label_widget)) {
            walk.found_pause_list = true;
            std::size_t assigned = 0u;
            const std::size_t capped_rows = std::min(row_count, rows.size());
            for (std::size_t i = 6u;
                 i < capped_rows && assigned < walk.label_count; ++i, ++assigned) {
                void* const row = rows[i];
                set_text_hashes(*walk.runtime, row, walk.labels[assigned], 0u);
                std::lock_guard<std::mutex> guard(walk.runtime->pause_mutex);
                for (auto& entry : walk.runtime->pause_rows) {
                    if (entry.active && entry.label == walk.labels[assigned]) {
                        entry.widget = row;
                        break;
                    }
                }
            }
            {
                std::lock_guard<std::mutex> guard(walk.runtime->pause_mutex);
                walk.runtime->pause_focused = -1;
            }
        }
    }
    for (uint32_t i = 0; i < count; ++i)
        attach_walk(walk, children[i], depth + 1u);
}

std::array<uint8_t, 0x18> settings_reference_from_row(void* row) noexcept
{
    std::array<uint8_t, 0x18> reference{};
    std::memcpy(reference.data(),
                static_cast<const uint8_t*>(row) + settings_row_reference_offset,
                reference.size());
    return reference;
}

void* find_settings_section(void* rows, uint32_t hash) noexcept
{
    const uint32_t count = read_u32(rows, settings_sections_count_offset);
    void* const array = read_pointer(rows, settings_sections_array_offset);
    if (!array || count == 0u || count > 512u)
        return nullptr;
    auto* const sections = static_cast<uint8_t*>(array);
    for (uint32_t i = 0; i < count; ++i) {
        void* const section = sections + static_cast<std::size_t>(i) * settings_section_size;
        if (read_u32(section, settings_section_hash_offset) == hash)
            return section;
    }
    return nullptr;
}

void* first_bool_row_reference(GameUiRuntime& runtime, void* section) noexcept
{
    const uint32_t count = read_u32(section, settings_section_count_offset);
    void* const array = read_pointer(section, settings_section_rows_offset);
    if (!array || count == 0u || count > 512u)
        return nullptr;
    auto* const rows = static_cast<void* const*>(array);
    for (uint32_t i = 0; i < count; ++i) {
        void* const row = rows[i];
        if (row && read_pointer(row, widget_vtable_offset) ==
                       reinterpret_cast<void*>(static_cast<uintptr_t>(
                           runtime.image_base + settings_switch_row_vtable_rva)))
            return row;
    }
    return nullptr;
}

bool push_settings_row(GameUiRuntime& runtime, void* section, void* row) noexcept
{
    uint32_t room = read_u32(section, settings_section_room_offset);
    uint32_t count = read_u32(section, settings_section_count_offset);
    if (count >= 512u)
        return false;
    if (count >= room) {
        if (!runtime.game.settings_growth)
            return false;
        const uint32_t doubled = (room == 0u) ? 4u : (room > 256u ? 512u : room * 2u);
        const uint32_t capacity = std::max(count + 1u, doubled);
        runtime.game.settings_growth(section, capacity);
        room = read_u32(section, settings_section_room_offset);
        if (count >= room)
            return false;
    }
    void* const array = read_pointer(section, settings_section_rows_offset);
    if (!array)
        return false;
    static_cast<void**>(array)[count] = row;
    write_u32(section, settings_section_count_offset, count + 1u);
    return true;
}

struct PauseInsertCall {
    GameUiRuntime* runtime = nullptr;
    void* settings = nullptr;
    std::size_t wanted = 0u;
};

void pause_insert_thunk(void* user) noexcept
{
    auto& call = *static_cast<PauseInsertCall*>(user);
    if (!call.runtime || !call.runtime->game.pause_copy_element ||
        !call.runtime->game.pause_insert_after)
        return;
    void* previous = call.settings;
    for (std::size_t i = 0; i < call.wanted && call.settings && previous; ++i) {
        void* const copy = call.runtime->game.pause_copy_element(call.settings);
        if (!copy)
            break;
        call.runtime->game.pause_insert_after(copy, previous);
        previous = copy;
    }
}

struct AttachWalkCall {
    AttachWalk* walk = nullptr;
    void* root = nullptr;
};

void attach_walk_thunk(void* user) noexcept
{
    auto& call = *static_cast<AttachWalkCall*>(user);
    attach_walk(*call.walk, call.root, 0u);
}

struct SettingsBuildCall {
    GameUiRuntime* runtime = nullptr;
    void* rows = nullptr;
    std::array<uint32_t, settings_max_rows> labels{};
    std::array<std::size_t, settings_max_rows> slots{};
    std::array<uint8_t, settings_max_rows> values{};
    std::size_t row_count = 0u;
    int added = 0;
};

void settings_build_thunk(void* user) noexcept
{
    auto& call = *static_cast<SettingsBuildCall*>(user);
    if (!call.runtime || !call.runtime->game.settings_section_find ||
        !call.runtime->game.settings_row_maker || !call.runtime->game.settings_row_refresh ||
        !call.runtime->game.settings_row_labels)
        return;
    void* const visual = find_settings_section(call.rows, settings_visual_effects_section);
    if (!visual)
        return;
    void* const reference = first_bool_row_reference(*call.runtime, visual);
    if (!reference)
        return;

    // 0x0239E120 reads a two-dword key (hash + a second word the title keeps
    // with it); passing only a hash would read uninitialized stack.
    struct SectionKey {
        uint32_t hash;
        uint32_t extra;
    };
    SectionKey key{settings_section_title_hash, 0u};
    void* const section =
        call.runtime->game.settings_section_find(call.rows, reinterpret_cast<uint32_t*>(&key));
    if (!section)
        return;

    for (std::size_t i = 0; i < call.row_count; ++i) {
        auto reference_copy = settings_reference_from_row(reference);
        void* const value = &call.runtime->settings_values[call.slots[i]];
        std::memcpy(reference_copy.data() + 0x10u, &value, sizeof(value));
        void* const row = call.runtime->game.settings_row_maker(reference_copy.data());
        if (!row)
            continue;
        write_u32(row, settings_row_label_offset, call.labels[i]);
        write_u32(row, settings_row_help_offset, 0u);
        call.runtime->game.settings_row_refresh(row);
        call.runtime->game.settings_row_labels(row);
        static_cast<uint8_t*>(row)[settings_row_checked_offset] = call.values[i] ? 1u : 0u;
        if (!push_settings_row(*call.runtime, section, row))
            continue;
        ++call.added;
    }
}

// Phone: a guarded writer for the script-heap objects the phone's own script
// feeds. The core does not allocate outside the grid fill window and never
// keeps a heap pointer across ticks without re-reading it from the home
// object. All game calls below run under the fault guard; one fault turns the
// phone surface off until the game restarts.
// ---------------------------------------------------------------------------

std::atomic<GameUiRuntime*> g_phone_runtime{nullptr};

void disable_phone(GameUiRuntime& runtime, const char* what) noexcept
{
    runtime.phone_disabled.store(true, std::memory_order_release);
    report(runtime, what);
}

bool phone_cell_args(void* cell, uint64_t* args, uint32_t count) noexcept
{
    if (!cell || !args)
        return false;
    auto* const array = *static_cast<uint64_t**>(cell);
    if (!array)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        args[i] = array[i];
    return true;
}

struct PhoneStoreCall {
    GameUiGame* game = nullptr;
    uint64_t field = 0u;
    uint64_t value = 0u;
    bool ran = false;
};

void phone_store_thunk(void* user)
{
    auto& call = *static_cast<PhoneStoreCall*>(user);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(call.field)), &call.value,
                sizeof(call.value));
    call.ran = true;
}

bool phone_store_u64(GameUiRuntime& runtime, uint64_t field, uint64_t value) noexcept
{
    if (!field)
        return false;
    PhoneStoreCall call{&runtime.game, field, value, false};
    const auto fault = invoke_guarded(phone_store_thunk, &call);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: writing a field faulted");
        return false;
    }
    return call.ran;
}

struct PhoneNotifyCall {
    void (*fn)(void*) = nullptr;
    uint64_t field = 0u;
    bool ran = false;
};

void phone_notify_thunk(void* user)
{
    auto& call = *static_cast<PhoneNotifyCall*>(user);
    if (call.fn) {
        call.fn(reinterpret_cast<void*>(static_cast<uintptr_t>(call.field)));
        call.ran = true;
    }
}

bool phone_take_lock(GameUiRuntime& runtime, bool take) noexcept
{
    const auto fn = take ? runtime.game.phone_lock : runtime.game.phone_unlock;
    if (!fn || !runtime.game.phone_lock_object)
        return false;
    LockCall call{fn, runtime.game.phone_lock_object};
    const auto fault = invoke_guarded(lock_thunk, &call);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: the UI lock faulted");
        return false;
    }
    return true;
}

bool phone_notify_one(GameUiRuntime& runtime, void (*fn)(void*), uint64_t field) noexcept
{
    if (!field || !fn)
        return false;
    if (!phone_take_lock(runtime, true))
        return false;
    PhoneNotifyCall call{fn, field, false};
    const auto fault = invoke_guarded(phone_notify_thunk, &call);
    const bool unlocked = phone_take_lock(runtime, false);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: a field notify faulted");
        return false;
    }
    return call.ran && unlocked;
}

bool phone_notify_field(GameUiRuntime& runtime, uint64_t field) noexcept
{
    return phone_notify_one(runtime, runtime.game.phone_notify_field, field);
}

bool phone_notify_appended(GameUiRuntime& runtime, uint64_t field) noexcept
{
    return phone_notify_one(runtime, runtime.game.phone_notify_appended, field);
}

bool phone_notify_removed(GameUiRuntime& runtime, uint64_t field, uint32_t index) noexcept
{
    if (!field || !runtime.game.phone_notify_removed)
        return false;
    if (!phone_take_lock(runtime, true))
        return false;
    struct RemovedCall {
        void (*fn)(void*, uint32_t) = nullptr;
        uint64_t field = 0u;
        uint32_t index = 0u;
        bool ran = false;
    } call{runtime.game.phone_notify_removed, field, index, false};
    const auto fault = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<RemovedCall*>(user);
            c.fn(reinterpret_cast<void*>(static_cast<uintptr_t>(c.field)), c.index);
            c.ran = true;
        },
        &call);
    const bool unlocked = phone_take_lock(runtime, false);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: a list notify faulted");
        return false;
    }
    return call.ran && unlocked;
}

bool phone_write_wallpaper(GameUiRuntime& runtime, uint64_t home, uint64_t key) noexcept
{
    if (!home || key == 0u)
        return false;
    const uint64_t field = home + phone_field_wallpaper;
    if (!phone_store_u64(runtime, field, key))
        return false;
    return phone_notify_field(runtime, field);
}

// SET_MISSION_FLAG's setter at +0x3E95DE0 (1.0.2.1 has no getter native):
// cmp [rip+d], cl; je +6; mov [rip+d], cl; ret. The flag's address comes
// from the displacements, which must agree.
constexpr uint32_t mission_flag_setter_rva = 0x3E95DE0u;

struct MissionFlagCall {
    uint64_t setter = 0u;
    vise_status_t status = VISE_ERR_NOT_SUPPORTED;
    int32_t on = 0;
};

void mission_flag_thunk(void* user)
{
    auto& call = *static_cast<MissionFlagCall*>(user);
    const auto* code = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(call.setter));
    if (code[0] != 0x38u || code[1] != 0x0Du || code[6] != 0x74u || code[7] != 0x06u ||
        code[8] != 0x88u || code[9] != 0x0Du || code[14] != 0xC3u)
        return;
    int32_t cmp_disp = 0;
    int32_t mov_disp = 0;
    std::memcpy(&cmp_disp, code + 2, sizeof(cmp_disp));
    std::memcpy(&mov_disp, code + 10, sizeof(mov_disp));
    const uint64_t flag = call.setter + 6u + static_cast<int64_t>(cmp_disp);
    if (flag != call.setter + 14u + static_cast<int64_t>(mov_disp))
        return;
    call.on = *reinterpret_cast<const volatile uint8_t*>(static_cast<uintptr_t>(flag)) != 0u ? 1 : 0;
    call.status = VISE_OK;
}

vise_status_t VISE_CALL api_mission_flag_get(void* ctx, int32_t* out_on) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || !out_on)
        return VISE_ERR_INVALID_ARG;
    *out_on = 0;
    if (runtime->image_base == 0u)
        return VISE_ERR_UNAVAILABLE;
    MissionFlagCall call{runtime->image_base + mission_flag_setter_rva};
    if (invoke_guarded(mission_flag_thunk, &call).faulted)
        return VISE_ERR_NOT_SUPPORTED;
    *out_on = call.on;
    return call.status;
}

struct PhoneRegisterCall {
    GameUiRuntime* runtime = nullptr;
    void* cell = nullptr;
};

void phone_labels_forget() noexcept;
void phone_labels_notified(GameUiRuntime& runtime, uint64_t field) noexcept;
void phone_rows_notified(GameUiRuntime& runtime, uint64_t field) noexcept;
void phone_call_on_register(GameUiRuntime& runtime, uint64_t object) noexcept;
void phone_call_on_unregister(GameUiRuntime& runtime, uint64_t object) noexcept;
bool phone_call_field_written(GameUiRuntime& runtime, uint64_t call_screen, uint64_t field) noexcept;

void phone_register_checked(void* user)
{
    auto& call = *static_cast<PhoneRegisterCall*>(user);
    uint64_t args[2]{};
    if (!phone_cell_args(call.cell, args, 2u))
        return;
    const uint32_t name = static_cast<uint32_t>(args[0]);
    const uint64_t object = args[1];
    if (object == 0u ||
        (name != phone_name_home && name != phone_contacts_name && name != phone_call_screen_name))
        return;

    void* klass = nullptr;
    std::memcpy(&klass, reinterpret_cast<void*>(static_cast<uintptr_t>(object)),
                sizeof(klass));
    if (!klass)
        return;
    uint32_t type = 0u;
    std::memcpy(&type, static_cast<uint8_t*>(klass) + 0x18u, sizeof(type));
    if (name == phone_call_screen_name) {
        if (type != phone_call_screen_class)
            return;
        phone_call_on_register(*call.runtime, object);
        return;
    }
    if (name == phone_contacts_name) {
        if (type != phone_contacts_class)
            return;
        const uint64_t prev = call.runtime->phone_contacts_obj.exchange(object, std::memory_order_acq_rel);
        if (prev != object) {
            char line[140] = {};
            std::snprintf(line, sizeof(line), "game ui phone: contacts registered object=%p",
                          reinterpret_cast<void*>(static_cast<uintptr_t>(object)));
            report(*call.runtime, line);
        }
        return;
    }
    if (type != phone_class_home)
        return;

    const uint64_t home = object + 8u;
    const uint64_t previous = call.runtime->phone_home.exchange(home, std::memory_order_acq_rel);
    if (previous != home) {
        // A new home starts a new grid, so every app must be appended again.
        // Do not close an already-open fill window here: the script can clear
        // the grid before it registers the object, and that clear is the only
        // fill start we get.
        phone_labels_forget();
        std::lock_guard<std::mutex> guard(call.runtime->phone_mutex);
        call.runtime->phone_focus = {};
        for (auto& app : call.runtime->phone_apps) {
            app.added = false;
            app.pending_launches = 0u;
        }
    }
    if (previous != home) {
        char line[140] = {};
        std::snprintf(line, sizeof(line), "game ui phone: home registered home=%p",
                      reinterpret_cast<void*>(static_cast<uintptr_t>(home)));
        report(*call.runtime, line);
    }
    const uint64_t wanted = call.runtime->phone_wallpaper.load(std::memory_order_acquire);
    if (wanted != 0u)
        (void)phone_write_wallpaper(*call.runtime, home, wanted);
}

void phone_unregister_checked(void* user)
{
    auto& call = *static_cast<PhoneRegisterCall*>(user);
    uint64_t args[1]{};
    if (!phone_cell_args(call.cell, args, 1u) || args[0] == 0u)
        return;
    const uint64_t contacts = call.runtime->phone_contacts_obj.load(std::memory_order_acquire);
    if (contacts != 0u && args[0] == contacts) {
        call.runtime->phone_contacts_obj.store(0u, std::memory_order_release);
        call.runtime->phone_contacts_item_source_base.store(0u, std::memory_order_release);
        call.runtime->phone_contacts_stock_count.store(0u, std::memory_order_release);
        call.runtime->phone_contacts_total_count.store(0u, std::memory_order_release);
        return;
    }
    const uint64_t call_screen = call.runtime->phone_call_screen.load(std::memory_order_acquire);
    if (call_screen != 0u && args[0] == call_screen - 8u) {
        phone_call_on_unregister(*call.runtime, args[0]);
        return;
    }
    const uint64_t home = call.runtime->phone_home.load(std::memory_order_acquire);
    if (home == 0u || args[0] != home - 8u)
        return;
    call.runtime->phone_home.store(0u, std::memory_order_release);
    call.runtime->phone_fill_active.store(false, std::memory_order_release);
    phone_labels_forget();
    std::lock_guard<std::mutex> guard(call.runtime->phone_mutex);
    call.runtime->phone_focus = {};
    for (auto& app : call.runtime->phone_apps) {
        app.added = false;
        app.pending_launches = 0u;
    }
}

bool phone_focus_field_written(GameUiRuntime& runtime, uint64_t home, uint64_t field) noexcept;

void phone_field_checked(void* user)
{
    auto& call = *static_cast<PhoneRegisterCall*>(user);
    uint64_t args[1]{};
    if (!phone_cell_args(call.cell, args, 1u))
        return;
    const uint64_t call_screen = call.runtime->phone_call_screen.load(std::memory_order_acquire);
    if (call_screen != 0u && phone_call_field_written(*call.runtime, call_screen, args[0]))
        return;
    const uint64_t home = call.runtime->phone_home.load(std::memory_order_acquire);
    if (home != 0u) {
        if (phone_focus_field_written(*call.runtime, home, args[0]))
            return;
        phone_labels_notified(*call.runtime, args[0]);
        phone_rows_notified(*call.runtime, args[0]);
    }
    const uint64_t wanted = call.runtime->phone_wallpaper.load(std::memory_order_acquire);
    if (home == 0u || wanted == 0u || args[0] != home + phone_field_wallpaper)
        return;

    uint64_t current = 0u;
    std::memcpy(&current, reinterpret_cast<void*>(static_cast<uintptr_t>(args[0])),
                sizeof(current));
    if (current == wanted)
        return;
    (void)phone_write_wallpaper(*call.runtime, home, wanted);
}

struct PhoneFillCall {
    GameUiRuntime* runtime = nullptr;
    void* cell = nullptr;
};

bool flush_phone_apps(GameUiRuntime& runtime, uint64_t home) noexcept;

struct PhoneFlushCall {
    GameUiRuntime* runtime = nullptr;
    uint64_t home = 0u;
    bool any = false;
};

void phone_flush_thunk(void* user)
{
    auto& call = *static_cast<PhoneFlushCall*>(user);
    call.any = flush_phone_apps(*call.runtime, call.home);
}

void phone_cleared_checked(void* user)
{
    auto& call = *static_cast<PhoneFillCall*>(user);
    uint64_t args[1]{};
    if (!phone_cell_args(call.cell, args, 1u))
        return;
    const uint64_t home = call.runtime->phone_home.load(std::memory_order_acquire);
    if (home == 0u)
        return;
    const uint64_t field = home + phone_field_grid;
    if (args[0] != field) {
        // A clear on another field of the home object is the fastest way to
        // spot a wrong grid offset; anything else is left quiet.
        static std::atomic<uint64_t> last_mismatch{0u};
        const uint64_t diff = args[0] > home ? args[0] - home : home - args[0];
        if (diff < 0x200u && last_mismatch.exchange(args[0]) != args[0]) {
            char line[180] = {};
            std::snprintf(line, sizeof(line),
                          "game ui phone: grid clear field=%p home=%p (not home+0x%llX)",
                          reinterpret_cast<void*>(static_cast<uintptr_t>(args[0])),
                          reinterpret_cast<void*>(static_cast<uintptr_t>(home)),
                          static_cast<unsigned long long>(phone_field_grid));
            report(*call.runtime, line);
        }
        return;
    }
    {
        char line[180] = {};
        std::snprintf(line, sizeof(line), "game ui phone: grid clear field=%p home=%p",
                      reinterpret_cast<void*>(static_cast<uintptr_t>(field)),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(home)));
        report(*call.runtime, line);
    }
    call.runtime->phone_fill_active.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> guard(call.runtime->phone_mutex);
    for (auto& app : call.runtime->phone_apps) {
        app.added = false;
        app.pending_launches = 0u;
    }
}

// M1 fills the grid inside the script's own fill window: after the grid's
// CLEARED and at the "N Notifications" text call that ends the fill. Nothing
// is allocated at any other time.
void phone_text_checked(void* user)
{
    auto& call = *static_cast<PhoneFillCall*>(user);
    if (!call.runtime->phone_fill_active.load(std::memory_order_acquire))
        return;
    uint64_t args[3]{};
    if (!phone_cell_args(call.cell, args, 3u))
        return;
    bool is_card_text = false;
    for (const uint64_t arg : args)
        for (const uint32_t hash : phone_text_card_counts)
            is_card_text = is_card_text || static_cast<uint32_t>(arg) == hash;
    if (!is_card_text) {
        // Keep one line per distinct call while the window is open so the next
        // run shows the actual end marker if the hash moved.
        static std::atomic<uint64_t> last_args{0u};
        const uint64_t key = args[0] * 0x9E3779B97F4A7C15ull ^ args[1] ^ (args[2] << 1u);
        if (last_args.exchange(key) != key) {
            char line[200] = {};
            std::snprintf(line, sizeof(line),
                          "game ui phone: text during fill args=0x%016llX,0x%016llX,0x%016llX",
                          static_cast<unsigned long long>(args[0]),
                          static_cast<unsigned long long>(args[1]),
                          static_cast<unsigned long long>(args[2]));
            report(*call.runtime, line);
        }
        return;
    }

    call.runtime->phone_fill_active.store(false, std::memory_order_release);
    {
        char line[200] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: fill end args=0x%016llX,0x%016llX,0x%016llX",
                      static_cast<unsigned long long>(args[0]),
                      static_cast<unsigned long long>(args[1]),
                      static_cast<unsigned long long>(args[2]));
        report(*call.runtime, line);
    }
    const uint64_t home = call.runtime->phone_home.load(std::memory_order_acquire);
    if (home == 0u)
        return;
    (void)flush_phone_apps(*call.runtime, home);
    const uint64_t wanted = call.runtime->phone_wallpaper.load(std::memory_order_acquire);
    if (wanted != 0u)
        (void)phone_write_wallpaper(*call.runtime, home, wanted);
}

vise_status_t phone_wallpaper_set_impl(
    GameUiRuntime& runtime,
    uint64_t picture_key) noexcept
{
    if (picture_key == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.phone_ready.load(std::memory_order_acquire))
        return runtime.phone_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (runtime.phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    runtime.phone_wallpaper.store(picture_key, std::memory_order_release);
    const uint64_t home = runtime.phone_home.load(std::memory_order_acquire);
    if (home == 0u) {
        char line[160] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: wallpaper write key=0x%016llX home=(null) queued",
                      static_cast<unsigned long long>(picture_key));
        report(runtime, line);
        return VISE_ERR_NOT_SUPPORTED; // kept for the next phone open
    }
    const bool wrote = phone_write_wallpaper(runtime, home, picture_key);
    {
        char line[180] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: wallpaper write key=0x%016llX home=%p %s",
                      static_cast<unsigned long long>(picture_key),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(home)),
                      wrote ? "ok" : "failed");
        report(runtime, line);
    }
    return wrote ? VISE_OK : VISE_ERR_UNAVAILABLE;
}

// Growable list and array layouts, absolute from the object start (the class
// pointer is the first 8 bytes).
constexpr uint64_t phone_list_storage = 0x8u;
constexpr uint64_t phone_list_count = 0x10u;
constexpr uint64_t phone_list_changes = 0x14u;
constexpr uint64_t phone_array_room = 0xCu;
constexpr uint64_t phone_array_length = 0x8u;
constexpr uint64_t phone_array_elements = 0x28u;
constexpr uint64_t phone_wrapper_item = 0x8u;
constexpr uint64_t phone_wrapper_word = 0x10u;
// Grid item 0x5E564F80 (0x20 bytes): id, label hash, icon asset key, dot.
constexpr uint64_t phone_item_id = 0x0u;
constexpr uint64_t phone_item_label = 0x4u;
constexpr uint64_t phone_item_icon = 0x8u;
constexpr uint64_t phone_item_dot = 0x10u;
constexpr uint64_t phone_item_enabled = 0x11u;
constexpr uint64_t phone_item_pulse = 0x12u;
constexpr uint64_t phone_item_fields = 0x20u;
constexpr uint32_t phone_grid_max_items = 64u;

struct PhoneGrid {
    uint64_t list = 0u;
    uint64_t storage = 0u;
    uint32_t length = 0u;
    uint32_t count = 0u;
    uint32_t changes = 0u;
    uint32_t room = 0u;
    void* wrapper_class = nullptr;
    void* item_class = nullptr;
    uint64_t wrapper = 0u;
    uint64_t item = 0u;
    uint64_t word = 0u;
};

template <typename T>
bool phone_read(uint64_t address, T& value) noexcept
{
    if (address < 0x10000ull || address >= 0x0000800000000000ull)
        return false;
    std::memcpy(&value, reinterpret_cast<void*>(static_cast<uintptr_t>(address)),
                sizeof(value));
    return true;
}

template <typename T>
bool phone_write(uint64_t address, T value) noexcept
{
    if (address < 0x10000ull || address >= 0x0000800000000000ull)
        return false;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(address)), &value,
                sizeof(value));
    return true;
}

// Live words on a stock screen: a watched label hash is found in the field the
// script writes it to while the screen is built; phone.label_show then puts
// another label hash there and notifies, so the UI looks the text up again
// (it reads a screen's words once, when it builds). A write happens only while
// the field still holds the watched hash or the one we put there; any other
// value means the object moved or was reused, and nothing is written. Found
// fields are forgotten when the home unregisters or another one registers.
// A watch counts its holders (one per script), so a script reloaded while the
// old one still holds it keeps it.
// g_label_mutex guards the state only: the detour paths run under the fault
// guard, so they read and write game memory outside it.
struct PhoneLabelWatch {
    uint32_t hash = 0u;
    uint32_t shown = 0u;
    uint32_t refs = 0u;
    uint64_t value_at = 0u;  // where the hash sits
    uint64_t notify_at = 0u; // the field the script notified for it
};
std::mutex g_label_mutex;
std::array<PhoneLabelWatch, 8> g_label_watches{};

// Rows a stock screen shows only in some saves: the Settings screen's plug-in
// section and its two plug-in rows (gamemodes func_8bd45 sets the bools +0x48
// _showPluginSection, +0x49 _plugin1Visible and +0x4A _plugin2Visible of its
// data object from the player's plug-ins; the first row's label sits at +0x50).
// phone.label_rows(hash, on) shows the section and the first row while a
// screen of ours is up: the two bytes 8 and 7 bytes before the watched label
// are set to 1 and notified (a count of 3 would show the second row too), the
// script's own values are kept (also when it writes them again) and put back
// when it is turned off. Written only while the label still sits there and the
// bytes read 0 or 1. One label at a time.
struct PhoneRowForce {
    uint32_t hash = 0u; // armed for this watched label
    uint64_t at = 0u;   // the label's address the saved bytes belong to
    uint8_t saved[2]{};
};
PhoneRowForce g_row_force;
constexpr uint64_t phone_rows_back = 8u;
constexpr uint64_t phone_rows_count = 2u;

void phone_labels_forget() noexcept
{
    std::lock_guard<std::mutex> guard(g_label_mutex);
    for (auto& watch : g_label_watches) {
        watch.shown = watch.hash;
        watch.value_at = 0u;
        watch.notify_at = 0u;
    }
    g_row_force.at = 0u;
}

// Under g_label_mutex.
PhoneLabelWatch* phone_label_watch_of(uint32_t hash) noexcept
{
    for (auto& watch : g_label_watches) {
        if (watch.hash == hash && hash != 0u)
            return &watch;
    }
    return nullptr;
}

bool phone_label_still_at(uint64_t at, uint32_t hash, uint32_t shown) noexcept
{
    uint32_t current = 0u;
    return phone_read(at, current) && (current == hash || current == shown);
}

bool phone_rows_read(uint64_t at, uint8_t (&current)[phone_rows_count]) noexcept
{
    for (uint64_t i = 0u; i < phone_rows_count; ++i) {
        if (!phone_read(at - phone_rows_back + i, current[i]) || current[i] > 1u)
            return false;
    }
    return true;
}

// Sets the row bytes before the label at `at` to 1, saving the script's values
// first when they belong to another object. `caller_holds`: g_label_mutex is
// held already (the API paths). NOT_SUPPORTED when the bytes are no bools,
// INTERNAL when a write or notify failed.
vise_status_t phone_rows_put(GameUiRuntime& runtime, uint64_t at, bool caller_holds) noexcept
{
    uint8_t current[phone_rows_count]{};
    if (!phone_rows_read(at, current))
        return VISE_ERR_NOT_SUPPORTED;
    {
        std::unique_lock<std::mutex> guard(g_label_mutex, std::defer_lock);
        if (!caller_holds)
            guard.lock();
        if (g_row_force.at != at) {
            for (uint64_t i = 0u; i < phone_rows_count; ++i)
                g_row_force.saved[i] = current[i];
            g_row_force.at = at;
        }
    }
    const uint64_t first = at - phone_rows_back;
    for (uint64_t i = 0u; i < phone_rows_count; ++i) {
        if (current[i] == 1u)
            continue;
        if (!phone_write(first + i, uint8_t{1u}) || !phone_notify_field(runtime, first + i))
            return VISE_ERR_INTERNAL;
    }
    return VISE_OK;
}

// Puts the script's values back where the rows are forced, while the label
// still sits there and the bytes are bools, and disarms. Under g_label_mutex,
// on the script thread. A write or notify fails only by a fault, which turns
// the phone off until the hooks are set up again (forgetting every found
// field), so there is nothing to retry: both bytes are tried once.
bool phone_rows_restore(GameUiRuntime& runtime) noexcept
{
    const PhoneRowForce kept = g_row_force;
    const uint64_t at = kept.at;
    const PhoneLabelWatch* const watch = phone_label_watch_of(kept.hash);
    g_row_force = {};
    if (at == 0u || !watch || watch->value_at != at ||
        !phone_label_still_at(at, watch->hash, watch->shown))
        return true;
    uint8_t current[phone_rows_count]{};
    if (!phone_rows_read(at, current))
        return true;
    bool restored = true;
    for (uint64_t i = 0u; i < phone_rows_count; ++i) {
        const uint64_t byte = at - phone_rows_back + i;
        if (current[i] != kept.saved[i] &&
            (!phone_write(byte, kept.saved[i]) || !phone_notify_field(runtime, byte)))
            restored = false;
    }
    return restored;
}

// The script notified one of the forced bytes: it wrote its own value, which
// is kept for later, and ours goes back over a 0. Both bytes must read as
// bools. While the label is not at its place nothing is written, but the
// script's value is still kept: the same object may get the label back.
void phone_rows_notified(GameUiRuntime& runtime, uint64_t field) noexcept
{
    uint64_t at = 0u;
    uint32_t hash = 0u;
    uint32_t shown = 0u;
    {
        std::lock_guard<std::mutex> guard(g_label_mutex);
        const PhoneLabelWatch* const watch = phone_label_watch_of(g_row_force.hash);
        if (watch && watch->value_at == g_row_force.at) {
            at = g_row_force.at;
            hash = watch->hash;
            shown = watch->shown;
        }
    }
    if (at == 0u || field < at - phone_rows_back || field >= at - phone_rows_back + phone_rows_count)
        return;
    uint8_t current[phone_rows_count]{};
    if (!phone_rows_read(at, current))
        return;
    const uint64_t index = field - (at - phone_rows_back);
    const uint8_t value = current[index];
    {
        std::lock_guard<std::mutex> guard(g_label_mutex);
        if (g_row_force.at != at)
            return;
        g_row_force.saved[index] = value;
    }
    if (value == 0u && phone_label_still_at(at, hash, shown) && phone_write(field, uint8_t{1u}))
        (void)phone_notify_field(runtime, field);
}

// The script notified `field`: the hash may sit at the field or just after a
// short leading field in the same notify (seen: a 2-byte field before it).
void phone_labels_notified(GameUiRuntime& runtime, uint64_t field) noexcept
{
    std::array<uint32_t, std::tuple_size_v<decltype(g_label_watches)>> hashes{};
    uint32_t rows_hash = 0u;
    {
        std::lock_guard<std::mutex> guard(g_label_mutex);
        for (std::size_t i = 0u; i < hashes.size(); ++i)
            hashes[i] = g_label_watches[i].hash;
        rows_hash = g_row_force.hash;
    }
    for (std::size_t i = 0u; i < hashes.size(); ++i) {
        if (hashes[i] == 0u)
            continue;
        for (const uint64_t skip : {0u, 2u, 4u}) {
            uint32_t value = 0u;
            if (!phone_read(field + skip, value) || value != hashes[i])
                continue;
            bool found_new = false;
            {
                std::lock_guard<std::mutex> guard(g_label_mutex);
                auto& watch = g_label_watches[i];
                if (watch.hash != hashes[i])
                    break;
                found_new = watch.value_at != field + skip;
                watch.value_at = field + skip;
                watch.notify_at = field;
                watch.shown = watch.hash;
            }
            if (found_new) {
                char line[160] = {};
                std::snprintf(line, sizeof(line), "game ui phone: label 0x%08X found at %p (notify +%u)",
                              hashes[i], reinterpret_cast<void*>(static_cast<uintptr_t>(field + skip)),
                              static_cast<unsigned>(skip));
                report(runtime, line);
            }
            if (rows_hash == hashes[i] && phone_rows_put(runtime, field + skip, false) != VISE_OK)
                report(runtime, "game ui phone: rows before the label not forced");
            break;
        }
    }
}

bool phone_live_writes_ok(const GameUiRuntime& runtime) noexcept
{
    return runtime.phone_ready.load(std::memory_order_acquire) &&
           !runtime.phone_disabled.load(std::memory_order_acquire) && runtime.thread_ready &&
           runtime.thread_ready();
}

struct PhoneRowsCall {
    GameUiRuntime* runtime = nullptr;
    uint32_t hash = 0u;
    bool on = false;
    vise_status_t status = VISE_ERR_INTERNAL;
};

void phone_rows_restore_thunk(void* user)
{
    auto& call = *static_cast<PhoneRowsCall*>(user);
    call.status = phone_rows_restore(*call.runtime) ? VISE_OK : VISE_ERR_INTERNAL;
}

vise_status_t VISE_CALL api_phone_label_watch(void* ctx, uint32_t hash, int32_t on) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || hash == 0u)
        return VISE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> guard(g_label_mutex);
    PhoneLabelWatch* const watch = phone_label_watch_of(hash);
    if (on) {
        if (watch) {
            ++watch->refs;
            return VISE_OK;
        }
        for (auto& free_slot : g_label_watches) {
            if (free_slot.hash == 0u) {
                free_slot = {hash, hash, 1u, 0u, 0u};
                return VISE_OK;
            }
        }
        return VISE_ERR_OUT_OF_MEMORY;
    }
    if (!watch || --watch->refs > 0u)
        return VISE_OK;
    // The last holder lets go: rows forced for it go back first where that can
    // be done now, and are disarmed either way. The hold is gone whatever the
    // status says.
    vise_status_t status = VISE_OK;
    if (g_row_force.hash == hash) {
        if (phone_live_writes_ok(*runtime)) {
            PhoneRowsCall call{runtime, hash, false};
            if (invoke_guarded(phone_rows_restore_thunk, &call).faulted) {
                disable_phone(*runtime, "game ui phone: a row write faulted");
                status = VISE_ERR_INTERNAL;
            } else {
                status = call.status;
            }
        } else if (g_row_force.at != 0u) {
            status = VISE_ERR_UNAVAILABLE;
        }
        g_row_force = {};
    }
    *watch = {};
    return status;
}

struct PhoneLabelShowCall {
    GameUiRuntime* runtime = nullptr;
    PhoneLabelWatch* watch = nullptr;
    uint32_t shown = 0u;
    vise_status_t status = VISE_ERR_INTERNAL;
};

void phone_label_show_thunk(void* user)
{
    auto& call = *static_cast<PhoneLabelShowCall*>(user);
    auto& watch = *call.watch;
    uint32_t current = 0u;
    if (!phone_read(watch.value_at, current) || (current != watch.hash && current != watch.shown)) {
        watch.value_at = 0u;
        watch.notify_at = 0u;
        call.status = VISE_ERR_UNAVAILABLE;
        return;
    }
    if (current != call.shown) {
        // The hash may sit behind a short field the script notified; the UI
        // re-reads the text only for a notify of the hash's own field.
        if (!phone_write(watch.value_at, call.shown) ||
            !phone_notify_field(*call.runtime, watch.value_at) ||
            (watch.notify_at != watch.value_at &&
             !phone_notify_field(*call.runtime, watch.notify_at))) {
            call.status = VISE_ERR_INTERNAL;
            return;
        }
    }
    watch.shown = call.shown;
    call.status = VISE_OK;
}

vise_status_t VISE_CALL api_phone_label_show(void* ctx, uint32_t hash, uint32_t shown) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || hash == 0u || shown == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!phone_live_writes_ok(*runtime) || runtime->phone_home.load(std::memory_order_acquire) == 0u)
        return VISE_ERR_UNAVAILABLE;
    std::lock_guard<std::mutex> guard(g_label_mutex);
    PhoneLabelWatch* const watch = phone_label_watch_of(hash);
    if (!watch)
        return VISE_ERR_NOT_FOUND;
    if (watch->value_at == 0u)
        return VISE_ERR_UNAVAILABLE;
    PhoneLabelShowCall call{runtime, watch, shown};
    if (invoke_guarded(phone_label_show_thunk, &call).faulted) {
        watch->value_at = 0u;
        disable_phone(*runtime, "game ui phone: a label write faulted");
        return VISE_ERR_INTERNAL;
    }
    return call.status;
}

void phone_rows_thunk(void* user)
{
    auto& call = *static_cast<PhoneRowsCall*>(user);
    auto& force = g_row_force;
    const PhoneLabelWatch* const watch = phone_label_watch_of(call.hash);
    if (!watch) {
        call.status = VISE_ERR_NOT_FOUND;
        return;
    }
    if (!call.on) {
        call.status = VISE_OK;
        if (force.hash == call.hash && !phone_rows_restore(*call.runtime))
            call.status = VISE_ERR_INTERNAL;
        return;
    }
    // One label at a time: another one's rows go back first.
    if (force.hash != 0u && force.hash != call.hash && !phone_rows_restore(*call.runtime)) {
        call.status = VISE_ERR_INTERNAL;
        return;
    }
    call.status = VISE_OK;
    const bool arming = force.hash != call.hash;
    if (arming) {
        force = {};
        force.hash = call.hash;
    }
    // Not found yet, or the object moved: put when the script writes the label
    // again (the next build of the screen).
    if (watch->value_at == 0u || !phone_label_still_at(watch->value_at, watch->hash, watch->shown))
        return;
    call.status = phone_rows_put(*call.runtime, watch->value_at, true);
    // A refused first request arms nothing; a refused repeat keeps the rows
    // already forced, to be put back later.
    if (call.status == VISE_ERR_NOT_SUPPORTED && arming)
        force = {};
}

vise_status_t VISE_CALL api_phone_label_rows(void* ctx, uint32_t hash, int32_t on) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || hash == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!phone_live_writes_ok(*runtime))
        return VISE_ERR_UNAVAILABLE;
    std::lock_guard<std::mutex> guard(g_label_mutex);
    PhoneRowsCall call{runtime, hash, on != 0};
    if (invoke_guarded(phone_rows_thunk, &call).faulted) {
        g_row_force = {};
        disable_phone(*runtime, "game ui phone: a row write faulted");
        return VISE_ERR_INTERNAL;
    }
    return call.status;
}

struct PhoneEventCall {
    GameUiRuntime& runtime;
    void* event;
};

bool read_phone_grid_bounds(uint64_t home, PhoneGrid& grid) noexcept
{
    if (!phone_read(home + phone_field_grid, grid.list) || grid.list == 0u)
        return false;
    if (!phone_read(grid.list + phone_list_storage, grid.storage) || grid.storage == 0u)
        return false;
    if (!phone_read(grid.storage + phone_array_length, grid.length) ||
        !phone_read(grid.list + phone_list_count, grid.count) ||
        !phone_read(grid.list + phone_list_changes, grid.changes) ||
        !phone_read(grid.storage + phone_array_room, grid.room))
        return false;
    if (grid.count == 0u || grid.count > grid.room || grid.room > phone_grid_max_items ||
        grid.length < grid.count || grid.length > phone_grid_max_items)
        return false;
    return true;
}

bool read_phone_tile(const PhoneGrid& grid, uint32_t index, uint32_t& id, uint32_t& label) noexcept
{
    uint64_t wrapper = 0u;
    uint64_t item = 0u;
    uint64_t wrapper_class = 0u;
    uint64_t item_class = 0u;
    uint32_t wrapper_type = 0u;
    uint32_t item_type = 0u;
    return index < grid.count &&
           phone_read(grid.storage + phone_array_elements + static_cast<uint64_t>(index) * 8u,
                      wrapper) &&
           phone_read(wrapper, wrapper_class) &&
           phone_read(wrapper_class + 0x18u, wrapper_type) && wrapper_type == phone_class_wrapper &&
           phone_read(wrapper + phone_wrapper_item, item) &&
           phone_read(item, item_class) &&
           phone_read(item_class + 0x18u, item_type) && item_type == phone_class_grid_item &&
           phone_read(item + 8u + phone_item_id, id) &&
           phone_read(item + 8u + phone_item_label, label);
}

bool phone_has_stock_tile(const PhoneGrid& grid, uint32_t stock_id) noexcept
{
    for (uint32_t index = 0u; index < grid.count; ++index) {
        uint32_t id = 0u;
        uint32_t label = 0u;
        if (read_phone_tile(grid, index, id, label) && id == stock_id &&
            (label < text_hash_first || label - text_hash_first >= text_hook_max_entries))
            return true;
    }
    return false;
}

uint32_t phone_focus_shown(const GameUiRuntime::PhoneFocus& focus, std::size_t field) noexcept
{
    if (!focus.locked)
        return focus.label_hash;
    return field == 0u ? phone_locked_label : phone_locked_narration;
}

void restore_phone_focus(GameUiRuntime& runtime, uint64_t home)
{
    GameUiRuntime::PhoneFocus focus;
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        focus = std::exchange(runtime.phone_focus, {});
    }
    if (focus.id == 0u)
        return;

    constexpr uint64_t label_fields[] = {phone_field_focused_label, phone_field_narration_label};
    const auto notify = runtime.game.phone_notify_field;
    uint32_t label = 0u;
    uint8_t flag = 0u;
    for (std::size_t i = 0u; i < std::size(label_fields); ++i) {
        const uint64_t field = home + label_fields[i];
        if (phone_read(field, label) && label == focus.shown_labels[i] &&
            phone_write(field, focus.previous_labels[i]))
            notify(reinterpret_cast<void*>(static_cast<uintptr_t>(field)));
    }
    const uint64_t field = home + phone_field_show_app_name;
    if (phone_read(field, flag) && flag == 1u && phone_write(field, focus.previous_visible))
        notify(reinterpret_cast<void*>(static_cast<uintptr_t>(field)));
    const uint64_t enabled = home + phone_field_app_enabled;
    if (focus.locked && phone_read(enabled, flag) && flag == 0u &&
        phone_write(enabled, focus.previous_open))
        notify(reinterpret_cast<void*>(static_cast<uintptr_t>(enabled)));
}

// The phone script writes the pill itself after a clone's focus, as for the
// stock app it opens, and again at other times: while one of ours has the
// focus, keep the script's value for the restore and put ours back.
bool phone_focus_field_written(GameUiRuntime& runtime, uint64_t home, uint64_t field) noexcept
{
    int which = -1;
    if (field == home + phone_field_focused_label)
        which = 0;
    else if (field == home + phone_field_narration_label)
        which = 1;
    else if (field == home + phone_field_show_app_name)
        which = 2;
    else if (field == home + phone_field_app_enabled)
        which = 3;
    if (which < 0)
        return false;

    // Game memory is touched outside the lock: a fault there must not leave it held.
    GameUiRuntime::PhoneFocus focus;
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        focus = runtime.phone_focus;
    }
    // Not held by a focus of ours: a stock field like any other.
    if (focus.id == 0u || (which == 3 && !focus.locked))
        return false;
    uint32_t current = 0u;
    if (which < 2) {
        const uint32_t wanted = focus.shown_labels[static_cast<std::size_t>(which)];
        if (!phone_read(field, current) || current == wanted || !phone_write(field, wanted))
            return true;
    } else {
        uint8_t flag = 0u;
        const uint8_t wanted = which == 2 ? 1u : 0u;
        if (!phone_read(field, flag) || flag == wanted || !phone_write(field, wanted))
            return true;
        current = flag;
    }
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        auto& kept = runtime.phone_focus;
        if (kept.id == focus.id) {
            if (which < 2)
                kept.previous_labels[static_cast<std::size_t>(which)] = current;
            else
                (which == 2 ? kept.previous_visible : kept.previous_open) =
                    static_cast<uint8_t>(current);
        }
    }
    (void)phone_notify_field(runtime, field);
    return true;
}

void phone_event_checked(void* user)
{
    const auto& call = *static_cast<PhoneEventCall*>(user);
    auto& runtime = call.runtime;
    const uint64_t home = runtime.phone_home.load(std::memory_order_acquire);
    const auto notify = runtime.game.phone_notify_field;
    if (!home || !notify)
        return;

    // Peek copied the queue record to script storage. Clearing the type there
    // uses the script's default branch, which still pops its own queue entry.
    uint32_t event[3]{};
    std::memcpy(event, call.event, sizeof(event));
    const uint32_t type = event[0];
    const uint32_t parameter = event[2];
    uint8_t inputs = 0u;
    if (!phone_read(home + phone_field_enable_inputs, inputs) || inputs != 1u ||
        parameter == phone_event_exit) {
        restore_phone_focus(runtime, home);
        return;
    }

    if (type == phone_event_select && parameter == phone_event_launch) {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        for (auto& app : runtime.phone_apps) {
            if (app.active && app.added && app.id == runtime.phone_focus.id) {
                // A clone's launch goes on to the script, which opens the
                // stock app the tile carries.
                if (!runtime.phone_focus.clone) {
                    const uint32_t ignored_type = 0u;
                    std::memcpy(call.event, &ignored_type, sizeof(ignored_type));
                }
                if (app.pending_launches != (std::numeric_limits<uint32_t>::max)())
                    ++app.pending_launches;
                return;
            }
        }
        return;
    }

    if (type == phone_event_focus_lost) {
        bool lost = false;
        {
            std::lock_guard<std::mutex> guard(runtime.phone_mutex);
            lost = runtime.phone_focus.id != 0u && parameter == runtime.phone_focus.tile_id;
        }
        if (lost)
            restore_phone_focus(runtime, home);
        return;
    }
    if (type != phone_event_focus)
        return;

    restore_phone_focus(runtime, home);
    GameUiRuntime::PhoneFocus focus{};
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        for (const auto& app : runtime.phone_apps) {
            if (!app.active || !app.added)
                continue;
            if (app.landed_clone_of == 0u ? app.id == parameter : app.landed_clone_of == parameter) {
                focus.id = app.id;
                focus.tile_id = parameter;
                focus.clone = app.landed_clone_of != 0u;
                focus.label_hash = focus.clone ? app.landed_label_hash : app.label_hash;
                focus.locked = app.locked;
                break;
            }
        }
    }
    if (focus.id == 0u)
        return;
    if (focus.clone) {
        PhoneGrid grid{};
        uint32_t id = 0u;
        uint32_t label = 0u;
        if (!read_phone_grid_bounds(home, grid) || !read_phone_tile(grid, event[1], id, label) ||
            id != focus.tile_id || label != focus.label_hash)
            return;
    }
    const uint64_t label = home + phone_field_focused_label;
    const uint64_t narration = home + phone_field_narration_label;
    const uint64_t visible = home + phone_field_show_app_name;
    const uint64_t enabled = home + phone_field_app_enabled;
    if (!phone_read(label, focus.previous_labels[0]) ||
        !phone_read(narration, focus.previous_labels[1]) ||
        !phone_read(visible, focus.previous_visible) ||
        (focus.locked && !phone_read(enabled, focus.previous_open)))
        return;
    focus.shown_labels = {phone_focus_shown(focus, 0u), phone_focus_shown(focus, 1u)};
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        runtime.phone_focus = focus;
    }
    if (!phone_write(label, focus.shown_labels[0]) ||
        !phone_write(narration, focus.shown_labels[1]) || !phone_write(visible, uint8_t{1u}) ||
        (focus.locked && !phone_write(enabled, uint8_t{0u})))
        return;
    notify(reinterpret_cast<void*>(static_cast<uintptr_t>(label)));
    notify(reinterpret_cast<void*>(static_cast<uintptr_t>(narration)));
    notify(reinterpret_cast<void*>(static_cast<uintptr_t>(visible)));
    if (focus.locked)
        notify(reinterpret_cast<void*>(static_cast<uintptr_t>(enabled)));
    // A clone's focus goes on to the script: it records the focused stock app
    // that a launch opens.
    if (!focus.clone) {
        const uint32_t ignored_type = 0u;
        std::memcpy(call.event, &ignored_type, sizeof(ignored_type));
    }
}

bool read_phone_grid(uint64_t home, PhoneGrid& grid) noexcept
{
    if (!read_phone_grid_bounds(home, grid))
        return false;

    // Use a real stock item as the template. Scan from the end so the layout
    // matches the title's last icon, but prefer the last item that actually has
    // a stock icon key: the final element of a grid can be a blank/dot item,
    // and cloning that makes our app draw as nothing (or a lone dot).
    bool have_template = false;
    for (uint32_t index = grid.count; index > 0u; --index) {
        uint64_t wrapper = 0u;
        if (!phone_read(grid.storage + phone_array_elements +
                            static_cast<uint64_t>(index - 1u) * 8u,
                        wrapper) ||
            wrapper == 0u)
            continue;
        uint64_t wrapper_class = 0u;
        if (!phone_read(wrapper, wrapper_class) || !wrapper_class)
            continue;
        uint32_t wrapper_type = 0u;
        if (!phone_read(wrapper_class + 0x18u, wrapper_type) ||
            wrapper_type != phone_class_wrapper)
            continue;
        // A finalizer flag sends `new` to old-space pools; then the wrapper
        // could be old when it takes the young item. The plain wrapper class
        // has none.
        uint32_t wrapper_flags = 0u;
        if (!phone_read(wrapper_class + 0x6Cu, wrapper_flags) ||
            (wrapper_flags & 0x405Cu) != 0u)
            continue;
        uint64_t item = 0u;
        if (!phone_read(wrapper + phone_wrapper_item, item) || item == 0u)
            continue;
        uint64_t item_class = 0u;
        if (!phone_read(item, item_class) || !item_class)
            continue;
        uint32_t item_type = 0u;
        if (!phone_read(item_class + 0x18u, item_type) ||
            item_type != phone_class_grid_item)
            continue;
        uint64_t word = 0u;
        if (!phone_read(wrapper + phone_wrapper_word, word))
            continue;
        uint64_t icon = 0u;
        if (!phone_read(item + 8u + phone_item_icon, icon))
            continue;
        if (!have_template) {
            have_template = true;
            grid.wrapper_class = reinterpret_cast<void*>(static_cast<uintptr_t>(wrapper_class));
            grid.item_class = reinterpret_cast<void*>(static_cast<uintptr_t>(item_class));
            grid.wrapper = wrapper;
            grid.item = item;
            grid.word = word;
        }
        if (icon != 0u) {
            grid.wrapper_class = reinterpret_cast<void*>(static_cast<uintptr_t>(wrapper_class));
            grid.item_class = reinterpret_cast<void*>(static_cast<uintptr_t>(item_class));
            grid.wrapper = wrapper;
            grid.item = item;
            grid.word = word;
            return true;
        }
    }
    return have_template;
}

struct PhoneNewCall {
    void (*fn)(void**, void*) = nullptr;
    void* klass = nullptr;
    void* object = nullptr;
    bool ran = false;
};

void phone_new_thunk(void* user)
{
    auto& call = *static_cast<PhoneNewCall*>(user);
    call.fn(&call.object, call.klass);
    call.ran = true;
}

bool phone_new_object(GameUiRuntime& runtime, void* klass, void*& object) noexcept
{
    object = nullptr;
    if (!klass || !runtime.game.phone_new)
        return false;
    PhoneNewCall call{runtime.game.phone_new, klass, nullptr, false};
    const auto fault = invoke_guarded(phone_new_thunk, &call);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: allocating a grid item faulted");
        return false;
    }
    if (!call.ran || !call.object)
        return false;
    object = call.object;
    return true;
}

struct PhoneStoreItemCall {
    void (*fn)(void*, uint32_t, void*) = nullptr;
    uint64_t array = 0u;
    uint32_t index = 0u;
    void* value = nullptr;
};

void phone_store_item_thunk(void* user)
{
    auto& call = *static_cast<PhoneStoreItemCall*>(user);
    call.fn(reinterpret_cast<void*>(static_cast<uintptr_t>(call.array)), call.index, call.value);
}

bool phone_store_item(
    GameUiRuntime& runtime,
    uint64_t array,
    uint32_t index,
    void* value) noexcept
{
    if (!array || !runtime.game.phone_array_store)
        return false;
    PhoneStoreItemCall call{runtime.game.phone_array_store, array, index, value};
    const auto fault = invoke_guarded(phone_store_item_thunk, &call);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: an array store faulted");
        return false;
    }
    return true;
}

bool phone_grid_can_append(const PhoneGrid& grid) noexcept
{
    // The stock grid's array length is its used count (14 slots in room 16),
    // so comparing count to length refuses every append to a full-looking
    // grid. Room is the only capacity bound.
    return grid.count < grid.room;
}

const char* append_phone_app(
    GameUiRuntime& runtime,
    uint64_t home,
    const GameUiRuntime::PhoneApp& app) noexcept
{
    PhoneGrid grid{};
    if (!read_phone_grid(home, grid))
        return "grid read";
    if (!phone_grid_can_append(grid))
        return "grid full";

    {
        char line[240] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: app add id=0x%08X landing count=%u room=%u length=%u "
                      "icon=0x%016llX",
                      app.id, grid.count, grid.room, grid.length,
                      static_cast<unsigned long long>(app.icon_key));
        report(runtime, line);
    }

    // Allocate the wrapper element first (the array's own element class) and
    // park it just past the count, invisible. The item is allocated next;
    // storing the item there instead would make the collector scan it as a
    // wrapper. The array store performs the old->young barrier for us.
    void* wrapper = nullptr;
    if (!phone_new_object(runtime, grid.wrapper_class, wrapper))
        return "wrapper alloc";
    if (!read_phone_grid(home, grid))
        return "grid reread after wrapper";
    if (!phone_grid_can_append(grid))
        return "grid full after wrapper";
    if (!phone_store_item(runtime, grid.storage, grid.count, wrapper))
        return "wrapper park";
    // The array length is the slots the collector scans. The stock grid's
    // length equals its count, so extend it before the next allocation.
    if (!phone_write(grid.storage + phone_array_length,
                     std::max(grid.length, grid.count + 1u)))
        return "array length";

    void* item = nullptr;
    if (!phone_new_object(runtime, grid.item_class, item))
        return "item alloc";
    // Re-read: the allocation may have moved the list, the template, our
    // wrapper and its item (the array and the wrapper hold them, so the GC
    // updates both).
    if (!read_phone_grid(home, grid))
        return "grid reread after item";
    if (!phone_grid_can_append(grid))
        return "grid full after item";

    uint64_t live_wrapper = 0u;
    if (!phone_read(grid.storage + phone_array_elements +
                        static_cast<uint64_t>(grid.count) * 8u,
                    live_wrapper) ||
        live_wrapper == 0u)
        return "live wrapper read";
    // The item was just allocated and nothing has allocated since, so its
    // pointer is current; the wrapper takes it before the field notifies can
    // collect.
    const uint64_t live_item = reinterpret_cast<uint64_t>(item);

    std::array<uint8_t, phone_item_fields> fields{};
    std::memcpy(fields.data(),
                reinterpret_cast<void*>(static_cast<uintptr_t>(grid.item + 8u)),
                fields.size());
    auto* const item_bytes = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(live_item)) + 8u;
    std::memcpy(item_bytes, fields.data(), fields.size());
    const uint32_t item_id = app.clone_of != 0u ? app.clone_of : app.id;
    if (!phone_write(reinterpret_cast<uint64_t>(item_bytes) + phone_item_id, item_id) ||
        !phone_write(reinterpret_cast<uint64_t>(item_bytes) + phone_item_label, app.label_hash) ||
        !phone_write(reinterpret_cast<uint64_t>(item_bytes) + phone_item_icon, app.icon_key))
        return "item fields";
    item_bytes[phone_item_dot] = 0u; // no notification badge of ours
    item_bytes[phone_item_enabled] = 1u;
    item_bytes[phone_item_pulse] = 0u;

    if (!phone_write(live_wrapper + phone_wrapper_item, live_item) ||
        !phone_write(live_wrapper + phone_wrapper_word, grid.word))
        return "wrapper fields";

    const uint64_t field = reinterpret_cast<uint64_t>(item_bytes);
    if (!phone_notify_field(runtime, field + phone_item_id) ||
        !phone_notify_field(runtime, field + phone_item_icon) ||
        !phone_notify_field(runtime, field + phone_item_dot) ||
        !phone_notify_field(runtime, field + phone_item_label))
        return "field notify";

    // The notifies allocate handles, so re-read the list before committing the
    // count: the list object may have moved even though its contents did not.
    PhoneGrid fresh{};
    if (!read_phone_grid(home, fresh) || fresh.count != grid.count)
        return "grid reread before count";
    uint64_t appended = 0u;
    uint64_t appended_item = 0u;
    uint32_t appended_id = 0u;
    uint32_t appended_label = 0u;
    if (!phone_read(fresh.storage + phone_array_elements +
                        static_cast<uint64_t>(fresh.count) * 8u,
                    appended) ||
        appended == 0u || !phone_read(appended + phone_wrapper_item, appended_item) ||
        appended_item == 0u ||
        !phone_read(appended_item + 8u + phone_item_id, appended_id) ||
        appended_id != item_id ||
        !phone_read(appended_item + 8u + phone_item_label, appended_label) ||
        appended_label != app.label_hash)
        return "item verify";
    const uint32_t new_count = fresh.count + 1u;
    const uint32_t new_length = std::max(fresh.length, new_count);
    if (!phone_write(fresh.storage + phone_array_length, new_length) ||
        !phone_write(fresh.list + phone_list_count, new_count) ||
        !phone_write(fresh.list + phone_list_changes, fresh.changes + 1u))
        return "count write";
    if (!phone_notify_appended(runtime, home + phone_field_grid))
        return "append notify";
    return nullptr;
}

bool flush_phone_apps(GameUiRuntime& runtime, uint64_t home) noexcept
{
    if (home == 0u)
        return false;
    std::array<GameUiRuntime::PhoneApp, 8> pending{};
    std::size_t count = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        for (const auto& app : runtime.phone_apps) {
            if (app.active && !app.added && count < pending.size())
                pending[count++] = app;
        }
    }
    bool any = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (pending[i].clone_of != 0u) {
            PhoneGrid grid{};
            if (!read_phone_grid_bounds(home, grid) || !phone_has_stock_tile(grid, pending[i].clone_of))
                continue;
        }
        const char* const failed = append_phone_app(runtime, home, pending[i]);
        if (failed) {
            char line[200] = {};
            std::snprintf(line, sizeof(line),
                          "game ui phone: app add id=0x%08X write failed at %s",
                          pending[i].id, failed);
            report(runtime, line);
            break;
        }
        any = true;
        {
            char line[160] = {};
            std::snprintf(line, sizeof(line), "game ui phone: app add id=0x%08X landed",
                          pending[i].id);
            report(runtime, line);
        }
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        for (auto& tracked : runtime.phone_apps) {
            if (tracked.id == pending[i].id) {
                tracked.landed_clone_of = pending[i].clone_of;
                tracked.landed_label_hash = pending[i].label_hash;
                tracked.added = true;
                break;
            }
        }
    }
    return any;
}

vise_status_t phone_app_add_impl(
    GameUiRuntime& runtime,
    const char* name,
    const char* label,
    uint64_t icon_key,
    uint32_t stock_id,
    uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    std::string name_text;
    std::string label_text;
    if (!read_text(name, name_text) || name_text.empty())
        return VISE_ERR_INVALID_ARG;
    if (label && label[0] != '\0') {
        if (!read_text(label, label_text))
            return VISE_ERR_INVALID_ARG;
    } else {
        label_text = name_text;
    }
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.phone_ready.load(std::memory_order_acquire))
        return runtime.phone_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (runtime.phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    if (icon_key == 0u)
        return VISE_ERR_INVALID_ARG;
    uint64_t picture = 0u;
    uint32_t texture_hash = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    if (find_picture_by_key(runtime, icon_key, picture, texture_hash, width, height)) {
        if (!runtime.picture_override.load(std::memory_order_acquire))
            return VISE_ERR_NOT_SUPPORTED;
        if (width > 512u || height > 512u)
            return VISE_ERR_INVALID_ARG;
    }
    const uint32_t name_hash = joaat(name_text);
    uint32_t id = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        GameUiRuntime::PhoneApp* target = nullptr;
        for (auto& app : runtime.phone_apps) {
            if (app.active && app.name_hash == name_hash) {
                target = &app;
                break;
            }
        }
        if (!target) {
            for (auto& app : runtime.phone_apps) {
                if (!app.active) {
                    target = &app;
                    break;
                }
            }
        }
        if (!target)
            return VISE_ERR_OUT_OF_MEMORY;
        if (stock_id != 0u) {
            // A clone needs a stock app's id; ours open nothing.
            if (stock_id >= phone_first_app_id && stock_id < runtime.next_phone_app_id)
                return VISE_ERR_INVALID_ARG;
            for (const auto& app : runtime.phone_apps) {
                if (app.active && &app != target &&
                    (app.clone_of == stock_id || (app.added && app.landed_clone_of == stock_id)))
                    return VISE_ERR_ALREADY_REGISTERED;
            }
        }

        const uint32_t label_hash = TextHook::instance().add(label_text);
        if (label_hash == 0u)
            return VISE_ERR_OUT_OF_MEMORY;

        if (!target->active) {
            id = runtime.next_phone_app_id++;
            if (id == 0u)
                id = runtime.next_phone_app_id++;
            *target = {};
            target->id = id;
            target->active = true;
        } else {
            id = target->id;
        }
        target->name_hash = name_hash;
        target->label_hash = label_hash;
        target->icon_key = icon_key;
        target->clone_of = stock_id;
    }

    *out_id = id;
    const uint64_t home = runtime.phone_home.load(std::memory_order_acquire);
    const bool fill_active = runtime.phone_fill_active.load(std::memory_order_acquire);
    {
        char line[200] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: app add id=0x%08X home=%p pending fill=%s",
                      id, reinterpret_cast<void*>(static_cast<uintptr_t>(home)),
                      fill_active ? "active" : "closed");
        report(runtime, line);
    }
    if (fill_active && home != 0u) {
        PhoneFlushCall flush{&runtime, home, false};
        const auto flush_report = invoke_guarded(phone_flush_thunk, &flush);
        if (flush_report.faulted)
            disable_phone(runtime, "game ui phone: the grid fill faulted");
    }
    // The app is tracked. It draws at the next fill window; while the phone is
    // closed, the caller gets UNAVAILABLE and tries on a later open.
    return home != 0u ? VISE_OK : VISE_ERR_UNAVAILABLE;
}

bool remove_phone_app(
    GameUiRuntime& runtime, uint64_t home, uint32_t tile_id, uint32_t clone_label) noexcept
{
    PhoneGrid grid{};
    if (!runtime.game.phone_notify_removed || !read_phone_grid_bounds(home, grid))
        return false;
    for (uint32_t n = grid.count; n > 0u; --n) {
        const uint32_t i = n - 1u;
        uint32_t id = 0u;
        uint32_t label = 0u;
        if (!read_phone_tile(grid, i, id, label) || id != tile_id ||
            (clone_label != 0u && label != clone_label))
            continue;

        for (uint32_t j = i; j + 1u < grid.count; ++j) {
            uint64_t next = 0u;
            if (!phone_read(grid.storage + phone_array_elements +
                                static_cast<uint64_t>(j + 1u) * 8u,
                            next))
                return false;
            if (!phone_store_item(runtime, grid.storage, j, reinterpret_cast<void*>(
                                                                static_cast<uintptr_t>(next))))
                return false;
        }
        if (!phone_store_item(runtime, grid.storage, grid.count - 1u, nullptr))
            return false;
        if (!phone_write(grid.list + phone_list_count, grid.count - 1u) ||
            !phone_write(grid.list + phone_list_changes, grid.changes + 1u))
            return false;
        runtime.game.phone_notify_removed(
            reinterpret_cast<void*>(static_cast<uintptr_t>(home + phone_field_grid)), i);
        return true;
    }
    return true; // not in the rebuilt grid; tracking alone is enough
}

vise_status_t phone_app_remove_impl(GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.phone_ready.load(std::memory_order_acquire))
        return runtime.phone_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (runtime.phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    GameUiRuntime::PhoneApp* entry = nullptr;
    bool added = false;
    uint32_t tile_id = id;
    uint32_t clone_label = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        for (auto& app : runtime.phone_apps) {
            if (app.active && app.id == id) {
                entry = &app;
                added = app.added;
                if (app.landed_clone_of != 0u) {
                    tile_id = app.landed_clone_of;
                    clone_label = app.landed_label_hash;
                }
                break;
            }
        }
    }
    if (!entry)
        return VISE_ERR_NOT_FOUND;

    if (added) {
        if (!phone_take_lock(runtime, true))
            return VISE_ERR_UNAVAILABLE;
        struct Removal {
            GameUiRuntime& runtime;
            uint32_t id;
            uint32_t tile_id;
            uint32_t clone_label;
            bool removed = false;
        } call{runtime, id, tile_id, clone_label};
        const auto result = invoke_guarded([](void* user) {
            auto& c = *static_cast<Removal*>(user);
            const uint64_t home = c.runtime.phone_home.load(std::memory_order_acquire);
            c.removed = !home || remove_phone_app(c.runtime, home, c.tile_id, c.clone_label);
            bool focused = false;
            {
                std::lock_guard<std::mutex> guard(c.runtime.phone_mutex);
                focused = c.runtime.phone_focus.id == c.id;
            }
            if (home && c.removed && focused && c.runtime.game.phone_notify_field)
                restore_phone_focus(c.runtime, home);
        }, &call);
        const bool unlocked = phone_take_lock(runtime, false);
        if (result.faulted) {
            disable_phone(runtime, "game ui phone: removing a tile faulted");
            return VISE_ERR_INTERNAL;
        }
        if (!unlocked || !call.removed)
            return VISE_ERR_UNAVAILABLE;
    }

    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (entry->id == id)
            *entry = {};
    }
    return VISE_OK;
}

constexpr uint64_t contacts_all_list_field = 0x40u;  // object header + VM field 0x38 (_allContactsDataList)
constexpr uint64_t contacts_item_source_field = 0x78u; // object header + VM field 0x70 (_itemSourceAllContactsList)
constexpr uint64_t contacts_screen_field = 0x10u;
constexpr uint64_t contacts_all_sheet_field = 0x86u; // object header + VM field 0x7E (_actionSheetVisible)
constexpr uint32_t contacts_max_rows = 512u;

// IUiItemSourceBase offsets (base = IUiItemSourceNative VM object + 0x10).
constexpr uint64_t item_source_slot_count_off = 0x104u;
constexpr uint64_t item_source_slots_off = 0x108u;
constexpr uint64_t item_source_window_start_off = 0x118u;
constexpr uint64_t item_source_selected_off = 0x124u;
constexpr uint64_t item_source_total_count_off = 0x128u;
constexpr uint64_t item_source_slot_stride = 0x30u;
constexpr uint64_t item_source_slot_path_off = 0x18u;
constexpr uint64_t item_source_slot_prefab_off = 0x20u;
constexpr uint32_t item_source_max_slots = 256u;

struct PhoneUiEvent {
    uint32_t type;
    uint32_t index;
    uint32_t hash;
    uint32_t padding;
    uint64_t extra;
};
static_assert(sizeof(PhoneUiEvent) == 24u);
static_assert(offsetof(PhoneUiEvent, hash) == 8u);

uint32_t phone_vm_thread_id() noexcept
{
#if defined(_MSC_VER) && defined(_M_X64)
    const uint64_t tls = __readgsqword(0x58u);
    uint64_t slot = 0u;
    uint64_t context = 0u;
    uint64_t thread = 0u;
    uint32_t id = 0u;
    if (phone_read(tls, slot) && slot && phone_read(slot + 0x1478u, context) &&
        context && phone_read(context + 0x08u, thread) && thread)
        phone_read(thread + 0x348u, id);
    return id;
#else
    return 0u;
#endif
}

struct PhoneContactRoot {
    GameUiRuntime* runtime;
    uint32_t thread;
    uint64_t object = 0u;
};

void resolve_phone_contacts(void* user)
{
    auto& state = *static_cast<PhoneContactRoot*>(user);
    const auto& game = state.runtime->game;
    const uint64_t registry = reinterpret_cast<uint64_t>(game.phone_binding_registry);
    uint32_t groups = 0u;
    uint64_t storage = 0u;
    if (!registry || !phone_read(registry, groups) || groups == 0u || groups > 4096u ||
        (groups & (groups - 1u)) != 0u || !phone_read(registry + 8u, storage) || !storage)
        return;

    // Use the same key mixer and probe order as the binding name table.
    uint32_t hash = phone_contacts_name;
    hash = (hash ^ (hash >> 16u)) * 0x85EBCA6Bu;
    hash = (hash ^ (hash >> 13u)) * 0xC2B2AE35u;
    hash ^= hash >> 16u;
    for (uint32_t probe = 0u; probe < groups; ++probe) {
        const uint32_t index = ((hash >> 7u) + probe) & (groups - 1u);
        const uint64_t group = storage + static_cast<uint64_t>(index) * 0x190u;
        bool has_empty = false;
        for (uint32_t slot = 0u; slot < 16u; ++slot) {
            uint8_t control = 0u;
            phone_read(group + slot, control);
            has_empty = has_empty || control == 0x80u;
            if (control != (hash & 0x7Fu))
                continue;
            const uint64_t entry = group + 0x10u + static_cast<uint64_t>(slot) * 0x18u;
            uint32_t key = 0u;
            if (!phone_read(entry, key) || key != phone_contacts_name)
                continue;

            uint64_t binding = 0u;
            uint32_t handle = 0u;
            uint32_t owner = 0u;
            uint32_t class_id = 0u;
            if (!phone_read(entry + 8u, binding) || !binding ||
                !phone_read(binding + 0x4C0u, handle) ||
                (handle & 0x8000000Fu) != 0x80000002u ||
                !phone_read(binding + 0x4C4u, owner) ||
                (state.thread != 0u && owner != state.thread) ||
                !phone_read(binding + 0x4C8u, class_id) || class_id != phone_contacts_class)
                return;
            const uint64_t object = reinterpret_cast<uint64_t>(game.phone_resolve_ui_handle(handle));
            uint64_t klass = 0u;
            if (object && phone_read(object, klass) && klass &&
                phone_read(klass + 0x18u, class_id) && class_id == phone_contacts_class)
                state.object = object;
            return;
        }
        if (has_empty)
            break;
    }
}

uint64_t phone_contacts_object(GameUiRuntime& runtime, uint32_t thread) noexcept
{
    const uint64_t direct = runtime.phone_contacts_obj.load(std::memory_order_acquire);
    if (direct != 0u) {
        uint64_t klass = 0u;
        uint32_t class_id = 0u;
        if (phone_read(direct, klass) && klass &&
            phone_read(klass + 0x18u, class_id) && class_id == phone_contacts_class)
            return direct;
    }
    const bool mocked_thread =
        runtime.game.phone_vm_thread_id && runtime.game.phone_vm_thread_id != &phone_vm_thread_id;
    if (!runtime.game.phone_resolve_ui_handle || (mocked_thread && !thread) ||
        !phone_take_lock(runtime, true))
        return 0u;
    PhoneContactRoot root{&runtime, thread};
    const auto fault = invoke_guarded(resolve_phone_contacts, &root);
    const bool unlocked = phone_take_lock(runtime, false);
    if (fault.faulted)
        disable_phone(runtime, "game ui phone: resolving the Contacts binding faulted");
    if (!fault.faulted && unlocked && root.object != 0u)
        runtime.phone_contacts_obj.store(root.object, std::memory_order_release);
    return fault.faulted || !unlocked ? 0u : root.object;
}

struct PhoneContactList {
    uint64_t field = 0u;
    uint64_t list = 0u;
    uint64_t storage = 0u;
    uint64_t wrapper_class = 0u;
    uint32_t count = 0u;
    uint32_t changes = 0u;
    uint32_t room = 0u;
};

bool read_phone_contacts_list(uint64_t object, PhoneContactList& list) noexcept
{
    uint32_t screen = 0u;
    uint8_t sheet_open = 0u;
    if (!object || !phone_read(object + contacts_screen_field, screen) ||
        screen != phone_contacts_all_screen ||
        !phone_read(object + contacts_all_sheet_field, sheet_open) || sheet_open != 0u)
        return false;

    list.field = object + contacts_all_list_field;
    uint32_t length = 0u;
    uint32_t wrapper_flags = 0u;
    return phone_read(list.field, list.list) && list.list &&
           phone_read(list.list + phone_list_storage, list.storage) && list.storage &&
           phone_read(list.list + phone_list_count, list.count) &&
           phone_read(list.list + phone_list_changes, list.changes) &&
           phone_read(list.storage + phone_array_length, length) &&
           phone_read(list.storage + phone_array_room, list.room) &&
           list.count <= length && length <= list.room && list.room <= contacts_max_rows &&
           phone_read(list.storage + 0x20u, list.wrapper_class) && list.wrapper_class &&
           phone_read(list.wrapper_class + 0x6Cu, wrapper_flags) &&
           (wrapper_flags & 0x405Cu) == 0u;
}

struct PhoneContactRow {
    uint64_t wrapper = 0u;
    uint64_t object = 0u;
    uint64_t klass = 0u;
    uint32_t id = 0u;
    uint32_t label_hash = 0u;
};

PhoneContactRow phone_contact_row(const PhoneContactList& list, uint32_t index) noexcept
{
    PhoneContactRow row{};
    uint64_t wrapper_class = 0u;
    uint32_t type = 0u;
    uint32_t discriminator = 0u;
    if (index >= list.count ||
        !phone_read(list.storage + phone_array_elements + static_cast<uint64_t>(index) * 8u,
                    row.wrapper) || !row.wrapper ||
        !phone_read(row.wrapper, wrapper_class) || wrapper_class != list.wrapper_class ||
        !phone_read(row.wrapper + phone_wrapper_item, row.object) || !row.object ||
        !phone_read(row.object, row.klass) || !row.klass ||
        !phone_read(row.klass + 0x18u, type) || type != phone_contact_row_class ||
        !phone_read(row.object + 0xCu, discriminator) || discriminator != phone_standard_row ||
        !phone_read(row.object + 8u, row.id) ||
        !phone_read(row.object + 0x10u, row.label_hash))
        return {};
    return row;
}

bool store_phone_reference(const GameUiGame& game, uint64_t field, uint64_t value) noexcept
{
    if (!game.phone_young_base || !game.phone_old_base || !game.phone_cards)
        return false;
    const uint64_t young = *game.phone_young_base;
    const uint64_t old = *game.phone_old_base;
    const uint64_t cards = *game.phone_cards;
    if (!young || !old || !cards)
        return false;

    // Ordinary VM reference store and old-to-young card mark.
    phone_write(field, value);
    if (value >= young && value - young < 0x200000u &&
        field >= old && field - old < 0x1000000u)
        phone_write(cards + ((field - old) >> 9u), uint8_t{1});
    return true;
}

bool grow_phone_contact_list(GameUiRuntime& runtime, uint32_t thread, PhoneContactList& list)
{
    if (list.count < list.room)
        return true;
    if (list.count >= contacts_max_rows)
        return false;
    const uint32_t capacity = std::min(contacts_max_rows, std::max(8u, list.room * 2u));
    const uint64_t element_class = list.wrapper_class;
    const uint64_t storage = reinterpret_cast<uint64_t>(runtime.game.phone_new_array(
        list.count, capacity, reinterpret_cast<void*>(element_class)));
    if (!storage || !read_phone_contacts_list(phone_contacts_object(runtime, thread), list) ||
        element_class != list.wrapper_class)
        return false;
    uint32_t length = 0u;
    uint32_t room = 0u;
    if (!phone_read(storage + phone_array_length, length) || length != list.count ||
        !phone_read(storage + phone_array_room, room) || room != capacity)
        return false;
    for (uint32_t i = 0u; i < list.count; ++i) {
        uint64_t element = 0u;
        phone_read(list.storage + phone_array_elements + static_cast<uint64_t>(i) * 8u, element);
        if (!phone_store_item(runtime, storage, i, reinterpret_cast<void*>(element)))
            return false;
    }
    if (!store_phone_reference(runtime.game, list.list + phone_list_storage, storage))
        return false;
    list.storage = storage;
    list.room = capacity;
    return true;
}

void append_phone_contact(GameUiRuntime& runtime, uint32_t thread, PhoneContactList& list,
                          const PhoneContactRow& source, GameUiRuntime::PhoneContact& entry)
{
    uint64_t wrapper_kind = 0u;
    uint64_t stock_picture = 0u;
    phone_read(source.wrapper + phone_wrapper_word, wrapper_kind);
    phone_read(source.object + 0x18u, stock_picture);
    uint32_t row_flags = 0u;
    if (!phone_read(source.klass + 0x6Cu, row_flags) || (row_flags & 0x405Cu) != 0u ||
        !grow_phone_contact_list(runtime, thread, list))
        return;

    const uint32_t index = list.count;
    const uint64_t wrapper_class = list.wrapper_class;
    void* wrapper = nullptr;
    if (!phone_new_object(runtime, reinterpret_cast<void*>(wrapper_class), wrapper) ||
        !read_phone_contacts_list(phone_contacts_object(runtime, thread), list) ||
        list.wrapper_class != wrapper_class || list.count != index || index >= list.room ||
        !phone_store_item(runtime, list.storage, index, wrapper))
        return;
    phone_write(list.storage + phone_array_length, index + 1u);

    // The list keeps the wrapper rooted while the second allocation can collect.
    void* item = nullptr;
    if (!phone_new_object(runtime, reinterpret_cast<void*>(source.klass), item) ||
        !read_phone_contacts_list(phone_contacts_object(runtime, thread), list) ||
        list.wrapper_class != wrapper_class || list.count != index || index >= list.room)
        return;
    uint64_t rooted_wrapper = 0u;
    uint64_t rooted_class = 0u;
    if (!phone_read(list.storage + phone_array_elements + static_cast<uint64_t>(index) * 8u,
                    rooted_wrapper) || !rooted_wrapper ||
        !phone_read(rooted_wrapper, rooted_class) || rooted_class != wrapper_class)
        return;

    const uint64_t row = reinterpret_cast<uint64_t>(item);
    phone_write(row + 8u, entry.id);
    phone_write(row + 0xCu, phone_standard_row);
    phone_write(row + 0x10u, entry.label_hash);
    phone_write(row + 0x18u, entry.picture_key ? entry.picture_key : stock_picture);
    phone_write(rooted_wrapper + phone_wrapper_word, wrapper_kind);
    if (!store_phone_reference(runtime.game, rooted_wrapper + phone_wrapper_item, row))
        return;
    entry.rendered_label_hash = entry.label_hash;
    runtime.published_phone_contacts[entry.id - GameUiRuntime::first_phone_contact_id] = true;
    phone_write(list.list + phone_list_count, index + 1u);
    phone_write(list.list + phone_list_changes, list.changes + 1u);
    list.count = index + 1u;
    ++list.changes;
    (void)phone_notify_appended(runtime, list.field);
    char line[140] = {};
    std::snprintf(line, sizeof(line), "game ui phone: contact added id=0x%08X count=%u",
                  entry.id, index + 1u);
    report(runtime, line);
}

void remove_phone_contact(GameUiRuntime& runtime, PhoneContactList& list, uint32_t index)
{
    for (uint32_t i = index; i + 1u < list.count; ++i) {
        uint64_t next = 0u;
        phone_read(list.storage + phone_array_elements + static_cast<uint64_t>(i + 1u) * 8u, next);
        if (!phone_store_item(runtime, list.storage, i, reinterpret_cast<void*>(next)))
            return;
    }
    const uint32_t count = list.count - 1u;
    if (!phone_store_item(runtime, list.storage, count, nullptr))
        return;
    phone_write(list.storage + phone_array_length, count);
    phone_write(list.list + phone_list_count, count);
    phone_write(list.list + phone_list_changes, list.changes + 1u);
    list.count = count;
    ++list.changes;
    (void)phone_notify_removed(runtime, list.field, index);
}

void clear_contacts_item_source_state(GameUiRuntime& runtime) noexcept
{
    runtime.phone_contacts_item_source_base.store(0u, std::memory_order_release);
    runtime.phone_contacts_stock_count.store(0u, std::memory_order_release);
    runtime.phone_contacts_total_count.store(0u, std::memory_order_release);
}

uint64_t resolve_contacts_item_source(GameUiRuntime& runtime, uint64_t object) noexcept
{
    if (!object || runtime.image_base == 0u)
        return 0u;
    uint64_t raw = 0u;
    if (!phone_read(object + contacts_item_source_field, raw) || raw == 0u)
        return 0u;
    const uint64_t expected_vt0 = runtime.image_base + phone_item_source_vtable0_rva;
    const uint64_t expected_vt1 = runtime.image_base + phone_item_source_vtable1_rva;
    const auto matches = [expected_vt0, expected_vt1](uint64_t candidate) noexcept -> bool {
        uint64_t vt0 = 0u;
        uint64_t vt1 = 0u;
        return phone_read(candidate + 0x08u, vt0) && vt0 == expected_vt0 &&
               phone_read(candidate + 0x10u, vt1) && vt1 == expected_vt1;
    };
    if (matches(raw))
        return raw + 0x10u;
    uint64_t inner = 0u;
    if (phone_read(raw + 0x08u, inner) && inner != 0u && matches(inner))
        return inner + 0x10u;

    static std::atomic<uint64_t> last_mismatch{0u};
    if (last_mismatch.exchange(raw) != raw) {
        uint64_t w0 = 0u;
        uint64_t w1 = 0u;
        uint64_t w2 = 0u;
        phone_read(raw + 0x00u, w0);
        phone_read(raw + 0x08u, w1);
        phone_read(raw + 0x10u, w2);
        char line[220] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: item source vtable mismatch raw=%p w0=%p w1=%p w2=%p",
                      reinterpret_cast<void*>(static_cast<uintptr_t>(raw)),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(w0)),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(w1)),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(w2)));
        report(runtime, line);
    }
    return 0u;
}

uint32_t cache_item_source_prefab(GameUiRuntime& runtime, uint64_t base, uint32_t max_scan) noexcept
{
    uint32_t slot_count = 0u;
    uint64_t slots = 0u;
    if (phone_read(base + item_source_slot_count_off, slot_count) &&
        phone_read(base + item_source_slots_off, slots) && slots != 0u &&
        slot_count > 0u && slot_count <= item_source_max_slots) {
        const uint32_t limit = std::min(slot_count, max_scan);
        for (uint32_t i = 0u; i < limit; ++i) {
            const uint64_t slot = slots + static_cast<uint64_t>(i) * item_source_slot_stride;
            uint64_t path_ptr = 0u;
            uint32_t prefab = 0u;
            if (phone_read(slot + item_source_slot_path_off, path_ptr) && path_ptr != 0u &&
                phone_read(slot + item_source_slot_prefab_off, prefab) && prefab != 0u) {
                runtime.phone_contacts_row_prefab.store(prefab, std::memory_order_release);
                return prefab;
            }
        }
    }
    return runtime.phone_contacts_row_prefab.load(std::memory_order_acquire);
}

struct PendingItemSourceReset {
    uint64_t src_plus_8 = 0u;
    uint32_t new_count = 0u;
    int32_t scroll_mode = -1;
};

void sync_contacts_item_source(
    GameUiRuntime& runtime,
    uint64_t object,
    const PhoneContactList& list,
    PendingItemSourceReset& out_reset) noexcept
{
    if (!runtime.phone_item_source_ready.load(std::memory_order_acquire) ||
        !runtime.game.phone_item_source_reset)
        return;

    uint32_t stock_count = list.count;
    for (uint32_t i = 0u; i < list.count; ++i) {
        const auto row = phone_contact_row(list, i);
        if (row.object &&
            row.id - GameUiRuntime::first_phone_contact_id < GameUiRuntime::phone_contact_id_count) {
            stock_count = i;
            break;
        }
    }
    const uint64_t base = resolve_contacts_item_source(runtime, object);
    if (base == 0u) {
        clear_contacts_item_source_state(runtime);
        return;
    }

    const uint32_t prefab = cache_item_source_prefab(runtime, base, std::max(stock_count, 1u));
    runtime.phone_contacts_stock_count.store(stock_count, std::memory_order_release);
    runtime.phone_contacts_total_count.store(list.count, std::memory_order_release);
    runtime.phone_contacts_item_source_base.store(base, std::memory_order_release);

    uint32_t cur_total = 0u;
    if (!phone_read(base + item_source_total_count_off, cur_total) || cur_total == list.count)
        return;

    int32_t cur_selected = -1;
    (void)phone_read(base + item_source_selected_off, cur_selected);
    const int32_t scroll_mode =
        (cur_selected >= 0 && cur_selected < static_cast<int32_t>(list.count)) ? cur_selected : -1;
    out_reset = {base - 8u, list.count, scroll_mode};
    char line[200] = {};
    std::snprintf(line, sizeof(line),
                  "game ui phone: item source sync base=%p cur=%u want=%u stock=%u prefab=0x%08X sel=%d",
                  reinterpret_cast<void*>(static_cast<uintptr_t>(base)),
                  cur_total, list.count, stock_count, prefab, scroll_mode);
    report(runtime, line);
}

void update_phone_contacts(GameUiRuntime& runtime, uint32_t thread, PhoneContactList& list)
{
    PhoneContactRow source{};
    for (uint32_t i = 0u; i < list.count; ++i) {
        const auto row = phone_contact_row(list, i);
        if (row.object &&
            row.id - GameUiRuntime::first_phone_contact_id >= GameUiRuntime::phone_contact_id_count)
            source = row;
    }
    for (auto& entry : runtime.phone_contacts) {
        if (!entry.id)
            continue;
        uint32_t index = 0u;
        PhoneContactRow row{};
        for (; index < list.count; ++index) {
            row = phone_contact_row(list, index);
            if (row.object && row.id == entry.id)
                break;
        }
        const bool ours = index < list.count && row.label_hash == entry.rendered_label_hash &&
                          entry.rendered_label_hash != 0u;
        if (!entry.active) {
            if (ours)
                remove_phone_contact(runtime, list, index);
            entry = {};
            return;
        }
        if (index == list.count) {
            if (source.object) {
                append_phone_contact(runtime, thread, list, source, entry);
            } else {
                static std::atomic<uint32_t> last_empty{0xFFFFFFFFu};
                if (last_empty.exchange(list.count) != list.count) {
                    char line[140] = {};
                    std::snprintf(line, sizeof(line),
                                  "game ui phone: contacts list count=%u room=%u has no stock row template",
                                  list.count, list.room);
                    report(runtime, line);
                }
            }
            return;
        }
        if (!ours)
            continue; // the stock list already owns this identifier

        uint64_t current_picture = 0u;
        uint64_t stock_picture = 0x54632661C87478B8u;
        phone_read(row.object + 0x18u, current_picture);
        if (source.object)
            phone_read(source.object + 0x18u, stock_picture);
        const uint64_t wanted_picture = entry.picture_key ? entry.picture_key : stock_picture;
        if (row.label_hash != entry.label_hash || current_picture != wanted_picture) {
            phone_write(row.object + 0x10u, entry.label_hash);
            phone_write(row.object + 0x18u, wanted_picture);
            entry.rendered_label_hash = entry.label_hash;
            (void)phone_notify_field(runtime, row.object + 0x10u);
            const auto refreshed = phone_contacts_object(runtime, thread);
            if (read_phone_contacts_list(refreshed, list)) {
                const auto updated = phone_contact_row(list, index);
                if (updated.object && updated.id == entry.id)
                    (void)phone_notify_field(runtime, updated.object + 0x18u);
            }
            return;
        }
    }
}

struct PhoneContactPeek {
    GameUiRuntime* runtime;
    void* cell;
    uint64_t record = 0u;
    uint64_t result = 0u;
    PendingItemSourceReset pending_reset{};
};

void read_phone_peek_args(void* user)
{
    auto& call = *static_cast<PhoneContactPeek*>(user);
    uint64_t args[2]{};
    if (!phone_cell_args(call.cell, args, 2u) ||
        static_cast<uint32_t>(args[0]) != phone_event_channel || !args[1])
        return;
    call.record = args[1];
    phone_read(reinterpret_cast<uint64_t>(call.cell) + 8u, call.result);
}

void phone_contact_peek_checked(void* user)
{
    auto& call = *static_cast<PhoneContactPeek*>(user);
    auto& runtime = *call.runtime;
    uint64_t has_event = 0u;
    if (!phone_read(call.result, has_event) || has_event > 1u)
        return;
    PhoneUiEvent event{};
    if (has_event) {
        if (!phone_read(call.record, event))
            return;
        if (event.type != phone_event_select) {
            const uint32_t maybe_ours = event.hash - GameUiRuntime::first_phone_contact_id;
            if (maybe_ours < GameUiRuntime::phone_contact_id_count &&
                runtime.published_phone_contacts[maybe_ours]) {
                static std::atomic<uint64_t> last_ev{0u};
                const uint64_t ev_key = (static_cast<uint64_t>(event.type) << 32u) | event.hash;
                if (last_ev.exchange(ev_key) != ev_key) {
                    char line[160] = {};
                    std::snprintf(line, sizeof(line),
                                  "game ui phone: contact event type=0x%08X index=%u hash=0x%08X",
                                  event.type, event.index, event.hash);
                    report(runtime, line);
                }
            }
            return;
        }
    }

    // Preserve the queue's pop ownership even for a queued press on a row
    // whose mod has just unloaded. Published IDs are never reused.
    if (has_event) {
        const uint32_t published = event.hash - GameUiRuntime::first_phone_contact_id;
        if (published >= GameUiRuntime::phone_contact_id_count ||
            !runtime.published_phone_contacts[published])
            return;
        phone_write(call.record, uint32_t{0});
    }
    if (runtime.phone_disabled.load(std::memory_order_acquire))
        return;
    const bool has_direct = runtime.phone_contacts_obj.load(std::memory_order_acquire) != 0u;
    const uint32_t thread =
        (!has_direct && runtime.game.phone_vm_thread_id &&
         runtime.game.phone_vm_thread_id != &phone_vm_thread_id)
            ? runtime.game.phone_vm_thread_id()
            : 0u;
    const auto object = phone_contacts_object(runtime, thread);
    if (object == 0u)
        return;
    PhoneContactList list{};
    if (!read_phone_contacts_list(object, list)) {
        uint32_t screen = 0u;
        uint8_t sheet = 0u;
        phone_read(object + contacts_screen_field, screen);
        phone_read(object + contacts_all_sheet_field, sheet);
        if (screen != phone_contacts_all_screen)
            clear_contacts_item_source_state(runtime);
        static std::atomic<uint64_t> last_state{0u};
        const uint64_t key = (static_cast<uint64_t>(screen) << 8u) | sheet;
        if (last_state.exchange(key) != key) {
            uint64_t all_list_ptr = 0u;
            uint64_t item_src_ptr = 0u;
            uint32_t all_count = 0u;
            phone_read(object + contacts_all_list_field, all_list_ptr);
            phone_read(object + contacts_item_source_field, item_src_ptr);
            if (all_list_ptr)
                phone_read(all_list_ptr + phone_list_count, all_count);
            char line[220] = {};
            std::snprintf(line, sizeof(line),
                          "game ui phone: contacts state obj=%p screen=0x%08X sheet=%u all=%p(n=%u) src=%p",
                          reinterpret_cast<void*>(static_cast<uintptr_t>(object)),
                          screen, static_cast<unsigned>(sheet),
                          reinterpret_cast<void*>(static_cast<uintptr_t>(all_list_ptr)),
                          all_count,
                          reinterpret_cast<void*>(static_cast<uintptr_t>(item_src_ptr)));
            report(runtime, line);
        }
        return;
    }
    if (!has_event) {
        update_phone_contacts(runtime, thread, list);
        const auto live_object = phone_contacts_object(runtime, thread);
        PhoneContactList synced_list{};
        if (live_object && read_phone_contacts_list(live_object, synced_list))
            sync_contacts_item_source(runtime, live_object, synced_list, call.pending_reset);
        return;
    }

    const auto it = std::find_if(runtime.phone_contacts.begin(), runtime.phone_contacts.end(),
                                 [&](const auto& entry) {
                                     return entry.active && entry.id == event.hash;
                                 });
    if (it == runtime.phone_contacts.end())
        return;
    auto row = phone_contact_row(list, event.index);
    if (row.id != it->id || row.label_hash != it->rendered_label_hash) {
        row = {};
        for (uint32_t i = 0u; i < list.count; ++i) {
            const auto cand = phone_contact_row(list, i);
            if (cand.object && cand.id == it->id && cand.label_hash == it->rendered_label_hash) {
                row = cand;
                break;
            }
        }
    }
    if (row.id != it->id || row.label_hash != it->rendered_label_hash)
        return;
    if (it->pending_calls != UINT32_MAX)
        ++it->pending_calls;
    char line[140] = {};
    std::snprintf(line, sizeof(line), "game ui phone: contact selected id=0x%08X index=%u",
                  it->id, event.index);
    report(runtime, line);
}

vise_status_t save_blob_status(SaveBlobStatus status) noexcept
{
    switch (status) {
    case SaveBlobStatus::ok:
        return VISE_OK;
    case SaveBlobStatus::bad_name:
    case SaveBlobStatus::too_large:
        return VISE_ERR_INVALID_ARG;
    case SaveBlobStatus::too_many:
        return VISE_ERR_OUT_OF_MEMORY;
    case SaveBlobStatus::stale:
        return VISE_ERR_NOT_FOUND;
    }
    return VISE_ERR_INTERNAL;
}

vise_status_t VISE_CALL api_save_data_get(void* ctx, const char* name, uint64_t* out_generation,
                                          char* buffer, uint32_t capacity, uint32_t* out_size,
                                          int32_t* out_present) noexcept
{
    if (!ctx || !name || !out_generation || !out_size || !out_present || (!buffer && capacity != 0u))
        return VISE_ERR_INVALID_ARG;
    if (!save_blob_installed())
        return VISE_ERR_UNAVAILABLE;
    try {
        std::string data;
        bool present = false;
        bool known = false;
        uint64_t generation = 0u;
        const SaveBlobStatus status = save_blob_current(name, generation, data, present, known);
        if (status != SaveBlobStatus::ok)
            return save_blob_status(status);
        *out_generation = generation;
        *out_size = static_cast<uint32_t>(data.size());
        *out_present = !known ? -1 : (present ? 1 : 0);
        if (data.size() > capacity)
            return VISE_ERR_OUT_OF_MEMORY;
        if (!data.empty())
            std::memcpy(buffer, data.data(), data.size());
        return VISE_OK;
    } catch (...) {
        return VISE_ERR_OUT_OF_MEMORY;
    }
}

vise_status_t VISE_CALL api_save_data_set(void* ctx, const char* name, uint64_t generation,
                                          const char* data, uint32_t size) noexcept
{
    if (!ctx || !name || (!data && size != 0u) || size > save_blob_max_bytes)
        return VISE_ERR_INVALID_ARG;
    if (!save_blob_installed())
        return VISE_ERR_UNAVAILABLE;
    try {
        return save_blob_status(save_blob_set(name, generation, data, size));
    } catch (...) {
        return VISE_ERR_OUT_OF_MEMORY;
    }
}

// ---------------------------------------------------------------------------
// Table entry points. Unimplemented surfaces answer VISE_ERR_NOT_SUPPORTED
// with their API shape in place, so a script can rely on the table existing.
// ---------------------------------------------------------------------------

vise_status_t VISE_CALL api_status(void* ctx, const char** out_text) noexcept
{
    if (!out_text)
        return VISE_ERR_INVALID_ARG;
    *out_text = nullptr;
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    const bool map_off = runtime->map_disabled.load(std::memory_order_acquire);
    const bool sprites_off = runtime->map_sprites_disabled.load(std::memory_order_acquire) ||
                             runtime->picture_disabled.load(std::memory_order_acquire);
    if (map_off && sprites_off)
        *out_text = runtime->status_text_map_both_off.data();
    else if (map_off)
        *out_text = runtime->status_text_map_off.data();
    else if (sprites_off)
        *out_text = runtime->status_text_sprites_off.data();
    else
        *out_text = runtime->status_text.data();
    return VISE_OK;
}

vise_status_t VISE_CALL api_notice_show(
    void* ctx,
    int32_t kind,
    const char* title,
    const char* body,
    uint64_t picture_key,
    float seconds,
    const char* const* answers,
    uint32_t answer_count,
    uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return notice_show_impl(*runtime, kind, title, body, picture_key, seconds, answers,
                            answer_count, out_id);
}

vise_status_t VISE_CALL api_hud_show(
    void* ctx,
    int32_t type,
    const char* title,
    const char* body,
    uint64_t picture_key,
    float seconds,
    const char* const* answers,
    uint32_t answer_count,
    uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return hud_show_impl(*runtime, type, title, body, picture_key, seconds, answers,
                         answer_count, out_id);
}

vise_status_t VISE_CALL api_hud_poll(
    void* ctx,
    uint32_t id,
    int32_t* out_answer) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? hud_poll_impl(*runtime, id, out_answer) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_notice_cancel(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? notice_cancel_impl(*runtime, id) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_prompt_show(void* ctx, const char* desc, uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return prompt_show_impl(*runtime, desc, out_id);
}

vise_status_t VISE_CALL api_prompt_pressed(
    void* ctx,
    uint32_t id,
    int32_t* out_pressed) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return prompt_pressed_impl(*runtime, id, out_pressed);
}

vise_status_t VISE_CALL api_prompt_hide(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? prompt_hide_impl(*runtime, id) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_group_show(
    void* ctx,
    const char* heading,
    const char* const* choices,
    uint32_t choice_count,
    uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return group_show_impl(*runtime, heading, choices, choice_count, out_id);
}

vise_status_t VISE_CALL api_group_poll(
    void* ctx,
    uint32_t id,
    int32_t* out_choice) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? group_poll_impl(*runtime, id, out_choice) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_group_close(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? group_close_impl(*runtime, id) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_page_show(
    void* ctx,
    const char* heading,
    const char* body,
    const char* const* buttons,
    uint32_t button_count,
    uint32_t priority,
    uint32_t background,
    uint64_t* out_handle) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return page_show_impl(*runtime, heading, body, buttons, button_count, priority, background,
                          out_handle);
}

vise_status_t VISE_CALL api_page_close(void* ctx, uint64_t handle) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? page_close_impl(*runtime, handle) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_page_update(
    void* ctx,
    uint64_t handle,
    const char* heading,
    const char* body) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? page_update_impl(*runtime, handle, heading, body) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_page_update_buttons(
    void* ctx, uint64_t handle, const char* heading, const char* body,
    const char* const* buttons, uint32_t count) noexcept
{
    if (!ctx || !buttons)
        return VISE_ERR_INVALID_ARG;
    return page_update_impl(*static_cast<GameUiRuntime*>(ctx), handle, heading, body, buttons, count);
}

vise_status_t VISE_CALL api_page_poll(
    void* ctx,
    uint64_t handle,
    int32_t* out_slot) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? page_poll_impl(*runtime, handle, out_slot) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_phone_app_add(
    void* ctx, const char* name, const char* label, uint64_t icon_key, uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return phone_app_add_impl(*runtime, name, label, icon_key, 0u, out_id);
}

vise_status_t VISE_CALL api_phone_app_add_clone(
    void* ctx, const char* name, const char* label, uint64_t icon_key, uint32_t stock_id,
    uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return phone_app_add_impl(*runtime, name, label, icon_key, stock_id, out_id);
}

vise_status_t VISE_CALL api_phone_app_lock(void* ctx, uint32_t id, int32_t locked) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || id == 0u)
        return VISE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> guard(runtime->phone_mutex);
    for (auto& app : runtime->phone_apps) {
        if (app.active && app.id == id) {
            app.locked = locked != 0;
            return VISE_OK;
        }
    }
    return VISE_ERR_NOT_FOUND;
}

vise_status_t VISE_CALL api_phone_app_remove(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? phone_app_remove_impl(*runtime, id) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_phone_app_poll(void* ctx, uint32_t id, uint32_t* out) noexcept
{
    if (!out)
        return VISE_ERR_INVALID_ARG;
    *out = 0u;
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime->phone_events_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;
    if (runtime->phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    std::lock_guard<std::mutex> guard(runtime->phone_mutex);
    for (auto& app : runtime->phone_apps) {
        if (app.active && app.id == id) {
            if (app.pending_launches != 0u) {
                --app.pending_launches;
                *out = id;
            }
            return VISE_OK;
        }
    }
    return VISE_ERR_NOT_FOUND;
}

vise_status_t VISE_CALL api_phone_contact_add(
    void* ctx, uint32_t id, const char* name, const char* subtitle, uint64_t picture_key,
    uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    std::string name_text;
    std::string subtitle_text;
    if (!ctx || !read_text(name, name_text) || name_text.empty() ||
        !read_text(subtitle, subtitle_text))
        return VISE_ERR_INVALID_ARG;
    auto& runtime = *static_cast<GameUiRuntime*>(ctx);
    if (!runtime.phone_contacts_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;
    if (runtime.phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    std::lock_guard<std::mutex> guard(runtime.phone_mutex);
    auto it = std::find_if(runtime.phone_contacts.begin(), runtime.phone_contacts.end(),
                           [id](const auto& entry) {
                               return entry.id == id && (id == 0u || entry.active);
                           });
    if (it == runtime.phone_contacts.end())
        return id == 0u ? VISE_ERR_OUT_OF_MEMORY : VISE_ERR_NOT_FOUND;
    if (id == 0u && runtime.next_phone_contact_id - GameUiRuntime::first_phone_contact_id >=
                       GameUiRuntime::phone_contact_id_count)
        return VISE_ERR_OUT_OF_MEMORY;
    const uint32_t label = TextHook::instance().add(name_text);
    if (!label)
        return VISE_ERR_OUT_OF_MEMORY;
    if (id == 0u)
        it->id = runtime.next_phone_contact_id++;
    it->label_hash = label;
    it->picture_key = picture_key;
    it->active = true;
    *out_id = it->id;
    {
        char line[160] = {};
        std::snprintf(line, sizeof(line), "game ui phone: contact registered id=0x%08X name=%s",
                      it->id, name_text.c_str());
        report(runtime, line);
    }
    return VISE_OK;
}

vise_status_t VISE_CALL api_phone_contact_remove(void* ctx, uint32_t id) noexcept
{
    if (!ctx || !id)
        return VISE_ERR_INVALID_ARG;
    auto& runtime = *static_cast<GameUiRuntime*>(ctx);
    if (!runtime.phone_contacts_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;
    std::lock_guard<std::mutex> guard(runtime.phone_mutex);
    for (auto& entry : runtime.phone_contacts) {
        if (entry.id != id || !entry.active)
            continue;
        entry.pending_calls = 0u;
        entry.active = false;
        if (!entry.rendered_label_hash)
            entry = {};
        return VISE_OK;
    }
    return VISE_ERR_NOT_FOUND;
}

vise_status_t VISE_CALL api_phone_contact_poll(
    void* ctx, uint32_t id, uint32_t* out_called_id) noexcept
{
    if (!out_called_id)
        return VISE_ERR_INVALID_ARG;
    *out_called_id = 0u;
    if (!ctx || !id)
        return VISE_ERR_INVALID_ARG;
    auto& runtime = *static_cast<GameUiRuntime*>(ctx);
    if (!runtime.phone_contacts_ready.load(std::memory_order_acquire))
        return VISE_ERR_NOT_SUPPORTED;
    if (runtime.phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    std::lock_guard<std::mutex> guard(runtime.phone_mutex);
    for (auto& entry : runtime.phone_contacts) {
        if (entry.id != id || !entry.active)
            continue;
        if (entry.pending_calls) {
            --entry.pending_calls;
            *out_called_id = id;
        }
        return VISE_OK;
    }
    return VISE_ERR_NOT_FOUND;
}

vise_status_t VISE_CALL api_phone_reminder_add(
    void* ctx, const char* title, const char* body, uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    std::string title_text;
    std::string body_text;
    if (!ctx || !title || !body || !read_text(title, title_text) || title_text.empty() ||
        !read_text(body, body_text) || body_text.empty())
        return VISE_ERR_INVALID_ARG;
    return VISE_ERR_NOT_SUPPORTED;
}

vise_status_t VISE_CALL api_phone_message_send(
    void* ctx, const char* thread, const char* body, uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    std::string thread_text;
    std::string body_text;
    if (!ctx || !thread || !body || !read_text(thread, thread_text) || thread_text.empty() ||
        !read_text(body, body_text) || body_text.empty())
        return VISE_ERR_INVALID_ARG;
    return VISE_ERR_NOT_SUPPORTED;
}

vise_status_t VISE_CALL api_phone_feed_post(
    void* ctx, const char* title, const char* body, uint64_t, uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    std::string title_text;
    std::string body_text;
    if (!ctx || !title || !read_text(title, title_text) || title_text.empty() ||
        !read_text(body, body_text))
        return VISE_ERR_INVALID_ARG;
    return VISE_ERR_NOT_SUPPORTED;
}

vise_status_t VISE_CALL api_phone_wallpaper_set(void* ctx, uint64_t picture_key) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return phone_wallpaper_set_impl(*runtime, picture_key);
}

vise_status_t VISE_CALL api_phone_picture_set(void* ctx, uint64_t picture_key) noexcept
{
    if (!ctx || picture_key == 0u)
        return VISE_ERR_INVALID_ARG;
    return VISE_ERR_NOT_SUPPORTED;
}

vise_status_t VISE_CALL api_phone_is_open(void* ctx, int32_t* out_open) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || !out_open)
        return VISE_ERR_INVALID_ARG;
    *out_open = (runtime->phone_home.load(std::memory_order_acquire) != 0u) ? 1 : 0;
    return VISE_OK;
}

// ---------------------------------------------------------------------------
// Native UiCallScreen (0xDD4396C6, class 0x15D17818) phone call support.
// ---------------------------------------------------------------------------

void phone_call_sync_atomics_locked(GameUiRuntime& runtime) noexcept
{
    runtime.phone_call_live_state.store(runtime.phone_call.state, std::memory_order_release);
    runtime.phone_call_live_id.store(runtime.phone_call.id, std::memory_order_release);
    runtime.phone_call_live_applied.store(runtime.phone_call.applied ? 1u : 0u,
                                          std::memory_order_release);
    if (runtime.phone_call.id != 0u)
        runtime.phone_call_live_on_call.store(runtime.phone_call.is_on_call ? 1u : 0u,
                                              std::memory_order_release);
}

bool phone_call_screen_class_ok(uint64_t screen) noexcept
{
    if (screen < 0x10008ull)
        return false;
    uint64_t klass = 0u;
    uint32_t class_id = 0u;
    return phone_read(screen - 8u, klass) && klass != 0u &&
           phone_read(klass + 0x18u, class_id) && class_id == phone_call_screen_class;
}

struct PhoneCallBindingLookup {
    GameUiRuntime* runtime = nullptr;
    uint64_t object = 0u;
};

void resolve_phone_call_binding(void* user)
{
    auto& state = *static_cast<PhoneCallBindingLookup*>(user);
    const auto& game = state.runtime->game;
    const uint64_t registry = reinterpret_cast<uint64_t>(game.phone_binding_registry);
    uint32_t groups = 0u;
    uint64_t storage = 0u;
    if (!registry || !phone_read(registry, groups) || groups == 0u || groups > 4096u ||
        (groups & (groups - 1u)) != 0u || !phone_read(registry + 8u, storage) || !storage)
        return;

    uint32_t hash = phone_call_screen_name;
    hash = (hash ^ (hash >> 16u)) * 0x85EBCA6Bu;
    hash = (hash ^ (hash >> 13u)) * 0xC2B2AE35u;
    hash ^= hash >> 16u;
    for (uint32_t probe = 0u; probe < groups; ++probe) {
        const uint32_t index = ((hash >> 7u) + probe) & (groups - 1u);
        const uint64_t group = storage + static_cast<uint64_t>(index) * 0x190u;
        bool has_empty = false;
        for (uint32_t slot = 0u; slot < 16u; ++slot) {
            uint8_t control = 0u;
            phone_read(group + slot, control);
            has_empty = has_empty || control == 0x80u;
            if (control != (hash & 0x7Fu))
                continue;
            const uint64_t entry = group + 0x10u + static_cast<uint64_t>(slot) * 0x18u;
            uint32_t key = 0u;
            if (!phone_read(entry, key) || key != phone_call_screen_name)
                continue;

            uint64_t binding = 0u;
            uint32_t handle = 0u;
            uint32_t class_id = 0u;
            if (!phone_read(entry + 8u, binding) || !binding ||
                !phone_read(binding + 0x4C0u, handle) ||
                (handle & 0x8000000Fu) != 0x80000002u ||
                !phone_read(binding + 0x4C8u, class_id) || class_id != phone_call_screen_class)
                return;
            const uint64_t object =
                reinterpret_cast<uint64_t>(game.phone_resolve_ui_handle(handle));
            uint64_t klass = 0u;
            if (object && phone_read(object, klass) && klass &&
                phone_read(klass + 0x18u, class_id) && class_id == phone_call_screen_class)
                state.object = object;
            return;
        }
        if (has_empty)
            break;
    }
}

uint64_t phone_call_resolve_screen(GameUiRuntime& runtime) noexcept
{
    const uint64_t direct = runtime.phone_call_screen.load(std::memory_order_acquire);
    if (direct != 0u) {
        struct VerifyCall {
            uint64_t screen = 0u;
            bool ok = false;
        } verify{direct, false};
        const auto fault = invoke_guarded(
            [](void* user) {
                auto& c = *static_cast<VerifyCall*>(user);
                c.ok = phone_call_screen_class_ok(c.screen);
            },
            &verify);
        if (fault.faulted) {
            runtime.phone_call_screen.store(0u, std::memory_order_release);
            disable_phone(runtime, "game ui phone: verifying UiCallScreen faulted");
            return 0u;
        }
        if (verify.ok)
            return direct;
        runtime.phone_call_screen.store(0u, std::memory_order_release);
    }

    if (!runtime.game.phone_binding_registry || !runtime.game.phone_resolve_ui_handle ||
        !phone_take_lock(runtime, true))
        return 0u;
    PhoneCallBindingLookup lookup{&runtime, 0u};
    const auto fault = invoke_guarded(resolve_phone_call_binding, &lookup);
    const bool unlocked = phone_take_lock(runtime, false);
    if (fault.faulted) {
        disable_phone(runtime, "game ui phone: resolving UiCallScreen binding faulted");
        return 0u;
    }
    if (!unlocked || lookup.object == 0u)
        return 0u;
    const uint64_t screen = lookup.object + 8u;
    runtime.phone_call_screen.store(screen, std::memory_order_release);
    return screen;
}

// Writes one 32-bit label field on UiCallScreen only when the 8-byte slot
// holds a raw 32-bit label hash (upper 32 bits == 0). Refuses to overwrite a
// 64-bit GC-managed heap reference so the collector is never corrupted.
bool phone_call_write_label_field(
    GameUiRuntime& runtime,
    uint64_t field,
    uint32_t wanted_hash,
    bool& saved_valid,
    uint32_t& saved_value,
    bool& out_heap_ref_blocked) noexcept
{
    uint64_t raw = 0u;
    if (!phone_read(field, raw))
        return false;
    if (raw > 0xFFFFFFFFull) {
        out_heap_ref_blocked = true;
        return false;
    }
    const auto current = static_cast<uint32_t>(raw);
    if (!saved_valid) {
        saved_value = current;
        saved_valid = true;
    }
    if (current == wanted_hash)
        return true;
    if (!phone_write(field, wanted_hash))
        return false;
    return phone_notify_field(runtime, field);
}

struct PhoneCallApplyResult {
    bool class_valid = false;
    bool applied_any = false;
    bool label_ref_blocked = false;
    bool notify_failed = false;
};

PhoneCallApplyResult phone_call_apply_unchecked(
    GameUiRuntime& runtime,
    uint64_t screen,
    GameUiRuntime::PhoneCallState& call_state) noexcept
{
    PhoneCallApplyResult res{};
    if (!phone_call_screen_class_ok(screen))
        return res;
    res.class_valid = true;

    if (call_state.caller_label_hash != 0u) {
        bool blocked = false;
        if (phone_call_write_label_field(runtime, screen + phone_call_field_caller_name,
                                         call_state.caller_label_hash,
                                         call_state.saved_caller_valid,
                                         call_state.saved_caller_label, blocked)) {
            res.applied_any = true;
        } else if (blocked) {
            res.label_ref_blocked = true;
        } else {
            res.notify_failed = true;
        }
    }

    if (call_state.status_label_hash != 0u) {
        bool blocked = false;
        if (phone_call_write_label_field(runtime, screen + phone_call_field_status,
                                         call_state.status_label_hash,
                                         call_state.saved_status_valid,
                                         call_state.saved_status_label, blocked)) {
            res.applied_any = true;
        } else if (blocked) {
            res.label_ref_blocked = true;
        } else {
            res.notify_failed = true;
        }
    }

    if (call_state.icon_key != 0u) {
        const uint64_t field = screen + phone_call_field_icon;
        uint64_t cur = 0u;
        if (phone_read(field, cur)) {
            if (!call_state.saved_icon_valid) {
                call_state.saved_icon_key = cur;
                call_state.saved_icon_valid = true;
            }
            if (cur == call_state.icon_key ||
                (phone_write(field, call_state.icon_key) && phone_notify_field(runtime, field))) {
                res.applied_any = true;
            } else {
                res.notify_failed = true;
            }
        }
    }

    if (call_state.background_key != 0u) {
        const uint64_t field = screen + phone_call_field_background;
        uint64_t cur = 0u;
        if (phone_read(field, cur)) {
            if (!call_state.saved_background_valid) {
                call_state.saved_background_key = cur;
                call_state.saved_background_valid = true;
            }
            if (cur == call_state.background_key ||
                (phone_write(field, call_state.background_key) &&
                 phone_notify_field(runtime, field))) {
                res.applied_any = true;
            } else {
                res.notify_failed = true;
            }
        }
    }

    {
        const uint64_t field = screen + phone_call_field_is_on_call;
        uint8_t cur = 0u;
        if (phone_read(field, cur) && cur <= 1u) {
            if (!call_state.saved_on_call_valid) {
                call_state.saved_on_call = cur;
                call_state.saved_on_call_valid = true;
            }
            if (cur == call_state.is_on_call ||
                (phone_write(field, call_state.is_on_call) && phone_notify_field(runtime, field))) {
                res.applied_any = true;
            } else {
                res.notify_failed = true;
            }
        }
    }

    if (res.label_ref_blocked) {
        static std::atomic<uint64_t> last_warn_screen{0u};
        if (last_warn_screen.exchange(screen) != screen) {
            char line[180] = {};
            std::snprintf(line, sizeof(line),
                          "game ui phone: UiCallScreen %p label slot holds heap ref; skipped raw u32 write",
                          reinterpret_cast<void*>(static_cast<uintptr_t>(screen)));
            report(runtime, line);
        }
    }
    return res;
}

void phone_call_restore_unchecked(
    GameUiRuntime& runtime,
    uint64_t screen,
    const GameUiRuntime::PhoneCallState& prev) noexcept
{
    if (!phone_call_screen_class_ok(screen))
        return;
    if (prev.saved_caller_valid && prev.caller_label_hash != 0u) {
        const uint64_t field = screen + phone_call_field_caller_name;
        uint64_t raw = 0u;
        if (phone_read(field, raw) && raw == prev.caller_label_hash &&
            phone_write(field, prev.saved_caller_label))
            (void)phone_notify_field(runtime, field);
    }
    if (prev.saved_status_valid && prev.status_label_hash != 0u) {
        const uint64_t field = screen + phone_call_field_status;
        uint64_t raw = 0u;
        if (phone_read(field, raw) && raw == prev.status_label_hash &&
            phone_write(field, prev.saved_status_label))
            (void)phone_notify_field(runtime, field);
    }
    if (prev.saved_icon_valid && prev.icon_key != 0u) {
        const uint64_t field = screen + phone_call_field_icon;
        uint64_t cur = 0u;
        if (phone_read(field, cur) && cur == prev.icon_key &&
            phone_write(field, prev.saved_icon_key))
            (void)phone_notify_field(runtime, field);
    }
    if (prev.saved_background_valid && prev.background_key != 0u) {
        const uint64_t field = screen + phone_call_field_background;
        uint64_t cur = 0u;
        if (phone_read(field, cur) && cur == prev.background_key &&
            phone_write(field, prev.saved_background_key))
            (void)phone_notify_field(runtime, field);
    }
    if (prev.saved_on_call_valid) {
        const uint64_t field = screen + phone_call_field_is_on_call;
        uint8_t cur = 0u;
        if (phone_read(field, cur) && cur == prev.is_on_call &&
            phone_write(field, prev.saved_on_call)) {
            (void)phone_notify_field(runtime, field);
            runtime.phone_call_live_on_call.store(prev.saved_on_call ? 1u : 0u,
                                                  std::memory_order_release);
        }
    }
}

void phone_call_on_register(GameUiRuntime& runtime, uint64_t object) noexcept
{
    const uint64_t screen = object + 8u;
    const uint64_t previous = runtime.phone_call_screen.exchange(screen, std::memory_order_acq_rel);
    if (previous != screen) {
        char line[160] = {};
        std::snprintf(line, sizeof(line), "game ui phone: call screen registered screen=%p",
                      reinterpret_cast<void*>(static_cast<uintptr_t>(screen)));
        report(runtime, line);
    }

    uint8_t live_on_call = 0u;
    if (phone_read(screen + phone_call_field_is_on_call, live_on_call) && live_on_call <= 1u)
        runtime.phone_call_live_on_call.store(live_on_call, std::memory_order_release);

    GameUiRuntime::PhoneCallState snapshot{};
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (runtime.phone_call.id == 0u ||
            (runtime.phone_call.state != VISE_GAMEUI_PHONE_CALL_RINGING &&
             runtime.phone_call.state != VISE_GAMEUI_PHONE_CALL_CONNECTED))
            return;
        if (previous != screen) {
            runtime.phone_call.saved_caller_valid = false;
            runtime.phone_call.saved_status_valid = false;
            runtime.phone_call.saved_icon_valid = false;
            runtime.phone_call.saved_background_valid = false;
            runtime.phone_call.saved_on_call_valid = false;
            runtime.phone_call.applied = false;
        }
        snapshot = runtime.phone_call;
    }

    const auto res = phone_call_apply_unchecked(runtime, screen, snapshot);
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (runtime.phone_call.id == snapshot.id) {
            runtime.phone_call.saved_caller_valid = snapshot.saved_caller_valid;
            runtime.phone_call.saved_status_valid = snapshot.saved_status_valid;
            runtime.phone_call.saved_icon_valid = snapshot.saved_icon_valid;
            runtime.phone_call.saved_background_valid = snapshot.saved_background_valid;
            runtime.phone_call.saved_on_call_valid = snapshot.saved_on_call_valid;
            runtime.phone_call.saved_caller_label = snapshot.saved_caller_label;
            runtime.phone_call.saved_status_label = snapshot.saved_status_label;
            runtime.phone_call.saved_icon_key = snapshot.saved_icon_key;
            runtime.phone_call.saved_background_key = snapshot.saved_background_key;
            runtime.phone_call.saved_on_call = snapshot.saved_on_call;
            runtime.phone_call.applied = res.applied_any;
            phone_call_sync_atomics_locked(runtime);
        }
    }
}

void phone_call_on_unregister(GameUiRuntime& runtime, uint64_t /*object*/) noexcept
{
    runtime.phone_call_screen.store(0u, std::memory_order_release);
    runtime.phone_call_live_on_call.store(0u, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (runtime.phone_call.id != 0u && runtime.phone_call.applied) {
            runtime.phone_call = {};
            runtime.phone_call.state = VISE_GAMEUI_PHONE_CALL_ENDED;
        } else {
            runtime.phone_call.applied = false;
            runtime.phone_call.saved_caller_valid = false;
            runtime.phone_call.saved_status_valid = false;
            runtime.phone_call.saved_icon_valid = false;
            runtime.phone_call.saved_background_valid = false;
            runtime.phone_call.saved_on_call_valid = false;
        }
        phone_call_sync_atomics_locked(runtime);
    }
    report(runtime, "game ui phone: call screen unregistered");
}

bool phone_call_field_written(GameUiRuntime& runtime, uint64_t call_screen, uint64_t field) noexcept
{
    int which = -1;
    if (field == call_screen + phone_call_field_caller_name)
        which = 0;
    else if (field == call_screen + phone_call_field_status)
        which = 1;
    else if (field == call_screen + phone_call_field_icon)
        which = 2;
    else if (field == call_screen + phone_call_field_background)
        which = 3;
    else if (field == call_screen + phone_call_field_is_on_call)
        which = 4;
    if (which < 0)
        return false;

    GameUiRuntime::PhoneCallState snapshot{};
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        snapshot = runtime.phone_call;
    }

    if (snapshot.id == 0u ||
        (snapshot.state != VISE_GAMEUI_PHONE_CALL_RINGING &&
         snapshot.state != VISE_GAMEUI_PHONE_CALL_CONNECTED)) {
        if (which == 4) {
            uint8_t cur = 0u;
            if (phone_read(field, cur) && cur <= 1u)
                runtime.phone_call_live_on_call.store(cur, std::memory_order_release);
        }
        return true;
    }

    if (which == 0 || which == 1) {
        const uint32_t wanted =
            which == 0 ? snapshot.caller_label_hash : snapshot.status_label_hash;
        if (wanted == 0u)
            return true;
        uint64_t raw = 0u;
        if (!phone_read(field, raw) || raw > 0xFFFFFFFFull)
            return true;
        const auto current = static_cast<uint32_t>(raw);
        if (current == wanted)
            return true;
        if (!phone_write(field, wanted))
            return true;
        {
            std::lock_guard<std::mutex> guard(runtime.phone_mutex);
            if (runtime.phone_call.id == snapshot.id) {
                if (which == 0) {
                    runtime.phone_call.saved_caller_label = current;
                    runtime.phone_call.saved_caller_valid = true;
                } else {
                    runtime.phone_call.saved_status_label = current;
                    runtime.phone_call.saved_status_valid = true;
                }
                runtime.phone_call.applied = true;
                phone_call_sync_atomics_locked(runtime);
            }
        }
        (void)phone_notify_field(runtime, field);
        return true;
    }

    if (which == 2 || which == 3) {
        const uint64_t wanted = which == 2 ? snapshot.icon_key : snapshot.background_key;
        if (wanted == 0u)
            return true;
        uint64_t current = 0u;
        if (!phone_read(field, current) || current == wanted || !phone_write(field, wanted))
            return true;
        {
            std::lock_guard<std::mutex> guard(runtime.phone_mutex);
            if (runtime.phone_call.id == snapshot.id) {
                if (which == 2) {
                    runtime.phone_call.saved_icon_key = current;
                    runtime.phone_call.saved_icon_valid = true;
                } else {
                    runtime.phone_call.saved_background_key = current;
                    runtime.phone_call.saved_background_valid = true;
                }
                runtime.phone_call.applied = true;
                phone_call_sync_atomics_locked(runtime);
            }
        }
        (void)phone_notify_field(runtime, field);
        return true;
    }

    uint8_t current = 0u;
    if (!phone_read(field, current) || current > 1u || current == snapshot.is_on_call ||
        !phone_write(field, snapshot.is_on_call))
        return true;
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (runtime.phone_call.id == snapshot.id) {
            runtime.phone_call.saved_on_call = current;
            runtime.phone_call.saved_on_call_valid = true;
            runtime.phone_call.applied = true;
            phone_call_sync_atomics_locked(runtime);
        }
    }
    (void)phone_notify_field(runtime, field);
    return true;
}

bool phone_call_picture_key_ok(GameUiRuntime& runtime, uint64_t key,
                               vise_status_t& out_error) noexcept
{
    if (key == 0u)
        return true;
    uint64_t picture = 0u;
    uint32_t texture_hash = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    if (find_picture_by_key(runtime, key, picture, texture_hash, width, height)) {
        if (!runtime.picture_override.load(std::memory_order_acquire)) {
            out_error = VISE_ERR_NOT_SUPPORTED;
            return false;
        }
        if (width > 512u || height > 512u) {
            out_error = VISE_ERR_INVALID_ARG;
            return false;
        }
    }
    return true;
}

vise_status_t phone_call_apply_live(
    GameUiRuntime& runtime,
    uint64_t screen,
    uint32_t call_id,
    bool& out_applied) noexcept
{
    out_applied = false;
    GameUiRuntime::PhoneCallState snapshot{};
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (runtime.phone_call.id != call_id)
            return VISE_ERR_NOT_FOUND;
        snapshot = runtime.phone_call;
    }

    struct ApplyCall {
        GameUiRuntime* runtime = nullptr;
        uint64_t screen = 0u;
        GameUiRuntime::PhoneCallState state{};
        PhoneCallApplyResult res{};
    } call{&runtime, screen, snapshot, {}};

    const auto fault = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<ApplyCall*>(user);
            c.res = phone_call_apply_unchecked(*c.runtime, c.screen, c.state);
        },
        &call);
    if (fault.faulted) {
        runtime.phone_call_screen.store(0u, std::memory_order_release);
        disable_phone(runtime, "game ui phone: writing UiCallScreen fields faulted");
        return VISE_ERR_INTERNAL;
    }
    if (!call.res.class_valid) {
        runtime.phone_call_screen.store(0u, std::memory_order_release);
        return VISE_ERR_UNAVAILABLE;
    }

    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        if (runtime.phone_call.id == call_id) {
            runtime.phone_call.saved_caller_valid = call.state.saved_caller_valid;
            runtime.phone_call.saved_status_valid = call.state.saved_status_valid;
            runtime.phone_call.saved_icon_valid = call.state.saved_icon_valid;
            runtime.phone_call.saved_background_valid = call.state.saved_background_valid;
            runtime.phone_call.saved_on_call_valid = call.state.saved_on_call_valid;
            runtime.phone_call.saved_caller_label = call.state.saved_caller_label;
            runtime.phone_call.saved_status_label = call.state.saved_status_label;
            runtime.phone_call.saved_icon_key = call.state.saved_icon_key;
            runtime.phone_call.saved_background_key = call.state.saved_background_key;
            runtime.phone_call.saved_on_call = call.state.saved_on_call;
            runtime.phone_call.applied = call.res.applied_any;
            phone_call_sync_atomics_locked(runtime);
        }
    }
    out_applied = call.res.applied_any;
    if (call.res.notify_failed)
        return VISE_ERR_INTERNAL;
    return call.res.applied_any ? VISE_OK : VISE_ERR_NOT_SUPPORTED;
}

vise_status_t VISE_CALL api_phone_call_show(
    void* ctx,
    const char* caller_name,
    const char* status_text,
    uint64_t icon_key,
    uint64_t background_key,
    int32_t initial_state,
    uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    std::string caller;
    std::string status;
    if (!runtime || !caller_name || !read_text(caller_name, caller) || caller.empty() ||
        !read_text(status_text, status) ||
        (initial_state != static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_RINGING) &&
         initial_state != static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED)))
        return VISE_ERR_INVALID_ARG;

    if (!runtime->thread_ready || !runtime->thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime->phone_ready.load(std::memory_order_acquire))
        return runtime->phone_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (runtime->phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    vise_status_t pic_err = VISE_OK;
    if (!phone_call_picture_key_ok(*runtime, icon_key, pic_err) ||
        !phone_call_picture_key_ok(*runtime, background_key, pic_err))
        return pic_err;

    const uint32_t caller_hash = TextHook::instance().add(caller);
    if (caller_hash == 0u)
        return VISE_ERR_OUT_OF_MEMORY;
    uint32_t status_hash = 0u;
    if (!status.empty()) {
        status_hash = TextHook::instance().add(status);
        if (status_hash == 0u)
            return VISE_ERR_OUT_OF_MEMORY;
    }

    uint32_t id = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime->phone_mutex);
        id = runtime->next_phone_call_id++;
        if (id == 0u)
            id = runtime->next_phone_call_id++;
        // Preserve saved script values if replacing an already-applied call on the same live screen.
        const GameUiRuntime::PhoneCallState prev = runtime->phone_call;
        GameUiRuntime::PhoneCallState next{};
        next.id = id;
        next.state = static_cast<uint32_t>(initial_state);
        next.caller_label_hash = caller_hash;
        next.status_label_hash = status_hash;
        next.icon_key = icon_key;
        next.background_key = background_key;
        next.is_on_call =
            initial_state == static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED) ? 1u : 0u;
        if (prev.applied && runtime->phone_call_screen.load(std::memory_order_acquire) != 0u) {
            next.saved_caller_valid = prev.saved_caller_valid;
            next.saved_status_valid = prev.saved_status_valid;
            next.saved_icon_valid = prev.saved_icon_valid;
            next.saved_background_valid = prev.saved_background_valid;
            next.saved_on_call_valid = prev.saved_on_call_valid;
            next.saved_caller_label = prev.saved_caller_label;
            next.saved_status_label = prev.saved_status_label;
            next.saved_icon_key = prev.saved_icon_key;
            next.saved_background_key = prev.saved_background_key;
            next.saved_on_call = prev.saved_on_call;
        }
        runtime->phone_call = next;
        phone_call_sync_atomics_locked(*runtime);
    }
    *out_id = id;

    const uint64_t screen = phone_call_resolve_screen(*runtime);
    if (screen == 0u) {
        char line[180] = {};
        std::snprintf(
            line, sizeof(line), "game ui phone: call show id=0x%08X state=%s screen=(null) armed",
            id,
            initial_state == static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED) ? "connected"
                                                                                    : "ringing");
        report(*runtime, line);
        return VISE_ERR_UNAVAILABLE;
    }

    bool applied = false;
    const vise_status_t res = phone_call_apply_live(*runtime, screen, id, applied);
    {
        char line[200] = {};
        std::snprintf(
            line, sizeof(line), "game ui phone: call show id=0x%08X state=%s screen=%p applied=%u",
            id,
            initial_state == static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED) ? "connected"
                                                                                    : "ringing",
            reinterpret_cast<void*>(static_cast<uintptr_t>(screen)), applied ? 1u : 0u);
        report(*runtime, line);
    }
    return res;
}

vise_status_t VISE_CALL api_phone_call_update(
    void* ctx,
    uint32_t id,
    const char* caller_name,
    const char* status_text,
    uint64_t icon_key,
    uint64_t background_key,
    int32_t state) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    std::string caller;
    std::string status;
    if (!runtime || id == 0u || !read_text(caller_name, caller) || !read_text(status_text, status) ||
        (state != -1 &&
         state != static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_RINGING) &&
         state != static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED)))
        return VISE_ERR_INVALID_ARG;

    if (!runtime->thread_ready || !runtime->thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime->phone_ready.load(std::memory_order_acquire))
        return runtime->phone_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (runtime->phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    vise_status_t pic_err = VISE_OK;
    if (!phone_call_picture_key_ok(*runtime, icon_key, pic_err) ||
        !phone_call_picture_key_ok(*runtime, background_key, pic_err))
        return pic_err;

    uint32_t caller_hash = 0u;
    if (!caller.empty()) {
        caller_hash = TextHook::instance().add(caller);
        if (caller_hash == 0u)
            return VISE_ERR_OUT_OF_MEMORY;
    }
    uint32_t status_hash = 0u;
    if (!status.empty()) {
        status_hash = TextHook::instance().add(status);
        if (status_hash == 0u)
            return VISE_ERR_OUT_OF_MEMORY;
    }

    {
        std::lock_guard<std::mutex> guard(runtime->phone_mutex);
        if (runtime->phone_call.id != id)
            return VISE_ERR_NOT_FOUND;
        if (caller_hash != 0u)
            runtime->phone_call.caller_label_hash = caller_hash;
        if (status_hash != 0u)
            runtime->phone_call.status_label_hash = status_hash;
        if (icon_key != 0u)
            runtime->phone_call.icon_key = icon_key;
        if (background_key != 0u)
            runtime->phone_call.background_key = background_key;
        if (state != -1) {
            runtime->phone_call.state = static_cast<uint32_t>(state);
            runtime->phone_call.is_on_call =
                state == static_cast<int32_t>(VISE_GAMEUI_PHONE_CALL_CONNECTED) ? 1u : 0u;
        }
        phone_call_sync_atomics_locked(*runtime);
    }

    const uint64_t screen = phone_call_resolve_screen(*runtime);
    if (screen == 0u)
        return VISE_ERR_UNAVAILABLE;
    bool applied = false;
    return phone_call_apply_live(*runtime, screen, id, applied);
}

vise_status_t VISE_CALL api_phone_call_end(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    if (!runtime->thread_ready || !runtime->thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime->phone_ready.load(std::memory_order_acquire))
        return runtime->phone_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    if (runtime->phone_disabled.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;

    GameUiRuntime::PhoneCallState prev{};
    {
        std::lock_guard<std::mutex> guard(runtime->phone_mutex);
        if (runtime->phone_call.id == 0u)
            return id == 0u ? VISE_OK : VISE_ERR_NOT_FOUND;
        if (id != 0u && runtime->phone_call.id != id)
            return VISE_ERR_NOT_FOUND;
        prev = runtime->phone_call;
        runtime->phone_call = {};
        runtime->phone_call.state = VISE_GAMEUI_PHONE_CALL_ENDED;
        phone_call_sync_atomics_locked(*runtime);
    }

    const uint64_t screen = runtime->phone_call_screen.load(std::memory_order_acquire);
    if (screen != 0u && prev.applied) {
        struct RestoreCall {
            GameUiRuntime* runtime = nullptr;
            uint64_t screen = 0u;
            GameUiRuntime::PhoneCallState prev{};
        } call{runtime, screen, prev};
        const auto fault = invoke_guarded(
            [](void* user) {
                auto& c = *static_cast<RestoreCall*>(user);
                phone_call_restore_unchecked(*c.runtime, c.screen, c.prev);
            },
            &call);
        if (fault.faulted) {
            runtime->phone_call_screen.store(0u, std::memory_order_release);
            disable_phone(*runtime, "game ui phone: restoring UiCallScreen fields faulted");
            return VISE_ERR_INTERNAL;
        }
    } else if (screen == 0u) {
        runtime->phone_call_live_on_call.store(0u, std::memory_order_release);
    }

    {
        char line[160] = {};
        std::snprintf(line, sizeof(line), "game ui phone: call ended id=0x%08X", prev.id);
        report(*runtime, line);
    }
    return VISE_OK;
}

vise_status_t VISE_CALL api_phone_call_state(
    void* ctx,
    vise_gameui_phone_call_info_t* out_info) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || !out_info)
        return VISE_ERR_INVALID_ARG;
    if (out_info->size != 0u && out_info->size < sizeof(vise_gameui_phone_call_info_t))
        return VISE_ERR_INVALID_ARG;

    const uint64_t screen = runtime->phone_call_screen.load(std::memory_order_acquire);
    out_info->size = static_cast<uint32_t>(sizeof(vise_gameui_phone_call_info_t));
    out_info->state = runtime->phone_call_live_state.load(std::memory_order_acquire);
    out_info->active_id = runtime->phone_call_live_id.load(std::memory_order_acquire);
    out_info->screen_registered = screen != 0u ? 1u : 0u;
    out_info->applied = runtime->phone_call_live_applied.load(std::memory_order_acquire);
    out_info->is_on_call = runtime->phone_call_live_on_call.load(std::memory_order_acquire);
    out_info->can_launch = 0u;
    out_info->reserved = 0u;
    return VISE_OK;
}

vise_status_t VISE_CALL api_phone_screen_rect(
    void* ctx,
    float* out_x,
    float* out_y,
    float* out_w,
    float* out_h) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime || !out_x || !out_y || !out_w || !out_h)
        return VISE_ERR_INVALID_ARG;
    const uint32_t xb = runtime->phone_screen_x_bits.load(std::memory_order_acquire);
    const uint32_t yb = runtime->phone_screen_y_bits.load(std::memory_order_acquire);
    const uint32_t wb = runtime->phone_screen_w_bits.load(std::memory_order_acquire);
    const uint32_t hb = runtime->phone_screen_h_bits.load(std::memory_order_acquire);
    std::memcpy(out_x, &xb, sizeof(float));
    std::memcpy(out_y, &yb, sizeof(float));
    std::memcpy(out_w, &wb, sizeof(float));
    std::memcpy(out_h, &hb, sizeof(float));
    return VISE_OK;
}

vise_status_t VISE_CALL api_phone_set_screen_rect(
    void* ctx,
    float x,
    float y,
    float w,
    float h) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
        x < 0.0f || y < 0.0f || w <= 0.0f || h <= 0.0f ||
        x + w > 1.0001f || y + h > 1.0001f) {
        return VISE_ERR_INVALID_ARG;
    }
    uint32_t xb = 0u;
    uint32_t yb = 0u;
    uint32_t wb = 0u;
    uint32_t hb = 0u;
    std::memcpy(&xb, &x, sizeof(float));
    std::memcpy(&yb, &y, sizeof(float));
    std::memcpy(&wb, &w, sizeof(float));
    std::memcpy(&hb, &h, sizeof(float));
    runtime->phone_screen_x_bits.store(xb, std::memory_order_release);
    runtime->phone_screen_y_bits.store(yb, std::memory_order_release);
    runtime->phone_screen_w_bits.store(wb, std::memory_order_release);
    runtime->phone_screen_h_bits.store(hb, std::memory_order_release);
    return VISE_OK;
}

vise_status_t VISE_CALL api_pause_row_add(void* ctx, const char* label, uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return pause_row_add_impl(*runtime, label, out_id);
}

vise_status_t VISE_CALL api_pause_row_remove(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return pause_row_remove_impl(*runtime, id);
}

vise_status_t VISE_CALL api_settings_section_add(
    void* ctx, const char* name, uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return settings_section_add_impl(*runtime, name, out_id);
}

vise_status_t VISE_CALL api_settings_section_remove(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return settings_section_remove_impl(*runtime, id);
}

vise_status_t VISE_CALL api_settings_row_add(
    void* ctx, uint32_t section, const char* label, uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return settings_row_add_impl(*runtime, section, label, 0, 0, out_id);
}

vise_status_t VISE_CALL api_settings_row_add_ex(
    void* ctx,
    uint32_t section,
    const char* label,
    int32_t kind,
    int32_t value,
    uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return settings_row_add_impl(*runtime, section, label, kind, value, out_id);
}

vise_status_t VISE_CALL api_settings_row_poll(
    void* ctx, uint32_t id, int32_t* out_value, int32_t* out_changed) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return settings_row_poll_impl(*runtime, id, out_value, out_changed);
}

vise_status_t VISE_CALL api_settings_row_remove(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return settings_row_remove_impl(*runtime, id);
}

vise_status_t VISE_CALL api_radio_station_add(
    void* ctx, const char* label, uint64_t picture_key, uint32_t* out_id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return radio_station_add_impl(*runtime, label, picture_key, out_id);
}

vise_status_t VISE_CALL api_radio_station_remove(void* ctx, uint32_t id) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? radio_station_remove_impl(*runtime, id) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_radio_tile_set(
    void* ctx, uint32_t id, uint64_t picture_key) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? radio_tile_set_impl(*runtime, id, picture_key) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_picture_load(
    void* ctx,
    const char* path,
    const char* name,
    uint64_t* out_key) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime)
        return VISE_ERR_INVALID_ARG;
    return picture_load_impl(*runtime, path, name, out_key);
}

vise_status_t VISE_CALL api_picture_release(void* ctx, uint64_t key) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? picture_release_impl(*runtime, key) : VISE_ERR_INVALID_ARG;
}

bool read_live_file(GameUiRuntime& runtime, bool font, std::vector<uint8_t>& bytes, std::string& why);

namespace {

constexpr const char* game_atlas_name = "vise_ui_kit_game_atlas";

void draw_game_atlas(GameUiRuntime::GameAtlas& state) noexcept
{
    try {
        state.draw_ok = build_kit_atlas(state.fontlib, state.icons, state.atlas, state.draw_reason);
    } catch (...) {
        state.draw_ok = false;
        try {
            state.draw_reason = "no memory to draw the atlas";
        } catch (...) {
        }
    }
    state.drawn.store(true, std::memory_order_release);
}

void build_game_atlas_view(GameUiRuntime::GameAtlas& state, uint64_t key)
{
    std::size_t glyphs = 0u;
    for (const auto& font : state.atlas.fonts)
        glyphs += font.glyphs.size();
    state.view_glyphs.clear();
    state.view_glyphs.reserve(glyphs);
    state.view_fonts.clear();
    state.view_fonts.reserve(state.atlas.fonts.size());
    for (const auto& font : state.atlas.fonts) {
        const std::size_t first = state.view_glyphs.size();
        for (const auto& g : font.glyphs)
            state.view_glyphs.push_back(vise_gameui_glyph{g.code, g.x, g.y, g.w, g.h, g.xoff, g.advance});
        vise_gameui_atlas_font out{};
        out.face = font.face.c_str();
        out.size = font.size;
        out.line = font.line;
        out.ascent = font.ascent;
        out.descent = font.descent;
        out.pad = font.pad;
        out.cap_top = font.cap_top;
        out.cap = font.cap;
        out.glyph_count = static_cast<uint32_t>(font.glyphs.size());
        out.glyphs = state.view_glyphs.data() + first;
        state.view_fonts.push_back(out);
    }
    const auto rects = [](const std::vector<KitIcon>& from, std::vector<vise_gameui_atlas_rect>& to) {
        to.clear();
        to.reserve(from.size());
        for (const auto& r : from)
            to.push_back(vise_gameui_atlas_rect{r.name.c_str(), r.x, r.y, r.w, r.h});
    };
    rects(state.atlas.shapes, state.view_shapes);
    rects(state.atlas.icons, state.view_icons);
    state.view = vise_gameui_atlas{};
    state.view.key = key;
    state.view.texture_hash = joaat(game_atlas_name);
    state.view.width = state.atlas.width;
    state.view.height = state.atlas.height;
    state.view.font_count = static_cast<uint32_t>(state.view_fonts.size());
    state.view.fonts = state.view_fonts.data();
    state.view.shape_count = static_cast<uint32_t>(state.view_shapes.size());
    state.view.shapes = state.view_shapes.data();
    state.view.icon_count = static_cast<uint32_t>(state.view_icons.size());
    state.view.icons = state.view_icons.data();
}

void join_game_atlas(GameUiRuntime::GameAtlas& state) noexcept
{
    try {
        if (state.worker.joinable())
            state.worker.join();
    } catch (...) {
    }
}

// A missing archive is asked for again this often, this many times (ten minutes).
constexpr auto game_atlas_retry_after = std::chrono::seconds(10);
constexpr uint32_t game_atlas_most_tries = 60u;

// What the game has open, for the log when the font archive is not: the names
// with "scaleform" or "font" in them, and how many archives of another class
// than the one VISE reads were passed over.
std::string describe_archive_census(GameUiRuntime& runtime)
{
    runtime.archive_others.clear();
    runtime.archive_census_on = true;
    std::string line = describe_game_archives(runtime.archives, {"scaleform", "font"});
    runtime.archive_census_on = false;
    if (!runtime.archive_others.empty()) {
        uint32_t total = 0u;
        std::string kinds;
        for (const auto& other : runtime.archive_others) {
            total += other.second;
            std::array<char, 48> part{};
            std::snprintf(part.data(), part.size(), "%s+0x%llX x%u", kinds.empty() ? "" : ", ",
                          static_cast<unsigned long long>(other.first), other.second);
            kinds += part.data();
        }
        line += "; passed over " + std::to_string(total) + " of another class (vtables " + kinds + ")";
    }
    std::lock_guard<std::mutex> opened(runtime.opened_mutex);
    line += "; opened since VISE started: " + std::to_string(runtime.opened_count);
    if (!runtime.opened_names.empty()) {
        line += ", with scaleform/font: ";
        for (std::size_t i = 0; i < runtime.opened_names.size(); ++i)
            line += (i ? ", " : "") + runtime.opened_names[i];
    }
    if (runtime.opened_font_tries > 0u && runtime.opened_fontlib.empty())
        line += "; the font archive was opened but its font file could not be read";
    if (!runtime.opened_first_reason.empty() && runtime.opened_first_reason != runtime.opened_reason)
        line += " (first: " + runtime.opened_first_reason + ")";
    if (!runtime.opened_reason.empty())
        line += " (last: " + runtime.opened_reason + ")";
    return line;
}

vise_status_t game_atlas_impl(
    GameUiRuntime& runtime,
    const vise_gameui_atlas** out_atlas,
    const char** out_reason) noexcept
{
    if (!out_atlas)
        return VISE_ERR_INVALID_ARG;
    *out_atlas = nullptr;
    if (out_reason)
        *out_reason = nullptr;
    auto& state = runtime.game_atlas;
    std::lock_guard<std::mutex> guard(state.mutex);
    if (state.stage == GameUiRuntime::GameAtlas::Stage::ready) {
        *out_atlas = &state.view;
        return VISE_OK;
    }
    if (state.stage == GameUiRuntime::GameAtlas::Stage::failed) {
        // A missing archive is asked for again every so often for a while: the
        // game opens some of its archives only when it needs them.
        const bool again = state.status == VISE_ERR_NOT_FOUND && state.tries < game_atlas_most_tries &&
                           std::chrono::steady_clock::now() - state.failed_at >= game_atlas_retry_after;
        if (!again) {
            if (out_reason)
                *out_reason = state.reason.c_str();
            return state.status;
        }
        state.stage = GameUiRuntime::GameAtlas::Stage::idle;
    }

    // Decided once (but for a missing archive, above): every later call gets
    // the same answer and reads nothing. Said once in the log.
    const auto fail = [&](vise_status_t status, const char* what, const std::string& detail) noexcept {
        state.stage = GameUiRuntime::GameAtlas::Stage::failed;
        state.status = status;
        state.failed_at = std::chrono::steady_clock::now();
        ++state.tries;
        try {
            state.reason = std::string(what) + detail;
            state.fontlib = {};
            state.icons = {};
            state.atlas = {};
            state.view = {}; // it pointed into `atlas`
            if (state.tries == 1u) {
                report(runtime, ("game ui atlas: not built: " + state.reason).c_str());
                if (status == VISE_ERR_NOT_FOUND)
                    report(runtime, ("game ui atlas: archives: " + describe_archive_census(runtime)).c_str());
            }
        } catch (...) {
            state.reason.clear();
        }
        if (out_reason)
            *out_reason = state.reason.c_str();
        return status;
    };
    const auto building = [&]() noexcept {
        if (out_reason)
            *out_reason = "building";
        return VISE_OK;
    };

    if (!runtime.thread_ready || !runtime.thread_ready()) {
        if (out_reason)
            *out_reason = "not on the game thread";
        return VISE_ERR_UNAVAILABLE;
    }

    try {
        if (state.stage == GameUiRuntime::GameAtlas::Stage::idle) {
            if (!runtime.picture_ready.load(std::memory_order_acquire))
                return fail(VISE_ERR_NOT_SUPPORTED, "the game's picture store is not available", {});
            if (!runtime.archives_ready || runtime.archives_faulted.load(std::memory_order_acquire))
                return fail(VISE_ERR_NOT_SUPPORTED, "the game's archives can't be read here", {});
            state.started = std::chrono::steady_clock::now();
            std::string why;
            bool font_at_start = false;
            bool icons_at_start = false;
            {
                std::lock_guard<std::mutex> opened(runtime.opened_mutex);
                if (!runtime.opened_fontlib.empty()) {
                    state.fontlib = runtime.opened_fontlib;
                    font_at_start = true;
                }
                if (!runtime.opened_icons.empty()) {
                    state.icons = runtime.opened_icons;
                    icons_at_start = true;
                }
            }
            if (font_at_start && !state.said_font_at_start) {
                state.said_font_at_start = true;
                report(runtime, "game ui atlas: the font file was read when the game opened its archive "
                                "at start-up");
            }
            if ((!font_at_start && !read_live_file(runtime, true, state.fontlib, why)) ||
                (!icons_at_start && !read_live_file(runtime, false, state.icons, why))) {
                const bool faulted = runtime.archives_faulted.load(std::memory_order_acquire);
                return fail(faulted ? VISE_ERR_INTERNAL : VISE_ERR_NOT_FOUND, "", why);
            }
            state.drawn.store(false, std::memory_order_relaxed);
            state.stage = GameUiRuntime::GameAtlas::Stage::drawing;
            if (runtime.atlas_draw_inline) {
                draw_game_atlas(state);
            } else {
                try {
                    state.worker = std::thread(&draw_game_atlas, std::ref(state));
                } catch (...) {
                    return fail(VISE_ERR_INTERNAL, "no thread to draw the atlas on", {});
                }
            }
            return building();
        }

        // Drawing: the worker's fields are ours again once it says so.
        if (!state.drawn.load(std::memory_order_acquire))
            return building();
        join_game_atlas(state);
        state.fontlib = {};
        state.icons = {};
        if (!state.draw_ok)
            return fail(VISE_ERR_NOT_SUPPORTED, "", state.draw_reason);

        const std::string name = game_atlas_name;
        const uint64_t key = picture_key_for_name(name);
        const std::string path = "<the game's files>";
        // Everything that allocates comes before the picture is added: once it
        // is in the game's store there is nothing to undo.
        if (state.view.key != key)
            build_game_atlas_view(state, key);
        // Not ready yet, but may be on a later call: the drawn atlas waits.
        const auto waiting = [&](const char* what) noexcept {
            if (out_reason)
                *out_reason = what;
            return VISE_ERR_UNAVAILABLE;
        };
        {
            std::lock_guard<std::mutex> pictures(runtime.picture_mutex);
            bool has_room = false;
            for (const auto& entry : runtime.pictures) {
                if (entry.key == key)
                    return fail(VISE_ERR_INVALID_ARG, "a picture is already named ", name);
                if (entry.key == 0u)
                    has_room = true;
            }
            if (!has_room) // a script may release one of its pictures
                return waiting("no free picture slot for the atlas yet");
        }
        if (!runtime.picture_ready.load(std::memory_order_acquire))
            return fail(VISE_ERR_NOT_SUPPORTED, "the game's picture store is not available", {});
        vise_status_t inserted = picture_insert_pixels(
            runtime, key, name, path, state.atlas.width, state.atlas.height, state.atlas.rgba, true);
        // The game's store already holds the atlas: VISE added it before a restart
        // in this process, from the same files, and the game keeps it.
        if (inserted == VISE_ERR_INVALID_ARG)
            inserted = picture_track_existing(runtime, key, name, path, state.atlas.width,
                                              state.atlas.height);
        if (inserted == VISE_ERR_UNAVAILABLE) // the store has not its final shape yet
            return waiting("the game's picture store is not ready yet");
        if (inserted != VISE_OK)
            return fail(inserted, "the atlas could not be added as a picture: ", vise_status_name(inserted));
        std::vector<uint8_t>().swap(state.atlas.rgba); // the game has its own copy now

        std::size_t glyphs = 0u;
        for (const auto& font : state.atlas.fonts)
            glyphs += font.glyphs.size();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - state.started)
                            .count();
        std::array<char, 256> line{};
        std::snprintf(line.data(), line.size(),
                      "game ui atlas: built %ux%u from the game's files: %zu fonts, %zu glyphs, "
                      "%zu icons, %zu shapes in %lld ms",
                      state.atlas.width, state.atlas.height, state.atlas.fonts.size(), glyphs,
                      state.atlas.icons.size(), state.atlas.shapes.size(), static_cast<long long>(ms));
        report(runtime, line.data());
        if (state.tries > 0u) {
            std::snprintf(line.data(), line.size(), "game ui atlas: the game's archive was open on try %u",
                          state.tries + 1u);
            report(runtime, line.data());
        }
        state.stage = GameUiRuntime::GameAtlas::Stage::ready;
        *out_atlas = &state.view;
        return VISE_OK;
    } catch (...) {
        return fail(VISE_ERR_OUT_OF_MEMORY, "no memory for the atlas", {});
    }
}

} // namespace

vise_status_t VISE_CALL api_game_atlas(
    void* ctx,
    const vise_gameui_atlas** out_atlas,
    const char** out_reason) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime) {
        if (out_atlas)
            *out_atlas = nullptr;
        return VISE_ERR_INVALID_ARG;
    }
    return game_atlas_impl(*runtime, out_atlas, out_reason);
}

namespace {

bool texture_set_calls_ready(const GameUiRuntime& runtime) noexcept
{
    const auto& calls = runtime.game.texture_sets;
    return runtime.texture_sets_ready && calls.find && calls.loaded && calls.request && calls.release;
}

bool texture_set_thread_ok(const GameUiRuntime& runtime) noexcept
{
    return runtime.thread_ready && runtime.thread_ready();
}

GameUiRuntime::HeldTextureSet* held_texture_set(GameUiRuntime& runtime, uint64_t key) noexcept
{
    for (auto& held : runtime.texture_sets) {
        if (held.key == key)
            return &held;
    }
    return nullptr;
}

bool is_vise_picture_key(GameUiRuntime& runtime, uint64_t key) noexcept
{
    std::lock_guard<std::mutex> guard(runtime.picture_mutex);
    for (const auto& entry : runtime.pictures) {
        if (entry.key == key)
            return true;
    }
    return false;
}

vise_status_t texture_set_request_impl(GameUiRuntime& runtime, uint64_t key, int32_t* out_loaded) noexcept
{
    if (!out_loaded || key == 0u)
        return VISE_ERR_INVALID_ARG;
    *out_loaded = 0;
    if (!texture_set_calls_ready(runtime))
        return VISE_ERR_NOT_SUPPORTED;
    if (!texture_set_thread_ok(runtime))
        return VISE_ERR_UNAVAILABLE;
    if (runtime.texture_sets_faulted.load(std::memory_order_acquire))
        return VISE_ERR_INTERNAL;
    // VISE's own pictures sit in the same store: a hold given back could let
    // the game drop one.
    if (is_vise_picture_key(runtime, key))
        return VISE_ERR_INVALID_ARG;

    auto& calls = runtime.game.texture_sets;
    std::lock_guard<std::mutex> guard(runtime.texture_set_mutex);
    // (under the lock: shutdown checks for holds under it after closing)
    if (runtime.texture_sets_closing.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    if (auto* held = held_texture_set(runtime, key)) {
        const int32_t loaded = calls.loaded(calls.user, held->index);
        if (loaded < 0)
            return VISE_ERR_INTERNAL;
        *out_loaded = loaded > 0 ? 1 : 0;
        return VISE_OK;
    }
    uint32_t index = 0u;
    if (!calls.find(calls.user, key, &index))
        return runtime.texture_sets_faulted.load(std::memory_order_acquire) ? VISE_ERR_INTERNAL
                                                                            : VISE_ERR_NOT_FOUND;
    const int32_t loaded = calls.loaded(calls.user, index);
    if (loaded < 0)
        return VISE_ERR_INTERNAL;
    if (loaded > 0) {
        // Someone else's: drawn as it is, never held (see texture_set_request).
        *out_loaded = 1;
        return VISE_OK;
    }
    auto* free_slot = held_texture_set(runtime, 0u);
    if (!free_slot)
        return VISE_ERR_OUT_OF_MEMORY;
    std::memset(free_slot->object, 0, sizeof(free_slot->object));
    if (!calls.request(calls.user, index, free_slot->object))
        return VISE_ERR_INTERNAL;
    free_slot->key = key;
    free_slot->index = index;
    return VISE_OK;
}

vise_status_t texture_set_release_impl(GameUiRuntime& runtime, uint64_t key) noexcept
{
    if (key == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!texture_set_calls_ready(runtime))
        return VISE_ERR_NOT_SUPPORTED;
    if (!texture_set_thread_ok(runtime))
        return VISE_ERR_UNAVAILABLE;
    auto& calls = runtime.game.texture_sets;
    std::lock_guard<std::mutex> guard(runtime.texture_set_mutex);
    auto* held = held_texture_set(runtime, key);
    if (!held)
        return VISE_ERR_NOT_FOUND;
    const int32_t released = calls.release(calls.user, held->object);
    if (released == 0)
        return VISE_ERR_INTERNAL; // not tried: still held, shutdown tries again
    *held = {};                   // given back, or lost to a fault: never twice
    return released > 0 ? VISE_OK : VISE_ERR_INTERNAL;
}

// Every hold back to the game, when VISE unloads. Off the game thread nothing
// can be asked: the sets stay loaded until the game exits.
void release_texture_sets(GameUiRuntime& runtime) noexcept
{
    std::lock_guard<std::mutex> guard(runtime.texture_set_mutex);
    const bool can_call = texture_set_calls_ready(runtime) && texture_set_thread_ok(runtime);
    auto& calls = runtime.game.texture_sets;
    uint32_t kept = 0u;
    for (auto& held : runtime.texture_sets) {
        if (held.key == 0u)
            continue;
        if (!can_call || calls.release(calls.user, held.object) == 0)
            ++kept;
        held = {};
    }
    if (kept != 0u) {
        char line[128];
        std::snprintf(line, sizeof(line),
                      "game ui: %u texture sets stay loaded (VISE unloaded off the game thread)",
                      kept);
        report(runtime, line);
    }
}

} // namespace

vise_status_t VISE_CALL api_texture_set_request(void* ctx, uint64_t set_key, int32_t* out_loaded) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime) {
        if (out_loaded)
            *out_loaded = 0;
        return VISE_ERR_INVALID_ARG;
    }
    return texture_set_request_impl(*runtime, set_key, out_loaded);
}

vise_status_t VISE_CALL api_texture_set_release(void* ctx, uint64_t set_key) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? texture_set_release_impl(*runtime, set_key) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_picture_bind(
    void* ctx,
    uint64_t asset_key,
    uint64_t picture_key) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? picture_bind_impl(*runtime, asset_key, picture_key)
                   : VISE_ERR_INVALID_ARG;
}

vise_status_t text_keys_unavailable(const GameUiRuntime& runtime) noexcept
{
    return runtime.page_symbols_ok && runtime.game.text_exists ? VISE_ERR_UNAVAILABLE
                                                               : VISE_ERR_NOT_SUPPORTED;
}

vise_status_t text_key_impl(
    GameUiRuntime& runtime,
    const char* text,
    uint32_t* out_hash) noexcept
{
    if (!out_hash)
        return VISE_ERR_INVALID_ARG;
    *out_hash = 0u;
    if (!text)
        return VISE_ERR_INVALID_ARG;
    std::string words;
    if (!read_text(text, words) || words.empty())
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.text_ready.load(std::memory_order_acquire))
        return text_keys_unavailable(runtime);
    uint32_t hash = 0u;
    switch (TextHook::instance().acquire(words, runtime.game.text_exists, hash)) {
    case AcquireResult::ok:
        *out_hash = hash;
        return VISE_OK;
    case AcquireResult::fault:
        runtime.text_ready.store(false, std::memory_order_release);
        refresh_game_ui_status(runtime);
        report(runtime,
               "game ui: the text exists check faulted; text keys are off until the game restarts");
        return VISE_ERR_INTERNAL;
    case AcquireResult::full:
        break;
    }
    return VISE_ERR_OUT_OF_MEMORY;
}

vise_status_t text_key_release_impl(GameUiRuntime& runtime, uint32_t hash) noexcept
{
    if (hash == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.text_ready.load(std::memory_order_acquire))
        return text_keys_unavailable(runtime);
    return TextHook::instance().release(hash) ? VISE_OK : VISE_ERR_NOT_FOUND;
}

vise_status_t VISE_CALL api_text_key(
    void* ctx,
    const char* text,
    uint32_t* out_hash) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? text_key_impl(*runtime, text, out_hash) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_text_key_release(void* ctx, uint32_t hash) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? text_key_release_impl(*runtime, hash) : VISE_ERR_INVALID_ARG;
}

// ---------------------------------------------------------------------------
// Map style detours read immutable records through atomic slot pointers.
// ---------------------------------------------------------------------------

// Detours enter the count before loading the runtime so stop can drain them.
std::atomic<GameUiRuntime*> g_map_runtime{nullptr};
std::atomic<uint32_t> g_map_in_flight{0u};

struct MapDetourCall {
    GameUiRuntime* runtime = nullptr;

    MapDetourCall() noexcept
    {
        g_map_in_flight.fetch_add(1u);
        runtime = g_map_runtime.load();
    }
    ~MapDetourCall() { g_map_in_flight.fetch_sub(1u); }
    MapDetourCall(const MapDetourCall&) = delete;
    MapDetourCall& operator=(const MapDetourCall&) = delete;
};

void disable_map(GameUiRuntime& runtime, const char* what) noexcept
{
    runtime.map_disabled.store(true, std::memory_order_release);
    report(runtime, what);
}

bool map_usable(const GameUiRuntime& runtime) noexcept
{
    return runtime.map_ready.load(std::memory_order_acquire) &&
           !runtime.map_disabled.load(std::memory_order_acquire);
}

// The title's search (0x13CAC80): the lowest entry whose key is not below
// `key`, by unsigned compare; that entry's +8 when its key is `key`, else null.
const uint8_t* title_style_search(const uint8_t* table, uint16_t count, uint32_t key) noexcept
{
    std::size_t first = 0u;
    std::size_t length = count;
    while (length > 0u) {
        const std::size_t half = length / 2u;
        if (read_u32(table, (first + half) * map_style_entry_size) < key) {
            first += half + 1u;
            length -= half + 1u;
        } else {
            length = half;
        }
    }
    if (first < count && read_u32(table, first * map_style_entry_size) == key)
        return table + first * map_style_entry_size + 8u;
    return nullptr;
}

const GameUiMapStyle* map_style_record(const GameUiRuntime& runtime, uint32_t key) noexcept
{
    const uint32_t slot = key - map_style_first;
    return slot < runtime.map_records.size()
               ? runtime.map_records[slot].load(std::memory_order_acquire)
               : nullptr;
}

struct MapSearchCall {
    GameUiRuntime* runtime = nullptr;
    const void* table = nullptr;
    uint32_t key = 0u;
    const GameUiMapStyle* found = nullptr;
};

// Only the style table is answered for: other tables have keys of their own.
void map_search_thunk(void* user)
{
    auto& call = *static_cast<MapSearchCall*>(user);
    const GameUiMapStyle* const style = map_style_record(*call.runtime, call.key);
    if (style && call.table == *call.runtime->game.map_style_table)
        call.found = style;
}

struct MapShownCall {
    GameUiRuntime* runtime = nullptr;
    uint8_t (*lookup)(const void*, uint32_t) = nullptr;
    const void* set = nullptr;
    uint32_t key = 0u;
    const GameUiMapStyle* style = nullptr;
    uint8_t shown = 0u;
};

// The title's style sets hold the title's styles alone; one of ours is asked
// about as its parent.
void map_shown_thunk(void* user)
{
    auto& call = *static_cast<MapShownCall*>(user);
    call.style = map_style_record(*call.runtime, call.key);
    if (call.style)
        call.shown = call.lookup(call.set, call.style->record.parent);
}

struct MapParentCall {
    const GameUiGame* game = nullptr;
    uint32_t key = 0u;
    bool found = false;
};

void map_parent_thunk(void* user)
{
    auto& call = *static_cast<MapParentCall*>(user);
    const auto* const table = call.game->map_style_table;
    uint16_t count = 0u;
    std::memcpy(&count, table + 1, sizeof(count));
    call.found = title_style_search(*table, count, call.key) != nullptr;
}

// The slot for `name`: its own, else one never named. A named slot is never
// given to another name: a blip of the old name may still be on the map.
std::size_t map_style_slot(const GameUiRuntime& runtime, const std::string& name) noexcept
{
    const auto& slots = runtime.map_styles;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].name == name)
            return i;
    }
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].name.empty())
            return i;
    }
    return slots.size();
}

uint32_t map_title_colour(uint32_t rgb) noexcept
{
    return ((rgb & 0xFFu) << 16) | (rgb & 0xFF00u) | ((rgb >> 16) & 0xFFu);
}

std::atomic<GameUiRuntime*> g_map_sprite_runtime{nullptr};
std::atomic<uint32_t> g_map_sprite_in_flight{0u};
std::atomic<const uint8_t* const*> g_map_sprite_table{nullptr};
std::atomic<bool> g_map_sizing_active{false};

struct MapSpriteDetourCall {
    GameUiRuntime* runtime = nullptr;

    MapSpriteDetourCall() noexcept
    {
        g_map_sprite_in_flight.fetch_add(1u);
        runtime = g_map_sprite_runtime.load();
    }
    ~MapSpriteDetourCall() { g_map_sprite_in_flight.fetch_sub(1u); }
    MapSpriteDetourCall(const MapSpriteDetourCall&) = delete;
    MapSpriteDetourCall& operator=(const MapSpriteDetourCall&) = delete;
};

void disable_map_sprites(GameUiRuntime& runtime, const char* what) noexcept
{
    runtime.map_sprites_disabled.store(true, std::memory_order_release);
    report(runtime, what);
}

bool map_sprites_usable(const GameUiRuntime& runtime) noexcept
{
    return runtime.map_sprites_ready.load(std::memory_order_acquire) &&
           !runtime.map_sprites_disabled.load(std::memory_order_acquire);
}

bool is_our_map_sprite(uint32_t key) noexcept
{
    return key - map_sprite_first < map_sprite_slot_count;
}

// Port of 0x1CC3750: sorted 16-byte entries {u32 key, u32 pad, const void* ptr}.
const void* title_sprite_search(const uint8_t* table, uint16_t count, uint32_t key) noexcept
{
    if (!table || count == 0u)
        return nullptr;
    std::size_t first = 0u;
    std::size_t length = count;
    while (length > 0u) {
        const std::size_t half = length / 2u;
        if (read_u32(table, (first + half) * map_sprite_entry_size) < key) {
            first += half + 1u;
            length -= half + 1u;
        } else {
            length = half;
        }
    }
    if (first < count && read_u32(table, first * map_sprite_entry_size) == key) {
        const void* ptr = nullptr;
        std::memcpy(&ptr, table + first * map_sprite_entry_size + 8u, sizeof(ptr));
        return ptr;
    }
    return nullptr;
}

struct MapSpriteModelCall {
    GameUiMapSpriteRecord primary{};
    GameUiMapSpriteRecord second{};
    const uint8_t* const* table_ptr = nullptr;
    uint32_t model_key = 0u;
    bool found = false;
    uint8_t pad[3]{};
};
static_assert(sizeof(MapSpriteModelCall) == 0xF0u,
              "keep MapSpriteModelCall free of MSVC C4324 alignment padding");

void map_sprite_model_thunk(void* user)
{
    auto& call = *static_cast<MapSpriteModelCall*>(user);
    if (!call.table_ptr)
        return;
    const uint8_t* const table = *call.table_ptr;
    uint16_t count = 0u;
    std::memcpy(&count, call.table_ptr + 1, sizeof(count));
    const void* const p = title_sprite_search(table, count, call.model_key);
    if (!p)
        return;
    std::memcpy(call.primary.bytes.data(), p, call.primary.bytes.size());
    uint32_t second_key = 0u;
    std::memcpy(&second_key, call.primary.bytes.data() + map_sprite_second_offset,
                sizeof(second_key));
    const void* const s = title_sprite_search(table, count, second_key);
    if (!s)
        return;
    std::memcpy(call.second.bytes.data(), s, call.second.bytes.size());
    call.found = true;
}

void patch_sprite_record(
    GameUiMapSpriteRecord& record,
    uint64_t dict_key,
    uint32_t tex_hash,
    uint32_t plate,
    uint32_t second_key) noexcept
{
    std::memcpy(record.bytes.data() + map_sprite_dict_offset, &dict_key, sizeof(dict_key));
    std::memcpy(record.bytes.data() + map_sprite_tex_offset, &tex_hash, sizeof(tex_hash));
    std::memcpy(record.bytes.data() + map_sprite_plate_offset, &plate, sizeof(plate));
    std::memcpy(record.bytes.data() + map_sprite_second_offset, &second_key, sizeof(second_key));
}

uint64_t map_sprite_fingerprint(
    std::size_t slot,
    const BakedMapSprite& baked,
    bool has_list) noexcept
{
    uint64_t hash = 14695981039346656037ull;
    const auto mix_bytes = [&hash](const void* data, std::size_t len) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (std::size_t i = 0u; i < len; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;
    };
    const uint32_t slot32 = static_cast<uint32_t>(slot);
    const uint8_t framed = baked.uses_stock_frame ? 1u : 0u;
    const uint8_t list_flag = has_list ? 1u : 0u;
    mix_bytes(&slot32, sizeof(slot32));
    mix_bytes(&framed, sizeof(framed));
    mix_bytes(&baked.model_sprite, sizeof(baked.model_sprite));
    mix_bytes(&baked.scale, sizeof(baked.scale));
    mix_bytes(&list_flag, sizeof(list_flag));
    mix_bytes(baked.image.pixels.data(), baked.image.pixels.size());
    if (has_list)
        mix_bytes(baked.list_image.pixels.data(), baked.list_image.pixels.size());
    return hash;
}

std::size_t map_sprite_slot(const GameUiRuntime& runtime, const std::string& name) noexcept
{
    const auto& slots = runtime.map_sprites;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].name == name)
            return i;
    }
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].name.empty())
            return i;
    }
    return slots.size();
}

bool load_map_rgba_input(
    GameUiRuntime& runtime,
    const char* path,
    const uint8_t* rgba,
    uint32_t width,
    uint32_t height,
    MapRgbaImage& out) noexcept
{
    out = {};
    if ((path != nullptr) == (rgba != nullptr))
        return false;
    if (rgba) {
        if (width == 0u || height == 0u || width > kMapSpriteMaxInputSide ||
            height > kMapSpriteMaxInputSide)
            return false;
        try {
            const std::size_t byte_count = static_cast<std::size_t>(width) * height * 4u;
            out.width = width;
            out.height = height;
            out.pixels.resize(byte_count);
            struct Copy {
                uint8_t* dst;
                const uint8_t* src;
                std::size_t size;
            } copy{out.pixels.data(), rgba, byte_count};
            return !invoke_guarded([](void* user) {
                const auto& c = *static_cast<const Copy*>(user);
                std::memcpy(c.dst, c.src, c.size);
            }, &copy).faulted;
        } catch (...) {
            out = {};
            return false;
        }
    }
    std::string canonical;
    if (!valid_picture_path(runtime, path, canonical))
        return false;
    if (!decode_picture_file(canonical, out.pixels, out.width, out.height) || !out.valid()) {
        out = {};
        return false;
    }
    return true;
}

// The record for these fields: one made before when the fields match (a hot
// reload adds the same styles again), else the pool's next, or null when the
// pool is used up. Call with map_mutex.
const GameUiMapStyle* map_style_made(
    GameUiRuntime& runtime,
    uint32_t parent,
    const vise_gameui_map_style_v1& style,
    float scale) noexcept
{
    uint32_t flags = style.flags & (VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR |
                                    VISE_GAMEUI_MAP_STYLE_FRAME_COLOR);
    uint32_t sprite_color =
        (flags & VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR) != 0u ? style.sprite_color : 0u;
    // Custom full-colour sprites need a white glyph tint so the safehouse
    // parent's dark glyph colour does not darken them.
    if (is_our_map_sprite(style.sprite) && (flags & VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR) == 0u) {
        flags |= VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR;
        sprite_color = 0xFFFFFFu;
    }
    const uint32_t frame_color =
        (flags & VISE_GAMEUI_MAP_STYLE_FRAME_COLOR) != 0u ? style.frame_color : 0u;
    for (std::size_t i = 0; i < runtime.map_made_count; ++i) {
        const GameUiMapStyle& made = runtime.map_made[i];
        if (made.record.parent == parent && made.sprite_key == style.sprite &&
            made.flags == flags && made.sprite_color == sprite_color &&
            made.frame_color == frame_color && made.scale == scale)
            return &made;
    }
    if (runtime.map_made_count == runtime.map_made.size())
        return nullptr;
    GameUiMapStyle& made = runtime.map_made[runtime.map_made_count++];
    made.sprite_key = style.sprite;
    made.flags = flags;
    made.sprite_color = sprite_color;
    made.frame_color = frame_color;
    made.scale = scale;
    uint32_t count = 0u;
    if (style.sprite != 0u) {
        made.sprite = {runtime.game.map_sprite_vtable, style.sprite, 0u};
        made.components[count++] = &made.sprite;
    }
    std::size_t colours = 0u;
    const auto add_colour = [&](uint8_t slot, uint32_t rgb) {
        auto& colour = made.colours[colours++];
        colour = {};
        colour.vtable = runtime.game.map_colour_vtable;
        colour.mask = slot;
        colour.colour = map_title_colour(rgb);
        colour.raw = 1u;
        made.components[count++] = &colour;
    };
    if ((flags & VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR) != 0u)
        add_colour(map_glyph_slot, sprite_color);
    if ((flags & VISE_GAMEUI_MAP_STYLE_FRAME_COLOR) != 0u)
        add_colour(map_frame_slot, frame_color);
    made.record = {parent, 0u, 0u, count, made.components.data(), 0u};
    return &made;
}

vise_status_t map_style_add_impl(
    GameUiRuntime& runtime,
    const vise_gameui_map_style_v1* style,
    uint32_t* out_style) noexcept
{
    if (out_style)
        *out_style = 0u;
    constexpr std::size_t base_style_size = offsetof(vise_gameui_map_style_v1, scale);
    if (!style || !out_style || style->size < base_style_size)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!map_usable(runtime))
        return runtime.map_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    constexpr uint32_t known_flags = VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR |
                                     VISE_GAMEUI_MAP_STYLE_FRAME_COLOR |
                                     VISE_GAMEUI_MAP_STYLE_SCALE;
    std::string name;
    if (!read_text(style->name, name) || name.empty() || (style->flags & ~known_flags) != 0u ||
        style->sprite_color > 0xFFFFFFu || style->frame_color > 0xFFFFFFu)
        return VISE_ERR_INVALID_ARG;
    float scale = 1.0f;
    if ((style->flags & VISE_GAMEUI_MAP_STYLE_SCALE) != 0u) {
        if (style->size < sizeof(vise_gameui_map_style_v1) || !std::isfinite(style->scale) ||
            style->scale < kMapBlipMinSize || style->scale > kMapBlipMaxSize)
            return VISE_ERR_INVALID_ARG;
        if (style->scale != 1.0f) {
            if (!runtime.map_sizing_symbols_ok)
                return VISE_ERR_NOT_SUPPORTED;
            if (!runtime.map_sizing_ready.load(std::memory_order_acquire) ||
                runtime.map_sprites_disabled.load(std::memory_order_acquire))
                return VISE_ERR_UNAVAILABLE;
        }
        scale = style->scale;
    }
    const uint32_t parent = style->parent_style != 0u ? style->parent_style : map_safehouse_style;
    if (parent - map_style_first < runtime.map_records.size())
        return VISE_ERR_INVALID_ARG;
    MapParentCall parent_call{&runtime.game, parent, false};
    if (invoke_guarded(map_parent_thunk, &parent_call).faulted) {
        disable_map(runtime, "game ui map: reading the title's style table faulted; map styles "
                             "are off until the game restarts");
        return VISE_ERR_UNAVAILABLE;
    }
    if (!parent_call.found)
        return VISE_ERR_NOT_FOUND;

    uint32_t added = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime.map_mutex);
        const std::size_t slot = map_style_slot(runtime, name);
        if (slot == runtime.map_styles.size())
            return VISE_ERR_OUT_OF_MEMORY;
        const GameUiMapStyle* const made = map_style_made(runtime, parent, *style, scale);
        if (!made)
            return VISE_ERR_OUT_OF_MEMORY;
        auto& entry = runtime.map_styles[slot];
        if (entry.name.empty())
            entry.name = std::move(name);
        ++entry.holds;
        if (scale != 1.0f)
            g_map_sizing_active.store(true, std::memory_order_release);
        runtime.map_records[slot].store(made, std::memory_order_release);
        added = map_style_first + static_cast<uint32_t>(slot);
    }
    *out_style = added;
    return VISE_OK;
}

vise_status_t map_style_remove_impl(GameUiRuntime& runtime, uint32_t style) noexcept
{
    if (style == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.map_ready.load(std::memory_order_acquire))
        return runtime.map_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    const uint32_t slot = style - map_style_first;
    if (slot >= runtime.map_styles.size())
        return VISE_ERR_NOT_FOUND;
    {
        std::lock_guard<std::mutex> guard(runtime.map_mutex);
        auto& entry = runtime.map_styles[slot];
        if (entry.holds == 0u)
            return VISE_ERR_NOT_FOUND;
        if (--entry.holds > 0u)
            return VISE_OK;
        runtime.map_records[slot].store(nullptr, std::memory_order_release);
    }
    return VISE_OK;
}

void drain_pending_map_sprite_releases(GameUiRuntime& runtime) noexcept
{
    std::size_t kept = 0u;
    for (std::size_t i = 0u; i < runtime.map_sprite_pending_release_count; ++i) {
        const auto& pending = runtime.map_sprite_pending_releases[i];
        if (runtime.picture_ready.load(std::memory_order_acquire)) {
            PictureRelease rel{};
            if (release_txd_picture(runtime, pending.texture, pending.dictionary, pending.slot,
                                    rel) == VISE_OK)
                continue;
        }
        runtime.map_sprite_pending_releases[kept++] = pending;
    }
    runtime.map_sprite_pending_release_count = kept;
}

void drain_one_pending_map_sprite_release(GameUiRuntime& runtime) noexcept
{
    if (!runtime.picture_ready.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> guard(runtime.map_sprites_mutex);
    const std::size_t count = runtime.map_sprite_pending_release_count;
    if (count == 0u || !runtime.picture_ready.load(std::memory_order_acquire))
        return;
    const auto pending = runtime.map_sprite_pending_releases[0];
    PictureRelease rel{};
    const vise_status_t status =
        release_txd_picture(runtime, pending.texture, pending.dictionary, pending.slot, rel);
    for (std::size_t i = 1u; i < count; ++i)
        runtime.map_sprite_pending_releases[i - 1u] = runtime.map_sprite_pending_releases[i];
    if (status == VISE_OK) {
        runtime.map_sprite_pending_release_count = count - 1u;
    } else {
        // Rotate busy entries to the back so one held slot cannot starve later ones.
        runtime.map_sprite_pending_releases[count - 1u] = pending;
    }
}

vise_status_t map_sprite_add_impl(
    GameUiRuntime& runtime,
    const vise_gameui_map_sprite_v1* sprite,
    uint32_t* out_sprite) noexcept
{
    const uint32_t requested_revision =
        (sprite && sprite->size >= sizeof(vise_gameui_map_sprite_v1)) ? sprite->restore_revision
                                                                      : 0u;
    if (out_sprite)
        *out_sprite = 0u;
    if (sprite && sprite->size >= sizeof(vise_gameui_map_sprite_v1) && sprite->out_revision)
        *sprite->out_revision = 0u;
    if (!sprite || !out_sprite || sprite->size < sizeof(vise_gameui_map_sprite_v1))
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.map_sprites_symbols_ok)
        return VISE_ERR_NOT_SUPPORTED;

    const bool is_restore = (sprite->flags & VISE_GAMEUI_MAP_SPRITE_RESTORE) != 0u;
    if (!map_sprites_usable(runtime) ||
        (!is_restore && !runtime.picture_ready.load(std::memory_order_acquire)))
        return VISE_ERR_UNAVAILABLE;

    TextProbe name_probe{};
    if (!probe_text(sprite->name, name_probe) || name_probe.length == 0u)
        return VISE_ERR_INVALID_ARG;
    const std::string_view name_view(name_probe.bytes.data(), name_probe.length);

    if (is_restore) {
        if ((sprite->flags & ~VISE_GAMEUI_MAP_SPRITE_RESTORE) != 0u ||
            requested_revision == 0u)
            return VISE_ERR_INVALID_ARG;
        std::lock_guard<std::mutex> guard(runtime.map_sprites_mutex);
        if (requested_revision > runtime.map_sprites_made_count)
            return VISE_ERR_NOT_FOUND;
        const GameUiMapSprite& made = runtime.map_sprites_made[requested_revision - 1u];
        const std::size_t slot = made.slot_index;
        if (slot >= runtime.map_sprites.size() || runtime.map_sprites[slot].name != name_view)
            return VISE_ERR_NOT_FOUND;
        ++runtime.map_sprites[slot].holds;
        if (made.scale != 1.0f)
            g_map_sizing_active.store(true, std::memory_order_release);
        runtime.map_sprite_active[slot].store(&made, std::memory_order_release);
        *out_sprite = map_sprite_first + static_cast<uint32_t>(slot);
        if (sprite->out_revision)
            *sprite->out_revision = requested_revision;
        return VISE_OK;
    }

    std::string name;
    try {
        name.assign(name_view);
    } catch (...) {
        return VISE_ERR_OUT_OF_MEMORY;
    }

    constexpr uint32_t known_flags = VISE_GAMEUI_MAP_SPRITE_RIM |
                                     VISE_GAMEUI_MAP_SPRITE_RIM_COLOR |
                                     VISE_GAMEUI_MAP_SPRITE_GROUND;
    if ((sprite->flags & ~known_flags) != 0u ||
        sprite->shape > VISE_GAMEUI_MAP_SPRITE_SHAPE_SILHOUETTE ||
        sprite->fit > VISE_GAMEUI_MAP_SPRITE_FIT_COVER ||
        ((sprite->flags & VISE_GAMEUI_MAP_SPRITE_RIM) != 0u &&
         sprite->rim_width > kMapShapeMaxRim) ||
        ((sprite->flags & VISE_GAMEUI_MAP_SPRITE_RIM_COLOR) != 0u &&
         sprite->rim_color > 0xFFFFFFu) ||
        ((sprite->flags & VISE_GAMEUI_MAP_SPRITE_GROUND) != 0u &&
         sprite->ground_color > 0xFFFFFFu))
        return VISE_ERR_INVALID_ARG;
    if (sprite->shape != VISE_GAMEUI_MAP_SPRITE_SHAPE_SILHOUETTE &&
        (sprite->mask_path != nullptr || sprite->mask_rgba != nullptr ||
         sprite->mask_width != 0u || sprite->mask_height != 0u))
        return VISE_ERR_INVALID_ARG;

    MapRgbaImage source;
    if (!load_map_rgba_input(runtime, sprite->image_path, sprite->rgba, sprite->width,
                             sprite->height, source))
        return VISE_ERR_INVALID_ARG;

    MapRgbaImage silhouette;
    MapShapeSpec spec{};
    spec.shape = static_cast<MapShapeKind>(sprite->shape);
    spec.fit = static_cast<MapFitKind>(sprite->fit);
    spec.rim = ((sprite->flags & VISE_GAMEUI_MAP_SPRITE_RIM) != 0u)
                   ? static_cast<uint8_t>(sprite->rim_width)
                   : kMapShapeDefaultRim;
    spec.rim_color = ((sprite->flags & VISE_GAMEUI_MAP_SPRITE_RIM_COLOR) != 0u)
                         ? sprite->rim_color
                         : kMapShapeDefaultRimColor;
    spec.has_ground = (sprite->flags & VISE_GAMEUI_MAP_SPRITE_GROUND) != 0u;
    spec.ground_color = spec.has_ground ? sprite->ground_color : 0u;
    if (spec.shape == MapShapeKind::silhouette) {
        if (!load_map_rgba_input(runtime, sprite->mask_path, sprite->mask_rgba,
                                 sprite->mask_width, sprite->mask_height, silhouette))
            return VISE_ERR_INVALID_ARG;
        spec.silhouette = &silhouette;
    }

    BakedMapSprite baked{};
    if (!bake_map_sprite(source, spec, baked))
        return VISE_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> guard(runtime.map_sprites_mutex);
    drain_pending_map_sprite_releases(runtime);
    if (!runtime.picture_ready.load(std::memory_order_acquire))
        return VISE_ERR_UNAVAILABLE;
    const std::size_t slot = map_sprite_slot(runtime, name);
    if (slot == runtime.map_sprites.size())
        return VISE_ERR_OUT_OF_MEMORY;

    const bool make_list =
        baked.list_image.valid() && runtime.map_list_sprites_ready.load(std::memory_order_acquire);
    const uint64_t fp = map_sprite_fingerprint(slot, baked, make_list);
    const GameUiMapSprite* found = nullptr;
    for (std::size_t i = 0u; i < runtime.map_sprites_made_count; ++i) {
        const GameUiMapSprite& existing = runtime.map_sprites_made[i];
        if (existing.slot_index == static_cast<uint32_t>(slot) && existing.fingerprint == fp &&
            existing.uses_stock_frame == baked.uses_stock_frame &&
            existing.model_sprite == baked.model_sprite && existing.scale == baked.scale &&
            existing.has_list == make_list) {
            found = &existing;
            break;
        }
    }

    if (!found) {
        if (runtime.map_sprites_made_count + runtime.map_sprite_pending_release_count >=
            runtime.map_sprites_made.size())
            return VISE_ERR_OUT_OF_MEMORY;

        MapSpriteModelCall model_call{};
        model_call.table_ptr = runtime.game.map_sprite_table;
        model_call.model_key = baked.model_sprite;
        if (invoke_guarded(map_sprite_model_thunk, &model_call).faulted) {
            disable_map_sprites(runtime, "game ui map: reading the title's sprite table faulted; "
                                         "map sprites are off until the game restarts");
            return VISE_ERR_UNAVAILABLE;
        }
        if (!model_call.found)
            return VISE_ERR_NOT_FOUND;

        std::string primary_tex_name;
        std::string list_tex_name;
        try {
            const uint32_t seq1 = ++runtime.map_sprite_texture_seq;
            primary_tex_name = "vise_mspr_" + std::to_string(seq1);
            if (make_list) {
                const uint32_t seq2 = ++runtime.map_sprite_texture_seq;
                list_tex_name = "vise_mspr_" + std::to_string(seq2) + "_list";
            }
        } catch (...) {
            return VISE_ERR_OUT_OF_MEMORY;
        }

        const uint64_t dict_key = picture_key_for_name(primary_tex_name);
        const uint32_t tex_hash = joaat(primary_tex_name);
        PictureInsert primary_insert{};
        const vise_status_t ins =
            insert_txd_pixels(runtime, dict_key, tex_hash, primary_tex_name, baked.image.width,
                              baked.image.height, baked.image.pixels, primary_insert);
        if (ins != VISE_OK)
            return ins;

        uint64_t list_dict_key = 0u;
        uint32_t list_tex_hash = 0u;
        if (make_list) {
            list_dict_key = picture_key_for_name(list_tex_name);
            list_tex_hash = joaat(list_tex_name);
            PictureInsert list_insert{};
            const vise_status_t list_ins = insert_txd_pixels(
                runtime, list_dict_key, list_tex_hash, list_tex_name, baked.list_image.width,
                baked.list_image.height, baked.list_image.pixels, list_insert);
            if (list_ins != VISE_OK) {
                bool removed = false;
                if (runtime.picture_ready.load(std::memory_order_acquire)) {
                    PictureRelease rollback{};
                    removed = release_txd_picture(runtime, primary_insert.texture,
                                                  primary_insert.dictionary, primary_insert.slot,
                                                  rollback) == VISE_OK;
                }
                if (!removed && runtime.map_sprite_pending_release_count <
                                    runtime.map_sprite_pending_releases.size()) {
                    runtime.map_sprite_pending_releases[runtime.map_sprite_pending_release_count++] = {
                        primary_insert.texture,
                        primary_insert.dictionary,
                        primary_insert.slot,
                    };
                }
                return list_ins;
            }
        }

        uint32_t primary_plate = 0u;
        uint32_t second_plate = 0u;
        uint32_t second_next = 0u;
        if (baked.uses_stock_frame) {
            std::memcpy(&primary_plate,
                        model_call.primary.bytes.data() + map_sprite_plate_offset,
                        sizeof(primary_plate));
            std::memcpy(&second_plate,
                        model_call.second.bytes.data() + map_sprite_plate_offset,
                        sizeof(second_plate));
        }
        std::memcpy(&second_next, model_call.second.bytes.data() + map_sprite_second_offset,
                    sizeof(second_next));

        const std::size_t made_index = runtime.map_sprites_made_count;
        const uint32_t second_key = map_sprite_second_first + static_cast<uint32_t>(made_index);
        GameUiMapSprite& made = runtime.map_sprites_made[made_index];
        made = {};
        made.primary = model_call.primary;
        made.second = model_call.second;
        patch_sprite_record(made.primary, dict_key, tex_hash, primary_plate, second_key);
        patch_sprite_record(made.second, dict_key, tex_hash, second_plate, second_next);
        if (make_list) {
            made.list_primary = model_call.primary;
            patch_sprite_record(made.list_primary, list_dict_key, list_tex_hash, primary_plate,
                                second_key);
            made.has_list = true;
        }
        made.uses_stock_frame = baked.uses_stock_frame;
        made.model_sprite = baked.model_sprite;
        made.slot_index = static_cast<uint32_t>(slot);
        made.scale = baked.scale;
        made.fingerprint = fp;
        runtime.map_sprites_made_count = made_index + 1u;
        runtime.map_sprites_made_published.store(runtime.map_sprites_made_count,
                                                 std::memory_order_release);
        found = &made;
    }

    auto& entry = runtime.map_sprites[slot];
    if (entry.name.empty())
        entry.name = std::move(name);
    ++entry.holds;
    if (found->scale != 1.0f)
        g_map_sizing_active.store(true, std::memory_order_release);
    runtime.map_sprite_active[slot].store(found, std::memory_order_release);
    *out_sprite = map_sprite_first + static_cast<uint32_t>(slot);
    if (sprite->out_revision) {
        *sprite->out_revision =
            static_cast<uint32_t>(found - runtime.map_sprites_made.data()) + 1u;
    }
    return VISE_OK;
}

vise_status_t map_sprite_remove_impl(GameUiRuntime& runtime, uint32_t sprite) noexcept
{
    if (sprite == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.thread_ready || !runtime.thread_ready())
        return VISE_ERR_UNAVAILABLE;
    if (!runtime.map_sprites_ready.load(std::memory_order_acquire))
        return runtime.map_sprites_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    const uint32_t slot = sprite - map_sprite_first;
    if (slot >= runtime.map_sprites.size())
        return VISE_ERR_NOT_FOUND;
    {
        std::lock_guard<std::mutex> guard(runtime.map_sprites_mutex);
        drain_pending_map_sprite_releases(runtime);
        auto& entry = runtime.map_sprites[slot];
        if (entry.holds == 0u)
            return VISE_ERR_NOT_FOUND;
        if (--entry.holds > 0u)
            return VISE_OK;
        // Keep secondary pool records resolvable for any retained primary.
        runtime.map_sprite_active[slot].store(nullptr, std::memory_order_release);
    }
    return VISE_OK;
}

vise_status_t VISE_CALL api_map_sprite_add(
    void* ctx,
    const vise_gameui_map_sprite_v1* sprite,
    uint32_t* out_sprite) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime) {
        if (out_sprite)
            *out_sprite = 0u;
        if (sprite && sprite->size >= sizeof(vise_gameui_map_sprite_v1) && sprite->out_revision)
            *sprite->out_revision = 0u;
        return VISE_ERR_INVALID_ARG;
    }
    return map_sprite_add_impl(*runtime, sprite, out_sprite);
}

vise_status_t VISE_CALL api_map_sprite_remove(void* ctx, uint32_t sprite) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? map_sprite_remove_impl(*runtime, sprite) : VISE_ERR_INVALID_ARG;
}

vise_status_t VISE_CALL api_map_style_add(
    void* ctx,
    const vise_gameui_map_style_v1* style,
    uint32_t* out_style) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    if (!runtime) {
        if (out_style)
            *out_style = 0u;
        return VISE_ERR_INVALID_ARG;
    }
    return map_style_add_impl(*runtime, style, out_style);
}

vise_status_t VISE_CALL api_map_style_remove(void* ctx, uint32_t style) noexcept
{
    auto* const runtime = static_cast<GameUiRuntime*>(ctx);
    return runtime ? map_style_remove_impl(*runtime, style) : VISE_ERR_INVALID_ARG;
}

bool verify_symbols(
    const SymbolSpec* specs,
    std::size_t count,
    uint64_t image_base,
    uint32_t image_size,
    uint32_t& verified,
    uint32_t& missing) noexcept
{
    verified = 0u;
    missing = 0u;
    if (image_base == 0u || image_size == 0u) {
        missing = static_cast<uint32_t>(count);
        return count == 0u;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto& spec = specs[i];
        const std::size_t length = pattern_length(spec.pattern);
        const uint64_t end = static_cast<uint64_t>(spec.rva) + length;
        if (length == 0u || length > 96u || end > image_size ||
            !pattern_matches(reinterpret_cast<const void*>(
                                 static_cast<uintptr_t>(image_base + spec.rva)),
                             spec.pattern)) {
            ++missing;
        } else {
            ++verified;
        }
    }
    return missing == 0u;
}

void fill_hud_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.native_lock = at(hud_lock_object_rva);
    game.lock = reinterpret_cast<void (*)(void*)>(at(hud_lock_rva));
    game.unlock = reinterpret_cast<void (*)(void*)>(at(hud_unlock_rva));
    game.message_manager = reinterpret_cast<void* (*)()>(at(hud_manager_getter_rva));
    game.allocate = reinterpret_cast<void* (*)(uint64_t)>(at(hud_allocate_rva));
    game.set_string =
        reinterpret_cast<void (*)(void*, const char*)>(at(hud_set_string_rva));
    game.post =
        reinterpret_cast<uint32_t (*)(void*, uint32_t, void*)>(at(hud_post_rva));
    game.ctor_type0 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type0_rva));
    game.ctor_type1 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type1_rva));
    game.ctor_type3 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type3_rva));
    game.ctor_type4 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type4_rva));
    game.ctor_type6 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type6_rva));
    game.ctor_type7 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type7_rva));
    game.ctor_type8 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type8_rva));
    game.ctor_type11 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type11_rva));
    game.ctor_type12 = reinterpret_cast<void* (*)(void*)>(at(hud_ctor_type12_rva));
}

void fill_prompt_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.prompt_lookup =
        reinterpret_cast<void* (*)(int32_t)>(at(prompt_lookup_rva));
    game.prompt_set_text = reinterpret_cast<void (*)(void*, uint32_t, const char*)>(
        at(prompt_set_text_rva));
}

void fill_radio_registry_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.radio_manager_global = reinterpret_cast<void**>(at(radio_manager_global_rva));
    game.radio_station_alloc =
        reinterpret_cast<void* (*)(uint64_t)>(at(radio_station_alloc_rva));
    game.radio_station_ctor = reinterpret_cast<void* (*)(void*, const void*)>(
        at(radio_station_ctor_rva));
    game.radio_station_init =
        reinterpret_cast<void (*)(void*)>(at(radio_station_init_rva));
    game.native_lock = at(hud_lock_object_rva);
    game.lock = reinterpret_cast<void (*)(void*)>(at(hud_lock_rva));
    game.unlock = reinterpret_cast<void (*)(void*)>(at(hud_unlock_rva));
}

[[maybe_unused]] void fill_picture_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.picture_store = at(picture_store_rva);
    game.create_texture = reinterpret_cast<void* (*)(
        uint64_t, const void*, uint32_t, uint32_t, const void*, uint32_t, uint8_t, void*,
        uint64_t, void*)>(at(picture_create_texture_rva));
    game.make_dictionary =
        reinterpret_cast<void* (*)(void*)>(at(picture_make_dictionary_rva));
    game.add_texture = reinterpret_cast<bool (*)(void*, uint32_t, void*)>(
        at(picture_add_texture_rva));
    game.register_dictionary = reinterpret_cast<void (*)(void*, uint32_t*, uint64_t, void*)>(
        at(picture_register_dictionary_rva));
    game.key_exists =
        reinterpret_cast<bool (*)(void*, uint64_t)>(at(picture_key_exists_rva));
    game.slot_holders =
        reinterpret_cast<uint32_t (*)(void*, uint32_t)>(at(picture_slot_holders_rva));
    game.remove_slot =
        reinterpret_cast<void (*)(void*, uint32_t)>(at(picture_remove_slot_rva));
    game.release_texture = reinterpret_cast<void (*)(void*)>(at(picture_release_texture_rva));
}

void fill_override_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.store_picture = reinterpret_cast<void* (*)(void*, uint32_t, uint64_t, uint32_t,
                                                    const void*)>(at(picture_store_lookup_rva));
}

// Live archive calls. Each runs under the fault guard; a fault turns the
// reader off for the session.
struct ArchiveCall {
    GameUiRuntime* runtime = nullptr;
    uint32_t index = 0u;
    void* archive = nullptr;
    uintptr_t other_vtable = 0u; // a filled slot of another class than the one VISE reads
    char full[512] = {};         // the name Open is given: the archive's folder + the file
    // An open that found nothing: both answers and the archive's state, for the log
    int64_t full_result = -2; // -2: no full name was made
    uint32_t folder = 0u;
    uint64_t folder_hash = 0u;
    int64_t files = -1;
    bool listed_now = false;
    const char* text = nullptr;
    int64_t handle = -1;
    void* buffer = nullptr;
    int32_t count = 0;
    int64_t result = -1;
    bool closed = false;
    bool more = false;
};

} // namespace

bool game_archive_full_name(const void* archive, const char* entry, char* out,
                            std::size_t out_size) noexcept
{
    if (!archive || !entry || !out || std::strchr(entry, ':'))
        return false;
    const auto* bytes = static_cast<const uint8_t*>(archive);
    const uint8_t* desc = nullptr;
    std::memcpy(&desc, bytes + 8, sizeof(desc));
    if (!desc || (desc[0x47] & 0x80u))
        return false; // a short name inside the descriptor: no folder
    const char* path = nullptr;
    std::memcpy(&path, desc + 0x38, sizeof(path));
    uint16_t name_at = 0u;
    std::memcpy(&name_at, desc + 0x0E, sizeof(name_at));
    uint32_t folder = 0u;
    std::memcpy(&folder, bytes + 0x78, sizeof(folder));
    // the archive's folder length is 0 until it is set; then it must agree
    if (!path || name_at == 0u || (folder != 0u && folder != name_at) || path[name_at - 1u] != '/')
        return false;
    const std::size_t entry_len = std::strlen(entry);
    if (std::size_t(name_at) + entry_len + 1u > out_size)
        return false;
    std::memcpy(out, path, name_at);
    std::memcpy(out + name_at, entry, entry_len + 1u);
    return true;
}

namespace {

bool archive_is_ours(const GameUiRuntime& runtime, void* archive) noexcept
{
    return archive && *static_cast<void* const*>(archive) ==
                          reinterpret_cast<void*>(static_cast<uintptr_t>(runtime.image_base +
                                                                         archive_vtable_rva));
}

template <typename Fn>
void* archive_virtual(void* archive, uint32_t offset) noexcept
{
    const auto vtable = *static_cast<void* const* const*>(archive);
    return vtable[offset / sizeof(void*)];
}

void archive_at_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    const uint64_t base = call.runtime->image_base;
    void* const table =
        *reinterpret_cast<void* const*>(static_cast<uintptr_t>(base + archive_table_global_rva));
    call.more = false;
    call.archive = nullptr;
    if (!table)
        return;
    const auto* bytes = static_cast<const uint8_t*>(table);
    uint32_t first_count = 0u;
    uint32_t later_used = 0u;
    uint32_t later_room = 0u;
    std::memcpy(&first_count, bytes + 0x0C, sizeof(first_count));
    std::memcpy(&later_used, bytes + 0x18, sizeof(later_used));
    std::memcpy(&later_room, bytes + 0x1C, sizeof(later_room));
    // Which of the two is the count is not settled: the smaller never reads a
    // slot past the filled ones.
    uint32_t later_count = std::min(later_used, later_room);
    first_count = std::min(first_count, archive_first_block);
    later_count = std::min(later_count, archive_max_later);
    uint32_t id = 0u;
    void* const* slots = nullptr;
    uint32_t slot = 0u;
    if (call.index < first_count) {
        id = call.index;
        slots = *reinterpret_cast<void* const* const*>(bytes + 0x10);
        slot = call.index;
    } else if (call.index - first_count < later_count) {
        slot = call.index - first_count;
        id = archive_first_block + slot;
        slots = *reinterpret_cast<void* const* const*>(bytes + 0x20);
    } else {
        return;
    }
    call.more = true;
    if (!slots || !slots[slot])
        return;
    using GetCollection = void* (*)(void*, uint32_t);
    const auto get = reinterpret_cast<GetCollection>(
        static_cast<uintptr_t>(base + archive_get_collection_rva));
    void* const archive = get(table, id << 16);
    if (archive_is_ours(*call.runtime, archive))
        call.archive = archive;
    else if (archive)
        call.other_vtable = reinterpret_cast<uintptr_t>(*static_cast<void* const*>(archive));
}

void archive_name_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    using Fn = const char* (*)(void*);
    call.text = reinterpret_cast<Fn>(archive_virtual<Fn>(call.archive, 0x1F0u))(call.archive);
}

void archive_open_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    using Fn = int64_t (*)(void*, const char*, bool);
    const auto open = reinterpret_cast<Fn>(archive_virtual<Fn>(call.archive, 0x20u));
    // the game finds a file by its archive's folder and its name; the bare
    // name too, for an archive whose folder is not set yet
    call.result = -1;
    if (game_archive_full_name(call.archive, call.text, call.full, sizeof(call.full))) {
        call.result = open(call.archive, call.full, true);
        call.full_result = call.result;
    }
    if (call.result < 0)
        call.result = open(call.archive, call.text, true);
    if (call.result >= 0)
        return;
    // found nothing: what the archive looked like (folder length and hash,
    // its file list, whether the game's table holds it)
    const auto* bytes = static_cast<const uint8_t*>(call.archive);
    std::memcpy(&call.folder, bytes + 0x78, sizeof(call.folder));
    std::memcpy(&call.folder_hash, bytes + 0x70, sizeof(call.folder_hash));
    const uint8_t* list = nullptr;
    std::memcpy(&list, bytes + 0x30, sizeof(list));
    if (list) {
        uint32_t count = 0u;
        std::memcpy(&count, list + 0x24, sizeof(count));
        call.files = count;
    }
    const uint8_t* desc = nullptr;
    std::memcpy(&desc, bytes + 8, sizeof(desc));
    if (desc) {
        const void* open_now = nullptr;
        std::memcpy(&open_now, desc + 0x58, sizeof(open_now));
        call.listed_now = open_now == call.archive;
    }
}

// How many files the archive holds: its file list (+0x30) keeps the count at
// +0x24.
void archive_count_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    const auto* bytes = static_cast<const uint8_t*>(call.archive);
    const uint8_t* list = nullptr;
    std::memcpy(&list, bytes + 0x30, sizeof(list));
    uint32_t count = 0u;
    if (list)
        std::memcpy(&count, list + 0x24, sizeof(count));
    call.result = list ? static_cast<int64_t>(count) : -1;
}

void archive_open_index_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    using Fn = void* (*)(void*, uint32_t);
    const auto open = reinterpret_cast<Fn>(call.runtime->image_base + archive_open_index_rva);
    void* const handle = open(call.archive, call.index);
    call.result = handle ? static_cast<int64_t>(reinterpret_cast<intptr_t>(handle)) : -1;
}

// The game's table holds an archive while it is open: its descriptor
// (archive +8) points back at it (+0x58).
void archive_listed_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    const auto* bytes = static_cast<const uint8_t*>(call.archive);
    const uint8_t* desc = nullptr;
    std::memcpy(&desc, bytes + 8, sizeof(desc));
    const void* open_now = nullptr;
    if (desc)
        std::memcpy(&open_now, desc + 0x58, sizeof(open_now));
    call.more = desc && open_now == call.archive;
}

void archive_size_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    using Fn = int32_t (*)(void*, int64_t);
    call.result = reinterpret_cast<Fn>(archive_virtual<Fn>(call.archive, 0x98u))(call.archive,
                                                                                call.handle);
}

void archive_read_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    using Fn = int32_t (*)(void*, int64_t, void*, int32_t);
    call.result = reinterpret_cast<Fn>(archive_virtual<Fn>(call.archive, 0x50u))(
        call.archive, call.handle, call.buffer, call.count);
}

void archive_close_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    using Fn = int32_t (*)(void*, int64_t);
    (void)reinterpret_cast<Fn>(archive_virtual<Fn>(call.archive, 0x88u))(call.archive,
                                                                         call.handle);
    call.closed = true;
}

bool archive_is_ours(const GameUiRuntime& runtime, void* archive) noexcept;

// Closes a file after a fault turned the archive calls off: only while its
// archive is still the game's (checked under the guard too).
void archive_close_after_fault_thunk(void* user)
{
    auto& call = *static_cast<ArchiveCall*>(user);
    if (archive_is_ours(*call.runtime, call.archive))
        archive_close_thunk(user);
}

bool archive_guarded(ArchiveCall& call, GuardedFn fn) noexcept
{
    GameUiRuntime& runtime = *call.runtime;
    if (runtime.archives_faulted.load())
        return false;
    if (call.archive && !archive_is_ours(runtime, call.archive))
        return false;
    if (!invoke_guarded(fn, &call).faulted)
        return true;
    if (!runtime.archives_faulted.exchange(true))
        report(runtime, "game files: a game archive call faulted; reading game files is off "
                        "until the game restarts");
    return false;
}

bool live_archive_at(void* user, uint32_t index, void** out_archive)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.index = index;
    *out_archive = nullptr;
    if (!archive_guarded(call, archive_at_thunk))
        return false;
    *out_archive = call.archive;
    auto& runtime = *call.runtime;
    if (call.other_vtable && runtime.archive_census_on) {
        const uint64_t rel = call.other_vtable - runtime.image_base;
        bool counted = false;
        for (auto& other : runtime.archive_others) {
            if (other.first == rel) {
                ++other.second;
                counted = true;
            }
        }
        if (!counted && runtime.archive_others.size() < 16u)
            runtime.archive_others.emplace_back(rel, 1u);
    }
    return call.more;
}

const char* live_archive_name(void* user, void* archive)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    return archive_guarded(call, archive_name_thunk) ? call.text : nullptr;
}

// What the last open on this thread that found nothing saw, for the log.
thread_local std::string t_open_note;

std::string take_open_note()
{
    std::string note;
    note.swap(t_open_note);
    return note;
}

int64_t live_archive_open(void* user, void* archive, const char* entry)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    call.text = entry;
    if (!archive_guarded(call, archive_open_thunk))
        return -1;
    if (call.result < 0) {
        try {
            char hex[24];
            std::snprintf(hex, sizeof(hex), "%016llX",
                          static_cast<unsigned long long>(call.folder_hash));
            t_open_note = (call.full_result == -2
                               ? std::string("no full name")
                               : "'" + std::string(call.full) + "' " +
                                     std::to_string(call.full_result)) +
                          ", bare " + std::to_string(call.result) + "; folder " +
                          std::to_string(call.folder) + " hash " + hex + ", files " +
                          std::to_string(call.files) +
                          (call.listed_now ? ", listed" : ", not listed");
        } catch (...) {
        }
    }
    return call.result;
}

int64_t live_archive_file_count(void* user, void* archive)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    return archive_guarded(call, archive_count_thunk) ? call.result : -1;
}

int64_t live_archive_open_index(void* user, void* archive, uint32_t index)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    call.index = index;
    return archive_guarded(call, archive_open_index_thunk) ? call.result : -1;
}

bool live_archive_listed(void* user, void* archive)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    return archive_guarded(call, archive_listed_thunk) && call.more;
}

int64_t live_archive_size(void* user, void* archive, int64_t handle)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    call.handle = handle;
    return archive_guarded(call, archive_size_thunk) ? call.result : -1;
}

int32_t live_archive_read(void* user, void* archive, int64_t handle, void* buffer, int32_t count)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    call.handle = handle;
    call.buffer = buffer;
    call.count = count;
    return archive_guarded(call, archive_read_thunk) ? static_cast<int32_t>(call.result) : -1;
}

bool live_archive_close(void* user, void* archive, int64_t handle)
{
    ArchiveCall call{static_cast<GameUiRuntime*>(user)};
    call.archive = archive;
    call.handle = handle;
    // A size or read fault on this very file turned new archive calls off; the
    // file it left open is still closed, once, under the guard.
    if (call.runtime->archives_faulted.load(std::memory_order_acquire))
        return archive && !invoke_guarded(archive_close_after_fault_thunk, &call).faulted && call.closed;
    return archive_guarded(call, archive_close_thunk) && call.closed;
}

void fill_archive_calls(GameUiRuntime& runtime) noexcept
{
    auto& calls = runtime.archives;
    calls.archive_at = &live_archive_at;
    calls.archive_name = &live_archive_name;
    calls.open = &live_archive_open;
    calls.size = &live_archive_size;
    calls.read = &live_archive_read;
    calls.close = &live_archive_close;
    calls.listed = &live_archive_listed;
    calls.file_count = &live_archive_file_count;
    calls.open_index = &live_archive_open_index;
    calls.user = &runtime;
}

// Live texture-set calls. Each runs under the scripts' UI lock (as the
// natives do) and the fault guard; a fault turns texture sets off for the
// session.
struct TextureSetCall {
    GameUiRuntime* runtime = nullptr;
    uint64_t key = 0u;
    uint32_t index = 0u;
    void* object = nullptr;
    bool found = false;
    bool loaded = false;
};

template <typename T>
T read_game_global(uint64_t base, uint32_t rva) noexcept
{
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(static_cast<uintptr_t>(base + rva)),
                sizeof(value));
    return value;
}

void txd_find_thunk(void* user)
{
    auto& call = *static_cast<TextureSetCall*>(user);
    const uint64_t base = call.runtime->image_base;
    call.found = false;
    const auto count = read_game_global<uint32_t>(base, txd_bucket_count_rva);
    const auto* buckets = read_game_global<const uint32_t*>(base, txd_buckets_rva);
    const auto* entries = read_game_global<const uint8_t*>(base, txd_entries_rva);
    if (count == 0u || !buckets || !entries)
        return;
    uint32_t at = buckets[call.key % count];
    for (uint32_t steps = 0u; at != 0xFFFFFFFFu && steps < (1u << 20); ++steps) {
        const uint8_t* entry = entries + static_cast<std::size_t>(at) * 16u;
        uint64_t key = 0u;
        uint32_t slot = 0u;
        std::memcpy(&key, entry, sizeof(key));
        std::memcpy(&slot, entry + 8, sizeof(slot));
        if (key == call.key) {
            if (slot == 0xFFFFFFFFu || (slot & 0x3FFFFFu) == 0x3FFFFFu)
                return;
            const auto module = read_game_global<uint32_t>(base, txd_module_id_rva);
            call.index = ((module & 0x3Fu) << 22) | (slot & 0x3FFFFFu);
            call.found = true;
            return;
        }
        std::memcpy(&at, entry + 12, sizeof(at));
    }
}

void txd_loaded_thunk(void* user)
{
    auto& call = *static_cast<TextureSetCall*>(user);
    const uint64_t base = call.runtime->image_base;
    const auto first = read_game_global<uint32_t>(base, txd_first_index_rva);
    const uint32_t streaming = (first + (call.index & 0x3FFFFFu)) & 0x0FFFFFFFu;
    using Fn = bool (*)(uint32_t);
    call.loaded = reinterpret_cast<Fn>(static_cast<uintptr_t>(base + txd_loaded_rva))(streaming);
}

void txd_request_thunk(void* user)
{
    auto& call = *static_cast<TextureSetCall*>(user);
    using Fn = void* (*)(void*, uint32_t);
    (void)reinterpret_cast<Fn>(static_cast<uintptr_t>(call.runtime->image_base +
                                                      txd_resource_ctor_rva))(call.object,
                                                                              call.index);
}

void txd_release_thunk(void* user)
{
    auto& call = *static_cast<TextureSetCall*>(user);
    using Fn = void (*)(void*);
    reinterpret_cast<Fn>(static_cast<uintptr_t>(call.runtime->image_base +
                                                txd_resource_release_rva))(call.object);
}

bool texture_set_guarded(TextureSetCall& call, GuardedFn fn) noexcept
{
    GameUiRuntime& runtime = *call.runtime;
    if (runtime.texture_sets_faulted.load())
        return false;
    bool faulted = !call_lock(runtime, true);
    if (!faulted) {
        faulted = invoke_guarded(fn, &call).faulted;
        faulted = !call_lock(runtime, false) || faulted;
    }
    if (!faulted)
        return true;
    if (!runtime.texture_sets_faulted.exchange(true))
        report(runtime, "game ui: a game texture-set call faulted; texture sets are off until "
                        "the game restarts");
    return false;
}

bool txd_object_is_ours(const GameUiRuntime& runtime, const void* object) noexcept
{
    void* vtable = nullptr;
    std::memcpy(&vtable, object, sizeof(vtable));
    return vtable == reinterpret_cast<void*>(
                         static_cast<uintptr_t>(runtime.image_base + txd_resource_vtable_rva));
}

bool live_txd_find(void* user, uint64_t key, uint32_t* out_index)
{
    TextureSetCall call{static_cast<GameUiRuntime*>(user)};
    call.key = key;
    if (!texture_set_guarded(call, txd_find_thunk) || !call.found)
        return false;
    *out_index = call.index;
    return true;
}

int32_t live_txd_loaded(void* user, uint32_t index)
{
    TextureSetCall call{static_cast<GameUiRuntime*>(user)};
    call.index = index;
    if (!texture_set_guarded(call, txd_loaded_thunk))
        return -1;
    return call.loaded ? 1 : 0;
}

bool live_txd_request(void* user, uint32_t index, void* object)
{
    TextureSetCall call{static_cast<GameUiRuntime*>(user)};
    call.index = index;
    call.object = object;
    return texture_set_guarded(call, txd_request_thunk) && txd_object_is_ours(*call.runtime, object);
}

int32_t live_txd_release(void* user, void* object)
{
    TextureSetCall call{static_cast<GameUiRuntime*>(user)};
    call.object = object;
    if (call.runtime->texture_sets_faulted.load(std::memory_order_acquire))
        return 0; // not tried
    if (!txd_object_is_ours(*call.runtime, object))
        return 1; // nothing of ours in it to give back
    return texture_set_guarded(call, txd_release_thunk) ? 1 : -1;
}

void fill_texture_set_calls(GameUiRuntime& runtime) noexcept
{
    // The UI lock the calls run under, checked with the set symbols (the HUD
    // and radio paths may not have bound it).
    const auto at = [&runtime](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(runtime.image_base + rva));
    };
    runtime.game.native_lock = at(hud_lock_object_rva);
    runtime.game.lock = reinterpret_cast<void (*)(void*)>(at(hud_lock_rva));
    runtime.game.unlock = reinterpret_cast<void (*)(void*)>(at(hud_unlock_rva));
    auto& calls = runtime.game.texture_sets;
    calls.find = &live_txd_find;
    calls.loaded = &live_txd_loaded;
    calls.request = &live_txd_request;
    calls.release = &live_txd_release;
    calls.user = &runtime;
}

bool verify_picture_gate(uint64_t image_base, uint32_t image_size) noexcept
{
    if (image_base == 0u || image_size == 0u)
        return false;
    struct Site {
        uint32_t rva;
        const char* bytes;
    };
    static constexpr Site sites[] = {
        {0x13B88D7u, "E8 44 01 00 00"}, {0x22CAD03u, "E8 18 DD 0E FF"},
        {0x15BE764u, "E8 F7 01 00 00"}, {0x173CB25u, "E8 F6 BE C7 FF"},
        {0x13B89C7u, "E8 04 10 5B 00"},
    };
    for (const auto& site : sites) {
        if (static_cast<uint64_t>(site.rva) + 5u > image_size)
            return false;
        if (!pattern_matches(reinterpret_cast<const void*>(
                                 static_cast<uintptr_t>(image_base + site.rva)),
                             site.bytes))
            return false;
    }
    return true;
}

void fill_page_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.alert_manager = reinterpret_cast<void* (*)()>(at(0x53D54B0u));
    game.alert_push = reinterpret_cast<uint64_t (*)(
        void*, uint32_t, const char*, const void*, uint8_t, uint32_t)>(at(0x23598B0u));
    game.alert_remove =
        reinterpret_cast<void (*)(void*, uint64_t)>(at(0x2358900u));
    game.alert_update = reinterpret_cast<void (*)(void*, uint64_t, uint32_t, const char*)>(
        at(0x2359A50u));
}

void fill_pause_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.pause_parse_array =
        reinterpret_cast<void (*)(void*, void*, void*)>(at(0x4062610u));
    game.pause_copy_element = reinterpret_cast<void* (*)(void*)>(at(0x40786E0u));
    game.pause_insert_after = reinterpret_cast<void (*)(void*, void*)>(at(0x4FB59E0u));
    game.pause_attach =
        reinterpret_cast<void (*)(void*, void*, uint8_t)>(at(0x57E5AB0u));
    game.pause_send = reinterpret_cast<void (*)(void*, void*)>(at(0x591110u));
    game.pause_route = reinterpret_cast<int (*)(void*, void*)>(at(0x22BEE30u));
    game.pause_find_attribute =
        reinterpret_cast<void* (*)(void*, const char*)>(at(pause_find_attribute_rva));
    game.pause_is_panel = reinterpret_cast<void* (*)(void*)>(at(0x593240u));
}

void fill_settings_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.settings_section_count =
        reinterpret_cast<int (*)(void*, uint32_t*)>(at(0x239E0A0u));
    game.settings_row_maker = reinterpret_cast<void* (*)(void*)>(at(0x23A1050u));
    game.settings_growth = reinterpret_cast<void (*)(void*, uint32_t)>(at(0x22BE480u));
    game.settings_section_find =
        reinterpret_cast<void* (*)(void*, uint32_t*)>(at(0x239E120u));
    game.settings_value_change =
        reinterpret_cast<void (*)(void*, void*)>(at(0x23A7A20u));
    game.settings_row_refresh = reinterpret_cast<void (*)(void*)>(at(0x23A39C0u));
    game.settings_row_labels = reinterpret_cast<void (*)(void*)>(at(0x23A36D0u));
}

struct DataCheckProbe {
    const void* address = nullptr;
    uint64_t value = 0u;
};

void data_check_probe_thunk(void* user)
{
    auto& probe = *static_cast<DataCheckProbe*>(user);
    std::memcpy(&probe.value, probe.address, sizeof(probe.value));
}

bool verify_data_checks(
    const DataPointerCheck* checks,
    std::size_t count,
    uint64_t image_base,
    uint32_t image_size) noexcept
{
    if (image_base == 0u || image_size == 0u)
        return count == 0u;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& check = checks[i];
        const uint64_t at = static_cast<uint64_t>(check.rva) + check.offset;
        if (at + sizeof(uint64_t) > image_size)
            return false;
        DataCheckProbe probe{
            reinterpret_cast<const void*>(static_cast<uintptr_t>(image_base + at)), 0u};
        if (invoke_guarded(data_check_probe_thunk, &probe).faulted)
            return false;
        if (probe.value != image_base + check.value_rva)
            return false;
    }
    return true;
}

void fill_phone_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.phone_lock_object = at(hud_lock_object_rva);
    game.phone_lock = reinterpret_cast<void (*)(void*)>(at(hud_lock_rva));
    game.phone_unlock = reinterpret_cast<void (*)(void*)>(at(hud_unlock_rva));
    game.phone_notify_field =
        reinterpret_cast<void (*)(void*)>(at(0x1517F10u));
    game.phone_notify_cleared =
        reinterpret_cast<void (*)(void*)>(at(0x5A74BB0u));
    game.phone_notify_appended =
        reinterpret_cast<void (*)(void*)>(at(0x44D1310u));
    game.phone_notify_removed =
        reinterpret_cast<void (*)(void*, uint32_t)>(at(0x5E526E0u));
    game.phone_new =
        reinterpret_cast<void (*)(void**, void*)>(at(0x7CD470u));
    game.phone_array_store =
        reinterpret_cast<void (*)(void*, uint32_t, void*)>(at(0x3DFDBB0u));
    game.phone_new_array = reinterpret_cast<void* (*)(uint32_t, uint32_t, void*)>(
        at(0xAEB590u));
}

void fill_phone_contact_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    game.phone_resolve_ui_handle = reinterpret_cast<void* (*)(uint32_t)>(
        static_cast<uintptr_t>(image_base + phone_resolve_binding_rva));
    game.phone_vm_thread_id = &phone_vm_thread_id;
    game.phone_binding_registry =
        reinterpret_cast<const void*>(static_cast<uintptr_t>(image_base + phone_binding_table_rva));
    game.phone_young_base =
        reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(image_base + phone_young_base_rva));
    game.phone_old_base =
        reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(image_base + phone_old_base_rva));
    game.phone_cards =
        reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(image_base + phone_cards_rva));
}

void fill_phone_item_source_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    game.phone_item_source_bind =
        reinterpret_cast<void (*)(void*, uint32_t, uint32_t, uint32_t, uint32_t)>(
            static_cast<uintptr_t>(image_base + phone_item_source_bind_rva));
    game.phone_item_source_reset =
        reinterpret_cast<void (*)(void*, uint32_t, int32_t)>(
            static_cast<uintptr_t>(image_base + phone_item_source_reset_rva));
}

void fill_map_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto at = [image_base](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + rva));
    };
    game.map_style_table = static_cast<const uint8_t* const*>(at(map_style_table_rva));
    game.map_sprite_vtable = at(map_sprite_vtable_rva);
    game.map_colour_vtable = at(map_colour_vtable_rva);
}

void fill_map_sprite_symbols(uint64_t image_base, GameUiGame& game) noexcept
{
    const auto* const table = reinterpret_cast<const uint8_t* const*>(
        static_cast<uintptr_t>(image_base + map_sprite_table_rva));
    game.map_sprite_table = table;
    g_map_sprite_table.store(table, std::memory_order_release);
}

} // namespace

uint64_t game_ui_picture_key(std::string_view name) noexcept
{
    return picture_key_for_name(name);
}

namespace {

std::atomic<GameUiRuntime*> g_active_runtime{nullptr};
GameUiPictureTrampolines g_picture_trampolines{};

bool find_picture_by_key(
    GameUiRuntime& runtime,
    uint64_t key,
    uint64_t& picture_key,
    uint32_t& texture_hash,
    uint32_t& width,
    uint32_t& height) noexcept
{
    if (key == 0u)
        return false;
    std::lock_guard<std::mutex> guard(runtime.picture_mutex);
    auto lookup = [&](uint64_t candidate) -> bool {
        for (const auto& entry : runtime.pictures) {
            if (entry.key == candidate) {
                picture_key = entry.key;
                texture_hash = entry.texture_hash;
                width = entry.width;
                height = entry.height;
                return true;
            }
        }
        return false;
    };
    if (lookup(key))
        return true;
    for (const auto& alias : runtime.aliases) {
        if (alias.asset_key == key && alias.picture_key != 0u)
            return lookup(alias.picture_key);
    }
    return false;
}

struct OverrideCall {
    GameUiGame* game = nullptr;
    const void* context = nullptr;
    const void* data = nullptr;
    const void* place = nullptr;
    uint32_t hash = 0u;
    uint64_t key = 0u;
    void* result = nullptr;
};

void override_store_thunk(void* user)
{
    auto& call = *static_cast<OverrideCall*>(user);
    if (!call.game->store_picture || !call.context || !call.data || !call.place)
        return;
    void* renderer = nullptr;
    uint32_t flags = 0u;
    alignas(16) std::array<float, 4> rectangle{};
    std::memcpy(&renderer, static_cast<const uint8_t*>(call.context) + 0x18u, sizeof(renderer));
    std::memcpy(&flags, static_cast<const uint8_t*>(call.data) + 0x10u, sizeof(flags));
    std::memcpy(rectangle.data(), call.place, sizeof(rectangle));
    if (renderer) {
        // The lookup calls the wrapper itself and returns the renderer's image reference.
        call.result = call.game->store_picture(renderer, flags, call.key, call.hash,
                                               rectangle.data());
    }
}

bool find_override_picture(
    GameUiRuntime* runtime, uint64_t key, uint64_t& picture, uint32_t& hash,
    uint32_t& width, uint32_t& height) noexcept
{
    // Keep the existing bounds on native UI image overrides.
    constexpr uint64_t wallpaper = 0xC58E8A5D46542B25ull;
    constexpr uint64_t blurred_wallpaper = 0x54F160E4511CF7A3ull;
    return runtime && runtime->picture_override.load(std::memory_order_acquire) &&
           key != wallpaper && key != blurred_wallpaper &&
           find_picture_by_key(*runtime, key, picture, hash, width, height) &&
           width > 0u && height > 0u && width <= 512u && height <= 512u;
}

using AssetOverrideFn = void* (*)(void*, void*, uint64_t, void*);
using ReadyFn = uint8_t (*)(const void*);
using SizeFn = void (*)(float*, uint64_t);

} // namespace

GameUiPictureTrampolines& game_ui_picture_trampolines() noexcept
{
    return g_picture_trampolines;
}

void game_ui_set_override_ready(GameUiRuntime& runtime, bool ready) noexcept
{
    runtime.picture_override.store(
        ready && runtime.picture_ready.load(std::memory_order_acquire), std::memory_order_release);
    g_active_runtime.store(&runtime, std::memory_order_release);
    refresh_game_ui_status(runtime);
}

extern "C" void* VISE_CALL game_ui_asset_override(
    void* context,
    void* data,
    uint64_t asset_key,
    void* place) noexcept
{
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    uint64_t picture_key = 0u;
    uint32_t hash = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    if (find_override_picture(runtime, asset_key, picture_key, hash, width, height)) {
        OverrideCall call{&runtime->game, context, data, place, hash, picture_key};
        if (!invoke_guarded(override_store_thunk, &call).faulted && call.result)
            return call.result;
    }
    const auto original = reinterpret_cast<AssetOverrideFn>(
        g_picture_trampolines.asset.load(std::memory_order_acquire));
    return original ? original(context, data, asset_key, place) : nullptr;
}

extern "C" uint8_t VISE_CALL game_ui_picture_ready(const void* reference) noexcept
{
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (runtime && runtime->picture_override.load(std::memory_order_acquire) && reference) {
        uint64_t key = 0u;
        std::memcpy(&key, static_cast<const uint8_t*>(reference) + 8u, sizeof(key));
        uint64_t picture_key = 0u;
        uint32_t hash = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (find_override_picture(runtime, key, picture_key, hash, width, height))
            return 1u;
    }
    const auto original = reinterpret_cast<ReadyFn>(
        g_picture_trampolines.ready.load(std::memory_order_acquire));
    return original ? original(reference) : 0u;
}

extern "C" void VISE_CALL game_ui_picture_size(float* out_size, uint64_t key) noexcept
{
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    uint64_t picture_key = 0u;
    uint32_t hash = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    if (out_size && find_override_picture(runtime, key, picture_key, hash, width, height)) {
        out_size[0] = static_cast<float>(width);
        out_size[1] = static_cast<float>(height);
        return;
    }
    const auto original = reinterpret_cast<SizeFn>(
        g_picture_trampolines.size.load(std::memory_order_acquire));
    if (original)
        original(out_size, key);
    else if (out_size) {
        out_size[0] = 0.0f;
        out_size[1] = 0.0f;
    }
}

namespace {

// One archive seen through the calls of all of them, so read_game_file reads
// only it.
struct OneArchive {
    const GameArchiveCalls* calls = nullptr;
    void* archive = nullptr;
};

bool one_archive_at(void* user, uint32_t index, void** out)
{
    *out = index == 0u ? static_cast<OneArchive*>(user)->archive : nullptr;
    return index == 0u;
}
const char* one_archive_name(void* user, void* archive)
{
    const auto& one = *static_cast<OneArchive*>(user);
    return one.calls->archive_name(one.calls->user, archive);
}
int64_t one_archive_open(void* user, void* archive, const char* entry)
{
    const auto& one = *static_cast<OneArchive*>(user);
    return one.calls->open(one.calls->user, archive, entry);
}
int64_t one_archive_size(void* user, void* archive, int64_t handle)
{
    const auto& one = *static_cast<OneArchive*>(user);
    return one.calls->size(one.calls->user, archive, handle);
}
int32_t one_archive_read(void* user, void* archive, int64_t handle, void* buffer, int32_t count)
{
    const auto& one = *static_cast<OneArchive*>(user);
    return one.calls->read(one.calls->user, archive, handle, buffer, count);
}
bool one_archive_close(void* user, void* archive, int64_t handle)
{
    const auto& one = *static_cast<OneArchive*>(user);
    return one.calls->close(one.calls->user, archive, handle);
}

std::atomic<void*> g_archive_create_original{nullptr};
std::atomic<void*> g_archive_create_plain_original{nullptr};
using ArchiveCreateFn = void** (*)(void*, void**, uint64_t, void*, void*, uint64_t, uint64_t);
using ArchiveCreatePlainFn = void** (*)(void*, void**, void*, void*);

// After a factory made an archive: hand it on when it is new and of the class
// VISE reads.
void archive_made(void** out, void* before, bool readable) noexcept
{
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (!runtime || !out)
        return;
    void* const archive = *out;
    if (archive && archive != before && archive_is_ours(*runtime, archive))
        game_ui_archive_opened(*runtime, archive, readable);
}

} // namespace

namespace {

// Reads that failed as their archive opened are tried again this often, this
// many times at most (twenty seconds), while the game's table holds it.
constexpr auto opened_poll_every = std::chrono::milliseconds(100);
constexpr uint32_t opened_most_tries = 200u;

struct OpenedFile {
    const char* archive;
    const char* entry;
};

OpenedFile opened_file(bool font) noexcept
{
    return font ? OpenedFile{"scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx"}
                : OpenedFile{"scaleform_platform_xbsx.rpf", "input_icons.gfx"};
}

// One file from one archive the game has open; on failure `why` carries what
// the archive looked like.
bool read_from_one(GameUiRuntime& runtime, const GameArchiveCalls& calls, void* archive,
                   bool font, std::vector<uint8_t>& bytes, std::string& why)
{
    OneArchive one{&calls, archive};
    GameArchiveCalls view;
    view.archive_at = &one_archive_at;
    view.archive_name = &one_archive_name;
    view.open = &one_archive_open;
    view.size = &one_archive_size;
    view.read = &one_archive_read;
    view.close = &one_archive_close;
    view.user = &one;
    const OpenedFile file = opened_file(font);
    (void)take_open_note();
    if (read_game_file(view, file.archive, file.entry, bytes, why))
        return true;
    const std::string note = take_open_note();
    if (!note.empty())
        why += " [" + note + "]";
    // the game finds its own files by place: the wanted one is the smallest
    // movie in its archive (the Latin font library; the button movie)
    std::string by_place;
    std::string seen;
    if (read_smallest_movie(calls, archive, bytes, by_place, seen)) {
        report(runtime, ("game ui atlas: read " + std::string(file.entry) + " by its place in " +
                         file.archive + " (" + seen + ")")
                            .c_str());
        return true;
    }
    why += "; by place: " + by_place;
    return false;
}

// One file from the archive table as it is now: by name, else (the game refuses
// names for these) by its place, like an archive caught as it opened.
bool read_live_file(GameUiRuntime& runtime, bool font, std::vector<uint8_t>& bytes, std::string& why)
{
    const GameArchiveCalls& calls = runtime.archives;
    const OpenedFile file = opened_file(font);
    if (read_game_file(calls, file.archive, file.entry, bytes, why))
        return true;
    void* const archive = find_game_archive(calls, file.archive);
    if (!archive)
        return false;
    std::string by_place;
    std::string seen;
    if (read_smallest_movie(calls, archive, bytes, by_place, seen)) {
        report(runtime, ("game ui atlas: read " + std::string(file.entry) + " by its place in " +
                         file.archive + " (" + seen + ")")
                            .c_str());
        return true;
    }
    why += "; by place: " + by_place;
    return false;
}

// Under opened_mutex.
void note_opened_failure(GameUiRuntime& runtime, const std::string& why)
{
    runtime.opened_reason = why;
    if (runtime.opened_first_reason.empty())
        runtime.opened_first_reason = why;
}

void opened_poller_main(GameUiRuntime* runtime) noexcept
{
    while (!runtime->opened_poller_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(opened_poll_every);
        if (runtime->opened_poller_stop.load(std::memory_order_acquire))
            break;
        if (game_ui_archive_poll(*runtime))
            continue;
        // nothing left: stop, unless a read was added meanwhile
        std::lock_guard<std::mutex> guard(runtime->opened_poller_mutex);
        bool left = false;
        {
            std::lock_guard<std::mutex> opened(runtime->opened_mutex);
            left = !runtime->opened_pending.empty();
        }
        if (!left) {
            runtime->opened_poller_running = false;
            return;
        }
    }
    std::lock_guard<std::mutex> guard(runtime->opened_poller_mutex);
    runtime->opened_poller_running = false;
}

void start_opened_poller(GameUiRuntime& runtime) noexcept
{
    if (!runtime.opened_poller_on)
        return;
    try {
        std::lock_guard<std::mutex> guard(runtime.opened_poller_mutex);
        if (runtime.opened_poller_stop.load(std::memory_order_acquire) ||
            runtime.opened_poller_running)
            return;
        if (runtime.opened_poller.joinable())
            runtime.opened_poller.join(); // it has finished
        runtime.opened_poller_running = true;
        runtime.opened_poller = std::thread(&opened_poller_main, &runtime);
    } catch (...) {
        runtime.opened_poller_running = false;
    }
}

void stop_opened_poller(GameUiRuntime& runtime) noexcept
{
    try {
        std::thread poller;
        {
            std::lock_guard<std::mutex> guard(runtime.opened_poller_mutex);
            runtime.opened_poller_stop.store(true, std::memory_order_release);
            poller = std::move(runtime.opened_poller);
        }
        if (poller.joinable())
            poller.join();
    } catch (...) {
    }
}

} // namespace

void game_ui_archive_opened(GameUiRuntime& runtime, void* archive, bool readable) noexcept
{
    if (!archive || !runtime.archives_ready || runtime.archives_faulted.load(std::memory_order_acquire))
        return;
    // a copy: init_game_ui clears and refills them while the game opens archives
    const GameArchiveCalls calls = runtime.archives;
    if (!calls.archive_name || !calls.open || !calls.size || !calls.read || !calls.close)
        return;
    const char* const name = calls.archive_name(calls.user, archive);
    if (!name)
        return;
    try {
        const std::string_view text(name);
        bool font = false;
        {
            std::lock_guard<std::mutex> guard(runtime.opened_mutex);
            ++runtime.opened_count;
            if ((game_name_holds(text, "scaleform") || game_name_holds(text, "font")) &&
                runtime.opened_names.size() < 24u &&
                std::find(runtime.opened_names.begin(), runtime.opened_names.end(), text) ==
                    runtime.opened_names.end())
                runtime.opened_names.emplace_back(text);
            if (!readable)
                return;
            // a few tries each at most; a copy read once is kept for the session
            if (game_archive_is(text, "scaleform_fontlib.rpf") && runtime.opened_fontlib.empty() &&
                runtime.opened_font_tries < 3u) {
                ++runtime.opened_font_tries;
                font = true;
            } else if (game_archive_is(text, "scaleform_platform_xbsx.rpf") &&
                       runtime.opened_icons.empty() && runtime.opened_icon_tries < 3u) {
                ++runtime.opened_icon_tries;
                font = false;
            } else {
                return;
            }
        }
        // read with the lock let go: the game's read must not wait on it
        std::string why;
        std::vector<uint8_t> bytes;
        const bool read = read_from_one(runtime, calls, archive, font, bytes, why);
        // the game may still be setting the archive up: tried again while
        // its table holds it
        const bool listed = !read && calls.listed && calls.listed(calls.user, archive);
        {
            std::lock_guard<std::mutex> guard(runtime.opened_mutex);
            if (read) {
                auto& want = font ? runtime.opened_fontlib : runtime.opened_icons;
                if (want.empty())
                    want = std::move(bytes);
                return;
            }
            note_opened_failure(runtime,
                                listed ? why : why + "; not in the game's archive table");
            if (!listed)
                return;
            GameUiRuntime::PendingRead pending;
            pending.archive = archive;
            pending.font = font;
            pending.tries = 1u;
            pending.since = std::chrono::steady_clock::now();
            runtime.opened_pending.push_back(pending);
        }
        start_opened_poller(runtime);
    } catch (...) {
    }
}

bool game_ui_archive_poll(GameUiRuntime& runtime) noexcept
{
    try {
        std::vector<GameUiRuntime::PendingRead> pending;
        {
            std::lock_guard<std::mutex> guard(runtime.opened_mutex);
            pending.swap(runtime.opened_pending);
        }
        if (pending.empty())
            return false;
        const GameArchiveCalls calls = runtime.archives;
        const bool usable = !runtime.archives_faulted.load(std::memory_order_acquire) &&
                            calls.listed && calls.archive_name && calls.open && calls.size &&
                            calls.read && calls.close;
        std::vector<GameUiRuntime::PendingRead> keep;
        for (auto& one : pending) {
            const OpenedFile file = opened_file(one.font);
            {
                std::lock_guard<std::mutex> guard(runtime.opened_mutex);
                if (!(one.font ? runtime.opened_fontlib : runtime.opened_icons).empty())
                    continue; // read meanwhile
            }
            if (!usable || !calls.listed(calls.user, one.archive)) {
                const std::string line = std::string(file.entry) +
                                         ": its archive closed before it could be read (" +
                                         std::to_string(one.tries) + " tries)";
                {
                    std::lock_guard<std::mutex> guard(runtime.opened_mutex);
                    note_opened_failure(runtime, line);
                }
                report(runtime, ("game ui atlas: " + line).c_str());
                continue;
            }
            ++one.tries;
            std::string why;
            std::vector<uint8_t> bytes;
            if (read_from_one(runtime, calls, one.archive, one.font, bytes, why)) {
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - one.since)
                                        .count();
                {
                    std::lock_guard<std::mutex> guard(runtime.opened_mutex);
                    auto& want = one.font ? runtime.opened_fontlib : runtime.opened_icons;
                    if (want.empty())
                        want = std::move(bytes);
                }
                report(runtime, ("game ui atlas: read " + std::string(file.entry) + " on try " +
                                 std::to_string(one.tries) + ", " + std::to_string(waited) +
                                 " ms after its archive opened")
                                    .c_str());
                continue;
            }
            if (one.tries >= opened_most_tries) {
                const std::string line = why + " (gave up after " + std::to_string(one.tries) +
                                         " tries)";
                {
                    std::lock_guard<std::mutex> guard(runtime.opened_mutex);
                    note_opened_failure(runtime, line);
                }
                report(runtime, ("game ui atlas: " + line).c_str());
                continue;
            }
            {
                std::lock_guard<std::mutex> guard(runtime.opened_mutex);
                runtime.opened_reason = why;
            }
            keep.push_back(one);
        }
        std::lock_guard<std::mutex> guard(runtime.opened_mutex);
        runtime.opened_pending.insert(runtime.opened_pending.end(), keep.begin(), keep.end());
        return !runtime.opened_pending.empty();
    } catch (...) {
        return false;
    }
}

extern "C" void** VISE_CALL game_ui_archive_create(void* source, void** out, uint64_t a3, void* a4,
                                                   void* a5, uint64_t a6, uint64_t a7) noexcept
{
    const auto original =
        reinterpret_cast<ArchiveCreateFn>(g_archive_create_original.load(std::memory_order_acquire));
    // on a failed open the factory leaves *out as it was: only a new one counts
    void* const before = out ? *out : nullptr;
    void** const result = original ? original(source, out, a3, a4, a5, a6, a7) : out;
    archive_made(out, before, true);
    return result;
}

extern "C" void** VISE_CALL game_ui_archive_create_plain(void* source, void** out, void* a3,
                                                         void* a4) noexcept
{
    const auto original = reinterpret_cast<ArchiveCreatePlainFn>(
        g_archive_create_plain_original.load(std::memory_order_acquire));
    void* const before = out ? *out : nullptr;
    void** const result = original ? original(source, out, a3, a4) : out;
    // made without being opened: its name only
    archive_made(out, before, false);
    return result;
}

bool game_ui_archive_watch_start(GameUiRuntime& runtime, uint64_t image_base,
                                 uint32_t image_size) noexcept
{
    uint32_t verified = 0u;
    uint32_t missing = 0u;
    if (!verify_symbols(archive_symbols, archive_symbol_count, image_base, image_size, verified,
                        missing) ||
        !verify_data_checks(archive_data_checks, archive_data_check_count, image_base, image_size) ||
        archive_table_global_rva >= image_size)
        return false;
    runtime.image_base = image_base;
    fill_archive_calls(runtime);
    {
        // A watch after a shutdown: the stopped poller may run again.
        std::lock_guard<std::mutex> guard(runtime.opened_poller_mutex);
        if (runtime.opened_poller.joinable() && !runtime.opened_poller_running)
            runtime.opened_poller.join();
        runtime.opened_poller_stop.store(false, std::memory_order_release);
    }
    runtime.opened_poller_on = true; // reads that fail as an archive opens are tried again
    runtime.archives_ready = true;
    runtime.archive_watch_on.store(true, std::memory_order_release);
    g_active_runtime.store(&runtime, std::memory_order_release);
    return true;
}

std::atomic<void*>* game_ui_archive_original(bool plain) noexcept
{
    return plain ? &g_archive_create_plain_original : &g_archive_create_original;
}

namespace {

std::atomic<void*> g_radio_original{nullptr};
using RadioParserFn = void (*)(void*, void*);

void cache_radio_title_entries(
    GameUiRuntime& runtime,
    const uint8_t* storage,
    uint16_t count) noexcept
{
    runtime.radio_title_count = count;
    runtime.radio_title_entries.clear();
    if (count == 0u)
        return;
    try {
        runtime.radio_title_entries.assign(storage, storage + static_cast<std::size_t>(count) *
                                                                    radio_entry_size);
    } catch (...) {
        runtime.radio_title_count = 0u;
    }
}

struct RadioRebuildCall {
    GameUiRuntime* runtime = nullptr;
    std::size_t title_count = 0u;
    std::size_t total = 0u;
    bool ok = false;
};

void radio_rebuild_thunk(void* user)
{
    auto& call = *static_cast<RadioRebuildCall*>(user);
    GameUiRuntime& runtime = *call.runtime;
    if (!runtime.game.allocate || !runtime.radio_object)
        return;
    auto* const storage = static_cast<uint8_t*>(
        runtime.game.allocate(static_cast<uint64_t>(call.total * radio_entry_size)));
    if (!storage && call.total != 0u)
        return;

    if (call.title_count != 0u) {
        if (runtime.radio_title_entries.size() != call.title_count * radio_entry_size)
            return;
        std::memcpy(storage, runtime.radio_title_entries.data(),
                    call.title_count * radio_entry_size);
    }

    std::size_t index = call.title_count;
    for (const auto& station : runtime.radio_stations) {
        if (station.id == 0u)
            continue;
        auto* const entry = storage + index * radio_entry_size;
        std::memset(entry, 0, radio_entry_size);
        std::memcpy(entry + 0u, &station.station_name, sizeof(station.station_name));
        std::memcpy(entry + 4u, &station.display_name, sizeof(station.display_name));
        std::memcpy(entry + 8u, &station.icon_key, sizeof(station.icon_key));
        std::memcpy(entry + 0x10u, &station.icon_hash, sizeof(station.icon_hash));
        ++index;
    }

    auto* const radio = static_cast<uint8_t*>(runtime.radio_object);
    *reinterpret_cast<void**>(radio + 8u) = storage;
    *reinterpret_cast<uint16_t*>(radio + 0x10u) = static_cast<uint16_t>(call.total);
    *reinterpret_cast<uint16_t*>(radio + 0x12u) = static_cast<uint16_t>(call.total);
    call.ok = true;
}

bool rebuild_radio_table_locked(GameUiRuntime& runtime) noexcept
{
    if (!runtime.radio_object || !runtime.game.allocate)
        return false;

    std::size_t ours = 0u;
    for (const auto& station : runtime.radio_stations) {
        if (station.id != 0u)
            ++ours;
    }
    const std::size_t title_count = runtime.radio_title_count;
    const std::size_t total = title_count + ours;
    if (total > radio_max_entries)
        return false;

    RadioRebuildCall call{&runtime, title_count, total, false};
    const auto fault = invoke_guarded(radio_rebuild_thunk, &call);
    if (fault.faulted) {
        runtime.radio_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: radio table rebuild faulted; radio is off until the game restarts");
        return false;
    }
    return call.ok;
}

struct RadioParseProbe {
    uint64_t image_base = 0u;
    void* radio = nullptr;
    uint8_t* storage = nullptr;
    uint16_t count = 0u;
    bool valid = false;
};

void radio_parse_probe_thunk(void* user)
{
    auto& probe = *static_cast<RadioParseProbe*>(user);
    if (!probe.radio)
        return;
    if (*reinterpret_cast<void* const*>(probe.radio) !=
        reinterpret_cast<const void*>(static_cast<uintptr_t>(probe.image_base + radio_vtable_rva)))
        return;
    auto* const bytes = static_cast<uint8_t*>(probe.radio);
    probe.count = *reinterpret_cast<uint16_t*>(bytes + 0x10u);
    probe.storage = *reinterpret_cast<uint8_t**>(bytes + 8u);
    probe.valid = true;
}

void apply_radio_after_parse(GameUiRuntime& runtime, void* radio) noexcept
{
    if (!radio || runtime.radio_disabled.load(std::memory_order_acquire))
        return;
    RadioParseProbe probe{runtime.image_base, radio, nullptr, 0u, false};
    const auto fault = invoke_guarded(radio_parse_probe_thunk, &probe);
    if (fault.faulted) {
        runtime.radio_disabled.store(true, std::memory_order_release);
        report(runtime, "game ui: radio parser probe faulted; radio is off until the game restarts");
        return;
    }
    if (!probe.valid)
        return;
    std::lock_guard<std::mutex> guard(runtime.radio_mutex);
    runtime.radio_object = radio;
    if (probe.count <= radio_max_entries && (probe.count == 0u || probe.storage != nullptr))
        cache_radio_title_entries(runtime, probe.storage, probe.count);
    else {
        runtime.radio_title_count = 0u;
        runtime.radio_title_entries.clear();
    }
    (void)rebuild_radio_table_locked(runtime);
}

} // namespace

void game_ui_radio_hook_install(void* original) noexcept
{
    g_radio_original.store(original, std::memory_order_release);
}

void game_ui_set_radio_ready(GameUiRuntime& runtime, bool hook_installed) noexcept
{
    runtime.radio_ready.store(
        runtime.radio_symbols_ok && runtime.radio_registry_ok && hook_installed,
        std::memory_order_release);
    runtime.radio_disabled.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.radio_mutex);
        runtime.radio_object = nullptr;
        runtime.radio_title_count = 0u;
        runtime.radio_title_entries.clear();
        runtime.radio_stations.fill({});
        runtime.next_radio_id = 1u;
        runtime.radio_published = 0u;
    }
    refresh_game_ui_status(runtime);
}

extern "C" void VISE_CALL game_ui_radio_parser(void* parser, void* storage_field) noexcept
{
    const auto original =
        reinterpret_cast<RadioParserFn>(g_radio_original.load(std::memory_order_acquire));
    if (original)
        original(parser, storage_field);

    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->radio_ready.load(std::memory_order_acquire) || !storage_field)
        return;
    apply_radio_after_parse(*runtime, static_cast<uint8_t*>(storage_field) - 8u);
}

std::atomic<void*> g_phone_register_original{nullptr};
std::atomic<void*> g_phone_unregister_original{nullptr};
std::atomic<void*> g_phone_field_original{nullptr};
std::atomic<void*> g_phone_cleared_original{nullptr};
std::atomic<void*> g_phone_text_original{nullptr};
std::atomic<void*> g_phone_event_original{nullptr};
std::atomic<void*> g_phone_item_source_original{nullptr};

using PhoneHandlerFn = void (*)(void*);

void phone_forward(std::atomic<void*>& original, void* cell) noexcept
{
    const auto fn = reinterpret_cast<PhoneHandlerFn>(original.load(std::memory_order_acquire));
    if (fn)
        fn(cell);
}

void phone_detour_report(GameUiRuntime& runtime, const FaultReport& fault,
                         const char* what) noexcept
{
    if (fault.faulted) {
        char line[256] = {};
        std::snprintf(line, sizeof(line),
                      "%s (ip=%p mod=%s+0x%llX addr=%p access=%u)",
                      what,
                      reinterpret_cast<void*>(static_cast<uintptr_t>(fault.fault_ip)),
                      fault.module_name[0] ? fault.module_name.data() : "?",
                      static_cast<unsigned long long>(fault.module_rva),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(fault.fault_addr)),
                      fault.access_type);
        disable_phone(runtime, line);
        return;
    }
}

extern "C" void VISE_CALL game_ui_phone_register_object(void* cell, void*) noexcept
{
    phone_forward(g_phone_register_original, cell);
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->phone_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire))
        return;
    PhoneRegisterCall call{runtime, cell};
    phone_detour_report(*runtime, invoke_guarded(phone_register_checked, &call),
                        "game ui phone: the home registration faulted");
}

extern "C" void VISE_CALL game_ui_phone_unregister_object(void* cell, void*) noexcept
{
    phone_forward(g_phone_unregister_original, cell);
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->phone_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire))
        return;
    PhoneRegisterCall call{runtime, cell};
    phone_detour_report(*runtime, invoke_guarded(phone_unregister_checked, &call),
                        "game ui phone: the home unregister faulted");
}

extern "C" void VISE_CALL game_ui_phone_field_changed(void* cell, void*) noexcept
{
    phone_forward(g_phone_field_original, cell);
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->phone_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire))
        return;
    PhoneRegisterCall call{runtime, cell};
    phone_detour_report(*runtime, invoke_guarded(phone_field_checked, &call),
                        "game ui phone: rewriting the wallpaper faulted");
}

extern "C" void VISE_CALL game_ui_phone_array_cleared(void* cell, void*) noexcept
{
    phone_forward(g_phone_cleared_original, cell);
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->phone_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire))
        return;
    PhoneFillCall call{runtime, cell};
    phone_detour_report(*runtime, invoke_guarded(phone_cleared_checked, &call),
                        "game ui phone: the grid clear faulted");
}

extern "C" void VISE_CALL game_ui_phone_text_created(void* cell, void*) noexcept
{
    phone_forward(g_phone_text_original, cell);
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->phone_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire))
        return;
    PhoneFillCall call{runtime, cell};
    phone_detour_report(*runtime, invoke_guarded(phone_text_checked, &call),
                        "game ui phone: the grid fill faulted");
}

extern "C" void VISE_CALL game_ui_phone_peek_message(void* cell, void* context) noexcept
{
    auto& original = *static_cast<std::atomic<void*>*>(context);
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    const bool contacts_ready =
        runtime && runtime->phone_contacts_ready.load(std::memory_order_acquire);
    const bool events_ready =
        runtime && runtime->phone_events_ready.load(std::memory_order_acquire);
    if (!runtime || (!contacts_ready && !events_ready)) {
        phone_forward(original, cell);
        return;
    }
    // The return slot can overlap the first argument. Snapshot the arguments
    // before the original writes the result.
    PhoneContactPeek call{runtime, cell};
    const auto capture = invoke_guarded(read_phone_peek_args, &call);
    phone_forward(original, cell);
    if (capture.faulted || !call.record || !call.result)
        return;
    if (events_ready && !runtime->phone_disabled.load(std::memory_order_acquire)) {
        uint64_t has_event = 0u;
        if (phone_read(call.result, has_event) && has_event == 1u) {
            PhoneEventCall ev_call{*runtime, reinterpret_cast<void*>(static_cast<uintptr_t>(call.record))};
            phone_detour_report(*runtime, invoke_guarded(phone_event_checked, &ev_call),
                                "game ui phone: handling a home event faulted");
        }
    }
    if (!contacts_ready)
        return;
    {
        std::lock_guard<std::mutex> guard(runtime->phone_mutex);
        if (runtime->next_phone_contact_id == GameUiRuntime::first_phone_contact_id)
            return;
        phone_detour_report(*runtime, invoke_guarded(phone_contact_peek_checked, &call),
                            "game ui phone: the Contacts event bridge faulted");
    }
    if (call.pending_reset.src_plus_8 != 0u &&
        !runtime->phone_disabled.load(std::memory_order_acquire) &&
        runtime->game.phone_item_source_reset) {
        thread_local bool in_item_source_reset = false;
        if (!in_item_source_reset) {
            struct ResetGuard {
                bool& flag;
                explicit ResetGuard(bool& f) noexcept : flag(f) { flag = true; }
                ~ResetGuard() noexcept { flag = false; }
            } reset_guard(in_item_source_reset);
            struct ItemSourceResetCall {
                void (*fn)(void*, uint32_t, int32_t);
                PendingItemSourceReset reset;
            } reset_call{runtime->game.phone_item_source_reset, call.pending_reset};
            phone_detour_report(
                *runtime,
                invoke_guarded(
                    [](void* user) {
                        const auto& c = *static_cast<const ItemSourceResetCall*>(user);
                        c.fn(reinterpret_cast<void*>(static_cast<uintptr_t>(c.reset.src_plus_8)),
                             c.reset.new_count, c.reset.scroll_mode);
                    },
                    &reset_call),
                "game ui phone: syncing the Contacts item source faulted");
        }
    }
}

bool game_ui_notify_field(uint64_t field) noexcept
{
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->phone_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire))
        return false;
    return phone_notify_field(*runtime, field);
}

void game_ui_phone_hook_install(
    void* register_original,
    void* unregister_original,
    void* field_original,
    void* cleared_original,
    void* text_original) noexcept
{
    g_phone_register_original.store(register_original, std::memory_order_release);
    g_phone_unregister_original.store(unregister_original, std::memory_order_release);
    g_phone_field_original.store(field_original, std::memory_order_release);
    g_phone_cleared_original.store(cleared_original, std::memory_order_release);
    g_phone_text_original.store(text_original, std::memory_order_release);
}

void game_ui_set_phone_ready(GameUiRuntime& runtime, bool hooks_installed) noexcept
{
    runtime.phone_ready.store(runtime.phone_symbols_ok && hooks_installed, std::memory_order_release);
    runtime.phone_disabled.store(false, std::memory_order_release);
    runtime.phone_home.store(0u, std::memory_order_release);
    phone_labels_forget();
    runtime.phone_contacts_obj.store(0u, std::memory_order_release);
    runtime.phone_call_screen.store(0u, std::memory_order_release);
    runtime.phone_call_live_state.store(VISE_GAMEUI_PHONE_CALL_IDLE, std::memory_order_release);
    runtime.phone_call_live_id.store(0u, std::memory_order_release);
    runtime.phone_call_live_applied.store(0u, std::memory_order_release);
    runtime.phone_call_live_on_call.store(0u, std::memory_order_release);
    runtime.phone_contacts_item_source_base.store(0u, std::memory_order_release);
    runtime.phone_contacts_stock_count.store(0u, std::memory_order_release);
    runtime.phone_contacts_total_count.store(0u, std::memory_order_release);
    runtime.phone_contacts_row_prefab.store(0u, std::memory_order_release);
    runtime.phone_fill_active.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        runtime.phone_apps.fill({});
        runtime.phone_focus = {};
        runtime.phone_call = {};
        runtime.next_phone_call_id = GameUiRuntime::first_phone_call_id;
        runtime.next_phone_app_id = phone_first_app_id;
    }
    g_phone_runtime.store(&runtime, std::memory_order_release);
    refresh_game_ui_status(runtime);
}

void game_ui_set_phone_contacts_ready(GameUiRuntime& runtime, bool hooks_installed) noexcept
{
    runtime.phone_contacts_ready.store(runtime.phone_contact_symbols_ok && hooks_installed,
                                       std::memory_order_release);
    refresh_game_ui_status(runtime);
}

std::atomic<void*>& game_ui_phone_item_source_original() noexcept
{
    return g_phone_item_source_original;
}

void game_ui_set_phone_item_source_ready(GameUiRuntime& runtime, bool hook_installed) noexcept
{
    runtime.phone_item_source_ready.store(
        runtime.phone_contacts_ready.load(std::memory_order_acquire) &&
            runtime.phone_item_source_symbols_ok && hook_installed,
        std::memory_order_release);
    clear_contacts_item_source_state(runtime);
    runtime.phone_contacts_row_prefab.store(0u, std::memory_order_release);
    refresh_game_ui_status(runtime);
}

namespace {

struct PhoneItemSourceBindCall {
    GameUiRuntime* runtime = nullptr;
    uint64_t base = 0u;
    uint32_t start = 0u;
    uint32_t end = 0u;
    uint32_t stock_count = 0u;
    uint32_t total_count = 0u;
};

void phone_item_source_bind_checked(void* user)
{
    const auto& call = *static_cast<const PhoneItemSourceBindCall*>(user);
    GameUiRuntime& runtime = *call.runtime;
    uint32_t slot_count = 0u;
    uint64_t slots = 0u;
    uint32_t window_start = 0u;
    uint32_t live_total = 0u;
    if (!phone_read(call.base + item_source_slot_count_off, slot_count) ||
        !phone_read(call.base + item_source_slots_off, slots) ||
        !phone_read(call.base + item_source_window_start_off, window_start) ||
        !phone_read(call.base + item_source_total_count_off, live_total) ||
        slots == 0u || slot_count == 0u || slot_count > item_source_max_slots)
        return;

    const uint32_t custom_start = std::max(call.start, call.stock_count);
    const uint32_t custom_end = std::min(std::min(call.end, call.total_count), live_total);
    if (custom_start >= custom_end)
        return;

    uint32_t native_bound = 0u;
    uint32_t fallback_bound = 0u;
    uint32_t observed_prefab = 0u;
    void* const src_plus_8 = reinterpret_cast<void*>(static_cast<uintptr_t>(call.base - 8u));
    for (uint32_t idx = custom_start; idx < custom_end; ++idx) {
        if (idx < window_start)
            continue;
        const uint32_t slot_idx = idx - window_start;
        if (slot_idx >= slot_count)
            break;
        const uint64_t slot = slots + static_cast<uint64_t>(slot_idx) * item_source_slot_stride;
        uint64_t path_ptr = 0u;
        uint32_t prefab = 0u;
        if (phone_read(slot + item_source_slot_path_off, path_ptr) && path_ptr != 0u &&
            phone_read(slot + item_source_slot_prefab_off, prefab) && prefab != 0u) {
            observed_prefab = prefab;
            ++native_bound;
            continue;
        }
        // Fallback only if the script delegate skipped the custom row.
        runtime.game.phone_item_source_bind(src_plus_8, idx, slot_idx, slot_idx,
                                            phone_standard_row);
        observed_prefab = phone_standard_row;
        ++fallback_bound;
    }

    static std::atomic<uint64_t> last_log{0u};
    const uint64_t log_key = (static_cast<uint64_t>(custom_start) << 48u) |
                             (static_cast<uint64_t>(custom_end) << 32u) |
                             (static_cast<uint64_t>(native_bound) << 16u) |
                             static_cast<uint64_t>(fallback_bound);
    if ((native_bound != 0u || fallback_bound != 0u) && last_log.exchange(log_key) != log_key) {
        char line[200] = {};
        std::snprintf(line, sizeof(line),
                      "game ui phone: item source range=[%u,%u) win=%u slots=%u "
                      "prefab=0x%08X native=%u fallback=%u",
                      custom_start, custom_end, window_start, slot_count, observed_prefab,
                      native_bound, fallback_bound);
        report(runtime, line);
    }
}

} // namespace

extern "C" void VISE_CALL game_ui_phone_item_source_request(
    void* base, uint32_t start, uint32_t end) noexcept
{
    using RequestFn = void (*)(void*, uint32_t, uint32_t);
    const auto original = reinterpret_cast<RequestFn>(
        g_phone_item_source_original.load(std::memory_order_acquire));
    // Let the game's ItemSource<T> delegate run unclamped so it copies custom
    // rows from _allContactsDataList into its window list and binds them with
    // the real contact-row prefab (0x8C36CF96).
    if (original)
        original(base, start, end);

    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    const uint64_t base_addr = reinterpret_cast<uint64_t>(base);
    if (!runtime || !base ||
        !runtime->phone_item_source_ready.load(std::memory_order_acquire) ||
        runtime->phone_disabled.load(std::memory_order_acquire) ||
        base_addr != runtime->phone_contacts_item_source_base.load(std::memory_order_acquire))
        return;

    const uint32_t stock_count = runtime->phone_contacts_stock_count.load(std::memory_order_acquire);
    const uint32_t total_count = runtime->phone_contacts_total_count.load(std::memory_order_acquire);
    if (stock_count == 0u || total_count <= stock_count || !runtime->game.phone_item_source_bind)
        return;

    PhoneItemSourceBindCall bind_call{runtime, base_addr, start, end, stock_count, total_count};
    phone_detour_report(*runtime, invoke_guarded(phone_item_source_bind_checked, &bind_call),
                        "game ui phone: binding custom contact rows faulted");
}

std::atomic<void*>& game_ui_phone_event_original() noexcept
{
    return g_phone_event_original;
}

void game_ui_set_phone_events_ready(GameUiRuntime& runtime, bool hooks_installed) noexcept
{
    runtime.phone_events_ready.store(runtime.phone_ready.load(std::memory_order_acquire) &&
                                         runtime.phone_event_symbols_ok && hooks_installed,
                                     std::memory_order_release);
    refresh_game_ui_status(runtime);
}

extern "C" uint8_t VISE_CALL game_ui_phone_event_peek(uint32_t channel, void* event) noexcept
{
    using Peek = uint8_t (*)(uint32_t, void*);
    const auto original = reinterpret_cast<Peek>(
        g_phone_event_original.load(std::memory_order_acquire));
    const uint8_t present = original ? original(channel, event) : 0u;
    if (!present || !event || channel != phone_event_channel)
        return present;
    GameUiRuntime* const runtime = g_phone_runtime.load(std::memory_order_acquire);
    if (runtime && runtime->phone_events_ready.load(std::memory_order_acquire) &&
        !runtime->phone_disabled.load(std::memory_order_acquire)) {
        PhoneEventCall call{*runtime, event};
        phone_detour_report(*runtime, invoke_guarded(phone_event_checked, &call),
                            "game ui phone: handling a home event faulted");
    }
    return present;
}
namespace {
std::atomic<void*> g_map_style_test_original{nullptr};
} // namespace

std::atomic<void*>& game_ui_map_style_test_original() noexcept
{
    return g_map_style_test_original;
}

extern "C" const void* VISE_CALL game_ui_map_style_search(
    const void* table, uint16_t count, uint32_t key) noexcept
{
    if (key - map_style_first < map_style_slot_count) {
        const MapDetourCall detour;
        if (auto* const runtime = detour.runtime; runtime && map_usable(*runtime)) {
            MapSearchCall call{runtime, table, key, nullptr};
            if (invoke_guarded(map_search_thunk, &call).faulted)
                disable_map(*runtime, "game ui map: the style search faulted; map styles are off "
                                      "until the game restarts");
            else if (call.found)
                return &call.found->record;
        }
    }
    return title_style_search(static_cast<const uint8_t*>(table), count, key);
}

extern "C" uint8_t VISE_CALL game_ui_map_style_shown(const void* set, uint32_t key) noexcept
{
    const auto lookup = reinterpret_cast<uint8_t (*)(const void*, uint32_t)>(
        g_map_style_test_original.load(std::memory_order_acquire));
    if (key - map_style_first < map_style_slot_count) {
        const MapDetourCall detour;
        if (auto* const runtime = detour.runtime; runtime && map_usable(*runtime)) {
            MapShownCall call{runtime, lookup, set, key};
            if (invoke_guarded(map_shown_thunk, &call).faulted) {
                disable_map(*runtime, "game ui map: the style set test faulted; map styles are off "
                                      "until the game restarts");
            } else if (call.style) {
                return call.shown;
            }
        }
    }
    return lookup(set, key);
}

void game_ui_set_map_ready(GameUiRuntime& runtime, bool hooks_installed) noexcept
{
    runtime.map_ready.store(
        runtime.map_symbols_ok && hooks_installed, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.map_mutex);
        for (auto& slot : runtime.map_styles)
            slot.holds = 0u;
        for (auto& record : runtime.map_records)
            record.store(nullptr, std::memory_order_release);
    }
    refresh_game_ui_status(runtime);
    g_map_runtime.store(map_usable(runtime) ? &runtime : nullptr);
}

bool game_ui_map_stop() noexcept
{
    if (auto* const runtime = g_map_runtime.exchange(nullptr))
        runtime->map_ready.store(false, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (g_map_in_flight.load() != 0u && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    return g_map_in_flight.load() == 0u;
}

namespace {
std::atomic<void*> g_map_sprite_setter_original{nullptr};
std::atomic<uintptr_t> g_map_list_return_addr{0u};
std::atomic<uintptr_t> g_map_setter_return_addr{0u};

struct MapSpriteTableSearchCall {
    const uint8_t* const* table_ptr = nullptr;
    uint32_t key = 0u;
    const void* result = nullptr;
};

void map_sprite_table_search_thunk(void* user)
{
    auto& call = *static_cast<MapSpriteTableSearchCall*>(user);
    if (!call.table_ptr)
        return;
    const uint8_t* const table = *call.table_ptr;
    uint16_t count = 0u;
    std::memcpy(&count, call.table_ptr + 1, sizeof(count));
    call.result = title_sprite_search(table, count, call.key);
}

struct MapSetSpriteCall {
    GameUiRuntime* runtime = nullptr;
    uint8_t* icon = nullptr;
    uint32_t sprite_key = 0u;
};

void map_set_sprite_thunk(void* user)
{
    auto& call = *static_cast<MapSetSpriteCall*>(user);
    uint8_t* const blip = call.icon - map_blip_icon_offset;
    uint32_t style_key = 0u;
    std::memcpy(&style_key, blip + map_blip_style_offset, sizeof(style_key));

    const auto* const style =
        map_usable(*call.runtime) ? map_style_record(*call.runtime, style_key) : nullptr;
    const float size = style ? style->scale : 1.0f;
    // Read the immutable sprite record stored at icon+0x20 by 0x13017A0 so a
    // concurrent slot replacement cannot pair one revision's image with
    // another revision's scale.
    float shape_scale = 1.0f;
    if (is_our_map_sprite(call.sprite_key)) {
        const void* stored_record = nullptr;
        std::memcpy(&stored_record, call.icon + map_blip_sprite_record_offset,
                    sizeof(stored_record));
        if (stored_record) {
            const auto base = reinterpret_cast<uintptr_t>(call.runtime->map_sprites_made.data());
            const auto ptr = reinterpret_cast<uintptr_t>(stored_record);
            const std::size_t published =
                call.runtime->map_sprites_made_published.load(std::memory_order_acquire);
            if (ptr >= base && ptr < base + published * sizeof(GameUiMapSprite)) {
                const std::size_t idx = (ptr - base) / sizeof(GameUiMapSprite);
                if (stored_record == &call.runtime->map_sprites_made[idx].primary)
                    shape_scale = call.runtime->map_sprites_made[idx].scale;
            }
        }
    }
    if (size == 1.0f && shape_scale == 1.0f)
        return;

    float normal[2] = {};
    std::memcpy(normal, blip + map_blip_scale_offset, sizeof(normal));
    float scaled[2] = {};
    if (!scale_map_blip_icons(normal[0], normal[1], size, shape_scale, scaled[0], scaled[1]))
        return;
    std::memcpy(blip + map_blip_scale_offset, scaled, sizeof(scaled));
}
} // namespace

std::atomic<void*>& game_ui_map_sprite_setter_original() noexcept
{
    return g_map_sprite_setter_original;
}

void game_ui_map_set_return_addrs(uintptr_t list_ret, uintptr_t setter_ret) noexcept
{
    g_map_list_return_addr.store(list_ret, std::memory_order_release);
    g_map_setter_return_addr.store(setter_ret, std::memory_order_release);
}

const void* game_ui_map_sprite_lookup_from(uint32_t key, uintptr_t caller_ret) noexcept
{
    const uint32_t slot = key - map_sprite_first;
    const uint32_t made_idx = key - map_sprite_second_first;
    if (slot < map_sprite_slot_count || made_idx < map_sprite_pool_count) {
        const MapSpriteDetourCall detour;
        if (auto* const runtime = detour.runtime) {
            if (slot < map_sprite_slot_count) {
                if (map_sprites_usable(*runtime)) {
                    if (const GameUiMapSprite* const active =
                            runtime->map_sprite_active[slot].load(std::memory_order_acquire)) {
                        const uintptr_t list_ret =
                            g_map_list_return_addr.load(std::memory_order_acquire);
                        if (caller_ret != 0u && caller_ret == list_ret && active->has_list &&
                            runtime->map_list_sprites_ready.load(std::memory_order_acquire))
                            return &active->list_primary;
                        return &active->primary;
                    }
                }
            } else if (made_idx <
                       runtime->map_sprites_made_published.load(std::memory_order_acquire)) {
                return &runtime->map_sprites_made[made_idx].second;
            }
        }
    }
    const auto* const table_ptr = g_map_sprite_table.load(std::memory_order_acquire);
    if (!table_ptr)
        return nullptr;
    MapSpriteTableSearchCall search{table_ptr, key, nullptr};
    if (invoke_guarded(map_sprite_table_search_thunk, &search).faulted) {
        const MapSpriteDetourCall detour;
        if (auto* const runtime = detour.runtime) {
            if (!runtime->map_sprites_disabled.exchange(true, std::memory_order_acq_rel)) {
                report(*runtime, "game ui map: reading the title's sprite table faulted; "
                                 "map sprites are off until the game restarts");
            }
        }
        return nullptr;
    }
    return search.result;
}

extern "C" const void* VISE_CALL game_ui_map_sprite_lookup(uint32_t key) noexcept
{
#if defined(_MSC_VER)
    const auto caller_ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
#else
    const auto caller_ret = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
#endif
    return game_ui_map_sprite_lookup_from(key, caller_ret);
}

uint64_t game_ui_map_set_sprite_from(
    void* icon, uint32_t key, uint64_t a3, uint64_t a4, uintptr_t caller_ret) noexcept
{
    const auto original = reinterpret_cast<uint64_t(VISE_CALL*)(void*, uint32_t, uint64_t, uint64_t)>(
        g_map_sprite_setter_original.load(std::memory_order_acquire));
    const uint64_t ret = original ? original(icon, key, a3, a4) : 0u;
    const uintptr_t expected_ret = g_map_setter_return_addr.load(std::memory_order_acquire);
    if (!icon || caller_ret == 0u || caller_ret != expected_ret ||
        !g_map_sizing_active.load(std::memory_order_acquire))
        return ret;
    const MapSpriteDetourCall detour;
    auto* const runtime = detour.runtime;
    if (!runtime || !map_sprites_usable(*runtime) ||
        !runtime->map_sizing_ready.load(std::memory_order_acquire))
        return ret;
    MapSetSpriteCall call{runtime, static_cast<uint8_t*>(icon), key};
    if (invoke_guarded(map_set_sprite_thunk, &call).faulted) {
        disable_map_sprites(*runtime, "game ui map: scaling a blip icon faulted; map sprites are "
                                      "off until the game restarts");
    }
    return ret;
}

extern "C" uint64_t VISE_CALL game_ui_map_set_sprite(
    void* icon, uint32_t key, uint64_t a3, uint64_t a4) noexcept
{
#if defined(_MSC_VER)
    const auto caller_ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
#else
    const auto caller_ret = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
#endif
    return game_ui_map_set_sprite_from(icon, key, a3, a4, caller_ret);
}

void game_ui_set_map_sprites_ready(
    GameUiRuntime& runtime,
    bool sprite_hook_installed,
    bool list_hook_installed,
    bool sizing_hook_installed) noexcept
{
    if (runtime.game.map_sprite_table)
        g_map_sprite_table.store(runtime.game.map_sprite_table, std::memory_order_release);
    const bool ready = runtime.map_sprites_symbols_ok && sprite_hook_installed;
    const bool list_ready = ready && runtime.map_list_sprites_symbols_ok && list_hook_installed;
    const bool sizing_ready = ready && runtime.map_sizing_symbols_ok && sizing_hook_installed;
    runtime.map_sprites_ready.store(ready, std::memory_order_release);
    runtime.map_list_sprites_ready.store(list_ready, std::memory_order_release);
    runtime.map_sizing_ready.store(sizing_ready, std::memory_order_release);
    g_map_list_return_addr.store(
        list_ready && runtime.image_base != 0u
            ? static_cast<uintptr_t>(runtime.image_base + map_list_sprite_return_rva)
            : 0u,
        std::memory_order_release);
    g_map_setter_return_addr.store(
        sizing_ready && runtime.image_base != 0u
            ? static_cast<uintptr_t>(runtime.image_base + map_sizing_return_rva)
            : 0u,
        std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.map_sprites_mutex);
        for (auto& slot : runtime.map_sprites)
            slot.holds = 0u;
        for (auto& rec : runtime.map_sprite_active)
            rec.store(nullptr, std::memory_order_release);
    }
    refresh_game_ui_status(runtime);
    g_map_sprite_runtime.store(map_sprites_usable(runtime) ? &runtime : nullptr);
}

bool game_ui_map_sprites_stop() noexcept
{
    g_map_list_return_addr.store(0u, std::memory_order_release);
    g_map_setter_return_addr.store(0u, std::memory_order_release);
    if (auto* const runtime = g_map_sprite_runtime.exchange(nullptr)) {
        runtime->map_sprites_ready.store(false, std::memory_order_release);
        runtime->map_list_sprites_ready.store(false, std::memory_order_release);
        runtime->map_sizing_ready.store(false, std::memory_order_release);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (g_map_sprite_in_flight.load() != 0u && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    return g_map_sprite_in_flight.load() == 0u;
}

uint32_t game_ui_text_add(std::string_view text) noexcept
{
    return TextHook::instance().add(text);
}

void* game_ui_text_lookup_entry(uint32_t hash) noexcept
{
    return TextHook::instance().lookup(hash);
}

bool game_ui_text_is_ours(uint32_t hash) noexcept
{
    return TextHook::instance().is_ours(hash);
}

void game_ui_text_reset() noexcept
{
    TextHook::instance().reset();
}

void game_ui_text_hook_install(void* original) noexcept
{
    g_text_original.store(original, std::memory_order_release);
}

void game_ui_button_hook_install(void* original) noexcept
{
    g_button_original.store(original, std::memory_order_release);
}

void game_ui_set_text_ready(GameUiRuntime& runtime, bool ready) noexcept
{
    runtime.text_ready.store(ready && runtime.game.text_exists, std::memory_order_release);
    refresh_game_ui_status(runtime);
}

void game_ui_set_pages_ready(GameUiRuntime& runtime, bool text_hook_active) noexcept
{
    runtime.page_ready.store(runtime.page_symbols_ok && text_hook_active,
                             std::memory_order_release);
    refresh_game_ui_status(runtime);
}

void game_ui_set_pause_ready(GameUiRuntime& runtime, bool ready) noexcept
{
    runtime.pause_ready.store(ready && runtime.pause_symbols_ok, std::memory_order_release);
    refresh_game_ui_status(runtime);
}

void game_ui_set_settings_ready(GameUiRuntime& runtime, bool ready) noexcept
{
    runtime.settings_ready.store(ready && runtime.settings_symbols_ok, std::memory_order_release);
    refresh_game_ui_status(runtime);
}

uint32_t game_ui_text_add_fixed(uint32_t hash, std::string_view text) noexcept
{
    return TextHook::instance().add_fixed(hash, text) ? hash : 0u;
}

namespace {

std::atomic<void*> g_pause_parse_original{nullptr};
std::atomic<void*> g_pause_attach_original{nullptr};
std::atomic<void*> g_pause_send_original{nullptr};
std::atomic<void*> g_pause_route_original{nullptr};
std::atomic<void*> g_settings_count_original{nullptr};
std::atomic<void*> g_settings_change_original{nullptr};

// The array parser is called twice for the same source element per page
// build (a sizing pass and a fill pass). Inserting a copy on both passes
// adds two rows per opening, so remember which source elements already got
// their copies for this attach.
std::mutex g_pause_source_mutex;
std::array<void*, 8> g_pause_sources{};
std::size_t g_pause_source_next = 0u;

bool pause_source_first_visit(void* element) noexcept
{
    std::lock_guard<std::mutex> guard(g_pause_source_mutex);
    for (void* seen : g_pause_sources) {
        if (seen == element)
            return false;
    }
    g_pause_sources[g_pause_source_next % g_pause_sources.size()] = element;
    ++g_pause_source_next;
    return true;
}

void pause_sources_forget() noexcept
{
    std::lock_guard<std::mutex> guard(g_pause_source_mutex);
    g_pause_sources.fill(nullptr);
}

} // namespace

void game_ui_pause_hook_install(
    void* parse_original,
    void* attach_original,
    void* send_original,
    void* route_original) noexcept
{
    g_pause_parse_original.store(parse_original, std::memory_order_release);
    g_pause_attach_original.store(attach_original, std::memory_order_release);
    g_pause_send_original.store(send_original, std::memory_order_release);
    g_pause_route_original.store(route_original, std::memory_order_release);
}

void game_ui_settings_hook_install(void* count_original, void* change_original) noexcept
{
    g_settings_count_original.store(count_original, std::memory_order_release);
    g_settings_change_original.store(change_original, std::memory_order_release);
}

namespace {

struct PauseShapeLog {
    GameUiRuntime* runtime = nullptr;
    void* element = nullptr;
    uint32_t children = 0u;
};

void pause_shape_log_thunk(void* user) noexcept
{
    auto& call = *static_cast<PauseShapeLog*>(user);
    char line[1024] = {};
    int used = std::snprintf(line, sizeof(line),
                             "game ui pause parser: element=%p children=%u",
                             call.element, call.children);
    for (uint32_t i = 0; i < call.children && used > 0 &&
                         static_cast<std::size_t>(used) < sizeof(line);
         ++i) {
        void* const child = source_child_at(call.element, i);
        void* const klass = child ? read_pointer(child, 0u) : nullptr;
        const uint32_t type = klass ? read_u32(klass, 0x18u) : 0u;
        used += std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
                              " [%u class=%p type=0x%08X n=%u]", i, klass, type,
                              child ? source_child_count(child) : 0u);
    }
    if (call.children != 0u && used > 0 &&
        static_cast<std::size_t>(used) < sizeof(line)) {
        void* const last = source_child_at(call.element, call.children - 1u);
        const bool stack = last && pause_source_is_stack(*call.runtime, last);
        used += std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
                              " stack=%d", stack ? 1 : 0);
    }
    report(*call.runtime, line);
}

void log_pause_candidate(GameUiRuntime& runtime, void* element, uint32_t children) noexcept
{
    PauseShapeLog call{&runtime, element, children};
    (void)invoke_guarded(pause_shape_log_thunk, &call);
}

void pause_close_open_pages(GameUiRuntime& runtime) noexcept
{
    std::array<uint64_t, pause_max_rows> handles{};
    std::size_t count = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        for (auto& row : runtime.pause_rows) {
            if (row.page != 0u) {
                if (count < handles.size())
                    handles[count++] = row.page;
                row.page = 0u;
            }
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        PageEvents::instance().remove(handles[i]);
        PageHandleCall call{};
        call.game = &runtime.game;
        call.handle = handles[i];
        (void)invoke_guarded(page_handle_thunk, &call);
    }
}

thread_local uint32_t t_pause_cb_depth = 0u;

struct PauseCallbackInflightGuard {
    std::atomic<uint32_t>& counter;
    explicit PauseCallbackInflightGuard(std::atomic<uint32_t>& c) noexcept : counter(c)
    {
        ++t_pause_cb_depth;
    }
    ~PauseCallbackInflightGuard() noexcept
    {
        --t_pause_cb_depth;
        counter.fetch_sub(1u, std::memory_order_release);
    }
    PauseCallbackInflightGuard(const PauseCallbackInflightGuard&) = delete;
    PauseCallbackInflightGuard& operator=(const PauseCallbackInflightGuard&) = delete;
};

} // namespace

vise_status_t game_ui_pause_plugin_row_add(
    GameUiRuntime& runtime, std::string_view label, uint32_t* out_id) noexcept
{
    if (!out_id)
        return VISE_ERR_INVALID_ARG;
    *out_id = 0u;
    if (label.empty() || label.size() > pause_body_max)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.pause_ready.load(std::memory_order_acquire))
        return runtime.pause_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;

    std::array<char, pause_body_max + 1u> label_buf{};
    std::memcpy(label_buf.data(), label.data(), label.size());
    label_buf[label.size()] = '\0';
    std::string text;
    if (!read_text(label_buf.data(), text) || text.empty() || text.size() != label.size())
        return VISE_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> guard(runtime.pause_mutex);
    GameUiRuntime::PauseRowEntry* free_slot = nullptr;
    for (auto& row : runtime.pause_rows) {
        if (!row.active) {
            if (!free_slot)
                free_slot = &row;
            continue;
        }
        if (row.body == text)
            return VISE_ERR_ALREADY_REGISTERED;
    }
    if (!free_slot)
        return VISE_ERR_OUT_OF_MEMORY;

    const uint32_t label_hash = TextHook::instance().add(text);
    if (label_hash == 0u)
        return VISE_ERR_OUT_OF_MEMORY;

    uint32_t id = runtime.next_pause_id++;
    if (id == 0u)
        id = runtime.next_pause_id++;
    free_slot->active = true;
    free_slot->plugin_owned = true;
    free_slot->custom_page_active = false;
    free_slot->id = id;
    free_slot->label = label_hash;
    free_slot->button = 0u;
    free_slot->body = text;
    free_slot->widget = nullptr;
    free_slot->page = 0u;
    *out_id = free_slot->id;
    {
        char line[160] = {};
        std::snprintf(line, sizeof(line),
                      "game ui pause row (plugin): added id=0x%08X label=0x%08X", id, label_hash);
        report(runtime, line);
    }
    return VISE_OK;
}

vise_status_t game_ui_pause_plugin_row_remove(
    GameUiRuntime& runtime, uint32_t id) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> guard(runtime.pause_mutex);
    for (std::size_t i = 0; i < runtime.pause_rows.size(); ++i) {
        auto& row = runtime.pause_rows[i];
        if (row.active && row.plugin_owned && row.id == id) {
            row.active = false;
            row.plugin_owned = false;
            row.custom_page_active = false;
            row.id = 0u;
            row.label = 0u;
            row.button = 0u;
            row.body.clear();
            row.widget = nullptr;
            row.page = 0u;
            if (runtime.pause_focused == static_cast<int32_t>(i))
                runtime.pause_focused = -1;
            return VISE_OK;
        }
    }
    return VISE_ERR_NOT_FOUND;
}

vise_status_t game_ui_pause_plugin_set_page_active(
    GameUiRuntime& runtime, uint32_t id, bool active, bool restore_focus) noexcept
{
    if (id == 0u)
        return VISE_ERR_INVALID_ARG;
    if (!runtime.pause_ready.load(std::memory_order_acquire))
        return runtime.pause_symbols_ok ? VISE_ERR_UNAVAILABLE : VISE_ERR_NOT_SUPPORTED;
    std::lock_guard<std::mutex> guard(runtime.pause_mutex);
    int32_t target = -1;
    for (std::size_t i = 0; i < runtime.pause_rows.size(); ++i) {
        const auto& row = runtime.pause_rows[i];
        if (row.active && row.plugin_owned && row.id == id) {
            target = static_cast<int32_t>(i);
            break;
        }
    }
    if (target < 0)
        return VISE_ERR_NOT_FOUND;
    if (active) {
        for (std::size_t i = 0; i < runtime.pause_rows.size(); ++i) {
            const auto& other = runtime.pause_rows[i];
            if (static_cast<int32_t>(i) != target && other.active && other.custom_page_active)
                return VISE_ERR_ALREADY_REGISTERED;
        }
    }
    auto& row = runtime.pause_rows[static_cast<std::size_t>(target)];
    row.custom_page_active = active;
    if (!active && restore_focus)
        runtime.pause_focused = target;
    return VISE_OK;
}

void game_ui_set_pause_callbacks(
    GameUiRuntime& runtime,
    int32_t (*on_select)(void* user, uint32_t row_id) noexcept,
    int32_t (*on_command)(void* user, uint32_t row_id, uint32_t kind,
                          uint64_t event_rva, void* router, void* event) noexcept,
    void (*on_rebuilt)(void* user) noexcept,
    void* user) noexcept
{
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        runtime.pause_on_select = on_select;
        runtime.pause_on_command = on_command;
        runtime.pause_on_rebuilt = on_rebuilt;
        runtime.pause_callback_user = user;
    }
    if (!on_select && !on_command && !on_rebuilt && t_pause_cb_depth == 0u) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (runtime.pause_cb_inflight.load(std::memory_order_acquire) != 0u &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

extern "C" void VISE_CALL game_ui_pause_parse_array(
    void* parser, void* element, void* destination) noexcept
{
    const auto original =
        reinterpret_cast<void (*)(void*, void*, void*)>(
            g_pause_parse_original.load(std::memory_order_acquire));
    if (!original)
        return;
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    const uint32_t active = runtime ? pause_active_count(*runtime) : 0u;
    const bool pause_ready = runtime && runtime->pause_ready.load(std::memory_order_acquire);
    PauseSourceProbe probe{};
    if (pause_ready && element && active != 0u) {
        probe = probe_pause_source(element);
        if (probe.children >= 6u && probe.children <= 9u)
            log_pause_candidate(*runtime, element, probe.children);
    }
    if (!pause_ready || !element || active == 0u ||
        !is_pause_list_shape(*runtime, probe)) {
        original(parser, element, destination);
        return;
    }
    if (!pause_source_first_visit(element)) {
        original(parser, element, destination);
        return;
    }

    std::size_t wanted = 0u;
    {
        std::lock_guard<std::mutex> guard(runtime->pause_mutex);
        for (const auto& row : runtime->pause_rows)
            wanted += row.active ? 1u : 0u;
        ++runtime->pause_shape_matches;
    }
    {
        char text[160] = {};
        std::snprintf(text, sizeof(text),
                      "game ui pause parser: pause list matched element=%p children=%u rows=%zu",
                      element, probe.children, wanted);
        report(*runtime, text);
    }
    PauseInsertCall insert{};
    insert.runtime = runtime;
    insert.settings = probe.settings;
    insert.wanted = wanted;
    const auto insert_report = invoke_guarded(pause_insert_thunk, &insert);
    if (insert_report.faulted) {
        runtime->pause_ready.store(false, std::memory_order_release);
        report(*runtime, "game ui pause rows: parser insertion faulted; pause rows are off "
                         "until the game restarts");
        original(parser, element, destination);
        return;
    }

    original(parser, element, destination);
}

extern "C" void VISE_CALL game_ui_pause_attach(
    void* node, void* root, uint8_t first) noexcept
{
    const auto original = reinterpret_cast<void (*)(void*, void*, uint8_t)>(
        g_pause_attach_original.load(std::memory_order_acquire));
    if (!original)
        return;
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->pause_ready.load(std::memory_order_acquire) || !root) {
        original(node, root, first);
        return;
    }

    AttachWalk walk{};
    walk.runtime = runtime;
    pause_sources_forget();
    {
        std::lock_guard<std::mutex> guard(runtime->pause_mutex);
        for (const auto& row : runtime->pause_rows) {
            if (row.active && walk.label_count < walk.labels.size())
                walk.labels[walk.label_count++] = row.label;
        }
    }
    AttachWalkCall walk_call{&walk, root};
    const auto walk_report = invoke_guarded(attach_walk_thunk, &walk_call);
    if (walk_report.faulted) {
        runtime->pause_ready.store(false, std::memory_order_release);
        report(*runtime, "game ui pause rows: widget walk faulted; pause rows are off until "
                         "the game restarts");
        original(node, root, first);
        return;
    }

    if (walk.found_pause_list) {
        pause_close_open_pages(*runtime);
        uint32_t matches = 0u;
        void (*on_rebuilt)(void*) noexcept = nullptr;
        void* rebuilt_user = nullptr;
        {
            std::lock_guard<std::mutex> guard(runtime->pause_mutex);
            matches = runtime->pause_shape_matches;
            runtime->pause_shape_matches = 0u;
            for (auto& row : runtime->pause_rows)
                row.custom_page_active = false;
            on_rebuilt = runtime->pause_on_rebuilt;
            rebuilt_user = runtime->pause_callback_user;
            if (on_rebuilt)
                runtime->pause_cb_inflight.fetch_add(1u, std::memory_order_acq_rel);
        }
        if (on_rebuilt) {
            const PauseCallbackInflightGuard inflight(runtime->pause_cb_inflight);
            on_rebuilt(rebuilt_user);
        }
        char text[160] = {};
        std::snprintf(text, sizeof(text),
                      "our rows went into %u sources of the pause list since the last attach",
                      matches);
        report(*runtime, text);
    }

    original(node, root, first);
}

extern "C" void VISE_CALL game_ui_pause_send(void* widget, void* message) noexcept
{
    const auto original = reinterpret_cast<void (*)(void*, void*)>(
        g_pause_send_original.load(std::memory_order_acquire));
    if (!original) {
        return;
    }
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (runtime && runtime->pause_ready.load(std::memory_order_acquire) && widget && message) {
        void* const vtable = read_pointer(message, 0u);
        const auto vtable_addr = reinterpret_cast<uintptr_t>(vtable);
        const auto base_addr = static_cast<uintptr_t>(runtime->image_base);
        const auto offset = (vtable_addr >= base_addr) ? (vtable_addr - base_addr) : ~uintptr_t{0};
        if (offset == pause_focus_gained_rva || offset == pause_focus_lost_rva) {
            std::lock_guard<std::mutex> guard(runtime->pause_mutex);
            for (std::size_t i = 0; i < runtime->pause_rows.size(); ++i) {
                if (!runtime->pause_rows[i].active ||
                    runtime->pause_rows[i].widget != widget)
                    continue;
                if (offset == pause_focus_gained_rva)
                    runtime->pause_focused = static_cast<int32_t>(i);
                else if (runtime->pause_focused == static_cast<int32_t>(i))
                    runtime->pause_focused = -1;
                break;
            }
        }
    }
    original(widget, message);
}

extern "C" int VISE_CALL game_ui_pause_route(void* router, void* event) noexcept
{
    const auto original = reinterpret_cast<int (*)(void*, void*)>(
        g_pause_route_original.load(std::memory_order_acquire));
    if (!original)
        return 0;
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (runtime && runtime->pause_ready.load(std::memory_order_acquire) && event) {
        void* const vtable = read_pointer(event, 0u);
        const auto vtable_addr = reinterpret_cast<uintptr_t>(vtable);
        const auto base_addr = static_cast<uintptr_t>(runtime->image_base);
        const auto offset = (vtable_addr >= base_addr) ? (vtable_addr - base_addr) : ~uintptr_t{0};

        // 1. While a native ASI plugin's pause settings page is active, route
        //    commands to it first. Non-zero consumes the command; 0 passes
        //    through to VISE and the game as usual.
        uint32_t active_page_row_id = 0u;
        int32_t (*on_command)(void*, uint32_t, uint32_t, uint64_t, void*, void*) noexcept = nullptr;
        void* cmd_user = nullptr;
        {
            std::lock_guard<std::mutex> guard(runtime->pause_mutex);
            for (const auto& row : runtime->pause_rows) {
                if (row.active && row.plugin_owned && row.custom_page_active) {
                    active_page_row_id = row.id;
                    on_command = runtime->pause_on_command;
                    cmd_user = runtime->pause_callback_user;
                    if (on_command)
                        runtime->pause_cb_inflight.fetch_add(1u, std::memory_order_acq_rel);
                    break;
                }
            }
        }
        if (active_page_row_id != 0u && on_command) {
            const PauseCallbackInflightGuard inflight(runtime->pause_cb_inflight);
            const uint32_t kind = (offset == pause_event_a_rva)
                                      ? static_cast<uint32_t>(VISE_PAUSE_CMD_ACCEPT)
                                      : static_cast<uint32_t>(VISE_PAUSE_CMD_UNKNOWN);
            const uint64_t event_rva =
                (offset != ~uintptr_t{0}) ? static_cast<uint64_t>(offset) : 0u;
            if (on_command(cmd_user, active_page_row_id, kind, event_rva, router, event) != 0)
                return 1;
        }

        // 2. Accept / A on a focused VISE pause row.
        if (offset == pause_event_a_rva) {
            int32_t focused = -1;
            bool active = false;
            bool plugin_owned = false;
            uint32_t row_id = 0u;
            bool page_open = false;
            int32_t (*on_select)(void*, uint32_t) noexcept = nullptr;
            void* select_user = nullptr;
            {
                std::lock_guard<std::mutex> guard(runtime->pause_mutex);
                focused = runtime->pause_focused;
                if (focused >= 0 &&
                    static_cast<std::size_t>(focused) < runtime->pause_rows.size()) {
                    const auto& row = runtime->pause_rows[static_cast<std::size_t>(focused)];
                    active = row.active;
                    plugin_owned = row.plugin_owned;
                    row_id = row.id;
                    if (active && plugin_owned) {
                        on_select = runtime->pause_on_select;
                        select_user = runtime->pause_callback_user;
                    }
                }
                for (const auto& row : runtime->pause_rows)
                    page_open = page_open || (row.active && (row.page != 0u || row.custom_page_active));
                if (active && plugin_owned && !page_open && on_select)
                    runtime->pause_cb_inflight.fetch_add(1u, std::memory_order_acq_rel);
                else
                    on_select = nullptr;
            }
            if (active) {
                if (plugin_owned) {
                    if (on_select) {
                        const PauseCallbackInflightGuard inflight(runtime->pause_cb_inflight);
                        if (on_select(select_user, row_id) != 0)
                            return 1;
                    }
                } else {
                    if (!page_open)
                        pause_open_page(*runtime, focused);
                    return 1; // handled; the copied Settings bindings never run
                }
            }
        }
    }
    return original(router, event);
}

extern "C" int VISE_CALL game_ui_settings_section_count(
    void* rows, uint32_t* count) noexcept
{
    const auto original = reinterpret_cast<int (*)(void*, uint32_t*)>(
        g_settings_count_original.load(std::memory_order_acquire));
    if (!original)
        return 0;
    int result = original(rows, count);
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (!runtime || !runtime->settings_ready.load(std::memory_order_acquire) || !rows)
        return result;
    if (read_u32(rows, settings_rows_tab_offset) != settings_display_tab)
        return result;

    SettingsBuildCall build{};
    build.runtime = runtime;
    build.rows = rows;
    {
        std::lock_guard<std::mutex> guard(runtime->settings_mutex);
        if (!runtime->settings_section_active)
            return result;
        for (std::size_t i = 0; i < runtime->settings_rows.size(); ++i) {
            if (!runtime->settings_rows[i].active)
                continue;
            if (build.row_count < build.labels.size()) {
                build.labels[build.row_count] = runtime->settings_rows[i].label;
                build.slots[build.row_count] = i;
                build.values[build.row_count] = runtime->settings_values[i];
                ++build.row_count;
            }
        }
    }
    if (build.row_count == 0u)
        return result;

    const auto build_report = invoke_guarded(settings_build_thunk, &build);
    if (build_report.faulted) {
        runtime->settings_ready.store(false, std::memory_order_release);
        report(*runtime, "game ui settings rows: builder faulted; Settings rows are off until "
                         "the game restarts");
        return result;
    }
    if (count && build.added > 0)
        *count += static_cast<uint32_t>(build.added);
    return result + build.added;
}

extern "C" void VISE_CALL game_ui_settings_value_change(void* page, void* address) noexcept
{
    const auto original = reinterpret_cast<void (*)(void*, void*)>(
        g_settings_change_original.load(std::memory_order_acquire));
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (runtime && runtime->settings_ready.load(std::memory_order_acquire) && address) {
        std::lock_guard<std::mutex> guard(runtime->settings_mutex);
        for (std::size_t i = 0; i < runtime->settings_rows.size(); ++i) {
            if (address != static_cast<void*>(&runtime->settings_values[i]))
                continue;
            if (runtime->settings_rows[i].active) {
                runtime->settings_rows[i].changed = true;
                runtime->settings_rows[i].value =
                    *static_cast<const uint8_t*>(address);
            }
            // Always answer our own bytes, even for a row removed before the
            // tab was rebuilt: the title's block has no such field.
            return;
        }
    }
    if (original)
        original(page, address);
}

void game_ui_page_events_reset() noexcept
{
    // A hot reload clears the page table; take down any page still on screen
    // first, or it stays up with no handle left to close it.
    GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire);
    if (runtime && runtime->page_ready && runtime->thread_ready && runtime->thread_ready()) {
        std::array<uint64_t, page_max_handles> handles{};
        const std::size_t count =
            PageEvents::instance().snapshot(handles.data(), handles.size());
        for (std::size_t i = 0; i < count; ++i) {
            PageHandleCall call{};
            call.game = &runtime->game;
            call.handle = handles[i];
            (void)invoke_guarded(page_handle_thunk, &call);
        }
    }
    PageEvents::instance().reset();
}

extern "C" void* VISE_CALL game_ui_text_lookup(
    void* table,
    uint32_t hash,
    uint8_t exact,
    void* table_found) noexcept
{
    if (void* const entry = TextHook::instance().lookup(hash)) {
        if (table)
            *static_cast<uint64_t*>(table) = text_any_table;
        if (table_found)
            *static_cast<uint64_t*>(table_found) = text_any_table;
        return entry;
    }
    const auto original = reinterpret_cast<TextLookupFn>(
        g_text_original.load(std::memory_order_acquire));
    return original ? original(table, hash, exact, table_found) : nullptr;
}

extern "C" void VISE_CALL game_ui_button_event(void* manager, void* payload) noexcept
{
    uint64_t handle = 0u;
    uint32_t action = 0u;
    if (payload) {
        std::memcpy(&handle, static_cast<const uint8_t*>(payload) + 8u, sizeof(handle));
        std::memcpy(&action, static_cast<const uint8_t*>(payload) + 0x10u, sizeof(action));
        if (handle != 0u)
            PageEvents::instance().record(handle, action);
    }
    const auto original = reinterpret_cast<ButtonEventFn>(
        g_button_original.load(std::memory_order_acquire));
    if (original)
        original(manager, payload);

    // Our pause row's page closes on any alert button; the title's own handler
    // may already have removed it, and remove is idempotent for a stale handle.
    if (handle != 0u &&
        (action == page_action_a || action == page_action_b || action == page_action_x ||
         action == page_action_y || action == page_action_fifth)) {
        if (GameUiRuntime* const runtime = g_active_runtime.load(std::memory_order_acquire))
            pause_page_button(*runtime, handle);
    }
}

GameUiRuntime::~GameUiRuntime() noexcept
{
    GameUiRuntime* expected = this;
    g_active_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    expected = this;
    g_phone_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    expected = this;
    g_map_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    expected = this;
    g_map_sprite_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    if (game.map_sprite_table) {
        const uint8_t* const* table_expected = game.map_sprite_table;
        g_map_sprite_table.compare_exchange_strong(table_expected, nullptr,
                                                   std::memory_order_acq_rel);
    }
    // game_ui_shutdown joins the poller. Without it (the process exiting, a static
    // runtime destroyed under the loader lock) a finished poller still owns its
    // handle: let it go rather than join there or let std::thread terminate.
    opened_poller_stop.store(true, std::memory_order_release);
    if (opened_poller.joinable())
        opened_poller.detach();
}

void game_ui_game_thread_tick(GameUiRuntime& runtime) noexcept
{
    drain_one_pending_map_sprite_release(runtime);
    const uint32_t asked = runtime.texture_set_release_asked.load(std::memory_order_acquire);
    if (asked == runtime.texture_set_release_done.load(std::memory_order_acquire))
        return;
    runtime.texture_sets_closing.store(true, std::memory_order_release);
    release_texture_sets(runtime);
    runtime.texture_set_release_done.store(asked, std::memory_order_release);
}

bool game_ui_release_on_game_thread(GameUiRuntime& runtime, std::chrono::milliseconds wait) noexcept
{
    runtime.texture_sets_closing.store(true, std::memory_order_release); // no new holds
    {
        // Nothing held: nothing to wait for (the game may be closing).
        std::lock_guard<std::mutex> guard(runtime.texture_set_mutex);
        bool any = false;
        for (const auto& held : runtime.texture_sets)
            any = any || held.key != 0u;
        if (!any)
            return true;
    }
    const uint32_t asked = runtime.texture_set_release_asked.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    const auto until = std::chrono::steady_clock::now() + wait;
    while (runtime.texture_set_release_done.load(std::memory_order_acquire) != asked) {
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

void game_ui_shutdown(GameUiRuntime& runtime) noexcept
{
    stop_opened_poller(runtime);
    join_game_atlas(runtime.game_atlas);
    release_texture_sets(runtime);
}

const vise_gameui_api_v1* make_game_ui_api(GameUiRuntime& runtime)
{
    g_active_runtime.store(&runtime, std::memory_order_release);
    auto& api = runtime.api;
    api = {};
    api.size = static_cast<uint32_t>(sizeof(vise_gameui_api_v1));
    api.version = VISE_GAMEUI_API_VERSION;
    api.available = (runtime.hud_ready || runtime.prompt_ready ||
                     runtime.picture_ready.load(std::memory_order_acquire) ||
                     runtime.text_ready.load(std::memory_order_acquire) ||
                     runtime.page_ready.load(std::memory_order_acquire) ||
                     runtime.radio_ready.load(std::memory_order_acquire) ||
                     runtime.pause_ready.load(std::memory_order_acquire) ||
                     runtime.settings_ready.load(std::memory_order_acquire) ||
                     runtime.phone_ready.load(std::memory_order_acquire) ||
                     runtime.map_ready.load(std::memory_order_acquire) ||
                     runtime.map_sprites_ready.load(std::memory_order_acquire))
                        ? 1u
                        : 0u;
    api.ctx = &runtime;
    api.status = &api_status;
    api.notice_show = &api_notice_show;
    api.notice_cancel = &api_notice_cancel;
    api.hud_show = &api_hud_show;
    api.hud_poll = &api_hud_poll;
    api.prompt_show = &api_prompt_show;
    api.prompt_pressed = &api_prompt_pressed;
    api.prompt_hide = &api_prompt_hide;
    api.group_show = &api_group_show;
    api.group_poll = &api_group_poll;
    api.group_close = &api_group_close;
    api.page_show = &api_page_show;
    api.page_close = &api_page_close;
    api.page_update = &api_page_update;
    api.page_update_buttons = &api_page_update_buttons;
    api.page_poll = &api_page_poll;
    api.phone_app_add = &api_phone_app_add;
    api.phone_app_remove = &api_phone_app_remove;
    api.save_data_get = &api_save_data_get;
    api.save_data_set = &api_save_data_set;
    api.phone_reminder_add = &api_phone_reminder_add;
    api.phone_message_send = &api_phone_message_send;
    api.phone_feed_post = &api_phone_feed_post;
    api.phone_wallpaper_set = &api_phone_wallpaper_set;
    api.phone_picture_set = &api_phone_picture_set;
    api.pause_row_add = &api_pause_row_add;
    api.pause_row_remove = &api_pause_row_remove;
    api.settings_section_add = &api_settings_section_add;
    api.settings_section_remove = &api_settings_section_remove;
    api.settings_row_add = &api_settings_row_add;
    api.settings_row_remove = &api_settings_row_remove;
    api.settings_row_add_ex = &api_settings_row_add_ex;
    api.settings_row_poll = &api_settings_row_poll;
    api.radio_station_add = &api_radio_station_add;
    api.radio_station_remove = &api_radio_station_remove;
    api.radio_tile_set = &api_radio_tile_set;
    api.picture_load = &api_picture_load;
    api.picture_release = &api_picture_release;
    api.picture_bind = &api_picture_bind;
    api.game_atlas = &api_game_atlas;
    api.texture_set_request = &api_texture_set_request;
    api.texture_set_release = &api_texture_set_release;
    api.phone_is_open = &api_phone_is_open;
    api.phone_screen_rect = &api_phone_screen_rect;
    api.phone_set_screen_rect = &api_phone_set_screen_rect;
    api.phone_contact_add = &api_phone_contact_add;
    api.phone_contact_remove = &api_phone_contact_remove;
    api.phone_contact_poll = &api_phone_contact_poll;
    api.phone_app_poll = &api_phone_app_poll;
    api.mission_flag_get = &api_mission_flag_get;
    api.phone_app_add_clone = &api_phone_app_add_clone;
    api.phone_app_lock = &api_phone_app_lock;
    api.phone_label_watch = &api_phone_label_watch;
    api.phone_label_show = &api_phone_label_show;
    api.phone_label_rows = &api_phone_label_rows;
    api.text_key = &api_text_key;
    api.text_key_release = &api_text_key_release;
    api.phone_call_show = &api_phone_call_show;
    api.phone_call_update = &api_phone_call_update;
    api.phone_call_end = &api_phone_call_end;
    api.phone_call_state = &api_phone_call_state;
    api.map_style_add = &api_map_style_add;
    api.map_style_remove = &api_map_style_remove;
    api.map_sprite_add = &api_map_sprite_add;
    api.map_sprite_remove = &api_map_sprite_remove;
    return &api;
}

bool init_game_ui(
    GameUiRuntime& runtime,
    uint64_t image_base,
    uint32_t image_size,
    std::string_view build,
    std::string_view scripts_dir,
    std::string_view packages_dir,
    NativeRegistry* natives,
    bool (*thread_ready)() noexcept,
    bool (*script_ready)() noexcept,
    void (*log)(void* user, const char* text) noexcept,
    void* log_user,
    uint32_t& out_hud_verified,
    uint32_t& out_hud_missing) noexcept
{
    const bool map_stopped = game_ui_map_stop();
    const bool sprites_stopped = game_ui_map_sprites_stop();
    if (!map_stopped || !sprites_stopped) {
        if (log)
            log(log_user, "game ui: map detour still running during init");
        // Leave runtime.game and runtime.log alone while a map detour is still
        // in flight, but clear readiness and non-detour handles so make_game_ui_api
        // cannot publish a stale worker's registry.
        runtime.natives = nullptr;
        runtime.hud_ready = false;
        runtime.prompt_ready = false;
        runtime.picture_ready.store(false, std::memory_order_release);
        runtime.picture_override_symbols_ok = false;
        runtime.picture_override.store(false, std::memory_order_release);
        runtime.text_ready.store(false, std::memory_order_release);
        runtime.page_symbols_ok = false;
        runtime.page_ready.store(false, std::memory_order_release);
        runtime.radio_symbols_ok = false;
        runtime.radio_registry_ok = false;
        runtime.radio_ready.store(false, std::memory_order_release);
        runtime.pause_symbols_ok = false;
        runtime.pause_ready.store(false, std::memory_order_release);
        runtime.settings_symbols_ok = false;
        runtime.settings_ready.store(false, std::memory_order_release);
        runtime.phone_symbols_ok = false;
        runtime.phone_contact_symbols_ok = false;
        runtime.phone_item_source_symbols_ok = false;
        runtime.phone_event_symbols_ok = false;
        runtime.phone_ready.store(false, std::memory_order_release);
        runtime.phone_contacts_ready.store(false, std::memory_order_release);
        runtime.phone_item_source_ready.store(false, std::memory_order_release);
        runtime.phone_events_ready.store(false, std::memory_order_release);
        if (!runtime.archive_watch_on.load(std::memory_order_acquire))
            runtime.archives_ready = false;
        runtime.texture_sets_ready = false;
        runtime.map_symbols_ok = false;
        runtime.map_ready.store(false, std::memory_order_release);
        runtime.map_sprites_symbols_ok = false;
        runtime.map_list_sprites_symbols_ok = false;
        runtime.map_sizing_symbols_ok = false;
        runtime.map_sprites_ready.store(false, std::memory_order_release);
        runtime.map_list_sprites_ready.store(false, std::memory_order_release);
        runtime.map_sizing_ready.store(false, std::memory_order_release);
        refresh_game_ui_status(runtime);
        return false;
    }
    release_texture_sets(runtime); // holds from an earlier init, with its calls
    runtime.game = {};
    runtime.natives = natives;
    runtime.scripts_dir.assign(scripts_dir.begin(), scripts_dir.end());
    runtime.packages_dir.assign(packages_dir.begin(), packages_dir.end());
    runtime.image_base = image_base;
    runtime.thread_ready = thread_ready;
    runtime.script_ready = script_ready;
    runtime.log = log;
    runtime.log_user = log_user;
    runtime.hud_ready = false;
    runtime.prompt_ready = false;
    runtime.picture_ready.store(false, std::memory_order_release);
    runtime.picture_override_symbols_ok = false;
    // The archive watch, when it runs, set these up before this and reads them
    // from game threads: they stay as they are.
    const bool archive_watch = runtime.archive_watch_on.load(std::memory_order_acquire);
    if (!archive_watch) {
        runtime.archives_ready = false;
        runtime.archives_faulted.store(false);
    }
    runtime.texture_sets_ready = false;
    runtime.texture_sets_faulted.store(false);
    runtime.texture_sets_closing.store(false);
    {
        auto& atlas = runtime.game_atlas;
        join_game_atlas(atlas);
        std::lock_guard<std::mutex> guard(atlas.mutex);
        atlas.stage = GameUiRuntime::GameAtlas::Stage::idle;
        atlas.status = VISE_OK;
        atlas.reason.clear();
        atlas.drawn.store(false);
        atlas.draw_ok = false;
        atlas.draw_reason.clear();
        atlas.fontlib = {};
        atlas.icons = {};
        atlas.atlas = {};
        atlas.view = {};
        atlas.view_fonts.clear();
        atlas.view_glyphs.clear();
        atlas.view_shapes.clear();
        atlas.view_icons.clear();
    }
    runtime.picture_override.store(false, std::memory_order_release);
    runtime.text_ready.store(false, std::memory_order_release);
    runtime.page_symbols_ok = false;
    runtime.page_ready.store(false, std::memory_order_release);
    runtime.radio_symbols_ok = false;
    runtime.radio_registry_ok = false;
    runtime.radio_ready.store(false, std::memory_order_release);
    runtime.radio_disabled.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.radio_mutex);
        runtime.radio_object = nullptr;
        runtime.radio_title_count = 0u;
        runtime.radio_title_entries.clear();
        runtime.radio_stations.fill({});
        runtime.next_radio_id = 1u;
    }
    runtime.pause_symbols_ok = false;
    runtime.pause_ready.store(false, std::memory_order_release);
    runtime.settings_symbols_ok = false;
    runtime.settings_ready.store(false, std::memory_order_release);
    runtime.phone_symbols_ok = false;
    runtime.phone_contact_symbols_ok = false;
    runtime.phone_item_source_symbols_ok = false;
    runtime.phone_event_symbols_ok = false;
    runtime.phone_ready.store(false, std::memory_order_release);
    runtime.phone_contacts_ready.store(false, std::memory_order_release);
    runtime.phone_item_source_ready.store(false, std::memory_order_release);
    runtime.phone_events_ready.store(false, std::memory_order_release);
    runtime.phone_disabled.store(false, std::memory_order_release);
    runtime.phone_home.store(0u, std::memory_order_release);
    phone_labels_forget();
    runtime.phone_contacts_obj.store(0u, std::memory_order_release);
    runtime.phone_call_screen.store(0u, std::memory_order_release);
    runtime.phone_call_live_state.store(VISE_GAMEUI_PHONE_CALL_IDLE, std::memory_order_release);
    runtime.phone_call_live_id.store(0u, std::memory_order_release);
    runtime.phone_call_live_applied.store(0u, std::memory_order_release);
    runtime.phone_call_live_on_call.store(0u, std::memory_order_release);
    runtime.phone_contacts_item_source_base.store(0u, std::memory_order_release);
    runtime.phone_contacts_stock_count.store(0u, std::memory_order_release);
    runtime.phone_contacts_total_count.store(0u, std::memory_order_release);
    runtime.phone_contacts_row_prefab.store(0u, std::memory_order_release);
    runtime.phone_wallpaper.store(0u, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(runtime.phone_mutex);
        runtime.phone_apps.fill({});
        runtime.phone_focus = {};
        runtime.phone_call = {};
        runtime.next_phone_call_id = GameUiRuntime::first_phone_call_id;
        runtime.next_phone_app_id = phone_first_app_id;
    }
    runtime.map_symbols_ok = false;
    runtime.map_ready.store(false, std::memory_order_release);
    runtime.map_sprites_symbols_ok = false;
    runtime.map_list_sprites_symbols_ok = false;
    runtime.map_sizing_symbols_ok = false;
    runtime.map_sprites_ready.store(false, std::memory_order_release);
    runtime.map_list_sprites_ready.store(false, std::memory_order_release);
    runtime.map_sizing_ready.store(false, std::memory_order_release);
    runtime.hud_disabled.store(false, std::memory_order_release);
    runtime.prompt_disabled.store(false, std::memory_order_release);
    TextHook::instance().reset(true);
    game_ui_page_events_reset();
    {
        std::lock_guard<std::mutex> guard(runtime.track_mutex);
        runtime.notices.fill({});
        runtime.prompts.fill({});
        runtime.groups.fill({});
        runtime.next_group_id = 0x40000001u;
    }
    {
        std::lock_guard<std::mutex> guard(runtime.picture_mutex);
        runtime.pictures.fill({});
        runtime.aliases.fill({});
    }
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        runtime.pause_rows.fill({});
        runtime.pause_focused = -1;
        runtime.pause_shape_matches = 0u;
        runtime.next_pause_id = 0x4C415200u;
    }
    {
        std::lock_guard<std::mutex> guard(runtime.settings_mutex);
        runtime.settings_rows.fill({});
        runtime.settings_values.fill(0u);
        runtime.settings_section_id = 0u;
        runtime.settings_section_active = false;
        runtime.settings_section_name.clear();
        runtime.next_settings_id = 0x4C415300u;
    }

    out_hud_verified = 0u;
    out_hud_missing = static_cast<uint32_t>(hud_symbol_count);

    if (build != "1.0.2.1") {
        std::array<char, 1024> status{};
        std::snprintf(status.data(), status.size(),
                      "unsupported build '%.*s' (only 1.0.2.1 has an address table); "
                      "every surface is not_supported",
                      static_cast<int>(build.size()), build.data());
        runtime.status_text = status;
        runtime.status_text_map_off = status;
        runtime.status_text_sprites_off = status;
        runtime.status_text_map_both_off = status;
        return false;
    }

    uint32_t hud_verified = 0u;
    uint32_t hud_missing = 0u;
    const bool hud_verified_all = verify_symbols(hud_symbols, hud_symbol_count, image_base,
                                                 image_size, hud_verified, hud_missing);
    out_hud_verified = hud_verified;
    out_hud_missing = hud_missing;
    if (hud_verified_all && hud_lock_object_rva < image_size) {
        fill_hud_symbols(image_base, runtime.game);
        runtime.hud_ready = true;
    }

    uint32_t prompt_verified = 0u;
    uint32_t prompt_missing = 0u;
    const bool prompt_verified_all =
        verify_symbols(prompt_symbols, prompt_symbol_count, image_base, image_size,
                       prompt_verified, prompt_missing);
    if (prompt_verified_all && natives) {
        fill_prompt_symbols(image_base, runtime.game);
        runtime.prompt_ready = true;
    }

    uint32_t picture_verified = 0u;
    uint32_t picture_missing = 0u;
    const bool picture_verified_all =
        verify_symbols(picture_symbols, picture_symbol_count, image_base, image_size,
                       picture_verified, picture_missing);
    if constexpr (enable_picture_path && picture_decoding_available) {
        if (picture_verified_all && picture_store_rva < image_size) {
            fill_picture_symbols(image_base, runtime.game);
            if (!runtime.picture_disabled.load(std::memory_order_acquire))
                runtime.picture_ready.store(true, std::memory_order_release);
        }
    } else {
        (void)picture_verified_all;
    }

    uint32_t archive_verified = 0u;
    uint32_t archive_missing = 0u;
    if (verify_symbols(archive_symbols, archive_symbol_count, image_base, image_size,
                       archive_verified, archive_missing) &&
        verify_data_checks(archive_data_checks, archive_data_check_count, image_base,
                           image_size) &&
        archive_table_global_rva < image_size && !archive_watch) {
        fill_archive_calls(runtime);
        runtime.archives_ready = true;
    }

    uint32_t texture_set_verified = 0u;
    uint32_t texture_set_missing = 0u;
    if (verify_symbols(texture_set_symbols, texture_set_symbol_count, image_base, image_size,
                       texture_set_verified, texture_set_missing) &&
        verify_data_checks(texture_set_data_checks, texture_set_data_check_count, image_base,
                           image_size) &&
        txd_bucket_count_rva < image_size && txd_first_index_rva < image_size) {
        fill_texture_set_calls(runtime);
        runtime.texture_sets_ready = true;
    }

    uint32_t override_verified = 0u;
    uint32_t override_missing = 0u;
    const bool override_verified_all =
        verify_symbols(override_symbols, override_symbol_count, image_base, image_size,
                       override_verified, override_missing);
    if (override_verified_all && verify_picture_gate(image_base, image_size)) {
        fill_override_symbols(image_base, runtime.game);
        runtime.picture_override_symbols_ok = true;
    }

    uint32_t page_verified = 0u;
    uint32_t page_missing = 0u;
    const bool page_verified_all =
        verify_symbols(page_symbols, page_symbol_count, image_base, image_size, page_verified,
                       page_missing);
    if (page_verified_all) {
        fill_page_symbols(image_base, runtime.game);
        runtime.page_symbols_ok = true;
    }
    uint32_t label_verified = 0u;
    uint32_t label_missing = 0u;
    if (verify_symbols(label_symbols, std::size(label_symbols), image_base, image_size,
                       label_verified, label_missing))
        runtime.game.text_exists = reinterpret_cast<bool (*)(uint32_t)>(
            static_cast<uintptr_t>(image_base + text_exists_rva));

    uint32_t radio_verified = 0u;
    uint32_t radio_missing = 0u;
    runtime.radio_symbols_ok = verify_symbols(radio_symbols, radio_symbol_count, image_base,
                                              image_size, radio_verified, radio_missing);
    uint32_t radio_registry_verified = 0u;
    uint32_t radio_registry_missing = 0u;
    runtime.radio_registry_ok =
        verify_symbols(radio_registry_symbols, radio_registry_symbol_count, image_base,
                       image_size, radio_registry_verified, radio_registry_missing) &&
        static_cast<uint64_t>(radio_manager_global_rva) + sizeof(void*) <= image_size;
    if (runtime.radio_registry_ok)
        fill_radio_registry_symbols(image_base, runtime.game);

    uint32_t pause_verified = 0u;
    uint32_t pause_missing = 0u;
    const bool pause_core_verified =
        verify_symbols(pause_symbols, pause_core_symbol_count, image_base, image_size,
                       pause_verified, pause_missing);
    // The panel test is optional: without it the attach walk uses the known
    // container vtables instead, so one unverified symbol cannot take the
    // pause surface down.
    uint32_t is_panel_verified = 0u;
    uint32_t is_panel_missing = 0u;
    const bool is_panel_ok =
        verify_symbols(pause_symbols + pause_core_symbol_count, 1u, image_base, image_size,
                       is_panel_verified, is_panel_missing);
    pause_verified += is_panel_verified;
    pause_missing += is_panel_missing;
    if (pause_core_verified &&
        verify_data_checks(pause_data_checks, pause_data_check_count, image_base, image_size)) {
        fill_pause_symbols(image_base, runtime.game);
        if (!is_panel_ok)
            runtime.game.pause_is_panel = nullptr;
        runtime.pause_symbols_ok = true;
    }

    uint32_t settings_verified = 0u;
    uint32_t settings_missing = 0u;
    const bool settings_verified_all =
        verify_symbols(settings_symbols, settings_symbol_count, image_base, image_size,
                       settings_verified, settings_missing);
    if (settings_verified_all &&
        verify_data_checks(settings_data_checks, settings_data_check_count, image_base,
                           image_size)) {
        fill_settings_symbols(image_base, runtime.game);
        runtime.settings_symbols_ok = true;
    }

    uint32_t phone_verified = 0u;
    uint32_t phone_missing = 0u;
    runtime.phone_symbols_ok = verify_symbols(phone_symbols, phone_symbol_count, image_base,
                                              image_size, phone_verified, phone_missing);
    if (runtime.phone_symbols_ok && hud_lock_object_rva < image_size)
        fill_phone_symbols(image_base, runtime.game);
    else
        runtime.phone_symbols_ok = false;
    uint32_t contacts_verified = 0u;
    uint32_t contacts_missing = 0u;
    runtime.phone_contact_symbols_ok =
        runtime.phone_symbols_ok && phone_cards_rva + sizeof(uint64_t) <= image_size &&
        verify_symbols(phone_contact_symbols, std::size(phone_contact_symbols), image_base,
                       image_size, contacts_verified, contacts_missing);
    if (runtime.phone_contact_symbols_ok)
        fill_phone_contact_symbols(image_base, runtime.game);

    uint32_t item_source_verified = 0u;
    uint32_t item_source_missing = 0u;
    runtime.phone_item_source_symbols_ok =
        runtime.phone_contact_symbols_ok &&
        verify_symbols(phone_item_source_symbols, std::size(phone_item_source_symbols), image_base,
                       image_size, item_source_verified, item_source_missing) &&
        verify_data_checks(phone_item_source_data_checks, std::size(phone_item_source_data_checks),
                           image_base, image_size);
    if (runtime.phone_item_source_symbols_ok)
        fill_phone_item_source_symbols(image_base, runtime.game);

    uint32_t event_verified = 0u;
    uint32_t event_missing = 0u;
    runtime.phone_event_symbols_ok = runtime.phone_symbols_ok &&
        verify_symbols(phone_event_symbols, std::size(phone_event_symbols), image_base,
                       image_size, event_verified, event_missing);

    uint32_t map_verified = 0u;
    uint32_t map_missing = 0u;
    runtime.map_symbols_ok = verify_symbols(map_symbols, map_symbol_count, image_base, image_size,
                                            map_verified, map_missing) &&
                             map_style_table_rva + 0x10u <= image_size;
    if (runtime.map_symbols_ok)
        fill_map_symbols(image_base, runtime.game);

    uint32_t map_sprites_verified = 0u;
    uint32_t map_sprites_missing = 0u;
    runtime.map_sprites_symbols_ok =
        verify_symbols(map_sprite_symbols, map_sprite_symbol_count, image_base, image_size,
                       map_sprites_verified, map_sprites_missing) &&
        map_sprite_table_rva + 0x10u <= image_size;
    if (runtime.map_sprites_symbols_ok)
        fill_map_sprite_symbols(image_base, runtime.game);

    uint32_t map_list_verified = 0u;
    uint32_t map_list_missing = 0u;
    runtime.map_list_sprites_symbols_ok =
        runtime.map_sprites_symbols_ok &&
        verify_symbols(map_list_sprite_symbols, map_list_sprite_symbol_count, image_base,
                       image_size, map_list_verified, map_list_missing);

    uint32_t map_sizing_verified = 0u;
    uint32_t map_sizing_missing = 0u;
    runtime.map_sizing_symbols_ok =
        runtime.map_sprites_symbols_ok &&
        verify_symbols(map_sizing_symbols, map_sizing_symbol_count, image_base, image_size,
                       map_sizing_verified, map_sizing_missing);

    // Pause and Settings share the alert page for a row's A action.
    runtime.status_hud_verified = hud_verified;
    runtime.status_hud_missing = hud_missing;
    runtime.status_prompt_verified = prompt_verified;
    runtime.status_picture_verified = picture_verified;
    runtime.status_page_verified = page_verified;
    runtime.status_radio_verified = radio_verified;
    runtime.status_phone_verified = phone_verified;
    runtime.status_pause_verified = pause_verified;
    runtime.status_settings_verified = settings_verified;
    runtime.status_map_verified = map_verified;
    runtime.status_map_sprites_verified = map_sprites_verified;
    refresh_game_ui_status(runtime);

    return runtime.hud_ready || runtime.prompt_ready ||
           runtime.picture_ready.load(std::memory_order_acquire) || runtime.page_symbols_ok ||
           runtime.radio_symbols_ok || runtime.pause_symbols_ok ||
           runtime.settings_symbols_ok || runtime.phone_symbols_ok || runtime.map_symbols_ok ||
           runtime.map_sprites_symbols_ok;
}

} // namespace vise::core

