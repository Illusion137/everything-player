import type { PlaybackTrackResolveFailedEvent } from '../types/Event'
import type { QueuedTrack } from '../types/Track'
import { nativePlayer } from './native'
import {
  clearResolved,
  isDeferred,
  lookupTrack,
  setResolved,
  toNativeTrack,
  validateStreamingInfo,
} from './tracks'

/**
 * Lazily resolves media for the playback window: the current track first, then the next one, then
 * the previous one. Each `StreamingInfoResolver` runs at most once per track id; a track whose
 * resolver throws is removed from the queue. `upgradeArtwork` runs once when a track enters the window.
 */

let onFailed: ((e: PlaybackTrackResolveFailedEvent) => void) | undefined
let running = false
let rerun = false
const inflight = new Map<string, Promise<void>>()
const artworkStarted = new Set<string>()

export function setResolveFailedHandler(handler: (e: PlaybackTrackResolveFailedEvent) => void): void {
  onFailed = handler
}

/** Recompute the window and resolve what's missing. Cheap to call often; runs are coalesced. */
export function refreshWindow(): void {
  if (running) {
    rerun = true
    return
  }
  running = true
  void (async () => {
    try {
      do {
        rerun = false
        for (const id of windowIds()) await ensure(id)
      } while (rerun)
    } finally {
      running = false
    }
  })()
}

/** Ids of the previous, current and next tracks, in resolution order (current, next, previous). */
function windowIds(): string[] {
  const native = nativePlayer()
  const queue = native.getQueue()
  const active = native.getActiveTrackIndex()
  if (active === undefined || queue.length === 0) return []
  const wrap = native.getRepeatMode() === 'queue' && queue.length > 1
  const at = (i: number): number | undefined => {
    if (i >= 0 && i < queue.length) return i
    if (!wrap) return undefined
    return (i + queue.length) % queue.length
  }
  const ids: string[] = []
  for (const i of [active, at(active + 1), at(active - 1)]) {
    const id = i === undefined ? undefined : queue[i]?.id
    if (id !== undefined && !ids.includes(id)) ids.push(id)
  }
  return ids
}

function ensure(id: string): Promise<void> {
  const track = lookupTrack(id)
  if (!track) return Promise.resolve()
  upgradeArtwork(track)
  if (!isDeferred(track)) return Promise.resolve()
  let p = inflight.get(id)
  if (!p) {
    p = resolve(track).finally(() => inflight.delete(id))
    inflight.set(id, p)
  }
  return p
}

/** Resolve a deferred track outside the window (e.g. for a download). Throws if the resolver does. */
export async function resolveNow(track: QueuedTrack): Promise<void> {
  if (!isDeferred(track) || typeof track.streamingInfo !== 'function') return
  const pending = inflight.get(track.id)
  if (pending) {
    await pending
    if (isDeferred(track)) throw new Error(`Could not resolve track ${track.id}`)
    return
  }
  setResolved(track.id, validateStreamingInfo(await track.streamingInfo()))
}

async function resolve(track: QueuedTrack): Promise<void> {
  const resolver = track.streamingInfo
  if (typeof resolver !== 'function') return
  try {
    setResolved(track.id, validateStreamingInfo(await resolver()))
  } catch (e) {
    clearResolved(track.id)
    const native = nativePlayer()
    const queue = native.getQueue()
    const index = queue.findIndex((t) => t.id === track.id)
    if (index >= 0) {
      // Removing the active track loads the one after it. When it was the last track, the engine
      // would fall back to the previous one instead, so stop: the queue has effectively ended.
      const wasLastActive =
        native.getActiveTrackIndex() === index && index === queue.length - 1 && native.getRepeatMode() !== 'queue'
      native.remove([index])
      if (wasLastActive) native.stop()
    }
    onFailed?.({
      track,
      index: index >= 0 ? index : undefined,
      error: { message: e instanceof Error ? e.message : String(e) },
    })
    rerun = true
    return
  }
  const native = nativePlayer()
  if (native.getQueue().some((t) => t.id === track.id)) {
    native.resolveTrack(track.id, toNativeTrack(track))
  }
}

function upgradeArtwork(track: QueuedTrack): void {
  const upgrade = track.upgradeArtwork
  if (!upgrade || artworkStarted.has(track.id)) return
  artworkStarted.add(track.id)
  upgrade()
    .then((artwork) => {
      if (artwork === undefined || artwork === null) return
      track.artwork = artwork
      const native = nativePlayer()
      const queue = native.getQueue()
      const fresh = toNativeTrack(track)
      queue.forEach((t, index) => {
        if (t.id === track.id) native.updateMetadataForTrack(index, fresh)
      })
    })
    .catch(() => {})
}

/** Forget per-track state for ids no longer queued, so re-adding a track upgrades its artwork again. */
export function pruneWindow(liveIds: Iterable<string>): void {
  const live = new Set(liveIds)
  for (const id of artworkStarted) if (!live.has(id)) artworkStarted.delete(id)
}
