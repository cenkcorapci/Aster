# aster-client (Rust)

Rust client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies, unless you turn on HTTPS.

```toml
[dependencies]
aster-client = "1.10"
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
aster-client = { version = "1.10", features = ["tls"] }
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

## Columns and full-text search

```rust
use aster_client::{Aggregate, Column, ColumnType, Filter, Match, SparseVector, Stemmer};
use std::time::Duration;

let title = Column::new(ColumnType::String).stemmer(Stemmer::English).stopwords(["_english_"]);
let shop = aster
    .create_collection("shop", 384)
    .column("title", title) // Column::new(...).search() for the usual settings
    .column("brand", ColumnType::String)
    .column("price", ColumnType::Float)
    .column("terms", ColumnType::Sparse)
    .settings(Settings::new().ttl(Duration::from_secs(30 * 86400))) // vanish after that
    .send()?;

let lamp = Document::new("sku-1", vector.clone())
    .column("title", "Brass desk lamp")
    .column("brand", "acme")
    .column("price", 49.5)
    .column("terms", SparseVector::from([(17, 0.8), (4211, 0.3)]))
    .ttl(Duration::from_secs(3600)); // unless a document says otherwise
shop.upsert(&lamp).send()?;

shop.matching(Match::text("title", "desk lamp").all()).send()?; // words
shop.matching(Match::sparse("terms", [(17, 1.2)])).send()?; // a sparse vector
let words = Match::text("title", "lamp").weight(2.0);
shop.search(vector.clone()).matching(words).send()?; // both in one

let offers = shop
    .search(vector)
    .filter(Filter::new().lt("price", 60).one_of("brand", ["acme", "other"]))
    .sort("price")
    .select(["title", "price"])
    .group_by("brand") // the best of each
    .aggregate("offers", Aggregate::count())
    .aggregate("cheapest", Aggregate::min("price"))
    .send()?;
for group in offers {
    println!("{:?} {:?} {:?}", group.value, group.aggregates, group.hits[0].columns);
}
```

With `group_by` or `aggregate` a search returns groups, otherwise hits as always. Columns are read
as `Value`, with `as_str()`, `as_i64()`, `as_f64()`, `as_sparse()` and more. Bignumbers are strings,
so that they stay exact. `Value::from_json` and `to_json` convert any other JSON. For a collection
without vectors there are `create_collection_with_columns` and `Document::with_columns`.

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```rust
let aster = Client::builder(url).name("shop-backend").build()?;
for query in aster.queries().send()? {
    println!("{} {} {} ms", query.id, query.client, query.running_ms);
}
aster.stop_queries("shop-backend").send()?; // or stop_query(&id)
```

## Configure and manage

```rust
use aster_client::{Encoding, Index, Settings};

let settings = Settings::new().hnsw_m(32).hnsw_ef_construction(200).max_vectors(1_000_000);
let products = aster
    .create_collection("products", 384)
    .metric(Metric::Cosine) // L2, Dot, L1, Hamming, Jaccard
    .index(Index::Hnsw) // Ivf, Flat
    .encoding(Encoding::Float32) // Float16, Int10, Int8, Binary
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

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```rust
use aster_client::{Consistency, Settings};

let settings = Settings::new()
    .replication_factor(3)
    .read_consistency(Consistency::One)
    .virtual_nodes(16);
let products = aster.create_collection("products", 384).settings(settings).send()?;
products.with_consistency(Consistency::Quorum).get("sku-1").send()?; // for one request
let nodes = aster.cluster().send()?.nodes; // and their state
let text = aster.metrics().send()?; // Prometheus text
let aster = Client::builder("http://127.0.0.1:8080").urls(["http://127.0.0.1:8081"]).build()?;
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizing_to` while the resize is in progress.

```rust
let info = products.configure(Settings::new().virtual_nodes(32)).send()?;
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```rust
let copies = [("west".into(), 1), ("east".into(), 1)].into();
products.configure(Settings::new().datacenters(&copies)).send()?;
products.with_consistency(Consistency::LocalQuorum).get("sku-1").send()?;
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```rust
aster.remove_node("node-3", false).send()?;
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
