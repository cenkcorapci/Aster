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

## Configure and manage

```python
products = (
    aster.new_collection("products")
    .dimension(384)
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
Changing a collection needs server 1.6.0 or newer.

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
