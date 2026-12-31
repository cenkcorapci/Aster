"""Tests for the Aster Python client.

* ``StubServerTests`` run against an in-process fake HTTP server (no binary).
* ``LiveServerTests`` spawn a real ``aster serve`` and are skipped unless a
  binary is found via ``$ASTER_BIN`` or ``bazel-bin/aster/cli/aster``.

Run with ``python -m unittest discover -s clients/python -t clients/python``
(or pytest).
"""

from __future__ import annotations

import asyncio
import json
import os
import socket
import subprocess
import tempfile
import threading
import time
import unittest
from datetime import timedelta
from decimal import Decimal
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from aster import (
    AsterConnectionError,
    AsterError,
    Client,
    Document,
    NotFoundError,
)


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class _Stub(BaseHTTPRequestHandler):
    seen: list = []

    def log_message(self, *a):  # silence
        pass

    def _reply(self, code, obj, ctype="application/json"):
        data = obj if isinstance(obj, bytes) else json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _handle(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n).decode() if n else ""
        _Stub.seen.append((self.command, self.path, body, self.headers.get("X-API-Key")))
        if self.path == "/health":
            return self._reply(200, {"ok": True})
        if self.path == "/boom":
            return self._reply(500, {"error": "kaput"})
        if self.path.endswith("/docs/missing"):
            return self._reply(404, {"error": "document not found"})
        if self.path.startswith("/v1/collections/nocol"):
            return self._reply(404, {"error": "collection not found"})
        if self.path == "/slow":
            time.sleep(1.0)
            return self._reply(200, {})
        return self._reply(200, {"status": "ok", "hits": []})

    do_GET = do_PUT = do_POST = do_PATCH = do_DELETE = _handle


class StubServerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.httpd = ThreadingHTTPServer(("127.0.0.1", 0), _Stub)
        cls.port = cls.httpd.server_address[1]
        threading.Thread(target=cls.httpd.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()

    def setUp(self):
        _Stub.seen.clear()
        self.client = Client(base_url=f"http://127.0.0.1:{self.port}", api_key="k", timeout_ms=300)

    def test_requires_target(self):
        with self.assertRaises(ValueError):
            Client()

    def test_upsert_takes_arrays_without_a_truth_value(self):
        class Array(list):  # like a NumPy array
            def __bool__(self):
                raise ValueError("The truth value of an array is ambiguous")

        col = self.client.collection("c")
        col.upsert("a", Array([1.0, 2.0]))
        col.upsert_batch([{"id": "a", "vector": Array([1.0, 2.0])}])
        single, batch = (json.loads(body) for _, _, body, _ in _Stub.seen)
        self.assertEqual(single["vector"], [1.0, 2.0])
        self.assertEqual(batch["docs"][0]["vector"], [1.0, 2.0])

    def test_health_true_and_false(self):
        self.assertTrue(self.client.health())
        dead = Client(seeds=[f"127.0.0.1:{_free_port()}"], timeout_ms=200)
        self.assertFalse(dead.health())

    def test_error_mapping(self):
        with self.assertRaises(AsterError) as cm:
            self.client._request("GET", "/boom")
        self.assertEqual(cm.exception.status, 500)
        self.assertIn("kaput", str(cm.exception))
        with self.assertRaises(NotFoundError):
            self.client.collection("nocol").stats()

    def test_get_missing_doc_is_none_but_missing_collection_raises(self):
        self.assertIsNone(self.client.collection("c").get("missing"))
        with self.assertRaises(NotFoundError):
            self.client.collection("nocol").get("x")

    def test_connection_error_and_timeout(self):
        dead = Client(seeds=[f"127.0.0.1:{_free_port()}"], timeout_ms=200)
        with self.assertRaises(AsterConnectionError):
            dead.usage()
        with self.assertRaises(AsterConnectionError):
            self.client._request("GET", "/slow")

    def test_seed_failover(self):
        c = Client(
            seeds=[f"127.0.0.1:{_free_port()}", f"127.0.0.1:{self.port}"],
            timeout_ms=300,
        )
        self.assertTrue(c.health())

    def test_builder_urls_fail_over(self):
        client = (
            Client.builder()
            .urls(
                [
                    f"http://127.0.0.1:{_free_port()}",
                    f"http://127.0.0.1:{self.port}",
                ]
            )
            .timeout(0.3)
            .build()
        )
        self.assertTrue(client.health())

    def test_request_shape(self):
        col = self.client.create_collection("my col", 3, metric="l2", hnsw_m=8)
        method, path, body, key = _Stub.seen[-1]
        self.assertEqual((method, path), ("PUT", "/v1/collections/my%20col"))
        self.assertEqual(json.loads(body), {"dimension": 3, "metric": "l2", "hnsw_m": 8})
        self.assertEqual(key, "k")

        col.upsert("a/b c", [1, 2, 3], tags=["x"], metadata=b"bytes", timestamp=7)
        method, path, body, _ = _Stub.seen[-1]
        self.assertEqual(path, "/v1/collections/my%20col/docs/a%2Fb%20c")
        parsed = json.loads(body)
        self.assertEqual(parsed["vector"], [1.0, 2.0, 3.0])
        self.assertEqual(parsed["metadata"], "bytes")
        self.assertEqual(list(json.loads(body))[-1], "metadata")  # emitted last

        col.search([0.5, 0.5, 0.0], top_k=3, ef_search=64, tags=["x"])
        _, path, body, _ = _Stub.seen[-1]
        self.assertEqual(path, "/v1/collections/my%20col/search")
        self.assertEqual(
            json.loads(body),
            {"vector": [0.5, 0.5, 0.0], "top_k": 3, "ef_search": 64, "tags": ["x"]},
        )
        col.delete("d", timestamp=9)
        self.assertEqual(
            _Stub.seen[-1][:2],
            ("DELETE", "/v1/collections/my%20col/docs/d?timestamp=9"),
        )

    def test_builders(self):
        col = (
            self.client.new_collection("b").dimension(2).metric("dot").option("hnsw_m", 8).create()
        )
        self.assertEqual(
            json.loads(_Stub.seen[-1][2]), {"dimension": 2, "metric": "dot", "hnsw_m": 8}
        )
        col.upsert(Document.builder("a").vector((1, 2)).tags("x", "y").metadata("m").build())
        self.assertEqual(
            json.loads(_Stub.seen[-1][2]),
            {"vector": [1.0, 2.0], "tags": ["x", "y"], "metadata": "m"},
        )
        base = col.query([1, 0]).tags("x")
        self.assertEqual(base.top_k(3).ef_search(50).tags("y").run(), [])
        self.assertEqual(
            json.loads(_Stub.seen[-1][2]),
            {"vector": [1.0, 0.0], "top_k": 3, "ef_search": 50, "tags": ["x", "y"]},
        )
        self.assertEqual((base.limit, base.filter_tags), (10, ("x",)))  # unchanged
        with self.assertRaises(ValueError):
            Document.builder("a").build()
        with self.assertRaises(ValueError):
            Document.builder("a").vector([1]).vector("t", [1]).build()
        with self.assertRaises(ValueError):
            self.client.new_collection("c").create()
        with self.assertRaises(ValueError):
            self.client.new_collection("c").dimension(2).vector("t", dimension=2).create()
        self.client.new_collection("n").vector("t", dimension=2, hnsw_m=8).create()
        self.assertEqual(
            json.loads(_Stub.seen[-1][2]), {"vectors": {"t": {"dimension": 2, "hnsw_m": 8}}}
        )
        col.like("a").fields("t").weights({"t": 2}).offset(3).min_score(0.5).run()
        self.assertEqual(
            json.loads(_Stub.seen[-1][2]),
            {
                "like": "a",
                "top_k": 10,
                "fields": ["t"],
                "weights": {"t": 2.0},
                "offset": 3,
                "min_score": 0.5,
            },
        )
        with self.assertRaises(TypeError):
            col.upsert("a")

    def test_rejects_nan(self):
        with self.assertRaises(ValueError):
            self.client.collection("c").upsert("a", [float("nan")])


def _find_binary():
    env = os.environ.get("ASTER_BIN")
    if env and Path(env).exists():
        return env
    root = Path(__file__).resolve().parents[3]
    cand = root / "bazel-bin" / "aster" / "cli" / "aster"
    return str(cand) if cand.exists() else None


@unittest.skipUnless(_find_binary(), "aster binary not found (set ASTER_BIN)")
class LiveServerTests(unittest.TestCase):
    API_KEY = "test-key"

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.port = _free_port()
        cls.proc = subprocess.Popen(
            [
                _find_binary(),
                "serve",
                "--data-dir",
                cls.tmp.name,
                "--port",
                str(cls.port),
                "--api-key",
                cls.API_KEY,
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        cls.client = Client(seeds=[f"127.0.0.1:{cls.port}"], api_key=cls.API_KEY, timeout_ms=3000)
        deadline = time.time() + 10
        while time.time() < deadline and not cls.client.health():
            time.sleep(0.1)
        if not cls.client.health():
            cls.tearDownClass()
            raise RuntimeError("aster serve did not become healthy")

    @classmethod
    def tearDownClass(cls):
        cls.proc.terminate()
        try:
            cls.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            cls.proc.kill()
        cls.tmp.cleanup()

    def test_auth_required(self):
        with self.assertRaises(AsterError) as cm:
            Client(seeds=[f"127.0.0.1:{self.port}"]).usage()
        self.assertEqual(cm.exception.status, 401)
        # /health is unauthenticated
        self.assertTrue(Client(seeds=[f"127.0.0.1:{self.port}"]).health())

    def test_upsert_batch(self):
        col = self.client.create_collection("batch", 2, metric="l2")
        col.upsert_batch(
            [
                {"id": "a", "vector": [1, 0], "tags": ["x"], "metadata": "m"},
                {"id": "b", "vector": (0, 1), "timestamp": 7},
            ]
        )
        self.assertEqual(col.get("a").metadata, "m")
        self.assertEqual([h.id for h in col.search([0, 1], top_k=1)], ["b"])
        with self.assertRaises(AsterError):  # rejected as a whole
            col.upsert_batch([{"id": "c", "vector": [1, 1]}, {"id": "d", "vector": [1]}])
        self.assertIsNone(col.get("c"))

    def test_builder_round_trip_and_await(self):
        client = (
            Client.builder()
            .url(f"http://127.0.0.1:{self.port}")
            .api_key(self.API_KEY)
            .timeout(3)
            .build()
        )
        col = client.new_collection("builders").dimension(2).metric("l2").create()
        col.upsert_batch(
            [
                Document.builder("a").vector([1, 0]).tags("x").metadata("m").build(),
                Document("b", [0, 1]),
            ]
        )
        self.assertEqual(col.get("a").metadata, "m")
        self.assertEqual([h.id for h in col.query([0, 0.9]).top_k(1)], ["b"])

        async def many():
            query = col.query([1, 0])
            return await asyncio.gather(*(query.top_k(1) for _ in range(20)))

        self.assertEqual([hits[0].id for hits in asyncio.run(many())], ["a"] * 20)
        col.upsert(Document("a", [0, 5], timestamp=1))  # older than the stored one
        self.assertEqual(col.get("a").vector, [1.0, 0.0])
        client.close()
        self.assertTrue(client.health())
        col.drop()

    def test_survives_a_server_restart(self):
        with tempfile.TemporaryDirectory() as data:
            port = _free_port()
            client = Client.builder().url(f"http://127.0.0.1:{port}").build()

            def serve():
                p = subprocess.Popen(
                    [_find_binary(), "serve", "--data-dir", data, "--port", str(port)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                deadline = time.time() + 10
                while time.time() < deadline and not client.health():
                    time.sleep(0.05)
                return p

            server = serve()
            col = client.new_collection("r").dimension(2).create()
            col.upsert("a", [1, 0])
            server.terminate()
            server.wait(10)
            server = serve()
            try:
                self.assertIsNotNone(col.get("a"))  # over a stale connection
            finally:
                server.terminate()
                server.wait(10)

    def test_crud_search_tags(self):
        col = self.client.create_collection("crud", 3, metric="cosine")
        # idempotent
        self.client.create_collection("crud", 3, metric="cosine")
        with self.assertRaises(AsterError):
            self.client.create_collection("crud", 3, exist_ok=False)
        self.assertIn("crud", [c["name"] for c in self.client.list_collections()])

        col.upsert("a", [1, 0, 0], tags=["red"], metadata='alpha\nline2 "q" é 😀')
        col.upsert("b", [0.9, 0.1, 0], tags=["blue"], metadata="beta")
        col.upsert("c", [0, 1, 0], tags=["red", "blue"])

        doc = col.get("a")
        self.assertEqual(doc.id, "a")
        self.assertEqual(doc.vector, [1.0, 0.0, 0.0])
        self.assertEqual(doc.tags, ["red"])
        self.assertEqual(doc.metadata, 'alpha\nline2 "q" é 😀')
        self.assertIsNone(col.get("nope"))

        hits = col.search([1, 0, 0], top_k=3)
        self.assertEqual(hits[0].id, "a")
        self.assertEqual({h.id for h in hits}, {"a", "b", "c"})

        red = col.search([1, 0, 0], top_k=3, tags=["red"])
        self.assertEqual({h.id for h in red}, {"a", "c"})
        blue_only = col.search([1, 0, 0], top_k=3, tags=["blue"])
        self.assertEqual({h.id for h in blue_only}, {"b", "c"})

        with_meta = col.search([1, 0, 0], top_k=1, include_metadata=True)
        self.assertEqual(with_meta[0].metadata, 'alpha\nline2 "q" é 😀')

        col.upsert("a", [0, 0, 1], tags=["red"])  # replace
        self.assertEqual(col.get("a").vector, [0.0, 0.0, 1.0])

        col.delete("b")
        self.assertIsNone(col.get("b"))
        self.assertNotIn("b", {h.id for h in col.search([1, 0, 0], top_k=5)})

        col.flush()
        self.assertEqual(set(col.get("c").tags), {"red", "blue"})  # survives flush
        col.drop()
        with self.assertRaises(NotFoundError):
            col.stats()

    def test_special_ids(self):
        col = self.client.create_collection("ids", 2)
        for doc_id in ["with space", "pct%25", "ünï", "a+b", "x?y#z"]:
            col.upsert(doc_id, [1, 0], metadata=doc_id)
            got = col.get(doc_id)
            self.assertIsNotNone(got, doc_id)
            self.assertEqual(got.id, doc_id)
        with self.assertRaises(AsterError):
            col.get("a/b")  # '/' is not a valid doc id

    def test_stats_usage_and_metrics(self):
        col = self.client.create_collection("stats", 2)
        for i in range(5):
            col.upsert(f"d{i}", [1, i])
        col.search([1, 0], top_k=2)
        col.get("d0")
        st = col.stats()
        self.assertEqual(st["name"], "stats")
        self.assertEqual(st["dimension"], 2)
        self.assertGreaterEqual(st["vectors_estimate"], 5)
        for key in ("segment_count", "memtable_rows", "compaction_backlog"):
            self.assertIn(key, st)
        self.assertGreaterEqual(self.client.usage()["upserts"], 5)

        text = self.client.metrics()
        self.assertIn("# TYPE aster_searches_total counter", text)
        self.assertIn("# TYPE aster_hnsw_search_latency_seconds histogram", text)
        self.assertIn("# TYPE aster_build_info gauge", text)
        self.assertRegex(text, r'aster_build_info\{version="[^"]+"\} 1')
        self.assertRegex(text, r"(?m)^aster_gets_total [1-9]")
        col.drop()

    def test_configuration_and_management(self):
        col = (
            self.client.new_collection("managed")
            .dimension(2)
            .hnsw(m=8, ef_construction=50)
            .limits(max_vectors=1)
            .create()
        )
        info = col.info()
        self.assertEqual(
            [
                info[k]
                for k in (
                    "dimension",
                    "metric",
                    "hnsw_m",
                    "hnsw_ef_construction",
                    "hnsw_ef_search",
                    "max_vectors",
                    "max_qps",
                )
            ],
            [2, "cosine", 8, 50, 64, 1, 0],
        )
        self.assertIn(info, self.client.list_collections())

        col.upsert("a", [1, 0])
        with self.assertRaises(AsterError) as cm:
            col.upsert("b", [0, 1])
        self.assertEqual(cm.exception.status, 429)
        changed = col.configure(max_vectors=0, hnsw_ef_search=100)
        self.assertEqual(
            changed,
            {**info, "max_vectors": 0, "hnsw_ef_search": 100, "hnsw_ef_search_default": 100},
        )
        self.assertEqual(changed, col.info())
        col.upsert("b", [0, 1])
        with self.assertRaises(AsterError):
            col.configure()

        self.assertGreaterEqual(self.client.flush_all(), 1)
        self.assertEqual(col.stats()["memtable_rows"], 0)
        col.delete("a")
        col.flush()
        col.compact()
        stats = col.stats()
        self.assertEqual((stats["vectors_estimate"], stats["segment_count"]), (1, 1))
        col.drop()

    def test_named_vectors(self):
        col = (
            self.client.new_collection("shop")
            .vector("title", dimension=2)
            .vector("image", dimension=3, metric="l2", index="ivf", encoding="int8")
            .hnsw(ef_search=90)
            .create()
        )
        info = col.info()
        self.assertEqual(info["dimension"], 5)
        self.assertEqual(
            info["vectors"]["image"],
            {"dimension": 3, "metric": "l2", "encoding": "int8", "index": "ivf"},
        )
        self.assertEqual(info["vectors"]["title"]["hnsw_ef_search"], 90)
        self.assertEqual(col.configure(ivf_probes=5)["vectors"]["image"]["ivf_probes"], 5)

        col.upsert_batch(
            [
                Document.builder("both")
                .vector("title", [1, 0.2])
                .vector("image", [1, 0, 0.2])
                .tags("x")
                .build(),
                Document("title", vectors={"title": [1, 0]}),
                {"id": "image", "vectors": {"image": (1, 0, 0)}},
            ]
        )
        col.upsert("far", {"title": [-1, 0], "image": [-1, 0, 0]}, tags=["x"])
        self.assertEqual(col.get("title").vectors, {"title": [1.0, 0.0]})
        self.assertEqual(col.get("title").vector, [])

        def ids(query):
            return [h.id for h in query]

        near = {"title": [1, 0], "image": [1, 0, 0]}
        for flushed in (False, True):
            if flushed:
                col.flush()
            self.assertEqual(ids(col.query({"title": [1, 0]})), ["title", "both", "far"])
            hits = col.query(near).run()
            self.assertEqual(hits[0].id, "both")
            self.assertEqual(set(hits[0].scores), {"title", "image"})
            self.assertEqual({h.id: set(h.scores) for h in hits}["title"], {"title"})
            weighted = col.query(near).weights({"image": 3}).fusion("score")
            self.assertEqual(ids(weighted), ["both", "image", "far", "title"])
            self.assertEqual(ids(weighted.offset(1).top_k(1)), ["image"])
            self.assertEqual(ids(col.like("both").fields("image").probes(9)), ["image", "far"])
            self.assertEqual(ids(col.like("both").tags("x")), ["far"])
            self.assertEqual(ids(col.query({"title": [1, 0]}).min_score(0.9)), ["title", "both"])
        with self.assertRaises(NotFoundError):
            col.like("nobody").run()
        with self.assertRaises(AsterError):
            col.query([1, 0]).run()
        col.drop()

    def test_fast_tags(self):
        col = self.client.create_collection("py-fast", dimension=2)
        col.upsert("a", [1, 0], tags=["x"])
        col.upsert("b", [0, 1])
        self.assertEqual([h.id for h in col.query([0, 1]).tags("x").fast_tags()], ["a"])
        self.assertEqual([h.id for h in col.search([0, 1], tags=["x"], fast_tags=True)], ["a"])
        col.drop()

    def test_metrics_indexes_and_encodings(self):
        for metric, index, encoding, best in [
            ("l1", "ivf", "float16", 0),
            ("dot", "flat", "int8", 5),
            ("l2", "hnsw", "int10", 0),
            ("hamming", "hnsw", None, 0),
            ("jaccard", "flat", None, 1),
        ]:
            with self.subTest(metric):
                builder = self.client.new_collection("kinds").dimension(4).metric(metric)
                builder.index(index)
                if encoding:
                    builder.encoding(encoding)
                if index == "ivf":
                    builder.ivf(lists=2, probes=2)
                col = builder.create()
                bits = metric in ("hamming", "jaccard")
                col.upsert("a", [1, 1, 0, 0] if bits else [1, 2, 0, 0])
                col.upsert("b", [1, 1, 1, 0] if bits else [-1, 2, 0, 0])
                col.flush()
                info = col.info()
                self.assertEqual((info["metric"], info["index"]), (metric, index))
                self.assertEqual(info["encoding"], encoding or "bits")
                hits = col.query([1, 1, 0, 0] if bits else [1, 2, 0, 0]).run()
                self.assertEqual([h.id for h in hits], ["a", "b"])
                self.assertAlmostEqual(hits[0].score, best, 1)
                col.drop()

    def test_columns(self):
        col = (
            self.client.new_collection("columns")
            .dimension(2)
            .metric("l2")
            .column("title", "string", search=True, stemmer="english", stopwords="english")
            .column("price", "float")
            .column("stock", "int")
            .column("debt", "bignumber")
            .column("brand", "string")
            .column("extra", "json")
            .column("terms", "sparse")
            .create()
        )
        info = col.info()
        self.assertEqual(info["columns"]["price"]["type"], "float")
        self.assertEqual(info["columns"]["title"]["stemmer"], "english")
        a = {
            "title": "The desk lamps",
            "price": 9.5,
            "stock": 2**60,
            "debt": "0.10",
            "brand": "acme",
            "extra": {"k": [1, None]},
            "terms": {7: 1.5, 3: 0.5},
        }
        col.upsert(
            Document.builder("a").vector([1, 0]).columns(**{**a, "debt": Decimal("0.10")}).build()
        )
        col.upsert("b", [2, 0], columns={"title": "Lamp", "price": 20, "brand": "acme"})
        col.upsert_batch(
            [
                {
                    "id": "c",
                    "vector": [3, 0],
                    "columns": {"title": "chair", "brand": "other", "price": 15},
                },
                Document("d", [4, 0], columns={"terms": {3: 2}}),
            ]
        )
        self.assertEqual(col.get("a").columns, {**a, "debt": "0.1"})

        def ids(query):
            return [h.id for h in query]

        near = col.query([1, 0])
        self.assertEqual(ids(col.match("title", "the lamp")), ["b", "a"])
        self.assertEqual(ids(col.match("title", "desk lamp", all=True)), ["a"])
        self.assertEqual(ids(col.match("terms", {3: 1})), ["d", "a"])
        both = near.match("title", "chair", weight=3).weight(0.5).run()
        self.assertEqual((both[0].id, set(both[0].scores)), ("c", {"vector", "title"}))
        self.assertEqual(ids(near.where(price={"lt": 16})), ["a", "c"])
        self.assertEqual(ids(near.where(brand=["other"], price=15)), ["c"])
        self.assertEqual(ids(near.where({"brand": "other"}, {"brand": None})), ["c", "d"])
        self.assertEqual(ids(near.where(debt=Decimal("0.1"))), ["a"])
        self.assertEqual(ids(near.sort("-price")), ["b", "c", "a", "d"])
        self.assertEqual(ids(near.candidates(2).sort("-price")), ["b", "a"])
        hits = near.top_k(2).select("price", "terms").run()
        self.assertEqual(hits[0].columns, {"price": 9.5, "terms": {3: 0.5, 7: 1.5}})
        self.assertEqual(hits.groups, [])

        hits = near.group_by("brand").aggregate(n="count", cheapest="min:price").run()
        self.assertEqual([h.id for h in hits], ["a", "c", "d"])
        self.assertEqual([g.value for g in hits.groups], ["acme", "other", None])
        self.assertEqual([h.id for h in hits.groups[1].hits], ["c"])
        self.assertEqual(hits.groups[0].count, 2)
        self.assertEqual(hits.groups[0].aggregates, {"n": 2, "cheapest": 9.5})
        with self.assertRaises(AsterError):
            near.where(nope=1).run()
        col.drop()

        texts = self.client.new_collection("texts").column("body", "text", search=True).create()
        texts.upsert("1", columns={"body": "hello world"})
        self.assertEqual(ids(texts.match("body", "World")), ["1"])
        self.assertEqual(texts.get("1").vector, [])
        texts.drop()

    def test_time_to_live(self):
        col = self.client.new_collection("ttl").dimension(1).ttl(timedelta(hours=1)).create()
        self.assertEqual(col.info()["ttl_seconds"], 3600)
        col.upsert("hour", [1])
        col.upsert("short", [1], ttl=1)
        col.upsert(Document.builder("stays").vector([1]).ttl(0).build())
        self.assertIsNone(col.get("stays").expires_at)
        hour = col.get("hour")
        self.assertEqual(hour.expires_at // 10**6 - hour.timestamp // 10**6, 3600)
        self.assertEqual(col.configure(ttl=0)["ttl_seconds"], 0)
        time.sleep(1.1)
        self.assertIsNone(col.get("short"))
        self.assertEqual({h.id for h in col.query([1])}, {"hour", "stays"})
        col.drop()

    def test_queries(self):
        named = Client(
            base_url=f"http://127.0.0.1:{self.port}", api_key=self.API_KEY, name="py tests"
        )
        self.assertEqual(named.queries("py tests"), [])
        self.assertEqual(named.stop_queries("py tests"), 0)
        with self.assertRaises(NotFoundError):
            named.stop_query("nothing")

    def test_validation_errors(self):
        col = self.client.create_collection("val", 2)
        with self.assertRaises(AsterError) as cm:
            col.upsert("x", [1, 2, 3])  # wrong dimension
        self.assertEqual(cm.exception.status, 400)
        with self.assertRaises(AsterError):
            col.search([1, 0], top_k=0)
        with self.assertRaises(NotFoundError):
            self.client.collection("missing_col").upsert("x", [1, 0])
        col.drop()

    def test_a_single_server_is_not_a_cluster(self):
        self.assertFalse(self.client.cluster()["enabled"])
        with self.assertRaises(AsterError) as cm:
            self.client.new_collection("repl").dimension(2).replication(3).create()
        self.assertEqual(cm.exception.status, 400)
        col = self.client.create_collection("levels", 2)
        col.upsert("a", [1, 0], consistency="ALL")
        self.assertEqual(col.with_consistency("one").get("a").id, "a")
        with self.assertRaises(AsterError) as cm:
            col.configure(read_consistency="local_one")
        self.assertEqual(cm.exception.status, 400)
        col.drop()


@unittest.skipUnless(os.environ.get("ASTER_CLUSTER_URL"), "ASTER_CLUSTER_URL not set")
class ClusterTests(unittest.TestCase):
    def test_replication(self):
        client = Client(
            base_url=os.environ["ASTER_CLUSTER_URL"], api_key=os.environ["ASTER_AUTH_KEY"]
        )
        cluster = client.cluster()
        self.assertTrue(cluster["enabled"])
        self.assertEqual([n["id"] for n in cluster["nodes"]], ["n1", "n2", "n3"])
        self.assertEqual([n["datacenter"] for n in cluster["nodes"]], ["west", "west", "east"])
        self.assertEqual(cluster["nodes"][2]["rack"], "rack3")
        self.assertTrue(cluster["settled"])
        with self.assertRaises(NotFoundError):
            client.remove_node("missing", force=True)
        col = (
            client.new_collection("py-cluster")
            .dimension(2)
            .datacenters({"west": 1, "east": 1})
            .replication(write="each_quorum", read="LOCAL_QUORUM")
            .create()
        )
        try:
            info = col.info()
            self.assertEqual(info["replication_factor"], 2)
            self.assertEqual(info["write_consistency"], "each_quorum")
            self.assertEqual(info["read_consistency"], "local_quorum")
            self.assertEqual(info["datacenters"], {"west": 1, "east": 1})
            self.assertEqual(len(info["replicas"]), 2)
            careful = col.with_consistency("each_quorum")
            careful.upsert("a", [1, 0])
            careful.upsert_batch([{"id": "b", "vector": [0, 1]}])
            self.assertEqual(careful.get("a").id, "a")
            self.assertEqual([h.id for h in careful.query([1, 0]).run()], ["a", "b"])
            self.assertEqual([h.id for h in col.search([1, 0], consistency="QUORUM")], ["a", "b"])
            careful.delete("b")
            self.assertIsNone(col.get("b", consistency="all"))
            changed = col.configure(read_consistency="LOCAL_ONE", write_consistency="QUORUM")
            self.assertEqual(changed["read_consistency"], "local_one")
            self.assertEqual(changed["write_consistency"], "quorum")
            split = client.new_collection("py-parts").dimension(2).virtual_nodes(4).create()
            try:
                self.assertEqual(split.info()["virtual_nodes"], 4)
                split.upsert_batch([{"id": str(i), "vector": [1, i]} for i in range(50)])
                resized = split.configure(virtual_nodes=2)
                self.assertEqual(resized.get("resizing_to", resized["virtual_nodes"]), 2)
                deadline = time.monotonic() + 30
                while resized["virtual_nodes"] != 2 and time.monotonic() < deadline:
                    time.sleep(0.1)
                    resized = split.info()
                self.assertEqual(resized["virtual_nodes"], 2)
                self.assertEqual([h.id for h in split.query([1, 0]).top_k(3)], ["0", "1", "2"])
            finally:
                split.drop()
            with self.assertRaises(AsterError) as cm:
                col.get("a", consistency="most")
            self.assertEqual(cm.exception.status, 400)
        finally:
            col.drop()


if __name__ == "__main__":
    unittest.main()
