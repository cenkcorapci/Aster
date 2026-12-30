# Membership model findings

The bounded TLC runs found ways to lose a previously chosen collection record
after a voter loses its durable state. The original takeover rule can collect
replies from the wrong voter set. Proposal promises from before the disk loss
can also invalidate recovery.

## 1. R5 asks the wrong voters when the voters are changing
The node uses the voters of the topology that it happens to hear first.

Adding a voter: config AsterMembershipR5Add, 16 states. Voters {1,2}, epoch 1.
1. Adding 3 (epoch 2) is accepted by 1 and 2, so chosen. 1 and 3 learn it, 2 does not.
2. 1 and 3 choose a change v of the collection at epoch 2.
3. 1 loses its disk. It asks 2, which knows epoch 1: Quota({1,2}) = 1, so 2 is enough.
   1 joins without v.
4. A proposer at epoch 1 gets 1 and 2 to choose w. v and w have the same seq.

Removing a voter: config AsterMembershipR5Drop, 17 states. Voters {1,2,3}, epoch 1.
1. Removing 3 (epoch 2) is chosen. 2 and 3 choose v at epoch 1.
2. 2 loses its disk, and asks 1, which knows epoch 2: Quota({1,2}) = 1. 1 does not have v.
3. 1 and 2 choose w at epoch 2. The settle pass has not run yet, and would come too late.

The model correction uses `R5 = "sets"` in `JoinDone`. Before voting, a node
without a `CLUSTER` file takes over promises, accepted values and records from
enough joined nodes in each relevant voter set to intersect any majority. It
counts only other nodes. The relevant sets are:

- The voters of the newest topology the recovering node has learned.
- The previous voters of that topology while it is unsettled.
- The current and previous voters of any recovered accepted topology newer
  than the newest learned topology.

The recovering node recomputes these sets after every answer. A node without
durable state follows the rule even if it is currently a nonvoter. The topology
record must remember the previous voters or the ID that was added or removed.
A settle pass may need the recovering node's vote to complete.

## 2. A promise forgotten by a node that comes back quickly
Config AsterMembershipLateCounts, 13 states, no change of voters needed. Voters {1,2,3}.
1. Two proposers, rounds 1 and 2, both have the promise of node 1.
2. 1 loses its disk, starts, takes over from 2 and 3, which have promised nothing yet.
3. Round 1 gets the promise of 2 and is accepted by 1 and 2: v is chosen.
4. Round 2 gets the promise of 3, which knows nothing of v. With the old promise of 1 that
   is a majority. 1 and 2 accept w. v is lost.
The original `MaintainCollection` waits one request timeout after a start
before it copies rows. The original `TryJoin` has no such wait before it
begins taking over votes.

The correction waits at least as long as every possible in-flight proposal
before beginning takeover of lost state. By then proposers that counted
promises from the lost incarnation have given up. Late deliveries of their
already-sent requests are covered by `LateUnacked`. `LateFree` additionally
allows ballots to start out of order. Use the maximum permitted timeout when
nodes can configure different timeouts. A node without durable state cannot
tell a fresh start from disk loss, so the wait also applies to a fresh join.
A bootstrap of a new cluster is independent of this wait.

## 3. Bootstrap requires replies from the configured seeds

A first seed that has lost its disk can create a second cluster if it
bootstraps while the other seeds are unreachable. Wait for every configured
peer seed to respond that it knows no topology before bootstrapping. This
scenario follows from the bootstrap condition and is outside the TLC model.
