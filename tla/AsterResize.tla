---------------------------- MODULE AsterResize ----------------------------
(***************************************************************************)
(* Changing the number of virtual nodes of a collection while it is in use *)
(* (Aster 1.11; aster/server/partitioned_store.cc above a Catalog or a     *)
(* ClusterCatalog).                                                        *)
(*                                                                         *)
(* A layout is a set of parts. Parts are independent of each other, and so *)
(* are rows, so there is one row here and each layout is the part that has *)
(* it. Layout 1 is in use at first; every resize makes a new one. With     *)
(* Unsplit, layout 1 is the head itself: its record is that of the rows.   *)
(*                                                                         *)
(* head is the history of the head's record, and the generation is the     *)
(* place in it:                                                            *)
(*   ph          writes go to              reads use                       *)
(*   "stable"    cur                       cur                             *)
(*   "copying"   cur and nx                cur                             *)
(*   "switched"  nx, and cur if it takes   nx                              *)
(*               them                                                      *)
(*   "retired"   as "switched"             nx    (Unsplit only)            *)
(*                                                                         *)
(* A coordinator, or a worker, may have read the head at any time in the   *)
(* past. The record of a part is its fence, the lowest generation that may *)
(* use it, or Gone. Each copy of the part learns it at a time of its own.  *)
(* A single server has one copy that knows it at once.                     *)
(*                                                                         *)
(* A worker that crashes, or stalls, is one that does not go on. It starts *)
(* over from any step, with any view, at any time.                         *)
(*                                                                         *)
(* A write has a stamp, t, and the newest stamp wins in every copy. A      *)
(* delete is a write like others: tombstones outlive a resize, see         *)
(* AsterTombstones.tla.                                                    *)
(*                                                                         *)
(* Rules under test; a config turns each off (tla/README.md):              *)
(*   WriteBoth      while copying, writes need a quorum of both layouts    *)
(*   SwitchedBoth   once switched, they still go to the old one as well    *)
(*   Refusals       when the old layout counts as done then: "one" copy    *)
(*                  refused and the head has not changed, or a "quorum" of *)
(*                  copies each took the write or refused it               *)
(*   Fence          the old layout is fenced before it is copied           *)
(*   ExportTeaches  the copies that are asked for rows learn the fence     *)
(*   ExportQuota    Quota copies are asked, not one                        *)
(*   ExportFenced   the export itself is refused by a later fence          *)
(*   KeepStamp      copied rows keep their stamp                           *)
(*   CasHead        a step changes the head only from the record it read   *)
(*   RetireKnown    a resize ends when Quota copies of the old layout know *)
(*                  that it is retired, not when its record says so        *)
(*   Retired        Unsplit: a generation of its own for that              *)
(*   FenceRises     the fence of a part never goes down                    *)
(*   CreateOnce     a part that was dropped is never made again            *)
(*   DropNewer      a part is dropped as a leftover only by one who knows  *)
(*                  a head at least as new as the part                     *)
(*   Stamp          "same": the layout that reads use gives a write its    *)
(*                  stamp, after all that was acknowledged there, and the  *)
(*                  other one takes it over; "each": each layout gives its *)
(*                  own, as ClusterCatalog::WriteRows does; "order": as    *)
(*                  "same", in the order in which writes begin, which      *)
(*                  leaves fewer runs to check                             *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS
  Copies, Workers, MaxWrites, MaxResizes, MaxCancels, Unsplit,
  WriteBoth, SwitchedBoth, Refusals, Fence, ExportTeaches, ExportQuota,
  ExportFenced, KeepStamp, CasHead, RetireKnown, Retired, FenceRises,
  CreateOnce, DropNewer, Stamp

VARIABLES
  head,    \* head[g]: [ph, cur, nx]
  part,    \* part[l]: the fence of layout l, 0 = not made yet, or Gone
  knows,   \* knows[c][l]: what copy c knows of it
  row,     \* row[c][l]: [t, i], the newest version in copy c: write i
  writes,  \* writes[i]
  acked,   \* the acknowledged writes
  read,    \* the read in progress; one, begun at any time, stands for all
  work     \* work[w]: what worker w is doing

vars == <<head, part, knows, row, writes, acked, read, work>>

Quorum == Cardinality(Copies) \div 2 + 1
Quota == Cardinality(Copies) - Quorum + 1
Single == Cardinality(Copies) = 1
Layouts == 1..(MaxResizes + 1)
Max(a, b) == IF a > b THEN a ELSE b
Gone == 50
Late == 90   \* a stamp later than that of any write
NoRow == [t |-> 0, i |-> 0]
Deleted == [t |-> Late, i |-> 0]  \* by the clean-up of the head
Newer(x, y) == IF x.t > y.t THEN x ELSE y

Now == Len(head)
Names(g) == {head[g].cur, head[g].nx}
Idle == [pc |-> "idle"]
NoRead == [v |-> 0]

Init ==
  /\ head = <<[ph |-> "stable", cur |-> 1, nx |-> 0]>>
  /\ part = [l \in Layouts |-> IF l = 1 THEN 1 ELSE 0]
  /\ knows = [c \in Copies |-> [l \in Layouts |-> IF l = 1 THEN 1 ELSE 0]]
  /\ row = [c \in Copies |-> [l \in Layouts |-> NoRow]]
  /\ writes = <<>>
  /\ acked = {}
  /\ read = NoRead
  /\ work = [w \in Workers |-> Idle]

\* The record of layout l becomes f.
SetPart(l, f) ==
  /\ part' = [part EXCEPT ![l] = f]
  /\ knows' = IF Single THEN [c \in Copies |-> part'] ELSE knows

\* The head becomes h; without a split it is also the record of the rows.
SetHead(h) ==
  /\ head' = Append(head, h)
  /\ IF Unsplit THEN SetPart(1, Now + 1) ELSE UNCHANGED <<part, knows>>

\* Copy c hears of the fence f of l from a request.
Taught(c, l, f) ==
  [knows EXCEPT ![c][l] = IF FenceRises THEN Max(@, f) ELSE part[l]]

Learn(c, l) ==
  /\ knows[c][l] # part[l]
  /\ knows' = [knows EXCEPT ![c][l] = part[l]]
  /\ UNCHANGED <<head, part, row, writes, acked, read, work>>

(***************************************************************************)
(* The user.                                                               *)
(***************************************************************************)
Resizes == Cardinality({g \in 1..Now : head[g].ph = "copying"})
Cancels == Cardinality({g \in 2..Now : /\ head[g].ph = "stable"
                                       /\ head[g - 1].ph = "copying"})

Begin ==
  /\ head[Now].ph = "stable" /\ Resizes < MaxResizes
  /\ SetHead([ph |-> "copying", cur |-> head[Now].cur, nx |-> Resizes + 2])
  /\ UNCHANGED <<row, writes, acked, read, work>>

Cancel ==
  /\ head[Now].ph = "copying" /\ Cancels < MaxCancels
  /\ SetHead([ph |-> "stable", cur |-> head[Now].cur, nx |-> 0])
  /\ UNCHANGED <<row, writes, acked, read, work>>

(***************************************************************************)
(* Anybody who misses a part makes it, if the head that it read names it.  *)
(***************************************************************************)
Create(l, v) ==
  /\ IF CreateOnce THEN part[l] = 0 /\ l = head[v].nx
     ELSE part[l] \in {0, Gone} /\ l \in Names(v)
  /\ l > 1 \/ ~Unsplit
  /\ part' = [part EXCEPT ![l] = v]
  /\ knows' = [c \in Copies |-> [knows[c] EXCEPT ![l] = v]]
  /\ row' = [c \in Copies |-> [row[c] EXCEPT ![l] = NoRow]]
  /\ UNCHANGED <<head, writes, acked, read, work>>

(***************************************************************************)
(* Writes. a: copies of the old (or only) layout that took it, no: those   *)
(* that refused, b: copies of the new layout that took it.                 *)
(***************************************************************************)
Before(l) ==  \* the newest stamp that an acknowledged write has in l
  LET ts == {0} \cup {writes[i].t[l] : i \in acked}
  IN CHOOSE t \in ts : \A u \in ts : t >= u

\* No two writes ever have the same stamp.
Stamps ==
  IF Stamp = "order" THEN {[l \in Layouts |-> Len(writes) + 1]}
  ELSE {s \in [Layouts -> 1..(2 * MaxWrites)] :
          /\ \A l \in Layouts : /\ s[l] > Before(l)
                              /\ \A i \in 1..Len(writes), m \in Layouts :
                                   writes[i].t[m] # s[l]
          /\ Stamp = "same" => \A l, m \in Layouts : s[l] = s[m]}

BeginWrite(v) ==
  /\ Len(writes) < MaxWrites
  /\ \E s \in Stamps :
       writes' = Append(writes, [v |-> v, t |-> s, a |-> {}, no |-> {},
                                 b |-> {},
                                 after |-> IF Stamp = "order" THEN {} ELSE acked])
  /\ UNCHANGED <<head, part, knows, row, acked, read, work>>

Goes(v, l) ==
  \/ l = head[v].cur
  \/ l = head[v].nx /\ (head[v].ph = "copying" => WriteBoth)

DeliverWrite(i, c, l) ==
  LET w == writes[i] IN
  /\ i \notin acked
  /\ l \in Layouts /\ Goes(w.v, l)
  /\ c \notin IF l = head[w.v].cur THEN w.a \cup w.no ELSE w.b
  /\ part[l] # 0
  /\ IF knows[c][l] <= w.v
     THEN /\ row' = [row EXCEPT ![c][l] = Newer(@, [t |-> w.t[l], i |-> i])]
          /\ writes' = IF l = head[w.v].cur
                       THEN [writes EXCEPT ![i].a = @ \cup {c}]
                       ELSE [writes EXCEPT ![i].b = @ \cup {c}]
     ELSE /\ l = head[w.v].cur /\ head[w.v].ph \in {"switched", "retired"}
          /\ writes' = [writes EXCEPT ![i].no = @ \cup {c}]
          /\ UNCHANGED row
  /\ UNCHANGED <<head, part, knows, acked, read, work>>

\* A copy refuses, or the part is gone: the coordinator reads the head again,
\* and gets a later one, but maybe not the last.
RestartWrite(i, v) ==
  LET w == writes[i] IN
  /\ i \notin acked
  /\ v > w.v
  /\ \E c \in Copies, l \in Layouts : Goes(w.v, l) /\ knows[c][l] > w.v
  /\ writes' = [writes EXCEPT ![i] =
                  [@ EXCEPT !.v = v, !.a = {}, !.no = {}, !.b = {}]]
  /\ UNCHANGED <<head, part, knows, row, acked, read, work>>

EndWrite(i) ==
  LET w == writes[i]
      ph == head[w.v].ph
      old == Cardinality(w.a) >= Quorum
      new == Cardinality(w.b) >= Quorum
      refused == IF Refusals = "one" THEN w.no # {} /\ w.v = Now
                 ELSE Cardinality(w.a \cup w.no) >= Quorum
  IN
  /\ i \notin acked
  /\ CASE ph = "stable" -> old
       [] ph = "copying" -> old /\ (WriteBoth => new)
       [] OTHER -> new /\ (SwitchedBoth => old \/ refused)
  /\ acked' = acked \cup {i}
  \* What still arrives could only make a copy newer, so it is left out.
  /\ writes' = [writes EXCEPT ![i] =
                  [@ EXCEPT !.v = 0, !.a = {}, !.no = {}, !.b = {}]]
  /\ UNCHANGED <<head, part, knows, row, read, work>>

(***************************************************************************)
(* A quorum read. One that is refused starts over, as a new one would.     *)
(***************************************************************************)
Reads(v) == IF head[v].ph \in {"stable", "copying"} THEN head[v].cur ELSE head[v].nx

BeginRead(v) ==
  /\ read = NoRead /\ acked # {}
  /\ read' = [v |-> v, floor |-> acked, from |-> {}, got |-> NoRow]
  /\ UNCHANGED <<head, part, knows, row, writes, acked, work>>

ReplyRead(c) ==
  LET l == Reads(read.v) IN
  /\ read # NoRead
  /\ c \notin read.from
  /\ part[l] # 0 /\ knows[c][l] <= read.v
  /\ read' = [read EXCEPT !.from = @ \cup {c}, !.got = Newer(@, row[c][l])]
  /\ UNCHANGED <<head, part, knows, row, writes, acked, work>>

(***************************************************************************)
(* The worker: steps 2 to 7 of the design.                                 *)
(***************************************************************************)
Start(w, v) ==
  /\ head[v].ph # "stable"
  /\ work' = [work EXCEPT ![w] =
       [pc |-> IF head[v].ph = "copying" THEN "fence" ELSE "retire",
        v |-> v, from |-> {}, got |-> NoRow, to |-> {}]]
  /\ work'[w] # work[w]
  /\ UNCHANGED <<head, part, knows, row, writes, acked, read>>

Go(w, pc) == work' = [work EXCEPT ![w].pc = pc, ![w].from = {}]

\* The record of the old layout, unless it is gone, is set to f.
Raise(l, f) ==
  IF part[l] = Gone \/ (FenceRises /\ part[l] >= f)
  THEN UNCHANGED <<part, knows>> ELSE SetPart(l, f)

DoFence(w) ==
  LET k == work[w] IN
  /\ k.pc = "fence"
  /\ IF Unsplit \/ ~Fence THEN UNCHANGED <<part, knows>>
     ELSE Raise(head[k.v].cur, k.v)
  /\ Go(w, "export")
  /\ UNCHANGED <<head, row, writes, acked, read>>

DoExport(w, c) ==
  LET k == work[w]
      l == head[k.v].cur
      k2 == IF ExportTeaches /\ Fence THEN Taught(c, l, k.v) ELSE knows
      from == k.from \cup {c}
      need == IF ExportQuota THEN Quota ELSE 1
  IN
  /\ k.pc = "export" /\ c \notin k.from
  /\ IF ExportFenced THEN k2[c][l] <= k.v ELSE k2[c][l] # Gone
  /\ knows' = k2
  /\ LET got == Newer(k.got, row[c][l]) IN
     work' = [work EXCEPT ![w] =
       [@ EXCEPT !.got = got,
                 !.from = IF Cardinality(from) < need THEN from ELSE {},
                 !.pc = IF Cardinality(from) < need THEN "export"
                        ELSE IF got = NoRow THEN "switch" ELSE "import"]]
  /\ UNCHANGED <<head, part, row, writes, acked, read>>

DoImport(w, c) ==
  LET k == work[w]
      l == head[k.v].nx
      to == k.to \cup {c}
      r == IF KeepStamp THEN k.got ELSE [k.got EXCEPT !.t = Late]
  IN
  /\ k.pc = "import" /\ c \notin k.to
  /\ part[l] # 0 /\ knows[c][l] <= k.v
  /\ row' = [row EXCEPT ![c][l] = Newer(@, r)]
  /\ work' = [work EXCEPT ![w] =
       [@ EXCEPT !.to = IF Cardinality(to) < Quorum THEN to ELSE {},
                 !.got = IF Cardinality(to) < Quorum THEN @ ELSE NoRow,
                 !.pc = IF Cardinality(to) < Quorum THEN @ ELSE "switch"]]
  /\ UNCHANGED <<head, part, knows, writes, acked, read>>

Cas(k) == IF CasHead THEN k.v = Now ELSE head[Now].ph # "switched"

DoSwitch(w) ==
  LET k == work[w] IN
  /\ k.pc = "switch" /\ Cas(k)
  /\ part[head[k.v].nx] # 0
  /\ SetHead([ph |-> "switched", cur |-> head[k.v].cur, nx |-> head[k.v].nx])
  /\ work' = [work EXCEPT ![w] = Idle]
  /\ UNCHANGED <<row, writes, acked, read>>

\* The record of the old layout says that it is retired. When that is the
\* head's, the change of the head does it: to "retired", or at once to the end.
DoRetire(w) ==
  LET k == work[w]
      h == head[k.v]
  IN
  /\ k.pc = "retire"
  /\ IF ~Unsplit
     THEN /\ Raise(h.cur, k.v + 1) /\ Go(w, "finish") /\ UNCHANGED head
     ELSE IF Retired /\ h.ph = "switched"
     THEN /\ k.v = Now
          /\ SetHead([h EXCEPT !.ph = "retired"])
          /\ work' = [work EXCEPT ![w] = Idle]
     ELSE Go(w, "finish") /\ UNCHANGED <<head, part, knows>>
  /\ UNCHANGED <<row, writes, acked, read>>

\* A copy of the old layout learns that it is retired.
DoTell(w, c) ==
  LET k == work[w]
      l == head[k.v].cur
  IN
  /\ k.pc = "finish" /\ (Unsplit => head[k.v].ph = "retired")
  /\ c \notin k.from
  /\ knows' = Taught(c, l, IF Unsplit THEN k.v ELSE k.v + 1)
  /\ work' = [work EXCEPT ![w].from = @ \cup {c}]
  /\ UNCHANGED <<head, part, row, writes, acked, read>>

DoFinish(w) ==
  LET k == work[w] IN
  /\ k.pc = "finish" /\ k.v = Now
  /\ RetireKnown /\ (Unsplit => Retired) => Cardinality(k.from) >= Quota
  /\ SetHead([ph |-> "stable", cur |-> head[k.v].nx, nx |-> 0])
  /\ work' = [work EXCEPT ![w] = Idle]
  /\ UNCHANGED <<row, writes, acked, read>>

\* Step 7, and leftovers: a part that the head as it was at v does not name.
Drop(l, v) ==
  /\ head[v].ph = "stable" /\ l # head[v].cur
  /\ l > 1 \/ ~Unsplit
  /\ part[l] \notin {0, Gone}
  /\ DropNewer => part[l] <= v
  /\ SetPart(l, Gone)
  /\ UNCHANGED <<head, row, writes, acked, read, work>>

\* Step 7 when the head had the rows. The request carries the head's record.
Clean(c, v) ==
  /\ Unsplit /\ head[v].ph = "stable" /\ head[v].cur # 1
  /\ row[c][1] \notin {NoRow, Deleted}
  /\ knows' = Taught(c, 1, v)
  /\ knows'[c][1] <= v
  /\ row' = [row EXCEPT ![c][1] = Deleted]
  /\ UNCHANGED <<head, part, writes, acked, read, work>>

ReadDone == read # NoRead /\ Cardinality(read.from) >= Quorum

\* Nothing goes on after the read: the runs without it do.
GoesOn == ~ReadDone

Next ==
  \/ Begin \/ Cancel
  \/ \E v \in 1..Now :
       \/ BeginWrite(v) \/ BeginRead(v)
       \/ \E l \in Layouts : Create(l, v) \/ Drop(l, v)
       \/ \E i \in 1..Len(writes) : RestartWrite(i, v)
       \/ \E w \in Workers : Start(w, v)
       \/ \E c \in Copies : Clean(c, v)
  \/ \E i \in 1..Len(writes) :
       EndWrite(i) \/ \E c \in Copies, l \in Layouts : DeliverWrite(i, c, l)
  \/ \E c \in Copies : ReplyRead(c) \/ \E l \in Layouts : Learn(c, l)
  \/ \E w \in Workers :
       \/ DoFence(w) \/ DoSwitch(w) \/ DoRetire(w) \/ DoFinish(w)
       \/ \E c \in Copies : DoExport(w, c) \/ DoImport(w, c) \/ DoTell(w, c)

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What must hold.                                                         *)
(***************************************************************************)
\* Row r is not older than the acknowledged writes of the set done: than those
\* that began after it was acknowledged, or by "order" those of a later stamp.
Fresh(r, done) ==
  /\ r # Deleted
  /\ \A i \in done :
       IF Stamp = "order" THEN r.i >= i ELSE r.i # 0 /\ r.i \notin writes[i].after

\* A quorum read returns the newest write acknowledged before it began, or a
\* newer one; so never a row whose delete was acknowledged.
ReadsSeeAckedWrites ==
  ReadDone => Fresh(read.got, read.floor)

\* Whatever layout the head says is in use, alone, has every acknowledged
\* write in a quorum of copies: after a resize the new one, after a cancelled
\* one the old one.
Best(l, Q) ==
  LET rs == {row[c][l] : c \in Q} IN CHOOSE r \in rs : \A s \in rs : r.t >= s.t
StableIsComplete ==
  head[Now].ph = "stable" =>
    /\ part[head[Now].cur] # Gone
    /\ \A Q \in SUBSET Copies : Cardinality(Q) = Quorum =>
         Fresh(Best(head[Now].cur, Q), acked)

\* Not an invariant: its counterexample is a resize that goes through, with a
\* write acknowledged at each generation.
NoProgress ==
  ~(/\ Now >= 4 /\ head[Now].ph = "stable" /\ head[Now].cur = 2
    /\ part[1] = Gone /\ Cardinality(acked) = MaxWrites)

Same == Permutations(Copies) \cup Permutations(Workers)
=============================================================================
