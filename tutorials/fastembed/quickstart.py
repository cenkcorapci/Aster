"""Dense, sparse and hybrid search with embeddings from FastEmbed, all on the CPU."""

import os

from fastembed import SparseTextEmbedding, TextEmbedding

from aster import Client, Document

DOCS = [
    "The write-ahead log makes a write recoverable after a crash.",
    "HNSW finds approximate nearest neighbours by walking a layered graph.",
    "Error E-4012 means that the disk is full. Free some space and restart.",
    "Error E-4013 means that the clock of a node is wrong. Check NTP.",
    "Compaction merges immutable segments and drops deleted rows.",
    "Memory-mapped files let the operating system decide what stays in RAM.",
    "A quorum of two out of three replicas survives the loss of one node.",
    "Quantization stores each dimension in one byte instead of four.",
]

dense = TextEmbedding("BAAI/bge-small-en-v1.5")
sparse = SparseTextEmbedding("prithivida/Splade_PP_en_v1")

aster = Client.builder().url(os.environ.get("ASTER_URL", "http://127.0.0.1:8080")).build()
notes = (
    aster.new_collection("notes")
    .dimension(384)
    .column("text", "text")
    .column("terms", "sparse")
    .create()
)


def terms(embedding):
    """FastEmbed's sparse vector as the dict that Aster takes."""
    return dict(zip(embedding.indices.tolist(), embedding.values.tolist()))


notes.upsert_batch(
    [
        Document.builder(str(i)).vector(vector).columns(text=text, terms=terms(weights)).build()
        for i, (text, vector, weights) in enumerate(
            zip(DOCS, dense.embed(DOCS), sparse.embed(DOCS))
        )
    ]
)


def show(title, query):
    print(title)
    for hit in query.top_k(3).select("text"):
        print(f"  {hit.score:7.3f}  {hit.columns['text']}")


for question in ["how do I survive losing a server?", "E-4013"]:
    vector = next(dense.query_embed(question))
    weights = terms(next(sparse.query_embed(question)))
    print(f"\n## {question}")
    show("dense", notes.query(vector))
    show("sparse", notes.match("terms", weights))
    show("hybrid", notes.query(vector).match("terms", weights))
