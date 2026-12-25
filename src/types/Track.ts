import type { ImageRequireSource } from 'react-native'

export interface SabrFormat {
  itag: number
  lastModified: string
  xtags?: string
  mimeType?: string
  bitrate: number
  averageBitrate?: number
  approxDurationMs: number | string
  contentLength?: number | string
  width?: number
  height?: number
  fps?: number
  quality?: string
  qualityLabel?: string
  audioQuality?: string
  audioSampleRate?: number | string
  audioChannels?: number
  audioTrackId?: string
  language?: string
  isDrc?: boolean
  isVb?: boolean
  isSr?: boolean
  isHdr?: boolean
  isDubbed?: boolean
  isAutoDubbed?: boolean
  isDescriptive?: boolean
  isSecondary?: boolean
  isOriginal?: boolean
}

export interface ReloadPlaybackContext {
  reloadPlaybackParams?: { token?: string }
}

export interface ReloadPlayerResponse {
  videoPlaybackUstreamerConfig: string
  serverAbrStreamingUrl: string
}

export interface SabrCallbacks {
  onMintPoToken: () => Promise<Uint8Array>
  onReloadPlayerResponse: (
    playbackContext: ReloadPlaybackContext
  ) => Promise<ReloadPlayerResponse>
}

export interface SabrStreamingInfo {
  videoId: string
  serverAbrStreamingUrl: string
  videoPlaybackUstreamerConfig: string
  formats: SabrFormat[]
  poToken: string
  clientInfo: { clientName: number; clientVersion: string }
  cookie?: string
  duration: number
  callbacks: SabrCallbacks
}

export type StreamingInfo = string | SabrStreamingInfo

/**
 * Resolves a track's media on demand. Called at most once per track, only when the track enters the
 * playback window (previous, current, next). If it throws, the track is removed from the queue and
 * `Event.PlaybackTrackResolveFailed` is emitted.
 */
export type StreamingInfoResolver = () => Promise<StreamingInfo>

export type Artwork = string | ImageRequireSource

export type AnimatedArtwork = Artwork | { square?: Artwork; tall?: Artwork }

export interface Track {
  id?: string
  title: string
  artist: string
  album?: string
  artwork?: Artwork
  animatedArtwork?: AnimatedArtwork
  duration?: number
  startTime?: number
  endTime?: number
  /**
   * Media time (seconds) where the first lyric line starts. DJ crossfade tries to finish bringing this
   * track in before its vocals begin.
   */
  lyricsStart?: number
  /**
   * Media time (seconds) where the last lyric line ends. DJ crossfade never starts mixing out of this
   * track before this point.
   */
  lyricsEnd?: number
  /** A URL, SABR info, or an async resolver for either (see `StreamingInfoResolver`). */
  streamingInfo: StreamingInfo | StreamingInfoResolver
  /**
   * Fetches better artwork once the track enters the playback window; the result replaces `artwork`.
   * Errors are ignored and the original artwork is kept.
   */
  upgradeArtwork?: () => Promise<Artwork>
  userAgent?: string
  contentType?: string
  headers?: Record<string, string>
  otherData?: Record<string, any>
}

export type QueuedTrack = Track & { id: string }

export function isSabrStreamingInfo(
  info: StreamingInfo | StreamingInfoResolver | undefined
): info is SabrStreamingInfo {
  return (
    typeof info === 'object' &&
    info !== null &&
    typeof info.serverAbrStreamingUrl === 'string'
  )
}
