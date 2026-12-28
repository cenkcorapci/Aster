"""Aster Python client over the HTTP JSON API (``aster serve``).

Standard library only. Connections are kept open and reused; a :class:`Client`
is safe to share across threads::

    from aster import Client, Document

    client = Client.builder().url("http://127.0.0.1:8080").build()
    products = client.new_collection("products").dimension(3).create()

    products.upsert(
        Document.builder("sku-1").vector([0.1, 0.2, 0.3]).tags("sale").build()
    )
    for hit in products.query([0.1, 0.2, 0.3]).top_k(5).tags("sale"):
        print(hit.id, hit.score)

Endpoints used (see ``aster/server/http_api.cc``)::

    GET    /health
    GET    /metrics
    GET    /v1/usage
    POST   /v1/admin/drain
    GET    /v1/collections
    PUT    /v1/collections/{name}
    GET    /v1/collections/{name}
    PATCH  /v1/collections/{name}
    GET    /v1/collections/{name}/stats
    DELETE /v1/collections/{name}
    POST   /v1/collections/{name}/search
    POST   /v1/collections/{name}/flush
    POST   /v1/collections/{name}/compact
    PUT    /v1/collections/{name}/docs/{id}
    GET    /v1/collections/{name}/docs/{id}
    DELETE /v1/collections/{name}/docs/{id}
"""

from __future__ import annotations

import asyncio
import collections
import http.client
import json
import math
import urllib.parse
from dataclasses import dataclass, field, replace
from typing import Any, Dict, Generator, Iterable, Iterator, List, Mapping, Optional, Sequence, Tuple, Union

__all__ = [
    "AsterConnectionError",
    "AsterError",
    "Client",
    "ClientBuilder",
    "Collection",
    "CollectionBuilder",
    "Document",
    "DocumentBuilder",
    "Hit",
    "NotFoundError",
    "Query",
]


class AsterError(Exception):
    """Server returned a non-2xx response."""

    def __init__(self, status: int, message: str) -> None:
        super().__init__(f"aster http {status}: {message}")
        self.status = status
        self.message = message


class NotFoundError(AsterError):
    """HTTP 404 (collection or document does not exist)."""


class AsterConnectionError(AsterError):
    """Transport failure (refused, reset, timeout, malformed response)."""

    def __init__(self, message: str) -> None:
        super().__init__(0, message)


@dataclass(frozen=True)
class Hit:
    id: str
    score: float
    metadata: Optional[str] = None


@dataclass(frozen=True)
class Document:
    """A stored vector. ``timestamp`` is in microseconds and the newest write
    wins; 0 means now."""

    id: str
    vector: Sequence[float]
    tags: List[str] = field(default_factory=list)
    timestamp: int = 0
    metadata: str = ""

    @staticmethod
    def builder(id: str) -> "DocumentBuilder":
        return DocumentBuilder(id)


class DocumentBuilder:
    """``Document.builder("sku-1").vector([...]).tags("sale").build()``"""

    def __init__(self, id: str) -> None:
        self._id = id
        self._vector: Optional[Sequence[float]] = None
        self._tags: List[str] = []
        self._timestamp = 0
        self._metadata = ""

    def vector(self, values: Sequence[float]) -> "DocumentBuilder":
        self._vector = values
        return self

    def tags(self, *tags: str) -> "DocumentBuilder":
        """Adds tags."""
        self._tags.extend(tags)
        return self

    def metadata(self, text: str) -> "DocumentBuilder":
        self._metadata = text
        return self

    def timestamp(self, microseconds: int) -> "DocumentBuilder":
        self._timestamp = microseconds
        return self

    def build(self) -> Document:
        if self._vector is None:
            raise ValueError(f"document {self._id!r} has no vector")
        return Document(
            self._id, _vector(self._vector), list(self._tags), self._timestamp, self._metadata
        )


@dataclass(frozen=True, eq=False)  # asyncio.gather() needs a hash
class Query:
    """A search, from :meth:`Collection.query`. Every step returns a new query,
    so one can be kept and refined. It is sent by :meth:`run`, by iterating over
    it, or by ``await``."""

    _collection: "Collection" = field(repr=False)
    vector: Tuple[float, ...]
    limit: int = 10
    ef: Optional[int] = None
    filter_tags: Tuple[str, ...] = ()

    def top_k(self, count: int) -> "Query":
        """How many documents to return. Default 10."""
        return replace(self, limit=count)

    def ef_search(self, ef: int) -> "Query":
        """Higher finds more of the true neighbours and takes longer."""
        return replace(self, ef=ef)

    def tags(self, *tags: str) -> "Query":
        """Only documents that carry all of these tags."""
        return replace(self, filter_tags=self.filter_tags + tags)

    def run(self) -> List["Hit"]:
        """The nearest documents, best first."""
        return self._collection.search(
            self.vector, top_k=self.limit, ef_search=self.ef, tags=self.filter_tags
        )

    def __iter__(self) -> Iterator["Hit"]:
        return iter(self.run())

    def __await__(self) -> Generator[Any, None, List["Hit"]]:
        return asyncio.to_thread(self.run).__await__()


def _vector(values: Sequence[float]) -> List[float]:
    out = [float(v) for v in values]  # accepts numpy arrays / iterables
    if any(math.isnan(v) or math.isinf(v) for v in out):
        raise ValueError("vector contains NaN or Inf")
    return out


def _metadata(value: Union[str, bytes, None]) -> Optional[str]:
    if value is None:
        return None
    if isinstance(value, (bytes, bytearray, memoryview)):
        return bytes(value).decode("utf-8")
    return value


def _quote(segment: str) -> str:
    return urllib.parse.quote(segment, safe="")


@dataclass
class Collection:
    """Handle to a single collection; cheap to create, safe to cache."""

    name: str
    _client: Optional["Client"] = field(default=None, repr=False, compare=False)

    def _c(self) -> "Client":
        if self._client is None:
            raise RuntimeError("Collection is not bound to a Client")
        return self._client

    def _path(self, *tail: str) -> str:
        return "/".join(["/v1/collections", _quote(self.name), *tail]).replace(
            "//", "/"
        )

    def upsert(
        self,
        id: Union[str, Document],
        vector: Optional[Sequence[float]] = None,
        *,
        tags: Iterable[str] = (),
        metadata: Union[str, bytes, None] = None,
        timestamp: Optional[int] = None,
        consistency: str = "ONE",
    ) -> None:
        """Insert or replace a document: ``upsert(document)``, or
        ``upsert("sku-1", vector, tags=[...])``. ``consistency`` is accepted for
        forward compatibility; the single-node HTTP server ignores it."""
        if isinstance(id, Document):
            if vector is not None:
                raise TypeError("pass a Document or an id and a vector, not both")
            doc = id
            id, vector, tags = doc.id, doc.vector, doc.tags
            metadata, timestamp = doc.metadata, doc.timestamp or None
        elif vector is None:
            raise TypeError("vector is missing")
        body: Dict[str, Any] = {"vector": _vector(vector), "tags": list(tags)}
        if timestamp is not None:
            body["timestamp"] = int(timestamp)
        meta = _metadata(metadata)
        if meta is not None:
            # Emitted last: the server's minimal JSON reader resolves keys by
            # first textual occurrence, so free-form text must not precede
            # structural keys.
            body["metadata"] = meta
        self._c()._request("PUT", self._path("docs", _quote(id)), body)

    def upsert_batch(self, documents: Iterable[Union[Document, Mapping[str, Any]]]) -> None:
        """Insert or replace many documents in one request (server 1.2.0 or
        newer). Takes documents, or mappings with ``id``, ``vector`` and optional
        ``tags``, ``timestamp`` and ``metadata``. Limited to 16 MiB and 10,000 documents
        with distinct ids."""
        docs = []
        for d in documents:
            if isinstance(d, Document):
                d = {**vars(d), "timestamp": d.timestamp or None}
            doc: Dict[str, Any] = {
                "id": d["id"],
                "vector": _vector(d["vector"]),
                "tags": list(d.get("tags", ())),
            }
            if d.get("timestamp") is not None:
                doc["timestamp"] = int(d["timestamp"])
            meta = _metadata(d.get("metadata"))
            if meta is not None:
                doc["metadata"] = meta
            docs.append(doc)
        self._c()._request("POST", self._path("docs"), {"docs": docs})

    def get(self, id: str, *, consistency: str = "ONE") -> Optional[Document]:
        """Fetch a document; ``None`` when it does not exist."""
        try:
            data = self._c()._request("GET", self._path("docs", _quote(id)))
        except NotFoundError as e:
            if "collection" in e.message:
                raise
            return None
        return Document(
            id=data["id"],
            vector=[float(x) for x in data.get("vector", [])],
            tags=list(data.get("tags", [])),
            timestamp=int(data.get("timestamp", 0)),
            metadata=data.get("metadata", ""),
        )

    def delete(
        self, id: str, *, timestamp: Optional[int] = None, consistency: str = "ONE"
    ) -> None:
        path = self._path("docs", _quote(id))
        if timestamp is not None:
            path += "?timestamp=%d" % int(timestamp)
        self._c()._request("DELETE", path)

    def query(self, vector: Sequence[float]) -> Query:
        """Starts a search: ``query(v).top_k(5).tags("sale").run()``."""
        return Query(self, tuple(_vector(vector)))

    def search(
        self,
        vector: Sequence[float],
        *,
        top_k: int = 10,
        ef_search: Optional[int] = None,
        tags: Iterable[str] = (),
        include_metadata: bool = False,
        consistency: str = "ONE",
    ) -> List[Hit]:
        """ANN search. ``tags`` restricts to documents carrying the tags.

        With ``include_metadata`` each hit costs one extra ``get`` round-trip
        (the server's search response carries only id + score)."""
        body: Dict[str, Any] = {"vector": _vector(vector), "top_k": int(top_k)}
        if ef_search is not None:
            body["ef_search"] = int(ef_search)
        tag_list = list(tags)
        if tag_list:
            body["tags"] = tag_list
        data = self._c()._request("POST", self._path("search"), body)
        hits = [
            Hit(id=h["id"], score=float(h["score"])) for h in data.get("hits", [])
        ]
        if include_metadata:
            enriched = []
            for h in hits:
                doc = self.get(h.id)
                enriched.append(
                    Hit(h.id, h.score, doc.metadata if doc is not None else None)
                )
            hits = enriched
        return hits

    # -- management ---------------------------------------------------------

    def info(self) -> Dict[str, Any]:
        """The configuration: ``dimension``, ``metric`` and every setting that
        :meth:`configure` and :meth:`CollectionBuilder` take. A limit of 0 means
        unlimited."""
        return self._c()._request("GET", self._path())

    def configure(
        self,
        *,
        hnsw_ef_search: Optional[int] = None,
        max_vectors: Optional[int] = None,
        memory_budget_bytes: Optional[int] = None,
        max_qps: Optional[int] = None,
        storage_quota_bytes: Optional[int] = None,
    ) -> Dict[str, Any]:
        """Changes settings of the running collection (server 1.6.0 or newer).
        What you leave out stays as it is; a limit of 0 means unlimited. Returns
        the new :meth:`info`."""
        settings = {
            "hnsw_ef_search": hnsw_ef_search,
            "max_vectors": max_vectors,
            "memory_budget_bytes": memory_budget_bytes,
            "max_qps": max_qps,
            "storage_quota_bytes": storage_quota_bytes,
        }
        body = {k: int(v) for k, v in settings.items() if v is not None}
        return self._c()._request("PATCH", self._path(), body)

    def stats(self) -> Dict[str, Any]:
        """Live numbers: ``vectors_estimate``, ``segment_count``, ..."""
        return self._c()._request("GET", self._path("stats"))

    def flush(self) -> Dict[str, Any]:
        """Seals recent writes and waits for their index."""
        return self._c()._request("POST", self._path("flush"))

    def compact(self) -> None:
        """Merges all segments and reclaims the space of deleted documents. Flush
        first to include recent ones. Raise the client's timeout for large
        collections; after a timeout the server still finishes the work."""
        self._c()._request("POST", self._path("compact"))

    def drop(self) -> None:
        """Deletes the collection and its data."""
        self._c()._request("DELETE", self._path())


class ClientBuilder:
    """``Client.builder().url("https://...").api_key("...").build()``"""

    def __init__(self) -> None:
        self._url = "http://127.0.0.1:8080"
        self._api_key: Optional[str] = None
        self._timeout = 5.0

    def url(self, url: str) -> "ClientBuilder":
        self._url = url
        return self

    def api_key(self, key: Optional[str]) -> "ClientBuilder":
        self._api_key = key
        return self

    def timeout(self, seconds: float) -> "ClientBuilder":
        self._timeout = seconds
        return self

    def build(self) -> "Client":
        return Client(
            base_url=self._url, api_key=self._api_key, timeout_ms=int(self._timeout * 1000)
        )


class CollectionBuilder:
    """``client.new_collection("products").dimension(384).create()``"""

    def __init__(self, client: "Client", name: str) -> None:
        self._client = client
        self._name = name
        self._dimension: Optional[int] = None
        self._metric = "cosine"
        self._options: Dict[str, Any] = {}

    def dimension(self, dimension: int) -> "CollectionBuilder":
        self._dimension = dimension
        return self

    def metric(self, metric: str) -> "CollectionBuilder":
        """``cosine`` (default), ``l2`` or ``dot``."""
        self._metric = metric
        return self

    def hnsw(
        self,
        *,
        m: Optional[int] = None,
        ef_construction: Optional[int] = None,
        ef_search: Optional[int] = None,
    ) -> "CollectionBuilder":
        """The search graph. ``m`` (links per node, default 16) and
        ``ef_construction`` (build effort, 128) are fixed once the collection
        exists; ``ef_search`` (64) is for searches that give none."""
        return self._set(
            hnsw_m=m, hnsw_ef_construction=ef_construction, hnsw_ef_search=ef_search
        )

    def limits(
        self,
        *,
        max_vectors: Optional[int] = None,
        memory_budget_bytes: Optional[int] = None,
        max_qps: Optional[int] = None,
        storage_quota_bytes: Optional[int] = None,
    ) -> "CollectionBuilder":
        """What the collection may use. Requests over a limit fail with status
        429. The default, 0, is unlimited."""
        return self._set(
            max_vectors=max_vectors,
            memory_budget_bytes=memory_budget_bytes,
            max_qps=max_qps,
            storage_quota_bytes=storage_quota_bytes,
        )

    def _set(self, **settings: Optional[int]) -> "CollectionBuilder":
        self._options.update({k: int(v) for k, v in settings.items() if v is not None})
        return self

    def option(self, name: str, value: Any) -> "CollectionBuilder":
        """Any other setting of the server, by its name in the HTTP API."""
        self._options[name] = value
        return self

    def create(self) -> Collection:
        """Creates the collection, or returns the existing one of that name."""
        if self._dimension is None:
            raise ValueError(f"collection {self._name!r} has no dimension")
        return self._client.create_collection(
            self._name, self._dimension, metric=self._metric, **self._options
        )


@dataclass
class Client:
    """Entry point for a single ``aster serve`` node.

    ``seeds`` is a list of ``host:port`` strings; the first entry is used and
    the rest are tried in order on connection failure. Alternatively pass
    ``base_url="http://host:port"``.
    """

    seeds: List[str] = field(default_factory=list)
    tls: bool = False
    timeout_ms: int = 5000
    base_url: Optional[str] = None
    api_key: Optional[str] = None

    def __post_init__(self) -> None:
        self._targets: List[tuple] = []
        if self.base_url:
            u = urllib.parse.urlparse(self.base_url)
            if not u.hostname:
                raise ValueError(f"bad base_url: {self.base_url!r}")
            tls = u.scheme == "https"
            self._targets.append((u.hostname, u.port or (443 if tls else 80), tls))
        for seed in self.seeds:
            host, _, port = seed.rpartition(":")
            if not host:
                host, port = seed, "8080"
            self._targets.append((host, int(port), self.tls))
        if not self._targets:
            raise ValueError("Client needs seeds=[...] or base_url=...")
        self._idle: Dict[tuple, collections.deque] = {
            t: collections.deque(maxlen=64) for t in self._targets
        }

    @staticmethod
    def builder() -> ClientBuilder:
        return ClientBuilder()

    def close(self) -> None:
        """Closes idle connections. The client can still be used afterwards."""
        for idle in self._idle.values():
            while idle:
                idle.pop().close()

    def __enter__(self) -> "Client":
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()

    # -- collections --------------------------------------------------------

    def collection(self, name: str) -> Collection:
        return Collection(name=name, _client=self)

    def new_collection(self, name: str) -> CollectionBuilder:
        return CollectionBuilder(self, name)

    def create_collection(
        self,
        name: str,
        dimension: int,
        *,
        metric: str = "cosine",
        exist_ok: bool = True,
        **options: Any,
    ) -> Collection:
        """Create a collection (idempotent by default).

        Extra ``options`` are passed through: ``hnsw_m``,
        ``hnsw_ef_construction``, ``hnsw_ef_search``, ``storage_mode``,
        ``max_vectors``, ``max_qps``, ... With ``exist_ok=False`` an existing
        collection raises :class:`AsterError`.
        """
        body: Dict[str, Any] = {"dimension": int(dimension), "metric": metric}
        body.update(options)
        data = self._request("PUT", f"/v1/collections/{_quote(name)}", body)
        if data.get("status") == "exists" and not exist_ok:
            raise AsterError(409, f"collection {name!r} already exists")
        return self.collection(name)

    def drop_collection(self, name: str) -> None:
        self._request("DELETE", f"/v1/collections/{_quote(name)}")

    def list_collections(self) -> List[Dict[str, Any]]:
        """The :meth:`Collection.info` of every collection."""
        return self._request("GET", "/v1/collections").get("collections", [])

    # -- server -------------------------------------------------------------

    def health(self) -> bool:
        """True when the server answers and is healthy; never raises."""
        try:
            return self._request("GET", "/health").get("ok", True) is not False
        except AsterError:
            return False

    def usage(self) -> Dict[str, Any]:
        """Totals of the server: ``collections``, ``vectors_estimate``, and the
        ``upserts``, ``deletes``, ``searches`` and ``gets`` since it started."""
        return self._request("GET", "/v1/usage")

    def flush_all(self) -> int:
        """Flushes every collection, for example before a shutdown or a backup.
        Returns how many."""
        return self._request("POST", "/v1/admin/drain").get("collections_flushed", 0)

    def metrics(self) -> str:
        """Raw Prometheus text exposition from ``/metrics``."""
        return self._request("GET", "/metrics", raw=True)

    # -- transport ----------------------------------------------------------

    def _request(
        self,
        method: str,
        path: str,
        body: Optional[Dict[str, Any]] = None,
        *,
        raw: bool = False,
    ) -> Any:
        payload: Optional[bytes] = None
        headers = {"Accept": "application/json"}
        if body is not None:
            payload = json.dumps(
                body, ensure_ascii=False, allow_nan=False, separators=(",", ":")
            ).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if self.api_key:
            headers["X-API-Key"] = self.api_key

        last_err: Optional[Exception] = None
        for target in self._targets:
            try:
                status, data = self._exchange(target, method, path, payload, headers)
            except (OSError, http.client.HTTPException) as e:
                last_err = e
                continue
            return self._decode(status, data, raw)
        raise AsterConnectionError(f"{type(last_err).__name__}: {last_err}")

    def _exchange(
        self, target: tuple, method: str, path: str, payload: Optional[bytes], headers: dict
    ) -> Tuple[int, bytes]:
        idle = self._idle[target]
        while True:
            try:
                conn, reused = idle.pop(), True
            except IndexError:
                host, port, tls = target
                cls = http.client.HTTPSConnection if tls else http.client.HTTPConnection
                conn, reused = cls(host, port, timeout=self.timeout_ms / 1000.0), False
            try:
                conn.request(method, path, body=payload, headers=headers)
                resp = conn.getresponse()
                data = resp.read()
            except BaseException as e:
                conn.close()
                # The server had closed an idle connection. Every request can
                # safely be sent twice.
                if reused and isinstance(e, (ConnectionError, http.client.BadStatusLine)):
                    continue
                raise
            if resp.will_close or len(idle) == idle.maxlen:
                conn.close()
            else:
                idle.append(conn)
            return resp.status, data

    @staticmethod
    def _decode(status: int, data: bytes, raw: bool) -> Any:
        text = data.decode("utf-8", errors="replace")
        if 200 <= status < 300:
            if raw:
                return text
            try:
                return json.loads(text) if text else {}
            except ValueError as e:
                raise AsterConnectionError(f"invalid JSON from server: {e}")
        try:
            message = json.loads(text).get("error", text)
        except (ValueError, AttributeError):
            message = text
        exc = NotFoundError if status == 404 else AsterError
        raise exc(status, str(message))
