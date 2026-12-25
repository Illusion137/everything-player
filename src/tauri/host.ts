import { bytes, joinPath, type FileStat, type FileStore, type Host } from '../electron/engine/host'

const PLUGIN = 'plugin:everything-player'
const FILE_SCHEME = 'everything-player-file'
const PROXY_SCHEME = 'everything-player-proxy'

interface TauriInternals {
  invoke(cmd: string, args?: unknown, options?: { headers?: Record<string, string> }): Promise<unknown>
  convertFileSrc(path: string, protocol?: string): string
}

function internals(): TauriInternals {
  const value = (globalThis as { __TAURI_INTERNALS__?: TauriInternals }).__TAURI_INTERNALS__
  if (!value) throw new Error('[react-native-everything-player] not running inside Tauri')
  return value
}

function schemeBase(scheme: string): string {
  return internals().convertFileSrc('', scheme).replace(/\/*$/, '/')
}

function isLocalPath(url: string): boolean {
  return /^[A-Za-z]:[\\/]/.test(url) || /^\/(?!\/)/.test(url) || /^file:\/\//i.test(url)
}

function fileUrlToPath(url: string): string {
  if (!/^file:\/\//i.test(url)) return url
  const path = decodeURIComponent(new URL(url).pathname)
  return /^\/[A-Za-z]:/.test(path) ? path.slice(1) : path
}

class TauriFileStore implements FileStore {
  constructor(readonly root: string) {}

  absolute(path: string): string {
    return joinPath(this.root, path)
  }

  async stat(path: string): Promise<FileStat | null> {
    return (await internals().invoke(`${PLUGIN}|host_stat`, { path })) as FileStat | null
  }

  async read(path: string, start?: number, end?: number): Promise<Uint8Array> {
    return bytes(await internals().invoke(`${PLUGIN}|host_read`, { path, start, end }))
  }

  async write(path: string, data: Uint8Array, append = false): Promise<void> {
    await internals().invoke(`${PLUGIN}|host_write`, data, {
      headers: { 'x-ep-path': encodeURIComponent(path), 'x-ep-append': append ? '1' : '0' },
    })
  }

  async remove(path: string): Promise<void> {
    await internals().invoke(`${PLUGIN}|host_remove`, { path })
  }

  async mkdir(path: string): Promise<void> {
    await internals().invoke(`${PLUGIN}|host_mkdir`, { path })
  }

  async rename(from: string, to: string): Promise<void> {
    await internals().invoke(`${PLUGIN}|host_rename`, { from, to })
  }

  async list(path: string): Promise<string[]> {
    return ((await internals().invoke(`${PLUGIN}|host_list`, { path })) as string[] | null) ?? []
  }
}

/**
 * The engine's host inside a Tauri webview, backed by `tauri-plugin-everything-player`:
 * downloads live in the plugin's folder, remote media is loaded through its proxy scheme
 * (which applies the registered headers and adds CORS) and local paths through Tauri's
 * asset protocol.
 */
export class TauriHost implements Host {
  readonly bridge = undefined
  readonly managesHeaders = true
  private readonly registered = new Map<string, string>()

  constructor(readonly files: FileStore) {}

  fileUrl(path: string): string {
    const encoded = path.split(/[\\/]+/).filter(Boolean).map(encodeURIComponent).join('/')
    return schemeBase(FILE_SCHEME) + encoded
  }

  mediaUrl(url: string, element = false): string {
    if (isLocalPath(url)) return internals().convertFileSrc(fileUrlToPath(url))
    if (!/^https?:/i.test(url)) return url
    return `${schemeBase(PROXY_SCHEME)}${element ? 'e' : 'f'}/${encodeURIComponent(url)}`
  }

  async prepare(url: string, headers: Record<string, string>): Promise<void> {
    if (!/^https?:/i.test(url) || Object.keys(headers).length === 0) return
    const key = JSON.stringify(headers)
    if (this.registered.get(url) === key) return
    this.registered.set(url, key)
    if (this.registered.size > 2048) this.registered.delete(this.registered.keys().next().value!)
    try {
      await internals().invoke(`${PLUGIN}|host_headers`, { url, headers })
    } catch {
      this.registered.delete(url)
    }
  }
}

export async function createTauriHost(): Promise<Host> {
  const info = (await internals().invoke(`${PLUGIN}|host_info`)) as { root: string }
  return new TauriHost(new TauriFileStore(info.root))
}
