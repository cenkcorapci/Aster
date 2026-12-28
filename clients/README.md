# Aster client libraries

One client per language, all over the HTTP JSON API of `aster serve`. Examples:
[client tutorial](../docs/tutorials/client-libraries.md).

| Directory | Package | Registry |
| --- | --- | --- |
| `python/` | `aster-client` | PyPI |
| `rust/` | `aster-client` | crates.io |
| `javascript/` | `@aster-db/client` | npm |
| `java/` | `io.github.cenkcorapci:aster-client` | Maven Central |
| `scala/` | `io.github.cenkcorapci:aster-client-scala_2.13` | Maven Central |
| `go/` | `github.com/cenkcorapci/Aster/clients/go` | Git tag `clients/go/vX.Y.Z` |
| `cpp/` | `//clients/cpp:aster_client` | none; build with Bazel |

All share the version of the server. A `vX.Y.Z` tag publishes them; see
[publishing](../docs/publishing.md).

## Test

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh               # all but C++, against a real server
./scripts/test-clients.sh rust go       # some of them
bazel test //clients/cpp:aster_client_test
```

## Thrift stubs

`bazel build //clients:thrift_stubs` generates stubs for the binary protocol of
`aster serve-rpc` (needs `thrift` 0.24: `brew install thrift` or
`./scripts/ci-install-thrift.sh`). The clients above do not use them.

## Wire compatibility contract (M5-T01)

All client languages in this repo are generated from the same Thrift IDL:
`aster/rpc/aster.thrift`.

Per `docs/versioning.md`, the wire protocol is frozen by the following policy:

- Keep existing field IDs stable forever; never reuse them.
- Prefer additive changes: add new OPTIONAL fields and enum values.
- If a change alters semantics/types of an existing field, treat it as
  breaking and bump product `MAJOR` (clients must refresh).
- There is no runtime IDL negotiation yet; compile-time compatibility is
  enforced by `ASTER_IDL_MAJOR` in the IDL (must match product MAJOR).
