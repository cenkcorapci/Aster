# Aster TLA+ specifications

Formal specifications of the parts of Aster where subtle bugs live: the
indexing lifecycle (flush, asynchronous HNSW build, compaction, crash
recovery) and the distributed replication protocol. Written and
model-checked **before** implementation; they are normative — code that
changes these semantics must change the spec first, and the change must
still pass TLC.

The prose companion is [`docs/indexing.md`](../docs/indexing.md); its
section 9 maps properties P1–P6 to the definitions here.

## Status

The completed safety checks below ran without errors within their listed bounds. The index
and replication models cover the
states of an index, `PENDING → BUILDING → READY`, and a build that is given up
(`AbortBuild`, at most `MaxAborts` times), not only one that a crash ends. Replication needs
no actions for this: which state a segment is in stays inside `AsterLsmIndex`.

Changes to the coordinator, hinted handoff or repair must extend
`AsterReplication` and pass TLC before the code changes.

## The cluster of `aster serve`

Two more specs describe what [`docs/cluster.md`](../docs/cluster.md) promises and `aster/cluster`
does. `AsterReplication` covers the C++ `Coordinator` in `aster/distributed`, which is a different
protocol.

- **`AsterCluster.tla`** — one collection whose copies move between nodes while it is written and
  read, with lost messages, restarts and wiped disks. A record of who has copies is changed in
  two steps, and each request carries the one it was made for. Checked: a quorum read never
  misses an acknowledged write, before, during or after any move.
- **`AsterTombstones.tla`** — when a copy may forget a delete. Checked: an older version never
  comes back, however long another copy was away.

| Config | Scenario | Distinct states |
| --- | --- | --- |
| `AsterClusterGrow.cfg` | From one copy to three | 1.64 million |
| `AsterClusterShrink.cfg` | From three copies to one | 6.13 million |
| `AsterClusterReplace.cfg` | One node takes the place of another | 2.19 million |
| `AsterClusterGiveUp.cfg` | A replacement that is given up | 3.72 million |
| `AsterClusterRetry.cfg` | From one copy to three, given up once | 5.84 million |
| `AsterClusterWipe.cfg` | A node loses its disk | 0.53 million |
| `AsterTombstones.cfg` | Deletes, merges and repairs | 0.80 million |
| `AsterTombstonesExpiry.cfg` | The same with rows that expire | 0.67 million |

All finished without an error on 2026-12-29. Leaving out any of the rules that the comments in
the specs name produces a counterexample: writing to the new copies only, reading from old copies
only, ending a move before the new copies are complete, trusting a wiped disk, or counting an expiring row as a delete only once it has expired.

```bash
for c in Grow Shrink Replace Wipe GiveUp Retry; do
  java -XX:+UseParallelGC -jar tla2tools.jar -workers auto -config AsterCluster$c.cfg AsterCluster.tla
done
java -XX:+UseParallelGC -jar tla2tools.jar -workers auto AsterTombstones.tla
java -XX:+UseParallelGC -jar tla2tools.jar -workers auto -config AsterTombstonesExpiry.cfg AsterTombstones.tla
```

## Voter changes and virtual-node resizing

- [AsterMembership.tla](AsterMembership.tla) models a topology record and a
  collection record across a voter change, settle pass, and disk wipe.
  `OneHistory` checks that any two chosen values of the same record belong to a
  single history. `VotesWithinEpoch` checks that an acceptor knows the epoch
  in which it votes.
- [AsterResize.tla](AsterResize.tla) models copying one row between two
  virtual-node layouts while reads, writes, and resize workers overlap.
  `ReadsSeeAckedWrites` checks that a successful quorum read sees the newest
  row version acknowledged before it began, or a later version.
  `StableIsComplete` checks the same property for every read quorum of a
  stable layout. A tombstone is another row version in this model.

| Config | Scenario | Distinct states |
| --- | --- | ---: |
| `AsterMembershipQuick.cfg` | Three nodes, a voter removal, two collection proposals | 20,159 |
| `AsterMembershipLateUnacked.cfg` | Three voters, a disk wipe, late requests from expired proposals | 74,396 |
| `AsterResizeCluster.cfg` | Three replicas, two workers, one write | 4,527,095 |
| `AsterResizeServer.cfg` | One replica, two workers, two writes | 104,076 |
| `AsterResizeStamp.cfg` | One replica, two workers and two writes with independent timestamp ordering | 1,355,403 |
| `AsterResizeUnsplit.cfg` | Three replicas, one worker, split from the head collection | 1,266,625 |
| `AsterResizeUnsplitWorkers.cfg` | Two replicas, two workers, split from the head collection | 450,489 |

Run these safety checks from `tla/`:

```bash
for scenario in Quick LateUnacked; do
  java -XX:+UseParallelGC -jar tla2tools.jar -config "AsterMembership$scenario.cfg" AsterMembership.tla
done
for scenario in Cluster Server Stamp Unsplit UnsplitWorkers; do
  java -XX:+UseParallelGC -jar tla2tools.jar -config "AsterResize$scenario.cfg" AsterResize.tla
done
```

The membership model bounds the number of proposals, settle passes and disk wipes.
It abstracts gossip and placement away from the durable vote protocol. Its disk
takeover rule waits for enough replies to intersect every relevant voter majority
and lets proposals that counted an old incarnation's promises expire.

The resize model bounds writes, resizes and cancels. It abstracts the input to
one row and each layout to the part containing that row. Retirement needs fence
coverage on the old replicas before the head can publish a stable layout.
Resizing and replica movement together, tombstone expiration during a resize,
and consistency levels other than quorum are outside these bounds.

The targeted counterexample configurations disable a rule or select a weaker
protocol variant. See [membership findings](membership-findings.md) and
[resize findings](resize-findings.md) for the scenarios and code requirements.
The `Progress` configs use a violation of `NoProgress` as a witness that one
schedule succeeds. They do not prove liveness under arbitrary scheduling.

## The two specs of storage and how they compose

```mermaid
flowchart LR
    subgraph AsterReplication.tla
        K[Coordinator writes<br/>CL = ONE / QUORUM / ALL] --> R1[replica store n1]
        K --> R2[replica store n2]
        K --> R3[replica store n3]
        R1 <-. anti-entropy repair .-> R2 <-.-> R3
    end
    subgraph AsterLsmIndex.tla
        R1 === D["WAL → memtable → segments<br/>→ HNSW build → compaction<br/>→ crash recovery"]
    end
```

- **`AsterLsmIndex.tla`** — one node. Proves that *what search observes*
  (LWW-newest row across memtable + all segments, in every index build
  state) always equals *what was acknowledged*, through flush, partial and
  full compaction, WAL truncation, and crash recovery.
- **`AsterReplication.tla`** — one replica set. Abstracts each node's
  engine to its LWW row store — which is exactly the abstraction the first
  spec justifies — and proves consistency-level guarantees and convergence
  over asynchronous, lossy replication.

This layering is deliberate: composing "per-node search ≡ per-node store"
(spec 1) with "stores converge / quorums intersect" (spec 2) yields the
end-to-end claims about distributed search in `docs/indexing.md` §8.4.

### Modeling notes (what is abstracted and why it is sound)

| Real system | Model | Why sound |
| --- | --- | --- |
| Vector payloads | Row version = unique write timestamp | Lifecycle correctness is independent of vector contents; recall is a statistical property checked by CI, not TLC (P7) |
| HNSW graph per segment | Build state machine `PENDING → BUILDING → READY` (+ `AbortBuild`) | Rows are searchable by exact scan before `READY`; invariants quantify over *all* states, so "graph not built yet" can never hide a row |
| Crash + WAL replay + restart | One atomic `CrashRecover` step | A recovering node serves no reads, so intermediate recovery states are externally unobservable |
| Merkle-tree repair | Per-key `Repair` action adopting the LWW max | Any correct anti-entropy converges replica pairs to LWW max per key; the mechanism is irrelevant to the protocol guarantees |
| Ring / vnodes | Single replica set (RF = N) | Placement and coverage are deterministic functions tested in `aster/distributed/ring_test.cc`; the replication protocol is identical inside every range |

### Db ↔ AsterLsmIndex action map

Readers hold one published view for the whole search. Flush and compaction
I/O run outside that view, so each is several steps.

| Code (`SegState` / Db) | TLA+ action | Notes |
| --- | --- | --- |
| Freeze the active memtable and rotate its WAL | `Rotate` | Writes continue on a new memtable |
| Frozen memtable becomes a segment in the read view | `InstallFlush` | Segment starts `PENDING`; exact search from birth |
| Durable segment list published | `Publish` | Manifest survives a crash |
| Rotated WAL deleted after publish | `DropOldWal` | Deleting it earlier loses acked writes |
| Compaction picks inputs and merges off-lock | `StartCompactPartial`, `StartCompactFull` | Immutable inputs; writers keep going |
| Merged segment replaces its inputs in the read view | `FinishCompact` | Output starts `PENDING` |
| `TryBeginIndexBuild` | `StartBuild` | `PENDING → BUILDING` |
| `CompleteIndexBuild` | `FinishBuild` | `BUILDING → READY` (graph optional on Tiny) |
| `AbortIndexBuild` | `AbortBuild` | `BUILDING → PENDING`; bounded by `MaxAborts` |
| Open: missing `.hnsw` / crash mid-build | `CrashRecover` | In-flight `BUILDING` resets to `PENDING` |
| `Search` holds one read view | `BeginRead`, `EndRead` | `SnapshotReadSafe` |
| `Search` exact until READY, then HNSW | `CandidateRows` / `SearchCompleteness` | Observation ignores SegState |

`AsterReplication` needs no SegState actions: graphs are not replicated;
quorum search merges LWW row stores that AsterLsmIndex already equates to
search under every SegState.

## Checked properties

| Property | Spec | Meaning (docs/indexing.md §9) |
| --- | --- | --- |
| `SearchCompleteness` | LsmIndex | P2: search sees exactly the acked state at all times |
| `NoResurrection` | LsmIndex | P3: an acked delete never becomes visible again |
| `WalTruncationSafe` | LsmIndex | P1: WAL + segments alone reconstruct the acked state (crash-safe) |
| `SnapshotReadSafe` | LsmIndex | a search that holds an old read view still sees every write acked before it began |
| `EventuallyAllIndexed` | LsmIndex | liveness: every segment's graph build completes |
| `QuorumReadConsistent` | Replication | P5: `W+R > N` ⇒ quorum reads/searches return the latest acked write |
| `NoResurrectionQuorum` | Replication | P3 distributed: quorum-acked deletes are invisible to quorum searches |
| `AckedWriteSomewhere` | Replication | P1 distributed: acked writes survive message loss |
| `EventualConsistency` | Replication | P4: replicas converge (⇒ searches converge) |

### Try breaking it

`AsterLsmIndex.tla` ships a deliberately buggy action,
`CompactPartialDropTombstones` (purging tombstones in a compaction that
does not cover all segments). Add it to `Next` and TLC produces the
classic LSM resurrection counterexample in seconds:

```
upsert k (ts1) → flush            \* segment 1 holds live k@1
delete k (ts2) → flush            \* segment 2 holds tombstone k@2
partial-compact segments {2,3}    \* tombstone purged "for space"
search k → returns k@1            \* NoResurrection violated
```

This is why `CompactSegments(..., drop_tombstones)` in
`aster/storage/segment.h` only allows purging in full compactions.

## Running the model checker

Requires Java 11+ (`tla2tools.jar` is downloaded on first run):

```bash
cd tla
curl -LO https://github.com/tlaplus/tlaplus/releases/latest/download/tla2tools.jar
java -XX:+UseParallelGC -jar tla2tools.jar -workers auto -config AsterLsmIndex.cfg AsterLsmIndex.tla
java -XX:+UseParallelGC -jar tla2tools.jar -workers auto -config AsterLsmIndexReads.cfg AsterLsmIndex.tla
java -XX:+UseParallelGC -jar tla2tools.jar -workers auto -config AsterLsmIndexCrash.cfg AsterLsmIndex.tla
java -XX:+UseParallelGC -jar tla2tools.jar -workers auto AsterReplication.tla
```

`AsterLsmIndex.cfg` checks safety and liveness. The Reads and Crash configs
use `SafetySpec` so a held read view, or a crash, can be explored without
the build-liveness obligation. On 2026-12-22 those four checks finished
with no error: 193104, 199628, 206204, and 37081 distinct states. The
bounds are small but sufficient: every interesting interleaving class
(write vs. flush vs. build vs. abort vs. compaction vs. crash vs. a held
read view; stale delivery vs. loss vs. repair vs. quorum choice) occurs
within them. Increase constants in the `.cfg` files for more confidence;
state count grows roughly exponentially in `MaxWrites`.

## Keeping specs and code in sync

- `aster/storage/storage_test.cc` and `aster/db/db_test.cc` pin the same
  scenarios the specs check (LWW merge, tombstone purge rules, delete
  visibility through segment indexes, SegState PENDING→READY).
- `aster/qa/cluster_fuzz.py` kills, freezes and wipes the nodes of a real cluster. An anomaly
  it finds should be reproduced (or refuted) in these models before the fix ships.
- CI does not run TLC. Run the commands above by hand after a change under `tla/`,
  or to the lifecycle code in `aster/storage`, `aster/db`, `aster/cluster` or
  `aster/distributed/replication.*`.
