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
use std::collections::BTreeMap;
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

/// How vectors are compared.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Metric {
    #[default]
    Cosine,
    /// Euclidean distance.
    L2,
    Dot,
    /// Sum of absolute differences.
    L1,
    /// Differing bits, for vectors of only 0 and 1.
    Hamming,
    /// Shared bits, for vectors of only 0 and 1.
    Jaccard,
    /// Only reported: a metric this version does not know, or a collection with
    /// named vectors, which have their own.
    Unknown,
}

/// How vectors are searched.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Index {
    /// A graph: the fastest.
    #[default]
    Hnsw,
    /// Groups of vectors: takes the least memory and is quick to build.
    Ivf,
    /// Reads every vector: exact.
    Flat,
    /// Only reported, as [`Metric::Unknown`].
    Unknown,
}

/// How vectors are stored. Smaller ones are less precise.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Encoding {
    /// Exact.
    #[default]
    Float32,
    Float16,
    Int8,
    /// One bit per value.
    Binary,
    /// Only reported: what [`Metric::Hamming`] and [`Metric::Jaccard`] use.
    Bits,
    /// Only reported, as [`Metric::Unknown`].
    Unknown,
}

/// How many replicas in a cluster a request waits for.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Consistency {
    One,
    /// More than half of them.
    #[default]
    Quorum,
    All,
    /// Only reported: by a server that is not in a cluster, or as
    /// [`Metric::Unknown`].
    Unknown,
}

/// How the scores in several named vectors become one.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Fusion {
    /// By the position a document has in each vector.
    #[default]
    Rank,
    /// By the weighted mean of its scores.
    Score,
}

/// The names that the server has for the variants of an enum.
macro_rules! names {
    ($type:ident { $($variant:ident = $name:literal),* }) => {
        impl $type {
            fn name(self) -> &'static str {
                match self {
                    $($type::$variant => $name,)*
                    $type::Unknown => "unknown",
                }
            }

            fn read(json: Option<&Json>) -> Self {
                match json.and_then(Json::str) {
                    $(Some($name) => $type::$variant,)*
                    _ => $type::Unknown,
                }
            }
        }
    };
}

names!(Metric {
    Cosine = "cosine",
    L2 = "l2",
    Dot = "dot",
    L1 = "l1",
    Hamming = "hamming",
    Jaccard = "jaccard"
});
names!(Consistency { One = "one", Quorum = "quorum", All = "all" });
names!(Index { Hnsw = "hnsw", Ivf = "ivf", Flat = "flat" });
names!(Encoding {
    Float32 = "float32",
    Float16 = "float16",
    Int8 = "int8",
    Binary = "binary",
    Bits = "bits"
});

/// A stored vector, or several named ones in `vectors`.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Document {
    pub id: String,
    /// Empty if the document has named vectors.
    pub vector: Vec<f32>,
    pub tags: Vec<String>,
    pub metadata: String,
    /// Microseconds; the newest write wins. `None` means now.
    pub timestamp: Option<i64>,
    pub vectors: BTreeMap<String, Vec<f32>>,
}

impl Document {
    pub fn new(id: impl Into<String>, vector: impl Into<Vec<f32>>) -> Self {
        Self { id: id.into(), vector: vector.into(), ..Default::default() }
    }

    /// For a collection with named vectors:
    /// `Document::with_vectors("sku-1").vector("title", title).vector("image", image)`
    pub fn with_vectors(id: impl Into<String>) -> Self {
        Self { id: id.into(), ..Default::default() }
    }

    /// Adds a named vector.
    pub fn vector(mut self, name: impl Into<String>, values: impl Into<Vec<f32>>) -> Self {
        self.vectors.insert(name.into(), values.into());
        self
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
        // The server refuses a document with both.
        if !self.vector.is_empty() || self.vectors.is_empty() {
            out.push_str(",\"vector\":");
            json::floats(out, &self.vector)?;
        }
        if !self.vectors.is_empty() {
            out.push_str(",\"vectors\":");
            json::object(out, &self.vectors, |out, v| json::floats(out, v))?;
        }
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
            vector: json.get("vector").map_or(Some(Vec::new()), Json::numbers)?,
            tags: match json.get("tags") {
                Some(tags) => {
                    tags.items()?.iter().map(|t| t.str().map(str::to_string)).collect::<Option<_>>()?
                }
                None => Vec::new(),
            },
            metadata: json.get("metadata").and_then(Json::str).unwrap_or_default().to_string(),
            timestamp: json.get("timestamp").and_then(Json::number),
            vectors: json.map("vectors", Json::numbers)?,
        })
    }
}

/// A search result. A higher score is better for every metric.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Hit {
    pub id: String,
    pub score: f64,
    /// The score in each searched named vector that the document has.
    pub scores: BTreeMap<String, f64>,
}

/// Settings of a collection, for [`CreateCollection::settings`] and
/// [`Collection::configure`]. Those not set keep their default or current value.
///
/// Limits default to 0, which means unlimited. Requests over a limit fail with
/// status 429.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
#[must_use]
pub struct Settings(Vec<(&'static str, String)>); // with the JSON of the value

impl Settings {
    pub fn new() -> Self {
        Self::default()
    }

    fn set(self, name: &'static str, value: u64) -> Self {
        self.set_json(name, value.to_string())
    }

    fn set_json(mut self, name: &'static str, value: String) -> Self {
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

    /// Groups that an [`Index::Ivf`] has per segment. Default the square root of
    /// the number of vectors. Fixed once the collection exists.
    pub fn ivf_lists(self, lists: u32) -> Self {
        self.set("ivf_lists", lists.into())
    }

    /// [`Search::probes`] of searches that give none. Default a tenth of the
    /// lists, at least 8.
    pub fn ivf_probes(self, lists: u32) -> Self {
        self.set("ivf_probes", lists.into())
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

    /// In a cluster, how many nodes have a copy (server 1.8.0 or newer). Default
    /// that of the server, normally 3. A change moves the data in the background.
    pub fn replication_factor(self, copies: u32) -> Self {
        self.set("replication_factor", copies.into())
    }

    /// In a cluster, how many copies a write waits for. Default
    /// [`Consistency::Quorum`].
    pub fn write_consistency(self, level: Consistency) -> Self {
        self.set_json("write_consistency", format!("\"{}\"", level.name()))
    }

    /// In a cluster, how many copies a read or a search asks. Default
    /// [`Consistency::Quorum`].
    pub fn read_consistency(self, level: Consistency) -> Self {
        self.set_json("read_consistency", format!("\"{}\"", level.name()))
    }

    fn fields(&self) -> String {
        let fields: Vec<_> = self.0.iter().map(|(n, v)| format!("\"{n}\":{v}")).collect();
        fields.join(",")
    }
}

/// A named vector of a new collection, for [`CreateCollection::vector`]. Without
/// HNSW and IVF settings of its own it has those of the collection.
#[derive(Debug, Clone, PartialEq, Eq)]
#[must_use]
pub struct VectorConfig {
    dimension: Option<u32>,
    metric: Option<Metric>,
    index: Option<Index>,
    encoding: Option<Encoding>,
    settings: Settings,
}

impl VectorConfig {
    pub fn new(dimension: u32) -> Self {
        Self {
            dimension: Some(dimension),
            metric: None,
            index: None,
            encoding: None,
            settings: Settings::new(),
        }
    }

    /// Default [`Metric::Cosine`].
    pub fn metric(mut self, metric: Metric) -> Self {
        self.metric = Some(metric);
        self
    }

    /// Default [`Index::Hnsw`].
    pub fn index(mut self, index: Index) -> Self {
        self.index = Some(index);
        self
    }

    /// Default [`Encoding::Float32`].
    pub fn encoding(mut self, encoding: Encoding) -> Self {
        self.encoding = Some(encoding);
        self
    }

    /// See [`Settings::hnsw_m`].
    pub fn hnsw_m(mut self, links: u32) -> Self {
        self.settings = self.settings.hnsw_m(links);
        self
    }

    /// See [`Settings::hnsw_ef_construction`].
    pub fn hnsw_ef_construction(mut self, ef: u32) -> Self {
        self.settings = self.settings.hnsw_ef_construction(ef);
        self
    }

    /// See [`Settings::hnsw_ef_search`].
    pub fn hnsw_ef_search(mut self, ef: u32) -> Self {
        self.settings = self.settings.hnsw_ef_search(ef);
        self
    }

    /// See [`Settings::ivf_lists`].
    pub fn ivf_lists(mut self, lists: u32) -> Self {
        self.settings = self.settings.ivf_lists(lists);
        self
    }

    /// See [`Settings::ivf_probes`].
    pub fn ivf_probes(mut self, lists: u32) -> Self {
        self.settings = self.settings.ivf_probes(lists);
        self
    }

    fn fields(&self) -> String {
        let mut fields = Vec::new();
        if let Some(dimension) = self.dimension {
            fields.push(format!("\"dimension\":{dimension}"));
        }
        let names = [
            ("metric", self.metric.map(Metric::name)),
            ("index", self.index.map(Index::name)),
            ("encoding", self.encoding.map(Encoding::name)),
        ];
        for (key, name) in names {
            if let Some(name) = name {
                fields.push(format!("\"{key}\":\"{name}\""));
            }
        }
        if !self.settings.0.is_empty() {
            fields.push(self.settings.fields());
        }
        fields.join(",")
    }
}

/// The configuration of a named vector. Settings of an index it does not have,
/// and IVF settings left to the server, are 0.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct VectorInfo {
    pub dimension: u32,
    pub metric: Metric,
    pub index: Index,
    pub encoding: Encoding,
    pub hnsw_m: u32,
    pub hnsw_ef_construction: u32,
    pub hnsw_ef_search: u32,
    pub ivf_lists: u32,
    pub ivf_probes: u32,
}

impl VectorInfo {
    fn read(json: &Json) -> Self {
        Self {
            dimension: number(json, "dimension"),
            metric: Metric::read(json.get("metric")),
            index: Index::read(json.get("index")),
            encoding: Encoding::read(json.get("encoding")),
            hnsw_m: number(json, "hnsw_m"),
            hnsw_ef_construction: number(json, "hnsw_ef_construction"),
            hnsw_ef_search: number(json, "hnsw_ef_search"),
            ivf_lists: number(json, "ivf_lists"),
            ivf_probes: number(json, "ivf_probes"),
        }
    }
}

/// The configuration of a collection. A limit of 0 means unlimited. Aster Cloud
/// and servers before 1.6.0 do not report the settings, which are then 0.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct CollectionInfo {
    pub name: String,
    /// The sum of all if the collection has named vectors.
    pub dimension: u32,
    /// [`Metric::Unknown`] if the collection has named vectors. The index and the
    /// encoding are unknown then too, and their settings 0: see `vectors`.
    pub metric: Metric,
    pub index: Index,
    pub encoding: Encoding,
    pub hnsw_m: u32,
    pub hnsw_ef_construction: u32,
    pub hnsw_ef_search: u32,
    pub max_vectors: u64,
    pub memory_budget_bytes: u64,
    pub max_qps: u32,
    pub storage_quota_bytes: u64,
    /// 0 if left to the server.
    pub ivf_lists: u32,
    /// 0 if left to the server.
    pub ivf_probes: u32,
    /// The named vectors, if the collection has them.
    pub vectors: BTreeMap<String, VectorInfo>,
    /// Only in a cluster, as the rest: how many nodes have a copy.
    pub replication_factor: u32,
    pub write_consistency: Consistency,
    pub read_consistency: Consistency,
    /// The nodes that have a copy.
    pub replicas: Vec<String>,
    /// Whether copies are being moved to other nodes.
    pub moving: bool,
}

impl CollectionInfo {
    fn read(json: &Json) -> Option<Self> {
        let vectors = json.map("vectors", |v| Some(VectorInfo::read(v)))?;
        // Servers before 1.7.0 have one index and one encoding, and do not tell.
        let old = vectors.is_empty() && json.get("index").is_none();
        Some(Self {
            name: json.get("name")?.str()?.to_string(),
            dimension: number(json, "dimension"),
            metric: Metric::read(json.get("metric")),
            index: if old { Index::Hnsw } else { Index::read(json.get("index")) },
            encoding: if old { Encoding::Float32 } else { Encoding::read(json.get("encoding")) },
            hnsw_m: number(json, "hnsw_m"),
            hnsw_ef_construction: number(json, "hnsw_ef_construction"),
            hnsw_ef_search: number(json, "hnsw_ef_search"),
            max_vectors: number(json, "max_vectors"),
            memory_budget_bytes: number(json, "memory_budget_bytes"),
            max_qps: number(json, "max_qps"),
            storage_quota_bytes: number(json, "storage_quota_bytes"),
            ivf_lists: number(json, "ivf_lists"),
            ivf_probes: number(json, "ivf_probes"),
            vectors,
            replication_factor: number(json, "replication_factor"),
            write_consistency: Consistency::read(json.get("write_consistency")),
            read_consistency: Consistency::read(json.get("read_consistency")),
            replicas: json.get("replicas").and_then(Json::items).map_or(Vec::new(), |names| {
                names.iter().filter_map(Json::str).map(str::to_string).collect()
            }),
            moving: flag(json, "moving"),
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

/// A node of a cluster, as the node that was asked sees it.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct ClusterNode {
    pub id: String,
    pub address: String,
    pub up: bool,
    /// Whether it takes requests.
    pub ready: bool,
    /// What is wrong, or empty.
    pub error: String,
}

/// The state of a cluster. A single server is not `enabled` and has no nodes.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct Cluster {
    pub enabled: bool,
    /// The node that answered.
    pub node_id: String,
    pub nodes: Vec<ClusterNode>,
}

impl Cluster {
    fn read(json: &Json) -> Option<Self> {
        let node = |json: &Json| ClusterNode {
            id: text(json, "id"),
            address: text(json, "address"),
            up: flag(json, "up"),
            ready: flag(json, "ready"),
            error: text(json, "error"),
        };
        Some(Self {
            enabled: json.get("enabled")?.bool()?,
            node_id: text(json, "node_id"),
            nodes: json
                .get("nodes")
                .and_then(Json::items)
                .map_or(Vec::new(), |nodes| nodes.iter().map(node).collect()),
        })
    }
}

fn flag(json: &Json, key: &str) -> bool {
    json.get(key).and_then(Json::bool).unwrap_or(false)
}

fn text(json: &Json, key: &str) -> String {
    json.get(key).and_then(Json::str).unwrap_or_default().to_string()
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
            config: VectorConfig::new(dimension).metric(Metric::Cosine),
            vectors: BTreeMap::new(),
        }
    }

    /// Creates a collection whose documents have several named vectors (server
    /// 1.7.0 or newer), or returns the existing one of that name unchanged.
    ///
    /// ```no_run
    /// # use aster_client::{Client, Encoding, Index, Metric, VectorConfig};
    /// # fn f(aster: Client) -> aster_client::Result<()> {
    /// let image = VectorConfig::new(512).metric(Metric::L2).index(Index::Ivf);
    /// let shop = aster
    ///     .create_collection_with_vectors("shop")
    ///     .vector("title", VectorConfig::new(384))
    ///     .vector("image", image.encoding(Encoding::Int8))
    ///     .send()?;
    /// # Ok(())
    /// # }
    /// ```
    pub fn create_collection_with_vectors(&self, name: &str) -> CreateCollection {
        CreateCollection {
            collection: self.collection(name),
            config: VectorConfig { dimension: None, ..VectorConfig::new(0) },
            vectors: BTreeMap::new(),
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

    /// The nodes of the cluster and their state (server 1.8.0 or newer).
    pub fn cluster(&self) -> Request<Cluster> {
        Request::new(self, "GET", "/v1/cluster".into(), Ok(String::new()), Cluster::read)
    }

    /// Flushes every collection, for example before a shutdown. Returns how many.
    pub fn flush_all(&self) -> Request<u64> {
        Request::new(self, "POST", "/v1/admin/drain".into(), Ok(String::new()), |json| {
            json.get("collections_flushed")?.number()
        })
    }

    /// A handle; performs no I/O.
    pub fn collection(&self, name: &str) -> Collection {
        Collection {
            client: self.clone(),
            path: format!("/v1/collections/{}", escape(name)),
            query: "",
        }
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

/// From [`Client::create_collection`] or
/// [`Client::create_collection_with_vectors`].
#[must_use = "a request does nothing until it is sent or awaited"]
pub struct CreateCollection {
    collection: Collection,
    /// Without a dimension if there are named vectors.
    config: VectorConfig,
    vectors: BTreeMap<String, VectorConfig>,
}

impl CreateCollection {
    /// Default [`Metric::Cosine`].
    pub fn metric(mut self, metric: Metric) -> Self {
        self.config = self.config.metric(metric);
        self
    }

    /// Default [`Index::Hnsw`].
    pub fn index(mut self, index: Index) -> Self {
        self.config = self.config.index(index);
        self
    }

    /// Default [`Encoding::Float32`].
    pub fn encoding(mut self, encoding: Encoding) -> Self {
        self.config = self.config.encoding(encoding);
        self
    }

    /// Adds a named vector, which has its own metric, index and encoding. Only
    /// after [`Client::create_collection_with_vectors`].
    pub fn vector(mut self, name: impl Into<String>, config: VectorConfig) -> Self {
        self.vectors.insert(name.into(), config);
        self
    }

    /// `.settings(Settings::new().hnsw_m(32).max_vectors(1_000_000))`
    pub fn settings(mut self, settings: Settings) -> Self {
        self.config.settings = settings;
        self
    }

    fn body(&self) -> Result<String> {
        let mut body = String::from("{");
        if !self.vectors.is_empty() {
            body.push_str("\"vectors\":");
            json::object(&mut body, &self.vectors, |out, vector| {
                out.push_str(&format!("{{{}}}", vector.fields()));
                Ok(())
            })?;
        }
        let fields = self.config.fields();
        if !self.vectors.is_empty() && !fields.is_empty() {
            body.push(',');
        }
        body.push_str(&fields);
        body.push('}');
        Ok(body)
    }

    pub fn send(self) -> Result<Collection> {
        self.collection.request("PUT", "", self.body(), |_| Some(())).send()?;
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
    /// For requests about documents.
    query: &'static str,
}

impl Collection {
    /// The same collection, whose reads, writes and searches wait for this many
    /// replicas, whatever it is set to (server 1.8.0 or newer):
    /// `products.with_consistency(Consistency::All).get("sku-1")`
    pub fn with_consistency(&self, level: Consistency) -> Self {
        let query = match level {
            Consistency::One => "?consistency=one",
            Consistency::Quorum => "?consistency=quorum",
            Consistency::All => "?consistency=all",
            Consistency::Unknown => "",
        };
        Self { query, ..self.clone() }
    }

    fn doc(&self, id: &str) -> String {
        format!("/docs/{}{}", escape(id), self.query)
    }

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
        self.request("PUT", &self.doc(&document.id), written, |_| Some(()))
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
        self.request("POST", &format!("/docs{}", self.query), write(), |_| Some(()))
    }

    /// The document, or `None` if there is none.
    pub fn get(&self, id: &str) -> Request<Option<Document>> {
        let mut request =
            self.request("GET", &self.doc(id), Ok(String::new()), |json| Document::read(json).map(Some));
        request.missing = Some(|| None);
        request
    }

    pub fn delete(&self, id: &str) -> Request<()> {
        self.request("DELETE", &self.doc(id), Ok(String::new()), |_| Some(()))
    }

    /// Starts a search for the nearest documents.
    pub fn search(&self, vector: impl Into<Vec<f32>>) -> Search {
        Search { vector: Some(vector.into()), ..self.new_search() }
    }

    /// Starts a search in a named vector (server 1.7.0 or newer). Add others with
    /// [`Search::vector`] to find what is near in all of them:
    /// `shop.search_in("title", title).vector("image", image)`
    pub fn search_in(&self, name: impl Into<String>, vector: impl Into<Vec<f32>>) -> Search {
        self.new_search().vector(name, vector)
    }

    /// Starts a search for documents near a stored one, which is not among the
    /// hits (server 1.7.0 or newer). It fails with status 404 if there is no such
    /// document.
    pub fn like(&self, id: impl Into<String>) -> Search {
        Search { like: Some(id.into()), ..self.new_search() }
    }

    fn new_search(&self) -> Search {
        Search {
            collection: self.clone(),
            vector: None,
            vectors: BTreeMap::new(),
            like: None,
            fields: Vec::new(),
            top_k: 10,
            offset: None,
            min_score: None,
            ef_search: None,
            probes: None,
            tags: Vec::new(),
            weights: BTreeMap::new(),
            fusion: None,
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

/// A search that has not been sent yet, from [`Collection::search`],
/// [`Collection::search_in`] or [`Collection::like`]. Clone it to send it more
/// than once.
#[derive(Debug, Clone)]
#[must_use = "a search does nothing until it is sent or awaited"]
pub struct Search {
    collection: Collection,
    vector: Option<Vec<f32>>,
    vectors: BTreeMap<String, Vec<f32>>,
    like: Option<String>,
    fields: Vec<String>,
    top_k: u32,
    offset: Option<u32>,
    min_score: Option<f64>,
    ef_search: Option<u32>,
    probes: Option<u32>,
    tags: Vec<String>,
    weights: BTreeMap<String, f64>,
    fusion: Option<Fusion>,
}

impl Search {
    /// How many documents to return. Default 10.
    pub fn top_k(mut self, count: u32) -> Self {
        self.top_k = count;
        self
    }

    /// Leaves out this many of the best, to get the next page.
    pub fn offset(mut self, count: u32) -> Self {
        self.offset = Some(count);
        self
    }

    /// Only documents that score at least this much.
    pub fn min_score(mut self, score: f64) -> Self {
        self.min_score = Some(score);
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

    /// Same as [`Search::ef_search`] for an [`Index::Ivf`]: how many lists to read.
    pub fn probes(mut self, lists: u32) -> Self {
        self.probes = Some(lists);
        self
    }

    /// Adds a named vector to search for, see [`Collection::search_in`].
    pub fn vector(mut self, name: impl Into<String>, values: impl Into<Vec<f32>>) -> Self {
        self.vectors.insert(name.into(), values.into());
        self
    }

    /// With [`Collection::like`]: compares only this named vector, and all others
    /// given. Default all that the document has.
    pub fn field(mut self, name: impl Into<String>) -> Self {
        self.fields.push(name.into());
        self
    }

    /// How much a named vector counts. Default 1.
    pub fn weight(mut self, name: impl Into<String>, weight: f64) -> Self {
        self.weights.insert(name.into(), weight);
        self
    }

    /// How the scores in several named vectors become one. Default
    /// [`Fusion::Rank`].
    pub fn fusion(mut self, fusion: Fusion) -> Self {
        self.fusion = Some(fusion);
        self
    }

    fn body(&self) -> Result<String> {
        let mut body = format!("{{\"top_k\":{}", self.top_k);
        if let Some(vector) = &self.vector {
            body.push_str(",\"vector\":");
            json::floats(&mut body, vector)?;
        }
        if !self.vectors.is_empty() {
            body.push_str(",\"vectors\":");
            json::object(&mut body, &self.vectors, |out, v| json::floats(out, v))?;
        }
        if let Some(id) = &self.like {
            body.push_str(",\"like\":");
            json::string(&mut body, id);
        }
        let counts =
            [("offset", self.offset), ("ef_search", self.ef_search), ("probes", self.probes)];
        for (key, count) in counts {
            if let Some(count) = count {
                body.push_str(&format!(",\"{key}\":{count}"));
            }
        }
        if let Some(score) = self.min_score {
            body.push_str(",\"min_score\":");
            json::float(&mut body, score)?;
        }
        for (key, names) in [("tags", &self.tags), ("fields", &self.fields)] {
            if !names.is_empty() {
                body.push_str(&format!(",\"{key}\":"));
                json::strings(&mut body, names);
            }
        }
        if !self.weights.is_empty() {
            body.push_str(",\"weights\":");
            json::object(&mut body, &self.weights, |out, weight| json::float(out, *weight))?;
        }
        if let Some(fusion) = self.fusion {
            let name = match fusion {
                Fusion::Rank => "rank",
                Fusion::Score => "score",
            };
            body.push_str(&format!(",\"fusion\":\"{name}\""));
        }
        body.push('}');
        Ok(body)
    }

    /// The nearest documents, best first.
    pub fn send(self) -> Result<Vec<Hit>> {
        let path = format!("/search{}", self.collection.query);
        let request = self.collection.request("POST", &path, self.body(), |json| {
            let hit = |h: &Json| {
                Some(Hit {
                    id: h.get("id")?.str()?.to_string(),
                    score: h.get("score")?.number()?,
                    scores: h.map("scores", Json::number)?,
                })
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
    use super::*;

    #[test]
    fn reads_what_other_servers_report() {
        let read = |text| CollectionInfo::read(&json::parse(text).unwrap()).unwrap();
        let old = read(r#"{"name":"a","dimension":2,"metric":"l2"}"#);
        assert_eq!((old.metric, old.index), (Metric::L2, Index::Hnsw));
        assert_eq!((old.encoding, old.hnsw_m), (Encoding::Float32, 0));
        let new = read(r#"{"name":"b","metric":"x","index":"y","encoding":"z"}"#);
        assert_eq!((new.metric, new.index), (Metric::Unknown, Index::Unknown));
        assert_eq!((new.encoding, new.dimension), (Encoding::Unknown, 0));
        let named = read(r#"{"name":"c","vectors":{"t":{"metric":"x"}}}"#);
        assert_eq!((named.index, named.vectors["t"].metric), (Index::Unknown, Metric::Unknown));
    }

    #[test]
    fn sends_only_what_is_set() {
        let client = Client::new("http://x").unwrap();
        let col = client.collection("c");
        assert_eq!(col.search([1.0]).body().unwrap(), r#"{"top_k":10,"vector":[1]}"#);
        assert_eq!(
            client.create_collection("c", 2).body().unwrap(),
            r#"{"dimension":2,"metric":"cosine"}"#
        );
        let named = client.create_collection_with_vectors("c");
        assert_eq!(
            named.vector("t", VectorConfig::new(2).hnsw_m(8)).body().unwrap(),
            r#"{"vectors":{"t":{"dimension":2,"hnsw_m":8}}}"#
        );
    }

    #[test]
    fn escapes_path_segments() {
        assert_eq!(escape("a b/ü-1"), "a%20b%2F%C3%BC-1");
    }
}
