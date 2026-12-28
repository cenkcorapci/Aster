# aster-client (Rust)

Client for the [Aster](https://github.com/cenkcorapci/Aster) vector database over the HTTP JSON API of
`aster serve`. Blocking, with a shared connection pool.

```toml
[dependencies]
aster-client = "1.3"
```

```rust
use aster_client::{Client, Document, Metric, SearchOptions};

let client = Client::new("http://127.0.0.1:8080");
let products = client.create_collection("products", 384, Metric::Cosine)?;

products.upsert(&Document {
    tags: vec!["electronics".into()],
    ..Document::new("doc-1", vector)
})?;
products.upsert_batch(&documents)?;
let hits = products.search(&query, &SearchOptions { top_k: Some(10), ..Default::default() })?;
```

Batch writes need server 1.2.0 or newer. License: AGPL-3.0-or-later.
