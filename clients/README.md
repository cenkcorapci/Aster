# Aster client libraries

One client per language, all over the HTTP JSON API of `aster serve` and without
third-party dependencies. Examples:
[client tutorial](../docs/tutorials/client-libraries.md).

| Directory | Package | Registry |
| --- | --- | --- |
| `python/` | `aster-client` | PyPI |
| `rust/` | `aster-client` | crates.io |
| `javascript/` | `@asterdb/client` | npm |
| `java/` | `dev.asterdb:aster-client` | Maven Central |
| `kotlin/` | `dev.asterdb:aster-client-kotlin` | Maven Central |
| `scala/` | `dev.asterdb:aster-client-{scala,cats,zio}_{2.13,3}` | Maven Central |
| `go/` | `github.com/cenkcorapci/Aster/clients/go` | Git tag `clients/go/vX.Y.Z` |
| `cpp/` | `aster_client.h` | none; one header, or CMake or Bazel |

All share the version of the server. How they are released is in
[publishing](../docs/publishing.md).

## Integration tests

The integration suite starts standalone servers and a three-node cluster with two data
centers. It checks API-key handling, node discovery, scoped consistency and resizing.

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

## Thrift compatibility

[`aster/rpc/aster.thrift`](../aster/rpc/aster.thrift) defines the binary protocol.
It is frozen by the following policy, per
[versioning](../docs/versioning.md):

- Keep existing field IDs stable forever; never reuse them.
- Prefer additive changes: add new OPTIONAL fields and enum values.
- If a change alters semantics/types of an existing field, treat it as
  breaking and bump product `MAJOR` (clients must refresh).
- There is no runtime IDL negotiation yet; compile-time compatibility is
  enforced by `ASTER_IDL_MAJOR` in the IDL (must match product MAJOR).
