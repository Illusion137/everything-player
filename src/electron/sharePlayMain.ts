import { randomUUID } from 'crypto'
import * as dgram from 'dgram'
import { createReadStream, createWriteStream, mkdirSync, promises as fs, type WriteStream } from 'fs'
import * as net from 'net'
import * as os from 'os'
import * as path from 'path'
import type { WebContents } from 'electron'
import { SHAREPLAY_EVENT_CHANNEL, type SharePlayRequest, type SharePlayWireEvent } from './shared'

/**
 * SharePlay over Wi-Fi for Electron (main process).
 *
 * Discovery: the host broadcasts a UDP beacon every second on DISCOVERY_PORT; guests listen for it.
 * Connection: guests open a TCP connection to the port in the beacon.
 * Framing: [u32 header length][u32 body length][header JSON][body bytes].
 */

const DISCOVERY_PORT = 47820
const MAGIC = 'everything-player-shareplay'
const BEACON_MS = 1000
const PEER_TIMEOUT_MS = 4000
const CHUNK = 256 * 1024
const INCOMING_DIR = '.shareplay-incoming'

type Header =
  | { k: 'hello'; id: string; name: string }
  | { k: 'accept'; id: string; name: string }
  | { k: 'reject' }
  | { k: 'msg' }
  | { k: 'fstart'; id: string; size: number }
  | { k: 'fchunk'; id: string }
  | { k: 'fend'; id: string }
  | { k: 'ffail'; id: string; message: string }

interface Beacon {
  m: string
  v: number
  id: string
  name: string
  port: number
}

interface Found {
  id: string
  name: string
  address: string
  port: number
  lastSeen: number
}

interface IncomingFile {
  stream: WriteStream
  size: number
  received: number
  partPath: string
  finalPath: string
  lastProgress: number
}

function encodeFrame(header: Header, body?: Uint8Array): Buffer {
  const h = Buffer.from(JSON.stringify(header), 'utf8')
  const b = body ? Buffer.from(body.buffer, body.byteOffset, body.byteLength) : Buffer.alloc(0)
  const prefix = Buffer.alloc(8)
  prefix.writeUInt32BE(h.length, 0)
  prefix.writeUInt32BE(b.length, 4)
  return Buffer.concat([prefix, h, b])
}

function safe(name: string): string {
  return name.replace(/[^A-Za-z0-9_-]/g, '_')
}

function broadcastAddresses(): string[] {
  const out = new Set<string>(['255.255.255.255'])
  for (const list of Object.values(os.networkInterfaces())) {
    for (const ni of list ?? []) {
      if (ni.family !== 'IPv4' || ni.internal || !ni.netmask) continue
      const ip = ni.address.split('.').map(Number)
      const mask = ni.netmask.split('.').map(Number)
      out.add(ip.map((octet, i) => (octet | (~mask[i]! & 255)) >>> 0).join('.'))
    }
  }
  return [...out]
}

class Connection {
  peerId: string | undefined
  name = ''
  accepted = false
  private buffer: Buffer = Buffer.alloc(0)
  private incoming = new Map<string, IncomingFile>()
  private fileQueue: Promise<void> = Promise.resolve()
  private closed = false

  constructor(
    readonly socket: net.Socket,
    private readonly owner: SharePlayMain
  ) {
    socket.setNoDelay(true)
    socket.on('data', (chunk: Buffer | string) => this.onData(typeof chunk === 'string' ? Buffer.from(chunk) : chunk))
    socket.on('close', () => this.onClose())
    socket.on('error', (e) => this.owner.emit({ type: 'error', peerId: this.peerId, message: e.message }))
  }

  write(header: Header, body?: Uint8Array): boolean {
    if (this.closed) return false
    return this.socket.write(encodeFrame(header, body))
  }

  close(): void {
    this.socket.end()
    this.socket.destroy()
  }

  sendFile(transferId: string, file: string): void {
    this.fileQueue = this.fileQueue.then(() => this.streamFile(transferId, file)).catch(() => {})
  }

  private async streamFile(transferId: string, file: string): Promise<void> {
    if (this.closed) return
    let size: number
    try {
      size = (await fs.stat(file)).size
    } catch (e) {
      this.owner.emit({ type: 'file-failed', peerId: this.peerId, transferId, message: (e as Error).message })
      return
    }
    this.write({ k: 'fstart', id: transferId, size })
    const stream = createReadStream(file, { highWaterMark: CHUNK })
    try {
      for await (const chunk of stream) {
        if (this.closed) {
          stream.destroy()
          return
        }
        if (!this.write({ k: 'fchunk', id: transferId }, chunk as Buffer)) {
          await new Promise<void>((resolve) => {
            const done = () => {
              this.socket.off('drain', done)
              this.socket.off('close', done)
              resolve()
            }
            this.socket.once('drain', done)
            this.socket.once('close', done)
          })
        }
      }
      this.write({ k: 'fend', id: transferId })
    } catch (e) {
      this.write({ k: 'ffail', id: transferId, message: (e as Error).message })
      this.owner.emit({ type: 'file-failed', peerId: this.peerId, transferId, message: (e as Error).message })
    }
  }

  private onData(chunk: Buffer): void {
    this.buffer = this.buffer.length ? Buffer.concat([this.buffer, chunk]) : chunk
    while (this.buffer.length >= 8) {
      const headerLength = this.buffer.readUInt32BE(0)
      const bodyLength = this.buffer.readUInt32BE(4)
      const total = 8 + headerLength + bodyLength
      if (this.buffer.length < total) return
      let header: Header
      try {
        header = JSON.parse(this.buffer.subarray(8, 8 + headerLength).toString('utf8')) as Header
      } catch {
        this.close()
        return
      }
      const body = this.buffer.subarray(8 + headerLength, total)
      this.buffer = this.buffer.subarray(total)
      this.onFrame(header, body)
    }
  }

  private onFrame(header: Header, body: Buffer): void {
    switch (header.k) {
      case 'hello':
        this.owner.onHello(this, header.id, header.name)
        return
      case 'accept':
        this.owner.onAccepted(this, header.id, header.name)
        return
      case 'reject':
        this.owner.emit({ type: 'peer-state', peerId: this.peerId, state: 'disconnected', message: 'rejected' })
        this.close()
        return
      case 'msg':
        if (this.accepted) this.owner.emit({ type: 'message', peerId: this.peerId, data: body.toString('utf8') })
        return
      case 'fstart':
        this.startIncoming(header.id, header.size)
        return
      case 'fchunk': {
        const f = this.incoming.get(header.id)
        if (!f) return
        f.stream.write(Buffer.from(body))
        f.received += body.length
        const progress = f.size > 0 ? f.received / f.size : 1
        if (progress - f.lastProgress >= 0.02) {
          f.lastProgress = progress
          this.owner.emit({ type: 'file-progress', peerId: this.peerId, transferId: header.id, progress })
        }
        return
      }
      case 'fend':
        this.finishIncoming(header.id)
        return
      case 'ffail': {
        const f = this.incoming.get(header.id)
        this.incoming.delete(header.id)
        f?.stream.destroy()
        if (f) fs.rm(f.partPath, { force: true }).catch(() => {})
        this.owner.emit({ type: 'file-failed', peerId: this.peerId, transferId: header.id, message: header.message })
        return
      }
    }
  }

  private startIncoming(transferId: string, size: number): void {
    const dir = path.join(this.owner.root, INCOMING_DIR)
    const finalPath = path.join(dir, safe(transferId))
    const partPath = finalPath + '.part'
    try {
      mkdirSync(dir, { recursive: true })
    } catch {}
    const stream = createWriteStream(partPath)
    stream.on('error', (e) => this.owner.emit({ type: 'file-failed', peerId: this.peerId, transferId, message: e.message }))
    this.incoming.set(transferId, { stream, size, received: 0, partPath, finalPath, lastProgress: 0 })
  }

  private finishIncoming(transferId: string): void {
    const f = this.incoming.get(transferId)
    if (!f) return
    this.incoming.delete(transferId)
    f.stream.end(async () => {
      try {
        await fs.rm(f.finalPath, { force: true })
        await fs.rename(f.partPath, f.finalPath)
        this.owner.emit({ type: 'file-received', peerId: this.peerId, transferId, path: f.finalPath })
      } catch (e) {
        this.owner.emit({ type: 'file-failed', peerId: this.peerId, transferId, message: (e as Error).message })
      }
    })
  }

  private onClose(): void {
    if (this.closed) return
    this.closed = true
    for (const f of this.incoming.values()) {
      f.stream.destroy()
      fs.rm(f.partPath, { force: true }).catch(() => {})
    }
    this.incoming.clear()
    this.owner.onClosed(this)
  }
}

export class SharePlayMain {
  private sender: WebContents | undefined
  private role: 'host' | 'guest' | undefined
  private name = ''
  private selfId = randomUUID()
  private udp: dgram.Socket | undefined
  private server: net.Server | undefined
  private beaconTimer: ReturnType<typeof setInterval> | undefined
  private pruneTimer: ReturnType<typeof setInterval> | undefined
  private readonly found = new Map<string, Found>()
  /** Accepted or pending connections, by peer id. */
  private readonly peers = new Map<string, Connection>()

  constructor(readonly root: string) {}

  emit(event: SharePlayWireEvent): void {
    if (this.sender && !this.sender.isDestroyed()) this.sender.send(SHAREPLAY_EVENT_CHANNEL, event)
  }

  async handle(sender: WebContents, request: SharePlayRequest): Promise<unknown> {
    this.sender = sender
    switch (request.op) {
      case 'start':
        await this.start(request.role, request.name)
        return null
      case 'stop':
        this.stop()
        return null
      case 'connect':
        this.connect(request.peerId)
        return null
      case 'respond':
        this.respond(request.peerId, request.accept)
        return null
      case 'disconnect':
        this.peers.get(request.peerId)?.close()
        return null
      case 'send': {
        const c = this.peers.get(request.peerId)
        if (c?.accepted) c.write({ k: 'msg' }, Buffer.from(request.data, 'utf8'))
        return null
      }
      case 'sendFile': {
        const c = this.peers.get(request.peerId)
        if (c?.accepted) c.sendFile(request.transferId, request.path)
        else this.emit({ type: 'file-failed', peerId: request.peerId, transferId: request.transferId, message: 'Peer not connected' })
        return null
      }
    }
  }

  private async start(role: 'host' | 'guest', name: string): Promise<void> {
    this.stop()
    this.role = role
    this.name = name
    this.selfId = randomUUID()
    await fs.rm(path.join(this.root, INCOMING_DIR), { recursive: true, force: true }).catch(() => {})
    if (role === 'host') await this.startHost()
    else this.startGuest()
  }

  private async startHost(): Promise<void> {
    const server = net.createServer((socket) => {
      new Connection(socket, this)
    })
    this.server = server
    await new Promise<void>((resolve, reject) => {
      server.once('error', reject)
      server.listen(0, () => resolve())
    })
    const port = (server.address() as net.AddressInfo).port
    const udp = dgram.createSocket({ type: 'udp4', reuseAddr: true })
    this.udp = udp
    udp.on('error', (e) => this.emit({ type: 'error', message: `Discovery: ${e.message}` }))
    udp.bind(() => {
      udp.setBroadcast(true)
      const beacon = () => {
        const payload = Buffer.from(JSON.stringify({ m: MAGIC, v: 1, id: this.selfId, name: this.name, port } satisfies Beacon))
        for (const address of broadcastAddresses()) udp.send(payload, DISCOVERY_PORT, address, () => {})
      }
      beacon()
      this.beaconTimer = setInterval(beacon, BEACON_MS)
    })
  }

  private startGuest(): void {
    const udp = dgram.createSocket({ type: 'udp4', reuseAddr: true })
    this.udp = udp
    udp.on('error', (e) => this.emit({ type: 'error', message: `Discovery: ${e.message}` }))
    udp.on('message', (msg, rinfo) => {
      let beacon: Beacon
      try {
        beacon = JSON.parse(msg.toString('utf8')) as Beacon
      } catch {
        return
      }
      if (beacon.m !== MAGIC || beacon.v !== 1 || beacon.id === this.selfId) return
      const known = this.found.get(beacon.id)
      this.found.set(beacon.id, { id: beacon.id, name: beacon.name, address: rinfo.address, port: beacon.port, lastSeen: Date.now() })
      if (!known || known.name !== beacon.name) this.emit({ type: 'peer-found', peerId: beacon.id, name: beacon.name })
    })
    udp.bind(DISCOVERY_PORT)
    this.pruneTimer = setInterval(() => {
      const now = Date.now()
      for (const [id, f] of this.found) {
        if (now - f.lastSeen > PEER_TIMEOUT_MS && !this.peers.has(id)) {
          this.found.delete(id)
          this.emit({ type: 'peer-lost', peerId: id })
        }
      }
    }, 1000)
  }

  private connect(peerId: string): void {
    const f = this.found.get(peerId)
    if (!f || this.role !== 'guest') {
      this.emit({ type: 'peer-state', peerId, state: 'disconnected', message: 'Unknown host' })
      return
    }
    const socket = net.connect(f.port, f.address)
    const c = new Connection(socket, this)
    c.peerId = peerId
    c.name = f.name
    this.peers.set(peerId, c)
    this.emit({ type: 'peer-state', peerId, name: f.name, state: 'connecting' })
    socket.once('connect', () => c.write({ k: 'hello', id: this.selfId, name: this.name }))
  }

  private respond(peerId: string, accept: boolean): void {
    const c = this.peers.get(peerId)
    if (!c || this.role !== 'host') return
    if (!accept) {
      c.write({ k: 'reject' })
      this.peers.delete(peerId)
      c.close()
      return
    }
    c.accepted = true
    c.write({ k: 'accept', id: this.selfId, name: this.name })
    this.emit({ type: 'peer-state', peerId, name: c.name, state: 'connected' })
  }

  onHello(c: Connection, id: string, name: string): void {
    if (this.role !== 'host' || c.peerId) return
    c.peerId = id
    c.name = name
    this.peers.get(id)?.close()
    this.peers.set(id, c)
    this.emit({ type: 'join-request', peerId: id, name })
  }

  onAccepted(c: Connection, _id: string, name: string): void {
    if (this.role !== 'guest' || !c.peerId) return
    c.accepted = true
    this.emit({ type: 'peer-state', peerId: c.peerId, name, state: 'connected' })
  }

  onClosed(c: Connection): void {
    if (!c.peerId || this.peers.get(c.peerId) !== c) return
    this.peers.delete(c.peerId)
    this.emit({ type: 'peer-state', peerId: c.peerId, name: c.name, state: 'disconnected' })
  }

  stop(): void {
    if (this.beaconTimer) clearInterval(this.beaconTimer)
    if (this.pruneTimer) clearInterval(this.pruneTimer)
    this.beaconTimer = this.pruneTimer = undefined
    for (const c of [...this.peers.values()]) c.close()
    this.peers.clear()
    this.found.clear()
    try {
      this.udp?.close()
    } catch {}
    this.udp = undefined
    this.server?.close()
    this.server = undefined
    this.role = undefined
  }
}
