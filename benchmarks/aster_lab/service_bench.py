"""L3: standalone services under equal cgroup limits, one at a time."""

import itertools
import json
import random
import re
import shutil
import subprocess
import time
import uuid
from pathlib import Path

from . import services, workloads
from .datasets import recall
from .stats import percentile


def sh(*cmd, check=True):
    p = subprocess.run(cmd, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd[:4])}...: {p.stderr.strip()[-500:]}")
    return p.stdout.strip()


CLIENT_IMAGE = "python:3.12-slim"
FORGET = """
import os, sys
os.sync()
for folder, _, names in os.walk(sys.argv[1]):
    for name in names:
        path = os.path.join(folder, name)
        if os.path.isfile(path):
            fd = os.open(path, os.O_RDONLY)
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
            os.close(fd)
"""


class Server:
    """One fresh container with its own data directory; both removed on exit.
    That is an anonymous volume, or below profile["data_root"] if given."""

    def __init__(self, system, profile, network):
        self.adapter = services.make(system["adapter"])
        self.system, self.profile, self.network = system, profile, network
        self.name = f"aster-lab-{uuid.uuid4().hex[:10]}"
        self.data = None

    def __enter__(self):
        p = self.profile
        t0 = time.time()
        volumes = getattr(self.adapter, "volumes", lambda _: [])(self.system)
        data = self.adapter.data_dir
        if p.get("data_root"):
            self.data = Path(p["data_root"]).expanduser() / self.name
            self.data.mkdir(parents=True)
            data = f"{self.data}:{data}"
        sh(
            "docker",
            "run",
            "-d",
            "--name",
            self.name,
            "--network",
            self.network,
            "--label",
            "aster-lab=1",
            "--ulimit",
            "nofile=1048576",
            f"--cpuset-cpus={p['server_cpuset']}",
            f"--memory={p['memory']}",
            f"--memory-swap={p['memory']}",
            "-v",
            data,
            *volumes,
            *getattr(self.adapter, "docker_args", ()),
            self.system["image"],
            *self.adapter.command,
        )
        self.started = t0
        return self

    def exec(self, *cmd):
        return sh("docker", "exec", self.name, *cmd)

    def __exit__(self, *exc):
        sh("docker", "rm", "-f", "-v", self.name, check=False)
        if self.data:
            shutil.rmtree(self.data, ignore_errors=True)

    def stop(self):
        """Stops the server and takes its files out of the page cache. What a
        stopped container had cached stays there otherwise, and is not counted
        as memory of the next one."""
        sh("docker", "stop", "-t", "60", self.name)
        sh(
            "docker",
            "run",
            "--rm",
            "--label",
            "aster-lab=1",
            "--user",
            "0:0",
            "--volumes-from",
            self.name,
            CLIENT_IMAGE,
            "python3",
            "-c",
            FORGET,
            self.adapter.data_dir,
        )

    def restart(self, client):
        """Stops and starts the server; returns the seconds until it answers."""
        self.stop()
        self.started = time.time()
        sh("docker", "start", self.name)
        return client.wait_healthy(self)

    def limit(self, memory, client):
        """Restarts the server with this much memory, and nothing cached."""
        self.stop()
        sh("docker", "update", f"--memory={memory}", f"--memory-swap={memory}", self.name)
        self.started = time.time()
        sh("docker", "start", self.name)
        return client.wait_healthy(self)

    def cgroup(self):
        out = sh(
            "docker",
            "exec",
            self.name,
            "sh",
            "-c",
            "cd /sys/fs/cgroup; echo current $(cat memory.current); "
            "echo peak $(cat memory.peak); cat memory.stat cpu.stat io.stat",
        )
        kv = dict(line.split()[:2] for line in out.splitlines() if " " in line)
        kv["rbytes"] = sum(map(int, re.findall(r"rbytes=(\d+)", out)))
        keys = {
            "current": "memory_current",
            "peak": "memory_peak",
            "anon": "memory_anon",
            "file": "memory_file",
            "usage_usec": "cpu_usec",
            "nr_throttled": "cpu_throttled",
            "pgmajfault": "major_faults",
            "rbytes": "read_bytes",
        }
        return {v: int(kv[k]) for k, v in keys.items() if k in kv}

    def disk_bytes(self):
        out = sh("docker", "exec", self.name, "du", "-sk", self.adapter.data_dir)
        return int(out.split()[0]) * 1024

    def state(self):
        return json.loads(sh("docker", "inspect", "-f", "{{json .State}}", self.name))


class Client:
    """A long-lived container on its own cores that runs loadgen.py."""

    def __init__(self, work, network, cpuset):
        self.work, self.name = Path(work), f"aster-lab-client-{uuid.uuid4().hex[:8]}"
        self.calls = itertools.count(1)  # used by two threads
        shutil.copy(Path(__file__).with_name("loadgen.py"), self.work)
        sh(
            "docker",
            "run",
            "-d",
            "--rm",
            "--name",
            self.name,
            "--label",
            "aster-lab=1",
            "--network",
            network,
            f"--cpuset-cpus={cpuset}",
            "-v",
            f"{self.work}:/work",
            CLIENT_IMAGE,
            "sleep",
            "86400",
        )

    def close(self):
        sh("docker", "rm", "-f", self.name, check=False)

    def load(self, server, requests, **spec):
        # Every call has files of its own. Docker Desktop can show a container
        # the old content of a file that was written again under the same name.
        call = next(self.calls)
        adhoc, name = self.work / f"adhoc-{call}.bin", f"spec-{call}.json"
        if not isinstance(requests, str):
            services.write_requests(adhoc, requests)
            requests = adhoc.name
        spec = {
            "protocol": getattr(server.adapter, "protocol", "http"),
            "host": server.name,
            "port": server.adapter.port,
            "requests": f"/work/{requests}",
            "concurrency": 1,
            "ok_body": getattr(server.adapter, "ok_body", ""),
            **spec,
        }
        path, out = self.work / name, self.work / f"{name}.out"
        path.write_text(json.dumps(spec))
        try:
            sh("docker", "exec", self.name, "python", "/work/loadgen.py", f"/work/{name}")
            return json.loads(out.read_text())
        finally:
            for f in (adhoc, path, out):
                f.unlink(missing_ok=True)

    def call(self, server, request):
        r = self.load(server, [request], mode="once", capture=True)
        if r["errors"]:
            raise RuntimeError(f"request failed: {r['first_error']}")
        return r["bodies"][0]

    def wait_healthy(self, server):
        a = server.adapter
        probe = a.probe() if hasattr(a, "probe") else services.http("GET", a.ready_path)
        deadline = time.time() + getattr(a, "start_timeout_s", 60)
        while time.time() < deadline:
            if self.load(server, [probe], mode="once")["errors"] == 0:
                return time.time() - server.started
            time.sleep(0.2)
        raise RuntimeError("server did not become healthy")


def summarize(r, cpu_usec):
    lat = r["latencies_ms"]
    ok = len(lat)
    return {
        "requests": ok,
        "errors": r["errors"],
        "connections": r["connections"],
        "seconds": r["seconds"],
        "qps": ok / r["seconds"],
        "p50_ms": percentile(lat, 50),
        "p95_ms": percentile(lat, 95),
        "p99_ms": percentile(lat, 99),
        "server_cpu_ms_per_query": cpu_usec / 1000 / max(ok, 1),
    }


def run_one(system, ds, profile, cfg, client, network, raw_path):
    """One independent repetition on a fresh server."""
    k = cfg["top_k"]
    a = services.make(system["adapter"])
    res = {"adapter": system["adapter"], "durability": a.durability}
    # Names are never used twice, for the reason given in Client.load.
    ingest, queries = f"ingest-{uuid.uuid4().hex[:8]}.bin", ""
    with Server(system, profile, network) as srv:
        try:
            res["healthy_s"] = client.wait_healthy(srv)
            for r in a.create(ds.base.shape[1], ds.metric, cfg["index"]):
                client.call(srv, r)

            reqs, res["ingest_batch"] = a.ingest(ds.base, cfg["ingest"]["batch"])
            services.write_requests(client.work / ingest, reqs)
            del reqs
            c0 = srv.cgroup()
            ing = client.load(srv, ingest, mode="once", concurrency=cfg["ingest"]["concurrency"])
            if ing["errors"]:
                raise RuntimeError(
                    f"ingest: {ing['errors']} failed requests, first: {ing['first_error']}"
                )
            (client.work / ingest).unlink()
            res["ingest_s"] = ing["seconds"]
            res["ingest_connections"] = ing["connections"]
            t0 = time.time()
            for r in a.finalize():
                client.call(srv, r)
            for command in getattr(a, "admin", ()):
                srv.exec(*a.nodetool(*command))
                res[f"{command[0]}_s"] = time.time() - t0
            while True:
                body = client.call(srv, a.status())
                if a.is_ready(body, len(ds.base)):
                    break
                if time.time() - t0 > cfg["ready_timeout_s"]:
                    raise RuntimeError(f"index not ready: {body[:300]}")
                time.sleep(0.25)
            res["index_wait_s"] = time.time() - t0
            res["searchable_s"] = res["ingest_s"] + res["index_wait_s"]
            for r in getattr(a, "reload", list)():
                client.call(srv, r)
            c1 = srv.cgroup()
            res["build_cpu_s"] = (c1["cpu_usec"] - c0["cpu_usec"]) / 1e6
            # Searches are timed once background work is over. What that takes
            # is reported next to the time to searchable.
            while not a.is_settled(body):
                if time.time() - t0 > cfg["ready_timeout_s"]:
                    raise RuntimeError(f"still optimizing: {body[:300]}")
                time.sleep(0.25)
                body = client.call(srv, a.status())
            res["settled_s"] = res["ingest_s"] + time.time() - t0
            res["settled_cpu_s"] = (srv.cgroup()["cpu_usec"] - c0["cpu_usec"]) / 1e6
            res["segments"] = a.segments(body)
            res["disk_bytes"] = srv.disk_bytes()

            # Data larger than memory: loaded with enough of it, then served
            # with less.
            if "search_memory" in profile:
                res["cgroup_loaded"] = srv.cgroup()
                res["restart_s"] = srv.limit(profile["search_memory"], client)
                body = client.call(srv, a.status())
                while not (a.is_ready(body, len(ds.base)) and a.is_settled(body)):
                    if time.time() - srv.started > cfg["ready_timeout_s"]:
                        raise RuntimeError(f"not ready after the restart: {body[:300]}")
                    time.sleep(0.25)
                    body = client.call(srv, a.status())

            # Choose ef on the tuning queries only.
            curve = []
            for ef in system.get("ef_grid", cfg["ef_grid"]):
                r = client.load(
                    srv,
                    [a.search(q, k, ef) for q in ds.tuning],
                    mode="once",
                    capture=True,
                    concurrency=4,
                )
                if r["errors"]:
                    raise RuntimeError(f"search: {r['first_error']}")
                curve.append((ef, recall([a.ids(b) for b in r["bodies"]], ds.tuning_gt, k)))
            res["tuning_curve"] = curve

            raw, res["targets"] = {}, []
            for target in cfg["recall_targets"]:
                ef = next((e for e, r in curve if r >= target), None)
                if ef is None:
                    res["targets"].append({"target": target, "attained": False})
                    continue
                queries = f"queries-{uuid.uuid4().hex[:8]}.bin"
                services.write_requests(
                    client.work / queries, [a.search(q, k, ef) for q in ds.queries]
                )
                r = client.load(srv, queries, mode="once", capture=True, concurrency=4)
                found = [a.ids(b) for b in r["bodies"]]
                point = {
                    "target": target,
                    "attained": True,
                    "ef": ef,
                    "recall": recall(found, ds.gt, k),
                    "complete": all(len(f) == k for f in found),
                    "loads": [],
                }
                if cfg.get("warmup_s"):  # a JVM needs a while to compile
                    client.load(
                        srv, queries, mode="closed", concurrency=16, seconds=cfg["warmup_s"]
                    )
                for load in cfg["loads"]:
                    before = srv.cgroup()
                    m = client.load(srv, queries, **load)
                    after = srv.cgroup()
                    s = summarize(m, after["cpu_usec"] - before["cpu_usec"])
                    s["read_bytes_per_query"] = (after["read_bytes"] - before["read_bytes"]) / max(
                        s["requests"], 1
                    )
                    point["loads"].append({**load, **s})
                    raw[f"{target}/{json.dumps(load, sort_keys=True)}"] = m["latencies_ms"]
                res["targets"].append(point)
            res["cgroup"] = srv.cgroup()
            raw_path.write_text(json.dumps(raw))
        except Exception as e:  # recorded as a failed run, never as zero QPS
            res.update(failure(srv, e))
    return res


def failure(srv, e):
    st = srv.state()
    return {
        "failure": str(e) or repr(e),
        "container_state": {x: st.get(x) for x in ("Status", "OOMKilled", "ExitCode")},
        "log_tail": sh("docker", "logs", "--tail", "20", srv.name, check=False),
    }


def run(manifest, load_dataset, out_dir, log):
    work = out_dir / "work"
    work.mkdir()
    network = f"aster-lab-{uuid.uuid4().hex[:8]}"
    sh("docker", "network", "create", "--label", "aster-lab=1", network)
    client, results = None, []
    rng = random.Random(manifest["seed"])
    try:
        client = Client(work.resolve(), network, manifest["profile"]["client_cpuset"])
        for spec in manifest["datasets"]:
            ds = load_dataset(spec)
            for rep in range(manifest["repetitions"]):
                order = list(manifest["systems"])
                rng.shuffle(order)
                for system in order:
                    raw = out_dir / "raw" / f"{spec['name']}-{system['name']}-{rep}.json"
                    raw.parent.mkdir(exist_ok=True)
                    args = (
                        system,
                        ds,
                        manifest["profile"],
                        manifest["config"],
                        client,
                        network,
                        raw,
                    )
                    workload = manifest.get("workload")
                    r = workloads.run_one(workload, *args) if workload else run_one(*args)
                    r.update(system=system["name"], dataset=ds.provenance, rep=rep)
                    results.append(r)
                    if workload:
                        log(
                            f"{spec['name']} rep {rep} {system['name']}: "
                            + (
                                r.get("failure")
                                or json.dumps(
                                    {k: v for k, v in r.items() if not isinstance(v, (dict, list))}
                                )
                            )
                        )
                        continue
                    log(
                        f"{spec['name']} rep {rep} {system['name']}: "
                        + (
                            r.get("failure")
                            or f"searchable {r['searchable_s']:.1f}s "
                            + " ".join(
                                f"[{t['target']} ef={t['ef']} r={t['recall']:.3f} "
                                + "/".join(f"{x['qps']:.0f}" for x in t["loads"])
                                + "]"
                                for t in r["targets"]
                                if t["attained"]
                            )
                        )
                    )
    finally:
        if client:
            client.close()
        sh("docker", "network", "rm", network, check=False)
        shutil.rmtree(work, ignore_errors=True)
    return results


def environment(manifest):
    info = json.loads(sh("docker", "info", "--format", "{{json .}}"))
    images = {}
    for s in manifest["systems"]:
        i = json.loads(sh("docker", "image", "inspect", s["image"]))[0]
        images[s["name"]] = {
            "image": s["image"],
            "id": i["Id"],
            "digests": i.get("RepoDigests"),
            "arch": i["Architecture"],
        }
    return {
        "docker": {
            k: info.get(k)
            for k in (
                "ServerVersion",
                "OperatingSystem",
                "KernelVersion",
                "NCPU",
                "MemTotal",
                "CgroupVersion",
                "ContainersRunning",
            )
        },
        "images": images,
    }
