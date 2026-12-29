//! HTTP/1.1 over pooled keep-alive connections.

use crate::{json, Error, Result};
use std::io::{self, BufRead, BufReader, Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::sync::Mutex;
use std::time::Duration;

const MAX_IDLE: usize = 64;

pub struct Http {
    host: String,
    port: u16,
    /// Everything of the request head after the path.
    head: String,
    prefix: String,
    timeout: Duration,
    #[cfg(feature = "tls")]
    tls: Option<std::sync::Arc<rustls::ClientConfig>>,
    idle: Mutex<Vec<BufReader<Stream>>>,
}

enum Stream {
    Plain(TcpStream),
    #[cfg(feature = "tls")]
    Tls(Box<rustls::StreamOwned<rustls::ClientConnection, TcpStream>>),
}

impl Read for Stream {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        match self {
            Stream::Plain(s) => s.read(buf),
            #[cfg(feature = "tls")]
            Stream::Tls(s) => s.read(buf),
        }
    }
}

impl Stream {
    fn send(&mut self, bytes: &[u8]) -> io::Result<()> {
        match self {
            Stream::Plain(s) => s.write_all(bytes),
            #[cfg(feature = "tls")]
            Stream::Tls(s) => s.write_all(bytes).and_then(|()| s.flush()),
        }
    }
}

struct Answer {
    status: u16,
    body: Vec<u8>,
    keep: bool,
}

fn invalid(message: &str) -> Error {
    Error::Invalid(message.to_string())
}

fn bad_answer(what: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, what)
}

impl Http {
    pub fn new(
        url: &str,
        api_key: Option<String>,
        client_name: Option<String>,
        timeout: Duration,
    ) -> Result<Self> {
        let (https, rest) = match url.split_once("://") {
            Some(("http", rest)) => (false, rest),
            Some(("https", rest)) => (true, rest),
            _ => return Err(invalid("the URL must start with http:// or https://")),
        };
        if https && cfg!(not(feature = "tls")) {
            return Err(invalid("https:// needs the feature \"tls\" of the crate aster-client"));
        }
        let (authority, prefix) = rest.split_at(rest.find('/').unwrap_or(rest.len()));
        // The colon in "[::1]" does not start a port.
        let (host, port) = match authority.rsplit_once(':') {
            Some((host, port)) if !port.ends_with(']') => {
                (host, port.parse().map_err(|_| invalid("the URL has a bad port"))?)
            }
            _ => (authority, if https { 443 } else { 80 }),
        };
        if host.is_empty() || authority.contains('@') {
            return Err(invalid("the URL has no valid host"));
        }
        let mut head = format!(" HTTP/1.1\r\nHost: {authority}\r\nContent-Type: application/json\r\n");
        if let Some(key) = api_key {
            head.push_str(&format!("X-API-Key: {key}\r\n"));
            if key.contains(|c: char| c.is_control()) {
                return Err(invalid("the API key contains control characters"));
            }
        }
        if let Some(name) = client_name {
            head.push_str(&format!("X-Aster-Client: {name}\r\n"));
            if name.contains(|c: char| c.is_control()) {
                return Err(invalid("the name of the client contains control characters"));
            }
        }
        if url.contains(|c: char| c.is_control() || c == ' ') {
            return Err(invalid("the URL contains spaces or control characters"));
        }
        Ok(Self {
            host: host.trim_matches(['[', ']']).to_string(),
            port,
            head,
            prefix: prefix.trim_end_matches('/').to_string(),
            // Zero would mean "forever" to the standard library.
            timeout: timeout.max(Duration::from_millis(1)),
            #[cfg(feature = "tls")]
            tls: https.then(tls_config),
            idle: Mutex::new(Vec::new()),
        })
    }

    /// The body of a successful answer.
    pub fn call(&self, method: &str, path: &str, body: &[u8]) -> Result<String> {
        let length = body.len();
        let mut request =
            format!("{method} {}{path}{}Content-Length: {length}\r\n\r\n", self.prefix, self.head)
                .into_bytes();
        request.extend_from_slice(body);

        let answer = loop {
            let pooled = self.idle.lock().unwrap().pop();
            let reused = pooled.is_some();
            let mut stream = match pooled {
                Some(stream) => stream,
                None => self.connect()?,
            };
            match exchange(&mut stream, &request) {
                Ok(answer) => {
                    let mut idle = self.idle.lock().unwrap();
                    if answer.keep && idle.len() < MAX_IDLE {
                        idle.push(stream);
                    }
                    break answer;
                }
                // The server had closed an idle connection. Every request can
                // safely be sent twice.
                Err(e) if reused && is_disconnect(&e) => continue,
                Err(e) => return Err(e.into()),
            }
        };
        let text = String::from_utf8(answer.body).map_err(|_| bad_answer("answer is not UTF-8"))?;
        if (200..300).contains(&answer.status) {
            return Ok(text);
        }
        let message = json::parse(&text)
            .and_then(|j| j.get("error").and_then(|e| e.str()).map(str::to_string))
            .unwrap_or(text);
        Err(Error::Server { status: answer.status, message })
    }

    fn connect(&self) -> io::Result<BufReader<Stream>> {
        let mut last = io::Error::new(io::ErrorKind::NotFound, "host has no address");
        for address in (self.host.as_str(), self.port).to_socket_addrs()? {
            match TcpStream::connect_timeout(&address, self.timeout) {
                Ok(tcp) => {
                    tcp.set_nodelay(true)?;
                    tcp.set_read_timeout(Some(self.timeout))?;
                    tcp.set_write_timeout(Some(self.timeout))?;
                    return Ok(BufReader::new(self.secure(tcp)?));
                }
                Err(e) => last = e,
            }
        }
        Err(last)
    }

    #[cfg(not(feature = "tls"))]
    fn secure(&self, tcp: TcpStream) -> io::Result<Stream> {
        Ok(Stream::Plain(tcp))
    }

    #[cfg(feature = "tls")]
    fn secure(&self, tcp: TcpStream) -> io::Result<Stream> {
        let Some(config) = &self.tls else { return Ok(Stream::Plain(tcp)) };
        let name = rustls::pki_types::ServerName::try_from(self.host.clone())
            .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e))?;
        let session = rustls::ClientConnection::new(config.clone(), name)
            .map_err(|e| io::Error::other(e))?;
        Ok(Stream::Tls(Box::new(rustls::StreamOwned::new(session, tcp))))
    }
}

// Deprecated for lacking post-quantum key exchange. The alternative, aws-lc-rs,
// is much harder to build.
#[allow(deprecated)]
#[cfg(feature = "tls")]
fn tls_config() -> std::sync::Arc<rustls::ClientConfig> {
    let roots = rustls::RootCertStore { roots: webpki_roots::TLS_SERVER_ROOTS.to_vec() };
    let provider = std::sync::Arc::new(rustls::crypto::ring::default_provider());
    let config = rustls::ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .expect("ring supports the default TLS versions")
        .with_root_certificates(roots)
        .with_no_client_auth();
    std::sync::Arc::new(config)
}

fn is_disconnect(e: &io::Error) -> bool {
    use io::ErrorKind::*;
    matches!(e.kind(), UnexpectedEof | ConnectionReset | ConnectionAborted | BrokenPipe | NotConnected)
}

fn exchange(stream: &mut BufReader<Stream>, request: &[u8]) -> io::Result<Answer> {
    stream.get_mut().send(request)?;
    read_answer(stream)
}

/// A header or chunk line without its line end.
fn line(from: &mut impl BufRead) -> io::Result<String> {
    let mut line = Vec::new();
    from.by_ref().take(64 * 1024).read_until(b'\n', &mut line)?;
    if line.pop() != Some(b'\n') {
        return Err(io::ErrorKind::UnexpectedEof.into());
    }
    if line.last() == Some(&b'\r') {
        line.pop();
    }
    String::from_utf8(line).map_err(|_| bad_answer("bad header"))
}

fn read_exactly(from: &mut impl BufRead, length: u64, body: &mut Vec<u8>) -> io::Result<()> {
    // Grows with what arrives instead of trusting the announced length.
    if from.by_ref().take(length).read_to_end(body)? as u64 != length {
        return Err(io::ErrorKind::UnexpectedEof.into());
    }
    Ok(())
}

fn read_answer(from: &mut impl BufRead) -> io::Result<Answer> {
    loop {
        let first = line(from)?;
        let status: u16 = (first.starts_with("HTTP/1."))
            .then(|| first.split(' ').nth(1)?.parse().ok())
            .flatten()
            .ok_or_else(|| bad_answer("not an HTTP answer"))?;
        let mut keep = first.starts_with("HTTP/1.1");
        let mut length = None;
        let mut chunked = false;
        loop {
            let header = line(from)?;
            if header.is_empty() {
                break;
            }
            let (name, value) = header.split_once(':').ok_or_else(|| bad_answer("bad header"))?;
            let value = value.trim();
            match name.to_ascii_lowercase().as_str() {
                "content-length" => {
                    length = Some(value.parse().map_err(|_| bad_answer("bad content length"))?)
                }
                "transfer-encoding" => chunked = value.to_ascii_lowercase().ends_with("chunked"),
                "connection" => keep = keep && !value.eq_ignore_ascii_case("close"),
                _ => {}
            }
        }
        if (100..200).contains(&status) {
            continue; // informational; the answer follows
        }
        let mut body = Vec::new();
        if chunked {
            loop {
                let size = line(from)?;
                let size = size.split(';').next().unwrap_or_default().trim();
                let size = u64::from_str_radix(size, 16).map_err(|_| bad_answer("bad chunk"))?;
                if size == 0 {
                    while !line(from)?.is_empty() {} // trailers
                    break;
                }
                read_exactly(from, size, &mut body)?;
                line(from)?;
            }
        } else if status == 204 || status == 304 {
        } else if let Some(length) = length {
            read_exactly(from, length, &mut body)?;
        } else {
            from.read_to_end(&mut body)?;
            keep = false;
        }
        return Ok(Answer { status, body, keep });
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn read(text: &str) -> io::Result<(u16, String, bool)> {
        let a = read_answer(&mut text.as_bytes())?;
        Ok((a.status, String::from_utf8(a.body).unwrap(), a.keep))
    }

    #[test]
    fn reads_every_kind_of_body() {
        let sized = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nhiX";
        assert_eq!(read(sized).unwrap(), (200, "hi".into(), true));
        let chunked = "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n\
                       2\r\nhi\r\nA;x=y\r\n0123456789\r\n0\r\nT: 1\r\n\r\n";
        assert_eq!(read(chunked).unwrap(), (200, "hi0123456789".into(), true));
        let closed = "HTTP/1.1 502 Bad\r\nConnection: close\r\n\r\noops";
        assert_eq!(read(closed).unwrap(), (502, "oops".into(), false));
    }

    #[test]
    fn rejects_broken_answers() {
        for bad in ["", "SSH-2.0\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhi",
                    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n"] {
            assert!(read(bad).is_err(), "{bad}");
        }
    }

    #[test]
    fn checks_the_url() {
        let new = |url| Http::new(url, None, None, Duration::ZERO);
        let http = new("http://[::1]:8080/base/").ok().unwrap();
        assert_eq!((http.host.as_str(), http.port, http.prefix.as_str()), ("::1", 8080, "/base"));
        assert_eq!(new("http://example.com").ok().unwrap().port, 80);
        for bad in ["localhost:8080", "ftp://x", "http://", "http://x:y", "http://a@b", "http://a\r\nb"] {
            assert!(new(bad).is_err(), "{bad}");
        }
        let bad = Some("a\r\nb".to_string());
        assert!(Http::new("http://x", bad.clone(), None, Duration::ZERO).is_err());
        assert!(Http::new("http://x", None, bad, Duration::ZERO).is_err());
        assert_eq!(new("https://x").is_ok(), cfg!(feature = "tls"));
    }
}
