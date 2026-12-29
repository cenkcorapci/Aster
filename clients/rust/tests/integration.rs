//! Against a running server: ASTER_URL=http://127.0.0.1:8080 cargo test
//! With ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.

use aster_client::{
    Client, Collection, Consistency, Document, Encoding, Error, Fusion, Index, Metric, Result, Settings,
    VectorConfig,
};
use std::future::{Future, IntoFuture};
use std::pin::pin;
use std::sync::Arc;
use std::task::{Context, Poll, Wake};
use std::thread::Thread;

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
        assert_eq!(ids(search.tag("x").tag("y").send()?), ["c"]);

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
    // Tests with and without TLS may run at the same time.
    let name = format!("rust-cluster-{}", std::process::id());
    let settings = Settings::new()
        .replication_factor(2)
        .write_consistency(Consistency::All)
        .read_consistency(Consistency::One);
    let col = client.create_collection(&name, 2).metric(Metric::L2).settings(settings).send()?;
    let info = col.info().send()?;
    assert_eq!((info.replication_factor, info.replicas.len()), (2, 2));
    assert_eq!(info.write_consistency, Consistency::All);
    assert_eq!(info.read_consistency, Consistency::One);
    let careful = col.with_consistency(Consistency::All);
    careful.upsert(&Document::new("a", [1.0, 0.0])).send()?;
    careful.upsert_all(&[Document::new("b", [0.0, 1.0])]).send()?;
    let hits = careful.search([1.0, 0.0]).send()?;
    assert_eq!(hits.iter().map(|h| h.id.as_str()).collect::<Vec<_>>(), ["a", "b"]);
    careful.delete("b").send()?;
    assert!(careful.get("b").send()?.is_none());
    let changes = Settings::new().replication_factor(3).read_consistency(Consistency::Quorum);
    let info = col.configure(changes).send()?;
    assert_eq!((info.replication_factor, info.read_consistency), (3, Consistency::Quorum));
    col.delete_collection().send()
}
