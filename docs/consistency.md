# Consistency guarantees

What you can rely on when you read and write with `aster serve`, and what you cannot.

The first part is about one server, and [what changes with several](#several-nodes). The second
part explains why it behaves like this: [the design of a server](#how-it-works-one-server) and
[of a cluster](#how-it-works-a-cluster), with the data structures and algorithms used.

**In short:** a server has one copy of the data. Once a write is
acknowledged, every read and search that starts afterwards takes it into account. Each
document changes as a whole. There are no transactions across documents, and conflicting
writes are settled by timestamp.

| Question | Answer |
| --- | --- |
| Do I read my own writes? | Yes, at once, from any connection |
| Do writes wait for the index? | No. New documents are compared directly until they are in an index |
| Can I read half a document? | No. Vectors, columns, tags and metadata change together |
| Can a search see half a batch? | Yes, while the batch is being written |
| Does an acknowledged write survive a crash of the server? | Yes |
| Does it survive a power failure? | With `wal_sync = "always"`. By default, the last few milliseconds can be lost |
| Which of two conflicting writes wins? | The one with the higher timestamp |
| Can an expired document still be found? | No, not from the moment it expires |

## Reads

- **Up to date.** A read or search sees every write acknowledged before it began. It may
  also see writes that are still waiting for their acknowledgement.
- **One moment in time.** Each search works on a snapshot. Writes, flushes and merges that
  happen meanwhile do not change its result.
- **Several named vectors** are searched one after the other, so such a search can see a write
  for one vector and not yet for the other. The scores of a document always come from one version
  of it. A document that is changed or deleted at that very moment can still be in the result.
- **One request at a time.** Two requests are two snapshots. With `offset`, a document can
  move between pages, or be missed, when others are written in between. `like` reads the
  document first and then searches.

### Approximate is not stale

An `hnsw` or `ivf` index can miss a near neighbor, whatever its age. That is
the price of a fast search, not a consistency problem. To get exact results:

- Use the `flat` index. With an encoding other than `float32`, scores are still computed
  from the compressed vectors.
- Search with `tags`: those searches compare every document that has the tags, unless
  `fast_tags` is set.
- Read by id. That always finds the current version. With an encoding other than
  `float32`, its vector comes back slightly rounded.

Raising `ef_search` or `probes` makes misses rarer. See [indexing](indexing.md).

## Writes

- **One document** is written completely or not at all.
- **A batch** is checked as a whole first. An invalid document rejects the request, and
  nothing is written. A valid batch is then applied document by document:
  - A search that runs meanwhile can see the first part of it.
  - After a crash before the acknowledgement, the first part of it can be there.
  - In a collection with a memory budget, vector limit or storage quota, the document that
    hits the limit ends the batch with an error. Those before it stay.
- **No conditions.** There is no "write only if unchanged" and no transaction. To change a
  document based on what you read, make sure that only one writer does so at a time.

### Which write wins

Every write and delete has a timestamp in microseconds. The server uses its clock unless
you send a `timestamp`. The highest timestamp wins, whatever order the writes arrive in.

- **A write that loses is still answered with 200.** It had no effect, because a newer
  version is there. This goes for deletes too.
- **With equal timestamps, the write that arrived first stays.** To replace a document,
  send a higher timestamp. (In a cluster, where copies can see them in a different order, the
  content decides.)
- **A timestamp in the future blocks later writes** that use the server's clock until that
  time has come. Deletes as well.
- **The server's clock matters.** If it is set back, new writes to a document lose against
  its current version until the clock has caught up. Keep it in sync with NTP, and let it
  slew instead of jump.

Either let the server set all timestamps, or send all of them yourself, for example from
the version column of your main database.

### Deletes

A deleted document is gone from reads and searches at once. The server remembers the delete
to keep older writes out, and forgets it when a merge covers all segments. From then on, a
write with a timestamp *older* than the delete brings the document back. This only matters
if you send timestamps yourself and replay old writes.

### Expiry

`ttl_seconds` is turned into a point in time when the server takes the write, and stored in the
document. From then on, reads and searches skip it. No background job has to run first; merges
only free the space.

- An expired document counts as a delete at the time of its write: an older version does not come
  back.
- Writing the document again starts a new time. Changing the `ttl_seconds` of a collection
  changes new writes only.
- In a cluster, all copies store the same point in time, and each node compares it with its own
  clock. Nodes whose clocks differ by a second disagree for that second.

### Retrying

If the connection breaks or times out, the write may have been applied or not. The clients
do not retry on their own. Sending the same write again is safe, with one exception: the
server gives the second attempt a new timestamp, so it replaces what another writer stored
in between. Send your own `timestamp`, the same in each attempt, to avoid that.

## Durability

Each write goes to a write-ahead log before it is acknowledged. The `wal_sync` setting says
when the log is forced to disk ([server configuration](server-config.md)):

| `wal_sync` | Server crashes or is killed | Power failure or system crash | Speed |
| --- | --- | --- | --- |
| `always` | Nothing lost | Nothing lost | Each write waits for the disk; concurrent writes share one wait |
| `every_ms` (default) | Nothing lost | About the last 5 ms of acknowledged writes, more if the disk is slow | Fast |
| `never` | Nothing lost | Anything the system had not written yet; files can be damaged | Fast |

- "Nothing lost" means acknowledged writes. What was lost with `every_ms` is always the
  end of the log, never something in the middle.
- With `every_ms`, others can read a write before it is safe from a power failure. With
  `always`, a write becomes visible only once it is on disk.
- `POST /v1/collections/{name}/flush` puts everything acknowledged before it on disk, with
  `always` and `every_ms`. Call it after loading data, before you delete the source.
- After a restart, the server replays the log before it answers requests for a collection.
- All of this relies on the disk keeping what `fsync` reported as written. macOS does not
  empty the cache of the drive then, so use Linux where it matters.

A single server has one copy of the data. If its disk fails, only a backup helps:
[database management](tutorials/database-management.md). A [cluster](cluster.md) keeps
several copies.

## Several nodes

In a [cluster](cluster.md) (1.8.0 or newer), each collection is on several nodes, three by
default. How many of them a write and a read wait for is set per collection, and can be
overridden per request:

- With the default, `quorum` for both, everything above still holds: a read or search on any
  node sees every write acknowledged before it began, though one of three nodes may be down.
- With `one`, reads and searches can miss recent writes, and an acknowledged write can be lost
  together with the node that has it.
- A write that fails with 503 may still take effect.

The details are in [what you can rely on](cluster.md#what-you-can-rely-on). A single server
accepts the levels without effect, as it has one copy.

## In the C++ library

`aster::Db` gives the same guarantees, with three differences:

- `Db::Options::wal_sync` is `kAlways` by default.
- You set `Row::timestamp` yourself. `Row::version` decides between equal timestamps.
- Without a `data_dir`, everything is in memory and gone when the process ends.

## How it works: one server

The rest of this page explains why the guarantees are what they are: the data structures, the
algorithms, and what each choice costs.

### The idea behind it

A collection is a [log-structured merge
tree](https://en.wikipedia.org/wiki/Log-structured_merge-tree) whose sorted files, the
segments, each have a vector index of their own. Three rules carry most of the guarantees:

1. **Nothing that a reader can see is changed in place.** A new version is added next to the
   old one, and the old one is freed when nobody reads it any more.
2. **Every version has a stamp**, `(timestamp, version)`, and the higher stamp wins. The result
   depends only on the stamps, not on where a version is stored or when it arrived.
3. **The index is derived data.** It makes searches fast but does not decide what exists, so it
   may be late, missing or damaged without an effect on correctness.

```mermaid
flowchart LR
    W[Write] --> L[Write-ahead log]
    L --> A[Active memtable]
    A -->|full| F[Frozen memtable]
    F -->|flush| S["Segment<br/>compared directly"]
    S -->|index built| I["Segment<br/>with hnsw or ivf"]
    I -->|merge| M[Larger segment]
    V([View: one per search]) -.-> A
    V -.-> F
    V -.-> S
    V -.-> I
    V -.-> M
```

| Structure | What it is | What it gives you |
| --- | --- | --- |
| Write-ahead log | Append-only file, a CRC-32 per record | Acknowledged writes survive a crash |
| Memtable | Append-only array and a hash table from id to newest version | New documents are found at once |
| Segment | Immutable file, sorted by id, with a Bloom filter in memory | Reads without locks; quick lookups by id |
| Row mask | Bitmap of a segment's replaced rows | An old version is never returned |
| View | List of the memtables and segments that count now | Searches that are not disturbed |
| Manifest | List of the segments that exist, replaced as a whole | A restart finds a complete state |

### Why a write is visible at once

A write takes these steps, one write or group of writes at a time per collection:

1. It is checked and encoded, before any lock is taken.
2. It is appended to the log, and with `wal_sync = "always"` forced to disk.
3. It is added to the active memtable. **This makes it visible.**
4. It is acknowledged.

Step 3 comes before step 4, so whoever has the answer can read the write. Step 2 comes before
step 3, so nobody reads something that is not in the log.

Step 3 ends by raising one number, the count of entries in the memtable. A reader notes this
count when it starts and ignores all entries after it. That is why a document appears as a
whole: its vectors, tags and metadata are in place before the count goes up. The count goes up
once per document, not once per batch, and so a search can see half a batch.

**The choice:** vector indexes are slow to add to, so many databases index new vectors in the
background and leave them out of searches until then. Aster compares the query with each new
vector instead, first in the memtable, then in a segment whose index is not ready. The cost is
that searches do more work right after many writes. The memtable is limited to 64 MiB by
default, which bounds one part of it, and index builds catch up with the other. When writes
come faster than they can be flushed, with two full memtables waiting and a third one full,
writers wait too. They are slowed down, and nothing is dropped.

### Why readers never wait

A search copies one pointer, to the current view. The view and the segments in it never change.
A flush or merge prepares its result on the side, and then swaps in a new view in a single
step:

- A flush removes the memtable and adds the segment in the same step, so no search sees the
  documents twice or not at all.
- A search that began earlier keeps its view, and with it the old segments, until it is done.
  Reference counts tell when they can be freed.

This is multi-version concurrency control with immutable files. **The cost:** while a long
search runs, or a merge, old and new data exist side by side and take memory and disk space.

**Why two requests are two snapshots:** keeping a view open between requests would keep all its
files too, for clients that may never come back. So `offset` searches again, on the data of
that moment.

**Why several named vectors are a special case:** their searches share a view, but each looks
at the end of the active memtable for itself, as that keeps growing. In the end, each candidate
is looked up once more, and all its scores are computed from that one version.

### Why old versions never appear

There can be several versions of a document: in memtables, and in segments that have not been
merged yet. Exactly one of them counts, the one with the highest stamp.

- **Among segments**, this is settled when a segment is added. Its ids are looked up in the
  others, and the losing rows are marked in a bitmap. Searches leave out marked rows. A Bloom
  filter for each segment answers most lookups of ids that it does not have.
- **Between memtables and segments**, it is checked for each hit of a search, by its id. Every
  source is asked for about twice as many hits as needed, to replace those that are dropped. If
  that is not enough, it is asked for more.

**The choice:** the alternative is to change the graph on every update. That needs locks, and
graphs get worse as nodes are removed. The cost of the masks is that replaced vectors take up
space, and a little time in searches, until a merge removes them.

### Why the last write wins

"Highest stamp wins" does not depend on the order of arrival. Applying the same writes in
another order, or twice, gives the same result, as long as their timestamps differ. Much
relies on this:

- After a crash, the log can be replayed over segments that already have some of its rows.
- Memtables and segments can be merged in any combination.
- In a cluster, copies become equal by exchanging rows, without agreeing on an order first.
- Sending a write again, with the same timestamp, is harmless.

**The cost** is what the [rules above](#which-write-wins) warn about. Of two simultaneous
writes, one disappears without an error, and clocks decide which. Conditional writes and
transactions need an agreed order of all writes, and Aster gives that up for speed and
availability.

A losing write gets 200 because it did succeed in this sense: the state is the same as if it
had arrived in time and then been replaced.

### Why deletes are remembered

A delete cannot just remove the row, as an older version may be in another segment and would
come back. So it is a write too, called a tombstone, with a stamp of its own.

A tombstone may go only in a merge that covers **all** segments, because no older version is
left in a segment after that, and only if no memtable holds an older version either. Merges of
some segments keep it. This is why the database forgets deletes at some point, and why a write
with an old timestamp can bring a document back after that. Keeping all tombstones forever
would prevent it, but then a collection with many deletes would only ever grow.

### Why a crash loses nothing

At any moment, each acknowledged write is in a log file, or in a segment that the manifest
lists, or in both. The order of the steps ensures it (with `wal_sync = "never"`, nothing is
forced to disk, so it holds for a crash of the server only):

1. A full memtable is frozen together with its log file, and a new log is started.
2. The segment is written to a file and forced to disk.
3. The new manifest is written next to the old one, forced to disk, and renamed over it.
   Renaming is atomic: after a crash, there is the old list or the new one.
4. Only now is the log file deleted.

A crash before step 4 leaves the log, which is then replayed. Rows that are already in the
segment do no harm, as the last write wins. Files that no manifest lists are deleted at the
start. An index file that is missing or fails its checksum is built again, and until then its
segment is searched directly. Index files are therefore not forced to disk, which saves time.

**A torn record:** a crash can cut off the last record of the log. Its checksum does not match
then, so replaying stops there. It was not acknowledged, or it was among the last milliseconds
that `every_ms` gives up. This is also why only the end can be lost: the log is read from the
start up to the first damage.

**Group commit:** forcing data to disk takes long, whatever the amount. With `always`, the
first writer does it for all who wait at that moment, and the others get the same answer. So
the time per write falls when many write at once. With `every_ms`, a thread does it within 5 ms
of a write, and nobody waits for it. That is the default because the documents of a vector
database usually come from another system and can be loaded again.

**If the disk reports an error**, the log is not trusted any more, even if the next attempt
works: the system may have dropped the data already. A new log is started, and everything in
memory that the old one may lack is written out as a segment.

## How it works: a cluster

### Why a majority is enough

With three copies, a `quorum` write waits for two of them and a `quorum` read asks two. Any two
of three share at least one, so the read meets a copy that has the write, and its stamp shows
that it is the newest. In general, copies written plus copies read must be more than there are.

All nodes are equal, and any can coordinate a request. **The choice:** the usual alternative is
a leader that puts all writes in order, as Raft does. That makes conditional writes and
transactions possible, but writes stop while a new leader is elected, and all go through one
node. Since the last write wins, no common order is needed, and a request only has to reach
enough copies.

**When the network splits**, the side with a majority of the copies goes on. The other side
answers 503 to `quorum` requests rather than give answers that may be outdated. With `one`, it
answers anyway. In the terms of the [CAP theorem](https://en.wikipedia.org/wiki/CAP_theorem),
you choose per request.

### Why a read never goes back

A write that failed half-way may be on one of three copies. A read could then find it, and the
next, which asks the other two, could miss it. So if the copies differ, a `quorum` read first
writes the newest version to those that lack it, and only then answers. The next majority
includes one that has it. This idea is known from the ABD algorithm.

The cost is a second round between the nodes, but only when copies differ. It is also why a
write that got a 503 can still take effect: one copy may have it, and a read or a repair passes
it on.

### Why a later write wins although clocks differ

The coordinating node takes the timestamp from its clock, but never the same or a lower one
twice. Each copy answers a write with the timestamp of a newer version, if it has one. The
coordinator then moves its own clock value past that and writes again. Every acknowledged
`quorum` write shows in at least one of the answers, so a write that begins after it gets a
higher timestamp. A timestamp that you send yourself is never changed.

A stored timestamp more than an hour ahead is taken as sent by a client on purpose, and left
alone. If two timestamps are equal, a hash of the content decides, so that all copies choose
the same.

### Why searches ask several copies

Each copy has the whole collection and an index of its own. Two copies build their graphs
differently, so their hits can differ even when their data is the same. A `quorum` search:

1. Asks a majority for its best hits, with their stamps.
2. If the lists are equal, returns them. This is the usual case when nothing is being written.
3. If not, asks the same copies which version they have of each hit.
4. Repairs copies that are behind, and drops hits that were replaced or deleted. If there were
   any, it searches again, as they took the place of others. After four rounds, it returns the
   current ones that it has.

The cost is that a `quorum` search takes the work of two copies out of three. If your searches
may miss the latest writes, `read_consistency = "one"` needs only one, and gives more
throughput.

A scoped read tries nearby copies first. `local_quorum` reads and writes overlap
within one data center, and `each_quorum` reads and writes overlap with local
quorums in every data center. A global `quorum` is a majority across all copies
and can be disjoint from a local quorum. `local_one` uses one local copy where
available and can miss recent writes in the same way as `one`.

### How copies become equal again

A node that was down, or missed a write, is marked. Once it is back, a node with a complete
copy compares the two, and all copies are compared every hour in any case:

1. Both sides put their ids into 4,096 buckets by hash, and add up a hash of id and stamp in
   each.
2. Only the buckets with different sums are listed id by id.
3. The newer version of each row is copied, in both directions.

**The choice:** Cassandra keeps the missed writes as hints and compares with Merkle trees. Here
one level of sums is enough, because a collection is on one node as a whole and its ids and
stamps are quick to read. No extra list has to be kept while a node is down, for however long.
The cost is a pass over all ids for each comparison.

### Why deletes do not come back

A copy that was away during a delete still has the document. If the others forgot the delete,
the next comparison would spread the document again. Cassandra waits for a fixed time, ten days
by default, and counts on repairs being done by then.

Aster does not go by time alone. A copy may forget a delete only if, after the delete, it was
compared with **every** other copy, so that all of them have it. Ten minutes are added for
requests that are still under way and for clocks. While one copy is away, the deletes are
simply kept, so the cost is some space.

### Why collections can move while in use

Which nodes have a collection is written in a small record. Nodes change it by
[CASPaxos](https://arxiv.org/abs/1802.07000), a form of Paxos with a single value: a majority
of all nodes has to accept each change, so two changes cannot both win. This is the one place
where the cluster needs real agreement, and that is why creating a collection needs a majority
of the nodes while writing a document needs only a majority of its copies.

A move goes from the old copies to the new ones in two steps:

1. While copying, a write needs a majority of the old copies **and** of the new ones. `quorum`
   reads ask both.
2. When all the new ones are complete, the record is changed again, and copies that are no
   longer needed are dropped.

Each request carries the record that it was made for. A node with a later one refuses, and the
coordinator starts over with that. So the answers of two different sets are never mixed.

**Why whole collections:** a search has to ask every part of a collection, so splitting it
makes each search as slow as its slowest part. The cost is that a collection must fit on
one node. [Virtual nodes](cluster.md#virtual-nodes) are the choice against that: a collection is
divided by the hash of its ids into parts that are placed, copied and repaired like collections of
their own. All the guarantees above hold for each part, and so for each document.

### Why changing the number of virtual nodes preserves quorum writes

When the number of virtual nodes changes, Aster copies the collection into a new set of
parts. Every data request carries the layout generation its coordinator knows. Each
replica refuses requests older than the generation it knows.

| Generation | Head says | Writes go to | Reads and searches use |
| --- | --- | --- | --- |
| g | stable in L1 | L1 | L1 |
| g+1 | copying to L2 | L1 and L2 | L1 |
| g+2 | switched to L2 | L2 and L1 | L2 |
| Extra generation for an unsplit source | retiring its head | L2 and L1 | L2 |
| Next generation | L1 retired, cleaning up | L2 | L2 |
| Final generation | stable in L2 | L2 | L2 |

1. Aster creates the new parts and raises the generation of the old parts. This
   prevents a stale coordinator from completing an old-layout-only write once a quorum
   of replicas has learned the fence.
2. The worker exports each old part, teaching the generation to its replicas before
   they answer. The worker takes enough complete responses to intersect every
   possible global and data-center quorum that acknowledged writes before the fence. The worker copies each row with its original
   timestamp and version, including tombstones. Writes during the copy use the same
   version in both layouts.
3. At the switch, coordinators that still read L1 continue to get current results.
   A write in this phase may skip a copy of L1 after a quorum has either accepted
   the write or refused it because of the newer generation.
4. The worker raises L1's fence and waits for a quorum in every data center to learn it
   before ending dual writes. For an unsplit source, the head itself holds the old
   rows and uses an extra generation for this step.
5. The worker makes L2 the only layout, removes the old parts or cleans the unsplit
   head, and then marks the resize complete.

Each step changes the head only if its generation still matches, or can be safely
repeated. After a restart a worker resumes from the current head. Only a resize
still in the copying phase can be canceled. Requests at weaker consistency levels
can miss recent writes during a resize, just as they can during a replica move.

## What was chosen, and what it costs

| Choice | Gives | Costs |
| --- | --- | --- |
| New vectors are compared directly | Writes are searchable at once | Slower searches right after many writes |
| Immutable segments and views | Readers never wait, stable results | Space for old versions until a merge |
| Last write wins | No locks, no leader, safe repeats | No transactions; clocks matter |
| `every_ms` by default | Fast writes | About 5 ms of writes in a power failure |
| Quorums, no leader | Goes on when a node fails | 503 without a majority; more work per search |
| Paxos only for the records | Safe moves, cheap writes | Schema changes need a majority of all nodes |

## Where to find it in the code

| Topic | Files |
| --- | --- |
| Log, group commit | [`wal.h`](../aster/storage/wal.h), [`db_write.cc`](../aster/db/db_write.cc) |
| Memtable, views, masks | [`concurrent_memtable.h`](../aster/storage/concurrent_memtable.h), [`db_impl.h`](../aster/db/db_impl.h), [`db_read.cc`](../aster/db/db_read.cc) |
| Flush, merge, recovery | [`db_maintenance.cc`](../aster/db/db_maintenance.cc), [`db_files.cc`](../aster/db/db_files.cc) |
| Quorums, read repair, search | [`coordinator.cc`](../aster/cluster/coordinator.cc) |
| Comparing copies, moves, agreement | [`repair.cc`](../aster/cluster/repair.cc), [`schema.cc`](../aster/cluster/schema.cc) |

More on the index and its life cycle is in [indexing](indexing.md), and on the files in
[SSTable format](sstable-format.md).

## How this is checked

- [TLA+ models](../tla/README.md) of flushing, merging, crashes and replication.
- `db_model_test` compares random operations and restarts with a simple map, for several
  metrics and encodings.
- `db_concurrency_test` reads and searches while others write, flush and merge.
- A cluster has [tests of its own](cluster.md#how-this-is-checked).
