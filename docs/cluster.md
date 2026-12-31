# Cluster

Several servers that keep copies of the same collections. When one of them fails, the others
go on with everything that was acknowledged. Available since 1.8.0, with `aster serve` and
`aster serve-rpc`.

Give each server a unique ID, its own advertised address, the same cluster key
and, if clients must authenticate, the same API key. Seed addresses let nodes
discover the cluster. Clients can connect to any ready node. By default a
collection has up to three copies, and a write waits for a majority.

## Start three nodes

Configure the seeds in the same order on all three nodes. The first seed initializes a new
cluster after the other configured seeds report that they know of no existing cluster.

```bash
export ASTER_API_KEY=secret
export ASTER_CLUSTER_KEY=cluster-secret
export ASTER_CLUSTER_SEEDS=10.0.0.1:7946,10.0.0.2:7946,10.0.0.3:7946

# Run each command on the corresponding host.
aster serve --data-dir /data --host 0.0.0.0 --port 8080 --node-id n1 --cluster-address 10.0.0.1:7946
aster serve --data-dir /data --host 0.0.0.0 --port 8080 --node-id n2 --cluster-address 10.0.0.2:7946
aster serve --data-dir /data --host 0.0.0.0 --port 8080 --node-id n3 --cluster-address 10.0.0.3:7946
```

The cluster addresses are for traffic between nodes. Clients connect to port 8080. To try it
on one machine, run `docker compose -f deploy/docker/docker-compose.cluster.yml up`.

```bash
curl -s http://10.0.0.1:8080/ready
curl -s -H 'X-Api-Key: secret' http://10.0.0.1:8080/v1/cluster
```

## Configuration

A TOML example for the first node:

```toml
[cluster]
node_id = "n1"
address = "10.0.0.1:7946"
seeds = ["10.0.0.1:7946", "10.0.0.2:7946", "10.0.0.3:7946"]
key = "cluster-secret"
datacenter = "dc1"
rack = "rack1"
replication_factor = 3
write_consistency = "quorum"
read_consistency = "quorum"
```

| Key | Default | Meaning |
| --- | --- | --- |
| `node_id` | | Unique node ID. Also `--node-id` or `ASTER_NODE_ID` |
| `address` | | Advertised cluster address as `host:port`. Also `--cluster-address` or `ASTER_CLUSTER_ADDRESS` |
| `seeds` | none | Ordered addresses of some nodes. Also `--cluster-seeds` or `ASTER_CLUSTER_SEEDS`, separated by commas |
| `datacenter` | `dc1` | Data center of this node. Also `--datacenter` or `ASTER_DATACENTER` |
| `rack` | `rack1` | Rack within the data center. Also `--rack` or `ASTER_RACK` |
| `voters` | 5 | Target number of nodes that vote on schema and membership changes, from 1 to 9 |
| `host` | `0.0.0.0` | Bind address for cluster traffic, at the port in `address` |
| `key` | | Cluster key, the same on every node. Also `--cluster-key` or `ASTER_CLUSTER_KEY`. Required. Not the API key |
| `replication_factor` | 3, or the number of nodes if fewer | Copies of a collection that does not specify a factor |
| `write_consistency` | `quorum` | Default number of copies a write waits for |
| `read_consistency` | `quorum` | Default number of copies a read or a search asks |
| `request_timeout_ms` | 10000 | Longest time a request may take, up to 60000 |
| `repair_interval_seconds` | 3600 | How often copies are compared when nothing looks wrong |

## Settings of a collection

Collections take these settings when they are created, over the [HTTP API](tutorials/http-api.md) and in all
[client libraries](tutorials/client-libraries.md#clusters). In a cluster, `PATCH` can later change
`replication_factor`, `datacenters`, the consistency defaults and `virtual_nodes`:

```bash
curl -s -H 'X-Api-Key: secret' -X PUT http://10.0.0.1:8080/v1/collections/products \
  -d '{"dimension":384,"replication_factor":3,"write_consistency":"quorum","read_consistency":"one"}'
```

A single request can override the default with `?consistency=local_quorum` or any level below.

- **`replication_factor`** is how many nodes have every document. When [nodes come or go](#change-the-nodes),
  copies are made or removed in the background, and reads and writes go on meanwhile. `GET` on the
  collection shows `"moving":true` until that is done, and in `replicas` who has a copy.
- **`datacenters`** pins the number of copies in each data center. For example,
  `"datacenters":{"west":3,"east":2}` sets the replication factor to 5.
  Each data center must have enough nodes. If you also send `replication_factor`,
  it must equal the sum. Without this setting, copies are spread across data centers
  as evenly as possible. Within each data center, each rack gets one copy before
  any rack gets another.
- **`virtual_nodes`** splits the collection, see [below](#virtual-nodes).
- **`write_consistency`** and **`read_consistency`** say how many copies must answer:

| Level | Of 3 copies | Of 2 copies | Goes on when a node is down |
| --- | --- | --- | --- |
| `one` | 1 | 1 | Yes, as long as one copy is left |
| `quorum` | 2 | 2 | With 3 copies one may be down, with 5 two; with 2 copies none |
| `all` | 3 | 2 | No |

The scoped levels use the data center of the node that handles the request.

| Scoped level | Copies needed |
| --- | --- |
| `local_one` | One in the local data center, or any copy if the collection has none there |
| `local_quorum` | A majority in the local data center, or a global quorum if the collection has none there |
| `each_quorum` | A majority in every data center that has copies |

A cluster accepts changes to these defaults and placement through
`PATCH /v1/collections/{name}`. Send `"datacenters":{}` to return to automatic
placement. Changing the replica layout can take time. Reads and writes at
scoped quorum levels use the old and new placement while copies move.

### Virtual nodes

Without them, each copy of a collection is whole and on one node. With `"virtual_nodes": 16`
(up to 64), the documents are divided by the hash of their ids into 16 parts, and each part finds
its own nodes:

- **A collection can be larger than one node**, and all nodes share its writes.
- **When a node fails**, its work goes to all others instead of to one or two, and they copy only
  parts when it is replaced.
- **When a node is added**, some parts move there, not everything or nothing.

| Your collection | `virtual_nodes` |
| --- | --- |
| Fits on a node, and searches should be cheap | 1, the default |
| On more nodes than it has copies | 2 to 4 times the number of nodes, such as 16 for 6 |
| On as many nodes as copies | 1. All nodes have everything anyway |

A search asks every part and joins what they find, so it costs more in all: many small indexes
take more work than a large one. On a single server that is all it does. Limits such as
`max_vectors` are shared out among the parts, which are filled a little unevenly.

**Changing the number** is a `PATCH` of the collection with `"virtual_nodes": N`, on a single server
or in a cluster. The call returns once the change has begun. It goes on in the background, on the
lowest-numbered node that is up, and survives restarts; if that node fails, another one takes over.
Quorum reads, writes and searches continue during the change. A `GET`
shows `"virtual_nodes"`, the number that reads use, and while the change runs `"resizing_to"`.
Another change while one is under way is refused with 409, except back to the number it started
from while the copy is running, which cancels it. The collection needs about twice its disk space
while it changes, and the old parts are removed when it is done. See the quorum guarantees in
[consistency](consistency.md#why-changing-the-number-of-virtual-nodes-preserves-quorum-writes).

### Which levels to choose

| Write | Read | You get |
| --- | --- | --- |
| `quorum` | `quorum` | The default. Every read and search sees all acknowledged writes, and one of three nodes can fail |
| `all` | `one` | The same guarantee and the fastest searches, but no writes while a copy is down |
| `quorum` | `one` | Fast searches that can miss the latest writes, usually by milliseconds |
| `one` | `one` | The fastest and least safe: a write that only one node has is lost with that node |

The rule: when the copies written plus the copies read are more than the replication factor,
reads see every acknowledged write. For scoped levels, the sets must overlap
in a data center. In particular, a `local_quorum` read sees writes acknowledged
at `local_quorum` in the same data center, or at `each_quorum` or `all`.
A remote data center sees a locally acknowledged write after it receives or
repairs the write. A data center with a single copy cannot tolerate that copy
losing its disk. Replica moves and resizes wait for enough copies in each data
center to recover writes acknowledged there.

Three nodes with three copies are the smallest cluster that survives a failure without losing
a guarantee. Two nodes do not: a majority of two is two.

## What you can rely on

This adds to the [guarantees of one server](consistency.md), which stay as they are.

- **An acknowledged write is on as many nodes as the level says**, in the write-ahead log of
  each.
- **A write without an answer may take effect at any time**, even after a later one, if its node
  was only stuck. Where that matters, send a `timestamp` of your own with every write.
- **A write that fails with 503 may still take effect.** Some copies can have it, and they pass
  it on. Send it again, which is safe.
- **A `quorum` read repairs.** If copies differ, it returns the newest version, and only after a
  majority has it. A later read therefore never goes back to an older one.
- **Searches count too.** A `quorum` search asks a majority of the copies, joins what they
  found, and leaves out versions that have been replaced or deleted.
- **The newest timestamp wins.** The coordinating node takes it from its clock, and moves it past
  a newer version that a copy has, so a later write wins even if the clocks of the nodes differ
  a little. Two writes with exactly the same timestamp are settled by their content, equally on
  all nodes; a delete wins against both.
- **Deletes do not come back.** A copy forgets a delete only after every other copy has it, no
  matter how long one of them was down. There is no `gc_grace_seconds` to get wrong.
- **Schema changes need a majority of voters.** Voters agree on creating, changing and
  dropping collections, moving copies and changing membership. Any node can coordinate
  a change.

Not covered: transactions over several documents, and clocks that are off by more than an hour.
Keep NTP running.

## When a node fails

Nothing has to be done. The others notice within about 4 seconds; until then, a request that
needs an answer from the node may take a second longer. Collections with enough copies left go on. When the node is
back, it compares its copies with the others and fetches what it missed.

- **The disk is lost.** Start the node with the same ID, the same advertised address, and
  an empty data directory. It waits up to 60 seconds for proposals from its previous
  process to expire, then recovers promises and accepted values from the relevant voters
  before it answers for its copies. Copy repair then fetches the missing data. Recover one
  node at a time. A node that lost its disk and also changed address cannot rejoin until it
  is removed and started again as a new node.
- **A majority of voters is down.** Schema and membership changes return 503. Reads and
  writes depend on how many copies of the collection are still reachable and which
  consistency level the request uses.

A cluster does not replace [backups](tutorials/database-management.md): a mistaken delete is
replicated like any other write.

## Change the nodes

Start a new node with its own ID and address, an empty data directory and seed addresses
that reach the existing cluster. The new node joins through gossip. The other nodes keep
their existing configuration. Some collection copies move to the new node in the background.

To remove a node, send `DELETE /v1/cluster/nodes/{id}` to a ready node. The server
returns HTTP 202 after agreeing to drain the node. Its state becomes `leaving`, and
copies move away before the node disappears from the topology. Keep it running until
that move completes. The request returns an error if too few nodes would remain for a
collection’s replication factor or the count it requires in that data center.
To move a server to another data center, drain it and join it with a new node ID.

For a node that is already lost, add `?force=true` to skip draining. This still requires
a voter majority. Data that only the lost node held cannot be recovered.
A change of the voters waits while the cluster is still settling the previous one.

### Grow a single server

1. Update it to the current release and restart it as the first seed, with its data
   directory as it is.
2. Start the other nodes with empty data directories.

It becomes ready when a majority is there, and copies its collections to the others in the
background. Make a backup first. A directory that belongs to a node cannot be started without its
cluster settings, which guards against mistakes; to go back, delete the file `CLUSTER` in it.

Only one of the nodes may bring collections of its own. If two bring one of the same name, they
refuse to guess which is right and report a conflict in `/v1/cluster`.

## Operation

| Where | What |
| --- | --- |
| `GET /health` | The process runs. No key needed. For liveness probes |
| `GET /ready` | 200 if the node takes requests, otherwise 503. After a start, that is once its local copies are complete and it has reached a majority of voters or waited 10 seconds. No key needed. For load balancers and readiness probes |
| `GET /v1/cluster` | The topology epoch and settle status, and each node’s address, data center, rack, voter and readiness state |
| `GET /metrics` | `cluster_nodes_up`, `read_repairs_total`, `repaired_rows_total` |

- **Clients** can be given any node, or a load balancer that checks `/ready`. Every client
  also takes several addresses, uses the first, and tries the next if it cannot connect.
  An HTTP error stays with the address that answered. `metrics` returns the Prometheus text.
- **On Kubernetes**, use a StatefulSet with `/ready` as the readiness probe, and take the pod's
  name as the id. Give each pod a service of its own with `publishNotReadyAddresses: true`, and
  use those as seed and advertised addresses. A headless service is not enough: the pods get new
  addresses when they restart, and the cluster's DNS can give out the old ones for half a minute.
- **Security.** The nodes check the cluster key of each other, a greeting must name a valid
  node id, and gossip, votes and pushed records follow that id and the topology rules.
  The cluster key is separate from the API key that clients send.
  Each node keeps a key in `NODEKEY` in its data directory, mode 0600. A greeting is signed with
  that key, and carries a time. A greeting more than an hour off is refused, the same
  clock skew the cluster already allows. Once the cluster is known, a greeting that
  names a member is accepted from that signature when the member's key is already
  known. A member whose key changed, as after a lost disk, confirms the greeting at
  the address that member bound: the address the topology recorded when it
  joined, or the one its last accepted greeting named. Gossip does not choose
  that address, and a member is dialled there rather than at an address gossip
  heard. A greeting accepted before the cluster is known, or before that id is
  a member, does not become the member's key. Addresses heard then are dropped
  when the cluster becomes known. A join that is not accepted does not keep
  the address it asked with. A greeting names this node, or this node's
  address when the id is not known yet. A replay of a greeting is refused.
  A node that is not a member cannot rewrite another node's address. A node that does not
  know the cluster yet learns the topology by asking a seed or a voter, and ignores a
  topology that is pushed to it. Until then, gossip that did not come from a seed this
  node dialled may speak only of the sender. A node that is not a member cannot
  prepare or accept a topology ballot. A joining node asks a member to add it.
  A ballot round far ahead of the round already promised is refused. A voter
  reply or a recovered promise that is far ahead of the others is not
  adopted. A recovered promise that leaves no later ballot is not adopted.
  A greeting nonce is not forgotten while that greeting can still be
  replayed, including after the node restarts. After the cluster is known, a record is learned only when a
  quorum of the voters reported it. A refresh waits until the voters agree
  on each record, not only the topology.
  Gossip from a
  node that is not a member cannot pose as a duplicate of this node. A voter
  does not accept a topology older than the one it has already accepted. A
  pushed collection record has to be the next legal change of that collection.
  A request about a copy cannot install a topology or skip a collection change.
  A voter accepts a collection record only when it repeats the value already
  accepted, or when it is the next legal change of that collection. A voter
  learns a pushed topology only after it has accepted that record. After a
  node knows the cluster, it learns records from a voter. A stale answer
  starts that refresh instead of installing the record it carried. A voter
  learns a pushed collection record only after it has accepted that record;
  the other nodes learn it from a voter. Once a node knows the cluster, a
  seed answer counts only as the member whose bound address is that seed.
  The answer does not choose the member. A node that
  is not a member cannot hold up columns, expiry or virtual nodes by
  gossiping an older release.
  The traffic is not encrypted. Keep their port inside a private network, or use
  WireGuard or the like.
- **Limits of a collection** are checked by each copy. `max_qps` therefore counts the searches
  that reach a copy, not all of them.
- **Updates.** This release changes the internode protocol and the cluster state format.
  Upgrade all nodes together using a backup and a fresh cluster. Restore collections into
  the new cluster using the current release.

## Limits of this version

- **The number of virtual nodes belongs to the collection.** You can change it online;
  each part finds its own replicas.
- Names of dropped collections are remembered forever, in a few bytes each.

## Compared with Cassandra

| | Cassandra | Aster |
| --- | --- | --- |
| Placement | Rows, by a hash ring | Whole collections or their virtual nodes, by rendezvous hashing |
| Nodes | Found by gossip from seeds | Found by gossip from seeds |
| Virtual nodes | Per node, 16 by default | Per collection, 1 by default |
| Replication | Per keyspace | Per collection, and changeable later |
| Consistency | Per request | Default per collection, overridden per request |
| Deletes | Forgotten after `gc_grace_seconds` | Forgotten when all copies have them |
| Schema and membership | Paxos (since 5.1) | Paxos for collections, their copies and voter membership |
| Repair | `nodetool repair`, hints | Automatic: after failures and every hour |

Why whole collections by default: a vector search has to ask every part of a collection anyway. With a
complete copy on a node, that node answers alone, with one index and full accuracy.

## How this is checked

- [TLA+ models](../tla/README.md) of the protocol: growing, shrinking and replacing copies, giving
  that up half-way, lost disks, failures at any time, and forgetting deletes. They came before the code.
- `cluster_test` runs several nodes in one process, also with the thread and address
  sanitizers.
- `cluster_clock_test` checks the clock edge cases of a cluster: a quorum read
  after an acknowledged write, later writes from other coordinators, a write
  after a delete, a later write against a timestamp that is ahead, greeting
  times more than an hour off, and document expiry on every node.
- `aster/qa/cluster_fuzz.py` kills, freezes and wipes real server processes and moves copies
  while clients write, read and search, and checks every single answer.
