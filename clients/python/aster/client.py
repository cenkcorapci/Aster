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

    products.like("sku-1").run()  # what is near a stored document

Columns hold values to search, filter, sort and group by::

    shop = (
        client.new_collection("shop").dimension(3)
        .column("title", "string", search=True).column("price", "float").create()
    )
    shop.query([0.1, 0.2, 0.3]).match("title", "lamp").where(price={"lt": 20}).run()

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
import collections.abc
import http.client
import json
import math
import numbers
import urllib.parse
from dataclasses import dataclass, field, replace
from datetime import timedelta
from decimal import Decimal
from typing import (
    Any,
    Dict,
    Generator,
    Iterable,
    Iterator,
    List,
    Mapping,
    Optional,
    Sequence,
    Tuple,
    Union,
)

__all__ = [
    "AsterConnectionError",
    "AsterError",
    "Client",
    "ClientBuilder",
    "Collection",
    "CollectionBuilder",
    "Document",
    "DocumentBuilder",
    "Group",
    "Hit",
    "Hits",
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
    #: Searches over several named vectors: the score in each one the document has.
    scores: Dict[str, float] = field(default_factory=dict, hash=False)
    #: The columns that :meth:`Query.select` asked for.
    columns: Dict[str, Any] = field(default_factory=dict, hash=False)


@dataclass(frozen=True)
class Group:
    """Documents with the same value of the column in :meth:`Query.group_by`."""

    #: Of that column; ``None`` for documents without one, or without grouping.
    value: Any
    hits: List[Hit]
    #: How many of the candidates were in it, those not among the hits too.
    count: int
    #: What :meth:`Query.aggregate` asked for, of all of them.
    aggregates: Dict[str, Any] = field(default_factory=dict)


class Hits(List[Hit]):
    """The hits of a search, best first, and with :meth:`Query.group_by` or
    :meth:`Query.aggregate` their ``groups``."""

    groups: List[Group]

    def __init__(self, hits: Iterable[Hit] = (), groups: Iterable[Group] = ()) -> None:
        super().__init__(hits)
        self.groups = list(groups)


@dataclass(frozen=True)
class Document:
    """A stored vector, or several named ones in ``vectors``. ``timestamp`` is in
    microseconds and the newest write wins; 0 means now. ``columns`` are values by
    the name of the column. The document vanishes after ``ttl`` seconds; ``None``
    is what the collection says, 0 never. One from the server has ``expires_at``
    instead, in microseconds, if it expires."""

    id: str
    vector: Sequence[float] = ()
    tags: List[str] = field(default_factory=list)
    timestamp: int = 0
    metadata: str = ""
    vectors: Mapping[str, Sequence[float]] = field(default_factory=dict)
    columns: Mapping[str, Any] = field(default_factory=dict)
    ttl: Union[int, timedelta, None] = None
    expires_at: Optional[int] = None

    @staticmethod
    def builder(id: str) -> "DocumentBuilder":
        return DocumentBuilder(id)


class DocumentBuilder:
    """``Document.builder("sku-1").vector([...]).tags("sale").build()``, or for
    named vectors ``.vector("title", [...]).vector("image", [...])``"""

    def __init__(self, id: str) -> None:
        self._id = id
        self._vector: Optional[Sequence[float]] = None
        self._vectors: Dict[str, Sequence[float]] = {}
        self._tags: List[str] = []
        self._timestamp = 0
        self._metadata = ""
        self._columns: Dict[str, Any] = {}
        self._ttl: Union[int, timedelta, None] = None

    def vector(
        self, name: Union[str, Sequence[float]], values: Optional[Sequence[float]] = None
    ) -> "DocumentBuilder":
        """``vector(values)``, or ``vector(name, values)`` for a named one."""
        if isinstance(name, str):
            if values is None:
                raise TypeError(f"vector {name!r} has no values")
            self._vectors[name] = values
        elif values is not None:
            raise TypeError("the name of a vector must be a string")
        else:
            self._vector = name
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

    def column(self, name: str, value: Any) -> "DocumentBuilder":
        """``column("price", 9.99)``. Sparse columns take ``{index: weight}``, json
        columns anything that JSON can say, bignumbers a ``Decimal`` too."""
        self._columns[name] = value
        return self

    def columns(self, **values: Any) -> "DocumentBuilder":
        """``columns(price=9.99, title="Lamp")``"""
        self._columns.update(values)
        return self

    def ttl(self, ttl: Union[int, timedelta]) -> "DocumentBuilder":
        """The document vanishes after this many seconds; 0: never."""
        self._ttl = ttl
        return self

    def build(self) -> Document:
        if self._vector is not None and self._vectors:
            raise ValueError(f"document {self._id!r} needs a vector, or named vectors")
        if self._vector is None and not self._vectors and not self._columns:
            raise ValueError(f"document {self._id!r} needs a vector, or columns")
        return Document(
            self._id,
            [] if self._vector is None else _vector(self._vector),
            list(self._tags),
            self._timestamp,
            self._metadata,
            _vectors(self._vectors),
            dict(self._columns),
            self._ttl,
        )


@dataclass(frozen=True, eq=False)  # asyncio.gather() needs a hash
class Query:
    """A search, from :meth:`Collection.query` or :meth:`Collection.like`. Every step returns a new query,
    so one can be kept and refined. It is sent by :meth:`run`, by iterating over
    it, or by ``await``."""

    _collection: "Collection" = field(repr=False)
    vector: Tuple[float, ...] = ()
    limit: int = 10
    ef: Optional[int] = None
    filter_tags: Tuple[str, ...] = ()
    vectors: Mapping[str, Sequence[float]] = field(default_factory=dict)
    like_id: Optional[str] = None
    options: Mapping[str, Any] = field(default_factory=dict)
    matches: Tuple[Mapping[str, Any], ...] = ()
    refinement: Mapping[str, Any] = field(default_factory=dict)

    def match(
        self,
        column: str,
        what: Union[str, Mapping[int, float]],
        *,
        weight: float = 1.0,
        all: bool = False,
    ) -> "Query":
        """Also searches a column made with ``search=True`` for the words of a
        text, or a sparse one for ``{index: weight}``. Several searches in one are
        combined like those of several vectors. With ``all`` every word must be
        there."""
        return replace(self, matches=self.matches + (_match(column, what, weight, all),))

    def weight(self, weight: float) -> "Query":
        """How much the vector counts beside what is matched. Default 1."""
        return self._with(weight=float(weight))

    def select(self, *columns: str) -> "Query":
        """The columns that hits have; ``select("*")`` for all."""
        return self._with(columns=list(columns))

    def candidates(self, count: int) -> "Query":
        """How many of the best the steps below choose from, up to 10,000. Left
        out, the server looks further until there are enough."""
        return self._refine(candidates=int(count))

    def where(self, *any_of: Mapping[str, Any], **columns: Any) -> "Query":
        """Only documents with these values: ``where(brand="acme", price={"lt": 20})``.
        A list is any of its values, ``None`` a missing one. The operators are
        ``eq``, ``ne``, ``lt``, ``lte``, ``gt``, ``gte``, ``in``, ``not_in``, ``prefix`` and
        ``contains``. Conditions given as several mappings are alternatives:
        ``where({"brand": "acme"}, {"stock": {"gt": 0}})``. A second call replaces
        the first."""
        if any_of and columns:
            raise TypeError("give conditions by name or as mappings, not both")
        conditions = [_plain(c) for c in any_of] or [_plain(columns)]
        return self._refine(where=conditions[0] if len(conditions) == 1 else conditions)

    def sort(self, *keys: str) -> "Query":
        """By columns instead of the score: ``sort("price")``, ``sort("-price")`` for
        the highest first, ``sort("brand", "score")``."""
        return self._refine(sort=list(keys))

    def group_by(self, column: str, *, size: int = 1) -> "Query":
        """At most ``size`` documents with the same value, for example to show every
        product once. ``top_k`` counts the groups; see :attr:`Hits.groups`."""
        return self._refine(group_by=column, group_size=int(size))

    def aggregate(self, **how: str) -> "Query":
        """Numbers of each group, or of all: ``aggregate(offers="count",
        cheapest="min:price")``. There are ``count``, ``min``, ``max``, ``sum`` and
        ``avg``."""
        parsed: Dict[str, Any] = {}
        for name, text in how.items():
            function, _, column = text.partition(":")
            parsed[name] = {function: column} if column else function
        return self._refine(aggregate=parsed)

    def _refine(self, **options: Any) -> "Query":
        return replace(self, refinement={**self.refinement, **options})

    def top_k(self, count: int) -> "Query":
        """How many documents to return. Default 10."""
        return replace(self, limit=count)

    def ef_search(self, ef: int) -> "Query":
        """Higher finds more of the true neighbours and takes longer."""
        return replace(self, ef=ef)

    def tags(self, *tags: str) -> "Query":
        """Only documents that carry all of these tags."""
        return replace(self, filter_tags=self.filter_tags + tags)

    def fast_tags(self, on: bool = True) -> "Query":
        """With :meth:`tags`: may use the ``hnsw`` index where that is faster
        (server 1.10.0 or newer). That is when many documents carry the tags. Like
        a search without tags it may then miss one; the default is exact."""
        return self._with(fast_tags=bool(on))

    def offset(self, count: int) -> "Query":
        """Leaves out this many of the best, to get the next page."""
        return self._with(offset=int(count))

    def min_score(self, score: float) -> "Query":
        """Only documents that score at least this much."""
        return self._with(min_score=float(score))

    def probes(self, count: int) -> "Query":
        """Same as :meth:`ef_search` for ``ivf`` indexes: how many lists to read."""
        return self._with(probes=int(count))

    def weights(self, weights: Mapping[str, float]) -> "Query":
        """How much each named vector counts. Default 1."""
        return self._with(weights={k: float(v) for k, v in weights.items()})

    def fusion(self, method: str) -> "Query":
        """How the scores of several named vectors become one: ``rank`` (default,
        by the position in each) or ``score`` (by the mean of the scores)."""
        return self._with(fusion=method)

    def fields(self, *names: str) -> "Query":
        """With :meth:`Collection.like`: the named vectors to compare. Default all
        that the document has."""
        return self._with(fields=list(names))

    def _with(self, **options: Any) -> "Query":
        return replace(self, options={**self.options, **options})

    def run(self) -> Hits:
        """The nearest documents, best first."""
        body: Dict[str, Any]
        if self.like_id is not None:
            body = {"like": self.like_id}
        elif self.vectors:
            body = {"vectors": self.vectors}
        elif self.vector or not self.matches:
            body = {"vector": self.vector}
        else:
            body = {}
        if self.matches:
            body["match"] = list(self.matches)
        body["top_k"] = int(self.limit)
        if self.ef is not None:
            body["ef_search"] = int(self.ef)
        if self.filter_tags:
            body["tags"] = list(self.filter_tags)
        if self.refinement:
            body["refine"] = dict(self.refinement)
        return self._collection._search({**body, **self.options})

    def __iter__(self) -> Iterator["Hit"]:
        return iter(self.run())

    def __await__(self) -> Generator[Any, None, Hits]:
        return asyncio.to_thread(self.run).__await__()


def _vector(values: Sequence[float]) -> List[float]:
    out = [float(v) for v in values]  # accepts numpy arrays / iterables
    if any(math.isnan(v) or math.isinf(v) for v in out):
        raise ValueError("vector contains NaN or Inf")
    return out


def _vectors(vectors: Mapping[str, Sequence[float]]) -> Dict[str, List[float]]:
    return {name: _vector(values) for name, values in vectors.items()}


def _seconds(ttl: Union[int, float, timedelta]) -> int:
    # Rounds up: 0 would mean forever.
    return math.ceil(ttl.total_seconds() if isinstance(ttl, timedelta) else ttl)


def _sparse(value: Mapping[Any, float]) -> Dict[str, List[Any]]:
    pairs = sorted((int(i), float(w)) for i, w in value.items())
    return {"indices": [i for i, _ in pairs], "values": [w for _, w in pairs]}


def _plain(value: Any) -> Any:
    """What JSON has no word for, as the server reads it."""
    if isinstance(value, Decimal):
        return format(value, "f")
    if isinstance(value, collections.abc.Mapping):
        return {k: _plain(v) for k, v in value.items()}
    if isinstance(value, (list, tuple, set, frozenset)):
        return [_plain(v) for v in value]
    if not isinstance(value, (str, int, float, bool, type(None))) and hasattr(value, "item"):
        return value.item()  # a number of NumPy
    return value


def _column(value: Any) -> Any:
    if isinstance(value, collections.abc.Mapping) and value:
        if all(isinstance(i, numbers.Integral) for i in value):
            return _sparse(value)
    return _plain(value)


def _columns(values: Mapping[str, Any]) -> Dict[str, Any]:
    """Sparse values as they were given. (Json ones that look the same are not
    told apart: both keys, and lists of the same length.)"""
    out = dict(values)
    for name, value in out.items():
        if (
            isinstance(value, dict)
            and value.keys() == {"indices", "values"}
            and isinstance(value["indices"], list)
            and isinstance(value["values"], list)
            and len(value["indices"]) == len(value["values"])
        ):
            out[name] = dict(zip(value["indices"], value["values"]))
    return out


def _match(
    column: str, what: Union[str, Mapping[int, float]], weight: float, all: bool
) -> Dict[str, Any]:
    out: Dict[str, Any] = {"column": column}
    out.update({"text": what} if isinstance(what, str) else {"sparse": _sparse(what)})
    if weight != 1.0:
        out["weight"] = float(weight)
    if all:
        out["all"] = True
    return out


def _document_body(
    vector: Optional[Sequence[float]],
    vectors: Mapping[str, Sequence[float]],
    tags: Iterable[str],
    metadata: Union[str, bytes, None],
    timestamp: Optional[int],
    columns: Optional[Mapping[str, Any]] = None,
    ttl: Union[int, timedelta, None] = None,
) -> Dict[str, Any]:
    body: Dict[str, Any] = {}
    if vectors:
        body["vectors"] = _vectors(vectors)
    elif not columns or (vector is not None and len(vector) > 0):
        body["vector"] = _vector(() if vector is None else vector)
    body["tags"] = list(tags)
    if columns:
        body["columns"] = {name: _column(value) for name, value in columns.items()}
    if ttl is not None:
        body["ttl_seconds"] = _seconds(ttl)
    if timestamp is not None:
        body["timestamp"] = int(timestamp)
    text = _metadata(metadata)
    if text is not None:
        # Last, for servers before 1.7.0: their JSON reader takes the first
        # occurrence of a key, wherever it is.
        body["metadata"] = text
    return body


def _metadata(value: Union[str, bytes, None]) -> Optional[str]:
    if value is None:
        return None
    if isinstance(value, (bytes, bytearray, memoryview)):
        return bytes(value).decode("utf-8")
    return value


def _levels(write: Optional[str], read: Optional[str]) -> Dict[str, str]:
    given = {"write_consistency": write, "read_consistency": read}
    return {k: v.lower() for k, v in given.items() if v is not None}


def _quote(segment: str) -> str:
    return urllib.parse.quote(segment, safe="")


@dataclass
class Collection:
    """Handle to a single collection; cheap to create, safe to cache."""

    name: str
    _client: Optional["Client"] = field(default=None, repr=False, compare=False)
    #: For every request of this handle, see :meth:`with_consistency`.
    consistency: Optional[str] = None

    def _c(self) -> "Client":
        if self._client is None:
            raise RuntimeError("Collection is not bound to a Client")
        return self._client

    def _path(self, *tail: str) -> str:
        return "/".join(["/v1/collections", _quote(self.name), *tail]).replace("//", "/")

    def with_consistency(self, level: Optional[str]) -> "Collection":
        """The same collection, whose reads, writes and searches wait for ``one``
        replica, a ``quorum`` or ``all`` (server 1.8.0 or newer):
        ``products.with_consistency("all").get("sku-1")``. ``None``, the default, is
        what the collection is set to. A single server takes it without effect."""
        return replace(self, consistency=level)

    def _at(self, path: str, level: Optional[str] = None) -> str:
        level = level or self.consistency
        if level is None:
            return path
        return f"{path}{'&' if '?' in path else '?'}consistency={_quote(level.lower())}"

    def upsert(
        self,
        id: Union[str, Document],
        vector: Union[Sequence[float], Mapping[str, Sequence[float]], None] = None,
        *,
        tags: Iterable[str] = (),
        metadata: Union[str, bytes, None] = None,
        timestamp: Optional[int] = None,
        consistency: Optional[str] = None,
        columns: Optional[Mapping[str, Any]] = None,
        ttl: Union[int, timedelta, None] = None,
    ) -> None:
        """Insert or replace a document: ``upsert(document)``, or
        ``upsert("sku-1", vector, tags=[...])``. Named vectors are a mapping:
        ``upsert("sku-1", {"title": [...], "image": [...]})``. ``columns`` and ``ttl``
        are those of :class:`Document`, ``consistency`` is that of
        :meth:`with_consistency`, for this call."""
        if isinstance(id, Document):
            if vector is not None:
                raise TypeError("pass a Document or an id and a vector, not both")
            doc = id
            id, vector, tags = doc.id, doc.vectors or doc.vector, doc.tags
            metadata, timestamp = doc.metadata, doc.timestamp or None
            columns, ttl = doc.columns, doc.ttl
        elif vector is None and not columns:
            raise TypeError("vector is missing")
        named = isinstance(vector, collections.abc.Mapping)
        body = _document_body(
            None if named else vector,
            vector if named else {},
            tags,
            metadata,
            timestamp,
            columns,
            ttl,
        )
        self._c()._request("PUT", self._at(self._path("docs", _quote(id)), consistency), body)

    def upsert_batch(self, documents: Iterable[Union[Document, Mapping[str, Any]]]) -> None:
        """Insert or replace many documents in one request (server 1.2.0 or
        newer). Takes documents, or mappings with ``id``, ``vector`` (or
        ``vectors``) and optional ``tags``, ``timestamp``, ``metadata``, ``columns`` and
        ``ttl``. Limited to 16 MiB and 10,000 documents
        with distinct ids."""
        docs = []
        for d in documents:
            if isinstance(d, Document):
                d = {**vars(d), "timestamp": d.timestamp or None}
            vectors = d.get("vectors") or {}
            docs.append(
                {
                    "id": d["id"],
                    **_document_body(
                        None if vectors else d.get("vector") if d.get("columns") else d["vector"],
                        vectors,
                        d.get("tags", ()),
                        d.get("metadata"),
                        d.get("timestamp"),
                        d.get("columns"),
                        d.get("ttl"),
                    ),
                }
            )
        self._c()._request("POST", self._at(self._path("docs")), {"docs": docs})

    def get(self, id: str, *, consistency: Optional[str] = None) -> Optional[Document]:
        """Fetch a document; ``None`` when it does not exist."""
        try:
            data = self._c()._request("GET", self._at(self._path("docs", _quote(id)), consistency))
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
            vectors=_vectors(data.get("vectors", {})),
            columns=_columns(data.get("columns", {})),
            expires_at=data.get("expires_at"),
        )

    def delete(
        self, id: str, *, timestamp: Optional[int] = None, consistency: Optional[str] = None
    ) -> None:
        path = self._path("docs", _quote(id))
        if timestamp is not None:
            path += "?timestamp=%d" % int(timestamp)
        self._c()._request("DELETE", self._at(path, consistency))

    def query(self, vector: Union[Sequence[float], Mapping[str, Sequence[float]]]) -> Query:
        """Starts a search: ``query(v).top_k(5).tags("sale").run()``. In a
        collection with named vectors, name those to search:
        ``query({"title": t, "image": i})`` finds what is near in both."""
        if isinstance(vector, collections.abc.Mapping):
            if not vector:
                raise ValueError("no vector to search for")
            return Query(self, vectors=_vectors(vector))
        return Query(self, tuple(_vector(vector)))

    def like(self, id: str) -> Query:
        """Starts a search for documents near a stored one, which is not among the
        hits (server 1.7.0 or newer). Raises :class:`NotFoundError` if there is no
        such document."""
        return Query(self, like_id=id)

    def match(
        self,
        column: str,
        what: Union[str, Mapping[int, float]],
        *,
        weight: float = 1.0,
        all: bool = False,
    ) -> Query:
        """Starts a search in a column instead of a vector (server 1.9.0 or newer):
        ``match("title", "desk lamp")``, or ``match("terms", {17: 0.8, 4211: 0.3})``
        for a sparse one. ``query(v).match(...)`` searches both."""
        return Query(self).match(column, what, weight=weight, all=all)

    def search(
        self,
        vector: Sequence[float],
        *,
        top_k: int = 10,
        ef_search: Optional[int] = None,
        tags: Iterable[str] = (),
        include_metadata: bool = False,
        consistency: Optional[str] = None,
        fast_tags: bool = False,
    ) -> List[Hit]:
        """ANN search. ``tags`` restricts to documents carrying the tags, see also
        :meth:`Query.fast_tags`.

        With ``include_metadata`` each hit costs one extra ``get`` round-trip
        (the server's search response carries only id + score)."""
        body: Dict[str, Any] = {"vector": _vector(vector), "top_k": int(top_k)}
        if ef_search is not None:
            body["ef_search"] = int(ef_search)
        tag_list = list(tags)
        if tag_list:
            body["tags"] = tag_list
        if fast_tags:
            body["fast_tags"] = True
        hits = self._search(body, consistency)
        if include_metadata:
            enriched = []
            for h in hits:
                doc = self.get(h.id, consistency=consistency)
                enriched.append(Hit(h.id, h.score, doc.metadata if doc is not None else None))
            hits = enriched
        return hits

    def _search(self, body: Dict[str, Any], consistency: Optional[str] = None) -> Hits:
        data = self._c()._request("POST", self._at(self._path("search"), consistency), body)
        hits = [
            Hit(
                id=h["id"],
                score=float(h["score"]),
                scores=h.get("scores", {}),
                columns=_columns(h.get("columns", {})),
            )
            for h in data.get("hits", [])
        ]
        groups = []
        at = 0
        for g in data.get("groups", []):
            groups.append(
                Group(
                    g.get("value"), hits[at : at + g["hits"]], g["count"], g.get("aggregates", {})
                )
            )
            at += g["hits"]
        return Hits(hits, groups)

    # -- management ---------------------------------------------------------

    def info(self) -> Dict[str, Any]:
        """The configuration: ``dimension``, ``metric`` and every setting that
        :meth:`configure` and :meth:`CollectionBuilder` take; with named vectors,
        ``vectors`` has the settings of each. A limit of 0 means unlimited."""
        return self._c()._request("GET", self._path())

    def configure(
        self,
        *,
        hnsw_ef_search: Optional[int] = None,
        ivf_probes: Optional[int] = None,
        max_vectors: Optional[int] = None,
        memory_budget_bytes: Optional[int] = None,
        max_qps: Optional[int] = None,
        storage_quota_bytes: Optional[int] = None,
        ttl: Union[int, timedelta, None] = None,
        virtual_nodes: Optional[int] = None,
        replication_factor: Optional[int] = None,
        datacenters: Optional[Mapping[str, int]] = None,
        write_consistency: Optional[str] = None,
        read_consistency: Optional[str] = None,
    ) -> Dict[str, Any]:
        """Changes settings of the running collection (server 1.6.0 or newer).
        What you leave out stays as it is; a limit of 0 means unlimited. ``ttl`` is
        for documents written from now on. Set ``virtual_nodes`` to start a resize.
        The returned info includes ``resizing_to`` while a resize is in progress.
        In a cluster, ``datacenters`` gives the copy count per data center and
        ``write_consistency`` and ``read_consistency`` set request defaults.
        Pass an empty map to clear that policy and set ``replication_factor``
        to choose the total number of copies. Returns the new
        :meth:`info`."""
        settings = {
            "hnsw_ef_search": hnsw_ef_search,
            "ivf_probes": ivf_probes,
            "max_vectors": max_vectors,
            "memory_budget_bytes": memory_budget_bytes,
            "max_qps": max_qps,
            "storage_quota_bytes": storage_quota_bytes,
            "ttl_seconds": None if ttl is None else _seconds(ttl),
            "virtual_nodes": virtual_nodes,
            "replication_factor": replication_factor,
        }
        body: Dict[str, Any] = {k: int(v) for k, v in settings.items() if v is not None}
        if datacenters is not None:
            body["datacenters"] = dict(datacenters)
        body.update(_levels(write_consistency, read_consistency))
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
        self._urls: List[str] = []
        self._api_key: Optional[str] = None
        self._timeout = 5.0
        self._name: Optional[str] = None

    def url(self, url: str) -> "ClientBuilder":
        self._url = url
        self._urls = []
        return self

    def urls(self, urls: Sequence[str]) -> "ClientBuilder":
        """Several addresses of a cluster. The first is used, and the rest are
        tried in order if a connection fails."""
        self._urls = list(urls)
        return self

    def api_key(self, key: Optional[str]) -> "ClientBuilder":
        self._api_key = key
        return self

    def timeout(self, seconds: float) -> "ClientBuilder":
        self._timeout = seconds
        return self

    def name(self, name: str) -> "ClientBuilder":
        """Who is asking, such as the name of your service: see
        :meth:`Client.queries`."""
        self._name = name
        return self

    def build(self) -> "Client":
        if self._urls:
            return Client(
                base_urls=self._urls,
                api_key=self._api_key,
                timeout_ms=int(self._timeout * 1000),
                name=self._name,
            )
        return Client(
            base_url=self._url,
            api_key=self._api_key,
            timeout_ms=int(self._timeout * 1000),
            name=self._name,
        )


class CollectionBuilder:
    """``client.new_collection("products").dimension(384).create()``, or with
    named vectors::

        client.new_collection("shop")
            .vector("title", dimension=384)
            .vector("image", dimension=512, metric="l2", index="ivf")
            .create()
    """

    def __init__(self, client: "Client", name: str) -> None:
        self._client = client
        self._name = name
        self._dimension: Optional[int] = None
        self._metric: Optional[str] = None
        self._vectors: Dict[str, Dict[str, Any]] = {}
        self._columns: Dict[str, Any] = {}
        self._options: Dict[str, Any] = {}

    def dimension(self, dimension: int) -> "CollectionBuilder":
        self._dimension = dimension
        return self

    def metric(self, metric: str) -> "CollectionBuilder":
        """``cosine`` (default), ``l2``, ``dot`` or ``l1``, or for vectors of only
        0 and 1 ``hamming`` or ``jaccard``."""
        self._metric = metric
        return self

    def index(self, kind: str) -> "CollectionBuilder":
        """``hnsw`` (default, fastest), ``ivf`` (least memory, quick to build) or
        ``flat`` (exact, reads every vector)."""
        return self.option("index", kind)

    def encoding(self, encoding: str) -> "CollectionBuilder":
        """How vectors are stored: ``float32`` (default, exact), ``float16``,
        ``int10`` (server 1.10.0 or newer), ``int8`` or ``binary``, each smaller
        and less precise."""
        return self.option("encoding", encoding)

    def vector(
        self,
        name: str,
        *,
        dimension: int,
        metric: Optional[str] = None,
        index: Optional[str] = None,
        encoding: Optional[str] = None,
        **settings: Any,
    ) -> "CollectionBuilder":
        """Adds a named vector that documents can have, with its own metric, index
        and encoding. ``hnsw_*`` and ``ivf_*`` settings are taken too; the
        defaults are those of the collection."""
        given = {"metric": metric, "index": index, "encoding": encoding, **settings}
        self._vectors[name] = {
            "dimension": int(dimension),
            **{k: v for k, v in given.items() if v is not None},
        }
        return self

    def column(
        self, name: str, type: str, *, search: bool = False, **text: Any
    ) -> "CollectionBuilder":
        """Adds a column that documents can have a value in (server 1.9.0 or
        newer): ``int``, ``float``, ``bignumber``, ``string`` (up to 256 characters),
        ``text`` (2,000), ``json`` or ``sparse``. With ``search`` the words of a string or
        text are indexed for :meth:`Collection.match`. How they are found can be
        set: ``tokenizer`` (``word``, ``whitespace``, ``prefix``), ``stemmer`` (``english``),
        ``stopwords`` (``"english"`` or a list), ``lowercase``, ``fold_accents``,
        ``turkish``, ``min_length``, ``max_length``, ``min_prefix``, ``max_prefix``, ``k1`` and
        ``b``."""
        self._columns[name] = {"type": type, "search": True, **text} if search or text else type
        return self

    def ttl(self, ttl: Union[int, timedelta]) -> "CollectionBuilder":
        """Documents vanish after this many seconds, unless they say otherwise."""
        return self._set(ttl_seconds=_seconds(ttl))

    def virtual_nodes(self, count: int) -> "CollectionBuilder":
        """Splits the collection into so many parts, 1 to 64, that each find their
        own nodes in a cluster. Default 1. Fixed once the collection exists."""
        return self._set(virtual_nodes=count)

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
        return self._set(hnsw_m=m, hnsw_ef_construction=ef_construction, hnsw_ef_search=ef_search)

    def ivf(
        self, *, lists: Optional[int] = None, probes: Optional[int] = None
    ) -> "CollectionBuilder":
        """The ``ivf`` index. ``lists`` is how many groups the vectors of a segment
        are in (default the square root of their number), ``probes`` how many of
        them a search reads that does not say (default a tenth, at least 8)."""
        return self._set(ivf_lists=lists, ivf_probes=probes)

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

    def datacenters(self, copies: Mapping[str, int]) -> "CollectionBuilder":
        """Set the number of copies in each data center."""
        return self.option("datacenters", dict(copies))

    def replication(
        self,
        factor: Optional[int] = None,
        *,
        write: Optional[str] = None,
        read: Optional[str] = None,
    ) -> "CollectionBuilder":
        """In a cluster (server 1.8.0 or newer): how many nodes have a copy, and how
        many of them a write and a read wait for: ``one``, ``quorum`` or ``all``.
        The defaults are those of the server, normally 3 copies and ``quorum``.
        Fixed once the collection exists."""
        self._options.update(_levels(write, read))
        return self._set(replication_factor=factor)

    def _set(self, **settings: Optional[int]) -> "CollectionBuilder":
        self._options.update({k: int(v) for k, v in settings.items() if v is not None})
        return self

    def option(self, name: str, value: Any) -> "CollectionBuilder":
        """Any other setting of the server, by its name in the HTTP API."""
        self._options[name] = value
        return self

    def create(self) -> Collection:
        """Creates the collection, or returns the existing one of that name."""
        if self._dimension is not None and self._vectors:
            raise ValueError(f"collection {self._name!r} needs a dimension, or named vectors")
        if self._dimension is None and not self._vectors and not self._columns:
            raise ValueError(f"collection {self._name!r} needs a dimension, or columns")
        if self._columns:
            self._options["columns"] = self._columns
        if self._vectors:
            if self._metric is not None:
                raise ValueError("each named vector has its own metric")
            return self._client.create_collection(
                self._name, vectors=self._vectors, **self._options
            )
        if self._dimension is None:
            return self._client.create_collection(self._name, **self._options)
        return self._client.create_collection(
            self._name, self._dimension, metric=self._metric or "cosine", **self._options
        )


@dataclass
class Client:
    """Entry point for a server, or for a cluster, any node of which can be asked.

    ``seeds`` is a list of ``host:port`` strings; the first entry is used and
    the rest are tried in order on connection failure. Alternatively pass
    ``base_url="http://host:port"``.
    """

    seeds: List[str] = field(default_factory=list)
    tls: bool = False
    timeout_ms: int = 5000
    base_url: Optional[str] = None
    #: Several ``http://host:port`` addresses, tried in order on connection failure.
    base_urls: List[str] = field(default_factory=list)
    api_key: Optional[str] = None
    #: Who is asking, see :meth:`queries`.
    name: Optional[str] = None

    def __post_init__(self) -> None:
        self._targets: List[tuple] = []
        for base in ([self.base_url] if self.base_url else []) + list(self.base_urls):
            u = urllib.parse.urlparse(base)
            if not u.hostname:
                raise ValueError(f"bad base_url: {base!r}")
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
        dimension: Optional[int] = None,
        *,
        metric: str = "cosine",
        vectors: Optional[Mapping[str, Mapping[str, Any]]] = None,
        exist_ok: bool = True,
        **options: Any,
    ) -> Collection:
        """Create a collection (idempotent by default).

        Extra ``options`` are passed through: ``hnsw_m``,
        ``hnsw_ef_construction``, ``hnsw_ef_search``, ``storage_mode``,
        ``max_vectors``, ``max_qps``, ... Instead of ``dimension``, ``vectors``
        gives documents named vectors: ``{"title": {"dimension": 384}, ...}``.
        With ``columns`` neither is needed. With ``exist_ok=False`` an existing
        collection raises :class:`AsterError`.
        """
        body: Dict[str, Any] = {}
        if dimension is not None and vectors is None:
            body = {"dimension": int(dimension), "metric": metric}
        elif dimension is None and vectors is not None:
            body = {"vectors": vectors}
        elif dimension is not None or not options.get("columns"):
            raise ValueError("give either dimension or vectors")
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

    def cluster(self) -> Dict[str, Any]:
        """The cluster as the answering node sees it (server 1.8.0 or newer):
        ``enabled``, and if so ``node_id`` and ``nodes``, each with ``id``,
        ``address``, ``datacenter``, ``rack``, ``state``, ``voter``, ``up``, ``ready``
        and, if something is wrong, ``error``. Clusters also report the voter set's
        ``epoch`` and whether it is ``settled``."""
        return self._request("GET", "/v1/cluster")

    def remove_node(self, id: str, *, force: bool = False) -> None:
        """Start removing a node. Force skips draining the node first."""
        path = "/v1/cluster/nodes/" + _quote(id)
        self._request("DELETE", path + ("?force=true" if force else ""))

    def queries(self, name: Optional[str] = None) -> List[Dict[str, Any]]:
        """The searches that are running, longest first (server 1.9.0 or newer):
        ``id``, ``client``, ``collection``, ``operation`` and ``running_ms``. With ``name``
        only those of clients with that :meth:`ClientBuilder.name`."""
        path = "/v1/queries" + ("" if name is None else "?client=" + _quote(name))
        return self._request("GET", path)["queries"]

    def stop_query(self, id: str) -> None:
        """Stops one of :meth:`queries`; whoever waits for it gets an
        :class:`AsterError` with status 499."""
        self._request("DELETE", "/v1/queries/" + _quote(id))

    def stop_queries(self, name: str) -> int:
        """Stops all searches of the clients with that name. Returns how many."""
        return self._request("DELETE", "/v1/queries?client=" + _quote(name))["stopped"]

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
        if self.name:
            headers["X-Aster-Client"] = self.name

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
