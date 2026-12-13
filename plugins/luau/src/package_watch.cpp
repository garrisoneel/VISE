#include "package_watch.hpp"

#include <vise/mod_package.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

namespace vise::luau {

namespace {

constexpr double poll_seconds = 0.25;
constexpr std::size_t max_entry_path_bytes = 1024u;

std::filesystem::path utf8_path(std::string_view utf8)
{
    std::u8string bytes;
    bytes.reserve(utf8.size());
    for (unsigned char ch : utf8)
        bytes.push_back(static_cast<char8_t>(ch));
    return std::filesystem::path(bytes);
}

std::string path_text(const std::filesystem::path& path)
{
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

bool is_plain_directory(const std::filesystem::path& path) noexcept
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    return !ec && !vise::mod_package::is_link_or_reparse_point(path) &&
           std::filesystem::is_directory(status);
}

bool is_plain_file(const std::filesystem::path& path) noexcept
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    return !ec && !vise::mod_package::is_link_or_reparse_point(path) &&
           std::filesystem::is_regular_file(status);
}

std::string lowercase_extension(const std::filesystem::path& file)
{
    const std::u8string ext = file.extension().u8string();
    std::string out(reinterpret_cast<const char*>(ext.data()), ext.size());
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Reads at most `limit + 1` bytes of a regular, non-symlink file. `out.size() > limit`
// means the file is over the limit; the caller decides whether that is an oversized
// entry or a module that require() will refuse.
bool read_file_prefix(const std::filesystem::path& file, std::size_t limit, std::string& out)
{
    out.clear();
    if (!is_plain_file(file))
        return false;
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec)
        return false;
    const std::uintmax_t bounded =
        limit == std::numeric_limits<std::size_t>::max()
            ? size
            : std::min<std::uintmax_t>(size, static_cast<std::uintmax_t>(limit) + 1u);
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return false;
    out.resize(static_cast<std::size_t>(bounded));
    in.read(out.data(), static_cast<std::streamsize>(out.size()));
    if (in.bad())
        return false;
    out.resize(static_cast<std::size_t>(in.gcount()));
    return true;
}

bool is_windows_path_prefix(std::string_view path) noexcept
{
    if (path.size() >= 2u && path[1] == ':')
        return true;
    return path.size() >= 2u &&
           ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/'));
}

bool split_relative_segments(std::string_view text, std::vector<std::string_view>& out) noexcept
{
    out.clear();
    std::size_t pos = 0u;
    while (pos <= text.size()) {
        const std::size_t slash = text.find('/', pos);
        const std::string_view segment =
            slash == std::string_view::npos ? text.substr(pos) : text.substr(pos, slash - pos);
        if (segment.empty() || segment == "." || segment == "..")
            return false;
        out.push_back(segment);
        if (slash == std::string_view::npos)
            break;
        pos = slash + 1u;
    }
    return !out.empty();
}

// True when every component from `root` down to the relative target is a real
// (non-symlinked) directory and the target itself is a regular file.
bool plain_contained_file(const std::filesystem::path& root,
                          const std::vector<std::string_view>& segments,
                          std::filesystem::path& target) noexcept
{
    if (!is_plain_directory(root))
        return false;
    std::filesystem::path current = root;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        current /= utf8_path(segments[i]);
        if (i + 1u == segments.size()) {
            if (!is_plain_file(current))
                return false;
        } else if (!is_plain_directory(current)) {
            return false;
        }
    }
    target = std::move(current);
    return true;
}

bool contained_under(const std::filesystem::path& root,
                     const std::filesystem::path& target) noexcept
{
    std::error_code ec;
    const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(root, ec);
    if (ec || canonical_root.empty())
        return false;
    const std::filesystem::path canonical_target =
        std::filesystem::weakly_canonical(target, ec);
    if (ec || canonical_target.empty() || canonical_target == canonical_root)
        return false;
    const std::filesystem::path rel = std::filesystem::relative(canonical_target,
                                                               canonical_root, ec);
    if (ec || rel.empty() || rel.is_absolute())
        return false;
    for (const auto& part : rel) {
        if (part == "..")
            return false;
    }
    return true;
}

bool package_within_caps(const std::filesystem::path& root, std::string& error)
{
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec), end;
    if (ec) {
        error = "the package folder cannot be read";
        return false;
    }
    std::size_t files = 0u;
    std::uintmax_t bytes = 0u;
    std::size_t scanned = 0u;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            error = "the package folder cannot be read";
            return false;
        }
        if (++scanned > max_package_scan_entries) {
            error = "the package has more than " + std::to_string(max_package_scan_entries) +
                    " entries";
            return false;
        }
        const auto status = it->symlink_status(ec);
        if (ec) {
            error = "a package entry cannot be read";
            return false;
        }
        if (vise::mod_package::is_link_or_reparse_point(it->path())) {
            if (std::filesystem::is_directory(it->status(ec)) && !ec)
                it.disable_recursion_pending();
            continue;
        }
        if (!std::filesystem::is_regular_file(status))
            continue;
        if (++files > max_package_files) {
            error = "the package has more than " + std::to_string(max_package_files) + " files";
            return false;
        }
        const std::uintmax_t size = it->file_size(ec);
        if (ec) {
            error = "a package file's size cannot be read";
            return false;
        }
        bytes += size;
        if (bytes > max_package_bytes) {
            error = "the package is over " + std::to_string(max_package_bytes) + " bytes";
            return false;
        }
    }
    return true;
}

// Maps a shared-scan package into the Luau watch shape and applies the Luau-only
// file/byte caps. Manifest schema, id, entry and containment rules belong to
// `vise::mod_package`.
std::optional<PackageInfo> package_info_from(
    const vise::mod_package::PackageManifest& manifest,
    const std::filesystem::path& package_root, std::string& error)
{
    if (!package_within_caps(package_root, error))
        return std::nullopt;

    PackageInfo package;
    package.id = manifest.id;
    package.name = manifest.name;
    package.version = manifest.version;
    package.entry = manifest.entry;
    package.load_order = static_cast<int>(manifest.load_order);

    std::error_code ec;
    package.root = std::filesystem::weakly_canonical(package_root, ec);
    if (ec || package.root.empty()) {
        error = "the package folder cannot be resolved";
        return std::nullopt;
    }
    package.entry_path = package.root / utf8_path(package.entry);
    return package;
}

} // namespace

std::u8string PackageWatch::identity(const PackageInfo& package)
{
    std::u8string out;
    out.reserve(package.id.size() + 1u + package.entry.size());
    for (char c : package.id)
        out.push_back(static_cast<char8_t>(c));
    out.push_back(u8'/');
    for (char c : package.entry)
        out.push_back(static_cast<char8_t>(c));
    return out;
}

std::optional<PackageInfo> load_package_manifest(const std::filesystem::path& package_root,
                                                 std::string& error)
{
    error.clear();
    if (!is_plain_directory(package_root)) {
        error = "the package folder is missing or is a symlink";
        return std::nullopt;
    }
    const auto result = vise::mod_package::load_package_manifest(package_root);
    if (!result.valid) {
        error = result.detail.empty()
                    ? std::string(vise::mod_package::manifest_issue_name(result.issue))
                    : result.detail;
        return std::nullopt;
    }
    return package_info_from(result.manifest, package_root, error);
}

std::vector<PackageInfo> discover_packages(
    const std::filesystem::path& packages_dir,
    const std::function<void(std::string_view)>& log)
{
    std::vector<PackageInfo> found;
    if (!is_plain_directory(packages_dir))
        return found;

    const auto scan = vise::mod_package::scan_packages(packages_dir);
    const auto report_skip = [&log](std::string_view id, std::string_view detail) {
        if (!log)
            return;
        // Active-package errors already carry a `package '<id>': ` prefix.
        const std::string prefix = "package '" + std::string(id) + "': ";
        if (detail.starts_with(prefix))
            detail.remove_prefix(prefix.size());
        log("Luau package '" + std::string(id) + "' skipped: " + std::string(detail));
    };

    for (const auto& entry : scan.invalid) {
        if (entry.disabled)
            continue; // core validates disabled packages; Luau never loads them
        report_skip(entry.id, entry.error);
    }

    found.reserve(scan.active.size());
    for (const auto& entry : scan.active) {
        std::string error;
        auto package = package_info_from(entry.manifest, entry.root, error);
        if (!package) {
            report_skip(entry.id, error);
            continue;
        }
        found.push_back(std::move(*package));
    }
    return found;
}

std::optional<std::filesystem::path> resolve_package_asset(
    const PackageInfo& package, std::string_view relative_path) noexcept
{
    try {
        if (relative_path.empty() || relative_path.size() > max_entry_path_bytes ||
            relative_path.find('\0') != std::string_view::npos ||
            relative_path.find('\\') != std::string_view::npos ||
            relative_path.front() == '/' || is_windows_path_prefix(relative_path)) {
            return std::nullopt;
        }
        std::vector<std::string_view> segments;
        if (!split_relative_segments(relative_path, segments) ||
            segments.front() != "assets") {
            return std::nullopt;
        }
        std::filesystem::path target;
        if (!plain_contained_file(package.root, segments, target) ||
            !contained_under(package.root, target)) {
            return std::nullopt;
        }
        return target;
    } catch (...) {
        return std::nullopt;
    }
}

PackageWatch::PackageWatch(std::filesystem::path packages_dir, std::size_t max_source_bytes,
                           Log log)
    : directory_(std::move(packages_dir)),
      max_source_bytes_(std::clamp(max_source_bytes, min_max_source_bytes,
                                   upper_max_source_bytes)),
      log_(std::move(log))
{
    packages_ = discover_packages(directory_, [this](std::string_view line) {
        if (log_)
            log_(line);
    });
}

const std::set<std::u8string>& PackageWatch::oversized() const noexcept
{
    static const std::set<std::u8string> none;
    return observed_ ? observed_->oversized : none;
}

std::optional<PackageSnapshot> PackageWatch::read_snapshot()
{
    unavailable_ = true;
    if (!is_plain_directory(directory_))
        return std::nullopt;
    unavailable_ = false;

    PackageSnapshot snapshot;
    std::string contents;
    for (const PackageInfo& package : packages_) {
        const std::u8string key = identity(package);
        if (!read_file_prefix(package.entry_path, max_source_bytes_, contents))
            continue; // removed or unreadable: the running version is unloaded
        if (contents.size() > max_source_bytes_) {
            snapshot.oversized.insert(key);
            continue;
        }

        PackageScriptSource item;
        item.package = package;
        item.source = contents;

        const std::filesystem::path lib = package.root / "scripts" / "lib";
        if (is_plain_directory(lib)) {
            std::error_code ec;
            std::filesystem::recursive_directory_iterator it(
                lib, std::filesystem::directory_options::skip_permission_denied, ec), end;
            std::size_t scanned = 0u;
            for (; !ec && it != end; it.increment(ec)) {
                if (++scanned > max_package_scan_entries)
                    break;
                const auto status = it->symlink_status(ec);
                if (ec)
                    break;
                if (vise::mod_package::is_link_or_reparse_point(it->path())) {
                    if (std::filesystem::is_directory(it->status(ec)) && !ec)
                        it.disable_recursion_pending();
                    continue;
                }
                if (!std::filesystem::is_regular_file(status) ||
                    lowercase_extension(it->path()) != ".luau") {
                    continue;
                }
                const std::filesystem::path rel = it->path().lexically_relative(lib);
                std::string module_key = path_text(rel);
                const std::size_t dot = module_key.rfind('.');
                if (dot != std::string::npos)
                    module_key.resize(dot);
                std::replace(module_key.begin(), module_key.end(), '\\', '/');

                std::string module_source;
                if (!read_file_prefix(it->path(), max_source_bytes_, module_source)) {
                    item.modules.insert_or_assign(std::move(module_key), std::nullopt);
                    continue;
                }
                std::size_t version = 0u;
                if (module_source.size() > max_source_bytes_) {
                    // Oversized modules never load; hashing the bounded prefix still
                    // notices a shrink or an edit so the entry retries.
                    version = std::hash<std::string>{}(module_source);
                    version ^= static_cast<std::size_t>(module_source.size()) +
                               0x9e3779b97f4a7c15ull;
                } else {
                    version = std::hash<std::string>{}(module_source);
                }
                item.modules.insert_or_assign(std::move(module_key), version);
            }
        }
        snapshot.scripts.push_back(std::move(item));
    }
    return snapshot;
}

const PackageSnapshot* PackageWatch::poll(double seconds, bool include_unchanged)
{
    if (std::isfinite(seconds) && seconds > 0)
        until_poll_ -= seconds;
    if (until_poll_ > 0)
        return nullptr;
    until_poll_ = poll_seconds;

    auto next = read_snapshot();
    if (!next) {
        observed_.reset();
        pending_ = false;
        return nullptr;
    }
    if (!observed_ || *observed_ != *next) {
        observed_ = std::move(next);
        pending_ = true;
        return nullptr;
    }
    if (!std::exchange(pending_, false) && !include_unchanged)
        return nullptr;
    return &*observed_;
}

} // namespace vise::luau
