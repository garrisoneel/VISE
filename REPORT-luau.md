# Luau one-folder packages — report

Branch: `feature/packages-luau`. Scope: `plugins/luau` only. `core/`, game layers, and
the running game were not touched.

## Result

The Luau runtime now loads true one-folder packages beside flat scripts:

```text
packages/<id>/
  vise.mod.json
  scripts/main.luau        # exactly one loaded entry
  scripts/lib/*.luau       # modules, never separate scripts
  assets/*
```

`packages/.disabled/` is never discovered. One package occupies one `max_scripts`
slot. Flat `scripts/*.luau`, shared `scripts/lib`, storage, queue-source mode and
existing reload behaviour keep working.

## Design

### Discovery and manifest

- `plugins/luau/src/package_watch.{hpp,cpp}` discovers
  `<scripts_dir>/../packages/*/vise.mod.json` once, when
  `vise_luau_watch_directory` succeeds.
- The manifest is parsed and validated by the shared
  `core/include/vise/mod_package.hpp` contract (`vise::mod_package`): required
  `schema == "vise.mod.v1"`, `id` (folder match, `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`,
  no reserved loader/device names) and `entry` (relative `.luau` inside the
  package, no escapes or symlinks), plus optional `name`/`version`/`plugins`/
  `load_order`. The Luau adapter adds the 256-file / 32 MiB package cap. Each
  invalid active package produces one log line and is skipped.
- Packages sort by `(load_order, id)` and load after flat scripts.
- `packages/.disabled`, dot directories, symlinked package directories, and
  folders without a manifest are skipped.

**Shared-parser note:** `vise::mod_package::scan_packages` owns discovery and
manifest validation; `package_watch.cpp` only maps its `PackageEntry` values into
`PackageInfo`, applies the Luau file/byte caps, and keeps the Luau asset resolver,
reload logic and one-line error logging. The shared contract requires an explicit
`entry` (the earlier Luau-local default was dropped) and raises the manifest cap
from 32 KiB to 64 KiB; manifests that declare `plugins` are now validated too.

### Entry/module loading

- Each package contributes exactly one watched identity, `<id>/<entry>`; the chunk
  name is `@<id>/<entry>` (for example `@vise_trailer/scripts/main.luau`), so logs,
  menu owners, map-style identities and tracebacks distinguish packages.
- Other `.luau` files under the package are modules. `require("@/core")` resolves
  `<package>/scripts/lib/core.luau` through `resolve_package_module_path` (same
  traversal, reserved-name and symlink rules as shared modules). Bare
  `require("name")` still resolves shared `scripts/lib`.
- `vise.mod` is a read-only `{ id, name, version, entry }` table installed before
  the `vise` table is sealed; it is absent for flat scripts.

### Storage

- Package scripts use `scripts/.data/<id>.json` via `resolve_storage_path`. Never
  `.data/main.json`; the entry stem is irrelevant inside a package.

### Assets

- `@/assets/...` resolves inside the package for `vise.audio.play*`,
  `vise.ui.load_font`, `vise.ui.draw_image` and `vise.gameui.picture_load`.
  Resolution rejects absolute paths, `..`, NUL, drive/UNC prefixes and symlink
  components.
- The plugin passes resolved absolute paths to bridge calls. Picture names are
  prefixed with the package id, including explicit names, so two packages may both
  ship `assets/icon.png` (default key `asset_pkg/icon`, explicit `asset_pkg/my_icon`).
- Audio validation is fully plugin-side and accepts package paths now.
- **Known integration limit:** core's `picture_load` and the overlay asset root
  currently confine files to `scripts_dir`, so the core-side calls reject absolute
  package paths until core accepts package roots/absolute paths. The plugin-side
  resolution, validation and name namespacing are in place and covered by the
  offline bridge test; this is the documented core merge follow-up. The Luau
  plugin cannot widen the core asset root without editing `core/`.

### Hot reload

- `PackageWatch` polls the entry plus all `scripts/lib/**/*.luau`, hashes their
  bytes, and uses the same 250 ms two-snapshot commit and last-good rules as
  `DirectoryWatch`. Assets are never opened by the poll.
- Any package module edit reloads the entry (not only modules the entry happened
  to require). Shared `scripts/lib` modules required by a package are still
  tracked and reload their package consumer, matching flat behaviour.
- A failed candidate keeps the running VM; a restored running snapshot leaves it
  in place; a removed package entry/package unloads.
- Discovery is a startup snapshot: adding/removing a package folder needs a new
  watch session. Entry and module edits are picked up live.

### Precedence and slots

- Package wins over a flat `<id>.luau` with the same stem; the flat copy is not
  loaded and one warning names the loser.
- `active_script_count()` enforces `max_scripts` across flat scripts and package
  entries; one package is one slot, and over-limit packages are skipped with one
  warning.

## Files changed

- `plugins/luau/src/package_watch.hpp` (new): `PackageInfo` model, shared-scan
  adapters, asset resolver, package snapshot/watch.
- `plugins/luau/src/package_watch.cpp` (new): implementation.
- `plugins/luau/src/luau_config.hpp` / `.cpp`: shared `ModuleVersion(s)` aliases,
  `resolve_package_module_path`, `is_valid_package_id`, refactored module sandbox.
- `plugins/luau/src/plugin.cpp`: package discovery in `watch_directory`, package
  polling/reload, `vise.mod`, `@/` require, storage id, asset aliases, picture-name
  namespacing, flat/package precedence and slot accounting.
- `plugins/luau/include/vise_luau.h`: watch-directory package discovery note.
- `plugins/luau/CMakeLists.txt`: build the new source, add the `packages` scenario,
  expose the fixture path.
- `plugins/luau/tests/luau_ecosystem_tests.cpp`: `packages` scenario.
- `plugins/luau/tests/fixtures/packages/vise_fixture/**` (new): offline fixture
  with manifest, entry, `scripts/lib/core.luau`, icon/font/wav assets.
- `plugins/luau/README.md`: package layout, manifest, API, reload and limitations.

## Tests

Configure/build (Linux, as requested):

```sh
~/.local/bin/cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DVISE_BUILD_CORE=ON -DVISE_BUILD_HOSTS=ON \
  -DVISE_BUILD_LUAU_PLUGIN=ON -DVISE_BUILD_LUAU_TESTS=ON
~/.local/bin/cmake --build build-linux --parallel 4
ctest --test-dir build-linux --output-on-failure --no-tests=error
```

Result: `100% tests passed out of 106`, including the new
`vise.offline.luau_ecosystem_packages` scenario.

The scenario covers:

1. Manifest validation: valid fields, default entry/name/version, folder-name
   mismatch, bad schema, escaping/absolute/missing/non-`.luau` entry, non-integer
   `load_order`, id rules, `.disabled`/no-manifest skipping, one-line logs.
2. Integration: fixture entry loads once, `require("@/core")`, read-only
   `vise.mod`, storage at `.data/vise_fixture.json` (not `.data/main.json`),
   package/flat coexistence, package-wins precedence and warning, disabled package
   invisible, asset paths/name prefixes for picture/draw/font bridges, two-snapshot
   reload, unused `scripts/lib` module reload, shared-module package reload, broken
   module last-good retention and recovery.
3. `max_scripts = 1` with two packages: one slot per package, second denied with a
   warning.

Direct scenario run also verified:

```sh
./build-linux/plugins/luau/vise_luau_ecosystem_tests packages
# EXIT=0
```
