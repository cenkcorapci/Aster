# Thrift conformance corpus

YAML cases for the Thrift protocol of `aster serve-rpc`. They live in `corpus/`
and map directly to the operations in
[`aster/rpc/aster.thrift`](../../aster/rpc/aster.thrift). The client libraries use
HTTP and have their own integration tests, see [clients](../README.md).

## Run

```bash
bazel test //clients/conformance:yaml_corpus_test
```

## Fixture

The Bazel test:

1. Starts a Thrift server on a free port (`//aster/rpc:thrift_server`)
2. Speaks framed binary Thrift through the generated `AsterClient`
3. Runs every `corpus/*.yaml` file

## Corpus schema

Top-level keys: `name`, optional `description`, and `steps` (sequence).

Each step has `op` plus op-specific fields. Supported ops:

| `op` | Fields |
| --- | --- |
| `createCollection` | `name` |
| `configureCollection` | `name`, `dimension`, `metric` (`L2`/`DOT`/`COSINE`) |
| `dropCollection` | `name` |
| `updateCollection` | `name`, `virtualNodes`, optional `expect` / `expect_error` |
| `describeCollection` | `name`, optional `expect` / `expect_error` |
| `upsert` | `collection`, `id`, `vector`, optional `tags`, `consistency`, `timestampMicros` |
| `get` | `collection`, `id`, optional `consistency`, `expect` / `expect_error` |
| `remove` | `collection`, `id`, optional `consistency` |
| `search` | `collection`, `vector`, optional `topK`, `efSearch`, `tags`, `consistency`, `expect` |

The consistency values include `ONE`, `QUORUM`, `ALL`, `LOCAL_ONE`,
`LOCAL_QUORUM` and `EACH_QUORUM`.

Expectations:

- `expect_error: true` — step must throw `AsterError`
- `expect.id` / `expect.tags` — for `get`
- `expect.first_id` / `expect.min_score` — for `search`
- `expect.virtualNodes` / `expect.resizingTo` — for `updateCollection` and
  `describeCollection`. The fixture pauses resize workers so the corpus can check the pending
  layout deterministically.
