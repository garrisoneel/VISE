#pragma once

#include "luau_config.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace vise::luau {

// A one-folder package is `packages/<id>/` with a `vise.mod.json` manifest:
//
//   packages/<id>/vise.mod.json
//   packages/<id>/scripts/main.luau        (the declared entry, one per package)
//   packages/<id>/scripts/lib/*.luau       (modules, not separate scripts)
//   packages/<id>/assets/*                 (served through "@/assets/...")
//
// `packages/.disabled/<id>/` is never discovered. Manifest parsing and package
// discovery come from the shared `vise::mod_package` contract in
// <vise/mod_package.hpp>; the adapters below map its scan entries into
// `PackageInfo` and re-use its per-package file/byte caps for hot changes.

struct PackageInfo {
    std::string id;
    std::string name;
    std::string version;
    std::string entry; // normalized, relative to the package root ("scripts/main.luau")
    int load_order = 0;
    std::filesystem::path root;

    bool operator==(const PackageInfo&) const = default;
};

// Validates one package through `vise::mod_package::load_package_manifest` and maps
// it into `PackageInfo`. `error` receives the shared validation reason or the
// Luau-only per-package file/byte cap failure.
std::optional<PackageInfo> load_package_manifest(const std::filesystem::path& package_root,
                                                 std::string& error);

// Scans immediate `<packages_dir>/*/vise.mod.json` directories through
// `vise::mod_package::scan_packages`, skipping `packages/.disabled`, dot directories
// and symlinks. Every invalid active package produces exactly one `log` line; the
// rest still load. The result is sorted by `(load_order, id)`.
std::vector<PackageInfo> discover_packages(
    const std::filesystem::path& packages_dir,
    const std::function<void(std::string_view)>& log = {});

// Resolves an asset path after `@/` inside the package root. The first component must
// be `assets` (for example "assets/icon.png"). Rejects absolute/rooted paths, NUL, `..`,
// empty segments, Windows drive/UNC prefixes, symlinks/reparse points along the path and
// any other top-level directory. The file must be a regular file.
std::optional<std::filesystem::path> resolve_package_asset(
    const PackageInfo& package, std::string_view relative_path) noexcept;

// One loaded package entry: its manifest, entry source, and a version for every
// `scripts/lib/**/*.luau` module. Any module edit changes the snapshot, so the whole
// package reloads (not only the modules a script happened to require).
struct PackageScriptSource {
    PackageInfo package;
    std::string source;
    ModuleVersions modules;

    bool operator==(const PackageScriptSource&) const = default;
};

struct PackageSnapshot {
    std::vector<PackageScriptSource> scripts;
    // Entry identities (`<id>/<entry>`) whose entry file is over max_source_bytes.
    std::set<std::u8string> oversized;
    // False when a module walk stopped at the entry limit or on an iterator
    // error. Such a snapshot is never published as a new version.
    bool complete = true;

    bool operator==(const PackageSnapshot&) const = default;
};

// Polls package entries exactly like DirectoryWatch polls flat scripts: a stable
// snapshot must match on two consecutive reads 250 ms apart, and only the entry plus
// `scripts/lib/**/*.luau` are read. Assets are never opened.
class PackageWatch {
public:
    using Log = std::function<void(std::string_view)>;

    PackageWatch(std::filesystem::path packages_dir, std::size_t max_source_bytes,
                 Log log = {});
    PackageWatch(PackageWatch&&) noexcept = default;
    PackageWatch& operator=(PackageWatch&&) noexcept = default;
    PackageWatch(const PackageWatch&) = delete;
    PackageWatch& operator=(const PackageWatch&) = delete;

    const std::filesystem::path& directory() const noexcept { return directory_; }
    const std::vector<PackageInfo>& packages() const noexcept { return packages_; }
    std::size_t max_source_bytes() const noexcept { return max_source_bytes_; }

    const PackageSnapshot* poll(double seconds, bool include_unchanged = false);
    const std::set<std::u8string>& oversized() const noexcept;
    void accept() noexcept { pending_ = false; }
    bool unavailable() const noexcept { return unavailable_; }

    // The identity of one package entry: `<id>/<entry>`.
    static std::u8string identity(const PackageInfo& package);

private:
    std::optional<PackageSnapshot> read_snapshot();

    struct CapRejection {
        std::string source;
        ModuleVersions modules;
        // Re-check an unchanged rejection occasionally: deleting unrelated
        // files can bring the package back within the caps.
        std::uint64_t checks = 0u;
    };

    std::filesystem::path directory_;
    std::size_t max_source_bytes_ = default_max_source_bytes;
    Log log_;
    std::vector<PackageInfo> packages_;
    std::optional<PackageSnapshot> observed_;
    // Hot changes that grew a package past the shared caps; the last good
    // version keeps running until the package returns within the limits.
    std::map<std::u8string, CapRejection> cap_rejected_;
    double until_poll_ = 0;
    bool pending_ = false;
    bool unavailable_ = false;
    bool incomplete_reported_ = false;
};

} // namespace vise::luau
