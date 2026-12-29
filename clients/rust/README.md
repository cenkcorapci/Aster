# aster-client (Rust)

Rust client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies, unless you turn on HTTPS.

```toml
[dependencies]
aster-client = "1.8"
```

```rust
use aster_client::{Client, Document, Metric};

let aster = Client::new("http://127.0.0.1:8080")?;
let products = aster.create_collection("products", 3).metric(Metric::Cosine).send()?;

products.upsert(&Document::new("sku-1", [0.1, 0.2, 0.3]).tag("sale").metadata("Lamp")).send()?;

for hit in products.search([0.1, 0.2, 0.3]).top_k(5).tag("sale").send()? {
    println!("{} {}", hit.id, hit.score);
}
```

`.send()` blocks. In async code, `.await` the same request; it works on Tokio,
smol or any other runtime:

```rust
let hits = products.search(vector).top_k(5).await?;
```

Awaited requests run on a small pool of background threads. The crate has no
dependencies. Rust's standard library has no TLS, so `https://` URLs need a
feature, which does bring in rustls:

```toml
aster-client = { version = "1.8", features = ["tls"] }
```

## More ways to search

```rust
products.like("sku-1").top_k(5).send()?; // near a stored document
products.search(vector.clone()).offset(10).send()?; // next page
products.search(vector).min_score(0.7).send()?; // only good matches
```

## Several vectors per document

```rust
use aster_client::{Encoding, Index, VectorConfig};

let pictures = VectorConfig::new(512).metric(Metric::L2).index(Index::Ivf).encoding(Encoding::Int8);
let shop = aster
    .create_collection_with_vectors("shop")
    .vector("title", VectorConfig::new(384))
    .vector("image", pictures)
    .send()?;

let lamp = Document::with_vectors("sku-1").vector("title", title.clone());
shop.upsert(&lamp.vector("image", image.clone())).send()?;

let near = shop.search_in("title", title.clone()).vector("image", image);
for hit in near.weight("title", 2.0).send()? {
    println!("{} {} {:?}", hit.id, hit.score, hit.scores); // {"image": -0.2, "title": 0.93}
}

shop.search_in("title", title).send()?; // only one of them
shop.like("sku-1").field("image").send()?;
```

## Configure and manage

```rust
use aster_client::{Encoding, Index, Settings};

let settings = Settings::new().hnsw_m(32).hnsw_ef_construction(200).max_vectors(1_000_000);
let products = aster
    .create_collection("products", 384)
    .metric(Metric::Cosine) // L2, Dot, L1, Hamming, Jaccard
    .index(Index::Hnsw) // Ivf, Flat
    .encoding(Encoding::Float32) // Float16, Int8, Binary
    .settings(settings)
    .send()?;

let changes = Settings::new().max_vectors(2_000_000).hnsw_ef_search(128);
products.configure(changes).send()?; // while it is in use
let info = products.info().send()?;
let stats = products.stats().send()?;
products.flush().send()?;
products.compact().send()?;

let all = aster.list_collections().send()?;
let usage = aster.usage().send()?;
aster.flush_all().send()?;
```

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`like`, `offset` and `min_score` need 1.7.0.

## Clusters

In a [cluster](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md) (server 1.8.0 or
newer), replication and consistency (`one`, `quorum`, `all`) are set per collection, and can be
changed while it is in use:

```rust
let settings = Settings::new().replication_factor(3).read_consistency(Consistency::One);
let products = aster.create_collection("products", 384).settings(settings).send()?;
products.configure(Settings::new().replication_factor(2)).send()?;
products.with_consistency(Consistency::Quorum).get("sku-1").send()?; // for one request
let nodes = aster.cluster().send()?.nodes; // and their state
```

## API key and errors

Pass a key with `Client::builder(url).api_key("...").build()?`. Failures are `aster_client::Error`.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh rust
```

License: AGPL-3.0-or-later.
