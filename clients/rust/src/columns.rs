//! Columns of a collection, and searching and refining with them.

use crate::json::{self, Json};
use crate::{flag, number, text, Result, SparseVector, Value};
use std::collections::BTreeMap;

/// What a column holds.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum ColumnType {
    /// A whole number of 64 bits.
    Int,
    /// A number of 64 bits.
    Float,
    /// An exact decimal number of up to 100 digits, as a string.
    BigNumber,
    /// Up to 256 characters.
    String,
    /// Up to 2,000 characters.
    Text,
    /// Any JSON up to 64 KiB.
    Json,
    /// A [`SparseVector`].
    Sparse,
    /// Only reported: a type this version does not know.
    Unknown,
}

/// What a word is in a searched column.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Tokenizer {
    /// Letters and digits.
    #[default]
    Word,
    /// Whatever is between spaces, for codes such as `AB-12/3`.
    Whitespace,
    /// Like `Word`, and a word is also found by how it begins.
    Prefix,
    /// Only reported, as [`ColumnType::Unknown`].
    Unknown,
}

/// Which forms of a word are the same.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[non_exhaustive]
pub enum Stemmer {
    #[default]
    None,
    /// *lamps* finds *lamp*.
    English,
    /// Only reported, as [`ColumnType::Unknown`].
    Unknown,
}

names!(ColumnType {
    Int = "int",
    Float = "float",
    BigNumber = "bignumber",
    String = "string",
    Text = "text",
    Json = "json",
    Sparse = "sparse"
});
names!(Tokenizer { Word = "word", Whitespace = "whitespace", Prefix = "prefix" });
names!(Stemmer { None = "none", English = "english" });

/// A column of a new collection, for
/// [`CreateCollection::column`](crate::CreateCollection::column). A
/// [`ColumnType`] does if there is nothing to set.
///
/// ```
/// use aster_client::{Column, ColumnType, Stemmer};
/// let title = Column::new(ColumnType::String).stemmer(Stemmer::English).stopwords(["_english_"]);
/// ```
///
/// The settings say how the words of a string or a text are searched, and turn
/// [`search`](Column::search) on.
#[derive(Debug, Clone, PartialEq)]
#[must_use]
pub struct Column {
    column_type: ColumnType,
    settings: BTreeMap<&'static str, Value>,
}

impl From<ColumnType> for Column {
    fn from(column_type: ColumnType) -> Self {
        Self::new(column_type)
    }
}

impl Column {
    pub fn new(column_type: ColumnType) -> Self {
        Self { column_type, settings: BTreeMap::new() }
    }

    fn set(mut self, name: &'static str, value: impl Into<Value>) -> Self {
        self.settings.insert(name, value.into());
        self.search()
    }

    /// Makes the words of a string or a text searchable, with [`Match::text`].
    /// Sparse columns always are.
    pub fn search(mut self) -> Self {
        self.settings.insert("search", true.into());
        self
    }

    /// Default [`Tokenizer::Word`].
    pub fn tokenizer(self, tokenizer: Tokenizer) -> Self {
        self.set("tokenizer", tokenizer.name())
    }

    /// Default [`Stemmer::None`].
    pub fn stemmer(self, stemmer: Stemmer) -> Self {
        self.set("stemmer", stemmer.name())
    }

    /// Words to ignore. `"_english_"` stands for a built-in list:
    /// `["_english_", "inc"]`. Default none.
    pub fn stopwords<S: Into<String>>(self, words: impl IntoIterator<Item = S>) -> Self {
        let words: Vec<String> = words.into_iter().map(Into::into).collect();
        self.set("stopwords", words)
    }

    /// Whether *Lamp* and *lamp* are the same. Default true.
    pub fn lowercase(self, on: bool) -> Self {
        self.set("lowercase", on)
    }

    /// Whether *café* and *cafe* are the same. Default true.
    pub fn fold_accents(self, on: bool) -> Self {
        self.set("fold_accents", on)
    }

    /// Whether `I` and `İ` are the capitals of `ı` and `i`. Default false.
    pub fn turkish(self, on: bool) -> Self {
        self.set("turkish", on)
    }

    /// Shorter words are ignored. Default 1.
    pub fn min_length(self, characters: u32) -> Self {
        self.set("min_length", characters)
    }

    /// Longer words are ignored. Default 40.
    pub fn max_length(self, characters: u32) -> Self {
        self.set("max_length", characters)
    }

    /// How much of a word [`Tokenizer::Prefix`] needs. Default 2.
    pub fn min_prefix(self, characters: u32) -> Self {
        self.set("min_prefix", characters)
    }

    /// How much of a word [`Tokenizer::Prefix`] indexes. Default 12.
    pub fn max_prefix(self, characters: u32) -> Self {
        self.set("max_prefix", characters)
    }

    /// How much repeated words count in the score (BM25). Default 1.2.
    pub fn k1(self, k1: f64) -> Self {
        self.set("k1", k1)
    }

    /// How much long texts are held back in the score (BM25). Default 0.75.
    pub fn b(self, b: f64) -> Self {
        self.set("b", b)
    }

    pub(crate) fn write(&self, out: &mut String) -> Result<()> {
        out.push_str(&format!("{{\"type\":\"{}\"", self.column_type.name()));
        for (name, value) in &self.settings {
            out.push_str(&format!(",\"{name}\":"));
            value.write(out)?;
        }
        out.push('}');
        Ok(())
    }
}

/// The configuration of a column.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct ColumnInfo {
    pub column_type: ColumnType,
    /// How the words of a string or a text are searched, if they are.
    pub search: Option<TextInfo>,
}

/// How words are searched, see [`Column`].
#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub struct TextInfo {
    pub tokenizer: Tokenizer,
    pub stemmer: Stemmer,
    pub stopwords: Vec<String>,
    pub lowercase: bool,
    pub fold_accents: bool,
    pub turkish: bool,
    pub min_length: u32,
    pub max_length: u32,
    /// 0 without [`Tokenizer::Prefix`].
    pub min_prefix: u32,
    /// 0 without [`Tokenizer::Prefix`].
    pub max_prefix: u32,
    pub k1: f64,
    pub b: f64,
}

// JSON has no NaN.
impl Eq for TextInfo {}

impl ColumnInfo {
    pub(crate) fn read(json: &Json) -> Self {
        let search = flag(json, "search").then(|| TextInfo {
            tokenizer: Tokenizer::read(json.get("tokenizer")),
            stemmer: Stemmer::read(json.get("stemmer")),
            stopwords: json.get("stopwords").and_then(Json::items).map_or(Vec::new(), |words| {
                words.iter().filter_map(Json::str).map(str::to_string).collect()
            }),
            lowercase: flag(json, "lowercase"),
            fold_accents: flag(json, "fold_accents"),
            turkish: flag(json, "turkish"),
            min_length: number(json, "min_length"),
            max_length: number(json, "max_length"),
            min_prefix: number(json, "min_prefix"),
            max_prefix: number(json, "max_prefix"),
            k1: number(json, "k1"),
            b: number(json, "b"),
        });
        Self { column_type: ColumnType::read(json.get("type")), search }
    }
}

/// What to look for in a column, for
/// [`Collection::matching`](crate::Collection::matching) and
/// [`Search::matching`](crate::Search::matching).
#[derive(Debug, Clone, PartialEq)]
#[must_use]
pub struct Match {
    column: String,
    what: What,
    weight: Option<f64>,
    all: bool,
}

#[derive(Debug, Clone, PartialEq)]
enum What {
    Text(String),
    Sparse(SparseVector),
}

impl Match {
    /// Documents with any of these words in a searched column. Rare words count
    /// more.
    pub fn text(column: impl Into<String>, words: impl Into<String>) -> Self {
        Self { column: column.into(), what: What::Text(words.into()), weight: None, all: false }
    }

    /// Documents whose sparse vector has indices of this one. The score is the
    /// sum of the products of their weights.
    pub fn sparse(column: impl Into<String>, vector: impl Into<SparseVector>) -> Self {
        Self { column: column.into(), what: What::Sparse(vector.into()), weight: None, all: false }
    }

    /// Only documents with every word.
    pub fn all(mut self) -> Self {
        self.all = true;
        self
    }

    /// How much this counts among several searches in one. Default 1.
    pub fn weight(mut self, weight: f64) -> Self {
        self.weight = Some(weight);
        self
    }

    pub(crate) fn write(&self, out: &mut String) -> Result<()> {
        out.push_str("{\"column\":");
        json::string(out, &self.column);
        match &self.what {
            What::Text(words) => {
                out.push_str(",\"text\":");
                json::string(out, words);
            }
            What::Sparse(vector) => {
                out.push_str(",\"sparse\":");
                Value::from(vector.clone()).write(out)?;
            }
        }
        if let Some(weight) = self.weight {
            out.push_str(",\"weight\":");
            json::float(out, weight)?;
        }
        if self.all {
            out.push_str(",\"all\":true");
        }
        out.push('}');
        Ok(())
    }
}

/// Conditions on columns that must all hold, for
/// [`Search::filter`](crate::Search::filter). An empty one lets every document
/// pass.
///
/// ```
/// use aster_client::Filter;
/// let offers = Filter::new().gte("price", 10).lt("price", 60.5).one_of("brand", ["acme", "other"]);
/// ```
#[derive(Debug, Clone, Default, PartialEq)]
#[must_use]
pub struct Filter(BTreeMap<String, Vec<(&'static str, Value)>>);

impl Filter {
    pub fn new() -> Self {
        Self::default()
    }

    fn and(mut self, column: impl Into<String>, operator: &'static str, value: Value) -> Self {
        self.0.entry(column.into()).or_default().push((operator, value));
        self
    }

    pub fn eq(self, column: impl Into<String>, value: impl Into<Value>) -> Self {
        self.and(column, "eq", value.into())
    }

    pub fn ne(self, column: impl Into<String>, value: impl Into<Value>) -> Self {
        self.and(column, "ne", value.into())
    }

    pub fn lt(self, column: impl Into<String>, value: impl Into<Value>) -> Self {
        self.and(column, "lt", value.into())
    }

    pub fn lte(self, column: impl Into<String>, value: impl Into<Value>) -> Self {
        self.and(column, "lte", value.into())
    }

    pub fn gt(self, column: impl Into<String>, value: impl Into<Value>) -> Self {
        self.and(column, "gt", value.into())
    }

    pub fn gte(self, column: impl Into<String>, value: impl Into<Value>) -> Self {
        self.and(column, "gte", value.into())
    }

    /// Equal to any of these.
    pub fn one_of<V: Into<Value>>(
        self,
        column: impl Into<String>,
        values: impl IntoIterator<Item = V>,
    ) -> Self {
        self.and(column, "in", Value::Array(values.into_iter().map(Into::into).collect()))
    }

    /// Equal to none of these.
    pub fn none_of<V: Into<Value>>(
        self,
        column: impl Into<String>,
        values: impl IntoIterator<Item = V>,
    ) -> Self {
        self.and(column, "not_in", Value::Array(values.into_iter().map(Into::into).collect()))
    }

    /// A string or a text that begins with this.
    pub fn prefix(self, column: impl Into<String>, start: impl Into<String>) -> Self {
        self.and(column, "prefix", Value::String(start.into()))
    }

    /// A string or a text with this somewhere in it.
    pub fn contains(self, column: impl Into<String>, part: impl Into<String>) -> Self {
        self.and(column, "contains", Value::String(part.into()))
    }

    /// Documents without a value in this column.
    pub fn is_null(self, column: impl Into<String>) -> Self {
        self.and(column, "eq", Value::Null)
    }

    /// Documents with a value in this column, which cannot be a `json` or `sparse`
    /// one.
    pub fn not_null(self, column: impl Into<String>) -> Self {
        self.and(column, "ne", Value::Null)
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.0.is_empty()
    }

    /// Both this and `other`.
    pub(crate) fn join(&self, other: &Self) -> Self {
        let mut both = self.clone();
        for (column, conditions) in &other.0 {
            both.0.entry(column.clone()).or_default().extend(conditions.iter().cloned());
        }
        both
    }

    pub(crate) fn write(&self, out: &mut String) -> Result<()> {
        json::object(out, &self.0, |out, conditions| {
            // The only form that json and sparse columns take.
            if let [("eq", Value::Null)] = conditions[..] {
                out.push_str("null");
                return Ok(());
            }
            for (i, (operator, value)) in conditions.iter().enumerate() {
                out.push(if i > 0 { ',' } else { '{' });
                out.push_str(&format!("\"{operator}\":"));
                value.write(out)?;
            }
            out.push('}');
            Ok(())
        })
    }
}

/// A number about a group of hits, for
/// [`Search::aggregate`](crate::Search::aggregate).
#[derive(Debug, Clone, PartialEq, Eq)]
#[must_use]
pub struct Aggregate {
    function: &'static str,
    column: Option<String>,
}

impl Aggregate {
    /// How many documents.
    pub fn count() -> Self {
        Self { function: "count", column: None }
    }

    /// How many documents with a value in this column.
    pub fn count_of(column: impl Into<String>) -> Self {
        Self { function: "count", column: Some(column.into()) }
    }

    pub fn min(column: impl Into<String>) -> Self {
        Self { function: "min", column: Some(column.into()) }
    }

    pub fn max(column: impl Into<String>) -> Self {
        Self { function: "max", column: Some(column.into()) }
    }

    pub fn sum(column: impl Into<String>) -> Self {
        Self { function: "sum", column: Some(column.into()) }
    }

    /// The mean.
    pub fn avg(column: impl Into<String>) -> Self {
        Self { function: "avg", column: Some(column.into()) }
    }

    pub(crate) fn write(&self, out: &mut String) -> Result<()> {
        match &self.column {
            None => json::string(out, self.function),
            Some(column) => {
                out.push_str(&format!("{{\"{}\":", self.function));
                json::string(out, column);
                out.push('}');
            }
        }
        Ok(())
    }
}

/// A search that is running on the server, from
/// [`Client::queries`](crate::Client::queries).
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct RunningQuery {
    /// For [`Client::stop_query`](crate::Client::stop_query).
    pub id: String,
    /// The [name](crate::ClientBuilder::name) of the client that sent it, or
    /// empty.
    pub client: String,
    pub collection: String,
    pub operation: String,
    /// For how long, in milliseconds.
    pub running_ms: u64,
    /// The node of a cluster that has it, or empty.
    pub node: String,
}

impl RunningQuery {
    pub(crate) fn read(json: &Json) -> Option<Self> {
        Some(Self {
            id: json.get("id")?.str()?.to_string(),
            client: text(json, "client"),
            collection: text(json, "collection"),
            operation: text(json, "operation"),
            running_ms: number(json, "running_ms"),
            node: text(json, "node"),
        })
    }
}
