"""L1: in-process ANN libraries, one search thread, same ef grid for all."""

import random
import subprocess
import time
from pathlib import Path

import numpy as np

from .datasets import normalize, recall
from .stats import percentile


def _timed(search, queries, k):
    lat, found = [], []
    for q in queries:
        t = time.perf_counter()
        ids = search(q, k)
        lat.append((time.perf_counter() - t) * 1e3)
        found.append([int(i) for i in ids])
    return lat, found


def _library(name, ds, index, threads):
    """Builds an index; returns (build seconds, set_ef, search)."""
    x = normalize(ds.base) if ds.metric == "cosine" else ds.base
    n, dim = x.shape
    m, efc = index["m"], index["ef_construction"]
    t = time.perf_counter()
    if name == "hnswlib":
        import hnswlib

        ix = hnswlib.Index("l2" if ds.metric == "l2" else "ip", dim)
        ix.init_index(n, ef_construction=efc, M=m, random_seed=1)
        ix.add_items(x, num_threads=threads)
        ix.set_num_threads(1)
        search = lambda q, k: ix.knn_query(q, k)[0][0]
        set_ef = ix.set_ef
    elif name == "faiss-hnsw":
        import faiss

        faiss.omp_set_num_threads(threads)
        kind = faiss.METRIC_L2 if ds.metric == "l2" else faiss.METRIC_INNER_PRODUCT
        ix = faiss.IndexHNSWFlat(dim, m, kind)
        ix.hnsw.efConstruction = efc
        ix.add(x)
        faiss.omp_set_num_threads(1)
        search = lambda q, k: ix.search(q[None], k)[1][0]

        def set_ef(ef):
            ix.hnsw.efSearch = ef
    elif name == "usearch":
        from usearch.index import Index

        ix = Index(
            ndim=dim,
            metric="l2sq" if ds.metric == "l2" else "ip",
            dtype="f32",
            connectivity=m,
            expansion_add=efc,
        )
        ix.add(np.arange(n), x, threads=threads)
        search = lambda q, k: ix.search(q, k, threads=1).keys

        def set_ef(ef):
            ix.expansion_search = ef
    else:
        raise ValueError(f"unknown engine {name}")
    return time.perf_counter() - t, set_ef, search


def run_library(name, ds, cfg):
    build, set_ef, search = _library(name, ds, cfg["index"], cfg["build_threads"])
    queries = normalize(ds.queries) if ds.metric == "cosine" else ds.queries
    points = []
    for ef in cfg["ef_grid"]:
        set_ef(ef)
        _timed(search, queries[:200], cfg["top_k"])  # warm up
        lat, found = _timed(search, queries, cfg["top_k"])
        points.append(
            {
                "ef": ef,
                "recall": recall(found, ds.gt, cfg["top_k"]),
                "qps": 1e3 * len(lat) / sum(lat),
                "queries": len(lat),
                "p50_ms": percentile(lat, 50),
                "p95_ms": percentile(lat, 95),
            }
        )
    return {"build_s": build, "points": points}


def run_aster(binary, ds, cfg, work):
    """Aster through its C++ Db API: one load, then the whole ef grid."""
    ds.base.tofile(work / "base.f32")
    ds.queries.tofile(work / "queries.f32")
    ds.gt.astype(np.int32).tofile(work / "gt.i32")
    # Relative paths start at the repository root.
    cmd = [
        Path(__file__).resolve().parents[2] / binary,
        "--train",
        work / "base.f32",
        "--queries",
        work / "queries.f32",
        "--gt",
        work / "gt.i32",
        "--n",
        len(ds.base),
        "--nq",
        len(ds.queries),
        "--dim",
        ds.base.shape[1],
        "--k-gt",
        ds.gt.shape[1],
        "--top-k",
        cfg["top_k"],
        "--metric",
        ds.metric,
        "--m",
        cfg["index"]["m"],
        "--ef-construction",
        cfg["index"]["ef_construction"],
        "--ef",
        ",".join(map(str, cfg["ef_grid"])),
    ]
    p = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(p.stderr.strip() or p.stdout.strip())
    points, build = [], None
    for line in p.stdout.splitlines():
        kv = dict(f.split("=", 1) for f in line.split() if "=" in f)
        build = float(kv["load_s"])
        points.append(
            {
                "ef": int(kv["ef"]),
                "recall": float(kv[f"recall@{cfg['top_k']}"]),
                "qps": 1e3 / float(kv["mean_ms"]),
                "queries": len(ds.queries),
                "p50_ms": float(kv["p50_ms"]),
                "p95_ms": float(kv["p95_ms"]),
            }
        )
    return {"build_s": build, "points": points}


def run(manifest, load_dataset, out_dir, log):
    work = out_dir / "work"
    work.mkdir()
    rng, results = random.Random(manifest["seed"]), []
    for spec in manifest["datasets"]:
        ds = load_dataset(spec)
        for rep in range(manifest["repetitions"]):
            order = list(manifest["systems"])
            rng.shuffle(order)
            for system in order:
                try:
                    if system["adapter"] == "aster-db":
                        r = run_aster(system["binary"], ds, manifest["config"], work)
                    else:
                        r = run_library(system["adapter"], ds, manifest["config"])
                except Exception as e:
                    r = {"failure": str(e)}
                r.update(system=system["name"], dataset=ds.provenance, rep=rep)
                results.append(r)
                log(
                    f"{spec['name']} rep {rep} {system['name']}: "
                    + (
                        r.get("failure")
                        or f"build {r['build_s']:.1f}s "
                        + " ".join(
                            f"{p['ef']}:{p['recall']:.3f}/{p['qps']:.0f}" for p in r["points"]
                        )
                    )
                )
    for f in work.iterdir():
        f.unlink()
    work.rmdir()
    return results
