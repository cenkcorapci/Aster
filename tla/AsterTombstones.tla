------------------------- MODULE AsterTombstones -------------------------
(***************************************************************************)
(* When may a node of a cluster forget a delete?                          *)
(*                                                                         *)
(* A tombstone hides older versions that other replicas may still have. A *)
(* node purges it only after a sync with every other replica that began   *)
(* after the node got the tombstone (aster/cluster/repair.cc). There is no *)
(* time limit for a replica to come back, unlike Cassandra's               *)
(* gc_grace_seconds.                                                       *)
(*                                                                         *)
(* A version that expires (v \in Expiring) turns into a delete with the     *)
(* same version on every node, at a time that was fixed when it was        *)
(* written. Clocks differ, and nodes merge files when they like, so here a *)
(* node may take it for a delete at any time, also when others do not yet. *)
(* What matters is that it counts as a tombstone from the moment a node    *)
(* gets it: only syncs after that prove that the others have it too.       *)
(*                                                                         *)
(* One document. Version v is a delete if v \in Deletes. Messages last at  *)
(* most as long as a request; the code waits longer than that before it    *)
(* purges, so here none that is older than the tombstone is under way.     *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS Nodes, MaxWrites, Deletes, Expiring

VARIABLES
  store,   \* store[n]: newest version, 0 = none, or purged
  synced,  \* synced[n]: whom n synced with since it last got a tombstone
  sent,    \* messages under way: [to, v]
  last,    \* newest version written
  floor    \* newest version that was acknowledged, or returned by a read

vars == <<store, synced, sent, last, floor>>

Quorum == Cardinality(Nodes) \div 2 + 1
Quorums == {q \in SUBSET Nodes : Cardinality(q) >= Quorum}
Newest(q) == CHOOSE v \in {store[n] : n \in q} : \A n \in q : store[n] <= v
Max(a, b) == IF a > b THEN a ELSE b
\* Versions of which a node may in the end keep nothing.
Vanishing == Deletes \cup Expiring

Init ==
  /\ store = [n \in Nodes |-> 0]
  /\ synced = [n \in Nodes |-> {}]
  /\ sent = {}
  /\ last = 0
  /\ floor = 0

\* The nodes in `to` get version v.
Give(to, v) ==
  LET news == {n \in to : store[n] < v} IN
  /\ store' = [n \in Nodes |-> IF n \in news THEN v ELSE store[n]]
  /\ synced' = [n \in Nodes |->
       IF n \in news /\ v \in Vanishing THEN {} ELSE synced[n]]

\* Reaches some nodes at once, others later or never. An error for the client
\* if they are too few, but the version stays where it is.
Write(to) ==
  /\ last < MaxWrites
  /\ last' = last + 1
  /\ Give(to, last + 1)
  /\ sent' = sent \cup {[to |-> n, v |-> last + 1] : n \in Nodes \ to}
  /\ floor' = IF to \in Quorums THEN last + 1 ELSE floor

Deliver(m) ==
  /\ Give({m.to}, m.v)
  /\ sent' = sent \ {m}
  /\ UNCHANGED <<last, floor>>

Lose(m) ==
  /\ sent' = sent \ {m}
  /\ UNCHANGED <<store, synced, last, floor>>

\* With the repair that precedes the answer.
Read(q) ==
  /\ Give(q, Newest(q))
  /\ floor' = Max(floor, Newest(q))
  /\ UNCHANGED <<sent, last>>

\* Begun by n. What n gets by it came after it began.
Sync(n, m) ==
  /\ store' = [store EXCEPT ![n] = Newest({n, m}), ![m] = Newest({n, m})]
  /\ synced' = [synced EXCEPT
       ![n] = IF store[m] > store[n] /\ store[m] \in Vanishing THEN {}
              ELSE @ \cup {m},
       ![m] = IF store[n] > store[m] /\ store[n] \in Vanishing THEN {} ELSE @]
  /\ UNCHANGED <<sent, last, floor>>

Purge(n) ==
  /\ store[n] \in Vanishing
  /\ synced[n] = Nodes \ {n}
  /\ \A m \in sent : m.v >= store[n]
  /\ store' = [store EXCEPT ![n] = 0]
  /\ UNCHANGED <<synced, sent, last, floor>>

Next ==
  \/ \E to \in SUBSET Nodes \ {{}} : Write(to)
  \/ \E m \in sent : Deliver(m) \/ Lose(m)
  \/ \E q \in Quorums : Read(q)
  \/ \E n \in Nodes : Purge(n) \/ \E m \in Nodes \ {n} : Sync(n, m)

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* No quorum read goes back to before what was acknowledged or read. A    *)
(* missing document needs a delete, or a version that expired, even if     *)
(* nobody remembers it.                                                    *)
(***************************************************************************)
NoResurrection ==
  \A q \in Quorums :
    LET v == Newest(q) IN
    IF v = 0 \/ v \in Vanishing
    THEN floor = 0 \/ \E d \in Vanishing : d >= floor /\ d <= last
    ELSE v >= floor

Same == Permutations(Nodes)

=============================================================================
