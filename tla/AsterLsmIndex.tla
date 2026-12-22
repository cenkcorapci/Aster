-------------------------- MODULE AsterLsmIndex --------------------------
(***************************************************************************)
(* Single-node indexing lifecycle of Aster (docs/indexing.md, sections     *)
(* 4-6): WAL -> memtable -> immutable segment -> asynchronous HNSW build   *)
(* -> compaction, with crash/recovery.                                     *)
(*                                                                         *)
(* Abstraction choices:                                                    *)
(*   - Vector payloads are irrelevant to lifecycle correctness, so a row   *)
(*     version is identified by its unique, monotonically increasing       *)
(*     write timestamp `ts` (ts = 0 means "no row"). LWW = max ts.         *)
(*   - The HNSW graph itself is abstracted to the per-segment build state  *)
(*     PENDING -> BUILDING -> READY. Search must be complete in *every*    *)
(*     state (rows are searchable by exact scan until the graph is READY), *)
(*     so the invariants quantify over all segment states.                 *)
(*                                                                         *)
(* M2-T04 wiring (aster/storage/segment.{h,cc}, aster/db/db.cc) maps 1:1:  *)
(*   Flush / Compact*     -> segment born PENDING (exact index only)       *)
(*   StartBuild           -> TryBeginIndexBuild  (PENDING -> BUILDING)     *)
(*   FinishBuild          -> CompleteIndexBuild  (BUILDING -> READY)       *)
(*   AbortBuild           -> AbortIndexBuild     (BUILDING -> PENDING)     *)
(*   CrashRecover         -> open: missing/partial .hnsw stays PENDING;    *)
(*                           in-flight BUILDING restarts as PENDING        *)
(* SearchCompleteness already covers exact-until-READY: CandidateRows      *)
(* ignores SegState, matching Search() falling back to exact until READY.  *)
(*                                                                         *)
(* v1.1 concurrency (aster/db/db.cc): readers and writers no longer wait   *)
(* for flush or compaction I/O, so each of those is now several steps:     *)
(*   Rotate         -> RotateMemtable: freeze memtable + its WAL files     *)
(*   InstallFlush   -> FlushFrozen: segment replaces the frozen memtable   *)
(*                     in the published read view (one atomic swap)         *)
(*   Publish        -> PublishManifest: the durable segment list           *)
(*   DropOldWal     -> delete rotated WAL files, only after Publish        *)
(*   StartCompact*  -> pick inputs, merge off-lock from immutable segments *)
(*   FinishCompact  -> swap inputs for the output in the read view         *)
(*   BeginRead/EndRead -> a search holds one read view for its whole run   *)
(*                                                                         *)
(* Checked properties (see AsterLsmIndex.cfg):                             *)
(*   SearchCompleteness : what search observes == exactly the acked state, *)
(*                        at all times: through flush, build, partial and  *)
(*                        full compaction, and crash recovery.             *)
(*   NoResurrection     : an acked delete never becomes visible again.     *)
(*   WalTruncationSafe  : replaying the WAL over the segments always       *)
(*                        reconstructs the memtable (crash = no data loss).*)
(*   SnapshotReadSafe   : a search that holds an old read view still sees  *)
(*                        every write acked before the search began.        *)
(*   EventuallyAllIndexed (liveness): every segment's graph build          *)
(*                        eventually completes.                            *)
(*                                                                         *)
(* Two deliberately buggy variants are included and disabled. Enabling     *)
(* StartCompactPartialDropTombstones in Next makes TLC produce the classic *)
(* LSM "tombstone purged too early -> old version resurrects"              *)
(* counterexample; DropOldWalBeforePublish loses acked writes on a crash.  *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
  Keys,         \* e.g. {"k1", "k2"}
  MaxWrites,    \* bound on the number of client writes (state space bound)
  MaxSegments,  \* bound on live segments (backpressure on InstallFlush)
  MaxFrozen,    \* bound on frozen memtables awaiting flush (write stall)
  ModelReads,   \* TRUE: also model a search holding a read view. It only
                \*   observes, so FALSE loses nothing for other properties.
  ModelBuilds,  \* TRUE: also model graph builds. No safety property reads the
                \*   build state, so FALSE only removes duplicate states.
  MaxCrashes,   \* bound on crashes (liveness assumes finitely many faults)
  MaxAborts     \* bound on BUILDING->PENDING aborts (same liveness reason)

NoRow == [ts |-> 0, tomb |-> FALSE]

VARIABLES
  clock,    \* logical write clock; each write gets a fresh ts
  wal,      \* log of the active memtable: sequence of [key, ts, tomb]
  mem,      \* active memtable: [Keys -> row], row = [ts, tomb]
  frozen,   \* memtables sealed by Rotate, oldest first: [rows, wal]
  oldWals,  \* rotated logs whose rows are already in a segment, not yet
            \*   deleted: [wal, published]
  segs,     \* live segments in the read view: [rows, state]
  manifest, \* last published durable segment list (survives a crash)
  comp,     \* the in-flight compaction, or NoComp
  acked,    \* per key, the newest acknowledged write: [Keys -> row]
  snap,     \* the read view held by an in-flight search, or NoSnap
  crashes,  \* number of crashes so far
  aborts    \* number of index-build aborts so far

vars == <<clock, wal, mem, frozen, oldWals, segs, manifest, comp, acked,
          snap, crashes, aborts>>

SegStates == {"PENDING", "BUILDING", "READY"}

Rows == [ts : 0..MaxWrites, tomb : BOOLEAN]
RowMap == [Keys -> Rows]
Log == Seq([key : Keys, ts : 1..MaxWrites, tomb : BOOLEAN])

EmptyMem == [k \in Keys |-> NoRow]
NoComp == [active |-> FALSE, inputs |-> {}, out |-> EmptyMem]
NoSnap == [active |-> FALSE, live |-> FALSE, mem |-> EmptyMem,
           sealed |-> EmptyMem, acked |-> EmptyMem]

TypeOK ==
  /\ clock \in 0..MaxWrites
  /\ wal \in Log
  /\ mem \in RowMap
  /\ frozen \in Seq([rows : RowMap, wal : Log])
  /\ Len(frozen) <= MaxFrozen
  /\ oldWals \in Seq([wal : Log, published : BOOLEAN])
  /\ segs \in Seq([rows : RowMap, state : SegStates])
  /\ manifest \in Seq([rows : RowMap, state : SegStates])
  /\ comp \in [active : BOOLEAN, inputs : SUBSET (1..MaxSegments),
               out : RowMap]
  /\ acked \in RowMap
  /\ snap \in [active : BOOLEAN, live : BOOLEAN, mem : RowMap,
               sealed : RowMap, acked : RowMap]
  /\ crashes \in 0..MaxCrashes
  /\ aborts \in 0..MaxAborts

Newest(S) == CHOOSE r \in S : \A r2 \in S : r.ts >= r2.ts

(***************************************************************************)
(* What a search observes: the LWW-newest version of a key across the      *)
(* active memtable, every frozen memtable and all segments, in any build   *)
(* state (docs/indexing.md 4.2).                                           *)
(***************************************************************************)
SealedRows(k) ==
  {frozen[i].rows[k] : i \in DOMAIN frozen}
    \cup {segs[i].rows[k] : i \in DOMAIN segs}

CandidateRows(k) == {mem[k]} \cup SealedRows(k)

NewestRow(k) == Newest(CandidateRows(k))

\* Observable value of a row: a live ts, or 0 = absent (deleted/never seen).
Obs(r) == IF r.ts = 0 \/ r.tomb THEN 0 ELSE r.ts

(***************************************************************************)
(* Actions                                                                 *)
(***************************************************************************)

\* Client upsert or delete: WAL append, memtable apply, immediate ack.
\* (Graph work never blocks the ack: docs/indexing.md rule 4.1-1.)
\* A search that still references the active memtable sees the new row.
WriteOp(k, tomb) ==
  /\ clock < MaxWrites
  /\ clock' = clock + 1
  /\ LET r == [ts |-> clock + 1, tomb |-> tomb] IN
       /\ wal' = Append(wal, [key |-> k, ts |-> r.ts, tomb |-> tomb])
       /\ mem' = [mem EXCEPT ![k] = r]        \* fresh ts is always newest
       /\ acked' = [acked EXCEPT ![k] = r]
       /\ snap' = IF snap.active /\ snap.live
                  THEN [snap EXCEPT !.mem[k] = r] ELSE snap
  /\ UNCHANGED <<frozen, oldWals, segs, manifest, comp, crashes, aborts>>

Upsert(k) == WriteOp(k, FALSE)
Delete(k) == WriteOp(k, TRUE)

\* Freeze the memtable together with the log files that back it. Writers
\* continue in a fresh memtable + WAL while the frozen one is persisted.
Rotate ==
  /\ \E k \in Keys : mem[k].ts > 0
  /\ Len(frozen) < MaxFrozen
  /\ frozen' = Append(frozen, [rows |-> mem, wal |-> wal])
  /\ mem' = EmptyMem
  /\ wal' = <<>>
  /\ snap' = [snap EXCEPT !.live = FALSE]
  /\ UNCHANGED <<clock, oldWals, segs, manifest, comp, acked, crashes,
                 aborts>>

\* The oldest frozen memtable becomes an immutable PENDING segment. One view
\* swap removes the memtable and adds the segment, so no read misses it. Its
\* log stays on disk until the manifest names the segment.
InstallFlush ==
  /\ Len(frozen) > 0
  /\ Len(segs) < MaxSegments
  /\ segs' = Append(segs, [rows |-> frozen[1].rows, state |-> "PENDING"])
  /\ oldWals' = Append(oldWals, [wal |-> frozen[1].wal, published |-> FALSE])
  /\ frozen' = Tail(frozen)
  /\ UNCHANGED <<clock, wal, mem, manifest, comp, acked, snap, crashes,
                 aborts>>

\* Publish the current segment list (write temp + rename).
Publish ==
  /\ \/ manifest # segs
     \/ \E i \in DOMAIN oldWals : ~oldWals[i].published
  /\ manifest' = segs
  /\ oldWals' = [i \in DOMAIN oldWals |->
                   [oldWals[i] EXCEPT !.published = TRUE]]
  /\ UNCHANGED <<clock, wal, mem, frozen, segs, comp, acked, snap, crashes,
                 aborts>>

\* A rotated log is redundant once a manifest covers its segment.
DropOldWal ==
  /\ Len(oldWals) > 0
  /\ oldWals[1].published
  /\ oldWals' = Tail(oldWals)
  /\ UNCHANGED <<clock, wal, mem, frozen, segs, manifest, comp, acked, snap,
                 crashes, aborts>>

\* BUGGY VARIANT (not in Next): deleting the log before the manifest names
\* the segment. TLC violates WalTruncationSafe: a crash in between loses the
\* segment (an orphan file) and the log that could rebuild it.
DropOldWalBeforePublish ==
  /\ Len(oldWals) > 0
  /\ oldWals' = Tail(oldWals)
  /\ UNCHANGED <<clock, wal, mem, frozen, segs, manifest, comp, acked, snap,
                 crashes, aborts>>

\* Asynchronous HNSW build (the index-build thread pool).
StartBuild ==
  \E i \in DOMAIN segs :
    /\ ModelBuilds
    /\ segs[i].state = "PENDING"
    /\ segs' = [segs EXCEPT ![i].state = "BUILDING"]
    /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, manifest, comp, acked,
                   snap, crashes, aborts>>

FinishBuild ==
  \E i \in DOMAIN segs :
    /\ segs[i].state = "BUILDING"
    /\ segs' = [segs EXCEPT ![i].state = "READY"]
    /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, manifest, comp, acked,
                   snap, crashes, aborts>>

\* M2-T04 AbortIndexBuild: persist failure / abandon mid-build returns the
\* segment to PENDING (exact search uninterrupted). Bounded like crashes so
\* EventuallyAllIndexed remains checkable.
AbortBuild ==
  /\ aborts < MaxAborts
  /\ \E i \in DOMAIN segs :
       /\ segs[i].state = "BUILDING"
       /\ segs' = [segs EXCEPT ![i].state = "PENDING"]
       /\ aborts' = aborts + 1
       /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, manifest, comp,
                      acked, snap, crashes>>

\* LWW merge of the segments at positions I.
MergeSegs(I) == [k \in Keys |-> Newest({segs[i].rows[k] : i \in I})]
Purge(rows) == [k \in Keys |-> IF rows[k].tomb THEN NoRow ELSE rows[k]]

\* Compaction merges immutable inputs outside the lock, so writes, rotations,
\* flushes and builds interleave between Start and Finish. Flushes only append
\* to segs and there is one compaction at a time, so input positions stay
\* valid until FinishCompact.
\*
\* Partial compaction KEEPS tombstones (an older version of the key may live
\* in a segment outside the input set, so purging here would resurrect it --
\* docs/indexing.md section 5).
StartCompactPartial ==
  /\ ~comp.active
  /\ \E i, j \in DOMAIN segs :
       /\ i < j
       /\ comp' = [active |-> TRUE, inputs |-> {i, j},
                   out |-> MergeSegs({i, j})]
  /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, segs, manifest, acked,
                 snap, crashes, aborts>>

\* Full compaction: every segment live at Start participates, so tombstones
\* can be purged safely. Memtable rows, and hence segments flushed while the
\* merge runs, are strictly newer than the inputs.
StartCompactFull ==
  /\ ~comp.active
  /\ Len(segs) >= 2
  /\ comp' = [active |-> TRUE, inputs |-> DOMAIN segs,
              out |-> Purge(MergeSegs(DOMAIN segs))]
  /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, segs, manifest, acked,
                 snap, crashes, aborts>>

\* BUGGY VARIANT (not in Next): partial compaction that also purges
\* tombstones. Add it to Next and TLC violates NoResurrection: a tombstone
\* in an input that shadows a live row in a segment outside the inputs gets
\* purged, and the old row becomes visible again.
StartCompactPartialDropTombstones ==
  /\ ~comp.active
  /\ \E i, j \in DOMAIN segs :
       /\ i < j
       /\ comp' = [active |-> TRUE, inputs |-> {i, j},
                   out |-> Purge(MergeSegs({i, j}))]
  /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, segs, manifest, acked,
                 snap, crashes, aborts>>

\* Swap the inputs for the output in one view update. Input files are
\* deleted only after the next Publish, so the old manifest stays loadable.
FinishCompact ==
  /\ comp.active
  /\ LET first == CHOOSE i \in comp.inputs : \A j \in comp.inputs : i <= j
         merged == [rows |-> comp.out, state |-> "PENDING"]
         Keep(i) == i \notin comp.inputs
         before == SelectSeq([i \in 1..(first - 1) |-> i], Keep)
         after == SelectSeq([i \in 1..(Len(segs) - first) |-> i + first],
                            Keep)
     IN segs' = [i \in DOMAIN before |-> segs[before[i]]]
                  \o << merged >>
                  \o [i \in DOMAIN after |-> segs[after[i]]]
  /\ comp' = NoComp
  /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, manifest, acked, snap,
                 crashes, aborts>>

\* A search copies the read view once and uses it until it returns. Sealed
\* rows never change, so only their newest version per key matters; the
\* active memtable is held by reference and keeps receiving writes until it
\* is rotated out.
BeginRead ==
  /\ ModelReads
  /\ ~snap.active
  /\ snap' = [active |-> TRUE, live |-> TRUE, mem |-> mem,
              sealed |-> [k \in Keys |-> Newest({NoRow} \cup SealedRows(k))],
              acked |-> acked]
  /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, segs, manifest, comp,
                 acked, crashes, aborts>>

EndRead ==
  /\ snap.active
  /\ snap' = NoSnap
  /\ UNCHANGED <<clock, wal, mem, frozen, oldWals, segs, manifest, comp,
                 acked, crashes, aborts>>

\* Crash + recovery in one atomic step: every memtable is lost and rebuilt by
\* replaying all logs still on disk, oldest first; the segment list is the
\* last published manifest (anything newer is an orphan file); in-flight
\* graph builds and compactions restart from scratch. The replayed logs all
\* back the recovered memtable until it is flushed again.
\* (Modeling recovery atomically is sound because a recovering node serves
\* no reads; splitting it adds only unreachable intermediate states.)
RECURSIVE Concat(_)
Concat(ss) == IF ss = <<>> THEN <<>> ELSE Head(ss) \o Concat(Tail(ss))

LogsOnDisk ==
  Concat([i \in DOMAIN oldWals |-> oldWals[i].wal])
    \o Concat([i \in DOMAIN frozen |-> frozen[i].wal])
    \o wal

Replay(log) ==
  [k \in Keys |->
     LET recs == {n \in DOMAIN log : log[n].key = k} IN
     IF recs = {} THEN NoRow
     ELSE LET last == CHOOSE n \in recs : \A m \in recs :
                        log[n].ts >= log[m].ts
          IN [ts |-> log[last].ts, tomb |-> log[last].tomb]]

CrashRecover ==
  /\ crashes < MaxCrashes
  /\ crashes' = crashes + 1
  /\ mem' = Replay(LogsOnDisk)
  /\ wal' = LogsOnDisk
  /\ frozen' = <<>>
  /\ oldWals' = <<>>
  /\ comp' = NoComp
  /\ snap' = NoSnap
  /\ segs' = [i \in DOMAIN manifest |->
                IF manifest[i].state = "BUILDING"
                THEN [manifest[i] EXCEPT !.state = "PENDING"]
                ELSE manifest[i]]
  /\ UNCHANGED <<clock, manifest, acked, aborts>>

Init ==
  /\ clock = 0
  /\ wal = <<>>
  /\ mem = EmptyMem
  /\ frozen = <<>>
  /\ oldWals = <<>>
  /\ segs = <<>>
  /\ manifest = <<>>
  /\ comp = NoComp
  /\ acked = EmptyMem
  /\ snap = NoSnap
  /\ crashes = 0
  /\ aborts = 0

Next ==
  \/ \E k \in Keys : Upsert(k)
  \/ \E k \in Keys : Delete(k)
  \/ Rotate
  \/ InstallFlush
  \/ Publish
  \/ DropOldWal
  \/ StartBuild
  \/ FinishBuild
  \/ AbortBuild
  \/ StartCompactPartial
  \/ StartCompactFull
  \/ FinishCompact
  \/ BeginRead
  \/ EndRead
  \/ CrashRecover

\* Fairness: flushes, publication, builds and a compaction that has started
\* eventually finish; writes, starting a compaction, reads, crashes, and
\* aborts are never forced.
Fairness ==
  /\ WF_vars(Rotate)
  /\ WF_vars(InstallFlush)
  /\ WF_vars(Publish)
  /\ WF_vars(DropOldWal)
  /\ WF_vars(StartBuild)
  /\ WF_vars(FinishBuild)
  /\ WF_vars(FinishCompact)

Spec == Init /\ [][Next]_vars /\ Fairness

\* Without fairness: enough for the invariants and much cheaper to explore.
SafetySpec == Init /\ [][Next]_vars

(***************************************************************************)
(* Safety properties                                                       *)
(***************************************************************************)

\* P2 (docs/indexing.md section 9): search observes exactly the acked
\* per-key state in every reachable state -- including mid-build,
\* mid-compaction and immediately after crash recovery.
SearchCompleteness ==
  \A k \in Keys : Obs(NewestRow(k)) = Obs(acked[k])

\* P3: an acked delete is never visible.
NoResurrection ==
  \A k \in Keys : acked[k].tomb => Obs(NewestRow(k)) = 0

\* P1: the logs + published segments alone (i.e. after losing every memtable
\* and any segment the manifest does not name) still reconstruct the acked
\* state -- this is what makes log deletion after a flush, file deletion after
\* a compaction, and crash recovery safe.
NewestDurableRow(k) ==
  Newest({Replay(LogsOnDisk)[k]}
           \cup {manifest[i].rows[k] : i \in DOMAIN manifest})

WalTruncationSafe ==
  \A k \in Keys : Obs(NewestDurableRow(k)) = Obs(acked[k])

\* A search never misses a write (or delete) that was acked before it began,
\* no matter how many rotations, flushes and compactions happen while it
\* runs. It may additionally see writes that raced with it. An acked delete
\* whose tombstone a full compaction already purged reads as "no row".
SnapshotReadSafe ==
  snap.active =>
    \A k \in Keys :
      LET seen == Newest({snap.mem[k], snap.sealed[k]}) IN
        \/ seen.ts >= snap.acked[k].ts
        \/ snap.acked[k].tomb /\ Obs(seen) = 0

(***************************************************************************)
(* Liveness: every segment eventually gets its graph built (assuming       *)
(* finitely many crashes and aborts: MaxCrashes / MaxAborts).              *)
(***************************************************************************)
EventuallyAllIndexed ==
  <>[](\A i \in DOMAIN segs : segs[i].state = "READY")

===========================================================================
