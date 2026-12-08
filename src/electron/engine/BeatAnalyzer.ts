const HOP = 0.005

export interface BeatGrid {
  period: number
  anchor: number
  confidence: number
}

export function downbeatAtOrAfter(grid: BeatGrid, time: number): number {
  const bars = Math.ceil((time - grid.anchor) / (4 * grid.period) - 1e-6)
  return grid.anchor + bars * 4 * grid.period
}

export function downbeatAtOrBefore(grid: BeatGrid, time: number): number {
  const bars = Math.floor((time - grid.anchor) / (4 * grid.period) + 1e-6)
  return grid.anchor + bars * 4 * grid.period
}

export const FRAME_HOP = 0.01
export const BANDS = 24
const LOW_HZ = 80
const HIGH_HZ = 8000

class Spectrum {
  readonly size: number
  private readonly window: Float32Array
  private readonly cosTable: Float32Array
  private readonly sinTable: Float32Array
  private readonly bitReverse: Int32Array
  private readonly edges: Int32Array
  private readonly re: Float32Array
  private readonly im: Float32Array

  constructor(sampleRate: number) {
    const n = 1 << Math.max(8, Math.round(Math.log2(sampleRate * 0.0464)))
    this.size = n
    this.window = new Float32Array(n)
    for (let i = 0; i < n; i++) this.window[i] = 0.5 - 0.5 * Math.cos((2 * Math.PI * i) / n)
    this.cosTable = new Float32Array(n / 2)
    this.sinTable = new Float32Array(n / 2)
    for (let i = 0; i < n / 2; i++) {
      this.cosTable[i] = Math.cos((-2 * Math.PI * i) / n)
      this.sinTable[i] = Math.sin((-2 * Math.PI * i) / n)
    }
    const bits = Math.round(Math.log2(n))
    this.bitReverse = new Int32Array(n)
    for (let i = 0; i < n; i++) {
      let r = 0
      for (let b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b)
      this.bitReverse[i] = r
    }
    this.edges = new Int32Array(BANDS + 1)
    for (let i = 0; i <= BANDS; i++) {
      const hz = LOW_HZ * Math.pow(HIGH_HZ / LOW_HZ, i / BANDS)
      this.edges[i] = Math.round((hz * n) / sampleRate)
    }
    for (let i = 1; i <= BANDS; i++) if (this.edges[i]! <= this.edges[i - 1]!) this.edges[i] = this.edges[i - 1]! + 1
    for (let i = 0; i <= BANDS; i++) this.edges[i] = Math.min(this.edges[i]!, n / 2)
    this.re = new Float32Array(n)
    this.im = new Float32Array(n)
  }

  bands(ring: Float32Array, end: number): Float32Array {
    const n = this.size
    const { re, im, window, bitReverse, cosTable, sinTable, edges } = this
    for (let i = 0; i < n; i++) {
      re[bitReverse[i]!] = ring[(end + i) & (n - 1)]! * window[i]!
      im[i] = 0
    }
    for (let half = 1; half < n; half *= 2) {
      const step = n / (half * 2)
      for (let start = 0; start < n; start += half * 2) {
        for (let k = 0; k < half; k++) {
          const wr = cosTable[k * step]!
          const wi = sinTable[k * step]!
          const a = start + k
          const b = a + half
          const tr = re[b]! * wr - im[b]! * wi
          const ti = re[b]! * wi + im[b]! * wr
          re[b] = re[a]! - tr
          im[b] = im[a]! - ti
          re[a] = re[a]! + tr
          im[a] = im[a]! + ti
        }
      }
    }
    const out = new Float32Array(BANDS)
    for (let b = 0; b < BANDS; b++) {
      let e = 0
      const hi = Math.min(n / 2, Math.max(edges[b]! + 1, edges[b + 1]!))
      for (let k = edges[b]!; k < hi; k++) e += re[k]! * re[k]! + im[k]! * im[k]!
      out[b] = Math.log(1e-10 + e)
    }
    return out
  }
}

interface Stream {
  expected: number
  sampleRate: number
  accFull: number
  accBass: number
  accCount: number
  accStart: number
  low: number
  alpha: number
  spectrum: Spectrum | undefined
  ring: Float32Array
  ringPos: number
  filled: number
  sinceFrame: number
}

function newStream(): Stream {
  return {
    expected: -1,
    sampleRate: 0,
    accFull: 0,
    accBass: 0,
    accCount: 0,
    accStart: 0,
    low: 0,
    alpha: 0,
    spectrum: undefined,
    ring: new Float32Array(0),
    ringPos: 0,
    filled: 0,
    sinceFrame: 0,
  }
}

export class BeatAnalyzer {
  private readonly full = new Map<number, number>()
  private readonly bass = new Map<number, number>()
  private readonly spectra = new Map<number, Float32Array>()
  private latest = 0
  private latestFrame = 0
  private readonly streams = [newStream(), newStream()]

  push(channels: Float32Array[], frames: number, sampleRate: number, at: number, tolerance = 0.02, stream = 0): void {
    if (channels.length === 0 || frames <= 0 || !(sampleRate > 0) || !Number.isFinite(at)) return
    const s = this.streams[stream]!
    if (sampleRate !== s.sampleRate || Math.abs(at - s.expected) > tolerance) {
      if (sampleRate !== s.sampleRate || !s.spectrum) s.spectrum = new Spectrum(sampleRate)
      s.sampleRate = sampleRate
      s.alpha = 1 - Math.exp((-2 * Math.PI * 150) / sampleRate)
      s.accFull = 0
      s.accBass = 0
      s.accCount = 0
      s.accStart = at
      s.low = 0
      s.ring = new Float32Array(s.spectrum.size)
      s.ringPos = 0
      s.filled = 0
      s.sinceFrame = 0
    }
    const spectrum = s.spectrum!
    const size = spectrum.size
    const per = Math.max(1, Math.floor(sampleRate * HOP))
    const framePer = Math.max(1, Math.round(sampleRate * FRAME_HOP))
    const scale = 1 / channels.length
    for (let f = 0; f < frames; f++) {
      let x = 0
      for (const c of channels) x += c[f] ?? 0
      x *= scale
      s.low += s.alpha * (x - s.low)
      s.accFull += x * x
      s.accBass += s.low * s.low
      s.accCount += 1
      if (s.accCount === per) {
        const key = Math.round(s.accStart / HOP)
        this.full.set(key, s.accFull / per)
        this.bass.set(key, s.accBass / per)
        this.latest = Math.max(this.latest, key)
        s.accStart += per / sampleRate
        s.accFull = 0
        s.accBass = 0
        s.accCount = 0
      }
      s.ring[s.ringPos] = x
      s.ringPos = (s.ringPos + 1) & (size - 1)
      s.filled += 1
      s.sinceFrame += 1
      if (s.sinceFrame >= framePer && s.filled >= size) {
        s.sinceFrame = 0
        const center = s.accStart + (s.accCount - size / 2) / sampleRate
        const key = Math.round(center / FRAME_HOP)
        this.spectra.set(key, spectrum.bands(s.ring, s.ringPos))
        this.latestFrame = Math.max(this.latestFrame, key)
      }
    }
    s.expected = s.accStart + s.accCount / sampleRate
    if (this.full.size > 120_000) {
      const floor = this.latest - 60_000
      for (const key of this.full.keys()) {
        if (key < floor) {
          this.full.delete(key)
          this.bass.delete(key)
        }
      }
    }
    if (this.spectra.size > 60_000) {
      const floor = this.latestFrame - 30_000
      for (const key of this.spectra.keys()) if (key < floor) this.spectra.delete(key)
    }
  }

  fingerprints(from: number, to: number): { base: number; frames: (Float32Array | undefined)[] } {
    const a = Math.round(from / FRAME_HOP)
    const n = Math.max(0, Math.round((to - from) / FRAME_HOP))
    const frames: (Float32Array | undefined)[] = new Array(n)
    for (let i = 0; i < n; i++) {
      const cur = this.spectra.get(a + i)
      const prev = this.spectra.get(a + i - 2)
      if (!cur || !prev) continue
      const d = new Float32Array(cur.length)
      let mean = 0
      for (let b = 0; b < cur.length; b++) {
        d[b] = cur[b]! - prev[b]!
        mean += d[b]!
      }
      mean /= cur.length
      let norm = 0
      for (let b = 0; b < d.length; b++) {
        d[b] = d[b]! - mean
        norm += d[b]! * d[b]!
      }
      norm = Math.sqrt(norm)
      for (let b = 0; b < d.length; b++) d[b] = norm > 1e-3 ? d[b]! / norm : 0
      frames[i] = d
    }
    return { base: a, frames }
  }

  loudness(from: number, to: number): (number | undefined)[] {
    const a = Math.round(from / FRAME_HOP)
    const n = Math.max(0, Math.round((to - from) / FRAME_HOP))
    const energy: (number | undefined)[] = new Array(n)
    for (let i = 0; i < n; i++) {
      const x = this.full.get((a + i) * 2)
      const y = this.full.get((a + i) * 2 + 1)
      energy[i] = x !== undefined && y !== undefined ? (x + y) / 2 : (x ?? y)
    }
    const radius = 20
    const out: (number | undefined)[] = new Array(n)
    let sum = 0
    let count = 0
    for (let i = 0; i < n + radius; i++) {
      const add = i < n ? energy[i] : undefined
      if (add !== undefined) {
        sum += add
        count++
      }
      const drop = i - 2 * radius - 1
      const removed = drop >= 0 ? energy[drop] : undefined
      if (removed !== undefined) {
        sum -= removed
        count--
      }
      const center = i - radius
      if (center >= 0 && center < n && energy[center] !== undefined && count > 0) {
        out[center] = 10 * Math.log10(1e-10 + Math.max(0, sum) / count)
      }
    }
    return out
  }

  covered(from: number, to: number): boolean {
    const a = Math.round(from / HOP)
    const b = Math.round(to / HOP)
    if (b <= a) return false
    let present = 0
    for (let i = a; i < b; i++) if (this.full.has(i)) present++
    return present >= 0.9 * (b - a)
  }

  grid(from: number, to: number): BeatGrid | undefined {
    const a = Math.round(from / HOP)
    const n = Math.round((to - from) / HOP)
    if (n < 2000) return undefined
    const full = new Float64Array(n)
    const bass = new Float64Array(n)
    let present = 0
    let lastFull = 0
    let lastBass = 0
    for (let i = 0; i < n; i++) {
      const f = this.full.get(a + i)
      if (f !== undefined) {
        lastFull = f
        lastBass = this.bass.get(a + i) ?? 0
        present++
      }
      full[i] = Math.log(1e-7 + lastFull)
      bass[i] = Math.log(1e-7 + lastBass)
    }
    if (present < 2000) return undefined
    return estimate(full, bass, a * HOP)
  }
}

function estimate(full: Float64Array, bass: Float64Array, origin: number): BeatGrid | undefined {
  const n = full.length
  const onset = new Float64Array(n)
  const bassOnset = new Float64Array(n)
  for (let i = 2; i < n; i++) {
    const b = Math.max(0, bass[i]! - bass[i - 2]!)
    bassOnset[i] = b
    onset[i] = b + 0.5 * Math.max(0, full[i]! - full[i - 2]!)
  }
  const prefix = new Float64Array(n + 1)
  for (let i = 0; i < n; i++) prefix[i + 1] = prefix[i]! + onset[i]!
  const radius = 50
  const env = new Float64Array(n)
  let total = 0
  for (let i = 0; i < n; i++) {
    const lo = Math.max(0, i - radius)
    const hi = Math.min(n, i + radius + 1)
    env[i] = Math.max(0, onset[i]! - (prefix[hi]! - prefix[lo]!) / (hi - lo))
    total += env[i]!
  }
  if (!(total > 0)) return undefined

  const minLag = Math.floor(60 / 180 / HOP)
  const maxLag = Math.ceil(60 / 70 / HOP)
  if (n <= maxLag * 4) return undefined
  let bestLag = 0
  let bestScore = -Infinity
  for (let lag = minLag; lag <= maxLag; lag++) {
    let sum = 0
    for (let i = 0; i < n - lag; i++) sum += env[i]! * env[i + lag]!
    const bpm = 60 / (lag * HOP)
    const prior = Math.exp(-0.5 * Math.pow(Math.log2(bpm / 120) / 0.8, 2))
    const score = (sum / (n - lag)) * prior
    if (score > bestScore) {
      bestScore = score
      bestLag = lag
    }
  }
  if (bestLag === 0) return undefined

  const comb = (period: number): [number, number] => {
    const w = (2 * Math.PI * HOP) / period
    const cr = Math.cos(w)
    const ci = Math.sin(w)
    let zr = 1
    let zi = 0
    let re = 0
    let im = 0
    for (let i = 0; i < n; i++) {
      re += env[i]! * zr
      im += env[i]! * zi
      const nr = zr * cr - zi * ci
      zi = zr * ci + zi * cr
      zr = nr
    }
    return [Math.sqrt(re * re + im * im) / total, Math.atan2(im, re)]
  }

  let period = bestLag * HOP
  let best = comb(period)
  for (const [span, step] of [
    [0.04, 0.0005],
    [0.0006, 0.00002],
  ] as const) {
    const center = period
    for (let k = -span; k <= span; k += step) {
      const p = center * (1 + k)
      const r = comb(p)
      if (r[0] > best[0]) {
        best = r
        period = p
      }
    }
  }

  let phase = ((best[1] / (2 * Math.PI)) * period) % period
  if (phase < 0) phase += period

  let bestBar = 0
  let barScore = -1
  for (let k = 0; k < 4; k++) {
    let sum = 0
    for (let t = phase + k * period; t < n * HOP; t += 4 * period) {
      const c = Math.round(t / HOP)
      let peak = 0
      for (let j = Math.max(0, c - 2); j <= Math.min(n - 1, c + 2); j++) peak = Math.max(peak, bassOnset[j]!)
      sum += peak
    }
    if (sum > barScore) {
      barScore = sum
      bestBar = k
    }
  }
  return { period, anchor: origin + phase + bestBar * period, confidence: best[0] }
}
