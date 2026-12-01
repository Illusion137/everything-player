import type { HybridObject } from 'react-native-nitro-modules'
import type { NativeTrack } from './EverythingPlayer.nitro'

/**
 * Peer-to-peer transport + media bundling for SharePlay sessions.
 *
 * iOS: MultipeerConnectivity. Android: Google Nearby Connections. Electron: Wi-Fi (UDP discovery + TCP).
 * Sessions are star-shaped: guests connect only to the host, and the host relays everything.
 */

export type NativeSharePlayRole = 'host' | 'guest'

export type NativeSharePlayEventType =
  | 'peer-found'
  | 'peer-lost'
  | 'join-request'
  | 'peer-state'
  | 'message'
  | 'file-progress'
  | 'file-received'
  | 'file-failed'
  | 'error'

export type NativeSharePlayPeerState = 'connecting' | 'connected' | 'disconnected'

export interface NativeSharePlayEvent {
  type: NativeSharePlayEventType
  peerId?: string
  name?: string
  state?: NativeSharePlayPeerState
  /** `message`: the UTF-8 payload passed to `send`. */
  data?: string
  transferId?: string
  /** `file-received`: absolute path of the received file (a temp location the receiver may move). */
  path?: string
  progress?: number
  message?: string
}

export interface NativeMediaFile {
  /** Path relative to the platform's downloads directory (how the receiver should lay it out). */
  name: string
  /** Absolute path on this device. */
  path: string
  size: number
}

export interface NativeMediaBundle {
  trackId: string
  /** Opaque, platform-specific download record (JSON). Only meaningful to the same platform. */
  record: string
  files: NativeMediaFile[]
}

export interface SharePlay extends HybridObject<{
  ios: 'swift'
  android: 'kotlin'
}> {
  /** Host: advertise and accept guests. Guest: browse for hosts. */
  start(role: NativeSharePlayRole, displayName: string): void
  stop(): void
  /** Guest: ask to join a host found via `peer-found`. */
  connect(peerId: string): void
  /** Host: answer a `join-request`. */
  respond(peerId: string, accept: boolean): void
  disconnect(peerId: string): void
  /** Reliable, ordered message. */
  send(peerId: string, data: string): void
  sendFile(peerId: string, transferId: string, path: string): void

  /** Bundle a completed download so it can be sent to peers. `undefined` when the media can't be transferred. */
  exportMedia(trackId: string): Promise<NativeMediaBundle | undefined>
  /**
   * Install received files as a completed download. `files[i].path` is where the file was received.
   * Resolves to the track to play (usually unchanged; some platforms point it at the local file).
   */
  importMedia(track: NativeTrack, record: string, files: NativeMediaFile[]): Promise<NativeTrack>
  /** Delete media installed by `importMedia`. */
  removeMedia(trackId: string): Promise<void>

  setOnEvent(callback: (event: NativeSharePlayEvent) => void): void
}
