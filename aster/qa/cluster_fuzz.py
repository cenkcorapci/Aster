"""Checks a cluster of real server processes while things go wrong.

    python3 aster/qa/cluster_fuzz.py BINARY [--seed 1] [--seconds 45] [--nodes 3]

Clients write, delete, read and search through any node while nodes are killed,
frozen, wiped and restarted and collections are moved. Every document belongs to
one client, which therefore knows what it may read: the last value that was
acknowledged, or one whose write failed later and may still take effect. A write
that was given up without an answer may do so at any time, as its node may have
been frozen with the request. In the
end all copies must be the same. Prints the seed and exits with 1 otherwise.
"""

import argparse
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
parser.add_argument("--clients", type=int, default=6)
parser.add_argument("--keys", type=int, default=25, help="per client")
args = parser.parse_args()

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
cluster = ",".join(f"{n}=127.0.0.1:{ports[i]}" for i, n in enumerate(ids))
http_ports = ports[args.nodes:]
config = os.path.join(root, "aster.toml")
with open(config, "w") as f:
    f.write("[catalog]\nmemtable_flush_bytes = 20000\nidle_compaction_ms = 300\n"
            "[cluster]\nrequest_timeout_ms = 3000\nrepair_interval_seconds = 3\n")


class Node:
    def __init__(self, i):
        self.i = i
        self.dir = os.path.join(root, ids[i])
        self.process = None
        self.frozen = False

    def start(self):
        log = open(self.dir + ".log", "ab")
        env = dict(os.environ, ASTER_API_KEY=KEY, ASTER_NODE_ID=ids[self.i],
                   ASTER_CLUSTER_NODES=cluster)
        self.process = subprocess.Popen(
            [args.binary, "serve", "--data-dir", self.dir, "--port",
             str(http_ports[self.i]), "--config", config],
            env=env, stdout=log, stderr=log)

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.wait()
        self.process = None
        self.frozen = False

    def signal(self, s):
        self.process.send_signal(s)
        self.frozen = s == signal.SIGSTOP


nodes = [Node(i) for i in range(args.nodes)]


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
                "127.0.0.1", http_ports[i], timeout=self.timeout)
            self.open[i] = c
            try:
                c.request(method, path, None if body is None else json.dumps(body),
                          {"X-Api-Key": KEY})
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
        if what < 0.35 or what > 0.95:
            some = {key}
            if what > 0.95:
                some |= {rng.choice(list(possible)) for _ in range(8)}
            some = sorted(some)
            if len(some) == 1:
                status, _ = http_.call(node, "PUT", f"{NAME}/docs/{key}",
                                       {"vector": vector(key, version),
                                        "metadata": str(version)})
            else:
                status, _ = http_.call(
                    node, "POST", f"{NAME}/docs",
                    {"docs": [{"id": k, "vector": vector(k, version),
                               "metadata": str(version)} for k in some]})
            for k in some:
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
            if status == 200:
                value = int(answer["metadata"])
                if answer["vector"] != vector(key, value):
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
            values = possible[key] + [v for v in late[key] if v not in possible[key]]
            near = values[-1] if values[-1] is not None else 0
            status, answer = http_.call(
                node, "POST", f"{NAME}/search",
                {"vector": vector(key, near), "top_k": 5})
            count(f"search {status}")
            if status == 200:
                found = {h["id"]: h["score"] for h in answer["hits"]}
                if len(found) != len(answer["hits"]):
                    fail(f"search: duplicates in {answer}")
                if None not in values and len(values) == 1:
                    if found.get(key) != 0:
                        fail(f"search near {key} = {values} gave {answer}")
                if values == [None] and key in found:
                    fail(f"search found {key}, which was deleted: {answer}")
                if len(answer["hits"]) == 5 and key in found:
                    observe_score = found[key]
                    if not any(v is not None and
                               abs(-(v - near) ** 2 - observe_score) <= 1e-3 * (1 + abs(observe_score))
                               for v in values):
                        fail(f"search saw an old {key}: {answer} {values}")
            elif status not in (0, 503):
                fail(f"search answered {status} {answer}")
    results[number] = {k: v + list(late[k]) for k, v in possible.items()}


results = {}


def ready(connections, i):
    status, _ = connections.call(i, "GET", "/ready")
    return status == 200


def wait_ready(connections, who, seconds=40):
    end = time.time() + seconds
    while time.time() < end:
        if all(ready(connections, i) for i in who):
            return True
        time.sleep(0.05)
    return False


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
            status, _ = http_.call(node.i, "PATCH", NAME, {
                "replication_factor": rng.randint(1 if args.nodes < 4 else 2,
                                                  args.nodes)})
            count(f"move {status}")
        elif what < 0.85 and wiped is None:
            # Losing one disk at a time is what replication is for: only while
            # every other copy is whole and there are at least two.
            others = [n for n in nodes if n is not node]
            if any(n.process is None or n.frozen for n in others):
                continue
            if not all(ready(http_, n.i) for n in nodes):
                continue
            status, info = http_.call(others[0].i, "GET", NAME)
            if status != 200 or info["moving"] or len(info["replicas"]) < 3:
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
status, answer = control.call(0, "PUT", NAME, {
    "dimension": 3, "metric": "l2", "index": "flat"})
if status != 201:
    sys.exit(f"create: {status} {answer}")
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
    fail("not every node became ready again: " +
         str(control.call(0, "GET", "/v1/cluster")))
if not failures:
    for i in range(20):
        status, _ = control.call(0, "PATCH", NAME, {"replication_factor": args.nodes})
        if status == 200:
            break
        time.sleep(0.5)
    end = time.time() + 40
    while time.time() < end:
        status, info = control.call(0, "GET", NAME)
        if status == 200 and not info["moving"] and len(info["replicas"]) == args.nodes:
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
                got = []
                for i in range(args.nodes):
                    status, answer = control.call(
                        i, "GET", f"{NAME}/docs/{key}?consistency=one")
                    got.append(int(answer["metadata"]) if status == 200 else
                               None if status == 404 else f"error {status}")
                if len(set(got)) != 1 or got[0] not in values:
                    different = f"copies of {key}: {got}, expected {values}"
        if different is None:
            break
        time.sleep(0.5)
    if different:
        fail(different)

for n in nodes:
    if n.process is not None:
        n.process.kill()
        n.process.wait()
print(f"seed {args.seed}, {args.nodes} nodes:", dict(sorted(counts.items())))
if failures:
    print(f"FAILED: {failures[0]}\nlogs and data: {root}")
    sys.exit(1)
shutil.rmtree(root)
print("ok")
