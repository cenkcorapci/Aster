//! Against a running server: ASTER_URL=http://127.0.0.1:8080 cargo test
//! With ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.

use aster_client::{
    Aggregate, Client, Collection, Column, ColumnType, Consistency, Document, Encoding, Error, Filter,
    Fusion, Index, Match, Metric, Result, Settings, SparseVector, Stemmer, Tokenizer, Value,
    VectorConfig,
};
use std::collections::BTreeSet;
use std::future::{Future, IntoFuture};
use std::pin::pin;
use std::sync::Arc;
use std::task::{Context, Poll, Wake};
use std::thread::Thread;
use std::time::{Duration, Instant};

/// The smallest possible async runtime: proof that none in particular is needed.
fn block_on<F: Future>(future: F) -> F::Output {
    struct Unpark(Thread);
    impl Wake for Unpark {
        fn wake(self: Arc<Self>) {
            self.0.unpark();
        }
    }
    let waker = Arc::new(Unpark(std::thread::current())).into();
    let mut context = Context::from_waker(&waker);
    let mut future = pin!(future);
    loop {
        match future.as_mut().poll(&mut context) {
            Poll::Ready(result) => return result,
            Poll::Pending => std::thread::park(),
        }
    }
}

fn with_collection(
    name: &str,
    dimension: u32,
    metric: Metric,
    test: impl FnOnce(&Client, &Collection) -> Result<()>,
) -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let col = client.create_collection(name, dimension).metric(metric).send()?;
    test(&client, &col)?;
    col.delete_collection().send()
}

fn ids(hits: Vec<aster_client::Hit>) -> Vec<String> {
    hits.into_iter().map(|h| h.id).collect()
}

fn status<T>(result: Result<T>) -> u16 {
    match result {
        Err(Error::Server { status, .. }) => status,
        Err(e) => panic!("{e}"),
        Ok(_) => 200,
    }
}

#[test]
fn round_trip() -> Result<()> {
    with_collection("rust-round-trip", 2, Metric::L2, |client, col| {
        client.health().send()?;
        let first = Document::new("a b", [1.0, 0.0]).tag("x").metadata("say \"hi\"\n😀");
        col.upsert(&first).send()?;
        col.upsert_all(&[
            Document::new("b", [0.0, 1.0]),
            Document::new("c", vec![5.0, 5.0]).tag("x").tag("y"),
        ])
        .send()?;

        let stored = col.get("a b").send()?.expect("stored");
        assert!(stored.timestamp.is_some());
        assert_eq!(Document { timestamp: None, ..stored }, first);

        let search = col.search([0.0, 0.9]);
        assert_eq!(ids(search.clone().top_k(2).ef_search(64).send()?), ["b", "a b"]);
        assert_eq!(ids(search.clone().tag("x").send()?), ["a b", "c"]);
        assert_eq!(ids(search.tag("x").tag("y").fast_tags().send()?), ["c"]);

        col.flush().send()?;
        col.delete("b").send()?;
        assert!(col.get("b").send()?.is_none());
        Ok(())
    })
}

#[test]
fn everything_can_be_awaited() -> Result<()> {
    with_collection("rust-async", 2, Metric::L2, |client, col| {
        block_on(async {
            client.health().await?;
            let same = client.create_collection("rust-async", 2).metric(Metric::L2).await?;
            let docs: Vec<_> =
                (0..200).map(|i| Document::new(format!("d{i}"), [i as f32, 0.0])).collect();
            same.upsert_all(&docs).await?;
            // Start them all, then collect.
            let mut searches: Vec<_> = docs
                .iter()
                .map(|d| Box::pin(col.search(d.vector.clone()).top_k(1).into_future()))
                .collect();
            std::future::poll_fn(|context| {
                // Polls each once; the wakers registered here are replaced below.
                for search in &mut searches {
                    assert!(search.as_mut().poll(context).is_pending());
                }
                Poll::Ready(())
            })
            .await;
            for (doc, search) in docs.iter().zip(searches) {
                assert_eq!(search.await?[0].id, doc.id);
            }
            assert!(col.get("none").await?.is_none());
            Ok(())
        })
    })
}

#[test]
fn configuration_and_management() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let settings = Settings::new().hnsw_m(8).hnsw_ef_construction(50).storage_quota_bytes(1_000_000);
    let col = client
        .create_collection("rust-managed", 2)
        .metric(Metric::L2)
        .settings(settings.max_vectors(5).max_vectors(1))
        .send()?;

    let info = col.info().send()?;
    assert_eq!((info.name.as_str(), info.dimension, info.metric), ("rust-managed", 2, Metric::L2));
    assert_eq!((info.hnsw_m, info.hnsw_ef_construction, info.hnsw_ef_search), (8, 50, 64));
    assert_eq!((info.max_vectors, info.max_qps, info.storage_quota_bytes), (1, 0, 1_000_000));
    assert!(client.list_collections().send()?.contains(&info));

    col.upsert(&Document::new("a", [1.0, 0.0])).send()?;
    assert_eq!(status(col.upsert(&Document::new("b", [0.0, 1.0])).send()), 429);
    let changes = Settings::new().max_vectors(0).max_qps(1000).memory_budget_bytes(100_000_000);
    let changed = col.configure(changes.hnsw_ef_search(100)).send()?;
    assert_eq!((changed.max_vectors, changed.max_qps, changed.hnsw_ef_search), (0, 1000, 100));
    assert_eq!((changed.memory_budget_bytes, changed.storage_quota_bytes), (100_000_000, 1_000_000));
    assert_eq!(block_on(async { col.info().await })?, changed);
    col.upsert(&Document::new("b", [0.0, 1.0])).send()?;
    assert_eq!(status(col.configure(Settings::new().hnsw_m(16)).send()), 400);

    assert!(client.flush_all().send()? >= 1);
    assert_eq!(col.stats().send()?.buffered_documents, 0);
    col.delete("a").send()?;
    col.flush().send()?;
    col.compact().send()?;
    let stats = col.stats().send()?;
    assert_eq!((stats.vectors, stats.segments), (1, 1));
    let usage = client.usage().send()?;
    assert!(usage.collections >= 1 && usage.vectors >= 1 && usage.upserts >= 2);
    col.delete_collection().send()
}

#[test]
fn named_vectors() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let image = VectorConfig::new(3).metric(Metric::L2).index(Index::Ivf).encoding(Encoding::Int8);
    let col = client
        .create_collection_with_vectors("rust-named")
        .vector("title", VectorConfig::new(2).hnsw_m(8).hnsw_ef_construction(50))
        .vector("image", image.ivf_lists(2))
        .settings(Settings::new().hnsw_ef_search(90))
        .send()?;

    let info = col.info().send()?;
    assert_eq!((info.dimension, info.metric, info.vectors.len()), (5, Metric::Unknown, 2));
    let (title, image) = (&info.vectors["title"], &info.vectors["image"]);
    assert_eq!((title.dimension, title.metric, title.index), (2, Metric::Cosine, Index::Hnsw));
    assert_eq!((title.hnsw_m, title.hnsw_ef_construction, title.hnsw_ef_search), (8, 50, 90));
    assert_eq!((image.dimension, image.metric, image.index), (3, Metric::L2, Index::Ivf));
    assert_eq!((image.encoding, image.ivf_lists, image.ivf_probes), (Encoding::Int8, 2, 0));
    assert!(client.list_collections().send()?.contains(&info));
    let changed = col.configure(Settings::new().ivf_probes(5)).send()?;
    assert_eq!(changed.vectors["image"].ivf_probes, 5);

    let title_only = Document::with_vectors("title").vector("title", [1.0, 0.0]);
    let both = Document::with_vectors("both").vector("title", [1.0, 0.2]);
    col.upsert_all(&[
        both.vector("image", [1.0, 0.0, 0.2]).tag("x"),
        title_only.clone(),
        Document::with_vectors("image").vector("image", [1.0, 0.0, 0.0]),
    ])
    .send()?;
    let far = Document::with_vectors("far").vector("title", [-1.0, 0.0]).tag("x");
    col.upsert(&far.vector("image", [-1.0, 0.0, 0.0])).send()?;
    let stored = col.get("title").send()?.expect("stored");
    assert_eq!(Document { timestamp: None, ..stored }, title_only);

    let title = col.search_in("title", [1.0, 0.0]);
    let near = title.clone().vector("image", [1.0, 0.0, 0.0]);
    for flushed in [false, true] {
        if flushed {
            col.flush().send()?;
        }
        assert_eq!(ids(title.clone().send()?), ["title", "both", "far"]);
        assert_eq!(ids(title.clone().min_score(0.9).send()?), ["title", "both"]);
        let hits = near.clone().send()?;
        assert_eq!(hits[0].id, "both");
        assert_eq!(hits[0].scores.keys().collect::<Vec<_>>(), ["image", "title"]);
        let one = hits.iter().find(|h| h.id == "title").unwrap();
        assert_eq!(one.scores.keys().collect::<Vec<_>>(), ["title"]);
        let weighted = near.clone().weight("image", 3.0).fusion(Fusion::Score);
        assert_eq!(ids(weighted.clone().send()?), ["both", "image", "far", "title"]);
        assert_eq!(ids(weighted.offset(1).top_k(1).send()?), ["image"]);
        assert_eq!(ids(col.like("both").field("image").probes(9).send()?), ["image", "far"]);
        assert_eq!(ids(block_on(async { col.like("both").tag("x").await })?), ["far"]);
    }
    assert!(col.like("nobody").send().unwrap_err().is_not_found());
    assert_eq!(status(col.search([1.0, 0.0]).send()), 400);
    // Mixing one vector and named ones is an error, not a guess.
    assert_eq!(status(col.search([1.0, 0.0]).vector("title", [1.0, 0.0]).send()), 400);
    let mixed = Document::new("mixed", [1.0, 0.0]).vector("title", [1.0, 0.0]);
    assert_eq!(status(col.upsert(&mixed).send()), 400);
    assert!(matches!(title.min_score(f64::NAN).send(), Err(Error::Invalid(_))));
    col.delete_collection().send()
}

#[test]
fn metrics_indexes_and_encodings() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    for (i, (metric, index, encoding, best)) in [
        (Metric::Cosine, Index::Hnsw, Some(Encoding::Float32), 1.0),
        (Metric::L2, Index::Hnsw, Some(Encoding::Binary), 0.0),
        (Metric::L1, Index::Ivf, Some(Encoding::Float16), 0.0),
        (Metric::Dot, Index::Flat, Some(Encoding::Int8), 5.0),
        (Metric::L2, Index::Hnsw, Some(Encoding::Int10), 0.0),
        (Metric::Hamming, Index::Hnsw, None, 0.0),
        (Metric::Jaccard, Index::Flat, None, 1.0),
    ]
    .into_iter()
    .enumerate()
    {
        let mut create = client.create_collection(&format!("rust-kinds-{i}"), 4);
        create = create.metric(metric).index(index);
        if let Some(encoding) = encoding {
            create = create.encoding(encoding);
        }
        if index == Index::Ivf {
            create = create.settings(Settings::new().ivf_lists(2).ivf_probes(1));
        }
        let col = create.send()?;
        let (a, b) = match encoding {
            Some(_) => ([1.0, 2.0, 0.0, 0.0], [-1.0, 2.0, 0.0, 0.0]),
            None => ([1.0, 1.0, 0.0, 0.0], [1.0, 1.0, 1.0, 0.0]),
        };
        col.upsert_all(&[Document::new("a", a), Document::new("b", b)]).send()?;
        col.flush().send()?;

        let info = col.info().send()?;
        assert_eq!((info.metric, info.index), (metric, index));
        assert_eq!(info.encoding, encoding.unwrap_or(Encoding::Bits));
        let ivf = if index == Index::Ivf { (2, 1) } else { (0, 0) };
        assert_eq!((info.ivf_lists, info.ivf_probes), ivf);
        assert!(info.vectors.is_empty());
        assert!(client.list_collections().send()?.contains(&info));

        let hits = col.search(a).probes(2).send()?;
        assert_eq!(hits[0].id, "a", "{metric:?}");
        assert!(hits[0].scores.is_empty());
        // One bit per value is too coarse to check the score.
        if encoding != Some(Encoding::Binary) {
            assert!((hits[0].score - best).abs() < 0.1, "{metric:?}: {}", hits[0].score);
        }
        assert_eq!(ids(col.like("a").send()?), ["b"]);
        assert_eq!(ids(col.search(a).offset(1).send()?), ["b"]);
        col.delete_collection().send()?;
    }
    Ok(())
}

#[test]
fn the_newest_write_wins() -> Result<()> {
    with_collection("rust-newest", 1, Metric::L2, |_, col| {
        col.upsert(&Document::new("a", [2.0]).timestamp(20)).send()?;
        col.upsert(&Document::new("a", [1.0]).timestamp(10)).send()?;
        let stored = col.get("a").send()?.unwrap();
        assert_eq!((stored.vector, stored.timestamp), (vec![2.0], Some(20)));
        Ok(())
    })
}

#[test]
fn ids_are_escaped() -> Result<()> {
    with_collection("rust-ids", 1, Metric::L2, |_, col| {
        for id in ["pct%25", "ünï", "a+b", "x?y#z"] {
            col.upsert(&Document::new(id, [1.0])).send()?;
            assert_eq!(col.get(id).send()?.unwrap().id, id);
        }
        Ok(())
    })
}

#[test]
fn errors() -> Result<()> {
    with_collection("rust-errors", 2, Metric::Cosine, |client, col| {
        assert_eq!(status(col.upsert(&Document::new("bad", [1.0])).send()), 400);
        // A batch is written as a whole or not at all.
        let batch = [Document::new("ok", [1.0, 0.0]), Document::new("bad", [1.0])];
        assert_eq!(status(col.upsert_all(&batch).send()), 400);
        assert!(col.get("ok").send()?.is_none());
        assert!(client.collection("rust-none").search([1.0]).send().unwrap_err().is_not_found());
        let nan = col.search([f32::NAN, 0.0]).send();
        assert!(matches!(nan, Err(Error::Invalid(_))));
        let nobody = Client::new("http://127.0.0.1:1")?.health().send();
        assert!(matches!(nobody, Err(Error::Transport(_))));
        Ok(())
    })
}

#[test]
fn api_key() -> Result<()> {
    let (Ok(url), Ok(key)) = (std::env::var("ASTER_AUTH_URL"), std::env::var("ASTER_AUTH_KEY")) else {
        eprintln!("ASTER_AUTH_URL not set; skipped");
        return Ok(());
    };
    assert_eq!(status(Client::new(&url)?.create_collection("rust-auth", 1).send()), 401);
    let client = Client::builder(url).api_key(key).build()?;
    client.create_collection("rust-auth", 1).send()?.delete_collection().send()
}

#[test]
fn metrics_and_failover() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let text = Client::new(&url)?.metrics().send()?;
    assert!(text.contains("aster_build_info"), "{text}");
    let client = Client::builder("http://127.0.0.1:1")
        .urls([url.as_str()])
        .timeout(Duration::from_secs(1))
        .build()?;
    client.health().send()?;
    if let (Ok(auth), Ok(_)) = (std::env::var("ASTER_AUTH_URL"), std::env::var("ASTER_AUTH_KEY")) {
        let refused = Client::builder(auth).urls([url]).build()?.usage().send();
        assert_eq!(status(refused), 401);
    }
    Ok(())
}

#[test]
fn cluster() -> Result<()> {
    let (Ok(url), Ok(key)) = (std::env::var("ASTER_CLUSTER_URL"), std::env::var("ASTER_AUTH_KEY"))
    else {
        eprintln!("ASTER_CLUSTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::builder(url).api_key(key).build()?;
    let cluster = client.cluster().send()?;
    assert!(cluster.enabled);
    assert_eq!((cluster.node_id.as_str(), cluster.nodes.len()), ("n1", 3));
    assert_eq!(cluster.nodes[2].id, "n3");
    assert_eq!(cluster.nodes[2].datacenter, "east");
    assert_eq!(cluster.nodes[2].rack, "rack3");
    assert!(cluster.settled);
    assert_eq!(status(client.remove_node("missing", true).send()), 404);
    // Tests with and without TLS may run at the same time.
    let name = format!("rust-cluster-{}", std::process::id());
    let settings = Settings::new()
        .datacenters(&[("east".to_owned(), 1), ("west".to_owned(), 1)].into())
        .write_consistency(Consistency::EachQuorum)
        .read_consistency(Consistency::LocalQuorum);
    let col = client.create_collection(&name, 2).metric(Metric::L2).settings(settings).send()?;
    let info = col.info().send()?;
    assert_eq!((info.replication_factor, info.replicas.len()), (2, 2));
    assert_eq!(info.datacenters.get("east"), Some(&1));
    assert_eq!(info.write_consistency, Consistency::EachQuorum);
    assert_eq!(info.read_consistency, Consistency::LocalQuorum);
    let careful = col.with_consistency(Consistency::EachQuorum);
    careful.upsert(&Document::new("a", [1.0, 0.0])).send()?;
    careful.upsert_all(&[Document::new("b", [0.0, 1.0])]).send()?;
    let hits = careful.search([1.0, 0.0]).send()?;
    assert_eq!(hits.iter().map(|h| h.id.as_str()).collect::<Vec<_>>(), ["a", "b"]);
    careful.delete("b").send()?;
    assert!(careful.get("b").send()?.is_none());
    let changes = Settings::new()
        .read_consistency(Consistency::LocalOne)
        .write_consistency(Consistency::Quorum)
        .virtual_nodes(2);
    let resized = col.configure(changes).send()?;
    assert_eq!(resized.read_consistency, Consistency::LocalOne);
    assert_eq!(resized.write_consistency, Consistency::Quorum);
    assert_eq!(resized.resizing_to.unwrap_or(resized.virtual_nodes), 2);
    col.delete_collection().send()?;

    let settings = Settings::new().virtual_nodes(8);
    let parts = client.create_collection(&format!("rust-parts-{}", std::process::id()), 2);
    let parts = parts.settings(settings).column("n", ColumnType::Int).send()?;
    assert_eq!(parts.info().send()?.virtual_nodes, 8);
    let docs: Vec<_> = (0..50)
        .map(|i| Document::new(i.to_string(), [1.0, i as f32]).column("n", i % 5))
        .collect();
    parts.upsert_all(&docs).send()?;
    assert_eq!(ids(parts.search([1.0, 0.0]).top_k(3).send()?), ["0", "1", "2"]);
    let groups = parts.search([1.0, 0.0]).group_by("n").send()?;
    assert_eq!(groups.iter().map(|g| g.count).collect::<Vec<_>>(), [10; 5]);
    parts.delete_collection().send()
}

fn make_shop(client: &Client, name: &str) -> Result<Collection> {
    let title = Column::new(ColumnType::String).stemmer(Stemmer::English);
    let shop = client
        .create_collection(name, 2)
        .metric(Metric::L2)
        .column("title", title.stopwords(["_english_", "say \"ü\""]))
        .column("price", ColumnType::Float)
        .column("stock", ColumnType::Int)
        .column("debt", ColumnType::BigNumber)
        .column("brand", ColumnType::String)
        .column("notes", ColumnType::Text)
        .column("extra", ColumnType::Json)
        .column("terms", ColumnType::Sparse)
        .send()?;
    shop.upsert(&first_offer()).send()?;
    let c = Document::new("c", [3.0, 0.0]).column("title", "chair").column("brand", "other");
    shop.upsert_all(&[
        Document::new("b", [2.0, 0.0])
            .column("title", "Lamp")
            .column("price", 20)
            .column("brand", "acme")
            .column("stock", (1i64 << 53) + 1)
            .column("debt", None::<String>),
        c.column("price", 15.0),
        Document::new("d", [4.0, 0.0]).column("terms", SparseVector::from([(3, 2.0)])),
    ])
    .send()?;
    Ok(shop)
}

fn first_offer() -> Document {
    let extra = Value::object([
        ("k", Value::from([Some(1), None])),
        ("say \"hi\"\\", "ü😀\n\u{1}".into()),
        ("large", u64::MAX.into()),
        ("whole", 2.0.into()),
        ("indices", Value::Array(Vec::new())),
    ]);
    Document::new("a", [1.0, 0.0])
        .column("title", "The desk lamps")
        .column("price", 9.5)
        .column("stock", i64::MIN)
        .column("debt", "123456789012345678901234567890.05")
        .column("brand", "acme")
        .column("notes", "line\n\"quoted\" \\ ünï 😀")
        .column("extra", extra)
        .column("terms", SparseVector::from([(7, 1.5), (3, 0.5)]))
}

#[test]
fn columns_come_back_as_they_were() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let shop = make_shop(&client, "rust-columns")?;

    let info = shop.info().send()?;
    assert_eq!(info.columns.len(), 8);
    assert_eq!(info.columns["price"].column_type, ColumnType::Float);
    assert!(info.columns["price"].search.is_none());
    let title = info.columns["title"].search.as_ref().expect("searched");
    assert_eq!((title.tokenizer, title.stemmer), (Tokenizer::Word, Stemmer::English));
    assert_eq!(title.stopwords, ["_english_", "say \"ü\""]);
    assert_eq!((title.lowercase, title.fold_accents, title.turkish), (true, true, false));
    assert_eq!((title.min_length, title.max_length, title.min_prefix), (1, 40, 0));
    assert_eq!((title.k1, title.b), (1.2, 0.75));
    assert!(client.list_collections().send()?.contains(&info));

    let given = first_offer().columns;
    for flushed in [false, true] {
        if flushed {
            shop.flush().send()?;
        }
        let found = shop.search([1.0, 0.0]).top_k(2).select(["*"]).send()?;
        for columns in [shop.get("a").send()?.expect("stored").columns, found[0].columns.clone()] {
            for name in ["title", "price", "stock", "debt", "brand", "notes", "extra"] {
                assert_eq!(columns[name], given[name], "{name}");
            }
            let terms = SparseVector::new([3, 7], [0.5, 1.5]);
            assert_eq!(columns["terms"].as_sparse(), Some(terms));
        }
        assert_eq!(found[1].columns["stock"].as_i64(), Some(9007199254740993));
        assert_eq!(found[1].columns["price"].as_f64(), Some(20.0));
        assert!(!found[1].columns.contains_key("debt"));
        let some = shop.search([1.0, 0.0]).select(["price"]).select(["stock"]).send()?;
        assert_eq!(some[0].columns.keys().collect::<Vec<_>>(), ["price", "stock"]);
        assert!(some[3].columns.is_empty());
    }

    // As deep as the server takes it, and it can still be read.
    let deep = (0..64).fold(Value::from(1), |inner, _| Value::from([inner]));
    shop.upsert(&Document::new("deep", [9.0, 0.0]).column("extra", deep.clone())).send()?;
    assert_eq!(shop.get("deep").send()?.unwrap().columns["extra"], deep);
    let found = shop.search([9.0, 0.0]).top_k(1).select(["extra"]).send()?;
    assert_eq!(found[0].columns["extra"], deep);

    for (column, value) in [
        ("nope", Value::from(1)),
        ("stock", 1.5.into()),
        ("stock", u64::MAX.into()),
        ("brand", 5.into()),
        ("terms", SparseVector::new([1], [1.0, 2.0]).into()),
    ] {
        let bad = Document::new("bad", [1.0, 0.0]).column(column, value);
        assert_eq!(status(shop.upsert(&bad).send()), 400, "{column}");
    }
    let nan = Document::new("bad", [1.0, 0.0]).column("price", f64::NAN);
    assert!(matches!(shop.upsert(&nan).send(), Err(Error::Invalid(_))));
    shop.delete_collection().send()
}

#[test]
fn matches_and_refines() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let shop = make_shop(&client, "rust-refine")?;
    let near = shop.search([1.0, 0.0]);
    for flushed in [false, true] {
        if flushed {
            shop.flush().send()?;
        }
        let words = |text| Match::text("title", text);
        assert_eq!(ids(shop.matching(words("the lamp")).send()?), ["b", "a"]);
        assert_eq!(ids(shop.matching(words("desk lamp").all()).send()?), ["a"]);
        assert!(shop.matching(words("\"\\ü")).send()?.is_empty());
        let terms = Match::sparse("terms", [(3, 1.0)]);
        assert_eq!(ids(shop.matching(terms.clone()).send()?), ["d", "a"]);
        let two = shop.matching(terms.clone()).matching(words("chair").weight(3.0));
        assert_eq!(ids(two.send()?)[0], "c");
        let both = near.clone().matching(words("chair").weight(3.0)).vector_weight(0.5).send()?;
        assert_eq!(both[0].id, "c");
        assert_eq!(both[0].scores.keys().collect::<Vec<_>>(), ["title", "vector"]);
        assert_eq!(ids(shop.like("a").matching(words("chair").weight(9.0)).send()?)[0], "c");

        let filter = |f: Filter| near.clone().filter(f).send().map(ids);
        let new = Filter::new;
        assert_eq!(filter(new().lt("price", 16))?, ["a", "c"]);
        assert_eq!(filter(new().gt("price", 9.5).lte("price", 20).eq("brand", "acme"))?, ["b"]);
        assert_eq!(filter(new().gte("price", 20.0))?, ["b"]);
        assert_eq!(filter(new().one_of("brand", ["other"]).eq("price", 15))?, ["c"]);
        assert!(filter(new().one_of("brand", Vec::<String>::new()))?.is_empty());
        assert_eq!(filter(new().none_of("brand", ["other"]))?, ["a", "b"]);
        assert_eq!(filter(new().ne("title", "Lamp").ne("title", "chair"))?, ["a"]);
        assert_eq!(filter(new().is_null("brand"))?, ["d"]);
        assert_eq!(filter(new().not_null("brand"))?, ["a", "b", "c"]);
        assert_eq!(filter(new().is_null("extra"))?, ["b", "c", "d"]);
        assert_eq!(filter(new().prefix("title", "Lam"))?, ["b"]);
        assert_eq!(filter(new().contains("notes", "\"quoted\" \\ ünï 😀"))?, ["a"]);
        assert_eq!(filter(new().eq("stock", (1i64 << 53) + 1))?, ["b"]);
        assert!(filter(new().eq("stock", 1i64 << 53))?.is_empty());
        assert_eq!(filter(new().gt("debt", "123456789012345678901234567890.04"))?, ["a"]);
        assert_eq!(filter(new())?.len(), 4);
        let any = near.clone().filter_any([new().eq("brand", "other"), new().is_null("brand")]);
        assert_eq!(ids(any.clone().send()?), ["c", "d"]);
        assert_eq!(ids(any.filter(new().not_null("price")).send()?), ["c"]);

        assert_eq!(ids(near.clone().sort("-price").send()?), ["b", "c", "a", "d"]);
        assert_eq!(ids(near.clone().sort("brand").sort("-price").send()?), ["b", "a", "c", "d"]);
        assert_eq!(ids(near.clone().candidates(2).sort("-price").send()?), ["b", "a"]);

        let groups = near
            .clone()
            .group_by("brand")
            .aggregate("n", Aggregate::count())
            .aggregate("titles", Aggregate::count_of("title"))
            .aggregate("cheapest", Aggregate::min("price"))
            .aggregate("dearest", Aggregate::max("price"))
            .aggregate("mean", Aggregate::avg("price"))
            .aggregate("sum \"ü\"", Aggregate::sum("debt"));
        let found = groups.clone().select(["brand"]).send()?;
        assert_eq!(found.len(), 3);
        assert_eq!((&found[0].value, found[0].count), (&"acme".into(), 2));
        assert_eq!((found[1].value.as_str(), found[2].value.is_null()), (Some("other"), true));
        let first: Vec<_> = found.iter().map(|g| g.hits[0].id.as_str()).collect();
        assert_eq!(first, ["a", "c", "d"]);
        assert_eq!(found[1].hits[0].columns["brand"].as_str(), Some("other"));
        let numbers = &found[0].aggregates;
        assert_eq!((numbers["n"].as_i64(), numbers["titles"].as_i64()), (Some(2), Some(2)));
        assert_eq!((numbers["cheapest"].as_f64(), numbers["dearest"].as_f64()), (Some(9.5), Some(20.0)));
        assert_eq!(numbers["mean"].as_f64(), Some(14.75));
        assert_eq!(numbers["sum \"ü\""].as_str(), Some("123456789012345678901234567890.05"));
        assert!(found[2].aggregates["cheapest"].is_null());

        let two = block_on(async { groups.clone().group_size(2).await })?;
        assert_eq!(two.iter().map(|g| g.hits.len()).collect::<Vec<_>>(), [2, 1, 1]);
        assert_eq!(ids(two[0].hits.clone()), ["a", "b"]);
        assert_eq!(groups.top_k(1).offset(1).send()?[0].hits[0].id, "c");
        let all = near.clone().aggregate("n", Aggregate::count()).send()?;
        assert_eq!((all.len(), all[0].hits.len(), all[0].value.is_null()), (1, 4, true));
        let none = near.clone().filter(new().lt("price", 0)).group_by("brand").send()?;
        assert!(none.is_empty());
    }
    assert_eq!(status(near.clone().filter(Filter::new().eq("nope", 1)).send()), 400);
    assert_eq!(status(near.clone().select(["nope"]).send()), 400);
    assert_eq!(status(near.group_size(2).send()), 400);
    shop.delete_collection().send()
}

#[test]
fn collections_without_vectors() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let body = Column::new(ColumnType::Text)
        .tokenizer(Tokenizer::Prefix)
        .stopwords(["inc"])
        .lowercase(true)
        .fold_accents(false)
        .turkish(true)
        .min_length(2)
        .max_length(20)
        .min_prefix(3)
        .max_prefix(9)
        .k1(1.5)
        .b(0.5);
    let texts = client.create_collection_with_columns("rust-texts").column("body", body).send()?;
    let info = texts.info().send()?;
    assert_eq!((info.dimension, info.metric, info.index), (0, Metric::Unknown, Index::Unknown));
    let search = info.columns["body"].search.as_ref().expect("searched");
    assert_eq!((search.tokenizer, search.stemmer), (Tokenizer::Prefix, Stemmer::None));
    assert_eq!((search.lowercase, search.fold_accents, search.turkish), (true, false, true));
    assert_eq!((search.min_length, search.max_length), (2, 20));
    assert_eq!((search.min_prefix, search.max_prefix), (3, 9));
    assert_eq!((search.k1, search.b), (1.5, 0.5));
    assert_eq!(search.stopwords, ["inc"]);

    let doc = Document::with_columns("1").column("body", "Hello world inc").tag("x");
    texts.upsert(&doc).send()?;
    texts.upsert(&Document::with_columns("empty")).send()?;
    let stored = texts.get("1").send()?.expect("stored");
    assert_eq!(Document { timestamp: None, ..stored }, doc);
    assert_eq!(ids(texts.matching(Match::text("body", "wor")).tag("x").send()?), ["1"]);
    assert!(texts.matching(Match::text("body", "inc")).send()?.is_empty());
    assert_eq!(status(texts.search([1.0]).send()), 400);
    texts.delete_collection().send()
}

#[test]
fn documents_expire() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url)?;
    let settings = Settings::new().ttl(Duration::from_secs(3600));
    let col = client.create_collection("rust-ttl", 1).settings(settings).send()?;
    assert_eq!(col.info().send()?.ttl, Duration::from_secs(3600));
    col.upsert_all(&[
        Document::new("hour", [1.0]),
        Document::new("short", [1.0]).ttl(Duration::from_millis(1)), // one second
        Document::new("stays", [1.0]).ttl(Duration::ZERO),
    ])
    .send()?;
    assert!(col.get("short").send()?.is_some());
    assert_eq!(col.get("stays").send()?.unwrap().expires_at, None);
    let hour = col.get("hour").send()?.unwrap();
    assert_eq!(hour.expires_at.unwrap() - hour.timestamp.unwrap(), 3_600_000_000);
    assert_eq!(col.configure(Settings::new().ttl(Duration::ZERO)).send()?.ttl, Duration::ZERO);
    std::thread::sleep(Duration::from_millis(1100));
    assert!(col.get("short").send()?.is_none());
    let left: BTreeSet<_> = ids(col.search([1.0]).send()?).into_iter().collect();
    assert_eq!(left.iter().collect::<Vec<_>>(), ["hour", "stays"]);
    col.delete_collection().send()
}

#[test]
fn running_searches_can_be_stopped() -> Result<()> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    const NAME: &str = "rust tests & ü";
    let client = Client::builder(&url).name(NAME).build()?;
    assert!(client.queries_of("rust nobody").send()?.is_empty());
    assert_eq!(client.stop_queries("rust nobody").send()?, 0);
    assert!(client.stop_query("nothing/there").send().unwrap_err().is_not_found());

    // Slow to look through, as all of it is in memory.
    let body = Column::new(ColumnType::Text).search();
    let slow = client.create_collection_with_columns("rust-slow").column("body", body).send()?;
    let docs: Vec<_> = (0..10_000)
        .map(|i| Document::with_columns(i.to_string()).column("body", "one two three four five six"))
        .collect();
    slow.upsert_all(&docs).send()?;
    let search = slow.matching(Match::text("body", "one two three")).top_k(1000);
    let end = Instant::now() + Duration::from_secs(20);
    let done = std::sync::atomic::AtomicBool::new(false);
    let (mut listed, mut by_id, mut by_name) = (false, false, false);
    let stopped = std::thread::scope(|scope| {
        let run = || {
            let mut stopped = 0;
            while !done.load(std::sync::atomic::Ordering::Relaxed) {
                stopped += u32::from(status(search.clone().send()) == 499);
            }
            stopped
        };
        let threads: Vec<_> = (0..3).map(|_| scope.spawn(run)).collect();
        let mut watch = || -> Result<()> {
            while !(listed && by_id && by_name) && Instant::now() < end {
                for query in client.queries_of(NAME).send()? {
                    assert_eq!((query.client.as_str(), query.collection.as_str()), (NAME, "rust-slow"));
                    assert_eq!(query.operation, "search");
                    listed = listed || client.queries().send()?.iter().any(|q| q.client == NAME);
                    by_id = by_id || client.stop_query(&query.id).send().is_ok();
                }
                by_name = by_name || client.stop_queries(NAME).send()? > 0;
            }
            Ok(())
        };
        let watched = watch();
        done.store(true, std::sync::atomic::Ordering::Relaxed);
        let stopped: u32 = threads.into_iter().map(|t| t.join().unwrap()).sum();
        watched.map(|()| stopped)
    })?;
    assert!(listed && by_id && by_name && stopped > 0, "{listed} {by_id} {by_name} {stopped}");
    slow.delete_collection().send()
}
