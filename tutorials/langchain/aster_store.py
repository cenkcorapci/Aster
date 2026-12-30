"""Aster as a LangChain vector store."""

from __future__ import annotations

import uuid
from collections.abc import Iterable, Sequence
from typing import Any

from langchain_core.documents import Document
from langchain_core.embeddings import Embeddings
from langchain_core.vectorstores import VectorStore

from aster import Client
from aster import Document as Row


class AsterVectorStore(VectorStore):
    """Texts and metadata are columns, so a search returns them with the hits."""

    def __init__(self, client: Client, collection: str, embedding: Embeddings):
        self._embedding = embedding
        # Creating a collection that exists changes nothing.
        self._rows = (
            client.new_collection(collection)
            .dimension(len(embedding.embed_query("size")))
            .column("text", "json")
            .column("words", "text", search=True, stemmer="english")
            .column("metadata", "json")
            .create()
        )

    @property
    def embeddings(self) -> Embeddings:
        return self._embedding

    def add_texts(
        self,
        texts: Iterable[str],
        metadatas: list[dict] | None = None,
        *,
        ids: list[str] | None = None,
        **kwargs: Any,
    ) -> list[str]:
        texts = list(texts)
        metadatas = metadatas or [{}] * len(texts)
        # A given id may be None: only some documents have one.
        ids = [i or str(uuid.uuid4()) for i in ids or [None] * len(texts)]
        rows = zip(ids, texts, metadatas, self._embedding.embed_documents(texts), strict=True)
        self._rows.upsert_batch(
            [
                Row.builder(i).vector(v).columns(text=t, words=t[:2000], metadata=m).build()
                for i, t, m, v in rows
            ]
        )
        return ids

    def delete(self, ids: list[str] | None = None, **kwargs: Any) -> bool:
        for i in ids or []:
            self._rows.delete(i)
        return True

    def get_by_ids(self, ids: Sequence[str], /) -> list[Document]:
        rows = map(self._rows.get, ids)
        return [_document(row.id, row.columns) for row in rows if row]

    def similarity_search_with_score_by_vector(
        self, embedding: list[float], k: int = 4, *, words: str | None = None, **kwargs: Any
    ) -> list[tuple[Document, float]]:
        """With ``words``, documents that contain them rank higher."""
        query = self._rows.query(embedding)
        if words:
            query = query.match("words", words)
        hits = query.top_k(k).select("text", "metadata")
        return [(_document(h.id, h.columns), h.score) for h in hits]

    def similarity_search_with_score(
        self, query: str, k: int = 4, **kwargs: Any
    ) -> list[tuple[Document, float]]:
        return self.similarity_search_with_score_by_vector(
            self._embedding.embed_query(query), k, **kwargs
        )

    def similarity_search(self, query: str, k: int = 4, **kwargs: Any) -> list[Document]:
        return [d for d, _ in self.similarity_search_with_score(query, k, **kwargs)]

    def similarity_search_by_vector(
        self, embedding: list[float], k: int = 4, **kwargs: Any
    ) -> list[Document]:
        return [d for d, _ in self.similarity_search_with_score_by_vector(embedding, k, **kwargs)]

    def _select_relevance_score_fn(self):
        return lambda cosine: (cosine + 1) / 2

    @classmethod
    def from_texts(
        cls,
        texts: list[str],
        embedding: Embeddings,
        metadatas: list[dict] | None = None,
        *,
        client: Client,
        collection: str,
        ids: list[str] | None = None,
        **kwargs: Any,
    ) -> AsterVectorStore:
        store = cls(client, collection, embedding)
        store.add_texts(texts, metadatas, ids=ids)
        return store


def _document(row_id: str, columns: dict) -> Document:
    return Document(id=row_id, page_content=columns["text"], metadata=columns["metadata"])
