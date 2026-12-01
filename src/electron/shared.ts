export const HOST_CHANNEL = 'everything-player:host'
export const SHAREPLAY_CHANNEL = 'everything-player:shareplay'
export const SHAREPLAY_EVENT_CHANNEL = 'everything-player:shareplay-event'
export const FILE_SCHEME = 'everything-player-file'
export const BRIDGE_GLOBAL = 'everythingPlayerHost'

export interface HostInfo {
  version: 1
  root: string
  fileScheme: string
}

export type HostRequest =
  | { op: 'info' }
  | { op: 'stat'; path: string }
  | { op: 'read'; path: string; start?: number; end?: number }
  | { op: 'write'; path: string; data: Uint8Array; append: boolean }
  | { op: 'remove'; path: string }
  | { op: 'mkdir'; path: string }
  | { op: 'rename'; from: string; to: string }
  | { op: 'list'; path: string }
  | { op: 'headers'; url: string; headers: Record<string, string> }

/** SharePlay transport requests (renderer → main). File paths are absolute. */
export type SharePlayRequest =
  | { op: 'start'; role: 'host' | 'guest'; name: string }
  | { op: 'stop' }
  | { op: 'connect'; peerId: string }
  | { op: 'respond'; peerId: string; accept: boolean }
  | { op: 'disconnect'; peerId: string }
  | { op: 'send'; peerId: string; data: string }
  | { op: 'sendFile'; peerId: string; transferId: string; path: string }

/** Mirrors `NativeSharePlayEvent` (kept structural so main doesn't import the Nitro specs). */
export interface SharePlayWireEvent {
  type: string
  peerId?: string
  name?: string
  state?: 'connecting' | 'connected' | 'disconnected'
  data?: string
  transferId?: string
  path?: string
  progress?: number
  message?: string
}

export interface HostBridge {
  invoke(request: HostRequest): Promise<unknown>
  sharePlay?(request: SharePlayRequest): Promise<unknown>
  /** Subscribe to SharePlay transport events; returns an unsubscribe function. */
  onSharePlayEvent?(listener: (event: SharePlayWireEvent) => void): () => void
}
