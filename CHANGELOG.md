# Changelog

All notable changes to Aster (server and clients) are documented in this file.
The project follows a single-version policy; see [docs/versioning.md](docs/versioning.md).

## [Unreleased]

## [1.10.4] - 2026-12-31

### Fixed
- Removing a voter waits while the cluster is still settling the previous change
  of its voters, instead of failing that request.

## [1.10.3] - 2026-12-31

Nodes find each other from seeds, replicas can span racks and data centers, and a collection can change its virtual-node count while it is in use. The internode protocol changed: back up the cluster and upgrade every node together.

### Cluster
- Nodes discover each other through gossip. Configure each node's advertised address and seed
  addresses, and use the cluster API to drain and remove nodes. A small set of voters agrees on
  membership and collection changes.
- Replicas can span racks and data centers. Collections can specify the replica count per data
  center and use `local_one`, `local_quorum`, or `each_quorum` consistency.
- Change a collection's virtual-node count online. The server copies rows and tombstones in the
  background, tracks progress in `resizing_to`, and keeps quorum operations available while both
  layouts have enough ready replicas.
- The internode protocol and cluster state format changed. Back up the cluster and upgrade all
  nodes together. See [cluster upgrades](docs/cluster.md#operation).
- Internode greetings name a valid node id, gossip and votes are bound to that id, and pushed
  records follow membership and topology rules. Cluster addresses accept letters, digits and
  the characters used by host names and IPv6.
- Each node signs its internode greeting with a key kept in its data directory. A greeting
  that names a member is accepted from that signature when the member's key is already
  known. A member whose key changed confirms the greeting.
- A topology change adds, drains or removes one node, moves one node to another rack, or
  settles the current epoch. A node that is not a member cannot rewrite another node's
  address through gossip, and a pushed record that skips a sequence is refused.
- A node that does not know the cluster yet ignores a pushed topology and learns it by
  asking a seed or a voter.
- Before the topology is known, gossip from a node that was not dialled as a seed may
  speak only of that node.
- A node that is not a member cannot prepare or accept a topology ballot. A joining
  node asks a member to add it.
- The nodes greet with `ASTER_CLUSTER_KEY`, `--cluster-key` or `cluster.key`. That key
  is separate from the API key clients send.
- A greeting accepted before the cluster is known, or before the id is a member,
  does not become that member's key. Addresses heard then are dropped when the
  cluster becomes known. A greeting names this node or this node's address, so
  a seed greeting cannot be replayed to another node.
- A member whose key changed confirms the greeting at the address that member
  bound, not at an address gossip heard. The topology records the address a
  node joined with, and a later accepted greeting may bind another one. A
  caller that is not the member cannot choose that address. A join that is
  not accepted does not keep that address.
- A ballot round far ahead of the round already promised is refused, so a
  member cannot freeze later changes. A voter reply or a recovered promise
  that is far ahead of the others is not adopted. A greeting nonce is not
  forgotten while that greeting can still be replayed. After the cluster is
  known, a record is learned only when a quorum of the voters reported it.
  A refresh waits until the voters agree on each record, not only the topology.
  After the cluster is known, a seed answer counts only as the member whose
  bound address is that seed. A greeting nonce stays refused after the node
  restarts. A recovered promise that leaves no later ballot is not adopted.
- Gossip from a node that is not a member cannot pose as a duplicate of this node.
- A topology accept cannot replace a newer value that a voter has not learned yet.
- A pushed collection record has to be the next legal change of that collection.
- A request about a copy cannot install a topology or a collection record that skips a change.
- A collection accept has to repeat the value already accepted, or be the next legal change of it.
- A voter learns a pushed topology only after it has accepted that record.
- After a node knows the cluster, it learns records from a voter. A stale
  answer starts that refresh instead of installing the record it carried.
- A voter learns a pushed collection record only after it has accepted that
  record. The other nodes learn it from a voter.
- Once a node knows the cluster, a seed answer counts only as the member
  whose bound address is that seed.
- Removing a node drops the key and the address it bound, and a join queued
  before the removal does not add that node back. The same id can join again
  with a new data directory and another address.
- A node that is not a member cannot hold up columns, expiry or virtual nodes
  by gossiping an older release.

### Clients
- Every client returns the Prometheus text of `/metrics`, and can be given several addresses.
  The first is used, and the next is tried only if a connection fails.

### Docs
- Cluster docs describe seed discovery, racks, data centers and online virtual-node changes.
- `cluster_clock_test` covers quorum reads after acknowledged writes, later writes
  from other coordinators, writes after deletes, timestamps that are ahead,
  greeting times, and expiry across nodes.

### Fixed
- `NODEKEY` and `SEEN` are created with mode 0600, and an existing file that others can read is
  restricted before the node uses it. Creating a key or a greeting nonce fails if the system
  cannot give random bytes.
- Empty column JSON is refused instead of being read past the start of the text.

### Performance
- IVF training skips redundant centroid comparisons for vectors with at least 128 dimensions
  and produces byte-identical indexes.
- Exact searches across segments share a score cutoff and skip stale rows during the scan, reducing
  rescoring work while preserving result order.
- AVX2, AVX-512, and NEON decode `int10` vectors in parallel while preserving the original decoded
  float values.

## [1.10.2] - 2026-12-30

Made for large loads and small memory. The API and the clients work as in 1.10.1.

### Performance
- **Large loads are indexed with less work.** Merges take segments along that have an index already
  and extend it, and segments that are about to be merged are not indexed before. Loading 1,000,000
  GloVe vectors of 100 dimensions on an Apple M4 takes 119 s instead of 199 and 40% less CPU time,
  with the same recall. See [compaction](docs/indexing.md#61-policy).
- **Collections larger than the memory can be indexed.** 1,000,000 SIFT vectors, 632 MiB on disk, are
  loaded and indexed in about a minute in a container of 512 MiB. Before, that did not finish. See
  [data larger than memory](docs/indexing.md#106-data-larger-than-memory).
- **Searches that read from the disk read ahead**, on Linux: 1.7 to 2.4 times as many searches per
  second in the same container.

### Changed
- `hnsw_compaction_insert_into_largest` of the C++ library is on by default.
- `GET /v1/collections` lists collections by name. The order used to change with every restart.

### Fixed
- Containers with little memory: new rows are written out at a sixteenth of the memory, and segments
  stay small enough to be indexed in a third of it. Loading 1,000,000 vectors in 256 MiB used to end
  the server.
- The benchmark lab: reports of service runs, and the validation of unknown workloads.

### Tests
- Files that are damaged although their checksums fit, a disk that stops taking files while rows are
  written, random requests to the HTTP API with restarts in between, the limits of all settings, and
  two workloads of the benchmark lab.

## [1.10.1] - 2026-12-30

Fixes in the C++ library. The HTTP server and the clients work as in 1.10.0.

### Fixed
- S3 storage refuses an `https://` endpoint. It has no TLS, and used to send such requests, access
  key included, without encryption.
- File storage lists objects in directories, as memory and S3 storage do, and no longer lists files
  that a crash left unfinished.
- Compressed segment files whose blocks shrink to less than a 64th can be opened again. Blocks of
  more than 256 MiB are refused when writing instead of when reading.
- JSON for metadata: characters written as two `\u` escapes, integers beyond 64 bits, the smallest
  64-bit integer, and an error instead of a crash for input nested too deeply.
- A range check for mapped files that very large lengths could pass, and the number of entries that
  the page cache reports.

## [1.10.0] - 2026-12-30

Made for small servers: indexes need less memory while they are built, a new encoding is almost
as precise as `float16` in five eighths of its size, and searches among tags that many documents
carry can use the index.

### Added
- **Fast search among tags.** `"fast_tags": true` lets a search with `tags` use an `hnsw` index
  where that is faster. On 200,000 vectors of 128 dimensions, with a tag on half of them, it takes
  0.07 ms instead of 1.15 at recall 0.995. Tags are never ignored, and when few of the nearest rows
  have them, the search is exact after all. The default stays exact. See
  [indexing](docs/indexing.md#7-filtered-search).
- **Encoding `int10`.** 1.25 bytes per value. Recall@10 of 0.996 on SIFT and 0.997 on
  Fashion-MNIST with `ef_search` 256, where `int8` has 0.987 and 0.990. See
  [vector encoding](docs/vector-encoding.md#int10).
- Both in all eight clients: `fast_tags`, and `int10` as an encoding.

### Performance
- **Indexes over `float16` vectors are built without a second copy of them.** On an Apple M4 the
  highest memory use while loading 60,000 vectors of 784 dimensions falls from 664 to 484 MiB, and
  loading takes 1.8 s instead of 3.2. With 200,000 vectors of 100 to 128 dimensions memory falls by
  a fifth, and the time is about the same. The index is the same as before.
- **Searches compare four `float16` vectors at a time**, on ARM and on x86-64 with AVX2. On
  200,000 GloVe vectors on an Apple M4, about a quarter more searches per second.
- **Index builds of all collections share one memory budget**, an eighth of the memory. Those that
  do not fit wait for their turn, so that many collections loading at once do not exhaust a small
  server.
- **The limits of a container count.** Aster starts as many threads as its CPU quota allows,
  not as many as the machine has cores.

### Fixed
- A collection could come back empty when the server crashed while dropping it and then started
  twice.
- S3 storage lists more than 1,000 objects and names with `&` or `<`, reads correctly from servers
  that ignore byte ranges, and reports a failed connection instead of a missing object when it
  removes one.
- The embedded database for microcontrollers ranks rows by their newest version only, no longer
  brings back a deleted row when it merges, and refuses columns and expiry instead of losing them.
- The embedded library builds for Arduino and the `tiny` profile again, which 1.9.0 had broken.
- `expiry_check_ms = 0` in the C++ library no longer keeps a core busy.
- The replication library for C++ programs (`aster/distributed`, which the server does not use)
  lost the columns and the expiry of a row that waited for an unreachable replica while the
  program restarted.

### Changed
- Releases before 1.10.0 cannot open collections with `int10`. In a cluster, upgrade every node
  before using `int10` or `fast_tags`.
- For those who build from source: distance kernels and encodings moved from `aster/index` to
  `aster/vector`, and columns, words and inverted lists to `aster/columns`. `aster/db/db.h` and the
  Bazel targets of the [embedded library](docs/code-structure.md#depending-on-the-embedded-library)
  stay as they are. Benchmark harnesses moved from `deploy` to `benchmarks`, simulations to
  `simulations`.
- `deploy/docker/docker-compose.yml` starts a server. Before, it ran a demo that ended at once.

### Documentation
- Benchmark tables mark results whose recall is below the target they stand for.
- [Code structure](docs/code-structure.md) shows where to start reading, and what the layers and
  the rules for changes are. Each source file says what it is for.

## [1.9.1] - 2026-12-29

Searches are faster after loading, and find a row by its own vector.

### Performance
- **Rows that were loaded last get an index too.** Up to 64 MiB of them stayed in memory without
  one until more data came, and every search went through them one by one. Now they are indexed once
  writes pause (`idle_compaction_ms`, 5 seconds). Over HTTP with 100,000 vectors of 100 dimensions
  on an Apple M4, a search takes 0.07 ms instead of 0.42, and 16 clients get 61,700 searches per
  second instead of 2,700.

### Fixed
- **A search for a stored vector finds that row.** With the default `ef_search`, 3.7% of 1,000,000
  GloVe vectors were not found by their own vector; now 0.03%. With 200,000 it was 1.1%, and now none
  of the 20,000 tried. Graphs built from now on have this; existing ones get it when their
  segments are merged. Building an index takes about a third longer.

### Changed
- `idle_merge_pending` in the statistics of a collection is also true while rows wait to be indexed.
- `ann_raw_bench` reports `recall@1` and, with `--self`, rows not found by their own vector.

### Documentation
- Columns, words and expiry in C++, and publishing by hand.
- [Benchmarks](docs/benchmarks/results.md) measured again with 1.9.1. The pages show a selection
  and say of what; the result files hold every point. The kind comparisons with Milvus and Qdrant,
  which did not measure recall, are gone.
- The benchmark lab gives every request file its own name. Docker Desktop could show the client an
  older file.

## [1.9.0] - 2026-12-29

Documents have typed values, and searches find words and sparse vectors in them, filter, sort,
group and sum up by them. Documents can expire, collections can be split over the nodes of a
cluster, and running searches can be seen and stopped.

### Added
- **[Columns](docs/columns.md)**: `int`, `float`, `bignumber`, `string`, `text`, `json` and `sparse`
  values, stored compressed, column by column, and returned with hits on request.
- **Full-text search** with BM25 in string and text columns. Tokenizer, stemmer, stopwords and more
  are set per column.
- **Sparse vector search**, exact, in `sparse` columns, read from disk like the rest.
- **Hybrid search**: words, sparse and dense vectors in one request, combined by rank or score.
- **Refining**: `where`, `sort`, `group_by` and `aggregate` over the best candidates, for example
  to show each product once.
- **Expiry**: `ttl_seconds` for a document, or for all of a collection.
- **[Virtual nodes](docs/cluster.md#virtual-nodes)**: `virtual_nodes` splits a collection into up to
  64 parts that each find their own nodes.
- **`GET` and `DELETE /v1/queries`** list and stop running searches, by id or by the name that a
  client gives in `X-Aster-Client`.
- Collections without vectors, for text or sparse search only.
- `column_bytes` in the statistics of a collection.
- **[Tutorials](tutorials)** with tested code: local setup, search in C++, FastEmbed, LangChain, and
  RAG with vLLM and Llama 3.1.
- **All clients** have all of this.

### Changed
- `replication_factor`, `write_consistency` and `read_consistency` are fixed when a collection is
  created. `PATCH` refuses them, and the clients no longer offer them in `configure`. In Go, `Configure` takes a `LiveSetting`.
- A query vector of the wrong size is refused with 400. Before, the search found nothing.
- `storage_quota_bytes` includes the stored columns.
- Clusters: upgrade every node before you use columns, expiry or virtual nodes. Older releases
  refuse such collections and documents, and cannot open a data directory that has them.
- Rust: `Document` and `Hit` have new public fields. Scala: recompile against the new version.

- Searches for a large part of a segment compare all its vectors instead of walking the graph.
  That is exact, and 5 times as fast for 10,000 candidates of 200,000 rows.

### Fixed
- A search over several named vectors that ran while a document was replaced could score its old
  and new version together.

## [1.8.1] - 2026-12-29

Fixes for clusters, found by killing the pods of one on Kubernetes. Use this instead of 1.8.0.

### Fixed
- `/ready` said yes before a restarted node had reached the others. Whoever restarted nodes one
  after the other could go on too early and leave the cluster without a majority.
- When a node disappeared without closing its connections, reads could hang until it was
  declared dead, up to 5 seconds, or longer if a name lookup hung as well. Now other nodes are
  asked after a second, and the one that does not answer is left out until it does.

### Changed
- [Clusters](docs/cluster.md) on Kubernetes: give every pod a service of its own. With a headless
  service, DNS can give out old addresses for half a minute.

## [1.8.0] - 2026-12-29

Clusters: several servers keep copies of the same collections, and go on when one of them
fails. How many copies there are, and how many a write and a read wait for, is set per
collection, from all eight clients.

### Added
- **[Clusters](docs/cluster.md)** with `aster serve` and `aster serve-rpc`. All nodes are equal
  and get the same list of nodes, in `[cluster]` of the configuration file, with
  `--cluster-nodes` or in `ASTER_CLUSTER_NODES`. A single server can become the first node of a
  cluster with the data it has.
- **`replication_factor`, `write_consistency` and `read_consistency`** (`one`, `quorum`, `all`)
  when creating a collection and when changing it in use. Copies are then made or removed in the
  background. `?consistency=` overrides the level for one request.
- With the default, three copies and `quorum`, reads and searches see every acknowledged write
  on any node, also while one of three nodes is down, while copies move, and after a node lost
  its disk. Copies that missed something are repaired on their own.
- `GET /ready` for load balancers and `GET /v1/cluster` with the state of all nodes. Metrics
  `cluster_nodes_up`, `read_repairs_total` and `repaired_rows_total`.
- **All clients**: settings for replication and consistency, a handle with another consistency
  level (`with_consistency` or as the language spells it), and the state of the cluster.
- TLA+ models `AsterCluster` and `AsterTombstones`, and `aster/qa/cluster_fuzz.py`, which kills,
  freezes and wipes real server processes and checks every answer.

### Changed
- A single server refuses a `replication_factor` above 1, in HTTP and Thrift, instead of
  ignoring it. It still takes the consistency levels without effect.
- Python client: the `consistency` arguments now have an effect in a cluster. Their default is
  what the collection is set to, instead of `"ONE"`.
- Strings in the configuration file may not be followed by more text on the same line.

## [1.7.1] - 2026-12-29

Faster searches with an `hnsw` index, and fixes for rows that such searches could miss.

### Fixed
- Python client: `upsert` and `upsert_batch` take NumPy arrays again, which 1.7.0 rejected.
- `hnsw` searches could return far fewer hits than asked for when many documents have the
  same vector, as is common with `hamming` and `jaccard`.
- After a merge, a few rows could be left out of reach of `hnsw` searches, though reading
  them by id worked. Building an index now makes sure that each row can be reached.

Indexes that are already on disk keep their graphs until a merge rewrites them.

### Performance
- `hnsw` searches score four vectors at a time and keep their list of candidates without
  hard-to-predict branches. On an Apple M4 a search needs about 20% less processor time
  with 100-dimensional GloVe vectors, and about 5% less with 768 dimensions, at the same
  recall.
- Scans of `flat` and `ivf` indexes of `float32` vectors score four at a time too.
- Building an `hnsw` index takes about 15% less processor time at 100 dimensions.

## [1.7.0] - 2026-12-29

Several vectors per document, six distance metrics, three kinds of index, search by a
stored document, and much less memory: 100,000 documents of 100 dimensions need about
7 MiB besides page cache, down from about 63 MiB. A review of the whole code fixed a
number of bugs and security problems. All eight clients support the new features.

### Added
- **Several named vectors per document**, each with its own dimension, metric, index and
  encoding. A search can use one of them or several together, combined by rank or by
  score, with weights. Hits then carry the score of each vector.
- **Metrics** `l1`, `hamming` and `jaccard`, besides `cosine`, `dot` and `l2`. The last
  two of the new ones store vectors of zeros and ones as bits.
- **Indexes** `ivf` and `flat`, besides `hnsw`. `ivf` needs 4 bytes per vector instead of
  about 128, and is much quicker to build.
- HTTP and clients can choose the **encoding**: `float32`, `float16`, `int8`, `binary`.
- **Search by document**: `like` finds the documents nearest to a stored one.
- Searches take `offset` for the next page, `min_score`, and `probes` for `ivf`.
- C++: `Db::Options::vectors`, `index` and `ivf_params`; `Db::JoinVectors`,
  `SplitVectors` and `SetSearchDefaults`; `like`, `fields`, `fusion`, `offset`,
  `min_score` and `probes` in `SearchRequest`.
- `serve` and `serve-rpc` stop cleanly on `SIGTERM` and `SIGINT`, so `docker stop` no
  longer waits ten seconds and then kills the server.
- The benchmark lab can measure Apache Cassandra.

### Changed
- Ids, versions and metadata of sealed segments are read from the mapped file
  instead of being copied to the heap, and so is the base layer of search graphs. In C++,
  `storage_policy.graph_base = Residency::kPinned` keeps the latter on the heap.
- Flushes, merges and graph builds make fewer copies, and give memory back to the
  system when they are done.
- HTTP: requests are read strictly. Text after the JSON body, unknown words, numbers like
  `.5` or `01`, settings of the wrong type and text that is not UTF-8 get 400, where they
  used to be ignored or misread.
- HTTP: vector values must be finite, and not so large that their squared length exceeds a
  32-bit float; with `float16` at most 65,504.
- HTTP: malformed requests get 400 and bodies over 16 MiB get 413, instead of a closed
  connection. A request must arrive within 30 seconds, plus a second per 64 KiB of body.
- `serve-rpc --tls-ca` now checks client certificates and refuses unencrypted clients. It
  used to be ignored. `--tls-insecure` restores that.
- A data directory can be open in one server at a time.
- Rust: `Metric` has new values and is `#[non_exhaustive]`; `Document` and `Hit` have a new
  field. A `match` over `Metric` needs a `_` arm, and struct literals of the other two
  `..Default::default()`.
- Java, Kotlin and TypeScript: a `switch` or `when` over every `Metric` needs a default.
  Scala: recompile, the new version is not binary compatible.
- C++: `Segment::rows()` returns a `RowTable`, and `SegmentMerge::Rows` replaces
  `CopyRows`. A durable `Db` without a `dimension` takes that of its first row.

### Fixed
- Two requests creating the same collection at once could delete it after reporting
  success.
- Documents of a dropped collection could come back if the server crashed during the drop
  and the name was used again.
- On file systems that ignore case, collections such as `Foo` and `foo` shared a directory,
  and dropping one deleted the other.
- Documents were returned with six digits per value instead of all of them.
- A write-ahead log sync that failed was forgotten when the next one succeeded, though
  data may have been lost. The server now moves on to a new log and flushes.
- Many rare tags, such as one per user, no longer make files and memory grow with the
  square of the number of documents. 30,000 small documents with a tag each took
  117 MiB on disk and now take 10 MiB.
- The write buffer kept every vector twice.
- A damaged catalog or manifest is reported instead of crashing the server or losing
  segments, and damaged segment files are no longer read out of bounds.
- `HEAD` requests got a body, which broke the connection's next answer.
- `float16` turned values above 65,504 into infinity.
- C++: a durable `Db` could delete data when segments with vectors of different sizes were
  merged. Ids and tags longer than 65,535 bytes damaged the segment and are now refused.
- C++: `HnswSearchPinned` wrote out of bounds when a neighbor list named a node beyond the
  graph.
- S3 storage: truncated answers were taken as complete, and replaced segments were never
  deleted from the bucket.

### Security
- Slow or silent clients could occupy every connection of the HTTP server, and one silent
  client could block `serve-rpc --tls`, all without a key.
- Large request bodies were read into memory before the API key was checked.
- `Content-Length :` with a space was ignored, which can smuggle a request past a proxy.
- Dropping a collection followed symbolic links out of its directory.
- The container no longer passes the API key as an argument, where `ps` shows it.
- The server warns when it listens beyond the local host without a key.

### Upgrading
- Data of earlier releases opens as it is.
- Going back to 1.6.0 works, with graphs built again, except when a collection uses
  something new: named vectors, a new metric, another index or encoding. Then 1.6.0
  refuses to start. The same goes for collections with many rare tags, whose segments use
  a new format once their tag bitmaps would exceed 1 MiB. Take a backup first if you may
  need to go back.
- `serve-rpc` and the embedded `aster::embedded::Db` work with one vector per document.

## [1.6.0] - 2026-12-28

All client libraries can now configure and manage the database. The storage format
is unchanged.

### Added
- HTTP: `PATCH /v1/collections/{name}` changes limits and the default `ef_search`
  while a collection is in use. `GET` on one collection or all returns every setting.
- All eight clients: settings when creating a collection, `configure`, `info`,
  `stats`, `compact`, and on the server list, `usage` and flush all.
- Java: the constructor of `AsterException` is public, for tests.

### Changed
- HTTP: settings that cannot work are rejected with 400 when a collection is
  created: `hnsw_m` outside 2 to 1024, `hnsw_ef_construction` above 10,000,
  `hnsw_ef_search` above 100,000, and `max_qps` above 32 bits, which used to wrap
  around.

### Fixed
- The default `ef_search` of a collection now also applies to graphs that were built
  with an older default.
- A collection that could not be created no longer stays in the list.
- `POST /v1/admin/drain` no longer fails when a collection is dropped meanwhile.
- A full disk can no longer replace the list of collections with a truncated one.

## [1.5.0] - 2026-12-28

A Kotlin client. The server, the storage format and the other clients are
unchanged.

### Added
- Kotlin: `dev.asterdb:aster-client-kotlin`, with suspend functions and a small DSL
  on top of the Java client. It needs only the Kotlin standard library.

### Fixed
- Docs: indexing, database, design and release pages now describe what the code
  does. Among others, searches with tags are exact and do not use the graph.
- The Maven Central upload leaves out the parent POMs, which it rejects.

## [1.4.0] - 2026-12-28

New APIs for all client libraries. The server and the storage format are
unchanged.

### Added
- Python: builders for clients, collections, documents and queries. A query runs
  with `run()`, by iterating over it, or with `await`. Connections are reused.
- Go: `Doc(...)`, the fluent `Query(...)`, `Query.Async` and `SearchAll`. Existing
  code keeps working.
- Scala: modules for cats-effect and ZIO, and builds for Scala 3.
- C++: HTTPS with OpenSSL (`ASTER_CLIENT_TLS`), and CMake support.
- Rust: HTTPS with the feature `tls`.
- Integration tests for every client, against servers with and without an API key.

### Changed
- No client has third-party dependencies any more. Rust dropped serde and ureq,
  Java dropped gson. HTTPS in Rust and C++ is opt-in because it needs one.
- JavaScript: functional API. `connect()` replaces `new AsterClient()`, and options
  are functions such as `topK(5)` and `tagged("sale")`.
- Java: builders everywhere, and an `Async` twin for every operation.
- Scala: `AsterClient[F]` with immutable `Document` and `Query` values.
- Rust: every operation is a request to `.send()` or `.await`.
- C++: the client is a single header, with builders and `std::future`s.
- These clients were not on a package registry before, so only code built from a
  checkout has to change.

### Fixed
- Python: `health()` returned false for Aster Cloud.

## [1.3.0] - 2026-12-28

### Performance
- Merge leftover segments once writes have paused for five seconds. Up to three
  similar segments used to stay separate for good, and each cost every search a
  graph walk. The merge continues from the largest existing graph, runs at
  background priority and gives way to explicit compactions.
  `idle_compaction_ms` changes the pause; 0 disables it.
- Prefetch whole vectors while building graphs.
- On 30,000 × 768 vectors, HTTP throughput with 16 clients on 4 cores rises from
  6,474 to 13,214 searches/s and recall@10 goes from 0.999 to 0.997. Collections
  that already had one segment search as fast as before. GloVe graphs build in
  7.7 s instead of 10.7. See [the results](docs/benchmarks/results.md).

### Added
- `idle_merge_pending` in the collection statistics, `Db::idle_merge_pending()`,
  and `idle_compaction_ms` in `Db::Options` and the server configuration.

### Changed
- After an idle merge, a search visits one graph instead of several. At the same
  small `ef_search` its recall can be slightly lower than before the merge.
- `Db::Flush()` no longer waits for the compaction lock when there is nothing to
  compact.

## [1.2.0] - 2026-12-28

### Performance
- Serve HTTP requests concurrently over keep-alive connections, up to 256 at a
  time. 1.1.0 handled one request at a time and closed every connection.
- Prefetch the whole vector during graph search instead of its first cache line.
  Recall is unchanged.
- Parse vectors in JSON bodies faster, with results identical to `strtof`.
- Together these raise HTTP throughput with 16 clients on 4 cores from 2,395 to
  10,937 searches/s on GloVe 100k and from 1,028 to 8,266 on 768 dimensions, at
  the same recall. Loading 100,000 rows takes 0.4 s with batches, 9.5 s without.
  See the
  [results](docs/benchmarks/results.md).

### Added
- `POST /v1/collections/{name}/docs` writes up to 10,000 documents in one request.
- Working HTTP clients for Rust, JavaScript/TypeScript, Go, Java, Scala and C++.
  They were stubs before. The Python client gains `upsert_batch`.
- Release tags publish the clients to PyPI, crates.io, npm and Maven Central and
  tag the Go module; see [publishing](docs/publishing.md).
- A [performance lab](docs/benchmarks/README.md): recall against exact ground
  truth, equal resource limits, pinned datasets, checked in CI.

### Changed
- Package names: `@asterdb/client` on npm, and `dev.asterdb:aster-client` and
  `dev.asterdb:aster-client-scala_2.13` for the JVM, with the package
  `dev.asterdb`. Nothing had been published under the earlier names.
- The HTTP server answers 411 to chunked request bodies and rejects conflicting
  `Content-Length` headers.

### Fixed
- Dropping a collection waits for requests that still use it, and its name can be
  reused only after its files are gone.
- Registering metrics from several threads could corrupt the registry.
- Stopping the Thrift server could crash when a client was disconnecting.
- An exception in a request handler returns 500 instead of ending the server.

## [1.1.0] - 2026-12-22

### Performance
- Score exact scans from a packed query and, on the server profile, split a
  large unfiltered scan across up to eight workers once the packed payload is
  at least 8 MiB. On an Apple M4, median int8 L2 latency at 1,000,000 × 384
  fell from 22.064 ms on 1.0.3 to 3.624 ms; see
  [RAM efficiency](docs/ram-efficiency.md).
- Build HNSW graphs with more than one thread when `index_build_threads` is
  set. The default uses all cores on the server profile and one thread
  elsewhere. SIFT1M load fell from 1152 s on 1.0.3 to 151 s with one upsert
  per row.
- Group concurrent writes into one WAL append, and rotate a frozen memtable
  onto `WAL.<n>` so a flush can proceed while new writes continue.
- Use the ARM CRC32 instructions for WAL, SSTable, and HNSW checksums when
  the host provides them.

### Added
- `Db::UpsertBatch` writes many rows with one WAL record group and at most
  one fsync.
- `Db::Options::max_segment_bytes` splits a compaction that would exceed the
  cap into segments with disjoint id ranges.
- `Db::Options::index_build_threads` selects the HNSW build thread count.
- Concurrent `Get` and `Search` read an immutable snapshot and do not wait
  for writes, flush, compaction, or index builds.
- Model, concurrency, and crash-recovery tests, plus `ann_raw_bench` for
  in-memory HNSW load and recall.

### Fixed
- Wake a blocked `accept()` on macOS when the HTTP server stops, and keep the
  listen descriptor open until the serve thread has left `accept()`.
- Adopt a kept Milvus PVC under Helm field ownership before the comparison
  harness reinstalls the chart, so a chart or app-version label change does
  not fail the install.
- Load the pinned Qdrant image into kind before the comparison harness
  deploys Qdrant.
- Compare packed int8 search scores with the double-precision reference
  within float rounding, so the Linux unit and edge jobs accept the kernel
  result.

## [1.0.3] - 2026-11-20

### Performance
- Prepare the query once per segment for optimized ARM64 packed int8 L2
  exact scans. Two 10M × 384 comparisons showed 14.8% and 18.7% lower median
  latency than 1.0.2; see [RAM efficiency](docs/ram-efficiency.md) for
  workload details and limitations.

### Fixed
- Build the Thrift server without TLS for static musl container images.

## [1.0.2] - 2026-11-20

### Performance
- Accelerate packed int8 L2 scoring with ARM64 NEON in optimized builds.
- Search large unfiltered exact int8 segments in parallel on server builds,
  using up to four workers. On the documented 10M × 384 workload, optimized
  median search latency improved from 2100 ms to 256 ms; see
  [RAM efficiency](docs/ram-efficiency.md) for conditions and limitations.

### Fixed
- Keep Thrift OpenSSL initialized through process shutdown.

## [1.0.1] - 2026-11-03

### Performance
- AVX-512 / AVX2 / NEON dot and L2 kernels use four independent accumulators
  (~3.5× faster 2048-dim `Dot` in a microbenchmark on Apple Silicon).
- Float32 packed vectors are scored in place during HNSW search (no per-node
  decode into a scratch buffer) when aligned on little-endian hosts.

### Added
- Opt-in SPANN-style query-aware segment pruning
  (`Db::Options::segment_prune_epsilon`, default `0` = off) for unfiltered
  L2 / cosine searches; `Segment::Centroid()`.

## [1.0.0] - 2026-10-30

First stable release. Pre-alpha status removed; server, Bazel module, and
clients share the single version `1.0.0` (see [versioning.md](docs/versioning.md)).

### Changed
- Sealed SSTable vectors are **mmap'd by default** (`StoragePolicy::vectors =
  kCold`): flush/reopen no longer copies the packed payload into anonymous
  RSS or expands `DecodeAll` float32 on open. Prefer
  `Segment::VectorHeapBytesUsed()` for RAM accounting;
  `VectorBytesUsed()` remains logical/on-disk size.
- READY HNSW search scores from the sealed packed/mmap store (no second
  float32 corpus). Direct int8 / binary distance kernels avoid decode-to-float
  on L2/Dot hot paths.
- Docs updated for mmap residency; removed completed `docs/superpowers/`
  planning artifacts and dangling links to previously deleted task/business/
  client-api docs. Root README documentation map is the index.
- Added [ram-efficiency.md](docs/ram-efficiency.md): design choices for sealed
  mmap residency, encoding vs placement, and deferred PQ/graph-disk work.
- Added `//aster/bench:ram_stress_bench` and published single-node (50k×384)
  + 3-node RF=3 (30k×384) cold-mmap stress results in
  [ram-efficiency.md](docs/ram-efficiency.md).
- CLI reports `ASTER_VERSION_STRING` instead of a hard-coded `0.1.0-dev`.

### Fixed
- `--port` is validated (0..65535, numeric); previously invalid values
  silently wrapped around.
- HTTP JSON reader now unescapes `\n \r \t \uXXXX` (previously `\n` became `n`);
  `json::Escape` escapes control characters.
- HTTP API percent-decodes path segments (document ids with spaces, `%`, UTF-8).

### Added
- `MappedFile`, `StoragePolicy` / `Residency` (`cold`/`cached`/`pinned`),
  bounded `PageCache`, and `//aster/bench:ram_efficiency_bench` for
  heap-vs-file-backed measurement. Docs: [vector-encoding.md](docs/vector-encoding.md).
- Compact vector encodings for sealed segments (`VectorEncoding`: float32,
  float16, int8 SQ, binary RaBitQ-style): ~4× / ~30× smaller RAM+disk for
  200k×512 workloads via `Db::Options::vector_encoding` and SSTable header
  byte. Docs: [vector-encoding.md](docs/vector-encoding.md); tests
  `//aster/index:vector_encoding_test`, storage + integration coverage.
- Python client HTTP transport (`clients/python`, `aster-client`):
  `create_collection`, `upsert`, `search(top_k, ef_search, tags)`, `get`,
  `delete`, `health`, `stats`, with live-server tests.
- `GET /v1/collections/{name}/stats` (vectors, segments, memtable rows,
  write memory, compaction backlog); `GET /v1/collections/{name}/docs/{id}`
  now returns `metadata`.
- `/metrics` is Prometheus-conformant (`promtool check metrics` clean):
  `aster_` prefix, counters `*_total`, latency histograms in seconds,
  `aster_build_info{version}`. **Breaking:** old unprefixed names
  (`read_latency_ms`, `searches_total`, `segment_count`, ...) are gone from
  `/metrics`; `deploy/sim-grafana` dashboard updated.
- `compaction_backlog` gauge is now populated (segments above the tier
  threshold); `gets_total` is now incremented.
- GHCR multi-arch image workflow (`.github/workflows/publish-image.yml`).
- HNSW recall@10 CI gate (`//aster/qa:recall_gate_test`, nightly
  `//aster/qa:recall_gate_nightly_test`) — SIFT/GloVe-like subsets must
  reach ≥ 0.95 @ ef=128 vs exact; workflows `.github/workflows/recall-gate.yml`
  and `recall-nightly.yml`.
- Installable embedded library target `//aster:embedded_lib` — single
  `cc_library` for downstream in-process deps (re-exports `//aster/db`).
  See [docs/code-structure.md](docs/code-structure.md).

### Stabilized
- Embedded `aster::Db` public API (`aster/db/db.h`) is the in-process contract.
  Version macros live in `aster/core/version.h` (`ASTER_VERSION_*`, synced with
  `VERSION`). Breaking changes to that surface require a MAJOR bump and a note
  here; see [docs/versioning.md](docs/versioning.md) § Embedded C++ API.

## [0.1.0] - 2026-08-07
- Kill-9 crash-recovery fuzz (`//aster/qa:kill9_fuzz_test`) + laptop write bench (`//aster/qa:write_bench`, `docs/bench-write.md`).
- Bazel C++ engine, clients, TLA+.
- Design docs.
- Initial commit

