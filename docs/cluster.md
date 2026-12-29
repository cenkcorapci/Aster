# Cluster

Several servers that keep copies of the same collections. When one of them fails, the others
go on with everything that was acknowledged. Available since 1.8.0, with `aster serve` and
`aster serve-rpc`.

**In short:** give every server the same list of nodes and the same API key. All nodes are
equal, so clients can talk to any of them. A collection is on three nodes unless you say
otherwise, and a write is acknowledged once two of them have it.

If you know Cassandra: the list of nodes, the replication factor, `ONE`/`QUORUM`/`ALL`,
last-write-wins, read repair and tombstones work as you expect. The differences are
[below](#compared-with-cassandra).

## Start three nodes

Each server needs a data directory of its own, an id, the list of all nodes and the key:

```bash
export ASTER_API_KEY=secret
export ASTER_CLUSTER_NODES=n1=10.0.0.1:7946,n2=10.0.0.2:7946,n3=10.0.0.3:7946

aster serve --data-dir /data --host 0.0.0.0 --port 8080 --node-id n1   # on 10.0.0.1
aster serve --data-dir /data --host 0.0.0.0 --port 8080 --node-id n2   # on 10.0.0.2
aster serve --data-dir /data --host 0.0.0.0 --port 8080 --node-id n3   # on 10.0.0.3
```

The addresses in the list are for the nodes among themselves, on a port of their own. Clients
use `--port` as before. To try it on one machine:
`docker compose -f deploy/docker/docker-compose.cluster.yml up`.

```bash
curl -s http://10.0.0.1:8080/ready                                  # {"ready":true}
curl -s -H 'X-Api-Key: secret' http://10.0.0.1:8080/v1/cluster      # all nodes and their state
```

## Configuration

The same in the file for `--config`, which all nodes can share when the id comes from
`ASTER_NODE_ID` or `--node-id`:

```toml
[cluster]
nodes = [
  "n1=10.0.0.1:7946",
  "n2=10.0.0.2:7946",
  "n3=10.0.0.3:7946",
]
replication_factor = 3
write_consistency = "quorum"
read_consistency = "quorum"
```

| Key | Default | Meaning |
| --- | --- | --- |
| `node_id` | | Which of the nodes this server is. Also `--node-id`, `ASTER_NODE_ID` |
| `nodes` | | Every node as `id=host:port`, up to 64. Also `--cluster-nodes`, `ASTER_CLUSTER_NODES`, separated by commas |
| `leaving` | none | Ids of nodes that give their collections away, see [removing a node](#remove-a-node) |
| `host` | `0.0.0.0` | Address to listen on for other nodes, at the port of this node in the list |
| `replication_factor` | 3, or the number of nodes if fewer | Copies of a collection that does not say |
| `write_consistency` | `quorum` | How many copies a write waits for, for collections that do not say |
| `read_consistency` | `quorum` | How many copies a read or a search asks, likewise |
| `request_timeout_ms` | 10000 | Longest time a request may take, up to 60000 |
| `repair_interval_seconds` | 3600 | How often copies are compared when nothing looks wrong |

`nodes` and `leaving` must be the same on all nodes, apart from the moment in which you
restart them one after the other to change them.

## Settings of a collection

Four settings are given when a collection is created and stay as they are, over the [HTTP API](tutorials/http-api.md) and in all
[client libraries](tutorials/client-libraries.md#clusters):

```bash
curl -s -H 'X-Api-Key: secret' -X PUT http://10.0.0.1:8080/v1/collections/products \
  -d '{"dimension":384,"replication_factor":3,"write_consistency":"quorum","read_consistency":"one"}'
```

A single request can ask for another level with `?consistency=one|quorum|all`.

- **`replication_factor`** is how many nodes have every document. When [nodes come or go](#change-the-nodes),
  copies are made or removed in the background, and reads and writes go on meanwhile. `GET` on the
  collection shows `"moving":true` until that is done, and in `replicas` who has a copy.
- **`virtual_nodes`** splits the collection, see [below](#virtual-nodes).
- **`write_consistency`** and **`read_consistency`** say how many copies must answer:

| Level | Of 3 copies | Of 2 copies | Goes on when a node is down |
| --- | --- | --- | --- |
| `one` | 1 | 1 | Yes, as long as one copy is left |
| `quorum` | 2 | 2 | With 3 copies one may be down, with 5 two; with 2 copies none |
| `all` | 3 | 2 | No |

Until 1.8.1 the first three could be changed later. Since 1.9.0 they are fixed, because a wrong
moment for such a change is a way to lose guarantees that nobody needs. Every request can still
ask for another level.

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

### Which levels to choose

| Write | Read | You get |
| --- | --- | --- |
| `quorum` | `quorum` | The default. Every read and search sees all acknowledged writes, and one of three nodes can fail |
| `all` | `one` | The same guarantee and the fastest searches, but no writes while a copy is down |
| `quorum` | `one` | Fast searches that can miss the latest writes, usually by milliseconds |
| `one` | `one` | The fastest and least safe: a write that only one node has is lost with that node |

The rule: when the copies written plus the copies read are more than the replication factor,
reads see every acknowledged write.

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
- **Schema changes need a majority of all nodes.** Creating, changing and dropping collections,
  and moving copies, is agreed upon by more than half of the nodes in the list. Of several who
  create a collection at once, one succeeds.

Not covered: transactions over several documents, and clocks that are off by more than an hour.
Keep NTP running.

## When a node fails

Nothing has to be done. The others notice within about 4 seconds; until then, a request that
needs an answer from the node may take a second longer. Collections with enough copies left go on. When the node is
back, it compares its copies with the others and fetches what it missed.

- **The disk is lost.** Start the node with the same id and an empty data directory. It answers
  requests only once it knows what the others decided, and copies its collections from them,
  beginning after `request_timeout_ms`.
  Do this for one node at a time, and never for a majority: what only the lost disks had is gone.
- **The node will not come back.** [Remove it](#remove-a-node). Its collections are copied to
  other nodes, if there are more nodes than copies.
- **More than half of the nodes are down.** Reads and writes with `one` still work where a copy
  is left, and everything else returns 503.

A cluster does not replace [backups](tutorials/database-management.md): a mistaken delete is
replicated like any other write.

## Change the nodes

Change the list on all nodes, then restart them one after the other. Before going on to the next
one, wait until `/ready` of the restarted one returns 200. **Add or remove one node at a time.**

### Add a node

1. Add it to `nodes` everywhere and restart the old nodes one after the other.
2. Start the new one.

Collections are spread by hashing their name with the ids of the nodes, so some of them move to
the new node once it is up. The others stay.

### Remove a node

1. Put its id into `leaving` on all nodes, and restart them one after the other.
2. Wait until no collection has it in `replicas` or shows `"moving":true`.
3. Stop it, take it off `nodes` and `leaving`, and restart the others one after the other.

If the node is lost anyway, start with step 3. Copies that were being made on it are given up,
and made elsewhere.

### Grow a single server

1. Update it to 1.8.0 or newer, and restart it as the first node of the list, with its data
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
| `GET /ready` | 200 if the node takes requests, otherwise 503. After a start, that is once it has reached all other nodes, or a majority after 10 seconds. No key needed. For load balancers and readiness probes |
| `GET /v1/cluster` | Every node with `up`, `ready`, and in `error` what is wrong |
| `GET /metrics` | `cluster_nodes_up`, `read_repairs_total`, `repaired_rows_total` |

- **Clients** can be given any node, or a load balancer that checks `/ready`. The Python client
  also takes several nodes, and tries the next if it cannot connect to one.
- **On Kubernetes**, use a StatefulSet with `/ready` as the readiness probe, and take the pod's
  name as the id. Give each pod a service of its own with `publishNotReadyAddresses: true`, and
  use those as the addresses in `nodes`. A headless service is not enough: the pods get new
  addresses when they restart, and the cluster's DNS can give out the old ones for half a minute.
- **Security.** The nodes check the API key of each other, but their traffic is not encrypted.
  Keep their port inside a private network, or use WireGuard or the like.
- **Limits of a collection** are checked by each copy. `max_qps` therefore counts the searches
  that reach a copy, not all of them.
- **Updates.** Restart one node at a time with the new version, and wait for `/ready`. Collections
  with columns, `ttl_seconds` or virtual nodes can be created once all nodes have 1.9.0.

## Limits of this version

- **Virtual nodes are chosen once.** The number of parts of a collection cannot change later.
- Up to 64 nodes. There are no racks or data centers: all nodes should be near each other.
- Nodes are configured, not discovered.
- Names of dropped collections are remembered forever, in a few bytes each.

## Compared with Cassandra

| | Cassandra | Aster |
| --- | --- | --- |
| Placement | Rows, by a hash ring | Whole collections or their virtual nodes, by rendezvous hashing |
| Nodes | Found by gossip from seeds | Listed in the configuration; heartbeats tell who is up |
| Virtual nodes | Per node, 16 by default | Per collection, 1 by default |
| Replication | Per keyspace | Per collection, decided when it is created |
| Consistency | Per request | Default per collection, overridden per request |
| Deletes | Forgotten after `gc_grace_seconds` | Forgotten when all copies have them |
| Schema and membership | Paxos (since 5.1) | Paxos for collections and where their copies are |
| Repair | `nodetool repair`, hints | Automatic: after failures and every hour |

Why whole collections by default: a vector search has to ask every part of a collection anyway. With a
complete copy on a node, that node answers alone, with one index and full accuracy.

## How this is checked

- [TLA+ models](../tla/README.md) of the protocol: growing, shrinking and replacing copies, giving
  that up half-way, lost disks, failures at any time, and forgetting deletes. They came before the code.
- `cluster_test` runs several nodes in one process, also with the thread and address
  sanitizers.
- `aster/qa/cluster_fuzz.py` kills, freezes and wipes real server processes and moves copies
  while clients write, read and search, and checks every single answer.
