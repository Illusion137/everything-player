import Foundation

enum EPMixKind {
  case align, segue, blend, beat
}

struct EPMixPlan {
  var kind: EPMixKind
  var mixStart: Double
  var inStart: Double
  var duration: Double
  var outFade: Double
  var inFade: Double
  var swapAt: Double?
  var ratio: Double = 1
  var outGrid: EPBeatGrid?
  var inPeriod: Double = 0
  var started = false
  /// Started at the host time the outgoing track reached mixStart, so the two run in step without a rate lock.
  var synced = false
  var lastRate: Float = 0
  var frames = 0
}

struct EPMixRequest {
  var out: EPBeatAnalyzer
  var into: EPBeatAnalyzer
  var outStart: Double
  var outEnd: Double
  var position: Double
  var inStart: Double
  var inEnd: Double?
  var fadeLength: Double
  var rate: Double
  var sameAlbum: Bool
  var vocalsEnd: Double?
  var vocalsStart: Double?
}

private struct EPBeatMatch {
  var outGrid: EPBeatGrid
  var inGrid: EPBeatGrid
  var ratio: Double
  var inPeriod: Double
}

enum EPMixPlanner {
  static let queue = DispatchQueue(label: "everythingplayer.mix", qos: .userInitiated)

  static func plan(_ r: EPMixRequest) -> EPMixPlan? {
    if let plan = align(r) { return plan }
    if r.sameAlbum, let plan = segue(r) { return plan }
    let match = beatMatch(r)
    if let plan = blend(r, match) { return plan }
    return beat(r, match)
  }

  private static func earliest(_ r: EPMixRequest) -> Double { max(r.position + EPMix.startLead, r.vocalsEnd ?? -.infinity) }

  private static func inRoom(_ r: EPMixRequest, from inStart: Double, minimum: Double) -> Double {
    guard let vocalsStart = r.vocalsStart else { return .infinity }
    let room = vocalsStart - inStart
    return room >= minimum ? room : .infinity
  }

  /// The longest a mix may run, in the outgoing track's time: the crossfade setting, at the playback rate.
  private static func cap(_ r: EPMixRequest) -> Double { r.fadeLength * r.rate }

  /// Phrase lengths a beat mix may take, in bars, longest first.
  static let phraseBars: [Double] = [16, 8, 4, 2, 1]

  private static func flatten(_ frames: [[Float]?]) -> (values: [Float], valid: [Bool]) {
    let bands = EPSpectrum.bands
    var values = [Float](repeating: 0, count: frames.count * bands)
    var valid = [Bool](repeating: false, count: frames.count)
    for (i, frame) in frames.enumerated() {
      guard let frame else { continue }
      valid[i] = true
      for b in 0..<bands { values[i * bands + b] = frame[b] }
    }
    return (values, valid)
  }

  private static func align(_ r: EPMixRequest) -> EPMixPlan? {
    let hop = EPBeatAnalyzer.frameHop
    let bands = EPSpectrum.bands
    let a = r.out.fingerprints(from: max(r.outStart, r.outEnd - EPMix.alignWindow), to: r.outEnd)
    let b = r.into.fingerprints(from: r.inStart, to: r.inStart + EPMix.alignHead)
    let win = Int((EPMix.alignMatch / hop).rounded())
    let nA = a.frames.count, nB = b.frames.count
    let (av, aValid) = flatten(a.frames)
    let (bv, bValid) = flatten(b.frames)
    guard nA > win, nB > win, bValid.filter({ $0 }).count >= nB * 9 / 10 else { return nil }
    let minValid = win * 4 / 5

    func dot(_ i: Int, _ j: Int) -> Float {
      var s: Float = 0
      let x = i * bands, y = j * bands
      for k in 0..<bands { s += av[x + k] * bv[y + k] }
      return s
    }

    func window(_ d: Int, _ u: Int) -> Float? {
      guard d >= 0, d + u + win <= nA, u + win <= nB else { return nil }
      var sum: Float = 0
      var valid = 0
      for k in 0..<win where aValid[d + u + k] && bValid[u + k] {
        sum += dot(d + u + k, u + k)
        valid += 1
      }
      return valid >= minValid ? sum / Float(win) : nil
    }

    var best: (score: Float, d: Int, u: Int)?
    var sims = [Float](repeating: 0, count: nB + 1)
    var counts = [Int](repeating: 0, count: nB + 1)
    for d in 0..<(nA - win) {
      let length = min(nA - d, nB)
      for k in 0..<length {
        let ok = aValid[d + k] && bValid[k]
        sims[k + 1] = sims[k] + (ok ? dot(d + k, k) : 0)
        counts[k + 1] = counts[k] + (ok ? 1 : 0)
      }
      for u in 0...(length - win) where counts[u + win] - counts[u] >= minValid {
        let score = (sims[u + win] - sims[u]) / Float(win)
        if best == nil || score > best!.score { best = (score, d, u) }
      }
    }
    guard let best, Double(best.score) >= EPMix.alignThreshold else { return nil }

    var shift = 0.0
    if let l = window(best.d - 1, best.u), let h = window(best.d + 1, best.u) {
      let denom = Double(l - 2 * best.score + h)
      if denom < 0 { shift = max(-0.5, min(0.5, 0.5 * Double(l - h) / denom)) }
    }
    let offset = (Double(a.base + best.d - b.base) + shift) * hop
    let mixStart = max(r.inStart + offset, earliest(r))
    guard mixStart < r.outEnd - EPMix.alignMinOverlap else { return nil }
    let duration = min(r.outEnd - mixStart, EPMix.alignFade, cap(r))
    return EPMixPlan(
      kind: .align, mixStart: mixStart, inStart: mixStart - offset,
      duration: duration, outFade: duration, inFade: duration, swapAt: nil)
  }

  private static func segue(_ r: EPMixRequest) -> EPMixPlan? {
    let tail = max(r.outStart, r.outEnd - 10)
    let out = r.out.loudness(from: tail, to: r.outEnd)
    var end = r.outEnd
    if out.count > 0, out.filter({ $0 != nil }).count >= out.count * 9 / 10 {
      if let last = out.lastIndex(where: { ($0 ?? -100) > EPMix.silenceDb }) {
        end = min(r.outEnd, tail + Double(last + 1) * EPBeatAnalyzer.frameHop + EPMix.segueGap)
      } else {
        end = tail + EPMix.segueGap
      }
    }
    let fade = min(EPMix.segueFade, cap(r))
    let mixStart = end - fade
    guard mixStart >= earliest(r) else { return nil }
    return EPMixPlan(
      kind: .segue, mixStart: mixStart, inStart: firstAudible(r),
      duration: fade, outFade: fade, inFade: fade, swapAt: nil)
  }

  private static func firstAudible(_ r: EPMixRequest) -> Double {
    let head = r.into.loudness(from: r.inStart, to: r.inStart + EPMix.maxBlend)
    guard let first = head.firstIndex(where: { ($0 ?? -100) > EPMix.silenceDb }),
          !head[..<first].contains(where: { $0 == nil }) else { return r.inStart }
    let skip = Double(first) * EPBeatAnalyzer.frameHop
    return skip >= EPMix.silenceSkip ? r.inStart + skip - 0.05 : r.inStart
  }

  private static func percentile(_ values: [Float], _ q: Double) -> Float {
    let sorted = values.sorted()
    return sorted[min(sorted.count - 1, Int(Double(sorted.count) * q))]
  }

  private static func outroLength(_ r: EPMixRequest) -> Double {
    let hop = EPBeatAnalyzer.frameHop
    let whole = r.out.loudness(from: r.outStart, to: r.outEnd).compactMap { $0 }
    guard Double(whole.count) * hop >= EPMix.minReference else { return 0 }
    let threshold = percentile(whole, 0.9) - EPMix.quietDb
    let from = max(r.outStart, r.outEnd - EPMix.maxBlend)
    let tail = r.out.loudness(from: from, to: r.outEnd)
    guard tail.count > 0, tail.filter({ $0 != nil }).count >= tail.count * 9 / 10 else { return 0 }
    var quiet = 0
    var earliest: Int?
    for i in stride(from: tail.count - 1, through: 0, by: -1) {
      if (tail[i] ?? threshold) < threshold { quiet += 1 }
      if Double(quiet) >= 0.9 * Double(tail.count - i) { earliest = i }
    }
    guard let earliest else { return 0 }
    return Double(tail.count - earliest) * hop
  }

  private static func introLength(_ r: EPMixRequest, from start: Double) -> Double {
    let hop = EPBeatAnalyzer.frameHop
    let head = r.into.loudness(from: r.inStart, to: min(r.inEnd ?? .infinity, r.inStart + EPMix.introScan))
    let covered = head.firstIndex(where: { $0 == nil }) ?? head.count
    guard Double(covered) * hop >= EPMix.minIntroData else { return 0 }
    let values = head[..<covered].compactMap { $0 }
    let threshold = percentile(values, 0.9) - EPMix.quietDb
    let sustain = Int((1 / hop).rounded())
    let skip = max(0, min(covered, Int(((start - r.inStart) / hop).rounded())))
    var loud = 0
    for i in skip..<covered {
      if values[i] >= threshold { loud += 1 }
      if i - sustain >= skip, values[i - sustain] >= threshold { loud -= 1 }
      if i - skip + 1 >= sustain, Double(loud) >= 0.9 * Double(sustain) {
        return Double(i + 1 - sustain - skip) * hop
      }
    }
    return min(EPMix.maxBlend, Double(covered - skip) * hop)
  }

  private static func beatMatch(_ r: EPMixRequest) -> EPBeatMatch? {
    let inTo = min(r.inStart + EPMix.cue, r.inEnd ?? .infinity)
    guard let outGrid = r.out.grid(from: max(r.outStart, r.position - 30), to: r.outEnd),
          let inGrid = r.into.grid(from: r.inStart, to: inTo),
          outGrid.confidence >= EPMix.minConfidence, inGrid.confidence >= EPMix.minConfidence else { return nil }
    var match: (ratio: Double, period: Double)?
    for multiple in [1.0, 2.0, 0.5] {
      let period = inGrid.period * multiple
      let ratio = period / outGrid.period
      guard Swift.abs(log(ratio)) <= log(1 + EPMix.maxStretch) else { continue }
      if match == nil || Swift.abs(log(ratio)) < Swift.abs(log(match!.ratio)) { match = (ratio, period) }
    }
    guard let match else { return nil }
    return EPBeatMatch(outGrid: outGrid, inGrid: inGrid, ratio: match.ratio, inPeriod: match.period)
  }

  private static func blend(_ r: EPMixRequest, _ match: EPBeatMatch?) -> EPMixPlan? {
    let significant = max(EPMix.minBlend, r.fadeLength)
    let inFrom = firstAudible(r)
    let outro = outroLength(r)
    let intro = introLength(r, from: inFrom)
    let useOutro = outro >= significant
    let useIntro = intro >= significant
    guard useOutro || useIntro else { return nil }
    var duration = min(EPMix.maxBlend, cap(r), max(useOutro ? outro : 0, useIntro ? intro : 0, r.fadeLength))
    let minimum = max(EPMix.minBlend, r.fadeLength * 0.5)
    duration = min(duration, r.outEnd - earliest(r), (r.outEnd - r.outStart) / 2, inRoom(r, from: inFrom, minimum: minimum))
    guard duration >= minimum else { return nil }

    var plan = EPMixPlan(
      kind: .blend, mixStart: r.outEnd - duration, inStart: inFrom, duration: duration,
      outFade: 0, inFade: 0, swapAt: nil)
    if let match {
      let grid = match.outGrid
      let bar = 4 * grid.period
      // The first downbeat inside the window, so the mix stays within the crossfade.
      var start = grid.downbeat(atOrAfter: r.outEnd - duration)
      if start < earliest(r) { start += bar }
      let inStart = match.inGrid.downbeat(atOrAfter: inFrom)
      if r.outEnd - start >= minimum, inStart < inFrom + bar + 0.01 {
        plan.mixStart = start
        plan.inStart = inStart
        plan.duration = r.outEnd - start
        plan.ratio = match.ratio
        plan.outGrid = grid
        plan.inPeriod = match.inPeriod
      }
    }
    let d = plan.duration
    plan.outFade = useOutro ? d : min(r.fadeLength, d)
    plan.inFade = useIntro ? min(d, max(1, intro)) : min(r.fadeLength, d)
    var swap = useIntro ? min(d, intro / plan.ratio) : d / 2
    if let grid = plan.outGrid {
      swap = grid.downbeat(atOrBefore: plan.mixStart + swap + 2 * grid.period) - plan.mixStart
      swap = min(d - grid.period, max(grid.period * 4, swap))
    }
    plan.swapAt = max(0, min(d, swap))
    return plan
  }

  private static func beat(_ r: EPMixRequest, _ match: EPBeatMatch?) -> EPMixPlan? {
    guard let match else { return nil }
    let grid = match.outGrid
    let inStart = match.inGrid.downbeat(atOrAfter: r.inStart)
    let minBars = (r.vocalsEnd == nil ? EPMix.minBeats : EPMix.minLyricBeats) / 4
    let room = inRoom(r, from: inStart, minimum: minBars * 4 * match.inPeriod)
    let earliest = max(r.position + 2 * grid.period, r.vocalsEnd ?? -.infinity)
    // The longest phrase that fits in the crossfade and before the incoming vocals, and starts after now and after the
    // outgoing vocals; none fitting is a plain crossfade.
    var chosen: (bars: Double, start: Double)?
    for bars in phraseBars where bars >= minBars && bars * 4 * grid.period <= cap(r) + 0.01 && bars * 4 * match.inPeriod <= room + 0.01 {
      let start = grid.downbeat(atOrBefore: r.outEnd - bars * 4 * grid.period)
      if start >= earliest {
        chosen = (bars, start)
        break
      }
    }
    let inTo = min(r.inStart + EPMix.cue, r.inEnd ?? .infinity)
    guard let chosen, inStart < inTo else { return nil }
    let duration = chosen.bars * 4 * grid.period
    // The bass goes over on the bar at the middle (the end, for a one-bar mix).
    let swapBars = chosen.bars >= 2 ? (chosen.bars / 2).rounded(.down) : 1
    return EPMixPlan(
      kind: .beat, mixStart: chosen.start, inStart: inStart, duration: duration,
      outFade: duration / 2, inFade: duration / 2, swapAt: swapBars * 4 * grid.period,
      ratio: match.ratio, outGrid: grid, inPeriod: match.inPeriod)
  }
}
