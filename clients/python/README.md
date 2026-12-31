# aster-client (Python)

Python client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies.

```bash
pip install aster-client
```

```python
from aster import Client, Document

aster = Client.builder().url("http://127.0.0.1:8080").build()
products = aster.new_collection("products").dimension(3).metric("cosine").create()

products.upsert(
    Document.builder("sku-1").vector([0.1, 0.2, 0.3]).tags("sale").metadata("Lamp").build()
)

for hit in products.query([0.1, 0.2, 0.3]).top_k(5).tags("sale"):
    print(hit.id, hit.score)
```

A query runs when you iterate over it, call `.run()`, or `await` it:

```python
hits = await products.query(vector).top_k(5)
```

Short forms do the same in one call: `products.upsert("sku-1", vector, tags=["sale"])`
and `products.search(vector, top_k=5)`. Vectors may be NumPy arrays.

## More ways to search

```python
products.like("sku-1").top_k(5)          # near a stored document
products.query(vector).offset(10)        # next page
products.query(vector).min_score(0.7)    # only good matches
```

## Several vectors per document

```python
shop = (
    aster.new_collection("shop")
    .vector("title", dimension=384)
    .vector("image", dimension=512, metric="l2", index="ivf", encoding="int8")
    .create()
)

shop.upsert(
    Document.builder("sku-1").vector("title", title).vector("image", image).build()
)

for hit in shop.query({"title": title, "image": image}).weights({"title": 2}):
    print(hit.id, hit.score, hit.scores)  # {'title': 0.93, 'image': -0.2}

shop.query({"title": title})              # only one of them
shop.like("sku-1").fields("image")
```

## Columns and full-text search

```python
shop = (
    aster.new_collection("shop")
    .dimension(384)
    .column("title", "string", search=True, stemmer="english", stopwords="english")
    .column("brand", "string")
    .column("price", "float")
    .column("terms", "sparse")
    .ttl(timedelta(days=30))  # vanish after that, unless a document says otherwise
    .create()
)

shop.upsert(
    Document.builder("sku-1").vector(vector)
    .columns(title="Brass desk lamp", brand="acme", price=49.5, terms={17: 0.8, 4211: 0.3})
    .ttl(3600)
    .build()
)

shop.match("title", "desk lamp")                          # words
shop.match("terms", {17: 1.2})                            # a sparse vector
shop.query(vector).match("title", "lamp", weight=2)       # both in one

offers = (
    shop.query(vector)
    .where(price={"lt": 60}, brand=["acme", "other"])
    .sort("price")
    .group_by("brand")                                    # the best of each
    .aggregate(offers="count", cheapest="min:price")
    .select("title", "price")
    .run()
)
for group in offers.groups:
    print(group.value, group.aggregates, group.hits[0].columns)
```

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```python
aster = Client.builder().url(url).name("shop-backend").build()
aster.queries()                     # [{'id': ..., 'client': 'shop-backend', 'running_ms': 812, ...}]
aster.stop_queries("shop-backend")
```

## Configure and manage

```python
products = (
    aster.new_collection("products")
    .dimension(384)
    .metric("cosine")      # l2, dot, l1, hamming, jaccard
    .index("hnsw")         # ivf, flat
    .encoding("float32")   # float16, int10, int8, binary
    .hnsw(m=32, ef_construction=200)
    .limits(max_vectors=1_000_000)
    .create()
)

products.configure(max_vectors=2_000_000, hnsw_ef_search=128)  # while it is in use
products.info()   # {'name': 'products', 'dimension': 384, 'hnsw_m': 32, ...}
products.stats()  # {'vectors_estimate': 0, 'segment_count': 0, ...}
products.flush()
products.compact()

aster.list_collections()
aster.usage()
aster.flush_all()
```

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`like`, `offset` and `min_score` need 1.7.0.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```python
products = client.new_collection("products").dimension(384).replication(3, read="one").virtual_nodes(16).create()
products.with_consistency("quorum").get("sku-1")  # for one request
client.cluster()                                  # the nodes and their state
client.metrics()                                  # Prometheus text
Client.builder().urls(["http://127.0.0.1:8080", "http://127.0.0.1:8081"]).build()
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizing_to` while the resize is in progress.

```python
info = products.configure(virtual_nodes=32)
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```python
products.configure(datacenters={"west": 1, "east": 1})
products.with_consistency("local_quorum").get("sku-1")
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```python
aster.remove_node("node-3")
```

## API key and errors

Pass a key with `.api_key("...")` on the builder. Failures are `AsterError`, with `NotFoundError` and `AsterConnectionError` as special cases.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh python
```

License: AGPL-3.0-or-later.
