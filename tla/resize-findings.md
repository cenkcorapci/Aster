# Resize model findings

These TLC counterexamples describe how the original resize protocol can lose
acknowledged writes or deletes. The corrected model passes the bounded safety
checks listed in [the model guide](README.md#voter-changes-and-virtual-node-resizing).
The original generations are g for stable L1, g+1 for copying, g+2 for switched
and g+3 for stable L2. Findings 1 to 3 concern clusters. The remaining findings
include cases that can occur on a single server.

## 1. One refusal does not retire L1 (section 4, "a refusal by the fence counts as done")
Config `AsterResizeNoRefusalQuorum` uses three copies.
1. Resize runs up to "switched". L1's record is set to g+3; only copy c1 has learned it.
2. A write at g+2 is taken by L2 on a quorum. In L1, c1 refuses. The head still says g+2,
   so the write is acknowledged. c2 and c3 never got it in L1.
3. A reader that still believes g+1 reads L1 from c2 and c3, which do not know the fence.
   It misses the write.

Correction: L1 counts as done when a quorum of its copies each took the write or refused
it by the fence. In ClusterCatalog::WriteRows count a fence refusal as an answer, and
return kAborted only when acks and refusals together meet the level. Reading the head
again is then not needed for this.

## 2. Retired in the record is not retired at the copies (steps 5 and 6)
Config `AsterResizeNoRetireKnown` uses two copies. The record of L1 says g+3, no copy
has learned it, the head goes to g+3, a write goes to L2 only, a reader at g+1 is admitted
by L1 and misses it. A majority of the VOTERS knowing the record does not help: the copies
are other nodes.

Correction: between steps 5 and 6 the worker makes Quota(replicas) copies of every L1 part
learn the record (any request with the record does), as step 3 does for its fence.

## 3. The unsplit layout has no step in which it is retired ("this is step 6")
Config `AsterResizeNoRetired` uses two copies and keeps L1 in the head
collection. The change that raises the fence (g+3) also ends writes to L1,
so a stale reader may still reach old copies while writes go only to L2.

Correction: for L1 = the unsplit layout one more generation. resize_phase 3 = retired:
g+2 switched -> g+3 retired (requests as in "switched") -> Quota copies of the head learn
g+3 -> g+4 stable L2. Checked: AsterResizeUnsplit, AsterResizeUnsplitWorkers.

## 4. The two layouts must get the same stamp (nothing in the design says so)
ClusterCatalog::WriteRows replaces the stamp of rows that the server stamped (`options.now`)
on every call, and raises it when a copy has a newer one. Two calls, two stamps.
Config AsterResizeNoOneStamp, 1 copy, 17 states:
1. w1 is in L1 with stamp 3 (a node whose clock is ahead). The worker exports it.
2. w2 of the same row, after w1: L1 raises it to 4, L2 has nothing newer and gives it 2.
   Acknowledged.
3. The worker writes w1 with stamp 3 to L2. After the switch reads return w1: w2 is lost.
   If w2 was a delete, the row is back.

Correction: write first to the layout that reads use (L1 while copying, L2 once switched),
take the stamp it settled on, and give that to the other one as a client's stamp (which is
never replaced). Write has to return it. Checked with free stamps: AsterResizeStamp.
A single server without ClusterCatalog stamps once, above both writes, and is not affected.

## 5. Late workers (section 4, "they may all work at once without harm")
- AsterResizeNoFenceRises, 17 states: a second worker does step 2 late, after step 5, and
  sets L1's layout from g+3 back to g+1; a reader at g+1 is admitted again.
  Correction: the layout of a part only rises (next = max(current, wanted)).
- AsterResizeNoDropNewer, 12 states: a worker that read the head at g takes the parts of
  L2, made at g+1, for leftovers and drops them. The resize goes on and ends with nothing.
  Correction: drop a part as a leftover only if the head that was read has a generation
  >= the part's `layout`.
- AsterResizeNoExportFenced, 20 states, unsplit: a worker still at step 3 exports the head
  after step 7 has deleted its rows, and copies these new tombstones to L2: live rows are
  deleted. Correction: the export carries G and is refused like any read (section 3 says
  so for requests in general; section 5 has "0 = no check", which must not be used here).
  Also the deletes of step 7 must carry the head's record, so that a copy knows that it is
  retired before it has such a tombstone.

## 6. A part that was dropped must never be made again (section 3, last sentence)
Config AsterResizeNoCreateOnce, 16 states: "the head it has just read says the part belongs
to the current or next layout" can be an old head. A coordinator at g makes a dropped L1
part again, empty and without a fence, and a write at g is acknowledged there: lost.
Correction: only parts of the NEXT layout are made, only by compare-and-set from "never
existed" (in a cluster the record has seq 0; a dropped one keeps its record). The parts of
the current layout always exist; if one is missing, the head was old: read it again. On a
single server make the part under the lock of the catalog, only if the head's generation is
still the one that was read.

## Rules that the design has and that are needed
Without them (config, states in the trace): writes to both layouts while copying
(NoWriteBoth, 12); writes to L1 as well once switched (NoSwitchedBoth, 12); fence L1 before
the copy (NoFence, 12); the export teaches the copies the fence (NoExportTeaches, 14) and
asks Quota of them (NoExportQuota, 14); copied rows keep their stamp (NoKeepStamp, 16);
compare-and-set of the head (NoCasHead, 13: a switch after a cancel).

## Not covered by the model
Purged tombstones: a resize must take less time than tombstones are kept, or a late import
could bring a deleted row back (AsterTombstones.tla has the rule for copies). Moves of parts
between nodes during a resize (AsterCluster.tla covers them alone). Liveness.
Repairs between copies are left out: they carry the record already, so they teach the fence.
