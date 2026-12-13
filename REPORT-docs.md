# Packages docs & bundle capability — report

Branch: `feature/packages-docs`. Docs and bundle-manifest text only. No runtime
code, plugins, `scripts/vise-manage.py`, trailer repo, or game layer was
changed.

## Exact capability field

`vise-bundle.json` gains one optional top-level field:

```json
"features": ["packages"]
```

- Present only when the runtime supports one-folder `packages/<id>/` discovery
  and loading.
- Consumers that do not read `features` keep working: the field is additive,
  and the manifest schema string (`vise.bundle_manifest.v1`) is unchanged.
- Detection rule: package-aware deploy only if the installed manifest's
  `features` array contains `"packages"`; otherwise deploy the flat layout
  (`scripts/<id>.luau`, `scripts/lib/<id>/**`, `scripts/<id>/assets/**`,
  `plugins/<id>__<name>.asi`). Do not infer package support from `version` or
  `abi`.

## Files changed

- `docs/launcher-integration.md`
  - Manifest example and field table: `features` (`string[]`), with
    `"packages"` as the package capability.
  - New "Package Capability Detection & Flat Deploy Fallback" subsection.
  - Runner layout: `packages/<id>/` tree and `packages/.disabled/<id>/`.
  - New "Package Root (`packages/<id>/`)" subsection: full manifest table,
    entry/module rules, `require("@/")`, storage `.data/<id>.json`,
    `vise.mod`, `(load_order, id, path)` native order after flat plugins,
    disabled/shadowed behavior, slot and reload rules, coexistence. States
    explicitly that `packages/` is the user mod root, not an installer-managed
    runtime path, and that the runtime only reads it.
  - New "Launcher Trust Note: Packages Can Contain Native Code": declared
    `plugins` are native code, no signature/per-plugin prompt today, launcher
    opt-in, bridge/`xinput1_4.dll` rules.
  - Safe Upgrade Rules: `packages/` and `packages/.disabled/` added to
    unconditionally preserved user content; no upgrade creates, moves, or
    deletes a package directory.
  - Toggle rules: whole-directory rename for packages.
  - Install Manifest & Backup Guarantees: per-file `packages/<id>/**` paths in
    `{path, sha256}` records, `packages/<id>/**` install allowlist with
    traversal/symlink rejection, `/uninstall` must not remove user packages or
    unrecorded package files.
  - §4 load-order bullet: flat `plugins/*.asi` first, then package natives by
    `(load_order, package id, path)`; package wins over a same-named flat file.
  - §5 Linux: `VISE_ROOT_DIR/packages/`, new "Linux Package Root" note
    (`<scripts_dir>/../packages/`, no packages outside the root, directory
    toggle, runtime writes nothing).
- `docs/modding-guide.md`
  - New "One-Folder Packages (`packages/<id>/`)" section after Sandbox Limits:
    layout, manifest fields, entry + module rules, `@/` requires, `vise.mod`,
    storage id, `@/assets` resolution and picture-name prefixing, reload,
    caps, `.disabled`, plugin trust.
- `docs/installer-cli.md`
  - `install`: `packages/` and `packages/.disabled/` are user mod content and
    are never created/moved/deleted by an install that did not own them.
  - New "Packages (`packages/<id>/`) and the Capability Flag" subsection:
    preserve/install/uninstall/disable rules, per-file manifest paths, strict
    `packages/<id>/**` allowlist, and the `features: ["packages"]` detection
    with flat fallback.
  - `uninstall`: explicitly excludes user packages under `packages/`.
- `scripts/package-runner-bundle.ps1`
  - `$features = @('packages')`, serialized as `$featuresJson`, emitted as
    `"features": ["packages"]` between `abi` and `entry_proxy`.
- `scripts/package-linux-bundle.sh`
  - Same `"features": ["packages"]` line in the Linux bundle manifest so both
    release bundles advertise the capability identically.
- `REPORT-docs.md` (this file).

## Verification

- `python3 scripts/check-repo-integrity.py` — `Repo integrity: OK (10/10 checks
  passed)`, including 615 internal docs links across 96 files.
- `python3 scripts/build-docs-site.py --check` — site data/assets up to date.
- Emulated the PowerShell manifest block with the real surrounding string
  construction: the output parses as JSON and yields `features = ["packages"]`.
- Parsed the Linux heredoc manifest with `BUNDLED_PLUGINS_JSON=[]` and
  `bash -n scripts/package-linux-bundle.sh` — valid JSON, shell syntax OK.
- Parsed every ` ```json ` block in the three edited docs — all valid JSON.

Build is not required for these changes and was not run.
