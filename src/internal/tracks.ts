import type {
  NativeReloadPlaybackContext,
  NativeReloadPlayerResponse,
  NativeSabrFormat,
  NativeTrack,
} from '../specs/EverythingPlayer.nitro'
import {
  isSabrStreamingInfo,
  type AnimatedArtwork,
  type Artwork,
  type QueuedTrack,
  type SabrFormat,
  type StreamingInfo,
  type Track,
} from '../types/Track'
import { resolveArtworkSource } from './native'

const registry = new Map<string, QueuedTrack>()
/** Results of `StreamingInfoResolver`s, by track id. Each resolver runs at most once. */
const resolved = new Map<string, StreamingInfo>()
let idCounter = 0

/** The track's media, or undefined while its resolver hasn't run yet. */
export function streamingInfoOf(track: Track & { id: string }): StreamingInfo | undefined {
  const info = track.streamingInfo
  return typeof info === 'function' ? resolved.get(track.id) : info
}

export function isDeferred(track: Track & { id: string }): boolean {
  return streamingInfoOf(track) === undefined
}

export function setResolved(trackId: string, info: StreamingInfo): void {
  resolved.set(trackId, info)
}

export function clearResolved(trackId: string): void {
  resolved.delete(trackId)
}

export function validateStreamingInfo(info: unknown): StreamingInfo {
  if (typeof info === 'string' && info.length > 0) return info
  if (isSabrStreamingInfo(info as StreamingInfo)) return info as StreamingInfo
  throw new Error('streamingInfo resolver must return a URL string or SABR streaming info')
}

function generateId(): string {
  idCounter += 1
  return `rnep-${Date.now().toString(36)}-${idCounter.toString(36)}-${Math.random()
    .toString(36)
    .slice(2, 8)}`
}

function toNumber(value: number | string | undefined): number | undefined {
  if (value === undefined) return undefined
  const n = typeof value === 'number' ? value : Number(value)
  return Number.isFinite(n) ? n : undefined
}

function resolveArtwork(artwork: Artwork | undefined): string | undefined {
  if (artwork === undefined) return undefined
  if (typeof artwork === 'string') return artwork
  return resolveArtworkSource(artwork)
}

function resolveAnimatedArtwork(artwork: AnimatedArtwork | undefined): {
  square?: string
  tall?: string
} {
  if (artwork === undefined) return {}
  if (typeof artwork === 'object' && ('square' in artwork || 'tall' in artwork)) {
    return {
      square: resolveArtwork(artwork.square),
      tall: resolveArtwork(artwork.tall),
    }
  }
  return { square: resolveArtwork(artwork as Artwork) }
}

function toNativeFormat(f: SabrFormat): NativeSabrFormat {
  return {
    ...f,
    approxDurationMs: toNumber(f.approxDurationMs) ?? 0,
    contentLength: toNumber(f.contentLength),
    audioSampleRate: toNumber(f.audioSampleRate),
  }
}

export function registerTrack(track: Track): QueuedTrack {
  const queued: QueuedTrack =
    track.id !== undefined
      ? (track as QueuedTrack)
      : { ...track, id: generateId() }
  registry.set(queued.id, queued)
  return queued
}

export function lookupTrack(id: string | undefined): QueuedTrack | undefined {
  return id === undefined ? undefined : registry.get(id)
}

export function pruneRegistry(liveIds: Iterable<string>): void {
  const live = new Set(liveIds)
  for (const id of registry.keys()) {
    if (!live.has(id)) registry.delete(id)
  }
  for (const id of resolved.keys()) {
    if (!live.has(id)) resolved.delete(id)
  }
}

export function toNativeTrack(track: QueuedTrack): NativeTrack {
  const info = streamingInfoOf(track)
  const animated = resolveAnimatedArtwork(track.animatedArtwork)
  const base: NativeTrack = {
    id: track.id,
    title: track.title,
    artist: track.artist,
    album: track.album,
    artwork: resolveArtwork(track.artwork),
    animatedArtwork: animated.square,
    animatedArtworkTall: animated.tall,
    duration: track.duration,
    startTime: track.startTime,
    endTime: track.endTime,
    lyricsStart: track.lyricsStart,
    lyricsEnd: track.lyricsEnd,
    userAgent: track.userAgent,
    contentType: track.contentType,
    headers: track.headers,
  }
  if (isSabrStreamingInfo(info)) {
    base.sabr = {
      videoId: info.videoId,
      serverAbrStreamingUrl: info.serverAbrStreamingUrl,
      videoPlaybackUstreamerConfig: info.videoPlaybackUstreamerConfig,
      formats: info.formats.map(toNativeFormat),
      poToken: info.poToken,
      clientInfo: info.clientInfo,
      cookie: info.cookie,
      duration: info.duration,
    }
    base.duration ??= info.duration
  } else if (info !== undefined) {
    base.url = info
  } else {
    base.deferred = true
  }
  return base
}

export function fromNativeTrack(native: NativeTrack): QueuedTrack {
  const known = registry.get(native.id)
  if (known) return known
  return {
    id: native.id,
    title: native.title,
    artist: native.artist,
    album: native.album,
    artwork: native.artwork,
    animatedArtwork:
      native.animatedArtworkTall !== undefined
        ? { square: native.animatedArtwork, tall: native.animatedArtworkTall }
        : native.animatedArtwork,
    duration: native.duration,
    startTime: native.startTime,
    endTime: native.endTime,
    lyricsStart: native.lyricsStart,
    lyricsEnd: native.lyricsEnd,
    streamingInfo: native.url ?? '',
    userAgent: native.userAgent,
    contentType: native.contentType,
    headers: native.headers,
  }
}

function withTimeout<T>(promise: Promise<T>, ms: number, what: string) {
  if (ms <= 0) return promise
  return new Promise<T>((resolve, reject) => {
    const timer = setTimeout(
      () => reject(new Error(`${what} timed out after ${ms}ms`)),
      ms
    )
    promise.then(
      (v) => {
        clearTimeout(timer)
        resolve(v)
      },
      (e) => {
        clearTimeout(timer)
        reject(e)
      }
    )
  })
}

function sabrCallbacksFor(trackId: string) {
  const track = registry.get(trackId)
  const info = track ? streamingInfoOf(track) : undefined
  if (!info || !isSabrStreamingInfo(info)) {
    throw new Error(`No SABR track registered for id ${trackId}`)
  }
  return info.callbacks
}

let callbackTimeoutMs = 20000

export function setSabrCallbackTimeout(ms: number): void {
  callbackTimeoutMs = ms
}

const B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'

function toBase64(bytes: Uint8Array): string {
  let out = ''
  for (let i = 0; i < bytes.length; i += 3) {
    const a = bytes[i]!
    const b = bytes[i + 1]
    const c = bytes[i + 2]
    out += B64[a >> 2]
    out += B64[((a & 3) << 4) | ((b ?? 0) >> 4)]
    out += b === undefined ? '=' : B64[((b & 15) << 2) | ((c ?? 0) >> 6)]
    out += c === undefined ? '=' : B64[c & 63]
  }
  return out
}

export async function dispatchMintPoToken(trackId: string): Promise<string> {
  const bytes = await withTimeout(
    sabrCallbacksFor(trackId).onMintPoToken(),
    callbackTimeoutMs,
    'onMintPoToken'
  )
  return toBase64(bytes)
}

export async function dispatchReloadPlayerResponse(
  trackId: string,
  context: NativeReloadPlaybackContext
): Promise<NativeReloadPlayerResponse> {
  const callbacks = sabrCallbacksFor(trackId)
  const response = await withTimeout(
    callbacks.onReloadPlayerResponse(context),
    callbackTimeoutMs,
    'onReloadPlayerResponse'
  )
  const known = registry.get(trackId)
  const info = known ? streamingInfoOf(known) : undefined
  if (info && isSabrStreamingInfo(info)) {
    info.serverAbrStreamingUrl = response.serverAbrStreamingUrl
    info.videoPlaybackUstreamerConfig = response.videoPlaybackUstreamerConfig
  }
  return {
    serverAbrStreamingUrl: response.serverAbrStreamingUrl,
    videoPlaybackUstreamerConfig: response.videoPlaybackUstreamerConfig,
  }
}
