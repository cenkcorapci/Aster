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
