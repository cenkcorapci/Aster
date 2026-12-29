//! The values that documents have in their columns.

use crate::json::{self, Json};
use crate::{Error, Result};
use std::collections::BTreeMap;

/// What the server takes.
const MAX_DEPTH: usize = 64;

/// A value of a column, or of a part of a `json` one. Strings, numbers and so on
/// become one with `into()`, which [`Document::column`](crate::Document::column)
/// and the methods of [`Filter`](crate::Filter) do themselves.
///
/// A `bignumber` is a string, `"12345678901234567890.05"`, so that it stays exact.
#[derive(Debug, Clone, Default, PartialEq)]
#[non_exhaustive]
pub enum Value {
    #[default]
    Null,
    Bool(bool),
    /// Of an `int` column, 64 bits. Whole numbers in `float` columns are read as
    /// this too; [`Value::as_f64`] takes both.
    Int(i128),
    Float(f64),
    String(String),
    Array(Vec<Value>),
    Object(BTreeMap<String, Value>),
}

impl Value {
    /// `Value::object([("size", 3.into()), ("colour", "red".into())])`
    pub fn object<K: Into<String>>(members: impl IntoIterator<Item = (K, Value)>) -> Self {
        Value::Object(members.into_iter().map(|(k, v)| (k.into(), v)).collect())
    }

    /// Reads JSON, for example what another crate has written.
    pub fn from_json(text: &str) -> Result<Self> {
        let json = json::parse(text).ok_or_else(|| Error::Invalid("not valid JSON".into()))?;
        Ok(Self::read(&json))
    }

    /// Writes JSON. Fails if there is a number that JSON does not have, such as
    /// NaN.
    pub fn to_json(&self) -> Result<String> {
        let mut out = String::new();
        self.write(&mut out)?;
        Ok(out)
    }

    pub fn is_null(&self) -> bool {
        matches!(self, Value::Null)
    }

    pub fn as_bool(&self) -> Option<bool> {
        match self {
            Value::Bool(value) => Some(*value),
            _ => None,
        }
    }

    pub fn as_i64(&self) -> Option<i64> {
        match self {
            Value::Int(value) => (*value).try_into().ok(),
            _ => None,
        }
    }

    /// Any number.
    pub fn as_f64(&self) -> Option<f64> {
        match self {
            Value::Int(value) => Some(*value as f64),
            Value::Float(value) => Some(*value),
            _ => None,
        }
    }

    /// Also a `bignumber`.
    pub fn as_str(&self) -> Option<&str> {
        match self {
            Value::String(value) => Some(value),
            _ => None,
        }
    }

    pub fn as_array(&self) -> Option<&[Value]> {
        match self {
            Value::Array(items) => Some(items),
            _ => None,
        }
    }

    /// The member `key` of an object.
    pub fn get(&self, key: &str) -> Option<&Value> {
        match self {
            Value::Object(members) => members.get(key),
            _ => None,
        }
    }

    /// The value of a `sparse` column.
    pub fn as_sparse(&self) -> Option<SparseVector> {
        let index = |v: &Value| v.as_i64()?.try_into().ok();
        let weight = |v: &Value| v.as_f64().map(|w| w as f32);
        let sparse = SparseVector {
            indices: self.get("indices")?.as_array()?.iter().map(index).collect::<Option<_>>()?,
            values: self.get("values")?.as_array()?.iter().map(weight).collect::<Option<_>>()?,
        };
        (sparse.indices.len() == sparse.values.len()).then_some(sparse)
    }

    pub(crate) fn read(json: &Json) -> Self {
        match json {
            Json::Null => Value::Null,
            Json::Bool(value) => Value::Bool(*value),
            Json::Number(text) => match text.parse() {
                Ok(whole) => Value::Int(whole),
                // The parser made sure that it is a number.
                Err(_) => Value::Float(text.parse().unwrap_or(f64::NAN)),
            },
            Json::String(text) => Value::String(text.to_string()),
            Json::Array(items) => Value::Array(items.iter().map(Self::read).collect()),
            Json::Object(members) => {
                Value::Object(members.iter().map(|(k, v)| (k.to_string(), Self::read(v))).collect())
            }
        }
    }

    pub(crate) fn write(&self, out: &mut String) -> Result<()> {
        self.write_at(out, 0)
    }

    fn write_at(&self, out: &mut String, depth: usize) -> Result<()> {
        if depth == MAX_DEPTH && matches!(self, Value::Array(_) | Value::Object(_)) {
            return Err(Error::Invalid(format!("a value is nested more than {MAX_DEPTH} deep")));
        }
        match self {
            Value::Null => out.push_str("null"),
            Value::Bool(value) => out.push_str(if *value { "true" } else { "false" }),
            Value::Int(value) => out.push_str(&value.to_string()),
            Value::Float(value) => {
                let start = out.len();
                json::float(out, *value)?;
                // So that it is still a float when it is read from a json column.
                if !out[start..].contains('.') {
                    out.push_str(".0");
                }
            }
            Value::String(value) => json::string(out, value),
            Value::Array(items) => {
                json::array(out, items, |out, item| item.write_at(out, depth + 1))?
            }
            Value::Object(members) => {
                json::object(out, members, |out, value| value.write_at(out, depth + 1))?
            }
        }
        Ok(())
    }
}

macro_rules! whole_numbers {
    ($($type:ty),*) => {
        $(impl From<$type> for Value {
            fn from(value: $type) -> Self {
                Value::Int(value.into())
            }
        })*
    };
}

whole_numbers!(i32, i64, u32, u64);

impl From<bool> for Value {
    fn from(value: bool) -> Self {
        Value::Bool(value)
    }
}

impl From<f64> for Value {
    fn from(value: f64) -> Self {
        Value::Float(value)
    }
}

impl From<&str> for Value {
    fn from(value: &str) -> Self {
        Value::String(value.to_string())
    }
}

impl From<String> for Value {
    fn from(value: String) -> Self {
        Value::String(value)
    }
}

/// `None` is [`Value::Null`].
impl<T: Into<Value>> From<Option<T>> for Value {
    fn from(value: Option<T>) -> Self {
        value.map_or(Value::Null, Into::into)
    }
}

impl<T: Into<Value>> From<Vec<T>> for Value {
    fn from(items: Vec<T>) -> Self {
        Value::Array(items.into_iter().map(Into::into).collect())
    }
}

impl<T: Into<Value>, const N: usize> From<[T; N]> for Value {
    fn from(items: [T; N]) -> Self {
        Value::Array(items.into_iter().map(Into::into).collect())
    }
}

impl From<BTreeMap<String, Value>> for Value {
    fn from(members: BTreeMap<String, Value>) -> Self {
        Value::Object(members)
    }
}

impl From<SparseVector> for Value {
    fn from(sparse: SparseVector) -> Self {
        // 0.1 as it is, not as the 0.10000000149011612 that is nearest to it.
        let exact = |w: f32| w.to_string().parse().unwrap_or(f64::from(w));
        let weights = sparse.values.into_iter().map(|w| Value::Float(exact(w))).collect();
        Value::object([("indices", sparse.indices.into()), ("values", Value::Array(weights))])
    }
}

/// The few dimensions of a very wide vector that are not 0:
/// `SparseVector::from([(17, 0.8), (4211, 0.3)])`. Pairs can also be collected
/// into one.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct SparseVector {
    /// In any order, each only once.
    pub indices: Vec<u32>,
    /// The weight of each.
    pub values: Vec<f32>,
}

impl SparseVector {
    pub fn new(indices: impl Into<Vec<u32>>, values: impl Into<Vec<f32>>) -> Self {
        Self { indices: indices.into(), values: values.into() }
    }
}

impl FromIterator<(u32, f32)> for SparseVector {
    fn from_iter<I: IntoIterator<Item = (u32, f32)>>(pairs: I) -> Self {
        let (indices, values) = pairs.into_iter().unzip();
        Self { indices, values }
    }
}

impl<const N: usize> From<[(u32, f32); N]> for SparseVector {
    fn from(pairs: [(u32, f32); N]) -> Self {
        pairs.into_iter().collect()
    }
}

impl From<Vec<(u32, f32)>> for SparseVector {
    fn from(pairs: Vec<(u32, f32)>) -> Self {
        pairs.into_iter().collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn values_survive() {
        let value = Value::object([
            ("max", Value::from(i64::MAX)),
            ("min", i64::MIN.into()),
            ("unsigned", u64::MAX.into()),
            ("odd", 9007199254740993i64.into()),
            ("float", 20.0.into()),
            ("large", 1e300.into()),
            ("small", (-1e-300).into()),
            ("say \"hi\"\\\n", "ü😀\u{1}\"".into()),
            ("list", vec![Some(true), None].into()),
            ("empty", Value::object::<String>([])),
            ("none", Value::Array(Vec::new())),
        ]);
        assert_eq!(Value::from_json(&value.to_json().unwrap()).unwrap(), value);
        assert_eq!(value.get("odd").unwrap().as_i64(), Some(9007199254740993));
        assert_eq!(value.get("unsigned").unwrap().as_i64(), None);
        assert!(Value::from(f64::NAN).to_json().is_err());
        assert!(Value::from_json("[1,]").is_err());
    }

    #[test]
    fn sparse_vectors_survive() {
        let sparse = SparseVector::from([(7, 0.1), (u32::MAX, -2.0)]);
        let value = Value::from(sparse.clone());
        assert_eq!(value.as_sparse(), Some(sparse.clone()));
        let back = Value::from_json(&value.to_json().unwrap()).unwrap();
        assert_eq!(back.as_sparse(), Some(sparse));
        for other in [r#"{"indices":[1],"values":[]}"#, r#"{"indices":[-1],"values":[1]}"#, "[]"] {
            assert_eq!(Value::from_json(other).unwrap().as_sparse(), None);
        }
    }

    #[test]
    fn depth_is_limited() {
        let nested = |depth| (0..depth).fold(Value::Null, |inner, _| Value::Array(vec![inner]));
        let deepest = nested(MAX_DEPTH).to_json().unwrap();
        assert!(nested(MAX_DEPTH + 1).to_json().is_err());
        // As deep as the server can put it into an answer.
        let answer = format!(r#"{{"hits":[{{"columns":{{"a":{deepest}}}}}]}}"#);
        assert!(json::parse(&answer).is_some());
    }
}
