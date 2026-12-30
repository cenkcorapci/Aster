"""Adapters for standalone services. They mostly build requests and read answers;
loadgen.py does all timed I/O, so every system goes through the same client."""

import hashlib
import json
import struct
import time

import numpy as np


def http(method, path, body=None):
    data = b"" if body is None else json.dumps(body, separators=(",", ":")).encode()
    head = (
        f"{method} {path} HTTP/1.1\r\nHost: bench\r\n"
        f"Content-Type: application/json\r\nContent-Length: {len(data)}\r\n\r\n"
    )
    return head.encode() + data


def write_requests(path, requests):
    with open(path, "wb") as f:
        for r in requests:
            f.write(struct.pack("<I", len(r)) + r)


def vec(v):
    # float() of a float32 prints up to 17 digits, as a naive client would send.
    return [float(x) for x in v]


class Aster:
    name = "bench"  # of the collection
    port = 8080
    data_dir = "/data"
    durability = "WAL group-synced every few ms (wal_sync=every_ms)"
    command = ["serve", "--host", "0.0.0.0", "--port", "8080"]
    ready_path = "/health"

    def __init__(self, batch_endpoint):
        self.batch_endpoint = batch_endpoint

    def create(self, dim, metric, index):
        return [
            http(
                "PUT",
                f"/v1/collections/{self.name}",
                {
                    "dimension": dim,
                    "metric": metric,
                    "hnsw_m": index["m"],
                    "hnsw_ef_construction": index["ef_construction"],
                },
            )
        ]

    def ingest(self, base, batch):
        """Returns (requests, rows per request actually used)."""
        if not self.batch_endpoint:
            return [
                http("PUT", f"/v1/collections/{self.name}/docs/{i}", {"vector": vec(v)})
                for i, v in enumerate(base)
            ], 1
        return [
            http(
                "POST",
                f"/v1/collections/{self.name}/docs",
                {
                    "docs": [
                        {"id": str(i), "vector": vec(base[i])}
                        for i in range(s, min(s + batch, len(base)))
                    ]
                },
            )
            for s in range(0, len(base), batch)
        ], batch

    def upsert(self, ids, vectors):
        return http(
            "POST",
            f"/v1/collections/{self.name}/docs",
            {"docs": [{"id": str(i), "vector": vec(v)} for i, v in zip(ids, vectors)]},
        )

    def finalize(self):
        # Flush seals the memtable and returns once every graph is built.
        return [http("POST", f"/v1/collections/{self.name}/flush")]

    def status(self):
        return http("GET", f"/v1/collections/{self.name}/stats")

    def is_ready(self, body, n):
        s = json.loads(body)
        if "memtable_rows" not in s:
            raise RuntimeError(f"not the statistics of a collection: {body[:300]}")
        if s["memtable_rows"] == 0 and s["vectors_estimate"] < n:
            # More is fine: replaced versions count until a merge drops them.
            raise RuntimeError(f"row count {s['vectors_estimate']} != {n}")
        return s["memtable_rows"] == 0

    def is_settled(self, body):
        # 1.3.0 merges leftover segments once writes have paused.
        return not json.loads(body).get("idle_merge_pending", False)

    def segments(self, body):
        return json.loads(body)["segment_count"]

    def search(self, q, k, ef):
        return http(
            "POST",
            f"/v1/collections/{self.name}/search",
            {"vector": vec(q), "top_k": k, "ef_search": ef},
        )

    def ids(self, body):
        return [int(h["id"]) for h in json.loads(body)["hits"]]


class Qdrant:
    name = "bench"
    port = 6333
    data_dir = "/qdrant/storage"
    durability = "wait=true; WAL flushed on Qdrant's default 5 s interval"
    command = []
    ready_path = "/readyz"
    # Grey: after a restart, until the next write. Nothing runs then.
    at_rest = ("green", "grey")

    def __init__(self, on_disk=False):
        self.on_disk = on_disk  # its setting for data larger than memory

    def create(self, dim, metric, index):
        return [
            http(
                "PUT",
                f"/collections/{self.name}",
                {
                    "vectors": {
                        "size": dim,
                        "on_disk": self.on_disk,
                        "distance": {"l2": "Euclid", "cosine": "Cosine"}[metric],
                    },
                    "hnsw_config": {
                        "m": index["m"],
                        "on_disk": self.on_disk,
                        "ef_construct": index["ef_construction"],
                    },
                    # Index every segment, however small, as Aster does.
                    "optimizers_config": {"indexing_threshold": 1},
                },
            )
        ]

    def ingest(self, base, batch):
        return [
            http(
                "PUT",
                f"/collections/{self.name}/points?wait=true",
                {
                    "points": [
                        {"id": i, "vector": vec(base[i])}
                        for i in range(s, min(s + batch, len(base)))
                    ]
                },
            )
            for s in range(0, len(base), batch)
        ], batch

    def upsert(self, ids, vectors):
        return http(
            "PUT",
            f"/collections/{self.name}/points?wait=true",
            {"points": [{"id": int(i), "vector": vec(v)} for i, v in zip(ids, vectors)]},
        )

    def finalize(self):
        return []

    def status(self):
        return http("GET", f"/collections/{self.name}")

    def is_ready(self, body, n):
        s = json.loads(body)["result"]
        # The last, still appendable segment may stay unindexed for good.
        done = s["status"] in self.at_rest and s["indexed_vectors_count"] >= 0.95 * n
        if done and s["points_count"] != n:
            raise RuntimeError(f"row count {s['points_count']} != {n}")
        return done

    def is_settled(self, body):
        return json.loads(body)["result"]["status"] in self.at_rest

    def segments(self, body):
        return json.loads(body)["result"]["segments_count"]

    def search(self, q, k, ef):
        return http(
            "POST",
            f"/collections/{self.name}/points/query",
            {"query": vec(q), "limit": k, "params": {"hnsw_ef": ef}},
        )

    def ids(self, body):
        return [p["id"] for p in json.loads(body)["result"]["points"]]


class Milvus:
    """Milvus standalone with etcd inside and local storage, as its script
    standalone_embed.sh starts it."""

    port = 19530
    data_dir = "/var/lib/milvus"
    durability = "write-ahead log (Milvus defaults)"
    start_timeout_s = 180
    # Errors come with status 200.
    ok_body = '"code":0'
    docker_args = [
        "--security-opt",
        "seccomp:unconfined",
        "--user",
        "0:0",
        "-e",
        "ETCD_USE_EMBED=true",
        "-e",
        "ETCD_DATA_DIR=/var/lib/milvus/etcd",
        "-e",
        "ETCD_CONFIG_PATH=/milvus/configs/embedEtcd.yaml",
        "-e",
        "COMMON_STORAGETYPE=local",
        "-e",
        "DEPLOY_MODE=STANDALONE",
    ]
    command = [
        "bash",
        "-c",
        (
            "printf 'listen-client-urls: http://0.0.0.0:2379\\n"
            "advertise-client-urls: http://0.0.0.0:2379\\n"
            "quota-backend-bytes: 4294967296\\nauto-compaction-mode: revision\\n"
            'auto-compaction-retention: "1000"\\n\' > /milvus/configs/embedEtcd.yaml && '
            "exec milvus run standalone"
        ),
    ]
    name = "bench"

    def _post(self, path, **body):
        return http("POST", f"/v2/vectordb/{path}", {"collectionName": self.name, **body})

    @staticmethod
    def probe():
        return http("POST", "/v2/vectordb/collections/list", {})

    def create(self, dim, metric, index):
        return [
            self._post(
                "collections/create",
                schema={
                    "autoId": False,
                    "enabledDynamicField": False,
                    "fields": [
                        {"fieldName": "id", "dataType": "Int64", "isPrimary": True},
                        {
                            "fieldName": "v",
                            "dataType": "FloatVector",
                            "elementTypeParams": {"dim": str(dim)},
                        },
                    ],
                },
                indexParams=[
                    {
                        "fieldName": "v",
                        "indexName": "v",
                        "metricType": {"l2": "L2", "cosine": "COSINE"}[metric],
                        "params": {
                            "index_type": "HNSW",
                            "M": index["m"],
                            "efConstruction": index["ef_construction"],
                        },
                    }
                ],
            )
        ]

    def ingest(self, base, batch):
        return [
            self._post(
                "entities/upsert",
                data=[{"id": i, "v": vec(base[i])} for i in range(s, min(s + batch, len(base)))],
            )
            for s in range(0, len(base), batch)
        ], batch

    def upsert(self, ids, vectors):
        return self._post(
            "entities/upsert", data=[{"id": int(i), "v": vec(v)} for i, v in zip(ids, vectors)]
        )

    def finalize(self):
        return [self._post("collections/flush")]

    def reload(self):
        """Once the index is built. Until a segment is loaded again, searches use
        an interim index, whose recall does not depend on ef."""
        self.reloaded = time.time()
        return [self._post("collections/release"), self._post("collections/load")]

    def status(self):
        return self._post("indexes/describe", indexName="v")

    def is_ready(self, body, n):
        s = json.loads(body)["data"][0]
        if s["indexState"] == "Failed":
            raise RuntimeError(f"index failed: {body[:300]}")
        return s["indexState"] == "Finished" and s["pendingRows"] == 0 and s["indexedRows"] >= n

    def is_settled(self, body):
        # Loading takes a moment, and searches may miss the writes of the last 5
        # seconds (consistency level "Bounded", the default).
        return time.time() - self.reloaded > 10

    def segments(self, body):
        return 0  # not in the answer

    def search(self, q, k, ef):
        return self._post(
            "entities/search",
            data=[vec(q)],
            annsField="v",
            limit=k,
            outputFields=["id"],
            searchParams={"params": {"ef": ef}},
        )

    def ids(self, body):
        return [int(h["id"]) for h in json.loads(body)["data"]]


def cql(opcode, body, stream=0):
    return struct.pack(">BBhBI", 4, 0, stream, opcode, len(body)) + body


def cql_query(text):
    return cql(7, struct.pack(">I", len(text)) + text.encode() + b"\x00\x01\x00")


class Cassandra:
    """Cassandra 5 with a vector index (SAI). It runs from the official tarball and
    a Java runtime below system["home"], in a plain glibc image."""

    port = 9042
    protocol = "cql"
    data_dir = "/data"
    durability = "commit log synced every 10 s (cassandra_latest.yaml)"
    start_timeout_s = 240
    keyspace = (
        "CREATE KEYSPACE bench WITH replication = "
        "{'class': 'SimpleStrategy', 'replication_factor': 1}"
    )
    insert = "INSERT INTO bench.items (id, v) VALUES (?, ?)"
    select = "SELECT id FROM bench.items ORDER BY v ANN OF ? LIMIT ?"

    def __init__(self, heap="1536M"):
        # Recommended for new clusters, instead of the defaults that allow a
        # downgrade to Cassandra 4.
        self.command = [
            "bash",
            "-c",
            (
                # The start script sizes direct memory by what free reports, which
                # the image lacks and which would be the host's.
                "mkdir /tmp/bin && printf '#!/bin/sh\\necho Mem: "
                "$(($(cat /sys/fs/cgroup/memory.max) / 1048576))\\n' > /tmp/bin/free && "
                "chmod +x /tmp/bin/free && export PATH=/tmp/bin:$PATH && "
                "cp -r /home/cassandra/conf /tmp/conf && cd /tmp/conf && "
                "sed -e 's/^rpc_address:.*/rpc_address: 0.0.0.0/' "
                '-e "s/^# broadcast_rpc_address:.*/broadcast_rpc_address: $(hostname -i)/" '
                "cassandra_latest.yaml > cassandra.yaml && "
                "export JAVA_HOME=/home/jre CASSANDRA_CONF=/tmp/conf "
                "CASSANDRA_LOG_DIR=/tmp/log "
                f"MAX_HEAP_SIZE={heap} && "
                "exec /home/cassandra/bin/cassandra -f -R "
                "-Dcassandra.storagedir=/data "
                "-Dcassandra.sai.vector.allow_custom_parameters=true"
            ),
        ]

    @staticmethod
    def volumes(system):
        return ["-v", f"{system['home']}:/home:ro"]

    @staticmethod
    def probe():
        return cql(5, b"")  # OPTIONS

    @staticmethod
    def nodetool(*args):
        return [
            "env",
            "JAVA_HOME=/home/jre",
            "CASSANDRA_CONF=/tmp/conf",
            "/home/cassandra/bin/nodetool",
            *args,
        ]

    def create(self, dim, metric, index):
        function = {"l2": "euclidean", "cosine": "cosine"}[metric]
        return [
            cql_query(self.keyspace),
            cql_query(f"CREATE TABLE bench.items (id int PRIMARY KEY, v vector<float, {dim}>)"),
            cql_query(
                "CREATE INDEX items_v ON bench.items (v) USING 'sai' WITH "
                f"OPTIONS = {{'similarity_function': '{function}', "
                f"'maximum_node_connections': '{index['m']}', "
                f"'construction_beam_width': '{index['ef_construction']}'}}"
            ),
            *(cql(9, struct.pack(">I", len(q)) + q.encode()) for q in (self.insert, self.select)),
        ]

    @staticmethod
    def execute(statement, values, stream=0):
        # A prepared statement is known by the MD5 of its text.
        return cql(
            10,
            b"\x00\x10"
            + hashlib.md5(statement.encode()).digest()
            + b"\x00\x01\x03"  # consistency ONE; with values, skip metadata
            + struct.pack(">H", len(values))
            + b"".join(struct.pack(">I", len(v)) + v for v in values),
            stream,
        )

    @staticmethod
    def floats(v):
        return np.asarray(v, dtype=">f4").tobytes()

    def ingest(self, base, batch):
        # As drivers do it: single writes, many of them in flight. Multi-row
        # batches are meant for one partition and limited to 50 KiB.
        return [
            b"".join(
                self.execute(self.insert, [struct.pack(">i", i), self.floats(base[i])], i - s)
                for i in range(s, min(s + batch, len(base)))
            )
            for s in range(0, len(base), batch)
        ], batch

    def finalize(self):
        return []

    # One segment, which is its best case for searches.
    admin = [("flush", "bench"), ("compact", "bench")]

    def status(self):
        return cql_query("SELECT count(*) FROM bench.items")

    def is_ready(self, body, n):
        count = int.from_bytes(body.encode("latin-1")[-8:], "big")
        if count != n:
            raise RuntimeError(f"row count {count} != {n}")
        return True

    def is_settled(self, body):
        return True

    def segments(self, body):
        return 1

    def search(self, q, k, ef):
        # 5.0 has no search effort setting. Asking for more rows than needed is
        # how to raise recall; only the first k count.
        return self.execute(self.select, [self.floats(q), struct.pack(">i", max(k, ef))])

    def ids(self, body, k=10):
        data = body.encode("latin-1")
        kind, flags, _, rows = struct.unpack_from(">IIII", data)
        if kind != 2 or not flags & 4:  # rows, without metadata
            raise ValueError("unexpected answer")
        return [struct.unpack_from(">Ii", data, 16 + 8 * i)[1] for i in range(min(rows, k))]


def make(kind):
    if kind == "cassandra":
        return Cassandra()
    if kind == "aster-rows":
        return Aster(batch_endpoint=False)
    if kind == "aster":
        return Aster(batch_endpoint=True)
    if kind == "qdrant":
        return Qdrant()
    if kind == "qdrant-disk":
        return Qdrant(on_disk=True)
    if kind == "milvus":
        return Milvus()
    raise ValueError(f"unknown service adapter {kind}")
