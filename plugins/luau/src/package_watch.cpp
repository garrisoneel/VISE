#include "package_watch.hpp"

#include "storage.hpp"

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
    return !ec && !std::filesystem::is_symlink(status) &&
           std::filesystem::is_directory(status);
}

bool is_plain_file(const std::filesystem::path& path) noexcept
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    return !ec && !std::filesystem::is_symlink(status) &&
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
        if (std::filesystem::is_symlink(status)) {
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

bool parse_entry(const std::filesystem::path& root, std::string_view entry,
                 std::string& normalized, std::filesystem::path& entry_path,
                 std::string& error)
{
    if (entry.empty() || entry.size() > max_entry_path_bytes) {
        error = "entry must be 1 to " + std::to_string(max_entry_path_bytes) + " bytes";
        return false;
    }
    if (entry.find('\0') != std::string_view::npos ||
        entry.find('\\') != std::string_view::npos ||
        entry.find(':') != std::string_view::npos ||
        entry.front() == '/' || is_windows_path_prefix(entry)) {
        error = "entry must be a relative path inside the package";
        return false;
    }
    std::vector<std::string_view> segments;
    if (!split_relative_segments(entry, segments)) {
        error = "entry must not contain empty, '.' or '..' segments";
        return false;
    }
    if (lowercase_extension(std::filesystem::path(utf8_path(entry))) != ".luau") {
        error = "entry must be a .luau file";
        return false;
    }
    if (!plain_contained_file(root, segments, entry_path) ||
        !contained_under(root, entry_path)) {
        error = "entry is missing, is not a regular file, or leaves the package";
        return false;
    }
    normalized.assign(entry.begin(), entry.end());
    return true;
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
    const std::filesystem::path manifest_path = package_root / "vise.mod.json";
    std::string text;
    if (!read_file_prefix(manifest_path, max_package_manifest_bytes, text)) {
        error = "vise.mod.json is missing, is a symlink, or cannot be read";
        return std::nullopt;
    }
    if (text.size() > max_package_manifest_bytes) {
        error = "vise.mod.json is over " + std::to_string(max_package_manifest_bytes) + " bytes";
        return std::nullopt;
    }

    DataValue parsed;
    if (!parse_json(text, parsed, max_package_manifest_bytes) || !parsed.is_object()) {
        error = "vise.mod.json is not a valid JSON object";
        return std::nullopt;
    }
    const auto& fields = std::get<DataObject>(parsed.value);
    const auto field = [&fields](std::string_view name) -> const DataValue* {
        const auto it = fields.find(std::string(name));
        return it == fields.end() ? nullptr : &it->second;
    };
    const auto string_field = [&field](std::string_view name, std::string& out) {
        const DataValue* value = field(name);
        if (!value || !value->is_string())
            return false;
        out = std::get<std::string>(value->value);
        return true;
    };

    std::string schema;
    if (!string_field("schema", schema)) {
        error = "schema must be a string";
        return std::nullopt;
    }
    if (schema != "vise.mod.v1") {
        error = "schema must be \"vise.mod.v1\"";
        return std::nullopt;
    }

    PackageInfo package;
    if (!string_field("id", package.id)) {
        error = "id must be a string";
        return std::nullopt;
    }
    if (!is_valid_package_id(package.id)) {
        error = "id is not a valid package name";
        return std::nullopt;
    }
    if (package.id != path_text(package_root.filename())) {
        error = "id must equal the package folder name";
        return std::nullopt;
    }

    package.name = package.id;
    if (const DataValue* value = field("name"); value) {
        if (!value->is_string()) {
            error = "name must be a string";
            return std::nullopt;
        }
        package.name = std::get<std::string>(value->value);
    }
    if (const DataValue* value = field("version"); value) {
        if (!value->is_string()) {
            error = "version must be a string";
            return std::nullopt;
        }
        package.version = std::get<std::string>(value->value);
    }
    if (const DataValue* value = field("load_order"); value) {
        if (!value->is_number()) {
            error = "load_order must be a number";
            return std::nullopt;
        }
        const double order = std::get<double>(value->value);
        if (!std::isfinite(order) || std::trunc(order) != order ||
            order < static_cast<double>(std::numeric_limits<int>::min()) ||
            order > static_cast<double>(std::numeric_limits<int>::max())) {
            error = "load_order must be an integer";
            return std::nullopt;
        }
        package.load_order = static_cast<int>(order);
    }

    std::string entry = "scripts/main.luau";
    if (const DataValue* value = field("entry"); value) {
        if (!value->is_string()) {
            error = "entry must be a string";
            return std::nullopt;
        }
        entry = std::get<std::string>(value->value);
    }
    if (!parse_entry(package_root, entry, package.entry, package.entry_path, error))
        return std::nullopt;

    if (!package_within_caps(package_root, error))
        return std::nullopt;

    std::error_code ec;
    package.root = std::filesystem::weakly_canonical(package_root, ec);
    if (ec || package.root.empty()) {
        error = "the package folder cannot be resolved";
        return std::nullopt;
    }
    package.entry_path = package.root / utf8_path(package.entry);
    return package;
}

std::vector<PackageInfo> discover_packages(
    const std::filesystem::path& packages_dir,
    const std::function<void(std::string_view)>& log)
{
    std::vector<PackageInfo> found;
    if (!is_plain_directory(packages_dir))
        return found;

    std::error_code ec;
    std::filesystem::directory_iterator it(
        packages_dir, std::filesystem::directory_options::skip_permission_denied, ec), end;
    if (ec)
        return found;

    for (; it != end; it.increment(ec)) {
        if (ec)
            return found;
        const std::filesystem::path root = it->path();
        const std::string folder = path_text(root.filename());
        if (folder.empty() || folder.front() == '.')
            continue; // .disabled, .data and editor droppings are not packages
        const auto status = it->symlink_status(ec);
        if (ec)
            continue;
        if (std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status))
            continue;

        std::error_code manifest_ec;
        const auto manifest_status =
            std::filesystem::symlink_status(root / "vise.mod.json", manifest_ec);
        if (manifest_ec || manifest_status.type() == std::filesystem::file_type::not_found)
            continue; // no manifest, no package behavior change

        std::string error;
        auto package = load_package_manifest(root, error);
        if (!package) {
            if (log)
                log("Luau package '" + folder + "' skipped: " + error);
            continue;
        }
        found.push_back(std::move(*package));
    }

    std::sort(found.begin(), found.end(), [](const PackageInfo& a, const PackageInfo& b) {
        if (a.load_order != b.load_order)
            return a.load_order < b.load_order;
        return a.id < b.id;
    });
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
        if (!split_relative_segments(relative_path, segments))
            return std::nullopt;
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
                if (std::filesystem::is_symlink(status)) {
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
