//! Needs a running server: ASTER_URL=http://127.0.0.1:8080 cargo test

use aster_client::{Client, Document, Metric, SearchOptions};

#[test]
fn live_server() -> Result<(), aster_client::Error> {
    let Ok(url) = std::env::var("ASTER_URL") else {
        eprintln!("ASTER_URL not set; skipped");
        return Ok(());
    };
    let client = Client::new(&url);
    client.health()?;
    let col = client.create_collection("rust-client", 2, Metric::L2)?;
    col.upsert(&Document {
        tags: vec!["x".into()],
        metadata: "say \"hi\"".into(),
        ..Document::new("a b", vec![1.0, 0.0])
    })?;
    col.upsert_batch(&[
        Document::new("b", vec![0.0, 1.0]),
        Document::new("c", vec![5.0, 5.0]),
    ])?;
    let doc = col.get("a b")?.expect("stored");
    assert_eq!((doc.vector, doc.metadata.as_str()), (vec![1.0, 0.0], "say \"hi\""));

    let top2 = SearchOptions { top_k: Some(2), ..Default::default() };
    let ids: Vec<_> = col.search(&[0.0, 0.9], &top2)?.into_iter().map(|h| h.id).collect();
    assert_eq!(ids, ["b", "a b"]);
    let tagged = SearchOptions { tags: vec!["x".into()], ..Default::default() };
    assert_eq!(col.search(&[0.0, 1.0], &tagged)?.len(), 1);

    col.flush()?;
    col.delete("b")?;
    assert!(col.get("b")?.is_none());
    assert!(col.upsert(&Document::new("bad", vec![1.0])).is_err());
    col.delete_collection()
}
