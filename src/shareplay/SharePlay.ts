import DownloadManager from '../DownloadManager'
import { Emitter } from '../internal/Emitter'
import { nativeSharePlay, type SharePlayBackend } from '../internal/native'
import { registerTrack, toNativeTrack } from '../internal/tracks'
import type { NativeMediaBundle, NativeSharePlayEvent } from '../specs/SharePlay.nitro'
import type { NativeTrack } from '../specs/EverythingPlayer.nitro'
import * as TrackPlayer from '../TrackPlayer'
import { DownloadState, State } from '../types/enums'
import { DownloadEvent, Event, type EmitterSubscription } from '../types/Event'
import {
  SharePlayEvent,
  SharePlayRole,
  SharePlayStatus,
  type SharePlayBrowseOptions,
  type SharePlayEventPayloadByEvent,
  type SharePlayHostOptions,
  type SharePlayMediaStatus,
  type SharePlayPeer,
  type SharePlayQueueItem,
  type SharePlaySnapshot,
} from '../types/SharePlay'
import type { QueuedTrack, Track } from '../types/Track'
import {
  decode,
  encode,
  PROTOCOL_VERSION,
  sanitizeTrack,
  type AnyMessage,
  type GuestMessage,
  type HostMessage,
  type WireFile,
  type WireItem,
  type WireMode,
  type WirePeer,
  type WireStateItem,
} from './protocol'

const HOST_ID = 'host'
/** Host broadcasts its playback position this often. */
const HEARTBEAT_MS = 1000
/** Guest re-checks its sync this often. */
const SYNC_MS = 500
const PING_MS = 2000
const CLOCK_SAMPLES = 12
/** Beyond this the guest seeks; below it the guest nudges its rate. */
const SEEK_THRESHOLD = 0.3
const NUDGE_THRESHOLD = 0.035
const MAX_NUDGE = 0.05
const PROGRESS_EMIT_MS = 200

interface Item {
  id: string
  /** Track as it travels on the wire (sanitized). */
  native: NativeTrack
  /** The original track, when this device added it. */
  own?: QueuedTrack
  by: WirePeer
  mode: WireMode
  status: SharePlayMediaStatus
  progress: number
  /** What this device hands to its player. */
  playable?: QueuedTrack
  hostReady: boolean
}

interface Incoming {
  trackId: string
  from: string
  record: string
  files: WireFile[]
  received: (string | undefined)[]
}

interface GuestPeer extends WirePeer {
  hello: boolean
  has: Set<string>
}

interface HostState {
  seq: number
  current?: string
  playing: boolean
  position: number
  at: number
  rate: number
}

const emitter = new Emitter<SharePlayEventPayloadByEvent>(() => {})

let backend: SharePlayBackend | undefined
let role: SharePlayRole | undefined
let status = SharePlayStatus.Idle
let selfPeer: WirePeer | undefined
let hostPeer: WirePeer | undefined
let autoAccept = true

const hosts = new Map<string, WirePeer>()
const guests = new Map<string, GuestPeer>()
const pendingNames = new Map<string, string>()
let guestPeers: WirePeer[] = []

let order: string[] = []
const items = new Map<string, Item>()
/** Guest: own tracks still being prepared, not yet announced to the host. */
const pendingOwn = new Map<string, Item>()

const bundles = new Map<string, Promise<NativeMediaBundle | undefined>>()
const createdDownloads = new Set<string>()
const imported = new Set<string>()
const incoming = new Map<string, Incoming>()
const transferToTrack = new Map<string, string>()
const earlyFiles = new Map<string, string>()

let hostState: HostState | undefined
let stateSeq = 0
let clockSamples: { rtt: number; offset: number }[] = []
let clockOffset = 0
let drift: number | undefined
let syncing = false

let heartbeat: ReturnType<typeof setInterval> | undefined
let syncTimer: ReturnType<typeof setInterval> | undefined
let pingTimer: ReturnType<typeof setInterval> | undefined
let progressTimer: ReturnType<typeof setTimeout> | undefined
let playerSubs: EmitterSubscription[] = []

// ---------------------------------------------------------------- helpers

function sp(): SharePlayBackend {
  if (!backend) {
    backend = nativeSharePlay()
    backend.setOnEvent(onNativeEvent)
  }
  return backend
}

function fail(code: string, e: unknown): void {
  const message = e instanceof Error ? e.message : String(e)
  emitter.emit(SharePlayEvent.Error, { code, message })
}

function newId(): string {
  return `${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`
}

function hostNow(): number {
  return Date.now() + clockOffset
}

function send(peerId: string, message: AnyMessage): void {
  try {
    sp().send(peerId, encode(message))
  } catch (e) {
    fail('send-failed', e)
  }
}

function broadcast(message: HostMessage, except?: string): void {
  for (const g of guests.values()) {
    if (g.hello && g.id !== except) send(g.id, message)
  }
}

const rejectCallback = () =>
  Promise.reject(new Error('SharePlay media is played from a local copy and has no SABR source'))

/** A playable track for media this device didn't add (its SABR callbacks are never needed). */
function toPlayable(native: NativeTrack): QueuedTrack {
  const base = {
    id: native.id,
    title: native.title,
    artist: native.artist,
    album: native.album,
    artwork: native.artwork,
    duration: native.duration,
    startTime: native.startTime,
    endTime: native.endTime,
    lyricsStart: native.lyricsStart,
    lyricsEnd: native.lyricsEnd,
    userAgent: native.userAgent,
    contentType: native.contentType,
    headers: native.headers,
  }
  if (native.sabr) {
    const s = native.sabr
    return {
      ...base,
      streamingInfo: {
        videoId: s.videoId,
        serverAbrStreamingUrl: s.serverAbrStreamingUrl,
        videoPlaybackUstreamerConfig: s.videoPlaybackUstreamerConfig,
        formats: s.formats,
        poToken: s.poToken,
        clientInfo: s.clientInfo,
        cookie: s.cookie,
        duration: s.duration,
        callbacks: { onMintPoToken: rejectCallback, onReloadPlayerResponse: rejectCallback },
      },
    }
  }
  return { ...base, streamingInfo: native.url ?? '' }
}

function snapshotItem(item: Item): SharePlayQueueItem {
  return {
    id: item.id,
    track: item.own ?? item.playable ?? toPlayable(item.native),
    addedBy: { id: item.by.id, name: item.by.name },
    mode: item.mode,
    status: item.status,
    progress: item.progress,
  }
}

export function getSnapshot(): SharePlaySnapshot {
  const queue = order.map((id) => items.get(id)).filter((i): i is Item => !!i)
  const peers: SharePlayPeer[] =
    role === SharePlayRole.Host
      ? [...guests.values()].filter((g) => g.hello).map(({ id, name }) => ({ id, name }))
      : guestPeers.filter((p) => p.id !== selfPeer?.id)
  return {
    role,
    status,
    self: selfPeer,
    host: hostPeer,
    hosts: [...hosts.values()],
    peers,
    queue: [...queue, ...pendingOwn.values()].map(snapshotItem),
    currentId: role === SharePlayRole.Host ? TrackPlayer.getActiveTrack()?.id : hostState?.current,
    playing: role === SharePlayRole.Host ? isHostPlaying() : (hostState?.playing ?? false),
    drift,
  }
}

function changed(): void {
  emitter.emit(SharePlayEvent.Changed, getSnapshot())
}

function changedSoon(): void {
  if (progressTimer !== undefined) return
  progressTimer = setTimeout(() => {
    progressTimer = undefined
    changed()
  }, PROGRESS_EMIT_MS)
}

function sameIds(a: { id: string }[], b: { id: string }[]): boolean {
  return a.length === b.length && a.every((t, i) => t.id === b[i]!.id)
}

/** Point the local player at `tracks` without restarting the active one when it's still there. */
function applyQueue(tracks: QueuedTrack[]): void {
  if (sameIds(TrackPlayer.getQueue(), tracks)) return
  TrackPlayer.setQueue(tracks)
}

// ---------------------------------------------------------------- media

function waitForDownload(trackId: string): Promise<void> {
  return new Promise((resolve, reject) => {
    let sub: EmitterSubscription | undefined
    const check = (state: DownloadState | undefined, message?: string): boolean => {
      if (state === DownloadState.Completed) {
        sub?.remove()
        resolve()
        return true
      }
      if (state === DownloadState.Failed || state === DownloadState.Cancelled) {
        sub?.remove()
        reject(new Error(message ?? `Download ${state}`))
        return true
      }
      return false
    }
    sub = DownloadManager.addEventListener(DownloadEvent.DownloadChanged, (d) => {
      if (d.trackId === trackId) check(d.state, d.error?.message)
    })
    const d = DownloadManager.getDownload(trackId)
    check(d?.state, d?.error?.message)
  })
}

/** Download (if needed) and bundle a track this device owns. Memoized per track. */
function ensureBundle(item: Item): Promise<NativeMediaBundle | undefined> {
  let p = bundles.get(item.id)
  if (p) return p
  p = (async () => {
    if (imported.has(item.id)) return sp().exportMedia(item.id)
    const own = item.own
    if (!own) return undefined
    const existing = DownloadManager.getDownload(own.id)
    if (existing?.state !== DownloadState.Completed) {
      if (!existing) createdDownloads.add(own.id)
      const started = await DownloadManager.download(own)
      if (started.state !== DownloadState.Completed) await waitForDownload(own.id)
    }
    return sp().exportMedia(own.id)
  })()
  bundles.set(item.id, p)
  p.catch(() => bundles.delete(item.id))
  return p
}

function sendBundle(peerId: string, bundle: NativeMediaBundle, from: 'host' | 'guest'): void {
  const files: WireFile[] = bundle.files.map((f) => ({
    name: f.name,
    size: f.size,
    transferId: `${newId()}`,
  }))
  const message = { t: 'media' as const, trackId: bundle.trackId, record: bundle.record, files }
  send(peerId, from === 'host' ? (message as HostMessage) : (message as GuestMessage))
  bundle.files.forEach((f, i) => {
    try {
      sp().sendFile(peerId, files[i]!.transferId, f.path)
    } catch (e) {
      fail('send-file-failed', e)
    }
  })
}

function onMediaManifest(from: string, m: { trackId: string; record: string; files: WireFile[] }): void {
  const entry: Incoming = {
    trackId: m.trackId,
    from,
    record: m.record,
    files: m.files,
    received: m.files.map(() => undefined),
  }
  incoming.set(m.trackId, entry)
  m.files.forEach((f, i) => {
    transferToTrack.set(f.transferId, m.trackId)
    const early = earlyFiles.get(f.transferId)
    if (early) {
      earlyFiles.delete(f.transferId)
      entry.received[i] = early
    }
  })
  const item = items.get(m.trackId)
  if (item && item.status !== 'ready') {
    item.status = 'transferring'
    item.progress = 0
    changedSoon()
  }
  void maybeImport(entry)
}

async function maybeImport(entry: Incoming): Promise<void> {
  if (entry.received.some((p) => p === undefined)) return
  incoming.delete(entry.trackId)
  entry.files.forEach((f) => transferToTrack.delete(f.transferId))
  const item = items.get(entry.trackId)
  if (!item) return
  try {
    const files = entry.files.map((f, i) => ({ name: f.name, size: f.size, path: entry.received[i]! }))
    const native = await sp().importMedia(item.native, entry.record, files)
    imported.add(item.id)
    item.playable = toPlayable(native)
    item.status = 'ready'
    item.progress = 1
  } catch (e) {
    item.status = 'failed'
    fail('import-failed', e)
    changed()
    return
  }
  if (role === SharePlayRole.Host) {
    item.hostReady = true
    syncHostQueue()
    relayToGuests(item, entry.from)
    broadcastState()
  } else {
    send(hostPeer?.id ?? '', { t: 'have', trackId: item.id })
    syncGuest()
  }
  changed()
}

function onFileReceived(transferId: string, path: string): void {
  const trackId = transferToTrack.get(transferId)
  const entry = trackId ? incoming.get(trackId) : undefined
  if (!entry) {
    earlyFiles.set(transferId, path)
    return
  }
  const index = entry.files.findIndex((f) => f.transferId === transferId)
  if (index >= 0) entry.received[index] = path
  void maybeImport(entry)
}

function onFileProgress(transferId: string, progress: number): void {
  const trackId = transferToTrack.get(transferId)
  const entry = trackId ? incoming.get(trackId) : undefined
  const item = trackId ? items.get(trackId) : undefined
  if (!entry || !item) return
  const total = entry.files.reduce((n, f) => n + f.size, 0) || 1
  const index = entry.files.findIndex((f) => f.transferId === transferId)
  let done = 0
  entry.files.forEach((f, i) => {
    if (entry.received[i] !== undefined) done += f.size
    else if (i === index) done += f.size * progress
  })
  item.progress = Math.min(0.99, done / total)
  changedSoon()
}

// ---------------------------------------------------------------- host

function isHostPlaying(): boolean {
  return TrackPlayer.getPlaybackState().state === State.Playing
}

function wireItem(item: Item): WireStateItem {
  return { id: item.id, track: item.native, by: item.by, mode: item.mode, hostReady: item.hostReady }
}

function broadcastState(): void {
  if (role !== SharePlayRole.Host) return
  stateSeq += 1
  const active = TrackPlayer.getActiveTrack()
  const peers: WirePeer[] = [
    selfPeer!,
    ...[...guests.values()].filter((g) => g.hello).map(({ id, name }) => ({ id, name })),
  ]
  broadcast({
    t: 'state',
    seq: stateSeq,
    items: order.map((id) => items.get(id)).filter((i): i is Item => !!i).map(wireItem),
    current: active?.id,
    playing: isHostPlaying(),
    position: TrackPlayer.getProgress().position,
    at: Date.now(),
    rate: TrackPlayer.getRate(),
    peers,
  })
}

/** The host's player holds every session item the host can play, in session order. */
function syncHostQueue(): void {
  const playable = order
    .map((id) => items.get(id))
    .filter((i): i is Item => !!i && !!i.playable)
    .map((i) => i.playable!)
  applyQueue(playable)
}

/** Send media for the given items (in order) to one guest. */
async function shipTo(peerId: string, list: Item[]): Promise<void> {
  for (const item of list) {
    const guest = guests.get(peerId)
    if (!guest || guest.has.has(item.id) || item.mode !== 'media' || !item.hostReady) continue
    if (item.by.id === peerId) {
      guest.has.add(item.id)
      continue
    }
    try {
      const bundle = await ensureBundle(item)
      if (!bundle) {
        switchToStream(item)
        continue
      }
      if (!guests.has(peerId)) return
      guest.has.add(item.id)
      sendBundle(peerId, bundle, 'host')
    } catch (e) {
      fail('prepare-failed', e)
    }
  }
}

/** The media couldn't be bundled: everyone streams the source instead. */
function switchToStream(item: Item): void {
  if (item.mode === 'stream') return
  item.mode = 'stream'
  if (item.own) item.native = sanitizeTrack(toNativeTrack(item.own), 'stream')
  broadcastState()
  changed()
}

function itemsFromCurrent(): Item[] {
  const list = order.map((id) => items.get(id)).filter((i): i is Item => !!i)
  const current = TrackPlayer.getActiveTrack()?.id
  const at = Math.max(0, list.findIndex((i) => i.id === current))
  return [...list.slice(at), ...list.slice(0, at)]
}

function relayToGuests(item: Item, except?: string): void {
  for (const g of guests.values()) {
    if (g.hello && g.id !== except) void shipTo(g.id, [item])
  }
}

function insertOrder(ids: string[], before?: number): void {
  const fresh = ids.filter((id) => !order.includes(id))
  const at = before !== undefined && before >= 0 && before <= order.length ? before : order.length
  order.splice(at, 0, ...fresh)
}

function hostAdd(tracks: QueuedTrack[], before: number | undefined): void {
  const ids: string[] = []
  for (const own of tracks) {
    if (items.has(own.id)) continue
    items.set(own.id, {
      id: own.id,
      native: sanitizeTrack(toNativeTrack(own), 'media'),
      own,
      by: selfPeer!,
      mode: 'media',
      status: 'ready',
      progress: 1,
      playable: own,
      hostReady: true,
    })
    ids.push(own.id)
  }
  insertOrder(ids, before)
  syncHostQueue()
  broadcastState()
  changed()
  for (const id of ids) relayToGuests(items.get(id)!)
}

function onHostMessage(peerId: string, m: GuestMessage): void {
  const guest = guests.get(peerId)
  if (!guest) return
  switch (m.t) {
    case 'hello': {
      if (m.v !== PROTOCOL_VERSION) {
        send(peerId, { t: 'end', reason: 'incompatible-version' })
        sp().disconnect(peerId)
        return
      }
      guest.name = m.name || guest.name
      guest.hello = true
      send(peerId, { t: 'welcome', v: PROTOCOL_VERSION, you: peerId, host: selfPeer! })
      broadcastState()
      changed()
      void shipTo(peerId, itemsFromCurrent())
      return
    }
    case 'ping':
      send(peerId, { t: 'pong', a: m.a, b: Date.now() })
      return
    case 'add': {
      const ids: string[] = []
      for (const w of m.items) {
        if (items.has(w.id)) continue
        const stream = w.mode === 'stream'
        items.set(w.id, {
          id: w.id,
          native: w.track,
          by: { id: peerId, name: guest.name },
          mode: w.mode,
          status: stream ? 'ready' : 'transferring',
          progress: stream ? 1 : 0,
          playable: stream ? toPlayable(w.track) : undefined,
          hostReady: stream,
        })
        guest.has.add(w.id)
        ids.push(w.id)
      }
      insertOrder(ids, m.before)
      syncHostQueue()
      broadcastState()
      changed()
      return
    }
    case 'media':
      onMediaManifest(peerId, m)
      return
    case 'have':
      guest.has.add(m.trackId)
      return
  }
}

function startHostTimers(): void {
  heartbeat = setInterval(broadcastState, HEARTBEAT_MS)
  const onPlayer = () => {
    broadcastState()
    changed()
  }
  playerSubs = [
    TrackPlayer.addEventListener(Event.PlaybackState, onPlayer),
    TrackPlayer.addEventListener(Event.PlaybackActiveTrackChanged, onPlayer),
  ]
}

// ---------------------------------------------------------------- guest

function onGuestMessage(m: HostMessage): void {
  switch (m.t) {
    case 'welcome':
      selfPeer = { id: m.you, name: selfPeer?.name ?? '' }
      // Keep the transport id (what messages are addressed to); the host's own id is only a label.
      if (hostPeer) hostPeer = { id: hostPeer.id, name: m.host.name || hostPeer.name }
      status = SharePlayStatus.Joined
      startGuestTimers()
      changed()
      return
    case 'pong': {
      const c = Date.now()
      clockSamples.push({ rtt: c - m.a, offset: m.b - (m.a + c) / 2 })
      if (clockSamples.length > CLOCK_SAMPLES) clockSamples.shift()
      clockOffset = clockSamples.reduce((best, s) => (s.rtt < best.rtt ? s : best)).offset
      return
    }
    case 'state':
      if (hostState && m.seq <= hostState.seq) return
      hostState = { seq: m.seq, current: m.current, playing: m.playing, position: m.position, at: m.at, rate: m.rate }
      guestPeers = m.peers.map((p) => (p.id === HOST_ID && hostPeer ? hostPeer : p))
      mergeState(m.items)
      syncGuest()
      changed()
      return
    case 'media':
      onMediaManifest(hostPeer?.id ?? '', m)
      return
    case 'end':
      void endGuest(m.reason)
      return
  }
}

function mergeState(list: WireStateItem[]): void {
  const next = new Set(list.map((w) => w.id))
  for (const id of order) if (!next.has(id)) items.delete(id)
  order = list.map((w) => w.id)
  for (const w of list) {
    const own = pendingOwn.get(w.id)
    if (own) {
      pendingOwn.delete(w.id)
      own.mode = w.mode
      own.hostReady = w.hostReady
      items.set(w.id, own)
      continue
    }
    const existing = items.get(w.id)
    if (existing) {
      existing.hostReady = w.hostReady
      existing.mode = w.mode
      if (w.mode === 'stream' && !existing.playable) {
        existing.native = w.track
        existing.playable = toPlayable(w.track)
        existing.status = 'ready'
        existing.progress = 1
      }
      continue
    }
    const stream = w.mode === 'stream'
    items.set(w.id, {
      id: w.id,
      native: w.track,
      by: w.by,
      mode: w.mode,
      status: stream ? 'ready' : w.hostReady ? 'transferring' : 'preparing',
      progress: stream ? 1 : 0,
      playable: stream ? toPlayable(w.track) : undefined,
      hostReady: w.hostReady,
    })
  }
}

function expectedPosition(s: HostState): number {
  return s.playing ? s.position + ((hostNow() - s.at) / 1000) * s.rate : s.position
}

/** Make the local player match the host: same track, same position, same play state. */
function syncGuest(): void {
  const s = hostState
  if (role !== SharePlayRole.Guest || !s || syncing) return
  const current = s.current ? items.get(s.current) : undefined
  if (!current?.playable) {
    drift = undefined
    if (TrackPlayer.getPlaybackState().state === State.Playing) TrackPlayer.pause()
    return
  }
  const at = order.indexOf(current.id)
  const next = order
    .slice(at + 1)
    .map((id) => items.get(id))
    .find((i) => i?.playable)
  const desired = next?.playable ? [current.playable, next.playable] : [current.playable]
  applyQueue(desired)

  if (TrackPlayer.getActiveTrack()?.id !== current.id) {
    syncing = true
    TrackPlayer.skip(0, expectedPosition(s))
      .catch((e) => fail('sync-failed', e))
      .finally(() => {
        syncing = false
        if (s.playing) TrackPlayer.play()
      })
    return
  }

  const local = TrackPlayer.getPlaybackState().state
  const expected = expectedPosition(s)
  const diff = TrackPlayer.getProgress().position - expected
  drift = diff

  if (!s.playing) {
    if (local === State.Playing || local === State.Buffering) TrackPlayer.pause()
    if (Math.abs(diff) > SEEK_THRESHOLD) TrackPlayer.seekTo(expected)
    if (TrackPlayer.getRate() !== s.rate) TrackPlayer.setRate(s.rate)
    return
  }
  if (local === State.Loading || local === State.Buffering) return
  if (local !== State.Playing) {
    if (Math.abs(diff) > NUDGE_THRESHOLD) TrackPlayer.seekTo(expected)
    TrackPlayer.play()
    return
  }
  if (Math.abs(diff) > SEEK_THRESHOLD) {
    TrackPlayer.setRate(s.rate)
    TrackPlayer.seekTo(expected)
  } else if (Math.abs(diff) > NUDGE_THRESHOLD) {
    const nudge = Math.max(-MAX_NUDGE, Math.min(MAX_NUDGE, diff / 2))
    TrackPlayer.setRate(s.rate * (1 - nudge))
  } else if (TrackPlayer.getRate() !== s.rate) {
    TrackPlayer.setRate(s.rate)
  }
}

function ping(): void {
  if (hostPeer) send(hostPeer.id, { t: 'ping', a: Date.now() })
}

function startGuestTimers(): void {
  clockSamples = []
  for (let i = 0; i < 5; i++) setTimeout(ping, i * 150)
  pingTimer = setInterval(ping, PING_MS)
  syncTimer = setInterval(() => {
    syncGuest()
    if (drift !== undefined) changedSoon()
  }, SYNC_MS)
}

async function guestAdd(tracks: QueuedTrack[], before: number | undefined): Promise<void> {
  const list: Item[] = tracks
    .filter((t) => !items.has(t.id) && !pendingOwn.has(t.id))
    .map((own) => ({
      id: own.id,
      native: sanitizeTrack(toNativeTrack(own), 'media'),
      own,
      by: selfPeer!,
      mode: 'media' as WireMode,
      status: 'preparing' as SharePlayMediaStatus,
      progress: 0,
      playable: own,
      hostReady: false,
    }))
  list.forEach((i) => pendingOwn.set(i.id, i))
  changed()
  let offset = 0
  for (const item of list) {
    let bundle: NativeMediaBundle | undefined
    try {
      bundle = await ensureBundle(item)
    } catch (e) {
      item.status = 'failed'
      fail('prepare-failed', e)
      changed()
      continue
    }
    if (!hostPeer || role !== SharePlayRole.Guest) return
    if (!bundle) {
      item.mode = 'stream'
      item.native = sanitizeTrack(toNativeTrack(item.own!), 'stream')
    }
    item.status = 'ready'
    item.progress = 1
    const wire: WireItem = { id: item.id, track: item.native, by: item.by, mode: item.mode }
    send(hostPeer.id, { t: 'add', items: [wire], before: before !== undefined ? before + offset : undefined })
    offset += 1
    if (bundle) sendBundle(hostPeer.id, bundle, 'guest')
    changed()
  }
}

async function endGuest(reason: string): Promise<void> {
  if (role !== SharePlayRole.Guest) return
  await teardown()
  TrackPlayer.reset()
  emitter.emit(SharePlayEvent.Ended, { reason })
  changed()
}

// ---------------------------------------------------------------- native events

function onNativeEvent(e: NativeSharePlayEvent): void {
  switch (e.type) {
    case 'peer-found':
      if (e.peerId && role === SharePlayRole.Guest) {
        hosts.set(e.peerId, { id: e.peerId, name: e.name ?? 'Unknown' })
        changed()
      }
      return
    case 'peer-lost':
      if (e.peerId && hosts.delete(e.peerId)) changed()
      return
    case 'join-request': {
      if (!e.peerId || role !== SharePlayRole.Host) return
      const peer = { id: e.peerId, name: e.name ?? 'Guest' }
      pendingNames.set(peer.id, peer.name)
      if (autoAccept) sp().respond(peer.id, true)
      else emitter.emit(SharePlayEvent.JoinRequest, peer)
      return
    }
    case 'peer-state':
      if (!e.peerId) return
      if (role === SharePlayRole.Host) onHostPeerState(e.peerId, e.state, e.name)
      else onGuestPeerState(e.peerId, e.state)
      return
    case 'message': {
      if (!e.peerId || e.data === undefined) return
      const m = decode(e.data)
      if (!m) return
      if (role === SharePlayRole.Host) onHostMessage(e.peerId, m as GuestMessage)
      else if (role === SharePlayRole.Guest && e.peerId === hostPeer?.id) onGuestMessage(m as HostMessage)
      return
    }
    case 'file-progress':
      if (e.transferId) onFileProgress(e.transferId, e.progress ?? 0)
      return
    case 'file-received':
      if (e.transferId && e.path) onFileReceived(e.transferId, e.path)
      return
    case 'file-failed': {
      const trackId = e.transferId ? transferToTrack.get(e.transferId) : undefined
      const item = trackId ? items.get(trackId) : undefined
      if (item && item.status !== 'ready') item.status = 'failed'
      fail('transfer-failed', e.message ?? 'File transfer failed')
      changed()
      return
    }
    case 'error':
      fail('transport', e.message ?? 'SharePlay transport error')
      return
  }
}

function onHostPeerState(peerId: string, state: string | undefined, name: string | undefined): void {
  if (state === 'connected') {
    if (!guests.has(peerId)) {
      guests.set(peerId, {
        id: peerId,
        name: name ?? pendingNames.get(peerId) ?? 'Guest',
        hello: false,
        has: new Set(),
      })
    }
    pendingNames.delete(peerId)
    return
  }
  if (state === 'disconnected' && guests.delete(peerId)) {
    for (const [id, entry] of incoming) {
      if (entry.from !== peerId) continue
      incoming.delete(id)
      const item = items.get(id)
      if (item && !item.hostReady) item.status = 'failed'
    }
    broadcastState()
    changed()
  }
}

function onGuestPeerState(peerId: string, state: string | undefined): void {
  if (peerId !== hostPeer?.id) return
  if (state === 'connected') {
    send(peerId, { t: 'hello', v: PROTOCOL_VERSION, name: selfPeer?.name ?? '' })
  } else if (state === 'disconnected') {
    void endGuest('disconnected')
  }
}

// ---------------------------------------------------------------- lifecycle

async function teardown(): Promise<void> {
  if (heartbeat) clearInterval(heartbeat)
  if (syncTimer) clearInterval(syncTimer)
  if (pingTimer) clearInterval(pingTimer)
  if (progressTimer) clearTimeout(progressTimer)
  heartbeat = syncTimer = pingTimer = progressTimer = undefined
  playerSubs.forEach((s) => s.remove())
  playerSubs = []
  try {
    sp().stop()
  } catch {}
  const cleanup: Promise<unknown>[] = []
  for (const id of imported) cleanup.push(sp().removeMedia(id).catch(() => {}))
  for (const id of createdDownloads) cleanup.push(DownloadManager.remove(id).catch(() => {}))
  await Promise.all(cleanup)
  if (TrackPlayer.getRate() !== 1 && role === SharePlayRole.Guest) TrackPlayer.setRate(hostState?.rate ?? 1)

  role = undefined
  status = SharePlayStatus.Idle
  selfPeer = hostPeer = hostState = drift = undefined
  hosts.clear()
  guests.clear()
  pendingNames.clear()
  guestPeers = []
  order = []
  items.clear()
  pendingOwn.clear()
  bundles.clear()
  createdDownloads.clear()
  imported.clear()
  incoming.clear()
  transferToTrack.clear()
  earlyFiles.clear()
  clockSamples = []
  clockOffset = 0
  stateSeq = 0
  syncing = false
}

function assertIdle(): void {
  if (role !== undefined) throw new Error('A SharePlay session is already active; call SharePlay.leave() first')
}

/** Start a session on this device and let guests join. The current queue becomes the session queue. */
export function host(options: SharePlayHostOptions): void {
  assertIdle()
  if (!TrackPlayer.isSetup()) throw new Error('Call TrackPlayer.setupPlayer() before hosting a SharePlay session')
  role = SharePlayRole.Host
  status = SharePlayStatus.Hosting
  autoAccept = options.autoAccept ?? true
  selfPeer = { id: HOST_ID, name: options.name }
  for (const own of TrackPlayer.getQueue()) {
    items.set(own.id, {
      id: own.id,
      native: sanitizeTrack(toNativeTrack(own), 'media'),
      own,
      by: selfPeer,
      mode: 'media',
      status: 'ready',
      progress: 1,
      playable: own,
      hostReady: true,
    })
    order.push(own.id)
  }
  try {
    sp().start('host', options.name)
  } catch (e) {
    void teardown()
    throw e
  }
  startHostTimers()
  changed()
}

/** Look for hosts nearby. Found hosts appear in `getSnapshot().hosts`. */
export function browse(options: SharePlayBrowseOptions): void {
  assertIdle()
  if (!TrackPlayer.isSetup()) throw new Error('Call TrackPlayer.setupPlayer() before joining a SharePlay session')
  role = SharePlayRole.Guest
  status = SharePlayStatus.Browsing
  selfPeer = { id: '', name: options.name }
  try {
    sp().start('guest', options.name)
  } catch (e) {
    void teardown()
    throw e
  }
  changed()
}

/** Guest: join a host from `getSnapshot().hosts`. */
export function join(hostId: string): void {
  if (role !== SharePlayRole.Guest) throw new Error('Call SharePlay.browse() before joining')
  const found = hosts.get(hostId)
  if (!found) throw new Error(`No host with id ${hostId}`)
  hostPeer = found
  status = SharePlayStatus.Joining
  sp().connect(hostId)
  changed()
}

/** Host: answer a `JoinRequest` (only emitted when `autoAccept` is false). */
export function respond(peerId: string, accept: boolean): void {
  if (role !== SharePlayRole.Host) return
  sp().respond(peerId, accept)
  if (!accept) pendingNames.delete(peerId)
}

/** Host: remove a guest from the session. */
export function kick(peerId: string): void {
  if (role !== SharePlayRole.Host) return
  send(peerId, { t: 'end', reason: 'removed' })
  sp().disconnect(peerId)
}

/**
 * Add tracks to the shared queue. Works for the host and for joined guests.
 * The adding device downloads each track and sends the media to everyone else.
 */
export async function addToQueue(tracks: Track | Track[], insertBeforeIndex?: number): Promise<void> {
  const list = (Array.isArray(tracks) ? tracks : [tracks]).map((t) => {
    if (t.id === undefined) t = { ...t, id: `shareplay-${newId()}` }
    return registerTrack(t)
  })
  if (role === SharePlayRole.Host) return hostAdd(list, insertBeforeIndex)
  if (role === SharePlayRole.Guest && status === SharePlayStatus.Joined) return guestAdd(list, insertBeforeIndex)
  throw new Error('Not in a SharePlay session')
}

/** Leave (guest) or end (host) the session. Media received during the session is deleted. */
export async function leave(): Promise<void> {
  if (role === undefined) return
  if (role === SharePlayRole.Host) {
    broadcast({ t: 'end', reason: 'host-ended' })
    const own = order
      .map((id) => items.get(id))
      .filter((i): i is Item => !!i?.own)
      .map((i) => i.own!)
    await teardown()
    applyQueue(own)
  } else {
    await teardown()
    TrackPlayer.reset()
  }
  changed()
}

export function addEventListener<E extends SharePlayEvent>(
  event: E,
  listener: (payload: SharePlayEventPayloadByEvent[E]) => void
): EmitterSubscription {
  return emitter.on(event, listener)
}

const SharePlay = {
  host,
  browse,
  join,
  respond,
  kick,
  addToQueue,
  leave,
  getSnapshot,
  addEventListener,
}

export default SharePlay
