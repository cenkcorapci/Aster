-------------------------- MODULE AsterMembership --------------------------
(***************************************************************************)
(* Agreement on records while the set of voters changes (cluster           *)
(* membership of Aster 1.11; aster/cluster/schema.cc).                     *)
(*                                                                         *)
(* Two registers: "T", the topology record, and "C", the record of one     *)
(* collection. Each is a CASPaxos register: every node keeps the highest   *)
(* round it promised and the round and value it accepted last. A value     *)
(* carries its history, h: the rounds whose changes made it. So its seq is *)
(* Len(h), two rival changes of one record differ, and "extends" is "is a  *)
(* prefix of". A topology has also its epoch e, voters v, the voters       *)
(* before the last change of them, pv, and settled, s.                     *)
(*                                                                         *)
(* A round is one attempt of ClusterCatalog::Propose. Its requests reach   *)
(* any acceptor at any time, in any order, or never. The proposer may be   *)
(* any node, and may be cut off for any time: it uses any topology that    *)
(* was ever chosen. So a proposer that crashes is one whose round does not *)
(* go on, and a leader that crashes is a settle pass that does not go on.  *)
(* A restart with the disk changes nothing else, as votes are on disk      *)
(* before they are answered.                                               *)
(*                                                                         *)
(* Rules under test. Each has a switch, and a config that turns it off     *)
(* (tla/README.md names them and what goes wrong):                         *)
(*   R1   the voters change by one node at a time                          *)
(*   R2   the voters change only when the topology is settled              *)
(*   R3a  an acceptor refuses if it is not a voter in the topology it knows*)
(*   R3b  an acceptor refuses a request of a lower epoch than its own      *)
(*   R3c  an acceptor that is behind learns the proposer's topology before *)
(*        it votes                                                         *)
(*   R4   the settle pass: 1 a majority of the new voters stores the       *)
(*        topology; 2 all of these tell the names they have; 3 a round     *)
(*        that changes nothing for every name; 4 settled = true only if    *)
(*        the epoch is still that of the pass                              *)
(*   R5   a node without its disk takes over the votes of others before it *)
(*        votes: "off", "voters" (Quota of the voters it hears of, only if *)
(*        it is one of them) or "sets" (see JoinSets)                      *)
(*   Late what becomes of rounds that counted an answer of a node that     *)
(*        lost its disk since: "counts" (nothing), "unacked" (the proposer *)
(*        has given up, but its requests still arrive), "dropped" (they    *)
(*        are refused too)                                                 *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS
  Nodes, n1, n2, n3, n4,
  First,       \* the voters of epoch 1
  Settled,     \* epoch 1 is settled; if not, the run begins after a change
  Moves,       \* the changes of voters that may be asked for: <<from, to>>
  Budget,      \* Budget[op]: how many rounds of each kind
  Passes,      \* how many settle passes, 1..k
  FreeBallots, \* a round may have any unused number, not only the next one
  MaxWipes,
  R1, R2, R3a, R3b, R3c, R4s1, R4s2, R4s3, R4s4, R5, Late

VARIABLES
  prom,     \* prom[n][r]: highest round that n promised for register r
  abal,     \* abal[n][r]: round of the value n accepted last, 0 = none
  aval,     \* aval[n][r]: that value
  known,    \* known[n]: the topology that n has learned
  joined,   \* joined[n]: n votes (ClusterCatalog::joined_)
  asked,    \* asked[n]: whose state n took over since it lost its disk
  rounds,   \* rounds[b]: the attempt with number b
  used,     \* used[op]: how many rounds of this kind have begun
  pass,     \* pass[i]: a settle pass
  chosen,   \* chosen[r]: the values that a majority accepted
  above,    \* a node has voted above the epoch it knows
  prog,     \* epochs at which a change of the collection was chosen
  wipes

vars == <<prom, abal, aval, known, joined, asked, rounds, used, pass, chosen,
          above, prog, wipes>>

Regs == {"T", "C"}
Ops == {"change", "voters", "none", "settle"}
Ballots == 1..(Budget["change"] + Budget["voters"] + Budget["none"]
               + Budget["settle"])

Quorum(S) == Cardinality(S) \div 2 + 1
Quota(S) == Cardinality(S) - Quorum(S) + 1
Max(a, b) == IF a > b THEN a ELSE b
Prefix(v, w) == Len(v) <= Len(w) /\ SubSeq(w, 1, Len(v)) = v
OneApart(S, V) == Cardinality((S \ V) \cup (V \ S)) = 1

T0 == [h |-> <<>>, e |-> 1, v |-> First, pv |-> First, s |-> Settled]
C0 == [h |-> <<>>]
None == [r \in Regs |-> IF r = "T" THEN T0 ELSE C0]
Zero == [r \in Regs |-> 0]

Unused == [ph |-> "-"]
Over == [ph |-> "X"]
Idle == [ph |-> "-"]

Init ==
  /\ prom = [n \in Nodes |-> Zero]
  /\ abal = [n \in Nodes |-> Zero]
  /\ aval = [n \in Nodes |-> None]
  /\ known = [n \in Nodes |-> T0]
  /\ joined = [n \in Nodes |-> TRUE]
  /\ asked = [n \in Nodes |-> {}]
  /\ rounds = [b \in Ballots |-> Unused]
  /\ used = [op \in Ops |-> 0]
  /\ pass = [i \in Passes |-> Idle]
  /\ chosen = [r \in Regs |-> IF r = "T" THEN {T0} ELSE {}]
  /\ above = FALSE
  /\ prog = {}
  /\ wipes = 0

(***************************************************************************)
(* R3: does node a vote for a request that carries topology t, and what    *)
(* does it know then?                                                      *)
(***************************************************************************)
After(a, t) == IF R3c /\ known[a].e < t.e THEN t ELSE known[a]

Votes(a, t) ==
  /\ joined[a]
  /\ a \in t.v
  /\ R3b => After(a, t).e <= t.e
  /\ R3a => a \in After(a, t).v

Voted(a, t) ==
  /\ known' = [known EXCEPT ![a] = After(a, t)]
  /\ above' = (above \/ t.e > After(a, t).e)

(***************************************************************************)
(* Not a step of the protocol: a round that can get no further is the same *)
(* as none, whatever it was. ph: "P" collects promises, "A" accepts, "L"   *)
(* is acknowledged or given up, but its accept requests still arrive.      *)
(***************************************************************************)
Can(a, b, rd, p, k) ==
  \/ wipes < MaxWipes
  \/ b >= p[a][rd.r] /\ (R3b => k[a].e <= rd.t.e)

LateRound(rd) == [ph |-> "L", r |-> rd.r, t |-> rd.t, val |-> rd.val]

Tidy(rs, p, k, ab) ==
  [b \in Ballots |->
    LET rd == rs[b] IN
    IF rd.ph \in {"-", "X"} THEN rd
    ELSE LET can == {a \in rd.t.v : Can(a, b, rd, p, k)}
             open == {a \in can : ab[a][rd.r] # b}
         IN
         IF rd.ph = "P"
         THEN IF Cardinality(can \cup rd.by) < Quorum(rd.t.v) THEN Over ELSE rd
         ELSE IF open = {} /\ wipes = MaxWipes THEN Over
         ELSE IF rd.ph = "A" /\ Cardinality(open \cup rd.accs) < Quorum(rd.t.v)
         THEN LateRound(rd)
         ELSE rd]

(***************************************************************************)
(* The change function of Propose, applied to the latest value cur that    *)
(* the majority told. One that refuses still has the accept phase run with *)
(* cur, to make sure of it.                                                *)
(***************************************************************************)
Targets(cur) ==
  {S \in {m[2] : m \in {x \in Moves : x[1] = cur.v}} :
     (R2 => cur.s) /\ (R1 => OneApart(cur.v, S))}

Results(rd, b, cur) ==
  CASE rd.op = "change" -> {[h |-> Append(cur.h, b)]}
    [] rd.op = "none" -> {cur}
    [] rd.op = "voters" ->
         IF Targets(cur) = {} THEN {cur}
         ELSE {[h |-> Append(cur.h, b), e |-> cur.e + 1, v |-> S,
                pv |-> cur.v, s |-> FALSE] : S \in Targets(cur)}
    [] rd.op = "settle" ->
         IF ~cur.s /\ (R4s4 => cur.e = rd.cas)
         THEN {[cur EXCEPT !.h = Append(@, b), !.s = TRUE]}
         ELSE {cur}

\* Round b, asked for by pass i (0 = none), is through.
Through(i) ==
  IF i = 0 THEN pass ELSE [pass EXCEPT ![i] = [@ EXCEPT !.ph = "finish"]]

(***************************************************************************)
(* ClusterCatalog::Prepare at node a. The promise that completes the       *)
(* majority also makes the value that the accept requests will carry:      *)
(* nobody sees anything of the proposer in between.                        *)
(***************************************************************************)
Promise(rs, b, a, rd) ==
  LET better == abal[a][rd.r] > rd.bbal
      by == rd.by \cup {a}
      cur == IF better THEN aval[a][rd.r] ELSE rd.bval
      p == [prom EXCEPT ![a][rd.r] = b]
      k == [known EXCEPT ![a] = After(a, rd.t)]
  IN
  /\ Votes(a, rd.t)
  /\ b > prom[a][rd.r]
  /\ Voted(a, rd.t)
  /\ prom' = p
  /\ IF Cardinality(by) < Quorum(rd.t.v)
     THEN /\ rounds' = Tidy([rs EXCEPT ![b] =
                [rd EXCEPT !.by = by, !.bbal = Max(@, abal[a][rd.r]),
                           !.bval = cur]], p, k, abal)
          /\ UNCHANGED pass
     ELSE \E val \in Results(rd, b, cur) :
          IF val.h = <<>>
          THEN /\ rounds' = Tidy([rs EXCEPT ![b] = Over], p, k, abal)
               /\ pass' = Through(rd.pass)
          ELSE /\ rounds' = Tidy([rs EXCEPT ![b] =
                    [ph |-> "A", r |-> rd.r, t |-> rd.t, val |-> val,
                     accs |-> {}, pass |-> rd.pass, op |-> rd.op,
                     by |-> IF MaxWipes > 0 THEN by ELSE {}]], p, k, abal)
               /\ UNCHANGED pass
  /\ UNCHANGED <<abal, aval, joined, asked, chosen, prog, wipes>>

Prepare(b, a) ==
  /\ rounds[b].ph = "P"
  /\ a \notin rounds[b].by
  /\ Promise(rounds, b, a, rounds[b])
  /\ UNCHANGED used

(***************************************************************************)
(* A round begins with its first promise: what it was before is of no      *)
(* interest to anybody. t is what the proposer knows, i the pass.          *)
(***************************************************************************)
Begin(a, r, op, t, cas, i) ==
  \E b \in Ballots :
    /\ rounds[b].ph = "-"
    /\ FreeBallots \/ \A c \in Ballots : rounds[c].ph = "-" => b <= c
    /\ used[op] < Budget[op]
    /\ used' = [used EXCEPT ![op] = @ + 1]
    /\ Promise(rounds, b, a,
               [ph |-> "P", r |-> r, op |-> op, t |-> t, cas |-> cas,
                pass |-> i, by |-> {}, bbal |-> 0, bval |-> None[r]])

BeginChange(a, t) == Begin(a, "C", "change", t, 0, 0)

BeginVoters(a, t) == Targets(t) # {} /\ Begin(a, "T", "voters", t, 0, 0)

(***************************************************************************)
(* ClusterCatalog::Accept at node a. The value is chosen when a majority   *)
(* of the voters that the proposer knew has accepted it, whether or not    *)
(* the proposer hears of it.                                               *)
(***************************************************************************)
Accept(b, a) ==
  LET rd == rounds[b]
      p == [prom EXCEPT ![a][rd.r] = b]
      ab == [abal EXCEPT ![a][rd.r] = b]
      k == [known EXCEPT ![a] = After(a, rd.t)]
      accs == rd.accs \cup {a}
      won == rd.ph = "A" /\ Cardinality(accs) >= Quorum(rd.t.v)
  IN
  /\ rd.ph \in {"A", "L"}
  /\ Votes(a, rd.t)
  /\ b >= prom[a][rd.r]
  /\ abal[a][rd.r] # b
  /\ Voted(a, rd.t)
  /\ prom' = p
  /\ abal' = ab
  /\ aval' = [aval EXCEPT ![a][rd.r] = rd.val]
  /\ rounds' = Tidy([rounds EXCEPT ![b] =
                  IF won THEN LateRound(rd)
                  ELSE IF rd.ph = "A" THEN [rd EXCEPT !.accs = accs]
                  ELSE rd], p, k, ab)
  /\ chosen' = IF won THEN [chosen EXCEPT ![rd.r] = @ \cup {rd.val}] ELSE chosen
  /\ pass' = IF won THEN Through(rd.pass) ELSE pass
  /\ prog' = IF won /\ rd.op = "change" THEN prog \cup {rd.t.e} ELSE prog
  /\ UNCHANGED <<joined, asked, used, wipes>>

(***************************************************************************)
(* ClusterCatalog::Learn: from the proposer, from gossip, or from the      *)
(* answer of a node that refuses. A node that knows more only refuses more,*)
(* and a vote teaches it what the vote needs. So this step matters only to *)
(* nodes that ask others after a wipe, and without R3c.                    *)
(***************************************************************************)
Learn(n, t) ==
  /\ MaxWipes > 0 \/ ~R3c
  /\ Len(t.h) > Len(known[n].h)
  /\ known' = [known EXCEPT ![n] = t]
  /\ rounds' = Tidy(rounds, prom, known', abal)
  /\ UNCHANGED <<prom, abal, aval, joined, asked, used, pass, chosen, above,
                 prog, wipes>>

(***************************************************************************)
(* R4. Steps 1 and 2: voters of t store it; once a majority has, these     *)
(* tell the names they have. They only get more, so all of them answer at  *)
(* once: that is when they know least. Without step 1 they store nothing.  *)
(* Without step 2 one of them, the leader, takes its own names.            *)
(***************************************************************************)
Has(n) == prom[n]["C"] > 0 \/ abal[n]["C"] > 0

SettleStore(i, a, t) ==
  LET S == (IF pass[i].ph = "store" THEN pass[i].S ELSE {}) \cup {a} IN
  /\ \/ /\ pass[i].ph = "-"
        /\ \A j \in Passes : j < i => pass[j].ph # "-"
        /\ ~t.s
     \/ pass[i].ph = "store" /\ pass[i].t = t /\ a \notin pass[i].S
  /\ a \in t.v
  /\ joined[a]
  /\ known' = IF R4s1 /\ Len(t.h) > Len(known[a].h)
              THEN [known EXCEPT ![a] = t] ELSE known
  /\ \E who \in IF R4s2 THEN {S} ELSE {{m} : m \in S} :
       pass' = [pass EXCEPT ![i] =
         IF Cardinality(S) < Quorum(t.v)
         THEN [ph |-> "store", t |-> t, S |-> S]
         ELSE [ph |-> IF R4s3 /\ \E m \in who : Has(m)
                      THEN "round" ELSE "finish", t |-> t]]
  /\ rounds' = Tidy(rounds, prom, known', abal)
  /\ UNCHANGED <<prom, abal, aval, joined, asked, used, chosen, above, prog,
                 wipes>>

\* Step 3, for the collection. The topology needs none: step 4 is itself a
\* round of the topology at the epoch of the pass.
SettleRound(i, a) ==
  /\ pass[i].ph = "round"
  /\ Begin(a, "C", "none", pass[i].t, 0, i)

\* Step 4. Propose tries again with what it learns when it is refused, so the
\* round may carry a newer topology than that of the pass.
SettleFinish(i, a, t) ==
  /\ pass[i].ph = "finish"
  /\ ~t.s
  /\ IF R4s4 THEN t.e = pass[i].t.e ELSE t.e >= pass[i].t.e
  /\ Begin(a, "T", "settle", t, pass[i].t.e, 0)

(***************************************************************************)
(* n loses its disk, and all that it knew and promised.                    *)
(***************************************************************************)
GiveUp(rd, n) ==
  IF Late = "counts" \/ rd.ph \notin {"P", "A"} THEN rd
  ELSE IF n \notin rd.by \cup (IF rd.ph = "A" THEN rd.accs ELSE {}) THEN rd
  ELSE IF rd.ph = "P" \/ Late = "dropped" THEN Over
  ELSE LateRound(rd)

Wipe(n) ==
  /\ wipes < MaxWipes
  /\ joined[n]
  /\ wipes' = wipes + 1
  /\ prom' = [prom EXCEPT ![n] = Zero]
  /\ abal' = [abal EXCEPT ![n] = Zero]
  /\ aval' = [aval EXCEPT ![n] = None]
  /\ known' = [known EXCEPT ![n] = T0]
  /\ joined' = [joined EXCEPT ![n] = R5 = "off"]
  /\ pass' = [i \in Passes |->
               IF pass[i].ph = "store" THEN [pass[i] EXCEPT !.S = @ \ {n}]
               ELSE pass[i]]
  /\ rounds' = [b \in Ballots |-> GiveUp(rounds[b], n)]
  /\ UNCHANGED <<asked, used, chosen, above, prog>>

(***************************************************************************)
(* R5, ClusterCatalog::TryJoin: n takes over from m, which votes, the      *)
(* highest promises, the values accepted last and the topology.            *)
(***************************************************************************)
JoinAnswer(n, m) ==
  /\ ~joined[n] /\ joined[m] /\ m \notin asked[n]
  /\ asked' = [asked EXCEPT ![n] = @ \cup {m}]
  /\ prom' = [prom EXCEPT ![n] = [r \in Regs |-> Max(@[r], prom[m][r])]]
  /\ abal' = [abal EXCEPT ![n] = [r \in Regs |-> Max(@[r], abal[m][r])]]
  /\ aval' = [aval EXCEPT ![n] = [r \in Regs |->
                IF abal[m][r] > abal[n][r] THEN aval[m][r] ELSE @[r]]]
  /\ known' = IF Len(known[m].h) > Len(known[n].h)
              THEN [known EXCEPT ![n] = known[m]] ELSE known
  /\ rounds' = Tidy(rounds, prom', known', abal')
  /\ UNCHANGED <<joined, used, pass, chosen, above, prog, wipes>>

Enough(n, V) == Cardinality(asked[n] \cap V) >= Quota(V)

\* The voters among whom n may have voted: those of the topology it knows
\* now; those before them until that is settled; and those of a topology that
\* it took over as accepted, if it is newer, since that may have been chosen.
JoinSets(n) ==
  LET t == known[n]
      a == aval[n]["T"]
  IN
  {t.v} \cup (IF t.s THEN {} ELSE {t.pv})
        \cup (IF Len(a.h) > Len(t.h) THEN {a.v, a.pv} ELSE {})

JoinDone(n) ==
  /\ ~joined[n]
  /\ IF R5 = "sets"
     THEN /\ \A V \in JoinSets(n) : Enough(n, V)
          /\ UNCHANGED <<prom, abal, aval>>
     ELSE LET V == known[n].v IN
          IF n \in V
          THEN Enough(n, V) /\ UNCHANGED <<prom, abal, aval>>
          \* Not a voter: it learns the records and has no votes to take over.
          ELSE /\ Cardinality(asked[n] \cap V) >= Quorum(V)
               /\ prom' = [prom EXCEPT ![n] = Zero]
               /\ abal' = [abal EXCEPT ![n] = Zero]
               /\ aval' = [aval EXCEPT ![n] = None]
  /\ joined' = [joined EXCEPT ![n] = TRUE]
  /\ asked' = [asked EXCEPT ![n] = {}]
  /\ UNCHANGED <<known, rounds, used, pass, chosen, above, prog, wipes>>

Next ==
  \/ \E a \in Nodes :
       \/ \E b \in Ballots : Prepare(b, a) \/ Accept(b, a)
       \/ \E t \in chosen["T"] :
            \/ BeginChange(a, t) \/ BeginVoters(a, t) \/ Learn(a, t)
            \/ \E i \in Passes : SettleStore(i, a, t) \/ SettleFinish(i, a, t)
       \/ \E i \in Passes : SettleRound(i, a)
       \/ Wipe(a) \/ JoinDone(a)
       \/ \E m \in Nodes : JoinAnswer(a, m)

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What must hold.                                                         *)
(***************************************************************************)
\* One history per register: of two chosen values one extends the other. So
\* no seq has two values, and no chosen change is lost.
OneHistory ==
  \A r \in Regs : \A v, w \in chosen[r] : Prefix(v.h, w.h) \/ Prefix(w.h, v.h)

\* An acceptor never votes at an epoch above the one it knows.
VotesWithinEpoch == ~above

\* Not an invariant: the counterexample is a run in which the voters change
\* twice and the collection is changed after each.
NoProgress == ~({2, 3} \subseteq prog)

(***************************************************************************)
(* The scenarios of the .cfg files.                                        *)
(***************************************************************************)
V1 == {n1}
V12 == {n1, n2}
V123 == {n1, n2, n3}
Shrink == {<<V123, {n2, n3}>>, <<{n2, n3}, {n3}>>}
Grow == {<<V1, V12>>, <<V12, V123>>}
Turn == {<<V12, V123>>, <<V123, {n2, n3}>>, <<{n2, n3}, {n3}>>}
Jump == {<<V1, V123>>}
Add == {<<V12, V123>>}
Drop == {<<V123, V12>>}
Rivals == {<<V123, V12>>, <<V123, {n2, n3}>>, <<V12, V1>>, <<{n2, n3}, {n3}>>}
Fixed == {}

\* change, voters, none, settle
Rounds(c, v, n, s) ==
  [change |-> c, voters |-> v, none |-> n, settle |-> s]
B1000 == Rounds(1, 0, 0, 0)
B1211 == Rounds(1, 2, 1, 1)
B2000 == Rounds(2, 0, 0, 0)
B2100 == Rounds(2, 1, 0, 0)
B2101 == Rounds(2, 1, 0, 1)
B2111 == Rounds(2, 1, 1, 1)
B2200 == Rounds(2, 2, 0, 0)
B2202 == Rounds(2, 2, 0, 2)
B2201 == Rounds(2, 2, 0, 1)
B2211 == Rounds(2, 2, 1, 1)
B2212 == Rounds(2, 2, 1, 2)
B2302 == Rounds(2, 3, 0, 2)
B3211 == Rounds(3, 2, 1, 1)
B3000 == Rounds(3, 0, 0, 0)
P0 == {}
P1 == 1..1
P2 == 1..2

=============================================================================
