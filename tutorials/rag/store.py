"""The collection of passages, and how to search it."""

import os

from fastembed import TextEmbedding

from aster import Client

embedder = TextEmbedding("BAAI/bge-small-en-v1.5")
aster = Client.builder().url(os.environ.get("ASTER_URL", "http://127.0.0.1:8080")).build()


def create_passages():
    return (
        aster.new_collection("passages")
        .dimension(384)
        .column("source", "string")
        .column("title", "string")
        .column("text", "text", search=True, stemmer="english", stopwords="english")
        .create()
    )


def find(question, count=6):
    """The best passages by meaning and by words, at most two of a file."""
    vector = next(embedder.query_embed(question))
    return (
        aster.collection("passages")
        .query(vector)
        .match("text", question)
        .group_by("source", size=2)
        .top_k(count // 2)
        .select("source", "title", "text")
        .run()
    )
