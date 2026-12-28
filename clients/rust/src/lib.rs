//! Blocking client for the Aster vector database. Talks to `aster serve` over
//! its HTTP JSON API.
//!
//! ```no_run
//! use aster_client::{Client, Document, Metric, SearchOptions};
//!
//! # fn main() -> Result<(), aster_client::Error> {
//! let client = Client::new("http://127.0.0.1:8080");
//! let products = client.create_collection("products", 3, Metric::Cosine)?;
//! products.upsert(&Document::new("doc-1", vec![0.1, 0.2, 0.3]))?;
//! let hits = products.search(&[0.1, 0.2, 0.3], &SearchOptions::default())?;
//! # Ok(())
//! # }
//! ```

use serde::{de::DeserializeOwned, Deserialize, Serialize};
use std::time::Duration;

#[derive(Debug)]
pub enum Error {
    /// An error response from the server.
    Server { status: u16, message: String },
    /// The request did not complete, or the answer was not understood.
    Transport(ureq::Error),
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
        }
    }
}

impl std::error::Error for Error {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Error::Server { .. } => None,
            Error::Transport(e) => Some(e),
        }
    }
}

impl From<ureq::Error> for Error {
    fn from(e: ureq::Error) -> Self {
        Error::Transport(e)
    }
}

pub type Result<T> = std::result::Result<T, Error>;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
#[serde(rename_all = "lowercase")]
pub enum Metric {
    Cosine,
    L2,
    Dot,
}

/// A stored vector.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct Document {
    pub id: String,
    pub vector: Vec<f32>,
    #[serde(default)]
    pub tags: Vec<String>,
    /// Microseconds; the newest write wins. `None` means now.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub timestamp: Option<i64>,
    #[serde(default)]
    pub metadata: String,
}

impl Document {
    pub fn new(id: impl Into<String>, vector: Vec<f32>) -> Self {
        Self { id: id.into(), vector, ..Default::default() }
    }
}

/// A search result. A higher score is better for every metric.
#[derive(Debug, Clone, PartialEq, Deserialize)]
pub struct Hit {
    pub id: String,
    pub score: f64,
}

/// `None` and empty fields use the server's defaults.
#[derive(Debug, Clone, Default, Serialize)]
pub struct SearchOptions {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub top_k: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub ef_search: Option<u32>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub tags: Vec<String>,
}

/// Cheap to clone; clones share one connection pool.
#[derive(Debug, Clone)]
pub struct Client {
    agent: ureq::Agent,
    base: String,
    api_key: Option<String>,
}

impl Client {
    /// For a server such as `http://127.0.0.1:8080`. Performs no I/O.
    pub fn new(url: &str) -> Self {
        let config = ureq::Agent::config_builder()
            .http_status_as_error(false)
            .timeout_global(Some(Duration::from_secs(30)))
            .build();
        Self {
            agent: config.into(),
            base: url.trim_end_matches('/').to_string(),
            api_key: None,
        }
    }

    pub fn with_api_key(mut self, key: impl Into<String>) -> Self {
        self.api_key = Some(key.into());
        self
    }

    fn send<T: DeserializeOwned>(
        &self,
        method: &str,
        path: &str,
        body: Option<&impl Serialize>,
    ) -> Result<T> {
        let body = match body {
            Some(b) => serde_json::to_vec(b).map_err(ureq::Error::Json)?,
            None => Vec::new(),
        };
        let mut request = ureq::http::Request::builder()
            .method(method)
            .uri(format!("{}{path}", self.base))
            .header("Content-Type", "application/json");
        if let Some(key) = &self.api_key {
            request = request.header("X-API-Key", key);
        }
        let request = request.body(body).map_err(ureq::Error::Http)?;
        let mut response = self.agent.run(request)?;
        let status = response.status().as_u16();
        // Unlimited: a stored vector may be large, and the server is trusted.
        let bytes = response.body_mut().with_config().limit(u64::MAX).read_to_vec()?;
        if status >= 300 {
            #[derive(Deserialize)]
            struct Body {
                error: String,
            }
            let message = serde_json::from_slice::<Body>(&bytes)
                .map(|b| b.error)
                .unwrap_or_else(|_| String::from_utf8_lossy(&bytes).into_owned());
            return Err(Error::Server { status, message });
        }
        Ok(serde_json::from_slice(&bytes).map_err(ureq::Error::Json)?)
    }

    /// Succeeds when the server answers.
    pub fn health(&self) -> Result<()> {
        self.send::<serde_json::Value>("GET", "/health", None::<&()>).map(drop)
    }

    /// Creates a collection, or returns the existing one of that name.
    pub fn create_collection(
        &self,
        name: &str,
        dimension: u32,
        metric: Metric,
    ) -> Result<Collection> {
        #[derive(Serialize)]
        struct Body {
            dimension: u32,
            metric: Metric,
        }
        let collection = self.collection(name);
        collection.call("PUT", "", Some(&Body { dimension, metric }))?;
        Ok(collection)
    }

    /// A handle; performs no I/O.
    pub fn collection(&self, name: &str) -> Collection {
        Collection {
            client: self.clone(),
            path: format!("/v1/collections/{}", escape(name)),
        }
    }
}

/// Handle to one collection.
#[derive(Debug, Clone)]
pub struct Collection {
    client: Client,
    path: String,
}

impl Collection {
    fn call(&self, method: &str, tail: &str, body: Option<&impl Serialize>) -> Result<()> {
        self.client
            .send::<serde_json::Value>(method, &format!("{}{tail}", self.path), body)
            .map(drop)
    }

    /// Inserts or replaces one document.
    pub fn upsert(&self, document: &Document) -> Result<()> {
        self.call("PUT", &format!("/docs/{}", escape(&document.id)), Some(document))
    }

    /// Writes many documents in one request (server 1.2.0 or newer). Limited
    /// to 16 MiB and 10,000 documents with distinct ids.
    pub fn upsert_batch(&self, documents: &[Document]) -> Result<()> {
        #[derive(Serialize)]
        struct Body<'a> {
            docs: &'a [Document],
        }
        self.call("POST", "/docs", Some(&Body { docs: documents }))
    }

    /// The document, or `None` if there is none.
    pub fn get(&self, id: &str) -> Result<Option<Document>> {
        let path = format!("{}/docs/{}", self.path, escape(id));
        match self.client.send("GET", &path, None::<&()>) {
            Ok(document) => Ok(Some(document)),
            Err(e) if e.is_not_found() => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub fn delete(&self, id: &str) -> Result<()> {
        self.call("DELETE", &format!("/docs/{}", escape(id)), None::<&()>)
    }

    /// The nearest documents, best first.
    pub fn search(&self, vector: &[f32], options: &SearchOptions) -> Result<Vec<Hit>> {
        #[derive(Serialize)]
        struct Body<'a> {
            vector: &'a [f32],
            #[serde(flatten)]
            options: &'a SearchOptions,
        }
        #[derive(Deserialize)]
        struct Answer {
            hits: Vec<Hit>,
        }
        let path = format!("{}/search", self.path);
        let answer: Answer = self.client.send("POST", &path, Some(&Body { vector, options }))?;
        Ok(answer.hits)
    }

    /// Seals recent writes and waits for their index.
    pub fn flush(&self) -> Result<()> {
        self.call("POST", "/flush", None::<&()>)
    }

    /// Deletes the collection and its data.
    pub fn delete_collection(self) -> Result<()> {
        self.call("DELETE", "", None::<&()>)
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
