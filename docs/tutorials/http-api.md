# Tutorial: HTTP API

JSON API over multi-collection durable storage. To call it from a program, use a
[client library](client-libraries.md).

Search uses one index per segment. Unindexed data and searches with tags are scanned
exactly. Auth is an optional shared API key.

## Start the server

```bash
bazel run //aster/cli:aster -- serve --data-dir /tmp/aster-data --port 8080
# optional: --api-key secret   or ASTER_API_KEY=secret
```

## Endpoints

| Method | Path | Purpose |
| --- | --- | --- |
| `GET` | `/health` | Liveness (no auth) |
| `GET` | `/ready` | 200 if requests can be served, otherwise 503 (no auth, 1.8.0 or newer) |
| `GET` | `/metrics` | Prometheus text |
| `GET` | `/v1/usage` | Upserts / searches / vector estimate |
| `GET` | `/v1/cluster` | The nodes of a [cluster](../cluster.md) and their state (1.8.0 or newer) |
| `GET` | `/v1/collections` | List collections with their configuration |
| `PUT` | `/v1/collections/{name}` | Create, see [collection options](#collection-options) |
| `GET` | `/v1/collections/{name}` | Describe: dimension, metric and every setting |
| `PATCH` | `/v1/collections/{name}` | Change settings (1.6.0 or newer) |
| `GET` | `/v1/collections/{name}/stats` | Row estimate, segments, compaction backlog |
| `DELETE` | `/v1/collections/{name}` | Drop collection and delete its data dir |
| `POST` | `/v1/collections/{name}/docs` | Upsert many documents (1.2.0 or newer) |
| `PUT` | `/v1/collections/{name}/docs/{id}` | Upsert document |
| `GET` | `/v1/collections/{name}/docs/{id}` | Get document |
| `DELETE` | `/v1/collections/{name}/docs/{id}` | Tombstone delete |
| `POST` | `/v1/collections/{name}/search` | Top-k search, see [searching](#searching) |
| `GET` | `/v1/queries` | Searches that are running, see [below](#see-and-stop-searches) (1.9.0 or newer) |
| `DELETE` | `/v1/queries/{id}`, `/v1/queries?client=NAME` | Stop one, or all of a client |
| `POST` | `/v1/admin/drain` | Flush all collections (scale-down / preStop) |
| `POST` | `/v1/collections/{name}/flush` | Flush memtable |
| `POST` | `/v1/collections/{name}/compact` | Full compact |

Header when `--api-key` is set: `X-Api-Key: secret` or `Authorization: Bearer secret`.

Default bind is `127.0.0.1` (not public). Request bodies are capped (16 MiB);
dimension ≤ 8192; `top_k` ≤ 1000. Document ids have at most 512 bytes and
cannot contain `/` or `\`. Vector values must be finite, and a vector's squared length must
fit a 32-bit float; `float16` ends at ±65,504.

## Collection options

`PUT /v1/collections/{name}` needs `dimension`, `vectors` for documents with
[several vectors](#several-vectors-per-document), or only `columns`. Everything else is optional:

| Field | Default | Meaning |
| --- | --- | --- |
| `metric` | `cosine` | How vectors are compared, see [metrics](#metrics) |
| `index` | `hnsw` | How they are searched, see [indexes](#indexes) |
| `encoding` | `float32` | How they are stored, see [encodings](#encodings) |
| `hnsw_m` | 16 | Links per graph node, 2 to 1024 |
| `hnsw_ef_construction` | 128 | Build quality, 1 to 10,000 |
| `hnsw_ef_search` | 64 | Used when a search has no `ef_search`, 1 to 100,000 |
| `ivf_lists` | √vectors | Lists per segment of an `ivf` index, 1 to 65,536 |
| `ivf_probes` | a tenth, at least 8 | Lists read when a search has no `probes` |
| `columns` | none | Typed values of documents, to search, refine and show: [columns](../columns.md) |
| `ttl_seconds` | 0 | Documents [vanish](../columns.md#expiry) after this time; 0: never |
| `max_vectors` | 0 | Most documents |
| `memory_budget_bytes` | 0 | Most memory for writes that are not on disk yet |
| `max_qps` | 0 | Most searches per second |
| `storage_quota_bytes` | 0 | Largest size of the vectors (count × dimension × 4 bytes) and the stored columns |
| `replication_factor` | the server's, normally 3 | In a cluster: how many nodes have a copy |
| `datacenters` | automatic | In a cluster: an object of copy counts by data center |
| `write_consistency` | `quorum` | In a cluster: copies a write waits for, using a [consistency level](../cluster.md#settings-of-a-collection) |
| `read_consistency` | `quorum` | In a cluster: copies a read or a search asks |
| `virtual_nodes` | 1 | Parts, 1 to 64, that each find [their own nodes](../cluster.md#virtual-nodes); changed with `PATCH` |

A limit of 0 means unlimited. Requests over a limit get 429.

If the collection exists, the request returns `"status":"exists"` and changes nothing.

`index`, `encoding`, `vectors`, the `ivf_` fields and the metrics after `dot` need
1.7.0 or newer; `columns`, `ttl_seconds` and `virtual_nodes` need 1.9.0. The settings for replication
need a [cluster](../cluster.md). A single server refuses `replication_factor` above 1
and nonempty `datacenters`, and accepts request consistency levels without effect.

### Metrics

| Metric | Score (higher is nearer) | Use for |
| --- | --- | --- |
| `cosine` | Cosine of the angle, -1 to 1 | Text and image embeddings |
| `dot` | Dot product | Embeddings trained for it |
| `l2` | Minus the squared Euclidean distance | Positions, some image features |
| `l1` | Minus the sum of absolute differences | Histograms, features with outliers |
| `hamming` | Minus the number of differing bits | Binary embeddings, perceptual hashes |
| `jaccard` | Shared bits ÷ bits set in either, 0 to 1 | Sets, fingerprints |

`hamming` and `jaccard` compare bit vectors: every value must be 0 or 1. They are sent
as numbers and stored as bits, 32 times smaller than `float32`.

### Indexes

| Index | Speed | Memory and disk | Choose it when |
| --- | --- | --- | --- |
| `hnsw` | Fastest | About 8 × `hnsw_m` bytes per vector | In most cases |
| `ivf` | Slower, grows with the data | 4 bytes per vector | Memory is short, or data is loaded often and searched little |
| `flat` | Reads every vector | None | Results must be exact, or there are few vectors |

How they work is in the [indexing reference](../indexing.md).

### Encodings

| Encoding | Size per value | Precision |
| --- | --- | --- |
| `float32` | 4 bytes | Exact |
| `float16` | 2 bytes | Practically exact |
| `int10` | 1.25 bytes | Between the two; 1.10.0 or newer |
| `int8` | 1 byte | Small loss |
| `binary` | 1 bit | Large loss: ask for more hits than you need |

`GET` on a document returns the stored values, so with a smaller encoding they differ
slightly from what was sent. Details: [vector encoding](../vector-encoding.md).

### Change a collection

`PATCH /v1/collections/{name}` changes `hnsw_ef_search`, `ivf_probes`, `ttl_seconds`, the four
limits and `virtual_nodes` (1 to 64) while the collection is in use. Fields left out keep their value.
The change is stored, and the answer is the new configuration, as from `GET`. A `virtual_nodes`
change goes on in the background: `GET` shows `"resizing_to"` until it is done, and a second one
while it runs gets 409 (except back to the number it started from, which cancels it). `BASE` and `KEY` are set as in the [example](#example):

```bash
curl -s "${KEY[@]}" -X PATCH "$BASE/v1/collections/products" \
  -H 'Content-Type: application/json' -d '{"max_vectors":2000000,"hnsw_ef_search":128}'
# {"name":"products","dimension":3,"metric":"cosine","storage_mode":"hot","hnsw_m":16,
#  "hnsw_ef_construction":128,"hnsw_ef_search":128,…,"max_vectors":2000000,
#  "memory_budget_bytes":0,"max_qps":0,"storage_quota_bytes":0,"isolation":"shared"}
```

In a cluster, `PATCH` also accepts `replication_factor`, `datacenters`,
`write_consistency` and `read_consistency`. A placement change makes or removes
copies in the background. Send an empty `datacenters` object to return to
automatic placement. Vectors, metric, encoding, index and columns are fixed
when a collection is created.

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

## Searching

`POST /v1/collections/{name}/search` needs one of these three:

| Field | Searches near |
| --- | --- |
| `vector` | This vector |
| `vectors` | These [named vectors](#several-vectors-per-document), together |
| `like` | The stored document with this id, which is not among the hits (404 if missing) |

Everything else is optional:

| Field | Default | Meaning |
| --- | --- | --- |
| `top_k` | 10 | Hits to return, 1 to 1000 |
| `offset` | 0 | Best hits to skip, for the next page, up to 10,000 |
| `min_score` | none | Leaves out hits that score lower |
| `tags` | none | Only documents with all of these tags |
| `fast_tags` | `false` | `true`: with `tags`, may use an `hnsw` index, see below |
| `ef_search` | collection's | Search effort of an `hnsw` index, up to 100,000 |
| `probes` | collection's | Search effort of an `ivf` index: lists to read |

`like`, `offset`, `min_score` and `probes` need 1.7.0 or newer.

```bash
# More like this, second page
curl -s "${KEY[@]}" -X POST "$BASE/v1/collections/products/search" \
  -H 'Content-Type: application/json' \
  -d '{"like":"sku-1","top_k":5,"offset":5,"min_score":0.7}'
```

A search with `tags` compares every document that has them. That is exact, and slow when it is
most of a large collection. `"fast_tags":true` (1.10.0 or newer) uses the index where that is
faster. Hits still have all the tags, but like in a search without tags one of the nearest may be
missing ([how it decides](../indexing.md#7-filtered-search)).

Pages can shift when documents are written in between, and `offset` costs as much as
asking for that many more hits.

## Several vectors per document

A document can have several vectors, for example of its title and its picture
(1.7.0 or newer). Name them when creating the collection. Each has its own
`dimension` and may have its own `metric`, `index`, `encoding` and `hnsw_` or `ivf_`
settings; those last two default to the collection's.

```bash
curl -s "${KEY[@]}" -X PUT "$BASE/v1/collections/shop" \
  -H 'Content-Type: application/json' \
  -d '{"vectors":{
        "title":{"dimension":3},
        "image":{"dimension":2,"metric":"l2","index":"ivf","encoding":"int8"}}}'

curl -s "${KEY[@]}" -X PUT "$BASE/v1/collections/shop/docs/sku-1" \
  -H 'Content-Type: application/json' \
  -d '{"vectors":{"title":[0.1,0.2,0.3],"image":[0.4,0.5]},"tags":["sale"]}'
```

A document needs at least one of the vectors. Writing it again replaces all of them.
Names have up to 64 letters, digits, `_` and `-`. A collection can have 16 vectors with
16,384 dimensions in total.

Search one of them, or several together:

```bash
curl -s "${KEY[@]}" -X POST "$BASE/v1/collections/shop/search" \
  -H 'Content-Type: application/json' \
  -d '{"vectors":{"title":[0.1,0.2,0.3],"image":[0.4,0.4]},
       "weights":{"title":2},"fusion":"rank"}'
# {"hits":[{"id":"sku-1","score":0.04918033,"scores":{"image":-0.009999999,"title":1}}]}
```

| Field | Default | Meaning |
| --- | --- | --- |
| `weights` | 1 each | How much each vector counts |
| `fusion` | `rank` | `rank`: by the position a document has in each vector, the sum of weight ÷ (60 + rank). `score`: by the weighted mean of its scores, each mapped to 0–1 |
| `fields` | all | With `like`: the names of the vectors to compare |

- `scores` has the score in each searched vector that the document has.
- `rank` suits most cases, as vectors with different metrics have scores on different
  scales. `score` keeps how much better one document is than the next.
- Every candidate is compared in every searched vector, whichever of them found it. A
  document without one of the vectors gets nothing for it.
- With several vectors `min_score` applies to the combined score.

Words and sparse vectors can take part as well: see below. There is no request with several
independent searches: send those in parallel.

## Columns, full-text and sparse search

Documents can carry typed values, `"columns": {"title": "Desk lamp", "price": 19}`. Searches find
words in them (`match`), filter, sort, group and sum up by them (`refine`), and return them
(`columns`). All of it, with examples: [columns](../columns.md).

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

What a search sees meanwhile, which of two conflicting writes wins, and what survives a
crash: [consistency guarantees](../consistency.md).

## Segments and idle merges

Data is searched in segments, each with its own index. When writes pause for five
seconds, the server indexes the newest rows, if there are 2,048 or more, and merges leftover
segments in the background. Both make searches faster, so measure speed after that. To index
right after loading, call `flush`. `GET /v1/collections/{name}/stats` shows `segment_count` and
`idle_merge_pending`, and `column_bytes` how much [columns](../columns.md) take on disk. Change or disable the pause with `idle_compaction_ms` in the
[server configuration](../server-config.md).

## Consistency in a cluster

In a [cluster](../cluster.md), requests for documents and searches wait for as many copies as
the collection is set to. Add `?consistency=one`, `quorum` or `all` to decide otherwise for
one request:

```bash
curl -s "${KEY[@]}" "$BASE/v1/collections/products/docs/sku-1?consistency=all"
```

If not enough copies answer, the request fails with 503. A write can still take effect then;
sending it again is safe.

## See and stop searches

`GET /v1/queries` lists the searches that are running now, the longest first. Name your service in
the header `X-Aster-Client` to recognise its searches, and send an id of your own in
`X-Request-Id` if you want to stop a certain one:

```bash
curl -s "${KEY[@]}" "$BASE/v1/queries?client=shop"
# {"queries":[{"id":"q-1f03…-7","client":"shop","collection":"products","operation":"search","running_ms":812}]}
curl -s "${KEY[@]}" -X DELETE "$BASE/v1/queries/q-1f03…-7"
curl -s "${KEY[@]}" -X DELETE "$BASE/v1/queries?client=shop"
# {"stopped":3}
```

A stopped search answers 499 with `{"error":"query stopped"}`. Only searches are listed and can be
stopped. In a cluster every node knows about all of them. The names are for
finding things, not for protection: whoever has the API key can stop any search.

## Connections

The server speaks HTTP/1.1 and keeps connections open, so reuse them: a new
connection per request can cost more than the search. Idle connections close after
60 seconds. Up to 256 connections are served at the same time, and further ones
wait. Send a `Content-Length`; chunked request bodies get 411.

A request must arrive within 30 seconds, plus a second per 64 KiB of body, and within 3
plus the same when all connections are taken. Requests that cannot be read get 400, and
bodies over 16 MiB get 413; the connection then closes. Bodies must be valid JSON in UTF-8.

There is no TLS. Put a proxy in front of the server outside a trusted network.

## On-disk layout

```
data_dir/
  CATALOG                 # collections and their settings
  CATALOG.lock            # held by the server that uses this directory
  products/
    MANIFEST
    WAL
    seg_000001.ast
    index/seg_000001.hnsw
  …
```

Related: [database management](database-management.md),
[client libraries](client-libraries.md).
