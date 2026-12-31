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

mod columns;
mod http;
mod json;
mod task;
mod value;

pub use columns::{
    Aggregate, Column, ColumnInfo, ColumnType, Filter, Match, RunningQuery, Stemmer, TextInfo,
    Tokenizer,
};
pub use value::{SparseVector, Value};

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
    /// Between the two, 1.25 bytes per value (server 1.10.0 or newer).
    Int10,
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
    LocalOne,
    LocalQuorum,
    EachQuorum,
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

names!(Metric {
    Cosine = "cosine",
    L2 = "l2",
    Dot = "dot",
    L1 = "l1",
    Hamming = "hamming",
    Jaccard = "jaccard"
});
names!(Consistency {
    One = "one", Quorum = "quorum", All = "all",
    LocalOne = "local_one", LocalQuorum = "local_quorum", EachQuorum = "each_quorum"
});
names!(Index { Hnsw = "hnsw", Ivf = "ivf", Flat = "flat" });
names!(Encoding {
    Float32 = "float32",
    Float16 = "float16",
    Int10 = "int10",
    Int8 = "int8",
    Binary = "binary",
    Bits = "bits"
});

/// A stored vector, or several named ones in `vectors`, with the values of its
/// columns.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Document {
    pub id: String,
    /// Empty if the document has named vectors, or none.
    pub vector: Vec<f32>,
    pub tags: Vec<String>,
    pub metadata: String,
    /// Microseconds; the newest write wins. `None` means now.
    pub timestamp: Option<i64>,
    pub vectors: BTreeMap<String, Vec<f32>>,
    /// The values by the name of the column. A stored document has only those with
    /// a value.
    pub columns: BTreeMap<String, Value>,
    /// How long to keep the document, see [`Document::ttl`]. Not reported.
    pub ttl: Option<Duration>,
    /// Only reported: when the document vanishes, in microseconds, if it does.
    pub expires_at: Option<i64>,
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

    /// For a collection that has only columns:
    /// `Document::with_columns("1").column("body", "Hello")`
    pub fn with_columns(id: impl Into<String>) -> Self {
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

    /// Sets the value of a column (server 1.9.0 or newer):
    /// `.column("title", "Lamp").column("price", 49.5)`
    pub fn column(mut self, name: impl Into<String>, value: impl Into<Value>) -> Self {
        self.columns.insert(name.into(), value.into());
        self
    }

    /// The document vanishes after this time, rounded up to whole seconds (server
    /// 1.9.0 or newer). Zero means never. Default what the collection says, see
    /// [`Settings::ttl`].
    pub fn ttl(mut self, ttl: Duration) -> Self {
        self.ttl = Some(ttl);
        self
    }

    fn write(&self, out: &mut String) -> Result<()> {
        out.push_str("{\"id\":");
        json::string(out, &self.id);
        if !self.vector.is_empty() {
            out.push_str(",\"vector\":");
            json::floats(out, &self.vector)?;
        }
        if !self.vectors.is_empty() {
            out.push_str(",\"vectors\":");
            json::object(out, &self.vectors, |out, v| json::floats(out, v))?;
        }
        if !self.columns.is_empty() {
            out.push_str(",\"columns\":");
            json::object(out, &self.columns, |out, value| value.write(out))?;
        }
        if let Some(ttl) = self.ttl {
            out.push_str(&format!(",\"ttl_seconds\":{}", whole_seconds(ttl)));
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
            columns: json.map("columns", |v| Some(Value::read(v)))?,
            ttl: None,
            expires_at: json.get("expires_at").and_then(Json::number),
        })
    }
}

/// Rounded up, because 0 would mean forever.
fn whole_seconds(ttl: Duration) -> u64 {
    ttl.as_secs().saturating_add((ttl.subsec_nanos() > 0).into())
}

/// A search result. A higher score is better for every metric.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Hit {
    pub id: String,
    pub score: f64,
    /// The score in each searched named vector that the document has, and in each
    /// column of a [`Match`]. That of an unnamed vector is under `vector`.
    pub scores: BTreeMap<String, f64>,
    /// The values asked for with [`Search::select`].
    pub columns: BTreeMap<String, Value>,
}

impl Hit {
    fn read(json: &Json) -> Option<Self> {
        Some(Self {
            id: json.get("id")?.str()?.to_string(),
            score: json.get("score")?.number()?,
            scores: json.map("scores", Json::number)?,
            columns: json.map("columns", |v| Some(Value::read(v)))?,
        })
    }

    fn read_all(json: &Json) -> Option<Vec<Self>> {
        json.get("hits")?.items()?.iter().map(Self::read).collect()
    }
}

/// Hits with the same value in a column, from [`Search::group_by`].
#[derive(Debug, Clone, Default, PartialEq)]
#[non_exhaustive]
pub struct Group {
    /// [`Value::Null`] for documents without one, and without
    /// [`Search::group_by`].
    pub value: Value,
    /// How many candidates are in the group. Not all of them are in `hits`, see
    /// [`Search::group_size`].
    pub count: u64,
    /// The numbers asked for with [`Search::aggregate`].
    pub aggregates: BTreeMap<String, Value>,
    /// The best of the group.
    pub hits: Vec<Hit>,
}

impl Group {
    fn read_all(json: &Json) -> Option<Vec<Self>> {
        // The hits are listed one group after the other.
        let mut hits = Hit::read_all(json)?.into_iter();
        let read = |group: &Json| {
            let size = group.get("hits")?.number()?;
            let group = Self {
                value: group.get("value").map_or(Value::Null, Value::read),
                count: group.get("count")?.number()?,
                aggregates: group.map("aggregates", |v| Some(Value::read(v)))?,
                hits: hits.by_ref().take(size).collect(),
            };
            (group.hits.len() == size).then_some(group)
        };
        json.get("groups")?.items()?.iter().map(read).collect()
    }
}

/// Settings of a collection, for [`CreateCollection::settings`] and
/// [`Collection::configure`]. Those not set keep their default or current value.
/// The server refuses to change those that are fixed once the collection exists.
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

    /// Documents vanish after this time, rounded up to whole seconds, unless they
    /// have a [`Document::ttl`] of their own (server 1.9.0 or newer). A change
    /// counts for new documents. Default zero: they stay.
    pub fn ttl(self, ttl: Duration) -> Self {
        self.set("ttl_seconds", whole_seconds(ttl))
    }

    /// Divides the documents into this many parts, which each find their own nodes
    /// in a cluster. Default 1, at most 64. Changing this starts a resize.
    pub fn virtual_nodes(self, parts: u32) -> Self {
        self.set("virtual_nodes", parts.into())
    }

    /// In a cluster, how many nodes have a copy (server 1.8.0 or newer). Default
    /// that of the server, normally 3. Fixed once the collection exists.
    pub fn datacenters(self, copies: &BTreeMap<String, u32>) -> Self {
        let mut out = String::from("{");
        for (i, (name, count)) in copies.iter().enumerate() {
            if i != 0 {
                out.push(',');
            }
            json::string(&mut out, name);
            out.push(':');
            out.push_str(&count.to_string());
        }
        out.push('}');
        self.set_json("datacenters", out)
    }

    /// The number of copies in a cluster.
    pub fn replication_factor(self, copies: u32) -> Self {
        self.set("replication_factor", copies.into())
    }

    /// In a cluster, how many copies a write waits for. Default
    /// [`Consistency::Quorum`]. Use [`Collection::with_consistency`] for
    /// individual requests.
    pub fn write_consistency(self, level: Consistency) -> Self {
        self.set_json("write_consistency", format!("\"{}\"", level.name()))
    }

    /// In a cluster, how many copies a read or a search asks. Default
    /// [`Consistency::Quorum`]. Use [`Collection::with_consistency`] for
    /// individual requests.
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
    /// The sum of all if the collection has named vectors, 0 if it has none.
    pub dimension: u32,
    /// [`Metric::Unknown`] if the collection has named vectors or none. The index and the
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
    pub columns: BTreeMap<String, ColumnInfo>,
    /// When documents without a [`Document::ttl`] vanish. Zero: they stay.
    pub ttl: Duration,
    /// See [`Settings::virtual_nodes`]. 0 if the server is older than 1.9.0.
    pub virtual_nodes: u32,
    /// Target part count while a resize is in progress.
    pub resizing_to: Option<u32>,
    /// Only in a cluster, as the rest: how many nodes have a copy.
    pub replication_factor: u32,
    pub datacenters: BTreeMap<String, u32>,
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
        let columns = json.map("columns", |c| Some(ColumnInfo::read(c)))?;
        let old = vectors.is_empty() && columns.is_empty() && json.get("index").is_none();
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
            columns,
            ttl: Duration::from_secs(number(json, "ttl_seconds")),
            virtual_nodes: number(json, "virtual_nodes"),
            resizing_to: json.get("resizing_to").and_then(Json::number),
            replication_factor: number(json, "replication_factor"),
            datacenters: json.map("datacenters", Json::number)?,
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
    pub datacenter: String,
    pub rack: String,
    pub state: String,
    pub voter: bool,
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
    pub epoch: u64,
    pub settled: bool,
}

impl Cluster {
    fn read(json: &Json) -> Option<Self> {
        let node = |json: &Json| ClusterNode {
            id: text(json, "id"),
            address: text(json, "address"),
            datacenter: text(json, "datacenter"),
            rack: text(json, "rack"),
            state: text(json, "state"),
            voter: flag(json, "voter"),
            up: flag(json, "up"),
            ready: flag(json, "ready"),
            error: text(json, "error"),
        };
        Some(Self {
            enabled: json.get("enabled")?.bool()?,
            node_id: text(json, "node_id"),
            epoch: number(json, "epoch"),
            settled: flag(json, "settled"),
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
    https: Arc<Vec<http::Http>>,
}

impl Client {
    fn call(&self, method: &str, path: &str, body: &[u8]) -> Result<String> {
        let mut last = None;
        for http in self.https.iter() {
            match http.call(method, path, body) {
                Ok(text) => return Ok(text),
                Err(Error::Transport(error)) => last = Some(error),
                Err(error) => return Err(error),
            }
        }
        Err(last.map(Error::Transport).unwrap_or_else(|| {
            Error::Invalid("the client has no URL".into())
        }))
    }
}

impl std::fmt::Debug for Client {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("aster_client::Client") // the API key stays out of logs
    }
}

/// Settings for a [`Client`], from [`Client::builder`].
#[derive(Clone)]
pub struct ClientBuilder {
    urls: Vec<String>,
    api_key: Option<String>,
    name: Option<String>,
    timeout: Duration,
}

impl ClientBuilder {
    /// Other addresses of the same server or cluster. The first URL given to
    /// [`Client::builder`] is used, and these are tried in order if a
    /// connection fails.
    pub fn urls<I, S>(mut self, urls: I) -> Self
    where
        I: IntoIterator<Item = S>,
        S: Into<String>,
    {
        self.urls.extend(urls.into_iter().map(Into::into));
        self
    }

    pub fn api_key(mut self, key: impl Into<String>) -> Self {
        self.api_key = Some(key.into());
        self
    }

    /// A name for this program, by which [`Client::queries_of`] and
    /// [`Client::stop_queries`] know its searches.
    pub fn name(mut self, name: impl Into<String>) -> Self {
        self.name = Some(name.into());
        self
    }

    /// Longest wait for the network to make progress. Default 30 seconds.
    pub fn timeout(mut self, timeout: Duration) -> Self {
        self.timeout = timeout;
        self
    }

    /// Fails if a URL cannot be used. Performs no I/O.
    pub fn build(self) -> Result<Client> {
        let mut https = Vec::with_capacity(self.urls.len());
        for url in &self.urls {
            https.push(http::Http::new(
                url,
                self.api_key.clone(),
                self.name.clone(),
                self.timeout,
            )?);
        }
        if https.is_empty() {
            return Err(Error::Invalid("the client has no URL".into()));
        }
        Ok(Client { https: Arc::new(https) })
    }
}

impl Client {
    /// For a server such as `http://127.0.0.1:8080`. Performs no I/O.
    pub fn new(url: &str) -> Result<Self> {
        Self::builder(url).build()
    }

    pub fn builder(url: impl Into<String>) -> ClientBuilder {
        let timeout = Duration::from_secs(30);
        ClientBuilder { urls: vec![url.into()], api_key: None, name: None, timeout }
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
            columns: BTreeMap::new(),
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
            columns: BTreeMap::new(),
        }
    }

    /// Creates a collection whose documents have only columns and no vectors
    /// (server 1.9.0 or newer), or returns the existing one of that name unchanged.
    /// It is searched with [`Collection::matching`].
    ///
    /// ```no_run
    /// # use aster_client::{Client, Column, ColumnType};
    /// # fn f(aster: Client) -> aster_client::Result<()> {
    /// let notes = aster
    ///     .create_collection_with_columns("notes")
    ///     .column("body", Column::new(ColumnType::Text).search())
    ///     .send()?;
    /// # Ok(())
    /// # }
    /// ```
    pub fn create_collection_with_columns(&self, name: &str) -> CreateCollection {
        self.create_collection_with_vectors(name)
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

    /// Starts removing a node. Force skips draining the node first.
    pub fn remove_node(&self, id: &str, force: bool) -> Request<()> {
        let query = if force { "?force=true" } else { "" };
        let path = format!("/v1/cluster/nodes/{}{query}", escape(id));
        Request::new(self, "DELETE", path, Ok(String::new()), |_| Some(()))
    }

    /// The searches that are running now, the longest first (server 1.9.0 or
    /// newer).
    pub fn queries(&self) -> Request<Vec<RunningQuery>> {
        self.list_queries("/v1/queries".into())
    }

    /// Those of the clients with this [name](ClientBuilder::name).
    pub fn queries_of(&self, client_name: &str) -> Request<Vec<RunningQuery>> {
        self.list_queries(format!("/v1/queries?client={}", escape(client_name)))
    }

    fn list_queries(&self, path: String) -> Request<Vec<RunningQuery>> {
        Request::new(self, "GET", path, Ok(String::new()), |json| {
            json.get("queries")?.items()?.iter().map(RunningQuery::read).collect()
        })
    }

    /// Stops one search, which then fails with status 499. Fails with status 404
    /// if it is not running.
    pub fn stop_query(&self, id: &str) -> Request<()> {
        let path = format!("/v1/queries/{}", escape(id));
        Request::new(self, "DELETE", path, Ok(String::new()), |_| Some(()))
    }

    /// Stops all searches of the clients with this [name](ClientBuilder::name).
    /// Returns how many.
    pub fn stop_queries(&self, client_name: &str) -> Request<u64> {
        let path = format!("/v1/queries?client={}", escape(client_name));
        Request::new(self, "DELETE", path, Ok(String::new()), |json| json.get("stopped")?.number())
    }

    /// Flushes every collection, for example before a shutdown. Returns how many.
    pub fn flush_all(&self) -> Request<u64> {
        Request::new(self, "POST", "/v1/admin/drain".into(), Ok(String::new()), |json| {
            json.get("collections_flushed")?.number()
        })
    }

    /// Raw Prometheus text from `/metrics`.
    pub fn metrics(&self) -> Request<String> {
        Request::text(self, "GET", "/metrics".into())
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
    text: Option<fn(String) -> T>,
}

impl Request<String> {
    fn text(client: &Client, method: &'static str, path: String) -> Self {
        Self {
            client: client.clone(),
            method,
            path,
            body: Ok(String::new()),
            parse: |_| None,
            missing: None,
            text: Some(|body| body),
        }
    }
}

impl<T> Request<T> {
    fn new(
        client: &Client,
        method: &'static str,
        path: String,
        body: Result<String>,
        parse: fn(&Json) -> Option<T>,
    ) -> Self {
        Self { client: client.clone(), method, path, body, parse, missing: None, text: None }
    }

    /// Sends the request and blocks until it is answered.
    pub fn send(self) -> Result<T> {
        let answer = self.client.call(self.method, &self.path, self.body?.as_bytes());
        let text = match (answer, self.missing) {
            (Err(Error::Server { status: 404, .. }), Some(missing)) => return Ok(missing()),
            (answer, _) => answer?,
        };
        if let Some(raw) = self.text {
            return Ok(raw(text));
        }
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

/// From [`Client::create_collection`],
/// [`Client::create_collection_with_vectors`] or
/// [`Client::create_collection_with_columns`].
#[must_use = "a request does nothing until it is sent or awaited"]
pub struct CreateCollection {
    collection: Collection,
    /// Without a dimension if there are named vectors or none.
    config: VectorConfig,
    vectors: BTreeMap<String, VectorConfig>,
    columns: BTreeMap<String, Column>,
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

    /// Adds a column (server 1.9.0 or newer):
    /// `.column("price", ColumnType::Float)`. See [`Column`] for full-text search.
    /// Columns are fixed once the collection exists.
    pub fn column(mut self, name: impl Into<String>, column: impl Into<Column>) -> Self {
        self.columns.insert(name.into(), column.into());
        self
    }

    /// `.settings(Settings::new().hnsw_m(32).max_vectors(1_000_000))`
    pub fn settings(mut self, settings: Settings) -> Self {
        self.config.settings = settings;
        self
    }

    fn body(&self) -> Result<String> {
        let mut parts = Vec::new();
        if !self.vectors.is_empty() {
            let mut vectors = String::from("\"vectors\":");
            json::object(&mut vectors, &self.vectors, |out, vector| {
                out.push_str(&format!("{{{}}}", vector.fields()));
                Ok(())
            })?;
            parts.push(vectors);
        }
        let fields = self.config.fields();
        if !fields.is_empty() {
            parts.push(fields);
        }
        if !self.columns.is_empty() {
            let mut columns = String::from("\"columns\":");
            json::object(&mut columns, &self.columns, |out, column| column.write(out))?;
            parts.push(columns);
        }
        Ok(format!("{{{}}}", parts.join(",")))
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
            Consistency::LocalOne => "?consistency=local_one",
            Consistency::LocalQuorum => "?consistency=local_quorum",
            Consistency::EachQuorum => "?consistency=each_quorum",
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
        self.start(Query { vector: Some(vector.into()), ..Default::default() })
    }

    /// Starts a search in a named vector (server 1.7.0 or newer). Add others with
    /// [`Search::vector`] to find what is near in all of them:
    /// `shop.search_in("title", title).vector("image", image)`
    pub fn search_in(&self, name: impl Into<String>, vector: impl Into<Vec<f32>>) -> Search {
        self.start(Query::default()).vector(name, vector)
    }

    /// Starts a search for documents near a stored one, which is not among the
    /// hits (server 1.7.0 or newer). It fails with status 404 if there is no such
    /// document.
    pub fn like(&self, id: impl Into<String>) -> Search {
        self.start(Query { like: Some(id.into()), ..Default::default() })
    }

    /// Starts a search for words or a sparse vector in a column, without vectors
    /// (server 1.9.0 or newer):
    /// `shop.matching(Match::text("title", "desk lamp"))`
    pub fn matching(&self, what: Match) -> Search {
        self.start(Query::default()).matching(what)
    }

    fn start(&self, query: Query) -> Search {
        Search { collection: self.clone(), query, read: Hit::read_all }
    }

    /// The configuration.
    pub fn info(&self) -> Request<CollectionInfo> {
        self.request("GET", "", Ok(String::new()), CollectionInfo::read)
    }

    /// Changes settings of the running collection and returns the new
    /// configuration (server 1.6.0 or newer). These can change: the limits,
    /// [`Settings::hnsw_ef_search`], [`Settings::ivf_probes`] and [`Settings::ttl`].
    /// Others fail with status 400.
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

/// What a [`Search`] asks for.
#[derive(Debug, Clone, Default)]
struct Query {
    vector: Option<Vec<f32>>,
    vectors: BTreeMap<String, Vec<f32>>,
    like: Option<String>,
    matches: Vec<Match>,
    fields: Vec<String>,
    top_k: Option<u32>,
    offset: Option<u32>,
    min_score: Option<f64>,
    ef_search: Option<u32>,
    probes: Option<u32>,
    tags: Vec<String>,
    fast_tags: bool,
    vector_weight: Option<f64>,
    weights: BTreeMap<String, f64>,
    fusion: Option<Fusion>,
    select: Vec<String>,
    candidates: Option<u32>,
    /// One of them must hold.
    filters: Option<Vec<Filter>>,
    sort: Vec<String>,
    group_by: Option<String>,
    group_size: Option<u32>,
    aggregates: BTreeMap<String, Aggregate>,
}

/// A search that has not been sent yet, from [`Collection::search`],
/// [`Collection::search_in`], [`Collection::like`] or [`Collection::matching`].
/// Clone it to send it more than once.
///
/// It finds a list of [`Hit`]s, or after [`Search::group_by`] or
/// [`Search::aggregate`] a list of [`Group`]s.
#[derive(Debug, Clone)]
#[must_use = "a search does nothing until it is sent or awaited"]
pub struct Search<T = Vec<Hit>> {
    collection: Collection,
    query: Query,
    read: fn(&Json) -> Option<T>,
}

impl Query {
    fn body(&self) -> Result<String> {
        let mut body = format!("{{\"top_k\":{}", self.top_k.unwrap_or(10));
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
        if !self.matches.is_empty() {
            body.push_str(",\"match\":");
            json::array(&mut body, &self.matches, |out, m| m.write(out))?;
        }
        let counts =
            [("offset", self.offset), ("ef_search", self.ef_search), ("probes", self.probes)];
        for (key, count) in counts {
            if let Some(count) = count {
                body.push_str(&format!(",\"{key}\":{count}"));
            }
        }
        for (key, value) in [("min_score", self.min_score), ("weight", self.vector_weight)] {
            if let Some(value) = value {
                body.push_str(&format!(",\"{key}\":"));
                json::float(&mut body, value)?;
            }
        }
        let lists = [("tags", &self.tags), ("fields", &self.fields), ("columns", &self.select)];
        for (key, names) in lists {
            if !names.is_empty() {
                body.push_str(&format!(",\"{key}\":"));
                json::strings(&mut body, names);
            }
        }
        if self.fast_tags {
            body.push_str(",\"fast_tags\":true");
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
        let refine = self.refine()?;
        if !refine.is_empty() {
            body.push_str(&format!(",\"refine\":{{{}}}", refine.join(",")));
        }
        body.push('}');
        Ok(body)
    }

    /// The members of `refine`.
    fn refine(&self) -> Result<Vec<String>> {
        let mut parts = Vec::new();
        let counts = [("candidates", self.candidates), ("group_size", self.group_size)];
        for (key, count) in counts {
            if let Some(count) = count {
                parts.push(format!("\"{key}\":{count}"));
            }
        }
        if let Some(filters) = &self.filters {
            // The server would take it for no condition at all.
            if filters.is_empty() {
                return Err(Error::Invalid("filter_any needs at least one filter".into()));
            }
            // One that is always true makes the others pointless.
            if !filters.iter().any(Filter::is_empty) {
                let mut part = String::from("\"where\":");
                json::array(&mut part, filters, |out, filter| filter.write(out))?;
                parts.push(part);
            }
        }
        if !self.sort.is_empty() {
            let mut part = String::from("\"sort\":");
            json::strings(&mut part, &self.sort);
            parts.push(part);
        }
        if let Some(column) = &self.group_by {
            let mut part = String::from("\"group_by\":");
            json::string(&mut part, column);
            parts.push(part);
        }
        if !self.aggregates.is_empty() {
            let mut part = String::from("\"aggregate\":");
            json::object(&mut part, &self.aggregates, |out, a| a.write(out))?;
            parts.push(part);
        }
        Ok(parts)
    }
}

impl<T> Search<T> {
    /// How many documents to return. Default 10.
    pub fn top_k(mut self, count: u32) -> Self {
        self.query.top_k = Some(count);
        self
    }

    /// Leaves out this many of the best, to get the next page.
    pub fn offset(mut self, count: u32) -> Self {
        self.query.offset = Some(count);
        self
    }

    /// Only documents that score at least this much.
    pub fn min_score(mut self, score: f64) -> Self {
        self.query.min_score = Some(score);
        self
    }

    /// Higher finds more of the true neighbours and takes longer.
    pub fn ef_search(mut self, ef: u32) -> Self {
        self.query.ef_search = Some(ef);
        self
    }

    /// Only documents with this tag, and all others given.
    pub fn tag(mut self, tag: impl Into<String>) -> Self {
        self.query.tags.push(tag.into());
        self
    }

    /// With [`Search::tag`]: may use the [`Index::Hnsw`] where that is faster (server
    /// 1.10.0 or newer). That is when many documents carry the tags. Like a search
    /// without tags it may then miss one; the default is exact.
    pub fn fast_tags(mut self) -> Self {
        self.query.fast_tags = true;
        self
    }

    /// Same as [`Search::ef_search`] for an [`Index::Ivf`]: how many lists to read.
    pub fn probes(mut self, lists: u32) -> Self {
        self.query.probes = Some(lists);
        self
    }

    /// Adds a named vector to search for, see [`Collection::search_in`].
    pub fn vector(mut self, name: impl Into<String>, values: impl Into<Vec<f32>>) -> Self {
        self.query.vectors.insert(name.into(), values.into());
        self
    }

    /// With [`Collection::like`]: compares only this named vector, and all others
    /// given. Default all that the document has.
    pub fn field(mut self, name: impl Into<String>) -> Self {
        self.query.fields.push(name.into());
        self
    }

    /// Adds a search for words or a sparse vector in a column, see
    /// [`Collection::matching`]. With a vector this finds both what means the same
    /// and what has the same words:
    /// `shop.search(vector).matching(Match::text("title", "lamp").weight(2.0))`
    pub fn matching(mut self, what: Match) -> Self {
        self.query.matches.push(what);
        self
    }

    /// How much an unnamed vector counts next to a [`Match`]. Default 1.
    pub fn vector_weight(mut self, weight: f64) -> Self {
        self.query.vector_weight = Some(weight);
        self
    }

    /// How much a named vector counts. Default 1. A [`Match`] has its own
    /// [`Match::weight`].
    pub fn weight(mut self, name: impl Into<String>, weight: f64) -> Self {
        self.query.weights.insert(name.into(), weight);
        self
    }

    /// How the scores in several vectors and columns become one. Default
    /// [`Fusion::Rank`].
    pub fn fusion(mut self, fusion: Fusion) -> Self {
        self.query.fusion = Some(fusion);
        self
    }

    /// Returns the values of these columns with the hits, `"*"` for all:
    /// `.select(["title", "price"])`
    pub fn select<S: Into<String>>(mut self, columns: impl IntoIterator<Item = S>) -> Self {
        self.query.select.extend(columns.into_iter().map(Into::into));
        self
    }

    /// Only documents with these values, and all other filters given. For
    /// conditions that most searches have, [tags](Search::tag) are faster.
    ///
    /// Filters, sorting, groups and aggregates work on the best candidates of a
    /// search, not on the whole collection. See [`Search::candidates`].
    pub fn filter(self, filter: Filter) -> Self {
        self.filter_any([filter])
    }

    /// Only documents for which one of these filters holds, and all other filters
    /// given.
    pub fn filter_any(mut self, filters: impl IntoIterator<Item = Filter>) -> Self {
        let any: Vec<Filter> = filters.into_iter().collect();
        self.query.filters = Some(match self.query.filters {
            Some(before) => before.iter().flat_map(|a| any.iter().map(|b| a.join(b))).collect(),
            None => any,
        });
        self
    }

    /// Orders by a column instead of the score, and those that are equal by the
    /// next one given. `"-price"` begins with the highest, `"score"` is the score.
    pub fn sort(mut self, column: impl Into<String>) -> Self {
        self.query.sort.push(column.into());
        self
    }

    /// How many of the best documents to filter, sort and group, up to 10,000. By
    /// default the server looks further until enough remain.
    pub fn candidates(mut self, count: u32) -> Self {
        self.query.candidates = Some(count);
        self
    }

    /// Finds the best document of each value in this column, as a list of
    /// [`Group`]s. [`Search::top_k`] and [`Search::offset`] then count groups.
    ///
    /// ```no_run
    /// # use aster_client::{Aggregate, Collection};
    /// # fn f(shop: Collection, vector: Vec<f32>) -> aster_client::Result<()> {
    /// let cheapest = Aggregate::min("price");
    /// for group in shop.search(vector).group_by("brand").aggregate("cheapest", cheapest).send()? {
    ///     println!("{:?} {:?} {}", group.value, group.aggregates["cheapest"], group.hits[0].id);
    /// }
    /// # Ok(())
    /// # }
    /// ```
    pub fn group_by(mut self, column: impl Into<String>) -> Search<Vec<Group>> {
        self.query.group_by = Some(column.into());
        self.grouped()
    }

    /// How many documents of each group to return. Default 1.
    pub fn group_size(mut self, count: u32) -> Self {
        self.query.group_size = Some(count);
        self
    }

    /// Adds a number about each group under this name. Without
    /// [`Search::group_by`] there is one [`Group`] with all hits.
    pub fn aggregate(mut self, name: impl Into<String>, what: Aggregate) -> Search<Vec<Group>> {
        self.query.aggregates.insert(name.into(), what);
        self.grouped()
    }

    fn grouped(self) -> Search<Vec<Group>> {
        Search { collection: self.collection, query: self.query, read: Group::read_all }
    }

    /// Sends the search and blocks until it is answered. Returns the best first.
    pub fn send(self) -> Result<T> {
        let path = format!("/search{}", self.collection.query);
        self.collection.request("POST", &path, self.query.body(), self.read).send()
    }
}

impl<T: Send + 'static> IntoFuture for Search<T> {
    type Output = Result<T>;
    type IntoFuture = BoxFuture<T>;

    fn into_future(self) -> BoxFuture<T> {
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
        assert_eq!(col.search([1.0]).query.body().unwrap(), r#"{"top_k":10,"vector":[1]}"#);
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
    fn writes_columns_and_refines() {
        let client = Client::new("http://x").unwrap();
        let title = Column::new(ColumnType::String).k1(1.5).stopwords(["_english_", "a\"b"]);
        let texts = client.create_collection_with_columns("c").column("title", title);
        assert_eq!(
            texts.column("n", ColumnType::Int).body().unwrap(),
            r#"{"columns":{"n":{"type":"int"},"title":{"type":"string","k1":1.5,"search":true,"stopwords":["_english_","a\"b"]}}}"#
        );
        let mut out = String::new();
        let doc = Document::with_columns("a").column("n", None::<i64>);
        doc.ttl(Duration::from_millis(1001)).write(&mut out).unwrap();
        assert_eq!(out, r#"{"id":"a","columns":{"n":null},"ttl_seconds":2,"tags":[],"metadata":""}"#);

        let col = client.collection("c");
        let refine = |search: Search| search.query.refine().map(|parts| parts.join(","));
        let (a, b) = (Filter::new().gt("n", 1), Filter::new().is_null("m"));
        let both = col.search([1.0]).filter(a.clone().lt("n", 5)).filter_any([a, b]);
        assert_eq!(
            refine(both.clone()).unwrap(),
            r#""where":[{"n":{"gt":1,"lt":5,"gt":1}},{"m":null,"n":{"gt":1,"lt":5}}]"#
        );
        assert_eq!(refine(col.search([1.0]).filter(Filter::new())).unwrap(), "");
        assert!(refine(both.filter_any([])).is_err());
        assert!(refine(col.search([1.0]).filter(Filter::new().eq("n", f64::NAN))).is_err());
    }

    #[test]
    fn reads_groups() {
        let read = |text| Group::read_all(&json::parse(text).unwrap());
        let groups = read(
            r#"{"hits":[{"id":"a","score":1},{"id":"b","score":1},{"id":"c","score":0}],
                "groups":[{"value":"x","hits":2,"count":5},{"value":null,"hits":1,"count":1}]}"#,
        )
        .unwrap();
        assert_eq!((groups[0].hits.len(), groups[0].count), (2, 5));
        assert_eq!((groups[1].hits[0].id.as_str(), &groups[1].value), ("c", &Value::Null));
        assert_eq!(read(r#"{"hits":[],"groups":[{"hits":1,"count":1}]}"#), None);
        assert_eq!(read(r#"{"hits":[],"groups":[]}"#), Some(Vec::new()));
    }

    #[test]
    fn escapes_path_segments() {
        assert_eq!(escape("a b/ü-1"), "a%20b%2F%C3%BC-1");
    }
}
