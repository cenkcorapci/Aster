# Tutorial: HTTP API

JSON API over multi-collection durable storage. To call it from a program, use a
[client library](client-libraries.md).

Search uses one HNSW index per segment. Unindexed data and searches with tags are
scanned exactly. Auth is an optional shared API key.

## Start the server

```bash
bazel run //aster/cli:aster -- serve --data-dir /tmp/aster-data --port 8080
# optional: --api-key secret   or ASTER_API_KEY=secret
```

## Endpoints

| Method | Path | Purpose |
| --- | --- | --- |
| `GET` | `/health` | Liveness (no auth) |
| `GET` | `/metrics` | Prometheus text |
| `GET` | `/v1/usage` | Upserts / searches / vector estimate |
| `GET` | `/v1/collections` | List collections with their configuration |
| `PUT` | `/v1/collections/{name}` | Create (`dimension`, `metric`) |
| `GET` | `/v1/collections/{name}` | Describe: dimension, metric and every setting |
| `PATCH` | `/v1/collections/{name}` | Change settings (1.6.0 or newer) |
| `GET` | `/v1/collections/{name}/stats` | Row estimate, segments, compaction backlog |
| `DELETE` | `/v1/collections/{name}` | Drop collection and delete its data dir |
| `POST` | `/v1/collections/{name}/docs` | Upsert many documents (1.2.0 or newer) |
| `PUT` | `/v1/collections/{name}/docs/{id}` | Upsert document |
| `GET` | `/v1/collections/{name}/docs/{id}` | Get document |
| `DELETE` | `/v1/collections/{name}/docs/{id}` | Tombstone delete |
| `POST` | `/v1/collections/{name}/search` | Top-k search |
| `POST` | `/v1/admin/drain` | Flush all collections (scale-down / preStop) |
| `POST` | `/v1/collections/{name}/flush` | Flush memtable |
| `POST` | `/v1/collections/{name}/compact` | Full compact |

Header when `--api-key` is set: `X-Api-Key: secret` or `Authorization: Bearer secret`.

Default bind is `127.0.0.1` (not public). Request bodies are capped (16 MiB);
dimension ≤ 8192; `top_k` ≤ 1000. Document ids have at most 512 bytes and
cannot contain `/` or `\`.

## Collection options

`PUT /v1/collections/{name}` needs `dimension`. Everything else is optional:

| Field | Default | Meaning |
| --- | --- | --- |
| `metric` | `cosine` | `cosine`, `l2` or `dot` |
| `hnsw_m` | 16 | Links per graph node, 2 to 1024 |
| `hnsw_ef_construction` | 128 | Build quality, 1 to 10,000 |
| `hnsw_ef_search` | 64 | Used when a search has no `ef_search`, 1 to 100,000 |
| `max_vectors` | 0 | Most documents |
| `memory_budget_bytes` | 0 | Most memory for writes that are not on disk yet |
| `max_qps` | 0 | Most searches per second |
| `storage_quota_bytes` | 0 | Largest size of the vectors: count × dimension × 4 bytes |

A limit of 0 means unlimited. Requests over a limit get 429.

If the collection exists, the request returns `"status":"exists"` and changes nothing.

### Change a collection

`PATCH /v1/collections/{name}` changes `hnsw_ef_search` and the four limits while the
collection is in use. Fields left out keep their value. The change is stored, and the
answer is the new configuration, as from `GET`:

```bash
curl -s "${KEY[@]}" -X PATCH "$BASE/v1/collections/products" \
  -H 'Content-Type: application/json' -d '{"max_vectors":2000000,"hnsw_ef_search":128}'
# {"name":"products","dimension":3,"metric":"cosine","storage_mode":"hot","hnsw_m":16,
#  "hnsw_ef_construction":128,"hnsw_ef_search":128,…,"max_vectors":2000000,
#  "memory_budget_bytes":0,"max_qps":0,"storage_quota_bytes":0,"isolation":"shared"}
```

The dimension, metric and graph are fixed: to change them, create a new collection.

## Example

```bash
BASE=http://127.0.0.1:8080
KEY=()  # or (-H "X-Api-Key: secret")

curl -s "${KEY[@]}" -X PUT "$BASE/v1/collections/products" \
  -H 'Content-Type: application/json' \
  -d '{"dimension":3,"metric":"cosine"}'

curl -s "${KEY[@]}" -X PUT "$BASE/v1/collections/products/docs/sku-1" \
  -H 'Content-Type: application/json' \
  -d '{"vector":[0.1,0.2,0.3],"tags":["sale"],"timestamp":1}'

curl -s "${KEY[@]}" -X POST "$BASE/v1/collections/products/search" \
  -H 'Content-Type: application/json' \
  -d '{"vector":[0.1,0.2,0.3],"top_k":5,"tags":["sale"]}'

curl -s "${KEY[@]}" "$BASE/v1/usage"
```

## Batch writes

One request can carry up to 10,000 documents within the 16 MiB body limit:

```bash
curl -s "${KEY[@]}" -X POST "$BASE/v1/collections/products/docs" \
  -H 'Content-Type: application/json' \
  -d '{"docs":[
        {"id":"sku-1","vector":[0.1,0.2,0.3],"tags":["sale"]},
        {"id":"sku-2","vector":[0.3,0.1,0.2],"metadata":"blue"}]}'
# {"status":"ok","upserted":2}
```

An invalid document, or an id that occurs twice, rejects the whole request with 400
and writes nothing. For loading data this is much faster than single writes.

## Segments and idle merges

Data is searched in segments, each with its own index. When writes pause for five
seconds, the server merges leftover segments in the background, which makes
searches faster. `GET /v1/collections/{name}/stats` shows `segment_count` and
`idle_merge_pending`. Change or disable the pause with `idle_compaction_ms` in the
[server configuration](../server-config.md).

## Connections

The server speaks HTTP/1.1 and keeps connections open, so reuse them: a new
connection per request can cost more than the search. Idle connections close after
60 seconds. Up to 256 connections are served at the same time, and further ones
wait. Send a `Content-Length`; chunked request bodies get 411.

There is no TLS. Put a proxy in front of the server outside a trusted network.

## On-disk layout

```
data_dir/
  CATALOG                 # collections and their settings
  products/
    MANIFEST
    WAL
    seg_000001.ast
  …
```

Related: [database management](database-management.md),
[client libraries](client-libraries.md).
