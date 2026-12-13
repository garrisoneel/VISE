# Core package support — report

Branch: `feature/packages-core`

Scope: the core half of the one-folder `packages/<id>/` paradigm. The Luau
plugin, game layer, and any game run were left alone.

## Files changed

- `core/include/vise/mod_package.hpp` (new)
  Header-only `vise.mod.v1` manifest parser/validator, package discovery, and
  package plugin ordering. Shared with the Luau agent; no linking required.
- `core/include/vise/offline_module.hpp`
  Accepts additional dependency-search directories. Windows registers them with
  `AddDllDirectory`; POSIX retries a failed `dlopen` after preloading only the
  dependency filenames named in the loader error, because glibc does not re-read
  `LD_LIBRARY_PATH` after startup.
- `core/include/vise/offline_plugin_manager.hpp`
  New `load_plugin(path, dependency_dirs)`, excluded-filename support on
  `load_directory`, and `load_package_plugins(scan, runner_root)`.
- `core/src/offline_plugin_manager.cpp`
  Flat-directory exclusions, package plugin loading, and the shared
  bridge-name rule.
- `core/src/core_dll.cpp`
  Discovers packages, logs one line per invalid/symlinked package, excludes a
  flat native file when an active package declares the same filename, then loads
  package plugins after the flat scan.
- `adapters/linux_preload/linux_core_preload.cpp`
  Same startup wiring for `libvise_core.so` (`packages/` under
  `VISE_ROOT_DIR`).
- `core/tests/CMakeLists.txt`, `core/tests/mod_package_tests.cpp`,
  `core/tests/mod_package_fixture_plugin.cpp` (new)
  Manifest, discovery, ordering, exclusion, and bridge tests plus a minimal
  ABI-compatible `.asi` fixture.
- `CHANGELOG.md` — unreleased entry.

## Manifest contract

Parsed and validated by `vise::mod_package`:

- Required: `schema` (`vise.mod.v1`), `id`, `entry`.
- Optional: `name` (defaults to `id`), `version`, `plugins`, `load_order`
  (integer, `-1000000..1000000`, default `0`).
- Unknown fields are ignored for forward compatibility. Duplicate JSON keys are
  rejected.
- `id`: `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`, exact match with the folder name,
  not `lib`/`examples`/`.data`/`.disabled`, not a Windows reserved device name
  (including a dotted form such as `con.txt`).
- `entry`: relative, `/` separators only, no drive letter, no empty/`.`/`..`
  component, `.luau` suffix. Discovery additionally requires a regular,
  non-symlink file whose resolved path stays inside the package.
- `plugins`: array of relative `.asi`/`.so` paths, same escape rules, no
  duplicates, no reserved bridge basename (`vise-menu`, `vise-luau`,
  `vise-vfs`, `vise-mnk` with `.asi`, or `lib*.so`). Only listed files load;
  discovery verifies each exists as a regular non-symlink file inside the
  package.

Limits: 64 KiB manifest, 64-byte id, 512-byte relative path, JSON depth 16,
4096 JSON values.

## Discovery

`scan_packages(packages_root)` reads immediate `packages/*/vise.mod.json` and
immediate `packages/.disabled/*/` package directories:

- Symlink/reparse-point directories are skipped and reported in
  `skipped_links`; a symlinked `vise.mod.json` or entry is invalid.
- A directory without `vise.mod.json` is not a package and is silent.
- Invalid packages go to `invalid` with a single `error` string; startup logs
  exactly one line per entry.
- Valid active packages are sorted by `(load_order, id, path)`. Valid disabled
  packages never load and are exposed separately.
- If `packages/<id>/` and `packages/.disabled/<id>/` are both valid, the active
  package wins and the `.disabled` copy is logged as shadowed.

## Native load order and precedence

1. Flat `plugins/*.asi` (or `*.so`) load exactly as before.
2. A flat file whose filename matches a native file declared by an active
   package is skipped before loading; the skip and package id are logged.
   Package wins. Filename comparison is case-insensitive on Windows.
3. Declared package plugins load after the flat scan, globally sorted by
   `(load_order, package id, package-relative path)`.
4. Each package plugin is loaded with the runner root and the package's plugin
   directory as dependency-search roots. Nested bridge basenames are rejected
   at manifest validation and defensively again by the manager.
5. Disabled packages contribute no native files.

## Tests run

```
PATH=$HOME/.local/bin:$PATH cmake -S . -B build-linux -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DVISE_BUILD_CORE=ON -DVISE_BUILD_HOSTS=ON \
  -DVISE_BUILD_LUAU_PLUGIN=ON -DVISE_BUILD_LUAU_TESTS=ON
PATH=$HOME/.local/bin:$PATH cmake --build build-linux --parallel 4
ctest --test-dir build-linux --output-on-failure --no-tests=error
```

Result: build clean; `100% tests passed out of 106`. The new
`vise.core.mod_package` test covers:

- valid manifest fields, defaults, unknown-field tolerance;
- malformed JSON, duplicate keys, missing/wrong schema, missing fields, wrong
  field types;
- id rules (character set, length 64/65, reserved names, device names, folder
  mismatch);
- entry/path escapes, separators, extensions, drive letters;
- plugin list parsing, duplicates, bridge basenames;
- discovery of active, `.disabled`, invalid, symlinked, and stale-disabled
  packages;
- entry symlink escape through a symlinked parent directory;
- `(load_order, id, path)` ordering and declared-filename extraction;
- real `.asi` fixture loading: flat exclusion, package load after flat, final
  loaded-name order, and bridge rejection by the manager.

## Interface decisions

- **Discovery is header-only** (`vise::mod_package::scan_packages`) so the Luau
  plugin can reuse exactly the same manifest rules without linking core.
- **`entry` is required.** The working spec lists `schema`, `id`, `entry` as
  required; the older redraft mentioned a default. If a default is wanted
  later, it can be added in one place without changing callers.
- **Native paths may live anywhere inside the package**, not only under
  `plugins/`; the manifest is the record. The `.asi`/`.so` suffix is required.
- **Package precedence is by filename**, because that is the flat loader's
  identity. A package id cannot rename a flat plugin; declare the exact
  filename to replace it.
- **Disabled packages are validated and reported but never loaded.** This makes
  broken disabled packages visible without changing startup behavior.
- **No new `vise.ini` key.** `packages/` is fixed under the runner root, matching
  the launcher contract; a missing directory is a no-op.
- **Dependency search is additive.** Windows uses `AddDllDirectory` for the
  load. POSIX preloads a dependency only after a normal `dlopen` failure names
  it, so ordinary flat and package loads keep the current `dlopen` behavior.

## Limits / notes

- `core_dll.cpp` is Windows-only and was not compiled on this Linux host; the
  Linux preload startup path compiles and is covered by the existing boot
  test, and the shared manager/header code is compiled and tested.
- POSIX dependency-directory searching is deliberately narrower than Windows:
  it resolves missing `NEEDED` names from the supplied directories on failure
  instead of permanently extending the process search path.
- No game layer or `plugins/luau` files were touched; no game was run.

## Follow-up: package picture assets

The Luau plugin resolves `@/assets/...` to an absolute
`<runner>/packages/<id>/assets/...` path, but core picture validation and the
DX12 overlay only allowed `scripts_dir`. That gap is closed:

- `GameUiRuntime` gained `packages_dir`, initialized by `init_game_ui` from
  `core_dll` with the runner `packages/` directory.
- `valid_picture_path` keeps the existing flat `scripts_dir` behavior
  (relative and scripts-absolute paths) and then tries
  `resolve_contained_package_asset_path` for the package root. Only
  `<packages root>/<id>/assets/<file>` is allowed; the canonical target must
  stay under the packages root, pass an `assets` component directly below a
  package directory, and be a regular file. Symlinks that escape are rejected
  by canonical containment, matching the flat check.
- `Dx12ImGuiOverlay` now stores an asset root list. `set_asset_root` remains a
  one-root convenience; `set_asset_roots({scripts_dir, packages_dir})` is used
  by `core_dll` before binding the Luau UI bridge. Both `draw_image_texture`
  and custom font loading resolve through `resolve_overlay_asset_path`, which
  tries the flat root first and then each package root's `<id>/assets` rule.
- `overlay_asset_validation.hpp` owns the shared package asset resolver, so the
  game-UI path check and the overlay use identical containment semantics.

Tests: `vise.core.mod_package` now exercises the package asset resolver with a
temp `packages/` tree (absolute and relative asset paths, non-`assets` files,
`..` traversal, outside-root paths, missing files, and an escaping symlink) plus
the overlay root list. `vise.offline.game_ui` (the fake game-UI suite) checks
that an absolute package asset passes `picture_load` validation, a package
script file and an outside file are rejected, and an absolute flat path inside
`scripts_dir` still behaves as before.

Verification after this follow-up: `cmake --build build-linux --parallel 4`
clean, `ctest --test-dir build-linux --output-on-failure --no-tests=error`
reports `100% tests passed out of 106`. `core_dll.cpp` and the DX12 overlay
remain Windows-only and were not compiled on this Linux host; their shared
resolver logic is compiled and covered by the tests above.
