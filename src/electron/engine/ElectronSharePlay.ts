import type { SharePlayBackend } from '../../internal/native'
import type { NativeTrack } from '../../specs/EverythingPlayer.nitro'
import type {
  NativeMediaBundle,
  NativeMediaFile,
  NativeSharePlayEvent,
  NativeSharePlayRole,
} from '../../specs/SharePlay.nitro'
import type { HostBridge, SharePlayRequest } from '../shared'
import { downloadsEngine } from './ElectronDownloads'
import { getHost } from './host'

const NO_HOST =
  'SharePlay on Electron needs the main-process host: call setupEverythingPlayer() in main and exposeEverythingPlayer() in preload'

/** Renderer side of SharePlay: the Wi-Fi transport lives in the main process (see sharePlayMain.ts). */
export class ElectronSharePlay implements SharePlayBackend {
  private onEvent: ((event: NativeSharePlayEvent) => void) | undefined
  private unsubscribe: (() => void) | undefined
  private bridge: Promise<HostBridge> | undefined

  private ensureBridge(): Promise<HostBridge> {
    this.bridge ??= getHost().then((host) => {
      const bridge = host.bridge
      if (!bridge?.sharePlay || !bridge.onSharePlayEvent) throw new Error(NO_HOST)
      this.unsubscribe ??= bridge.onSharePlayEvent((e) => this.onEvent?.(e as NativeSharePlayEvent))
      return bridge
    })
    this.bridge.catch(() => {
      this.bridge = undefined
    })
    return this.bridge
  }

  private request(request: SharePlayRequest): void {
    this.ensureBridge()
      .then((bridge) => bridge.sharePlay!(request))
      .catch((e) => this.onEvent?.({ type: 'error', message: e instanceof Error ? e.message : String(e) }))
  }

  start(role: NativeSharePlayRole, displayName: string): void {
    this.request({ op: 'start', role, name: displayName })
  }

  stop(): void {
    this.request({ op: 'stop' })
  }

  connect(peerId: string): void {
    this.request({ op: 'connect', peerId })
  }

  respond(peerId: string, accept: boolean): void {
    this.request({ op: 'respond', peerId, accept })
  }

  disconnect(peerId: string): void {
    this.request({ op: 'disconnect', peerId })
  }

  send(peerId: string, data: string): void {
    this.request({ op: 'send', peerId, data })
  }

  sendFile(peerId: string, transferId: string, path: string): void {
    this.request({ op: 'sendFile', peerId, transferId, path })
  }

  exportMedia(trackId: string): Promise<NativeMediaBundle | undefined> {
    return downloadsEngine().exportBundle(trackId)
  }

  importMedia(track: NativeTrack, record: string, files: NativeMediaFile[]): Promise<NativeTrack> {
    return downloadsEngine().importBundle(track, record, files)
  }

  removeMedia(trackId: string): Promise<void> {
    return downloadsEngine().remove(trackId)
  }

  setOnEvent(callback: (event: NativeSharePlayEvent) => void): void {
    this.onEvent = callback
    void this.ensureBridge().catch(() => {})
  }
}
