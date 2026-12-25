use http::{HeaderName, HeaderValue, Request, Response, StatusCode};

use crate::host::empty;
use crate::State;

const CHUNK: u64 = 2 * 1024 * 1024;

/// Request headers the webview adds that must not reach the media server.
const DROPPED: &[&str] = &["host", "origin", "referer", "connection", "content-length", "accept-encoding", "cookie"];
/// Response headers that no longer describe the body the webview receives.
const NOT_FORWARDED: &[&str] = &["content-length", "content-encoding", "transfer-encoding", "connection"];

/// `/<e|f>/<percent-encoded url>`: `e` is a media element source (open-ended ranges are served
/// in chunks so playback can start before the whole file arrives), `f` a plain fetch.
fn target(request: &Request<Vec<u8>>) -> Option<(bool, String)> {
    let path = request.uri().path().trim_start_matches('/');
    let (kind, encoded) = path.split_once('/')?;
    let url = percent_encoding::percent_decode_str(encoded).decode_utf8().ok()?.into_owned();
    if !(url.starts_with("http://") || url.starts_with("https://")) {
        return None;
    }
    Some((kind == "e", url))
}

fn chunked_range(value: &str) -> Option<String> {
    let spec = value.trim().strip_prefix("bytes=")?;
    let (from, to) = spec.split_once('-')?;
    if !to.trim().is_empty() || from.trim().is_empty() {
        return None;
    }
    let from: u64 = from.trim().parse().ok()?;
    Some(format!("bytes={from}-{}", from + CHUNK - 1))
}

pub async fn handle(state: &State, request: Request<Vec<u8>>) -> Response<Vec<u8>> {
    if request.method() == http::Method::OPTIONS {
        return empty(StatusCode::NO_CONTENT);
    }
    let Some((element, url)) = target(&request) else { return empty(StatusCode::BAD_REQUEST) };
    let Ok(method) = reqwest::Method::from_bytes(request.method().as_str().as_bytes()) else { return empty(StatusCode::METHOD_NOT_ALLOWED) };

    let mut outgoing = reqwest::header::HeaderMap::new();
    for (name, value) in request.headers() {
        let lower = name.as_str();
        if DROPPED.contains(&lower) || lower.starts_with("sec-") {
            continue;
        }
        if let (Ok(n), Ok(v)) = (reqwest::header::HeaderName::from_bytes(name.as_str().as_bytes()), reqwest::header::HeaderValue::from_bytes(value.as_bytes())) {
            outgoing.insert(n, v);
        }
    }
    if element && request.method() == http::Method::GET {
        let range = outgoing.get(reqwest::header::RANGE).and_then(|v| v.to_str().ok()).map(str::to_owned).unwrap_or_else(|| "bytes=0-".into());
        if let Some(chunked) = chunked_range(&range) {
            outgoing.insert(reqwest::header::RANGE, reqwest::header::HeaderValue::from_str(&chunked).unwrap());
        }
    }
    let registered = state.headers.lock().ok().and_then(|map| map.get(&url));
    for (name, value) in registered.into_iter().flatten() {
        if let (Ok(n), Ok(v)) = (reqwest::header::HeaderName::from_bytes(name.as_bytes()), reqwest::header::HeaderValue::from_str(&value)) {
            outgoing.insert(n, v);
        }
    }

    let mut builder = state.client.request(method, &url).headers(outgoing);
    if !request.body().is_empty() {
        builder = builder.body(request.body().clone());
    }
    let upstream = match builder.send().await {
        Ok(r) => r,
        Err(_) => return empty(StatusCode::BAD_GATEWAY),
    };
    let status = StatusCode::from_u16(upstream.status().as_u16()).unwrap_or(StatusCode::BAD_GATEWAY);
    let mut response = Response::builder()
        .status(status)
        .header("Access-Control-Allow-Origin", "*")
        .header("Access-Control-Allow-Headers", "*")
        .header("Access-Control-Allow-Methods", "GET, POST, HEAD, OPTIONS")
        .header("Access-Control-Expose-Headers", "*");
    for (name, value) in upstream.headers() {
        let lower = name.as_str();
        if NOT_FORWARDED.contains(&lower) || lower.starts_with("access-control-") {
            continue;
        }
        if let (Ok(n), Ok(v)) = (HeaderName::from_bytes(name.as_str().as_bytes()), HeaderValue::from_bytes(value.as_bytes())) {
            response = response.header(n, v);
        }
    }
    let body = match upstream.bytes().await {
        Ok(b) => b.to_vec(),
        Err(_) => return empty(StatusCode::BAD_GATEWAY),
    };
    response.header("Content-Length", body.len()).body(body).unwrap_or_else(|_| empty(StatusCode::BAD_GATEWAY))
}
