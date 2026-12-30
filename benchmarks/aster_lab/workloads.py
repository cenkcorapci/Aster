"""Service workloads other than one collection at rest: many collections, and
searches during steady writes. service_bench.run() calls them by the "workload"
of the manifest."""

import copy
import json
import threading
import time
import uuid

import numpy as np

from . import services
from .datasets import exact_topk, recall
from .stats import percentile


def _once(client, srv, requests, concurrency=4, **spec):
    """Sends every request once. Any error ends the run."""
    r = client.load(srv, requests, mode="once", concurrency=concurrency, **spec)
    if r["errors"]:
        raise RuntimeError(f"{r['errors']} failed requests, first: {r['first_error']}")
    return r


def quantile(values, p):
    return float(np.percentile(values, p))


def _wait(client, srv, adapters, rows, timeout):
    """Until every collection is indexed and no background work is left."""
    deadline, left = time.time() + timeout, list(zip(adapters, rows))
    reload = {id(a) for a in adapters if hasattr(a, "reload")}
    while left:
        bodies = _once(client, srv, [a.status() for a, _ in left], capture=True)["bodies"]
        ready = [x[0].is_ready(body, x[1]) for x, body in zip(left, bodies)]
        for (a, _), ok in zip(left, ready):
            if ok and id(a) in reload:
                _once(client, srv, a.reload(), 1)
                reload.remove(id(a))
        left = [x for x, body, ok in zip(left, bodies, ready) if not (ok and x[0].is_settled(body))]
        if left and time.time() > deadline:
            raise RuntimeError(f"{len(left)} collections are not ready")
        time.sleep(0.25)


def collections(a, srv, client, ds, cfg, res):
    """Fills cfg["collections"] collections with consecutive parts of the base."""
    k, count = cfg["top_k"], cfg["collections"]
    size = len(ds.base) // count
    parts = []
    for i in range(count):
        parts.append(copy.copy(a))
        parts[i].name = f"c{i}"
    empty = srv.cgroup()
    t0 = time.time()
    # One by one, as an application that sets up its customers.
    _once(
        client,
        srv,
        [r for p in parts for r in p.create(ds.base.shape[1], ds.metric, cfg["index"])],
        1,
    )
    res["create_s"] = time.time() - t0
    r = _once(
        client,
        srv,
        [
            r
            for i, p in enumerate(parts)
            for r in p.ingest(ds.base[i * size : (i + 1) * size], cfg["ingest"]["batch"])[0]
        ],
        cfg["ingest"]["concurrency"],
    )
    res["ingest_s"] = r["seconds"]
    _once(client, srv, [r for p in parts for r in p.finalize()])
    _wait(client, srv, parts, [size] * count, cfg["ready_timeout_s"])
    res["settled_s"] = time.time() - t0
    res["settled_cpu_s"] = (srv.cgroup()["cpu_usec"] - empty["cpu_usec"]) / 1e6
    res["disk_bytes"] = srv.disk_bytes()

    owner = np.random.default_rng(0).integers(count, size=len(ds.queries))
    truth = np.stack(
        [
            exact_topk(ds.base[c * size : (c + 1) * size], q[None], k, ds.metric)[0]
            for c, q in zip(owner, ds.queries)
        ]
    )
    searches = [parts[c].search(q, k, cfg["ef"]) for c, q in zip(owner, ds.queries)]

    def look():
        r = _once(client, srv, searches, capture=True)
        return {
            "recall": recall([a.ids(b) for b in r["bodies"]], truth, k),
            "p50_ms": percentile(r["latencies_ms"], 50),
            "p99_ms": percentile(r["latencies_ms"], 99),
        }

    look()
    res["cgroup"] = srv.cgroup()
    res["loads"] = []
    for load in cfg["loads"]:
        m = client.load(srv, searches, **load)
        res["loads"].append(
            {
                **load,
                "qps": len(m["latencies_ms"]) / m["seconds"],
                "requests": len(m["latencies_ms"]),
                "errors": m["errors"],
                "p50_ms": percentile(m["latencies_ms"], 50),
                "p99_ms": percentile(m["latencies_ms"], 99),
            }
        )
    res["restart_s"] = srv.restart(client)
    res["after_restart"] = look()  # the first searches, on cold data
    res["cgroup_restarted"] = srv.cgroup()
    return {}


def sustained(a, srv, client, ds, cfg, res):
    """Upserts at a fixed rate next to searches in a closed loop."""
    k, w, seconds = cfg["top_k"], cfg["writes"], cfg["seconds"]
    n0, batch = cfg["initial_rows"], w["batch"]
    fresh = round(batch * w["new_share"])
    batches = int(w["batches_per_s"] * seconds)
    # Every id is overwritten at most once, so the order of writes in flight at
    # the same time does not matter.
    replaced = np.random.default_rng(0).permutation(n0)[: batches * (batch - fresh)]
    if len(replaced) < batches * (batch - fresh) or n0 + batches * batch > len(ds.base):
        raise ValueError("the dataset is too small for this workload")
    ids = np.concatenate(
        [
            np.concatenate(
                [
                    np.arange(n0 + i * fresh, n0 + (i + 1) * fresh),
                    replaced[i * (batch - fresh) : (i + 1) * (batch - fresh)],
                ]
            )
            for i in range(batches)
        ]
    )
    vectors = ds.base[n0 : n0 + len(ids)]
    final = np.empty((n0 + batches * fresh, ds.base.shape[1]), np.float32)
    final[:n0] = ds.base[:n0]
    final[ids] = vectors

    for r in a.create(ds.base.shape[1], ds.metric, cfg["index"]):
        client.call(srv, r)
    ingest = a.ingest(ds.base[:n0], cfg["ingest"]["batch"])[0]
    res["ingest_s"] = _once(client, srv, ingest, cfg["ingest"]["concurrency"])["seconds"]
    del ingest
    _once(client, srv, a.finalize())
    _wait(client, srv, [a], [n0], cfg["ready_timeout_s"])
    truth = exact_topk(ds.base[:n0], ds.tuning, k, ds.metric)
    for ef in cfg["ef_grid"]:
        r = _once(client, srv, [a.search(q, k, ef) for q in ds.tuning], capture=True)
        res["ef"], res["recall_before"] = ef, recall([a.ids(b) for b in r["bodies"]], truth, k)
        if res["recall_before"] >= cfg["recall_target"]:
            break

    def file(requests):
        name = f"requests-{uuid.uuid4().hex[:8]}.bin"
        services.write_requests(client.work / name, requests)
        return name

    writes = file(
        a.upsert(ids[i : i + batch], vectors[i : i + batch]) for i in range(0, len(ids), batch)
    )
    reads = file(a.search(q, k, res["ef"]) for q in ds.queries)
    out, before = {}, srv.cgroup()

    def go(kind, requests, **spec):
        try:
            out[kind] = client.load(srv, requests, times=True, seconds=seconds, **spec)
        except Exception as e:
            out[kind] = {"exception": e}

    threads = [
        threading.Thread(target=go, args=x, kwargs=y)
        for x, y in (
            (
                ("writes", writes),
                {"mode": "open", "rate": w["batches_per_s"], "concurrency": w["concurrency"]},
            ),
            (("reads", reads), {"mode": "closed", "concurrency": cfg["search_clients"]}),
        )
    ]
    for t in threads:
        t.start()
    res["memory"] = []
    while any(t.is_alive() for t in threads):
        c = srv.cgroup()
        res["memory"].append([c["memory_current"], c["memory_anon"]])
        threads[1].join(5)
    for kind in out:
        if "exception" in out[kind]:
            raise out[kind]["exception"]
        if out[kind]["errors"]:
            raise RuntimeError(
                f"{kind}: {out[kind]['errors']} failed requests, first: {out[kind]['first_error']}"
            )
    res["cpu_s"] = (srv.cgroup()["cpu_usec"] - before["cpu_usec"]) / 1e6
    span = cfg["window_s"]
    for kind, m in out.items():
        at, lat = np.array(m["times_s"]), np.array(m["latencies_ms"])
        res[kind] = {
            "requests": len(lat),
            "p50_ms": quantile(lat, 50),
            "p95_ms": quantile(lat, 95),
            "p99_ms": quantile(lat, 99),
            "max_ms": float(lat.max()),
            "windows": [
                {"qps": len(x) / span, "p50_ms": quantile(x, 50), "p99_ms": quantile(x, 99)}
                for x in (lat[(at >= s) & (at < s + span)] for s in range(0, int(seconds), span))
                if len(x)
            ],
        }
    t0 = time.time()
    _once(client, srv, a.finalize())
    _wait(client, srv, [a], [len(final)], cfg["ready_timeout_s"])
    res["settle_s"] = time.time() - t0
    r = _once(client, srv, reads, capture=True)
    res["recall_after"] = recall(
        [a.ids(b) for b in r["bodies"]], exact_topk(final, ds.queries, k, ds.metric), k
    )
    res["disk_bytes"], res["cgroup"] = srv.disk_bytes(), srv.cgroup()
    return {kind: out[kind]["latencies_ms"] for kind in out}


WORKLOADS = {"collections": collections, "sustained": sustained}


def run_one(workload, system, ds, profile, cfg, client, network, raw_path):
    from .service_bench import Server, failure

    a = services.make(system["adapter"])
    res = {"adapter": system["adapter"], "durability": a.durability}
    with Server(system, profile, network) as srv:
        try:
            res["healthy_s"] = client.wait_healthy(srv)
            raw = WORKLOADS[workload](a, srv, client, ds, cfg, res)
            raw_path.write_text(json.dumps(raw))
        except Exception as e:
            res.update(failure(srv, e))
    return res
