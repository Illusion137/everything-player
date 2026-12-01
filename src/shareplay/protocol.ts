import type { NativeTrack } from '../specs/EverythingPlayer.nitro'

/** Bump when the wire format changes incompatibly. */
export const PROTOCOL_VERSION = 1

export interface WirePeer {
  id: string
  name: string
}

/**
 * - `media`: the adding device sends the media bytes; every device plays its own local copy.
 * - `stream`: the media couldn't be bundled (e.g. Android HLS), so each device streams the URL itself.
 */
export type WireMode = 'media' | 'stream'

export interface WireItem {
  id: string
  track: NativeTrack
  by: WirePeer
  mode: WireMode
}

export interface WireStateItem extends WireItem {
  /** The host has the media and can play it. */
  hostReady: boolean
}

export interface WireFile {
  name: string
  size: number
  transferId: string
}

export type GuestMessage =
  | { t: 'hello'; v: number; name: string }
  | { t: 'add'; items: WireItem[]; before?: number }
  | { t: 'media'; trackId: string; record: string; files: WireFile[] }
  | { t: 'have'; trackId: string }
  | { t: 'ping'; a: number }

export type HostMessage =
  | { t: 'welcome'; v: number; you: string; host: WirePeer }
  | {
      t: 'state'
      seq: number
      items: WireStateItem[]
      current?: string
      playing: boolean
      /** Position (s) of `current` at host time `at` (ms). */
      position: number
      at: number
      rate: number
      peers: WirePeer[]
    }
  | { t: 'media'; trackId: string; record: string; files: WireFile[] }
  | { t: 'pong'; a: number; b: number }
  | { t: 'end'; reason: string }

export type AnyMessage = GuestMessage | HostMessage

export function encode(message: AnyMessage): string {
  return JSON.stringify(message)
}

export function decode(data: string): AnyMessage | undefined {
  try {
    const m = JSON.parse(data)
    return m && typeof m === 'object' && typeof m.t === 'string' ? (m as AnyMessage) : undefined
  } catch {
    return undefined
  }
}

/**
 * Strip what peers don't need (and shouldn't get) before a track leaves the device.
 * Media is played from local files, so request headers, cookies and PoTokens stay home.
 * `stream` items keep their headers because peers must fetch the URL themselves.
 */
export function sanitizeTrack(track: NativeTrack, mode: WireMode): NativeTrack {
  const out: NativeTrack = { ...track }
  if (mode === 'media') {
    delete out.headers
    delete out.userAgent
  }
  if (out.sabr) {
    out.sabr = { ...out.sabr, poToken: '', cookie: undefined }
  }
  return out
}
