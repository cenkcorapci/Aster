# aster-client (Rust)

Rust client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies, unless you turn on HTTPS.

```toml
[dependencies]
aster-client = "1.6"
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
aster-client = { version = "1.6", features = ["tls"] }
```

## Configure and manage

```rust
use aster_client::Settings;

let settings = Settings::new().hnsw_m(32).hnsw_ef_construction(200).max_vectors(1_000_000);
let products = aster.create_collection("products", 384).settings(settings).send()?;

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
Changing a collection needs server 1.6.0 or newer.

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
