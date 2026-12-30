"""Create a collection, write documents, and search them in three ways."""

import os

from aster import Client, Document

aster = Client.builder().url(os.environ.get("ASTER_URL", "http://127.0.0.1:8080")).build()

lamps = (
    aster.new_collection("lamps")
    .dimension(3)
    .metric("cosine")
    .column("title", "string", search=True, stemmer="english")
    .column("price", "float")
    .create()
)

lamps.upsert_batch(
    [
        Document.builder("1")
        .vector([0.9, 0.1, 0.0])
        .columns(title="Brass desk lamp", price=49.5)
        .build(),
        Document.builder("2")
        .vector([0.8, 0.3, 0.1])
        .columns(title="Black desk lamp", price=19.0)
        .build(),
        Document.builder("3")
        .vector([0.1, 0.9, 0.2])
        .columns(title="Oak floor lamp", price=120.0)
        .build(),
    ]
)

print("near a vector:")
for hit in lamps.query([1.0, 0.1, 0.0]).top_k(2).select("title"):
    print(f"  {hit.id}  {hit.score:.3f}  {hit.columns['title']}")

print("with these words:")
for hit in lamps.match("title", "floor lamps").top_k(1).select("title"):
    print(f"  {hit.id}  {hit.columns['title']}")

print("near a vector, below 30:")
for hit in lamps.query([1.0, 0.1, 0.0]).where(price={"lt": 30}).select("title", "price"):
    print(f"  {hit.id}  {hit.columns['title']}, {hit.columns['price']}")
