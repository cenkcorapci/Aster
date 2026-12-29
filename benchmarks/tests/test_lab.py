"""Offline tests: no Docker, no downloads."""

import copy
import json
import socket
import struct
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import numpy as np
import pytest

from aster_lab import datasets, loadgen, report, services, stats
from aster_lab.validate import validate_manifest, validate_run

MANIFESTS = sorted((Path(__file__).resolve().parents[1] / "manifests").glob("*.json"))


@pytest.mark.parametrize("metric", ["l2", "cosine"])
def test_exact_topk_matches_float64_reference(metric):
    rng = np.random.default_rng(1)
    base = rng.standard_normal((700, 24)).astype(np.float32)
    base[5] = base[9]  # a tie: the lower id must come first
    q = np.vstack([base[9:10], rng.standard_normal((20, 24)).astype(np.float32)])
    got = datasets.exact_topk(base, q, 10, metric)
    b, v = (base, q) if metric == "l2" else (datasets.normalize(base), datasets.normalize(q))
    b, v = b.astype(np.float64), v.astype(np.float64)
    for i in range(len(q)):
        d = ((b - v[i]) ** 2).sum(1) if metric == "l2" else -(b @ v[i])
        assert got[i].tolist() == np.lexsort((np.arange(len(b)), d))[:10].tolist()
    assert got[0][:2].tolist() == [5, 9]


def test_exact_topk_matches_faiss():
    faiss = pytest.importorskip("faiss")
    rng = np.random.default_rng(2)
    base = rng.standard_normal((2000, 32)).astype(np.float32)
    q = rng.standard_normal((50, 32)).astype(np.float32)
    ix = faiss.IndexFlatL2(32)
    ix.add(base)
    assert (ix.search(q, 10)[1] == datasets.exact_topk(base, q, 10, "l2")).all()


def test_zero_vectors_and_recall():
    assert datasets.normalize(np.zeros((1, 4), np.float32)).tolist() == [[0, 0, 0, 0]]
    truth = np.array([[1, 2, 3], [4, 5, 6]])
    assert datasets.recall([[1, 2], [4, 5]], truth, 2) == 1
    assert datasets.recall([[2], []], truth, 2) == 0.25  # missing hits are misses


def test_synthetic_is_deterministic_and_split(tmp_path, monkeypatch):
    monkeypatch.setattr(datasets, "CACHE", tmp_path)
    a = datasets.load("clustered-16", 500, 10, 20, k=5)
    b = datasets.load("clustered-16", 500, 10, 20, k=5)
    assert a.provenance == b.provenance
    assert (len(a.tuning), len(a.queries), len(a.gt)) == (10, 20, 20)
    seen = {v.tobytes() for v in a.base} | {v.tobytes() for v in a.tuning}
    assert not any(q.tobytes() in seen for q in a.queries)


def test_metrics():
    assert stats.percentile([1, 2, 3, 4], 50) == 2.5
    assert stats.percentile([], 50) is None
    assert stats.per_core(100, 4) == 25
    assert stats.vectors_per_gib(1000, 2**29) == 2000
    assert stats.disk_bytes_per_vector(1000, 10) == 100
    assert stats.cost_per_million_queries(25.92, 10, 1.0) == pytest.approx(1.0)


def test_adapters_build_native_requests():
    base = np.eye(5, 3, dtype=np.float32)
    reqs, batch = services.make("aster-rows").ingest(base, 2)
    assert (len(reqs), batch) == (5, 1)  # not reported as a batch
    reqs, batch = services.make("aster").ingest(base, 2)
    assert (len(reqs), batch) == (3, 2)
    head, body = reqs[2].split(b"\r\n\r\n", 1)
    assert head.startswith(b"POST /v1/collections/bench/docs HTTP/1.1")
    assert json.loads(body)["docs"][0]["id"] == "4"
    assert f"Content-Length: {len(body)}".encode() in head
    a = services.make("aster")
    assert a.ids('{"hits":[{"id":"7","score":1}]}') == [7]
    with pytest.raises(RuntimeError):
        a.is_ready('{"memtable_rows":0,"vectors_estimate":4}', 5)
    q = services.make("qdrant")
    assert q.ids('{"result":{"points":[{"id":3,"score":1}]}}') == [3]
    assert not q.is_ready('{"result":{"status":"yellow","indexed_vectors_count":5,'
                          '"points_count":5}}', 5)


def test_cassandra_adapter_speaks_cql(tmp_path):
    a = services.make("cassandra")
    reqs, batch = a.ingest(np.eye(5, 3, dtype=np.float32), 2)
    assert (len(reqs), batch) == (3, 2)
    size = 9 + int.from_bytes(reqs[0][5:9], "big")
    assert len(reqs[0]) == 2 * size and reqs[0][size + 2 : size + 4] == b"\0\1"
    assert a.search([1, 0, 0], 10, 40).endswith(struct.pack(">Ii", 4, 40))
    rows = b"".join(struct.pack(">Ii", 4, i) for i in (7, 3, 9))
    answer = struct.pack(">IIII", 2, 5, 1, 3) + rows
    assert a.ids(answer.decode("latin-1"), k=2) == [7, 3]

    def serve(sock):
        conn, _ = sock.accept()
        with conn, conn.makefile("rb") as f:
            while head := f.read(9):
                f.read(int.from_bytes(head[5:9], "big"))
                opcode = 2 if head[4] == 1 else 8 if head[4] == 10 else 0
                conn.sendall(services.cql(opcode, answer if opcode == 8 else b"no"))

    with socket.create_server(("127.0.0.1", 0)) as sock:
        threading.Thread(target=serve, args=(sock,), daemon=True).start()
        path = tmp_path / "r.bin"
        services.write_requests(path, [reqs[0], a.probe(), a.search([1, 0, 0], 2, 2)])
        r = loadgen.run({"host": "127.0.0.1", "port": sock.getsockname()[1],
                         "requests": str(path), "protocol": "cql", "mode": "once",
                         "concurrency": 1, "capture": True})
    assert (len(r["latencies_ms"]), r["errors"], r["connections"]) == (2, 1, 1)
    assert a.ids(r["bodies"][2]) == [7, 3, 9]


@pytest.mark.parametrize("keep_alive", [True, False])
def test_loadgen_modes(tmp_path, keep_alive):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_POST(self):
            body = self.rfile.read(int(self.headers["Content-Length"]))
            self.send_response(500 if body == b'"bad"' else 200)
            self.send_header("Content-Length", str(len(body)))
            if not keep_alive:
                self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass

    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    path = tmp_path / "r.bin"
    services.write_requests(path, [services.http("POST", "/", x) for x in (1, "bad", 3, 4)])
    spec = {"host": "127.0.0.1", "port": srv.server_port, "requests": str(path)}
    r = loadgen.run({**spec, "mode": "once", "concurrency": 2, "capture": True})
    assert r["bodies"] == ["1", None, "3", "4"]
    assert (len(r["latencies_ms"]), r["errors"]) == (3, 1)
    assert r["connections"] == (2 if keep_alive else 4)
    r = loadgen.run({**spec, "mode": "open", "concurrency": 2, "rate": 50, "seconds": 0.4})
    assert len(r["latencies_ms"]) + r["errors"] == 20
    srv.shutdown()


@pytest.mark.parametrize("path", MANIFESTS, ids=lambda p: p.stem)
def test_manifests_are_valid(path):
    assert validate_manifest(json.loads(path.read_text())) == []


def sample_run():
    ds = {k: "x" for k in ("source", "metric", "base_sha256", "queries_sha256",
                           "gt_sha256", "gt_method")} | {"name": "d", "n": 10, "dim": 2}
    m = {"name": "t", "schema": 1, "level": "L1", "seed": 1, "repetitions": 2,
         "datasets": [{"name": "d", "n": 10}], "systems": [{"name": "s", "adapter": "a"}],
         "config": {"recall_targets": [0.9, 0.99]}}
    point = {"ef": 16, "recall": 0.95, "qps": 1234.0, "p50_ms": 1, "p95_ms": 2}
    return {"schema": 1, "run_id": "t", "level": "L1", "manifest": m,
            "manifest_sha256": "x",
            "environment": {"git_commit": "x", "git_dirty": False, "host": {}},
            "results": [{"system": "s", "dataset": dict(ds), "rep": i, "build_s": 1.0,
                         "points": [dict(point)]} for i in range(2)]}


def test_validator_rejects_unusable_runs():
    assert validate_run(sample_run()) == []

    def broken(change):
        run = copy.deepcopy(sample_run())
        change(run)
        return validate_run(run)

    assert broken(lambda r: r.pop("environment"))
    assert broken(lambda r: r["results"][0]["dataset"].pop("gt_sha256"))
    assert broken(lambda r: r["results"][1]["dataset"].update(base_sha256="y"))
    assert broken(lambda r: r["results"][0]["points"][0].update(recall=1.2))
    assert broken(lambda r: r["results"].pop())


def test_report_is_deterministic_and_honest(tmp_path):
    text = report.tables(sample_run())
    assert text == report.tables(sample_run())
    assert "1,234" in text and "not reached" in text
    pytest.importorskip("matplotlib")
    report.chart(sample_run(), tmp_path / "a.svg")
    report.chart(sample_run(), tmp_path / "b.svg")
    assert (tmp_path / "a.svg").read_bytes() == (tmp_path / "b.svg").read_bytes()
