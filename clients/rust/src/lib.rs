//! Client for the Aster vector database, over the HTTP JSON API of
//! `aster serve`. It has no dependencies.
//!
//! Every operation is a request that is sent in one of two ways: `.send()`
//! blocks, and `.await` works on any async runtime.
//!
//! ```no_run
//! use aster_client::{Client, Document};
//!
//! # fn blocking() -> aster_client::Result<()> {
//! let aster = Client::new("http://127.0.0.1:8080")?;
//! let products = aster.create_collection("products", 3).send()?;
//!
//! products.upsert(&Document::new("sku-1", [0.1, 0.2, 0.3]).tag("sale")).send()?;
//! let hits = products.search([0.1, 0.2, 0.3]).top_k(5).tag("sale").send()?;
//! # Ok(())
//! # }
//! # async fn asynchronous(products: aster_client::Collection) -> aster_client::Result<()> {
//! let hits = products.search([0.1, 0.2, 0.3]).top_k(5).await?;
//! # Ok(())
//! # }
//! ```
//!
//! `https://` URLs need the crate feature `tls`, because the standard library
//! has no TLS.

mod http;
mod json;
mod task;

use json::Json;
use std::future::{Future, IntoFuture};
use std::pin::Pin;
use std::sync::Arc;
use std::time::Duration;

#[derive(Debug)]
#[non_exhaustive]
pub enum Error {
    /// An error response from the server.
    Server { status: u16, message: String },
    /// The request did not complete.
    Transport(std::io::Error),
    /// The request cannot be sent, for example because a vector contains NaN.
    Invalid(String),
}

impl Error {
    pub fn is_not_found(&self) -> bool {
        matches!(self, Error::Server { status: 404, .. })
    }
}

impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Error::Server { status, message } => write!(f, "HTTP {status}: {message}"),
            Error::Transport(e) => write!(f, "{e}"),
            Error::Invalid(message) => f.write_str(message),
        }
    }
}

impl std::error::Error for Error {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Error::Transport(e) => Some(e),
            _ => None,
        }
    }
}

impl From<std::io::Error> for Error {
    fn from(e: std::io::Error) -> Self {
        Error::Transport(e)
    }
}

pub type Result<T> = std::result::Result<T, Error>;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum Metric {
    #[default]
    Cosine,
    L2,
    Dot,
}

/// A stored vector.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Document {
    pub id: String,
    pub vector: Vec<f32>,
    pub tags: Vec<String>,
    pub metadata: String,
    /// Microseconds; the newest write wins. `None` means now.
    pub timestamp: Option<i64>,
}

impl Document {
    pub fn new(id: impl Into<String>, vector: impl Into<Vec<f32>>) -> Self {
        Self { id: id.into(), vector: vector.into(), ..Default::default() }
    }

    /// Adds a tag.
    pub fn tag(mut self, tag: impl Into<String>) -> Self {
        self.tags.push(tag.into());
        self
    }

    /// Free text stored with the vector.
    pub fn metadata(mut self, text: impl Into<String>) -> Self {
        self.metadata = text.into();
        self
    }

    pub fn timestamp(mut self, microseconds: i64) -> Self {
        self.timestamp = Some(microseconds);
        self
    }

    fn write(&self, out: &mut String) -> Result<()> {
        out.push_str("{\"id\":");
        json::string(out, &self.id);
        out.push_str(",\"vector\":");
        json::floats(out, &self.vector)?;
        out.push_str(",\"tags\":");
        json::strings(out, &self.tags);
        if let Some(t) = self.timestamp {
            out.push_str(&format!(",\"timestamp\":{t}"));
        }
        out.push_str(",\"metadata\":");
        json::string(out, &self.metadata);
        out.push('}');
        Ok(())
    }

    fn read(json: &Json) -> Option<Self> {
        Some(Self {
            id: json.get("id")?.str()?.to_string(),
            vector: json.get("vector")?.items()?.iter().map(Json::number).collect::<Option<_>>()?,
            tags: match json.get("tags") {
                Some(tags) => {
                    tags.items()?.iter().map(|t| t.str().map(str::to_string)).collect::<Option<_>>()?
                }
                None => Vec::new(),
            },
            metadata: json.get("metadata").and_then(Json::str).unwrap_or_default().to_string(),
            timestamp: json.get("timestamp").and_then(Json::number),
        })
    }
}

/// A search result. A higher score is better for every metric.
#[derive(Debug, Clone, PartialEq)]
pub struct Hit {
    pub id: String,
    pub score: f64,
}

/// Settings of a collection, for [`CreateCollection::settings`] and
/// [`Collection::configure`]. Those not set keep their default or current value.
///
/// Limits default to 0, which means unlimited. Requests over a limit fail with
/// status 429.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
#[must_use]
pub struct Settings(Vec<(&'static str, u64)>);

impl Settings {
    pub fn new() -> Self {
        Self::default()
    }

    fn set(mut self, name: &'static str, value: u64) -> Self {
        self.0.retain(|(n, _)| *n != name);
        self.0.push((name, value));
        self
    }

    /// Links per node of the search graph. Default 16. Fixed once the collection
    /// exists.
    pub fn hnsw_m(self, links: u32) -> Self {
        self.set("hnsw_m", links.into())
    }

    /// Effort of building the search graph. Default 128. Fixed once the
    /// collection exists.
    pub fn hnsw_ef_construction(self, ef: u32) -> Self {
        self.set("hnsw_ef_construction", ef.into())
    }

    /// [`Search::ef_search`] of searches that give none. Default 64.
    pub fn hnsw_ef_search(self, ef: u32) -> Self {
        self.set("hnsw_ef_search", ef.into())
    }

    /// Most documents the collection may hold.
    pub fn max_vectors(self, count: u64) -> Self {
        self.set("max_vectors", count)
    }

    /// Most memory for writes that are not on disk yet.
    pub fn memory_budget_bytes(self, bytes: u64) -> Self {
        self.set("memory_budget_bytes", bytes)
    }

    /// Most searches per second.
    pub fn max_qps(self, searches: u32) -> Self {
        self.set("max_qps", searches.into())
    }

    /// Largest size of the vectors: count x dimension x 4 bytes.
    pub fn storage_quota_bytes(self, bytes: u64) -> Self {
        self.set("storage_quota_bytes", bytes)
    }

    fn fields(&self) -> String {
        let fields: Vec<_> = self.0.iter().map(|(n, v)| format!("\"{n}\":{v}")).collect();
        fields.join(",")
    }
}

/// The configuration of a collection. A limit of 0 means unlimited. Aster Cloud
/// and servers before 1.6.0 do not report the settings, which are then 0.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct CollectionInfo {
    pub name: String,
    pub dimension: u32,
    pub metric: Metric,
    pub hnsw_m: u32,
    pub hnsw_ef_construction: u32,
    pub hnsw_ef_search: u32,
    pub max_vectors: u64,
    pub memory_budget_bytes: u64,
    pub max_qps: u32,
    pub storage_quota_bytes: u64,
}

impl CollectionInfo {
    fn read(json: &Json) -> Option<Self> {
        Some(Self {
            name: json.get("name")?.str()?.to_string(),
            dimension: json.get("dimension")?.number()?,
            metric: match json.get("metric")?.str()? {
                "cosine" => Metric::Cosine,
                "l2" => Metric::L2,
                "dot" => Metric::Dot,
                _ => return None,
            },
            hnsw_m: number(json, "hnsw_m"),
            hnsw_ef_construction: number(json, "hnsw_ef_construction"),
            hnsw_ef_search: number(json, "hnsw_ef_search"),
            max_vectors: number(json, "max_vectors"),
            memory_budget_bytes: number(json, "memory_budget_bytes"),
            max_qps: number(json, "max_qps"),
            storage_quota_bytes: number(json, "storage_quota_bytes"),
        })
    }
}

/// Live numbers of a collection. Aster Cloud reports only `vectors` and
/// `segments`.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct CollectionStats {
    /// Includes deleted and replaced documents until they are compacted.
    pub vectors: u64,
    pub segments: u64,
    /// Documents that are not in a segment yet.
    pub buffered_documents: u64,
    pub write_memory_bytes: u64,
    /// Segments above the number the server aims for.
    pub compaction_backlog: u64,
    /// Whether segments will be merged once writes pause.
    pub merge_pending: bool,
}

/// Totals of a server. The operations are counted since it started.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct Usage {
    pub collections: u64,
    pub vectors: u64,
    pub upserts: u64,
    pub deletes: u64,
    pub searches: u64,
    pub gets: u64,
}

/// A number, or 0 if the server does not report it.
fn number<T: std::str::FromStr + Default>(json: &Json, key: &str) -> T {
    json.get(key).and_then(Json::number).unwrap_or_default()
}

/// Cheap to clone; clones share one connection pool.
#[derive(Clone)]
pub struct Client {
    http: Arc<http::Http>,
}

impl std::fmt::Debug for Client {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("aster_client::Client") // the API key stays out of logs
    }
}

/// Settings for a [`Client`], from [`Client::builder`].
#[derive(Clone)]
pub struct ClientBuilder {
    url: String,
    api_key: Option<String>,
    timeout: Duration,
}

impl ClientBuilder {
    pub fn api_key(mut self, key: impl Into<String>) -> Self {
        self.api_key = Some(key.into());
        self
    }

    /// Longest wait for the network to make progress. Default 30 seconds.
    pub fn timeout(mut self, timeout: Duration) -> Self {
        self.timeout = timeout;
        self
    }

    /// Fails if the URL cannot be used. Performs no I/O.
    pub fn build(self) -> Result<Client> {
        let http = http::Http::new(&self.url, self.api_key, self.timeout)?;
        Ok(Client { http: Arc::new(http) })
    }
}

impl Client {
    /// For a server such as `http://127.0.0.1:8080`. Performs no I/O.
    pub fn new(url: &str) -> Result<Self> {
        Self::builder(url).build()
    }

    pub fn builder(url: impl Into<String>) -> ClientBuilder {
        ClientBuilder { url: url.into(), api_key: None, timeout: Duration::from_secs(30) }
    }

    /// Succeeds when the server answers.
    pub fn health(&self) -> Request<()> {
        Request::new(self, "GET", "/health".into(), Ok(String::new()), |_| Some(()))
    }

    /// Creates a collection, or returns the existing one of that name unchanged.
    pub fn create_collection(&self, name: &str, dimension: u32) -> CreateCollection {
        CreateCollection {
            collection: self.collection(name),
            dimension,
            metric: Metric::Cosine,
            settings: Settings::new(),
        }
    }

    /// Describes every collection.
    pub fn list_collections(&self) -> Request<Vec<CollectionInfo>> {
        Request::new(self, "GET", "/v1/collections".into(), Ok(String::new()), |json| {
            json.get("collections")?.items()?.iter().map(CollectionInfo::read).collect()
        })
    }

    /// Totals of the server.
    pub fn usage(&self) -> Request<Usage> {
        Request::new(self, "GET", "/v1/usage".into(), Ok(String::new()), |json| {
            Some(Usage {
                collections: json.get("collections")?.number()?,
                vectors: number(json, "vectors_estimate"),
                upserts: number(json, "upserts"),
                deletes: number(json, "deletes"),
                searches: number(json, "searches"),
                gets: number(json, "gets"),
            })
        })
    }

    /// Flushes every collection, for example before a shutdown. Returns how many.
    pub fn flush_all(&self) -> Request<u64> {
        Request::new(self, "POST", "/v1/admin/drain".into(), Ok(String::new()), |json| {
            json.get("collections_flushed")?.number()
        })
    }

    /// A handle; performs no I/O.
    pub fn collection(&self, name: &str) -> Collection {
        Collection { client: self.clone(), path: format!("/v1/collections/{}", escape(name)) }
    }
}

type BoxFuture<T> = Pin<Box<dyn Future<Output = Result<T>> + Send>>;

/// An operation that has not been sent yet. Call [`send`](Request::send) or
/// `.await` it.
#[must_use = "a request does nothing until it is sent or awaited"]
pub struct Request<T> {
    client: Client,
    method: &'static str,
    path: String,
    body: Result<String>,
    parse: fn(&Json) -> Option<T>,
    missing: Option<fn() -> T>,
}

impl<T> Request<T> {
    fn new(
        client: &Client,
        method: &'static str,
        path: String,
        body: Result<String>,
        parse: fn(&Json) -> Option<T>,
    ) -> Self {
        Self { client: client.clone(), method, path, body, parse, missing: None }
    }

    /// Sends the request and blocks until it is answered.
    pub fn send(self) -> Result<T> {
        let answer = self.client.http.call(self.method, &self.path, self.body?.as_bytes());
        let text = match (answer, self.missing) {
            (Err(Error::Server { status: 404, .. }), Some(missing)) => return Ok(missing()),
            (answer, _) => answer?,
        };
        json::parse(&text).as_ref().and_then(self.parse).ok_or_else(|| {
            let e = std::io::Error::new(std::io::ErrorKind::InvalidData, "unexpected answer");
            Error::Transport(e)
        })
    }
}

/// The request runs on a background thread, so it needs no particular runtime.
/// It is sent on the first poll, and completes even if the future is dropped
/// after that.
impl<T: Send + 'static> IntoFuture for Request<T> {
    type Output = Result<T>;
    type IntoFuture = BoxFuture<T>;

    fn into_future(self) -> BoxFuture<T> {
        Box::pin(task::Task::new(move || self.send()))
    }
}

/// From [`Client::create_collection`].
#[must_use = "a request does nothing until it is sent or awaited"]
pub struct CreateCollection {
    collection: Collection,
    dimension: u32,
    metric: Metric,
    settings: Settings,
}

impl CreateCollection {
    /// Default [`Metric::Cosine`].
    pub fn metric(mut self, metric: Metric) -> Self {
        self.metric = metric;
        self
    }

    /// `.settings(Settings::new().hnsw_m(32).max_vectors(1_000_000))`
    pub fn settings(mut self, settings: Settings) -> Self {
        self.settings = settings;
        self
    }

    pub fn send(self) -> Result<Collection> {
        let metric = match self.metric {
            Metric::Cosine => "cosine",
            Metric::L2 => "l2",
            Metric::Dot => "dot",
        };
        let mut body = format!("{{\"dimension\":{},\"metric\":\"{metric}\"", self.dimension);
        if !self.settings.0.is_empty() {
            body.push(',');
            body.push_str(&self.settings.fields());
        }
        body.push('}');
        self.collection.request("PUT", "", Ok(body), |_| Some(())).send()?;
        Ok(self.collection)
    }
}

impl IntoFuture for CreateCollection {
    type Output = Result<Collection>;
    type IntoFuture = BoxFuture<Collection>;

    fn into_future(self) -> BoxFuture<Collection> {
        Box::pin(task::Task::new(move || self.send()))
    }
}

/// Handle to one collection.
#[derive(Debug, Clone)]
pub struct Collection {
    client: Client,
    path: String,
}

impl Collection {
    fn request<T>(
        &self,
        method: &'static str,
        tail: &str,
        body: Result<String>,
        parse: fn(&Json) -> Option<T>,
    ) -> Request<T> {
        Request::new(&self.client, method, format!("{}{tail}", self.path), body, parse)
    }

    /// Inserts or replaces one document.
    pub fn upsert(&self, document: &Document) -> Request<()> {
        let mut body = String::new();
        let written = document.write(&mut body).map(|()| body);
        self.request("PUT", &format!("/docs/{}", escape(&document.id)), written, |_| Some(()))
    }

    /// Writes many documents in one request (server 1.2.0 or newer). Limited
    /// to 16 MiB and 10,000 documents with distinct ids.
    pub fn upsert_all<'a>(&self, documents: impl IntoIterator<Item = &'a Document>) -> Request<()> {
        let write = || {
            let mut body = String::from("{\"docs\":[");
            for (i, document) in documents.into_iter().enumerate() {
                if i > 0 {
                    body.push(',');
                }
                document.write(&mut body)?;
            }
            body.push_str("]}");
            Ok(body)
        };
        self.request("POST", "/docs", write(), |_| Some(()))
    }

    /// The document, or `None` if there is none.
    pub fn get(&self, id: &str) -> Request<Option<Document>> {
        let path = format!("/docs/{}", escape(id));
        let mut request =
            self.request("GET", &path, Ok(String::new()), |json| Document::read(json).map(Some));
        request.missing = Some(|| None);
        request
    }

    pub fn delete(&self, id: &str) -> Request<()> {
        self.request("DELETE", &format!("/docs/{}", escape(id)), Ok(String::new()), |_| Some(()))
    }

    /// Starts a search for the nearest documents.
    pub fn search(&self, vector: impl Into<Vec<f32>>) -> Search {
        Search {
            collection: self.clone(),
            vector: vector.into(),
            top_k: 10,
            ef_search: None,
            tags: Vec::new(),
        }
    }

    /// The configuration.
    pub fn info(&self) -> Request<CollectionInfo> {
        self.request("GET", "", Ok(String::new()), CollectionInfo::read)
    }

    /// Changes settings of the running collection and returns the new
    /// configuration (server 1.6.0 or newer).
    ///
    /// ```no_run
    /// # use aster_client::{Collection, Settings};
    /// # fn f(products: Collection) -> aster_client::Result<()> {
    /// products.configure(Settings::new().max_vectors(2_000_000).hnsw_ef_search(128)).send()?;
    /// # Ok(())
    /// # }
    /// ```
    pub fn configure(&self, settings: Settings) -> Request<CollectionInfo> {
        let body = format!("{{{}}}", settings.fields());
        self.request("PATCH", "", Ok(body), CollectionInfo::read)
    }

    /// Live numbers.
    pub fn stats(&self) -> Request<CollectionStats> {
        self.request("GET", "/stats", Ok(String::new()), |json| {
            Some(CollectionStats {
                vectors: json.get("vectors_estimate")?.number()?,
                segments: json.get("segment_count")?.number()?,
                buffered_documents: number(json, "memtable_rows"),
                write_memory_bytes: number(json, "write_memory_bytes"),
                compaction_backlog: number(json, "compaction_backlog"),
                merge_pending: json.get("idle_merge_pending").and_then(Json::bool).unwrap_or(false),
            })
        })
    }

    /// Merges all segments and reclaims the space of deleted documents. Flush
    /// first to include recent ones. Raise the client's timeout for large
    /// collections; after a timeout the server still finishes the work.
    pub fn compact(&self) -> Request<()> {
        self.request("POST", "/compact", Ok(String::new()), |_| Some(()))
    }

    /// Seals recent writes and waits for their index.
    pub fn flush(&self) -> Request<()> {
        self.request("POST", "/flush", Ok(String::new()), |_| Some(()))
    }

    /// Deletes the collection and its data.
    pub fn delete_collection(&self) -> Request<()> {
        self.request("DELETE", "", Ok(String::new()), |_| Some(()))
    }
}

/// A search that has not been sent yet, from [`Collection::search`]. Clone it
/// to send it more than once.
#[derive(Debug, Clone)]
#[must_use = "a search does nothing until it is sent or awaited"]
pub struct Search {
    collection: Collection,
    vector: Vec<f32>,
    top_k: u32,
    ef_search: Option<u32>,
    tags: Vec<String>,
}

impl Search {
    /// How many documents to return. Default 10.
    pub fn top_k(mut self, count: u32) -> Self {
        self.top_k = count;
        self
    }

    /// Higher finds more of the true neighbours and takes longer.
    pub fn ef_search(mut self, ef: u32) -> Self {
        self.ef_search = Some(ef);
        self
    }

    /// Only documents with this tag, and all others given.
    pub fn tag(mut self, tag: impl Into<String>) -> Self {
        self.tags.push(tag.into());
        self
    }

    fn body(&self) -> Result<String> {
        let mut body = String::from("{\"vector\":");
        json::floats(&mut body, &self.vector)?;
        body.push_str(&format!(",\"top_k\":{}", self.top_k));
        if let Some(ef) = self.ef_search {
            body.push_str(&format!(",\"ef_search\":{ef}"));
        }
        if !self.tags.is_empty() {
            body.push_str(",\"tags\":");
            json::strings(&mut body, &self.tags);
        }
        body.push('}');
        Ok(body)
    }

    /// The nearest documents, best first.
    pub fn send(self) -> Result<Vec<Hit>> {
        let request = self.collection.request("POST", "/search", self.body(), |json| {
            let hit = |h: &Json| {
                Some(Hit { id: h.get("id")?.str()?.to_string(), score: h.get("score")?.number()? })
            };
            json.get("hits")?.items()?.iter().map(hit).collect::<Option<Vec<_>>>()
        });
        request.send()
    }
}

impl IntoFuture for Search {
    type Output = Result<Vec<Hit>>;
    type IntoFuture = BoxFuture<Vec<Hit>>;

    fn into_future(self) -> BoxFuture<Vec<Hit>> {
        Box::pin(task::Task::new(move || self.send()))
    }
}

/// Percent-encodes a path segment.
fn escape(segment: &str) -> String {
    let mut out = String::with_capacity(segment.len());
    for b in segment.bytes() {
        if b.is_ascii_alphanumeric() || b"-._~".contains(&b) {
            out.push(b as char);
        } else {
            out.push_str(&format!("%{b:02X}"));
        }
    }
    out
}

#[cfg(test)]
mod tests {
    #[test]
    fn escapes_path_segments() {
        assert_eq!(super::escape("a b/ü-1"), "a%20b%2F%C3%BC-1");
    }
}
