# Versioning policy

Aster uses a **single version** for the server binary, Bazel module, and every
client package in this monorepo. There is no independent per-language
semver: a release is one `vX.Y.Z` that moves all artifacts together.

## Source of truth

| Artifact | Location |
| --- | --- |
| Canonical version | [`VERSION`](../VERSION) at the repo root (`X.Y.Z`, no `v` prefix) |
| C++ macros | `ASTER_VERSION_MAJOR` / `MINOR` / `PATCH` / `STRING` in [`aster/core/version.h`](../aster/core/version.h) |
| Bazel module | `module(version = …)` in [`MODULE.bazel`](../MODULE.bazel) |
| Python | `version` in [`clients/python/pyproject.toml`](../clients/python/pyproject.toml) |
| Rust | `version` in [`clients/rust/Cargo.toml`](../clients/rust/Cargo.toml) |
| JavaScript | `version` in [`clients/javascript/package.json`](../clients/javascript/package.json) |
| Go | the tag `clients/go/vX.Y.Z`; no file to edit |
| Java / Kotlin / Scala | passed to Maven when publishing (`-Drevision=X.Y.Z`); no file to edit |
| C++ client | `clients/cpp/aster_client.h` at the release tag; no file to edit |
| Install snippets | README, client READMEs and the client tutorial; the bump script updates them |

`scripts/bump-version.sh` keeps `VERSION`, `aster/core/version.h`, and the known
package fields above in sync. Do not edit those fields by hand unless you also
update `VERSION`.

## Tag format

- Annotated tags only: `vX.Y.Z` (leading `v`, semver, no other suffixes on
  stable releases).
- Pre-releases: `vX.Y.Z-rc.N` or `vX.Y.Z-rcN` (same string in `VERSION`
  without the leading `v`, e.g. `0.1.0-rc.1`).
- Do not retag; ship a new patch or rc instead.

## Semver (product-level)

- **MAJOR** — breaking wire protocol, on-disk format, client API, or
  embedded `aster::Db` public surface (see below).
- **MINOR** — a big release with a group of major new capabilities.
- **PATCH** — everything else that is backward compatible: fixes, performance,
  docs and tooling, and ordinary features such as a new option or client method.

In doubt, take the smaller step. (Up to 1.6.0 any feature made a minor release.)

Clients and server share the major: a `1.x` client talks to a `1.x` server.
Cross-major compatibility is not promised.

## Embedded C++ API (`aster::Db`)

[`aster/db/db.h`](../aster/db/db.h) is the **public contract** for in-process /
embedded use (options, `Open`, `Upsert` / `Delete` / `Get` / `Search`,
`Flush` / `Compact`, and the documented inspectors). Link via Bazel
`//aster:embedded_lib`. Private members and `.cc` internals are not part of
the contract.

| Concern | Rule |
| --- | --- |
| Where the version lives | `VERSION` + `ASTER_VERSION_*` macros in `aster/core/version.h` (included by `db.h`) |
| Additive API | Prefer new overloads / optional fields / defaulted options; not a breaking change, so **PATCH** or **MINOR** as above |
| Breaking API | Rename/remove symbols, change defaults that alter semantics, or tighten preconditions → **MAJOR** + note |
| How breaks are announced | Entry under the next version in [`CHANGELOG.md`](../CHANGELOG.md), and a short callout in this file when the major bumps |

MCU / Tiny embeds use `aster::embedded::Db` (`aster/embedded/db.h`); that
surface follows the same semver product version but is a separate, smaller
API (no WAL / SSTable).

## Release steps

1. Run `bazel test //aster/... //clients/cpp/...`, `./scripts/build-matrix.sh --quick` for the
   embedded profiles, and `./scripts/test-clients.sh` after `bazel build //aster/cli:aster`.
2. Decide the next version (`X.Y.Z` or pre-release).
3. Bump all package fields from the repo root:

   ```bash
   ./scripts/bump-version.sh X.Y.Z
   ```

4. Generate / refresh the changelog section for that version:

   ```bash
   ./scripts/generate-changelog.sh X.Y.Z
   ```

   Or omit the argument to draft under `## [Unreleased]` from commits since
   the latest `v*` tag.

5. Review `CHANGELOG.md`, commit the bump + changelog (message should name
   the version).
6. Create an annotated tag and push it:

   ```bash
   git tag -a "vX.Y.Z" -m "Aster vX.Y.Z"
   git push origin "vX.Y.Z"
   ```

7. The tag starts the workflows that publish the container image and the client
   libraries. With `[skip ci]` in the message of the tagged commit none starts, and
   both are [published by hand](publishing.md#by-hand).
8. Create the GitHub release for the tag.

## Scripts

| Script | Purpose |
| --- | --- |
| [`scripts/bump-version.sh`](../scripts/bump-version.sh) | Write `VERSION`, `aster/core/version.h`, and sync known package version fields |
| [`scripts/generate-changelog.sh`](../scripts/generate-changelog.sh) | Append or refresh a `CHANGELOG.md` section from `git log` |
| [`scripts/format.sh`](../scripts/format.sh) | Format C++ (clang-format) and Python (ruff); `--check` only reports |
| [`scripts/lint.sh`](../scripts/lint.sh) | The format check, ruff's lint rules, and shellcheck where installed. Also a job in CI |

The first two are idempotent: re-running with the same version refreshes the
same targets without duplicating changelog sections. Use
`./scripts/bump-version.sh --dry-run X.Y.Z` to print planned edits without
writing files.
