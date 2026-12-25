use std::collections::HashMap;
use std::io::SeekFrom;
use std::path::{Component, Path, PathBuf};

use http::{Request, Response, StatusCode};
use serde::Serialize;
use tauri::ipc::{InvokeBody, Response as IpcResponse};
use tokio::io::{AsyncReadExt, AsyncSeekExt};

use crate::{State, FILE_SCHEME};

type Result<T> = std::result::Result<T, String>;

const CHUNK: u64 = 2 * 1024 * 1024;

fn err(e: impl std::fmt::Display) -> String {
    e.to_string()
}

/// `relative` inside `root`, refusing anything that would escape it.
pub(crate) fn inside(root: &Path, relative: &str) -> Result<PathBuf> {
    let mut out = root.to_path_buf();
    for part in Path::new(relative.trim_start_matches(['/', '\\'])).components() {
        match part {
            Component::Normal(p) => out.push(p),
            Component::CurDir => {}
            _ => return Err("Path escapes the downloads directory".into()),
        }
    }
    Ok(out)
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub struct HostInfo {
    version: u8,
    root: String,
    file_scheme: &'static str,
}

#[derive(Serialize)]
pub struct FileStat {
    size: u64,
}

#[tauri::command]
pub fn host_info(state: tauri::State<'_, State>) -> HostInfo {
    HostInfo { version: 1, root: state.root.to_string_lossy().into_owned(), file_scheme: FILE_SCHEME }
}

#[tauri::command]
pub async fn host_stat(state: tauri::State<'_, State>, path: String) -> Result<Option<FileStat>> {
    let file = inside(&state.root, &path)?;
    Ok(tokio::fs::metadata(file).await.ok().map(|m| FileStat { size: m.len() }))
}

#[tauri::command]
pub async fn host_read(state: tauri::State<'_, State>, path: String, start: Option<u64>, end: Option<u64>) -> Result<IpcResponse> {
    let file = inside(&state.root, &path)?;
    if start.is_none() && end.is_none() {
        return Ok(IpcResponse::new(tokio::fs::read(file).await.map_err(err)?));
    }
    let mut handle = tokio::fs::File::open(file).await.map_err(err)?;
    let size = handle.metadata().await.map_err(err)?.len();
    let from = start.unwrap_or(0).min(size);
    let to = end.unwrap_or(size).min(size);
    let mut out = vec![0u8; to.saturating_sub(from) as usize];
    handle.seek(SeekFrom::Start(from)).await.map_err(err)?;
    let mut read = 0;
    while read < out.len() {
        let n = handle.read(&mut out[read..]).await.map_err(err)?;
        if n == 0 {
            break;
        }
        read += n;
    }
    out.truncate(read);
    Ok(IpcResponse::new(out))
}

fn header<'a>(request: &'a tauri::ipc::Request<'_>, name: &str) -> Result<String> {
    let value = request.headers().get(name).ok_or_else(|| format!("missing {name} header"))?;
    let raw = value.to_str().map_err(err)?;
    Ok(percent_encoding::percent_decode_str(raw).decode_utf8().map_err(err)?.into_owned())
}

#[tauri::command]
pub async fn host_write(state: tauri::State<'_, State>, request: tauri::ipc::Request<'_>) -> Result<()> {
    let InvokeBody::Raw(data) = request.body() else {
        return Err("host_write expects raw bytes".into());
    };
    let file = inside(&state.root, &header(&request, "x-ep-path")?)?;
    let append = header(&request, "x-ep-append")? == "1";
    if let Some(parent) = file.parent() {
        tokio::fs::create_dir_all(parent).await.map_err(err)?;
    }
    if append {
        use tokio::io::AsyncWriteExt;
        let mut handle = tokio::fs::OpenOptions::new().create(true).append(true).open(file).await.map_err(err)?;
        handle.write_all(data).await.map_err(err)?;
    } else {
        tokio::fs::write(file, data).await.map_err(err)?;
    }
    Ok(())
}

#[tauri::command]
pub async fn host_remove(state: tauri::State<'_, State>, path: String) -> Result<()> {
    let target = inside(&state.root, &path)?;
    match tokio::fs::metadata(&target).await {
        Ok(m) if m.is_dir() => tokio::fs::remove_dir_all(target).await.map_err(err),
        Ok(_) => tokio::fs::remove_file(target).await.map_err(err),
        Err(_) => Ok(()),
    }
}

#[tauri::command]
pub async fn host_mkdir(state: tauri::State<'_, State>, path: String) -> Result<()> {
    tokio::fs::create_dir_all(inside(&state.root, &path)?).await.map_err(err)
}

#[tauri::command]
pub async fn host_rename(state: tauri::State<'_, State>, from: String, to: String) -> Result<()> {
    let to = inside(&state.root, &to)?;
    if let Ok(m) = tokio::fs::metadata(&to).await {
        if m.is_dir() {
            tokio::fs::remove_dir_all(&to).await.map_err(err)?;
        } else {
            tokio::fs::remove_file(&to).await.map_err(err)?;
        }
    }
    if let Some(parent) = to.parent() {
        tokio::fs::create_dir_all(parent).await.map_err(err)?;
    }
    tokio::fs::rename(inside(&state.root, &from)?, to).await.map_err(err)
}

#[tauri::command]
pub async fn host_list(state: tauri::State<'_, State>, path: String) -> Result<Vec<String>> {
    let root = state.root.clone();
    let start = inside(&root, &path)?;
    let mut out = Vec::new();
    let mut stack = vec![start];
    while let Some(dir) = stack.pop() {
        let Ok(mut entries) = tokio::fs::read_dir(&dir).await else { continue };
        while let Ok(Some(entry)) = entries.next_entry().await {
            let Ok(kind) = entry.file_type().await else { continue };
            let full = entry.path();
            if kind.is_dir() {
                stack.push(full);
            } else if kind.is_file() {
                if let Ok(relative) = full.strip_prefix(&root) {
                    out.push(relative.components().map(|c| c.as_os_str().to_string_lossy()).collect::<Vec<_>>().join("/"));
                }
            }
        }
    }
    Ok(out)
}

#[tauri::command]
pub fn host_headers(state: tauri::State<'_, State>, url: String, headers: HashMap<String, String>) {
    if headers.is_empty() {
        return;
    }
    if let Ok(mut map) = state.headers.lock() {
        map.insert(url, headers);
    }
}

fn mime(path: &Path) -> &'static str {
    match path.extension().and_then(|e| e.to_str()).map(str::to_ascii_lowercase).as_deref() {
        Some("m4a") => "audio/mp4",
        Some("mp4") | Some("m4s") => "video/mp4",
        Some("mp3") => "audio/mpeg",
        Some("aac") => "audio/aac",
        Some("webm") => "video/webm",
        Some("ogg") | Some("opus") => "audio/ogg",
        Some("flac") => "audio/flac",
        Some("wav") => "audio/wav",
        Some("m3u8") => "application/vnd.apple.mpegurl",
        Some("ts") => "video/mp2t",
        _ => "application/octet-stream",
    }
}

/// `bytes=a-b` as an inclusive range clamped to `size`; open ends read at most `CHUNK` bytes.
pub(crate) fn parse_range(value: Option<&str>, size: u64) -> Option<std::result::Result<(u64, u64), ()>> {
    let spec = value?.trim().strip_prefix("bytes=")?.split(',').next()?.trim();
    let (a, b) = spec.split_once('-')?;
    let (start, end) = match (a.trim(), b.trim()) {
        ("", "") => return None,
        ("", suffix) => {
            let n: u64 = suffix.parse().ok()?;
            (size.saturating_sub(n), size.saturating_sub(1))
        }
        (from, "") => {
            let from: u64 = from.parse().ok()?;
            (from, (from + CHUNK - 1).min(size.saturating_sub(1)))
        }
        (from, to) => (from.parse().ok()?, to.parse::<u64>().ok()?.min(size.saturating_sub(1))),
    };
    if start >= size || start > end {
        return Some(Err(()));
    }
    Some(Ok((start, end)))
}

fn cors(builder: http::response::Builder) -> http::response::Builder {
    builder
        .header("Access-Control-Allow-Origin", "*")
        .header("Access-Control-Allow-Headers", "*")
        .header("Access-Control-Allow-Methods", "GET, POST, HEAD, OPTIONS")
        .header("Access-Control-Expose-Headers", "*")
}

pub(crate) fn empty(status: StatusCode) -> Response<Vec<u8>> {
    cors(Response::builder()).status(status).body(Vec::new()).unwrap()
}

pub async fn serve_file(root: &Path, request: &Request<Vec<u8>>) -> Response<Vec<u8>> {
    if request.method() == http::Method::OPTIONS {
        return empty(StatusCode::NO_CONTENT);
    }
    let raw = request.uri().path();
    let Ok(decoded) = percent_encoding::percent_decode_str(raw).decode_utf8() else { return empty(StatusCode::BAD_REQUEST) };
    let Ok(file) = inside(root, &decoded) else { return empty(StatusCode::FORBIDDEN) };
    let Ok(meta) = tokio::fs::metadata(&file).await else { return empty(StatusCode::NOT_FOUND) };
    let size = meta.len();
    let range = parse_range(request.headers().get(http::header::RANGE).and_then(|v| v.to_str().ok()), size);
    let (start, end, status) = match range {
        Some(Ok((s, e))) => (s, e, StatusCode::PARTIAL_CONTENT),
        Some(Err(())) => {
            return cors(Response::builder())
                .status(StatusCode::RANGE_NOT_SATISFIABLE)
                .header("Content-Range", format!("bytes */{size}"))
                .body(Vec::new())
                .unwrap()
        }
        None => (0, size.saturating_sub(1), StatusCode::OK),
    };
    let mut builder = cors(Response::builder())
        .status(status)
        .header("Content-Type", mime(&file))
        .header("Accept-Ranges", "bytes");
    if status == StatusCode::PARTIAL_CONTENT {
        builder = builder.header("Content-Range", format!("bytes {start}-{end}/{size}"));
    }
    if request.method() == http::Method::HEAD || size == 0 {
        return builder.header("Content-Length", if size == 0 { 0 } else { end - start + 1 }).body(Vec::new()).unwrap();
    }
    let body = async {
        let mut handle = tokio::fs::File::open(&file).await?;
        handle.seek(SeekFrom::Start(start)).await?;
        let mut out = vec![0u8; (end - start + 1) as usize];
        handle.read_exact(&mut out).await?;
        Ok::<_, std::io::Error>(out)
    }
    .await;
    match body {
        Ok(bytes) => builder.header("Content-Length", bytes.len()).body(bytes).unwrap(),
        Err(_) => empty(StatusCode::INTERNAL_SERVER_ERROR),
    }
}
