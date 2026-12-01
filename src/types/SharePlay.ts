import type { QueuedTrack } from './Track'

export enum SharePlayRole {
  Host = 'host',
  Guest = 'guest',
}

export enum SharePlayStatus {
  Idle = 'idle',
  /** Host: advertising and accepting guests. */
  Hosting = 'hosting',
  /** Guest: looking for hosts. */
  Browsing = 'browsing',
  /** Guest: waiting for the host to accept. */
  Joining = 'joining',
  /** Guest: in a session. */
  Joined = 'joined',
}

export enum SharePlayEvent {
  /** Any part of the session snapshot changed. Payload: `SharePlaySnapshot`. */
  Changed = 'shareplay-changed',
  /** Host only: a guest wants to join. Answer with `SharePlay.respond` unless `autoAccept` is on. */
  JoinRequest = 'shareplay-join-request',
  /** Guest: the host ended the session or the connection dropped. */
  Ended = 'shareplay-ended',
  Error = 'shareplay-error',
}

export interface SharePlayPeer {
  id: string
  name: string
}

export type SharePlayMediaStatus =
  /** The adding device is downloading the media so it can be sent. */
  | 'preparing'
  /** Media is on its way to this device. */
  | 'transferring'
  /** This device can play it. */
  | 'ready'
  | 'failed'

export interface SharePlayQueueItem {
  id: string
  track: QueuedTrack
  addedBy: SharePlayPeer
  /** `media`: played from bytes sent by the adding device. `stream`: every device streams the URL itself. */
  mode: 'media' | 'stream'
  status: SharePlayMediaStatus
  /** 0..1 while transferring. */
  progress: number
}

export interface SharePlaySnapshot {
  role?: SharePlayRole
  status: SharePlayStatus
  /** This device. */
  self?: SharePlayPeer
  /** Guest: the host it joined (or is joining). */
  host?: SharePlayPeer
  /** Guest while browsing: hosts that can be joined. */
  hosts: SharePlayPeer[]
  /** Everyone in the session other than this device. */
  peers: SharePlayPeer[]
  queue: SharePlayQueueItem[]
  /** Id of the item playing in the session. */
  currentId?: string
  playing: boolean
  /** Guest: estimated playback offset from the host in seconds (positive = ahead). */
  drift?: number
}

export interface SharePlayHostOptions {
  /** Name other devices see. */
  name: string
  /** Accept every guest without emitting `JoinRequest`. Default `true`. */
  autoAccept?: boolean
}

export interface SharePlayBrowseOptions {
  /** Name the host sees. */
  name: string
}

export interface SharePlayErrorEvent {
  code: string
  message: string
}

export interface SharePlayEndedEvent {
  reason: string
}

export interface SharePlayEventPayloadByEvent {
  [SharePlayEvent.Changed]: SharePlaySnapshot
  [SharePlayEvent.JoinRequest]: SharePlayPeer
  [SharePlayEvent.Ended]: SharePlayEndedEvent
  [SharePlayEvent.Error]: SharePlayErrorEvent
}
