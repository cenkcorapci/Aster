--------------------------- MODULE AsterCluster ---------------------------
(***************************************************************************)
(* Quorum reads and writes of `aster serve` in a cluster while the set of  *)
(* nodes that hold a collection changes, nodes lose their disk, and        *)
(* requests are spread out in time (docs/cluster.md).                      *)
(*                                                                         *)
(* AsterReplication.tla covers one fixed replica set with writes that      *)
(* reach their nodes in one step. Here every message is a step of its own. *)
(*                                                                         *)
(* Every node knows a record of the collection: a stage. Stages are        *)
(* totally ordered, because records only change by compare-and-set on a    *)
(* majority of the cluster (CASPaxos in aster/cluster/schema.cc):          *)
(*   2k-1 : settled. The collection is on Sets[k].                         *)
(*   2k   : moving. It is being copied from Sets[k] to Targets[k], which   *)
(*          becomes Sets[k+1], unless the move is given up: Sets[k+1] is    *)
(*          then Sets[k] again.                                            *)
(*                                                                         *)
(* Rules under test:                                                       *)
(*   - Every message carries the sender's stage. A receiver that is behind *)
(*     adopts it; one that is ahead refuses, and the sender starts over.   *)
(*   - Settled: writes need a quorum of the set, reads a quorum of nodes   *)
(*     whose copy is complete.                                             *)
(*   - Moving: writes need a quorum of both sets. Reads need a quorum of   *)
(*     complete copies in the old set, and answers from a quorum of the    *)
(*     new one, which may be incomplete but know when moving has ended.    *)
(*   - A node whose copy is incomplete pulls from others. It is complete   *)
(*     after |S| - Quorum(S) + 1 complete copies other than its own.       *)
(*   - Moving ends when every node of the new set has pulled from that     *)
(*     many nodes of the old set, itself included if its copy is complete. *)
(*   - It can be given up at any time. What is complete then is what was   *)
(*     complete in the old set, as every write has had its quorum there.   *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS Nodes, Sets, Targets, MaxWrites, MaxWipes, n1, n2, n3, n4

VARIABLES
  rec,       \* rec[n]: stage that n knows, 0 = none
  store,     \* store[n]: newest version of the one document; 0 = none
  complete,  \* complete[n]: n may answer quorum reads
  ready,     \* ready[n]: n has all it needs for the set being moved to
  pulled,    \* pulled[n]: whom n pulled from at stage rec[n]
  writes,    \* writes[i]: [stage, acks, done], version i
  acked,     \* newest acknowledged version
  read,      \* the read in progress
  wipes

vars == <<rec, store, complete, ready, pulled, writes, acked, read, wipes>>

Quorum(S) == Cardinality(S) \div 2 + 1
Quota(S) == Cardinality(S) - Quorum(S) + 1
Max(a, b) == IF a > b THEN a ELSE b

LastStage == 2 * Len(Sets) - 1
Moving(s) == s % 2 = 0
Old(s) == IF Moving(s) THEN Sets[s \div 2] ELSE Sets[(s + 1) \div 2]
New(s) == IF Moving(s) THEN Targets[s \div 2] ELSE Old(s)
\* Moving stage s ends where it began.
GivenUp(s) == s > 0 /\ Old(s + 1) = Old(s)
Members(s) == Old(s) \cup New(s)

NoRead == [stage |-> 0, floor |-> 0, replies |-> {}, whole |-> {}, max |-> 0]

Init ==
  /\ rec = [n \in Nodes |-> IF n \in Sets[1] THEN 1 ELSE 0]
  /\ store = [n \in Nodes |-> 0]
  /\ complete = [n \in Nodes |-> n \in Sets[1]]
  /\ ready = [n \in Nodes |-> FALSE]
  /\ pulled = [n \in Nodes |-> {}]
  /\ writes = <<>>
  /\ acked = 0
  /\ read = NoRead
  /\ wipes = 0

(***************************************************************************)
(* Node n learns stage s >= rec[n].                                        *)
(***************************************************************************)
CompleteAt(n, s) ==
  IF rec[n] = s THEN complete[n]
  ELSE IF Moving(s) THEN n \in Old(s) /\ rec[n] = s - 1 /\ complete[n]
  ELSE n \in Old(s) /\ rec[n] = s - 1
       /\ IF GivenUp(s - 1) THEN complete[n] ELSE ready[n]

\* A node that missed a stage has been out of the set in between, so what it
\* has is safe elsewhere. It must go: deletes since then may be forgotten.
Kept(n, s) == IF rec[n] >= s - 1 THEN store[n] ELSE 0

Learn(n, s) ==
  /\ rec' = [rec EXCEPT ![n] = s]
  /\ complete' = [complete EXCEPT ![n] = CompleteAt(n, s)]
  /\ ready' = [ready EXCEPT ![n] = rec[n] = s /\ @]

(***************************************************************************)
(* Writes. Not every node need get one, nor every write its quorum.        *)
(***************************************************************************)
BeginWrite(s) ==
  /\ Len(writes) < MaxWrites
  /\ \E n \in Nodes : rec[n] = s
  /\ s > 0
  /\ writes' = Append(writes, [stage |-> s, acks |-> {}, done |-> FALSE])
  /\ UNCHANGED <<rec, store, complete, ready, pulled, acked, read, wipes>>

DeliverWrite(i, n) ==
  LET w == writes[i] IN
  /\ n \in Members(w.stage)
  /\ n \notin w.acks
  /\ rec[n] <= w.stage
  /\ Learn(n, w.stage)
  /\ pulled' = [pulled EXCEPT ![n] = IF rec[n] = w.stage THEN @ ELSE {}]
  /\ store' = [store EXCEPT ![n] = Max(Kept(n, w.stage), i)]
  /\ writes' = [writes EXCEPT ![i].acks = @ \cup {n}]
  /\ UNCHANGED <<acked, read, wipes>>

\* A node that is ahead refuses. The acknowledgements so far do not count.
RestartWrite(i, n) ==
  LET w == writes[i] IN
  /\ ~w.done
  /\ n \in Members(w.stage)
  /\ rec[n] > w.stage
  /\ writes' = [writes EXCEPT ![i] = [stage |-> rec[n], acks |-> {}, done |-> FALSE]]
  /\ UNCHANGED <<rec, store, complete, ready, pulled, acked, read, wipes>>

EndWrite(i) ==
  LET w == writes[i] IN
  /\ ~w.done
  /\ Cardinality(w.acks \cap Old(w.stage)) >= Quorum(Old(w.stage))
  /\ Cardinality(w.acks \cap New(w.stage)) >= Quorum(New(w.stage))
  /\ writes' = [writes EXCEPT ![i].done = TRUE]
  /\ acked' = Max(acked, i)
  /\ UNCHANGED <<rec, store, complete, ready, pulled, read, wipes>>

(***************************************************************************)
(* One read, begun at any time, stands for all of them. It must see what   *)
(* was acknowledged before it began.                                       *)
(***************************************************************************)
BeginRead(s) ==
  /\ s > 0 /\ read.stage = 0
  /\ \E n \in Nodes : rec[n] = s
  /\ read' = [NoRead EXCEPT !.stage = s, !.floor = acked]
  /\ UNCHANGED <<rec, store, complete, ready, pulled, writes, acked, wipes>>

ReplyRead(n) ==
  /\ read.stage > 0
  /\ n \in Members(read.stage) \ read.replies
  /\ rec[n] <= read.stage
  /\ Learn(n, read.stage)
  /\ pulled' = [pulled EXCEPT ![n] = IF rec[n] = read.stage THEN @ ELSE {}]
  /\ read' = [read EXCEPT
       !.replies = @ \cup {n},
       !.whole = IF CompleteAt(n, read.stage) THEN @ \cup {n} ELSE @,
       !.max = Max(@, Kept(n, read.stage))]
  /\ store' = [store EXCEPT ![n] = Kept(n, read.stage)]
  /\ UNCHANGED <<writes, acked, wipes>>

ReadDone ==
  /\ read.stage > 0
  /\ Cardinality(read.whole \cap Old(read.stage)) >= Quorum(Old(read.stage))
  /\ Cardinality(read.replies \cap New(read.stage)) >= Quorum(New(read.stage))

(***************************************************************************)
(* Copying.                                                                *)
(***************************************************************************)
Pull(n, m) ==
  LET s == rec[n]
      from == pulled[n] \cup {m}
      own == IF complete[n] THEN {n} ELSE {}
  IN
  /\ s > 0
  /\ n \in Members(s) /\ m \in Old(s) \ {n}
  /\ rec[m] <= s
  /\ CompleteAt(m, s)
  /\ m \notin pulled[n]
  /\ rec' = [rec EXCEPT ![m] = s]
  /\ store' = [store EXCEPT ![n] = Max(@, store[m])]
  /\ pulled' = [pulled EXCEPT ![n] = from, ![m] = IF rec[m] = s THEN @ ELSE {}]
  /\ complete' = [complete EXCEPT
       ![n] = @ \/ (n \in Old(s) /\ Cardinality(from) >= Quota(Old(s))),
       ![m] = TRUE]
  /\ ready' = [ready EXCEPT
       ![n] = @ \/ (Moving(s) /\ Cardinality(from \cup own) >= Quota(Old(s))),
       ![m] = rec[m] = s /\ @]
  /\ UNCHANGED <<writes, acked, read, wipes>>

\* A complete copy can be all that it takes.
ReadyAlone(n) ==
  /\ rec[n] > 0 /\ Moving(rec[n]) /\ ~ready[n]
  /\ complete[n] /\ Quota(Old(rec[n])) = 1
  /\ ready' = [ready EXCEPT ![n] = TRUE]
  /\ UNCHANGED <<rec, store, complete, pulled, writes, acked, read, wipes>>

StartMove(n) ==
  /\ rec[n] > 0 /\ ~Moving(rec[n]) /\ rec[n] < LastStage
  /\ \A m \in Nodes : rec[m] <= rec[n]  \* compare-and-set: from the newest
  /\ Learn(n, rec[n] + 1)
  /\ pulled' = [pulled EXCEPT ![n] = {}]
  /\ UNCHANGED <<store, writes, acked, read, wipes>>

EndMove(n) ==
  /\ rec[n] > 0 /\ Moving(rec[n])
  /\ \/ GivenUp(rec[n]) /\ \A m \in Nodes : rec[m] <= rec[n]
     \/ \A m \in New(rec[n]) : rec[m] = rec[n] /\ ready[m]
  /\ Learn(n, rec[n] + 1)
  /\ pulled' = [pulled EXCEPT ![n] = {}]
  /\ UNCHANGED <<store, writes, acked, read, wipes>>

\* A disk is lost. More than one at a time can lose data, whatever we do.
Wipe(n) ==
  /\ wipes < MaxWipes
  /\ wipes' = wipes + 1
  /\ rec' = [rec EXCEPT ![n] = 0]
  /\ store' = [store EXCEPT ![n] = 0]
  /\ complete' = [complete EXCEPT ![n] = FALSE]
  /\ ready' = [ready EXCEPT ![n] = FALSE]
  /\ pulled' = [pulled EXCEPT ![n] = {}]
  \* A node that starts waits for the longest time a request may take before
  \* it copies anything, and a write that took longer is not acknowledged. So
  \* what it answered to a request still in progress is taken back here.
  /\ writes' = [i \in 1..Len(writes) |->
                 IF writes[i].done THEN writes[i]
                 ELSE [writes[i] EXCEPT !.acks = @ \ {n}]]
  /\ read' = [read EXCEPT !.replies = @ \ {n}, !.whole = @ \ {n}]
  /\ UNCHANGED acked

Next ==
  \/ \E s \in 1..LastStage : BeginWrite(s) \/ BeginRead(s)
  \/ \E i \in 1..Len(writes) :
       EndWrite(i) \/ \E n \in Nodes : DeliverWrite(i, n) \/ RestartWrite(i, n)
  \/ \E n \in Nodes :
       ReplyRead(n) \/ ReadyAlone(n) \/ StartMove(n) \/ EndMove(n) \/ Wipe(n)
  \/ \E n, m \in Nodes : Pull(n, m)

Spec == Init /\ [][Next]_vars

\* The moves that the .cfg files check.
AsterClusterGrowSets == <<{n1}, {n1, n2, n3}>>
AsterClusterShrinkSets == <<{n1, n2, n3}, {n1}>>
AsterClusterReplaceSets == <<{n1, n2, n3}, {n1, n2, n4}>>
AsterClusterWipeSets == <<{n1, n2, n3}>>
AsterClusterGiveUpSets == <<{n1, n2, n3}, {n1, n2, n3}>>
AsterClusterGiveUpTargets == <<{n1, n2, n4}>>
AsterClusterRetrySets == <<{n1}, {n1}, {n1, n2, n3}>>
AsterClusterRetryTargets == <<{n1, n2, n3}, {n1, n2, n3}>>
AllDone == [k \in 1..Len(Sets) - 1 |-> Sets[k + 1]]
\* Nodes that no move tells apart.
Same23 == Permutations({n2, n3})
Same12 == Permutations({n1, n2})
Same123 == Permutations({n1, n2, n3})

(***************************************************************************)
(* A quorum read returns the newest write acknowledged before it began, or *)
(* a newer one.                                                            *)
(***************************************************************************)
ReadsSeeAckedWrites == ReadDone => read.max >= read.floor

=============================================================================
