"""Index a few notes and retrieve them, as a chain would."""

import os

from aster_store import AsterVectorStore
from fastembed import TextEmbedding
from langchain_core.documents import Document
from langchain_core.embeddings import Embeddings
from langchain_core.runnables import RunnableLambda

from aster import Client


class FastEmbed(Embeddings):
    def __init__(self, model: str = "BAAI/bge-small-en-v1.5"):
        self._model = TextEmbedding(model)

    def embed_documents(self, texts: list[str]) -> list[list[float]]:
        return [v.tolist() for v in self._model.embed(texts)]

    def embed_query(self, text: str) -> list[float]:
        return next(self._model.query_embed(text)).tolist()


client = Client.builder().url(os.environ.get("ASTER_URL", "http://127.0.0.1:8080")).build()
store = AsterVectorStore(client, "handbook", FastEmbed())

store.add_documents(
    [
        Document(
            id="leave",
            page_content="Employees have 25 days of paid leave a year.",
            metadata={"page": 4},
        ),
        Document(
            id="remote",
            page_content="Remote work is possible on three days a week.",
            metadata={"page": 7},
        ),
        Document(
            id="vpn",
            page_content="Use the VPN profile HB-22 outside the office.",
            metadata={"page": 9},
        ),
    ]
)

retriever = store.as_retriever(search_kwargs={"k": 1})
context = retriever | RunnableLambda(lambda docs: "\n".join(d.page_content for d in docs))
print(context.invoke("How much holiday do I get?"))

for doc, score in store.similarity_search_with_score("HB-22", k=2, words="HB-22"):
    print(f"{score:.3f}  p. {doc.metadata['page']}  {doc.page_content}")
