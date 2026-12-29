//! The little JSON this client needs.

use crate::{Error, Result};
use std::borrow::Cow;
use std::collections::BTreeMap;
use std::fmt::Write;
use std::str::FromStr;

#[derive(Debug, PartialEq)]
pub enum Json<'a> {
    Null,
    Bool(bool),
    /// As written, so that integers keep every digit.
    Number(&'a str),
    String(Cow<'a, str>),
    Array(Vec<Json<'a>>),
    Object(Vec<(Cow<'a, str>, Json<'a>)>),
}

impl Json<'_> {
    pub fn get(&self, key: &str) -> Option<&Self> {
        match self {
            Json::Object(fields) => fields.iter().find(|(k, _)| k == key).map(|(_, v)| v),
            _ => None,
        }
    }

    pub fn items(&self) -> Option<&[Self]> {
        match self {
            Json::Array(items) => Some(items),
            _ => None,
        }
    }

    /// The members of the object `key`, or nothing if there is none.
    pub fn map<T>(
        &self,
        key: &str,
        read: impl Fn(&Self) -> Option<T>,
    ) -> Option<BTreeMap<String, T>> {
        match self.get(key) {
            Some(Json::Object(fields)) => {
                fields.iter().map(|(k, v)| Some((k.to_string(), read(v)?))).collect()
            }
            _ => Some(BTreeMap::new()),
        }
    }

    pub fn numbers<T: FromStr>(&self) -> Option<Vec<T>> {
        self.items()?.iter().map(Json::number).collect()
    }

    pub fn str(&self) -> Option<&str> {
        match self {
            Json::String(s) => Some(s),
            _ => None,
        }
    }

    pub fn bool(&self) -> Option<bool> {
        match self {
            Json::Bool(value) => Some(*value),
            _ => None,
        }
    }

    pub fn number<T: FromStr>(&self) -> Option<T> {
        match self {
            Json::Number(text) => text.parse().ok(),
            _ => None,
        }
    }
}

pub fn string(out: &mut String, s: &str) {
    out.push('"');
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            c if c < ' ' => write!(out, "\\u{:04x}", c as u32).unwrap(),
            c => out.push(c),
        }
    }
    out.push('"');
}

pub fn strings(out: &mut String, items: &[String]) {
    out.push('[');
    for (i, item) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        string(out, item);
    }
    out.push(']');
}

pub fn array<T>(
    out: &mut String,
    items: &[T],
    write: impl Fn(&mut String, &T) -> Result<()>,
) -> Result<()> {
    out.push('[');
    for (i, item) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        write(out, item)?;
    }
    out.push(']');
    Ok(())
}

pub fn floats(out: &mut String, items: &[f32]) -> Result<()> {
    out.push('[');
    for (i, item) in items.iter().enumerate() {
        if !item.is_finite() {
            return Err(Error::Invalid(format!("vector contains {item}")));
        }
        if i > 0 {
            out.push(',');
        }
        // Prints the shortest text that reads back as the same number.
        write!(out, "{item}").unwrap();
    }
    out.push(']');
    Ok(())
}

pub fn float(out: &mut String, value: f64) -> Result<()> {
    if !value.is_finite() {
        return Err(Error::Invalid(format!("{value} is not a valid number")));
    }
    write!(out, "{value}").unwrap();
    Ok(())
}

pub fn object<T>(
    out: &mut String,
    members: &BTreeMap<String, T>,
    write: impl Fn(&mut String, &T) -> Result<()>,
) -> Result<()> {
    out.push('{');
    for (i, (key, value)) in members.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        string(out, key);
        out.push(':');
        write(out, value)?;
    }
    out.push('}');
    Ok(())
}

/// A value in a json column has up to 64 levels, and an answer some around it.
const MAX_DEPTH: usize = 72;

pub fn parse(text: &str) -> Option<Json<'_>> {
    let mut p = Parser { text, at: 0 };
    let value = p.value(0)?;
    p.space();
    (p.at == text.len()).then_some(value)
}

struct Parser<'a> {
    text: &'a str,
    at: usize,
}

impl<'a> Parser<'a> {
    fn peek(&self) -> Option<u8> {
        self.text.as_bytes().get(self.at).copied()
    }

    fn space(&mut self) {
        while matches!(self.peek(), Some(b' ' | b'\t' | b'\r' | b'\n')) {
            self.at += 1;
        }
    }

    /// Skips white space and then `token`, if it is next.
    fn eat(&mut self, token: &str) -> bool {
        self.space();
        let found = self.text[self.at..].starts_with(token);
        self.at += if found { token.len() } else { 0 };
        found
    }

    fn value(&mut self, depth: usize) -> Option<Json<'a>> {
        if depth > MAX_DEPTH {
            return None;
        }
        self.space();
        match self.peek()? {
            b'{' => {
                self.at += 1;
                let mut fields = Vec::new();
                while !self.eat("}") {
                    if !fields.is_empty() && !self.eat(",") {
                        return None;
                    }
                    self.space();
                    let key = self.string()?;
                    if !self.eat(":") {
                        return None;
                    }
                    fields.push((key, self.value(depth + 1)?));
                }
                Some(Json::Object(fields))
            }
            b'[' => {
                self.at += 1;
                let mut items = Vec::new();
                while !self.eat("]") {
                    if !items.is_empty() && !self.eat(",") {
                        return None;
                    }
                    items.push(self.value(depth + 1)?);
                }
                Some(Json::Array(items))
            }
            b'"' => self.string().map(Json::String),
            b't' => self.eat("true").then_some(Json::Bool(true)),
            b'f' => self.eat("false").then_some(Json::Bool(false)),
            b'n' => self.eat("null").then_some(Json::Null),
            _ => {
                let start = self.at;
                while matches!(self.peek(), Some(b'0'..=b'9' | b'-' | b'+' | b'.' | b'e' | b'E')) {
                    self.at += 1;
                }
                let number = &self.text[start..self.at];
                number.parse::<f64>().ok().map(|_| Json::Number(number))
            }
        }
    }

    fn string(&mut self) -> Option<Cow<'a, str>> {
        if self.peek()? != b'"' {
            return None;
        }
        self.at += 1;
        let mut out = Cow::Borrowed("");
        loop {
            let rest = &self.text[self.at..];
            let plain = rest.find(['"', '\\'])?;
            if plain > 0 {
                out += &rest[..plain];
            }
            self.at += plain + 1;
            if rest.as_bytes()[plain] == b'"' {
                return Some(out);
            }
            let escape = self.peek()?;
            self.at += 1;
            let c = match escape {
                b'n' => '\n',
                b't' => '\t',
                b'r' => '\r',
                b'b' => '\u{8}',
                b'f' => '\u{c}',
                b'"' | b'\\' | b'/' => escape as char,
                b'u' => {
                    let high = self.hex()?;
                    if (0xD800..0xDC00).contains(&high) && self.text[self.at..].starts_with("\\u") {
                        self.at += 2;
                        let low = self.hex()?.checked_sub(0xDC00).filter(|l| *l < 0x400)?;
                        char::from_u32(0x10000 + ((high - 0xD800) << 10) + low)?
                    } else {
                        char::from_u32(high).unwrap_or(char::REPLACEMENT_CHARACTER)
                    }
                }
                _ => return None,
            };
            out.to_mut().push(c);
        }
    }

    fn hex(&mut self) -> Option<u32> {
        let digits = self.text.get(self.at..self.at + 4)?;
        self.at += 4;
        u32::from_str_radix(digits, 16).ok()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn strings_survive() {
        let s = "say \"hi\"\\\n\u{1}ü😀";
        let mut out = String::new();
        string(&mut out, s);
        assert_eq!(parse(&out), Some(Json::String(s.into())));
        assert_eq!(parse(r#""\ud83d\ude00\u00fc\/""#), Some(Json::String("😀ü/".into())));
    }

    #[test]
    fn floats_survive() {
        let v = [0.1, -1e-42, f32::MAX, 16777217.0, -0.0];
        let mut out = String::new();
        floats(&mut out, &v).unwrap();
        let back: Vec<f32> =
            parse(&out).unwrap().items().unwrap().iter().map(|n| n.number().unwrap()).collect();
        assert_eq!(back, v);
        assert!(floats(&mut out, &[f32::NAN]).is_err());
    }

    #[test]
    fn reads_objects_and_rejects_garbage() {
        let json = parse(r#" { "a" : [ 1 , {"b":null} , true ] , "t" : 1700000000000001 } "#).unwrap();
        assert_eq!(json.get("t").unwrap().number(), Some(1700000000000001i64));
        assert_eq!(json.get("a").unwrap().items().unwrap().len(), 3);
        for bad in ["", "{", "[1 2]", "[1,", "{\"a\"}", "tru", "\"\\u12", "1 2", "\"\\ud83d\\u0041\""] {
            assert_eq!(parse(bad), None, "{bad}");
        }
        assert_eq!(parse(&"[".repeat(100_000)), None);
    }
}
