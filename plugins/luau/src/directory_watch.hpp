#pragma once

#include "luau_config.hpp"

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace vise::luau {

// The key a flat `<id>.luau` and `packages/<id>/` share: case-folded on Windows
// so a capitalization-only rename still counts as the same script.
inline std::u8string flat_shadow_key(std::u8string_view name)
{
#ifdef _WIN32
    std::u8string folded(name);
    for (char8_t& ch : folded) {
        if (ch >= u8'A' && ch <= u8'Z')
            ch = static_cast<char8_t>(ch - u8'A' + u8'a');
    }
    return folded;
#else
    return std::u8string(name);
#endif
}

class DirectoryWatch {
public:
    using Sources = std::map<std::u8string, std::string>;
    using Names = std::set<std::u8string>;
    // Why the last poll() could not use the folder.
    enum class Unavailable { no, unreadable, too_many_scripts, too_many_entries };

    explicit DirectoryWatch(std::filesystem::path directory,
                            std::size_t max_scripts = default_max_scripts,
                            std::size_t max_source_bytes = default_max_source_bytes);
    const std::filesystem::path& directory() const noexcept { return directory_; }
    std::size_t max_scripts() const noexcept { return max_scripts_; }
    std::size_t max_source_bytes() const noexcept { return max_source_bytes_; }
    // Module consumers also need stable polls when no entry script changed.
    const Sources* poll(double seconds, bool include_unchanged = false);
    // The `.luau` files of the snapshot poll() last returned that are over max_source_bytes.
    // They are not in its Sources; a change to this set alone also makes a new snapshot.
    const Names& oversized() const noexcept;
    void accept() noexcept { pending_ = false; }
    bool unavailable() const noexcept { return unavailable_ != Unavailable::no; }
    Unavailable unavailable_reason() const noexcept { return unavailable_; }
    // The loadable `.luau` files the last poll() found when it reported too_many_scripts.
    std::size_t scripts_found() const noexcept { return scripts_found_; }
    // Directory entries (of any kind) scanned before the folder counts as too_many_entries.
    std::size_t entry_limit() const noexcept;
    // Flat names a package shadows: they are neither read nor counted against
    // max_scripts, so a package copy never costs a second slot.
    void set_shadowed_names(std::set<std::u8string> names) { shadowed_ = std::move(names); }

private:
    struct Snapshot {
        Sources sources;
        Names oversized;

        bool operator==(const Snapshot&) const = default;
    };

    std::optional<Snapshot> read_snapshot();

    std::filesystem::path directory_;
    std::size_t max_scripts_ = default_max_scripts;
    std::size_t max_source_bytes_ = default_max_source_bytes;
    std::optional<Snapshot> observed_;
    std::set<std::u8string> shadowed_;
    std::vector<char> read_buffer_;
    double until_poll_ = 0;
    bool pending_ = false;
    Unavailable unavailable_ = Unavailable::no;
    std::size_t scripts_found_ = 0;
};

} // namespace vise::luau
