"""Adapters for standalone services. They only build requests and read answers;
loadgen.py does all timed I/O, so every system goes through the same client."""

import json
import struct


def http(method, path, body=None):
    data = b"" if body is None else json.dumps(body, separators=(",", ":")).encode()
    head = (f"{method} {path} HTTP/1.1\r\nHost: bench\r\n"
            f"Content-Type: application/json\r\nContent-Length: {len(data)}\r\n\r\n")
    return head.encode() + data


def write_requests(path, requests):
    with open(path, "wb") as f:
        for r in requests:
            f.write(struct.pack("<I", len(r)) + r)


def vec(v):
    # float() of a float32 prints up to 17 digits, as a naive client would send.
    return [float(x) for x in v]


class Aster:
    port = 8080
    data_dir = "/data"
    durability = "WAL group-synced every few ms (wal_sync=every_ms)"
    command = ["serve", "--host", "0.0.0.0", "--port", "8080"]
    ready_path = "/health"

    def __init__(self, batch_endpoint):
        self.batch_endpoint = batch_endpoint

    def create(self, dim, metric, index):
        return [http("PUT", "/v1/collections/bench", {
            "dimension": dim, "metric": metric, "hnsw_m": index["m"],
            "hnsw_ef_construction": index["ef_construction"]})]

    def ingest(self, base, batch):
        """Returns (requests, rows per request actually used)."""
        if not self.batch_endpoint:
            return [http("PUT", f"/v1/collections/bench/docs/{i}",
                         {"vector": vec(v)}) for i, v in enumerate(base)], 1
        return [http("POST", "/v1/collections/bench/docs", {"docs": [
            {"id": str(i), "vector": vec(base[i])}
            for i in range(s, min(s + batch, len(base)))]})
            for s in range(0, len(base), batch)], batch

    def finalize(self):
        # Flush seals the memtable and returns once every graph is built.
        return [http("POST", "/v1/collections/bench/flush")]

    def status(self):
        return http("GET", "/v1/collections/bench/stats")

    def is_ready(self, body, n):
        s = json.loads(body)
        if s["memtable_rows"] == 0 and s["vectors_estimate"] != n:
            raise RuntimeError(f"row count {s['vectors_estimate']} != {n}")
        return s["memtable_rows"] == 0

    def is_settled(self, body):
        # 1.3.0 merges leftover segments once writes have paused.
        return not json.loads(body).get("idle_merge_pending", False)

    def segments(self, body):
        return json.loads(body)["segment_count"]

    def search(self, q, k, ef):
        return http("POST", "/v1/collections/bench/search",
                    {"vector": vec(q), "top_k": k, "ef_search": ef})

    def ids(self, body):
        return [int(h["id"]) for h in json.loads(body)["hits"]]


class Qdrant:
    port = 6333
    data_dir = "/qdrant/storage"
    durability = "wait=true; WAL flushed on Qdrant's default 5 s interval"
    command = []
    ready_path = "/readyz"

    def create(self, dim, metric, index):
        return [http("PUT", "/collections/bench", {
            "vectors": {"size": dim,
                        "distance": {"l2": "Euclid", "cosine": "Cosine"}[metric]},
            "hnsw_config": {"m": index["m"],
                            "ef_construct": index["ef_construction"]},
            # Index every segment, however small, as Aster does.
            "optimizers_config": {"indexing_threshold": 1}})]

    def ingest(self, base, batch):
        return [http("PUT", "/collections/bench/points?wait=true", {"points": [
            {"id": i, "vector": vec(base[i])}
            for i in range(s, min(s + batch, len(base)))]})
            for s in range(0, len(base), batch)], batch

    def finalize(self):
        return []

    def status(self):
        return http("GET", "/collections/bench")

    def is_ready(self, body, n):
        s = json.loads(body)["result"]
        # The last, still appendable segment may stay unindexed for good.
        done = s["status"] == "green" and s["indexed_vectors_count"] >= 0.95 * n
        if done and s["points_count"] != n:
            raise RuntimeError(f"row count {s['points_count']} != {n}")
        return done

    def is_settled(self, body):
        return json.loads(body)["result"]["status"] == "green"

    def segments(self, body):
        return json.loads(body)["result"]["segments_count"]

    def search(self, q, k, ef):
        return http("POST", "/collections/bench/points/query", {
            "query": vec(q), "limit": k, "params": {"hnsw_ef": ef}})

    def ids(self, body):
        return [p["id"] for p in json.loads(body)["result"]["points"]]


def make(kind):
    if kind == "aster-rows":
        return Aster(batch_endpoint=False)
    if kind == "aster":
        return Aster(batch_endpoint=True)
    if kind == "qdrant":
        return Qdrant()
    raise ValueError(f"unknown service adapter {kind}")
