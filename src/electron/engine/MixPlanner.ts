import {
  BANDS,
  FRAME_HOP,
  downbeatAtOrAfter,
  downbeatAtOrBefore,
  type BeatAnalyzer,
  type BeatGrid,
} from './BeatAnalyzer'

export const MIX = {
  prepare: 60,
  planLead: 10,
  planIntervalMs: 1000,
  startLead: 1,
  cue: 20,
  probe: 45,
  alignWindow: 30,
  alignHead: 4.5,
  alignMatch: 1.5,
  alignThreshold: 0.4,
  alignMinOverlap: 0.3,
  alignFade: 3,
  segueFade: 0.03,
  segueGap: 0.3,
  silenceDb: -55,
  silenceSkip: 0.5,
  quietDb: 8,
  minReference: 20,
  minIntroData: 8,
  introScan: 45,
  minBlend: 4,
  minBeats: 8,
  minLyricBeats: 4,
  maxBlend: 30,
  minConfidence: 0.15,
  maxStretch: 0.08,
  gain: 2,
  glideSeconds: 12,
  slideMin: 1.5,
  frameMs: 1000 / 60,
}

export type MixKind = 'align' | 'segue' | 'blend' | 'beat'

export interface MixPlan {
  kind: MixKind
  mixStart: number
  inStart: number
  duration: number
  outFade: number
  inFade: number
  swapAt: number | undefined
  ratio: number
  outGrid: BeatGrid | undefined
  inPeriod: number
  started: boolean
  lastRate: number
  frames: number
}

export interface MixRequest {
  out: BeatAnalyzer
  into: BeatAnalyzer
  outStart: number
  outEnd: number
  position: number
  inStart: number
  inEnd: number | undefined
  fadeLength: number
  rate: number
  sameAlbum: boolean
  vocalsEnd: number | undefined
  vocalsStart: number | undefined
}

interface BeatMatch {
  outGrid: BeatGrid
  inGrid: BeatGrid
  ratio: number
  inPeriod: number
}

function makePlan(
  kind: MixKind,
  mixStart: number,
  inStart: number,
  duration: number,
  outFade: number,
  inFade: number,
  swapAt: number | undefined
): MixPlan {
  return {
    kind,
    mixStart,
    inStart,
    duration,
    outFade,
    inFade,
    swapAt,
    ratio: 1,
    outGrid: undefined,
    inPeriod: 0,
    started: false,
    lastRate: 0,
    frames: 0,
  }
}

export interface MixCache {
  key: string
  offset: number | undefined
}

export function planMix(r: MixRequest, cache?: MixCache): MixPlan | undefined {
  const aligned = align(r, cache)
  if (aligned) return aligned
  if (r.sameAlbum) {
    const segued = segue(r)
    if (segued) return segued
  }
  const match = beatMatch(r)
  return blend(r, match) ?? beat(r, match)
}

const earliest = (r: MixRequest) => Math.max(r.position + MIX.startLead, r.vocalsEnd ?? -Infinity)

function inRoom(r: MixRequest, inStart: number, minimum: number): number {
  if (r.vocalsStart === undefined) return Infinity
  const room = r.vocalsStart - inStart
  return room >= minimum ? room : Infinity
}

/** The longest a mix may run, in the outgoing track's time: the crossfade setting, at the playback rate. */
const cap = (r: MixRequest) => r.fadeLength * r.rate

/** Phrase lengths a beat mix may take, in bars, longest first. */
const PHRASE_BARS = [16, 8, 4, 2, 1]

function flatten(frames: (Float32Array | undefined)[]): { values: Float32Array; valid: Uint8Array } {
  const values = new Float32Array(frames.length * BANDS)
  const valid = new Uint8Array(frames.length)
  frames.forEach((frame, i) => {
    if (!frame) return
    valid[i] = 1
    values.set(frame, i * BANDS)
  })
  return { values, valid }
}

function align(r: MixRequest, cache?: MixCache): MixPlan | undefined {
  const a = r.out.fingerprints(Math.max(r.outStart, r.outEnd - MIX.alignWindow), r.outEnd)
  const b = r.into.fingerprints(r.inStart, r.inStart + MIX.alignHead)
  const key = `${a.base}:${presentCount(a.frames)}:${b.base}:${presentCount(b.frames)}`
  if (cache?.key !== key) {
    const offset = findOffset(a, b)
    if (cache) {
      cache.key = key
      cache.offset = offset
    }
    return alignPlan(r, offset)
  }
  return alignPlan(r, cache.offset)
}

function alignPlan(r: MixRequest, offset: number | undefined): MixPlan | undefined {
  if (offset === undefined) return undefined
  const mixStart = Math.max(r.inStart + offset, earliest(r))
  if (mixStart >= r.outEnd - MIX.alignMinOverlap) return undefined
  const duration = Math.min(r.outEnd - mixStart, MIX.alignFade, cap(r))
  return makePlan('align', mixStart, mixStart - offset, duration, duration, duration, undefined)
}

function findOffset(
  a: { base: number; frames: (Float32Array | undefined)[] },
  b: { base: number; frames: (Float32Array | undefined)[] }
): number | undefined {
  const win = Math.round(MIX.alignMatch / FRAME_HOP)
  const nA = a.frames.length
  const nB = b.frames.length
  const { values: av, valid: aValid } = flatten(a.frames)
  const { values: bv, valid: bValid } = flatten(b.frames)
  let bPresent = 0
  for (let i = 0; i < nB; i++) bPresent += bValid[i]!
  if (nA <= win || nB <= win || bPresent < Math.floor((nB * 9) / 10)) return undefined
  const minValid = Math.floor((win * 4) / 5)

  const dot = (i: number, j: number) => {
    let s = 0
    const x = i * BANDS
    const y = j * BANDS
    for (let k = 0; k < BANDS; k++) s += av[x + k]! * bv[y + k]!
    return s
  }

  const window = (d: number, u: number): number | undefined => {
    if (d < 0 || d + u + win > nA || u + win > nB) return undefined
    let sum = 0
    let valid = 0
    for (let k = 0; k < win; k++) {
      if (aValid[d + u + k] && bValid[u + k]) {
        sum += dot(d + u + k, u + k)
        valid++
      }
    }
    return valid >= minValid ? sum / win : undefined
  }

  let bestScore = -Infinity
  let bestD = -1
  let bestU = 0
  const sims = new Float64Array(nB + 1)
  const counts = new Int32Array(nB + 1)
  for (let d = 0; d < nA - win; d++) {
    const length = Math.min(nA - d, nB)
    for (let k = 0; k < length; k++) {
      const ok = aValid[d + k] && bValid[k]
      sims[k + 1] = sims[k]! + (ok ? dot(d + k, k) : 0)
      counts[k + 1] = counts[k]! + (ok ? 1 : 0)
    }
    for (let u = 0; u <= length - win; u++) {
      if (counts[u + win]! - counts[u]! < minValid) continue
      const score = (sims[u + win]! - sims[u]!) / win
      if (score > bestScore) {
        bestScore = score
        bestD = d
        bestU = u
      }
    }
  }
  if (bestD < 0 || bestScore < MIX.alignThreshold) return undefined

  let shift = 0
  const l = window(bestD - 1, bestU)
  const h = window(bestD + 1, bestU)
  if (l !== undefined && h !== undefined) {
    const denom = l - 2 * bestScore + h
    if (denom < 0) shift = Math.max(-0.5, Math.min(0.5, (0.5 * (l - h)) / denom))
  }
  return (a.base + bestD - b.base + shift) * FRAME_HOP
}

function presentCount(values: readonly unknown[]): number {
  let n = 0
  for (const v of values) if (v !== undefined) n++
  return n
}

function segue(r: MixRequest): MixPlan | undefined {
  const tail = Math.max(r.outStart, r.outEnd - 10)
  const out = r.out.loudness(tail, r.outEnd)
  let end = r.outEnd
  if (out.length > 0 && presentCount(out) >= Math.floor((out.length * 9) / 10)) {
    let last = -1
    for (let i = out.length - 1; i >= 0; i--) {
      if ((out[i] ?? -100) > MIX.silenceDb) {
        last = i
        break
      }
    }
    end = last >= 0 ? Math.min(r.outEnd, tail + (last + 1) * FRAME_HOP + MIX.segueGap) : tail + MIX.segueGap
  }
  const fade = Math.min(MIX.segueFade, cap(r))
  const mixStart = end - fade
  if (mixStart < earliest(r)) return undefined
  return makePlan('segue', mixStart, firstAudible(r), fade, fade, fade, undefined)
}

function firstAudible(r: MixRequest): number {
  const head = r.into.loudness(r.inStart, r.inStart + MIX.maxBlend)
  const first = head.findIndex((v) => (v ?? -100) > MIX.silenceDb)
  if (first < 0) return r.inStart
  for (let i = 0; i < first; i++) if (head[i] === undefined) return r.inStart
  const skip = first * FRAME_HOP
  return skip >= MIX.silenceSkip ? r.inStart + skip - 0.05 : r.inStart
}

function percentile(values: number[], q: number): number {
  const sorted = [...values].sort((x, y) => x - y)
  return sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * q))]!
}

function outroLength(r: MixRequest): number {
  const whole = r.out.loudness(r.outStart, r.outEnd).filter((v): v is number => v !== undefined)
  if (whole.length * FRAME_HOP < MIX.minReference) return 0
  const threshold = percentile(whole, 0.9) - MIX.quietDb
  const tail = r.out.loudness(Math.max(r.outStart, r.outEnd - MIX.maxBlend), r.outEnd)
  if (tail.length === 0 || presentCount(tail) < Math.floor((tail.length * 9) / 10)) return 0
  let quiet = 0
  let first = -1
  for (let i = tail.length - 1; i >= 0; i--) {
    if ((tail[i] ?? threshold) < threshold) quiet++
    if (quiet >= 0.9 * (tail.length - i)) first = i
  }
  return first < 0 ? 0 : (tail.length - first) * FRAME_HOP
}

function introLength(r: MixRequest, start: number): number {
  const head = r.into.loudness(r.inStart, Math.min(r.inEnd ?? Infinity, r.inStart + MIX.introScan))
  let covered = head.findIndex((v) => v === undefined)
  if (covered < 0) covered = head.length
  if (covered * FRAME_HOP < MIX.minIntroData) return 0
  const values = head.slice(0, covered) as number[]
  const threshold = percentile(values, 0.9) - MIX.quietDb
  const sustain = Math.round(1 / FRAME_HOP)
  const skip = Math.max(0, Math.min(covered, Math.round((start - r.inStart) / FRAME_HOP)))
  let loud = 0
  for (let i = skip; i < covered; i++) {
    if (values[i]! >= threshold) loud++
    if (i - sustain >= skip && values[i - sustain]! >= threshold) loud--
    if (i - skip + 1 >= sustain && loud >= 0.9 * sustain) return (i + 1 - sustain - skip) * FRAME_HOP
  }
  return Math.min(MIX.maxBlend, (covered - skip) * FRAME_HOP)
}

function beatMatch(r: MixRequest): BeatMatch | undefined {
  const inTo = Math.min(r.inStart + MIX.cue, r.inEnd ?? Infinity)
  const outGrid = r.out.grid(Math.max(r.outStart, r.position - 30), r.outEnd)
  const inGrid = r.into.grid(r.inStart, inTo)
  if (!outGrid || !inGrid || outGrid.confidence < MIX.minConfidence || inGrid.confidence < MIX.minConfidence) {
    return undefined
  }
  let match: { ratio: number; period: number } | undefined
  for (const multiple of [1, 2, 0.5]) {
    const period = inGrid.period * multiple
    const ratio = period / outGrid.period
    if (Math.abs(Math.log(ratio)) > Math.log(1 + MIX.maxStretch)) continue
    if (!match || Math.abs(Math.log(ratio)) < Math.abs(Math.log(match.ratio))) match = { ratio, period }
  }
  if (!match) return undefined
  return { outGrid, inGrid, ratio: match.ratio, inPeriod: match.period }
}

function blend(r: MixRequest, match: BeatMatch | undefined): MixPlan | undefined {
  const significant = Math.max(MIX.minBlend, r.fadeLength)
  const inFrom = firstAudible(r)
  const outro = outroLength(r)
  const intro = introLength(r, inFrom)
  const useOutro = outro >= significant
  const useIntro = intro >= significant
  if (!useOutro && !useIntro) return undefined
  let duration = Math.min(MIX.maxBlend, cap(r), Math.max(useOutro ? outro : 0, useIntro ? intro : 0, r.fadeLength))
  const minimum = Math.max(MIX.minBlend, r.fadeLength * 0.5)
  duration = Math.min(duration, r.outEnd - earliest(r), (r.outEnd - r.outStart) / 2, inRoom(r, inFrom, minimum))
  if (duration < minimum) return undefined

  const plan = makePlan('blend', r.outEnd - duration, inFrom, duration, 0, 0, undefined)
  if (match) {
    const grid = match.outGrid
    const bar = 4 * grid.period
    // The first downbeat inside the window, so the mix stays within the crossfade.
    let start = downbeatAtOrAfter(grid, r.outEnd - duration)
    if (start < earliest(r)) start += bar
    const inStart = downbeatAtOrAfter(match.inGrid, inFrom)
    if (r.outEnd - start >= minimum && inStart < inFrom + bar + 0.01) {
      plan.mixStart = start
      plan.inStart = inStart
      plan.duration = r.outEnd - start
      plan.ratio = match.ratio
      plan.outGrid = grid
      plan.inPeriod = match.inPeriod
    }
  }
  const d = plan.duration
  plan.outFade = useOutro ? d : Math.min(r.fadeLength, d)
  plan.inFade = useIntro ? Math.min(d, Math.max(1, intro)) : Math.min(r.fadeLength, d)
  let swap = useIntro ? Math.min(d, intro / plan.ratio) : d / 2
  const grid = plan.outGrid
  if (grid) {
    swap = downbeatAtOrBefore(grid, plan.mixStart + swap + 2 * grid.period) - plan.mixStart
    swap = Math.min(d - grid.period, Math.max(grid.period * 4, swap))
  }
  plan.swapAt = Math.max(0, Math.min(d, swap))
  return plan
}

function beat(r: MixRequest, match: BeatMatch | undefined): MixPlan | undefined {
  if (!match) return undefined
  const grid = match.outGrid
  const inStart = downbeatAtOrAfter(match.inGrid, r.inStart)
  const minBars = (r.vocalsEnd === undefined ? MIX.minBeats : MIX.minLyricBeats) / 4
  const room = inRoom(r, inStart, minBars * 4 * match.inPeriod)
  const first = Math.max(r.position + 2 * grid.period, r.vocalsEnd ?? -Infinity)
  // The longest phrase that fits in the crossfade and before the incoming vocals, and starts after now and after the
  // outgoing vocals; none fitting is a plain crossfade.
  let chosen: { bars: number; start: number } | undefined
  for (const bars of PHRASE_BARS) {
    if (bars < minBars || bars * 4 * grid.period > cap(r) + 0.01 || bars * 4 * match.inPeriod > room + 0.01) continue
    const start = downbeatAtOrBefore(grid, r.outEnd - bars * 4 * grid.period)
    if (start >= first) {
      chosen = { bars, start }
      break
    }
  }
  const inTo = Math.min(r.inStart + MIX.cue, r.inEnd ?? Infinity)
  if (!chosen || inStart >= inTo) return undefined
  const duration = chosen.bars * 4 * grid.period
  // The bass goes over on the bar at the middle (the end, for a one-bar mix).
  const swapBars = chosen.bars >= 2 ? Math.floor(chosen.bars / 2) : 1
  const plan = makePlan('beat', chosen.start, inStart, duration, duration / 2, duration / 2, swapBars * 4 * grid.period)
  plan.ratio = match.ratio
  plan.outGrid = grid
  plan.inPeriod = match.inPeriod
  return plan
}
