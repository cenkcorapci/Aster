"""Pinned corpora and independent exact ground truth."""

import hashlib
import json
import os
import urllib.request
from dataclasses import dataclass
from pathlib import Path

import numpy as np

CACHE = Path(os.environ.get("ASTER_BENCH_CACHE", "~/.cache/aster-bench")).expanduser()

# Files published by ann-benchmarks.com; sha256 pinned on first verified use.
HDF5 = {
    "sift": (
        "sift-128-euclidean",
        "l2",
        "dd6f0a6ed6b7ebb8934680f861a33ed01ff33991eaee4fd60914d854a0ca5984",
    ),
    "glove": (
        "glove-100-angular",
        "cosine",
        "544af1d5e84e112cd4749571dcfd8ca109818a572f850af75a3a09e093a953c4",
    ),
    "fashion-mnist": (
        "fashion-mnist-784-euclidean",
        "l2",
        "7f24e5122b71346346686a6ea80e08d9145b9c020f9f2db4c4c799dfcfc96a07",
    ),
}


@dataclass
class Dataset:
    name: str
    metric: str  # "l2" or "cosine"
    base: np.ndarray
    tuning: np.ndarray  # queries used to choose ef
    queries: np.ndarray  # held-out queries used for every reported number
    tuning_gt: np.ndarray
    gt: np.ndarray
    provenance: dict


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def array_sha256(a):
    return hashlib.sha256(np.ascontiguousarray(a).tobytes()).hexdigest()


def normalize(x):
    """Unit rows; a zero vector stays zero and therefore scores 0."""
    norms = np.linalg.norm(x, axis=1, keepdims=True)
    return (x / np.where(norms == 0, 1, norms)).astype(np.float32)


def exact_topk(base, queries, k, metric):
    """Exact top-k ids: float32 blocks, ties broken by the lower id."""
    if metric == "cosine":
        base, queries = normalize(base), normalize(queries)
    elif metric != "l2":
        raise ValueError(f"unsupported metric {metric}")
    norms = np.einsum("ij,ij->i", base, base, dtype=np.float64)
    out = np.empty((len(queries), k), dtype=np.int32)
    for s in range(0, len(queries), 256):
        q = queries[s : s + 256]
        dist = -2.0 * (q @ base.T).astype(np.float64)
        if metric == "l2":
            dist += norms
        # Rescore a wider candidate set in float64 so rounding cannot reorder.
        wide = min(len(base), k + 50)
        cand = np.argpartition(dist, wide - 1, axis=1)[:, :wide]
        for i, ids in enumerate(cand):
            b, v = base[ids].astype(np.float64), q[i].astype(np.float64)
            d = ((b - v) ** 2).sum(1) if metric == "l2" else -(b @ v)
            out[s + i] = ids[np.lexsort((ids, d))[:k]]
    return out


def recall(found, truth, k):
    """Mean |found ∩ truth| / k. Missing results count as misses."""
    hits = sum(len(set(list(f)[:k]) & set(t[:k].tolist())) for f, t in zip(found, truth))
    return hits / (k * len(truth))


def _clustered(n, dim, seed, clusters=256, spread=0.6):
    rng = np.random.default_rng(seed)
    centers = normalize(rng.standard_normal((clusters, dim)).astype(np.float32))
    noise = rng.standard_normal((n, dim)).astype(np.float32) / np.sqrt(dim)
    return normalize(centers[rng.integers(clusters, size=n)] + spread * noise)


def load(name, n, n_tuning, n_queries, k=100, seed=42):
    """`name` is a key of HDF5 or "clustered-<dim>"."""
    if name.startswith("clustered-"):
        dim = int(name.split("-")[1])
        x = _clustered(n + n_tuning + n_queries, dim, seed)
        base, rest, metric = x[:n], x[n:], "cosine"
        source = {"source": "synthetic: 256 Gaussian clusters, unit-normalized", "seed": seed}
    else:
        import h5py

        stem, metric, digest = HDF5[name]
        path = CACHE / "datasets" / f"{stem}.hdf5"
        url = f"https://ann-benchmarks.com/{stem}.hdf5"
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_suffix(".part")
            urllib.request.urlretrieve(url, tmp)
            tmp.rename(path)
        if sha256_file(path) != digest:
            raise RuntimeError(f"{path}: checksum does not match the pinned one")
        with h5py.File(path) as f:
            if n > len(f["train"]):
                raise ValueError(f"{name} has only {len(f['train'])} base vectors")
            base = f["train"][:n].astype(np.float32)
            rest = f["test"][: n_tuning + n_queries].astype(np.float32)
        source = {
            "source": url,
            "sha256": digest,
            "subset": f"first {n} train rows; queries from the test split",
        }
    if len(rest) < n_tuning + n_queries:
        raise ValueError(f"{name}: not enough queries")
    k = min(k, n)
    gt = _cached_gt(base, rest, k, metric)
    prov = {
        **source,
        "name": name,
        "metric": metric,
        "n": n,
        "dim": int(base.shape[1]),
        "tuning_queries": n_tuning,
        "queries": n_queries,
        "base_sha256": array_sha256(base),
        "queries_sha256": array_sha256(rest[n_tuning:]),
        "gt_sha256": array_sha256(gt[n_tuning:]),
        "gt_method": "blocked NumPy brute force, float64 rescoring, ties by lower id",
    }
    return Dataset(
        name, metric, base, rest[:n_tuning], rest[n_tuning:], gt[:n_tuning], gt[n_tuning:], prov
    )


def _cached_gt(base, queries, k, metric):
    key = hashlib.sha256(
        json.dumps([array_sha256(base), array_sha256(queries), k, metric, 1]).encode()
    ).hexdigest()
    path = CACHE / "gt" / f"{key[:32]}.npy"
    if path.exists():
        return np.load(path)
    gt = exact_topk(base, queries, k, metric)
    path.parent.mkdir(parents=True, exist_ok=True)
    np.save(path, gt)
    return gt
