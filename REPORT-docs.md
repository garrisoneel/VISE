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

## Follow-up fixes

Review finding 4 (installer claims): `vise-manage` and `Install-VISE.cmd` do
not implement a `packages/<id>/**` allowlist, package install records, or
recorded-package pruning. The docs no longer claim they do; package
installation is launcher-owned for this release, and the allowlist/record/
uninstall behavior is described as a contract for a future installer.

- `docs/installer-cli.md`
  - `install` bullet: "this release's `install` and `uninstall` write nothing
    under `packages/`, and never create, move, or delete a package directory.
    Package installation is launcher-owned".
  - Package subsection: new "**This release:**" paragraph stating
    `vise-manage` and `Install-VISE.cmd` do not install, update, or remove
    package payloads and their allowlists/manifests cover only flat runtime
    paths. The former "Install" bullet is now "**Contract to add package
    installs:**" and the former "Uninstall" bullet is "**Contract for
    uninstall:**"; both describe what an installer/launcher must implement
    (per-file `packages/<id>/**` records, strict per-extension allowlist,
    `..`/absolute/drive/symlink rejection, only unchanged recorded files
    replaced or removed, never an unrecorded package, prune only when emptied
    with no unrecorded files left).
- `docs/launcher-integration.md`
  - Install-manifest bullets: the two unconditional "records..." / "prunes..."
    bullets are replaced by "**This release:**" (no package payload support;
    installers write nothing under `packages/`) and "**Contract for an
    installer or launcher that adds package support:**" (recorded per-file
    paths, strict allowlist, traversal/symlink checks, safe update/remove).
  - Safe-upgrade note: "no shipped installer writes under `packages/` in this
    release. An installer that later records package files may update only
    files it recorded."
  - Preserved-content bullet: no shipped installer writes package files this
    release; a future installer-owned file follows the record contract.

Review finding 18 (picture paths): pictures may now come from a package's
`assets/` directory as well as `scripts/`.

- `docs/ui/pictures.md` — intro now says `picture_load` decodes "from the
  `scripts/` tree or a package's `assets/` directory", and a new paragraph
  documents the accepted forms: `scripts/`-relative, absolute inside
  `scripts/`, or `<packages root>/<id>/assets/<file>`; `"@/assets/icon.png"`
  resolving under `<runner>/packages/<id>/assets/` (`$VISE_ROOT_DIR/packages/`
  on Linux); regular-file/canonical-containment/symlink rules; package-prefixed
  picture names.
- `docs/ui/kit.md` — sheet/card `image` may be a kit image name, a scripts
  picture, or a package `@/assets/...` path.

Verification: `python3 scripts/check-repo-integrity.py` (links) and
`python3 scripts/build-docs-site.py --check` re-run after these edits. No
runtime code changed.
