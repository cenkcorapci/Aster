"""Checks a cluster of real server processes while things go wrong.

    python3 aster/qa/cluster_fuzz.py BINARY [--seed 1] [--seconds 45] [--nodes 3]

Clients write, delete, read and search through any node while nodes are killed,
frozen, wiped and restarted and the collection changes its virtual-node count.
Some documents expire. Every document belongs to
one client, which therefore knows what it may read: the last value that was
acknowledged, or one whose write failed later and may still take effect. A write
that was given up without an answer may do so at any time, as its node may have
been frozen with the request. In the
end all copies must be the same. Prints the seed and exits with 1 otherwise.
"""

import argparse
import atexit
import http.client
import json
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

parser = argparse.ArgumentParser()
parser.add_argument("binary")
parser.add_argument("--seed", type=int, default=1)
parser.add_argument("--seconds", type=float, default=45)
parser.add_argument("--nodes", type=int, default=3)
parser.add_argument("--virtual-nodes", type=int, default=1)
parser.add_argument("--clients", type=int, default=6)
parser.add_argument("--keys", type=int, default=25, help="per client")
args = parser.parse_args()
if args.nodes < 1:
    parser.error("--nodes must be at least one")

KEY = "fuzz-secret"
root = tempfile.mkdtemp(prefix=f"aster-cluster-{args.seed}-")
failures = []
counts = {}
count_lock = threading.Lock()


def count(what):
    with count_lock:
        counts[what] = counts.get(what, 0) + 1


def free_ports(n):
    # Not from the range the system takes ports of outgoing connections from:
    # one of those could be in use again when a node starts.
    ports = []
    port = 10000 + os.getpid() * 37 % 20000
    while len(ports) < n:
        port += 1
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                ports.append(port)
            except OSError:
                pass
    return ports


ports = free_ports(2 * args.nodes)
ids = [f"n{i + 1}" for i in range(args.nodes)]
addresses = [f"127.0.0.1:{port}" for port in ports[: args.nodes]]
seeds = ",".join(addresses[:3])
http_ports = ports[args.nodes :]


def write_config(i):
    path = os.path.join(root, ids[i] + ".toml")
    with open(path, "w") as f:
        f.write(
            "[catalog]\nmemtable_flush_bytes = 20000\nidle_compaction_ms = 300\n"
            "[cluster]\nrequest_timeout_ms = 3000\nrepair_interval_seconds = 3\n"
        )
    return path


class Node:
    def __init__(self, i):
        self.i = i
        self.dir = os.path.join(root, ids[i])
        self.process = None
        self.frozen = False

    def start(self):
        env = dict(
            os.environ,
            ASTER_API_KEY=KEY,
            ASTER_CLUSTER_KEY=KEY,
            ASTER_NODE_ID=ids[self.i],
            ASTER_CLUSTER_ADDRESS=addresses[self.i],
            ASTER_CLUSTER_SEEDS=seeds,
        )
        with open(self.dir + ".log", "ab") as log:
            self.process = subprocess.Popen(
                [
                    args.binary,
                    "serve",
                    "--data-dir",
                    self.dir,
                    "--port",
                    str(http_ports[self.i]),
                    "--config",
                    write_config(self.i),
                ],
                env=env,
                stdout=log,
                stderr=log,
            )

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.wait()
        self.process = None
        self.frozen = False

    def signal(self, s):
        self.process.send_signal(s)
        self.frozen = s == signal.SIGSTOP


nodes = [Node(i) for i in range(args.nodes)]


@atexit.register
def stop_nodes():
    for node in nodes:
        if node.process is not None:
            node.kill()


class Connections:
    """One thread's connections to all nodes."""

    def __init__(self, timeout=6):
        self.timeout = timeout
        self.open = {}
        self.gave_up = False  # on the last request, which may still be done

    def call(self, i, method, path, body=None):
        """Status and answer; status 0 when there was none."""
        self.gave_up = False
        for attempt in range(2):
            reused = i in self.open
            c = self.open.get(i) or http.client.HTTPConnection(
                "127.0.0.1", http_ports[i], timeout=self.timeout
            )
            self.open[i] = c
            try:
                c.request(
                    method, path, None if body is None else json.dumps(body), {"X-Api-Key": KEY}
                )
                r = c.getresponse()
                text = r.read()
                return r.status, json.loads(text)
            except ConnectionRefusedError:
                self.open.pop(i).close()
                return 0, None
            except TimeoutError:
                self.open.pop(i).close()
                self.gave_up = True
                return 0, None
            except (OSError, http.client.HTTPException):
                self.open.pop(i).close()
                if not reused:
                    return 0, None
                # A second try would be another write.
                if method != "GET" and not path.endswith("/search"):
                    return 0, None
        return 0, None


stop = threading.Event()


def fail(text):
    failures.append(text)
    stop.set()


NAME = "/v1/collections/c"


def client(number):
    rng = random.Random(args.seed * 1000 + number)
    http_ = Connections()
    # key -> values it may have, oldest first; None = deleted or never written.
    possible = {f"k{number}-{j}": [None] for j in range(args.keys)}
    late = {key: set() for key in possible}  # what may come back at any time
    version = 0
    history = {key: [] for key in possible}
    expires = {}  # version -> when it may, and when it must have gone

    def settle(key):
        """Puts None where a version may have expired, or has."""
        now = time.time()
        for v in [v for v in possible[key] if v in expires]:
            first, last = expires[v]
            at = possible[key].index(v)
            if now > last:
                possible[key][at] = None
            elif now >= first and None not in possible[key][at + 1 : at + 2]:
                possible[key].insert(at + 1, None)
        if any(v in expires and now >= expires[v][0] for v in late[key]):
            late[key].add(None)

    def columns(value):
        return {"v": value, "word": f"w{value}"}

    def vector(key, value):
        return [float(number), float(key.split("-")[1]), float(value)]

    def observe(key, value, how):
        if value in late[key]:
            if value not in possible[key]:
                possible[key].append(value)
                count("late write")
            return
        if value not in possible[key]:
            fail(f"{how} {key} = {value}, expected one of {possible[key]}")
            return
        # Older ones are out of the race now.
        at = len(possible[key]) - 1 - possible[key][::-1].index(value)
        possible[key] = possible[key][at:]

    while not stop.is_set():
        node = rng.randrange(args.nodes)
        key = rng.choice(list(possible))
        what = rng.random()
        version += 1
        ttl = {"ttl_seconds": rng.randint(1, 3)} if rng.random() < 0.2 else {}
        begin = time.time()
        if what < 0.35 or what > 0.95:
            some = {key}
            if what > 0.95:
                some |= {rng.choice(list(possible)) for _ in range(8)}
            some = sorted(some)
            if len(some) == 1:
                status, _ = http_.call(
                    node,
                    "PUT",
                    f"{NAME}/docs/{key}",
                    {
                        "vector": vector(key, version),
                        "columns": columns(version),
                        "metadata": str(version),
                        **ttl,
                    },
                )
            else:
                status, _ = http_.call(
                    node,
                    "POST",
                    f"{NAME}/docs",
                    {
                        "docs": [
                            {
                                "id": k,
                                "vector": vector(k, version),
                                "columns": columns(version),
                                "metadata": str(version),
                                **ttl,
                            }
                            for k in some
                        ]
                    },
                )
            if ttl:
                # The clocks of the nodes are the same here.
                expires[version] = (
                    begin + ttl["ttl_seconds"] - 0.05,
                    time.time() + ttl["ttl_seconds"] + 0.05,
                )
            for k in some:
                history[k].append(version)
                if status == 200:
                    possible[k] = [version]
                else:
                    possible[k].append(version)
                    if http_.gave_up:
                        late[k].add(version)
            count("write" if status == 200 else f"write {status}")
            if status not in (0, 200, 503):
                fail(f"write answered {status}")
        elif what < 0.45:
            status, _ = http_.call(node, "DELETE", f"{NAME}/docs/{key}")
            if status == 200:
                possible[key] = [None]
            else:
                possible[key].append(None)
                if http_.gave_up:
                    late[key].add(None)
            count("delete" if status == 200 else f"delete {status}")
        elif what < 0.75:
            status, answer = http_.call(node, "GET", f"{NAME}/docs/{key}")
            count(f"read {status}")
            settle(key)
            if status == 200:
                value = int(answer["metadata"])
                if answer["vector"] != vector(key, value) or answer["columns"] != columns(value):
                    fail(f"mixed document {answer}")
                observe(key, value, "read")
            elif status == 404:
                if answer["error"] != "document not found":
                    fail(f"read: {answer}")
                else:
                    observe(key, None, "read")
            elif status not in (0, 503):
                fail(f"read answered {status} {answer}")
        else:
            settle(key)
            values = possible[key] + [v for v in late[key] if v not in possible[key]]
            near = values[-1] if values[-1] is not None else 0
            before = values
            by_word = rng.random() < 0.3
            if by_word and history[key] and rng.random() < 0.5:
                near = rng.choice(history[key][-3:])  # often an old one
            if by_word:
                status, answer = http_.call(
                    node,
                    "POST",
                    f"{NAME}/search",
                    {
                        "match": {"column": "word", "text": f"w{near}"},
                        "top_k": 100,
                        "columns": ["v"],
                    },
                )
            else:
                status, answer = http_.call(
                    node, "POST", f"{NAME}/search", {"vector": vector(key, near), "top_k": 5}
                )
            count(f"{'match' if by_word else 'search'} {status}")
            settle(key)
            values = possible[key] + [v for v in late[key] if v not in possible[key]]
            # It may have expired on the way.
            ever = values + before
            if status == 200 and by_word:
                found = {h["id"]: h["columns"]["v"] for h in answer["hits"]}
                if len(found) != len(answer["hits"]):
                    fail(f"match: duplicates in {answer}")
                if any(v != near for v in found.values()):
                    fail(f"match w{near} gave {answer}")
                if values == [near] and near and key not in found:
                    fail(f"match missed {key} = {values}: {answer}")
                if key in found and near not in ever:
                    fail(f"match saw an old {key}: {answer} {values}")
            elif status == 200:
                found = {h["id"]: h["score"] for h in answer["hits"]}
                if len(found) != len(answer["hits"]):
                    fail(f"search: duplicates in {answer}")
                if None not in values and len(values) == 1:
                    if found.get(key) != 0:
                        fail(f"search near {key} = {values} gave {answer}")
                if set(ever) == {None} and key in found:
                    fail(f"search found {key}, which was deleted: {answer}")
                if len(answer["hits"]) == 5 and key in found:
                    observe_score = found[key]
                    if not any(
                        v is not None
                        and abs(-((v - near) ** 2) - observe_score)
                        <= 1e-3 * (1 + abs(observe_score))
                        for v in ever
                    ):
                        fail(f"search saw an old {key}: {answer} {values}")
            elif status not in (0, 503):
                fail(f"search answered {status} {answer}")
    results[number] = {k: v + list(late[k]) for k, v in possible.items()}
    all_expires.update({(number, v): at for v, at in expires.items()})


results = {}
all_expires = {}


def ready(connections, i):
    status, _ = connections.call(i, "GET", "/ready")
    return status == 200


def wait_ready(connections, who, seconds=90):
    end = time.time() + seconds
    while time.time() < end:
        status, view = connections.call(0, "GET", "/v1/cluster")
        if (
            status == 200
            and {n["id"] for n in view["nodes"] if n["state"] == "normal"} == set(ids)
            and view["settled"]
            and all(ready(connections, i) for i in who)
        ):
            return True
        time.sleep(0.05)
    return False


def create_collection(connections):
    settings = {
        "dimension": 3,
        "metric": "l2",
        "index": "flat",
        "columns": {"v": "int", "word": {"type": "string", "search": True}},
        "virtual_nodes": args.virtual_nodes,
        "replication_factor": min(args.nodes, 3),
    }
    end = time.time() + 40
    while True:
        status, answer = connections.call(0, "PUT", NAME, settings)
        if status == 201 or connections.call(0, "GET", NAME)[0] == 200:
            return
        if status not in (0, 503) or time.time() >= end:
            sys.exit(f"create: {status} {answer}; logs and data: {root}")
        time.sleep(0.1)


def trouble():
    rng = random.Random(args.seed)
    http_ = Connections(timeout=8)
    end = time.time() + args.seconds
    wiped = None
    while time.time() < end and not stop.is_set():
        time.sleep(rng.uniform(0.05, 1.0))
        if wiped is not None and ready(http_, wiped):
            wiped = None
        node = rng.choice(nodes)
        what = rng.random()
        if node.process is None:
            node.start()
            count("start")
        elif node.process.poll() is not None:
            fail(f"node {ids[node.i]} ended by itself: {node.process.returncode}")
        elif node.frozen:
            node.signal(signal.SIGCONT)
        elif what < 0.35:
            node.kill()
            count("kill")
        elif what < 0.6:
            node.signal(signal.SIGSTOP)
            count("freeze")
        elif what < 0.75:
            status, info = http_.call(node.i, "GET", NAME)
            if status != 200 or info["moving"] or info.get("resizing_to") is not None:
                continue
            parts = rng.choice([n for n in (1, 2, 4) if n != info["virtual_nodes"]])
            status, answer = http_.call(node.i, "PATCH", NAME, {"virtual_nodes": parts})
            count(f"resize {status}")
            if status not in (0, 200, 409, 503):
                fail(f"resize answered {status} {answer}")
        elif what < 0.85 and wiped is None:
            # Losing one disk at a time is what replication is for: only while
            # every other copy is whole and there are at least two.
            others = [n for n in nodes if n is not node]
            if any(n.process is None or n.frozen for n in others):
                continue
            if not all(ready(http_, n.i) for n in nodes):
                continue
            status, info = http_.call(others[0].i, "GET", NAME)
            if (
                status != 200
                or info["moving"]
                or info.get("resizing_to") is not None
                or len(info["replicas"]) < 3
            ):
                continue
            node.kill()
            shutil.rmtree(node.dir)
            node.start()
            wiped = node.i
            count("wipe")
    stop.set()


for n in nodes:
    n.start()
control = Connections(timeout=10)
if not wait_ready(control, range(args.nodes)):
    sys.exit(f"the cluster did not start, see {root}")
create_collection(control)
threads = [threading.Thread(target=client, args=(i,)) for i in range(args.clients)]
for t in threads:
    t.start()
trouble()
for t in threads:
    t.join()

for n in nodes:
    if n.process is None:
        n.start()
    elif n.frozen:
        n.signal(signal.SIGCONT)
if not failures and not wait_ready(control, range(args.nodes)):
    fail("not every node became ready again: " + str(control.call(0, "GET", "/v1/cluster")))
if not failures:
    end = time.time() + 40
    while time.time() < end:
        status, info = control.call(0, "GET", NAME)
        if (
            status == 200
            and not info["moving"]
            and info.get("resizing_to") is None
            and (info["virtual_nodes"] > 1 or len(info["replicas"]) == min(args.nodes, 3))
        ):
            break
        time.sleep(0.1)
    else:
        fail(f"the last move did not end: {info}")
if not failures:
    time.sleep(0.5)
    end = time.time() + 30
    different = None
    while time.time() < end:
        different = None
        for number, possible in results.items():
            for key, values in possible.items():
                if any((number, v) in all_expires for v in values):
                    values = values + [None]
                got = []
                for i in range(args.nodes):
                    status, answer = control.call(i, "GET", f"{NAME}/docs/{key}?consistency=one")
                    got.append(
                        int(answer["metadata"])
                        if status == 200
                        else None
                        if status == 404
                        else f"error {status}"
                    )
                if len(set(got)) != 1 or got[0] not in values:
                    different = f"copies of {key}: {got}, expected {values}"
        if different is None:
            break
        time.sleep(0.5)
    if different:
        fail(different)

stop_nodes()
print(f"seed {args.seed}, {args.nodes} nodes:", dict(sorted(counts.items())))
if failures:
    print(f"FAILED: {failures[0]}\nlogs and data: {root}")
    sys.exit(1)
shutil.rmtree(root)
print("ok")
