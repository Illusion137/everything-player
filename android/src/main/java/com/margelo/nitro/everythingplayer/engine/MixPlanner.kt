package com.margelo.nitro.everythingplayer.engine

import kotlin.math.abs
import kotlin.math.ln
import kotlin.math.roundToInt

/** Reloading a track that failed on the network; see EPPlayerEngine.recover. */
internal object EPRecover {
  /** Waits between reloads: doubling from the first, up to the last */
  const val FIRST_DELAY_MS = 1_000L
  const val MAX_DELAY_MS = 15_000L
  /** How long a track keeps being reloaded before its error is reported */
  const val WINDOW_MS = 10 * 60_000L
  /** Buffering or loading this long without the position moving counts as a network failure */
  const val STALL_TIMEOUT_MS = 20_000L
  /** Playing this long ends a recovery, so a later failure starts again from the first delay */
  const val HEALTHY_MS = 30_000L
}

internal object EPMix {
  const val PREPARE = 60.0
  const val PLAN_LEAD = 10.0
  const val PLAN_INTERVAL_MS = 1000L
  const val START_LEAD = 1.0
  const val CUE = 20.0
  const val PROBE = 45.0
  const val ALIGN_WINDOW = 30.0
  const val ALIGN_HEAD = 4.5
  const val ALIGN_MATCH = 1.5
  const val ALIGN_THRESHOLD = 0.4
  const val ALIGN_MIN_OVERLAP = 0.3
  const val ALIGN_FADE = 3.0
  const val SEGUE_FADE = 0.03
  const val SEGUE_GAP = 0.3
  const val SILENCE_DB = -55f
  const val SILENCE_SKIP = 0.5
  const val QUIET_DB = 8f
  const val MIN_REFERENCE = 20.0
  const val MIN_INTRO_DATA = 8.0
  const val INTRO_SCAN = 45.0
  const val MIN_BLEND = 4.0
  const val MAX_BLEND = 30.0
  const val MIN_BEATS = 8.0
  const val MIN_LYRIC_BEATS = 4.0
  const val MIN_CONFIDENCE = 0.15
  const val MAX_STRETCH = 0.08
  const val GAIN = 2.0
  const val GLIDE_SECONDS = 12.0
  const val SLIDE_MIN = 1.5
}

enum class EPMixKind { ALIGN, SEGUE, BLEND, BEAT }

class EPMixPlan(
  val kind: EPMixKind,
  var mixStart: Double,
  var inStart: Double,
  var duration: Double,
  var outFade: Double,
  var inFade: Double,
  var swapAt: Double?,
  var ratio: Double = 1.0,
  var outGrid: EPBeatGrid? = null,
  var inPeriod: Double = 0.0,
) {
  var started = false
  var lastRate = 0f
  var frames = 0
}

class EPMixRequest(
  val out: EPBeatAnalyzer,
  val into: EPBeatAnalyzer,
  val outStart: Double,
  val outEnd: Double,
  val position: Double,
  val inStart: Double,
  val inEnd: Double?,
  val fadeLength: Double,
  val rate: Double,
  val sameAlbum: Boolean,
  val vocalsEnd: Double?,
  val vocalsStart: Double?,
)

private class EPBeatMatch(val outGrid: EPBeatGrid, val inGrid: EPBeatGrid, val ratio: Double, val inPeriod: Double)

object EPMixPlanner {
  private const val HOP = EPBeatAnalyzer.FRAME_HOP

  fun plan(r: EPMixRequest): EPMixPlan? {
    align(r)?.let { return it }
    if (r.sameAlbum) segue(r)?.let { return it }
    val match = beatMatch(r)
    blend(r, match)?.let { return it }
    return beat(r, match)
  }

  private fun earliest(r: EPMixRequest) = maxOf(r.position + EPMix.START_LEAD, r.vocalsEnd ?: Double.NEGATIVE_INFINITY)

  private fun inRoom(r: EPMixRequest, inStart: Double, minimum: Double): Double {
    val room = (r.vocalsStart ?: return Double.POSITIVE_INFINITY) - inStart
    return if (room >= minimum) room else Double.POSITIVE_INFINITY
  }

  /** The longest a mix may run, in the outgoing track's time: the crossfade setting, at the playback rate. */
  private fun cap(r: EPMixRequest) = r.fadeLength * r.rate

  /** Phrase lengths a beat mix may take, in bars, longest first. */
  private val PHRASE_BARS = doubleArrayOf(16.0, 8.0, 4.0, 2.0, 1.0)

  private fun flatten(frames: Array<FloatArray?>): Pair<FloatArray, BooleanArray> {
    val bands = EPSpectrum.BANDS
    val values = FloatArray(frames.size * bands)
    val valid = BooleanArray(frames.size)
    for (i in frames.indices) {
      val frame = frames[i] ?: continue
      valid[i] = true
      System.arraycopy(frame, 0, values, i * bands, bands)
    }
    return values to valid
  }

  private fun align(r: EPMixRequest): EPMixPlan? {
    val bands = EPSpectrum.BANDS
    val (aBase, aFrames) = r.out.fingerprints(maxOf(r.outStart, r.outEnd - EPMix.ALIGN_WINDOW), r.outEnd)
    val (bBase, bFrames) = r.into.fingerprints(r.inStart, r.inStart + EPMix.ALIGN_HEAD)
    val win = (EPMix.ALIGN_MATCH / HOP).roundToInt()
    val nA = aFrames.size
    val nB = bFrames.size
    val (av, aValid) = flatten(aFrames)
    val (bv, bValid) = flatten(bFrames)
    if (nA <= win || nB <= win || bValid.count { it } < nB * 9 / 10) return null
    val minValid = win * 4 / 5

    fun dot(i: Int, j: Int): Float {
      var s = 0f
      val x = i * bands
      val y = j * bands
      for (k in 0 until bands) s += av[x + k] * bv[y + k]
      return s
    }

    fun window(d: Int, u: Int): Float? {
      if (d < 0 || d + u + win > nA || u + win > nB) return null
      var sum = 0f
      var valid = 0
      for (k in 0 until win) {
        if (aValid[d + u + k] && bValid[u + k]) {
          sum += dot(d + u + k, u + k)
          valid++
        }
      }
      return if (valid >= minValid) sum / win else null
    }

    var bestScore = Float.NEGATIVE_INFINITY
    var bestD = -1
    var bestU = 0
    val sims = FloatArray(nB + 1)
    val counts = IntArray(nB + 1)
    for (d in 0 until nA - win) {
      val length = minOf(nA - d, nB)
      for (k in 0 until length) {
        val ok = aValid[d + k] && bValid[k]
        sims[k + 1] = sims[k] + if (ok) dot(d + k, k) else 0f
        counts[k + 1] = counts[k] + if (ok) 1 else 0
      }
      for (u in 0..length - win) {
        if (counts[u + win] - counts[u] < minValid) continue
        val score = (sims[u + win] - sims[u]) / win
        if (score > bestScore) {
          bestScore = score
          bestD = d
          bestU = u
        }
      }
    }
    if (bestD < 0 || bestScore < EPMix.ALIGN_THRESHOLD) return null

    var shift = 0.0
    val l = window(bestD - 1, bestU)
    val h = window(bestD + 1, bestU)
    if (l != null && h != null) {
      val denom = (l - 2 * bestScore + h).toDouble()
      if (denom < 0) shift = (0.5 * (l - h) / denom).coerceIn(-0.5, 0.5)
    }
    val offset = ((aBase + bestD - bBase) + shift) * HOP
    val mixStart = maxOf(r.inStart + offset, earliest(r))
    if (mixStart >= r.outEnd - EPMix.ALIGN_MIN_OVERLAP) return null
    val duration = minOf(r.outEnd - mixStart, EPMix.ALIGN_FADE, cap(r))
    return EPMixPlan(EPMixKind.ALIGN, mixStart, mixStart - offset, duration, duration, duration, null)
  }

  private fun segue(r: EPMixRequest): EPMixPlan? {
    val tail = maxOf(r.outStart, r.outEnd - 10)
    val out = r.out.loudness(tail, r.outEnd)
    var end = r.outEnd
    if (out.isNotEmpty() && out.count { it != null } >= out.size * 9 / 10) {
      val last = out.indexOfLast { (it ?: -100f) > EPMix.SILENCE_DB }
      end = if (last >= 0) minOf(r.outEnd, tail + (last + 1) * HOP + EPMix.SEGUE_GAP) else tail + EPMix.SEGUE_GAP
    }
    val fade = minOf(EPMix.SEGUE_FADE, cap(r))
    val mixStart = end - fade
    if (mixStart < earliest(r)) return null
    return EPMixPlan(EPMixKind.SEGUE, mixStart, firstAudible(r), fade, fade, fade, null)
  }

  private fun firstAudible(r: EPMixRequest): Double {
    val head = r.into.loudness(r.inStart, r.inStart + EPMix.MAX_BLEND)
    val first = head.indexOfFirst { (it ?: -100f) > EPMix.SILENCE_DB }
    if (first < 0 || (0 until first).any { head[it] == null }) return r.inStart
    val skip = first * HOP
    return if (skip >= EPMix.SILENCE_SKIP) r.inStart + skip - 0.05 else r.inStart
  }

  private fun percentile(values: List<Float>, q: Double): Float {
    val sorted = values.sorted()
    return sorted[minOf(sorted.size - 1, (sorted.size * q).toInt())]
  }

  private fun outroLength(r: EPMixRequest): Double {
    val whole = r.out.loudness(r.outStart, r.outEnd).filterNotNull()
    if (whole.size * HOP < EPMix.MIN_REFERENCE) return 0.0
    val threshold = percentile(whole, 0.9) - EPMix.QUIET_DB
    val tail = r.out.loudness(maxOf(r.outStart, r.outEnd - EPMix.MAX_BLEND), r.outEnd)
    if (tail.isEmpty() || tail.count { it != null } < tail.size * 9 / 10) return 0.0
    var quiet = 0
    var earliest = -1
    for (i in tail.indices.reversed()) {
      if ((tail[i] ?: threshold) < threshold) quiet++
      if (quiet >= 0.9 * (tail.size - i)) earliest = i
    }
    return if (earliest < 0) 0.0 else (tail.size - earliest) * HOP
  }

  private fun introLength(r: EPMixRequest, start: Double): Double {
    val head = r.into.loudness(r.inStart, minOf(r.inEnd ?: Double.POSITIVE_INFINITY, r.inStart + EPMix.INTRO_SCAN))
    val covered = head.indexOfFirst { it == null }.let { if (it < 0) head.size else it }
    if (covered * HOP < EPMix.MIN_INTRO_DATA) return 0.0
    val values = FloatArray(covered) { head[it]!! }
    val threshold = percentile(values.toList(), 0.9) - EPMix.QUIET_DB
    val sustain = (1 / HOP).roundToInt()
    val skip = ((start - r.inStart) / HOP).roundToInt().coerceIn(0, covered)
    var loud = 0
    for (i in skip until covered) {
      if (values[i] >= threshold) loud++
      if (i - sustain >= skip && values[i - sustain] >= threshold) loud--
      if (i - skip + 1 >= sustain && loud >= 0.9 * sustain) return (i + 1 - sustain - skip) * HOP
    }
    return minOf(EPMix.MAX_BLEND, (covered - skip) * HOP)
  }

  private fun beatMatch(r: EPMixRequest): EPBeatMatch? {
    val inTo = minOf(r.inStart + EPMix.CUE, r.inEnd ?: Double.POSITIVE_INFINITY)
    val outGrid = r.out.grid(maxOf(r.outStart, r.position - 30), r.outEnd) ?: return null
    val inGrid = r.into.grid(r.inStart, inTo) ?: return null
    if (outGrid.confidence < EPMix.MIN_CONFIDENCE || inGrid.confidence < EPMix.MIN_CONFIDENCE) return null
    var match: Pair<Double, Double>? = null
    for (multiple in doubleArrayOf(1.0, 2.0, 0.5)) {
      val period = inGrid.period * multiple
      val ratio = period / outGrid.period
      if (abs(ln(ratio)) > ln(1 + EPMix.MAX_STRETCH)) continue
      if (match == null || abs(ln(ratio)) < abs(ln(match.first))) match = ratio to period
    }
    match ?: return null
    return EPBeatMatch(outGrid, inGrid, match.first, match.second)
  }

  private fun blend(r: EPMixRequest, match: EPBeatMatch?): EPMixPlan? {
    val significant = maxOf(EPMix.MIN_BLEND, r.fadeLength)
    val inFrom = firstAudible(r)
    val outro = outroLength(r)
    val intro = introLength(r, inFrom)
    val useOutro = outro >= significant
    val useIntro = intro >= significant
    if (!useOutro && !useIntro) return null
    var duration = minOf(EPMix.MAX_BLEND, cap(r), maxOf(if (useOutro) outro else 0.0, if (useIntro) intro else 0.0, r.fadeLength))
    val minimum = maxOf(EPMix.MIN_BLEND, r.fadeLength * 0.5)
    duration = minOf(duration, r.outEnd - earliest(r), (r.outEnd - r.outStart) / 2, inRoom(r, inFrom, minimum))
    if (duration < minimum) return null

    val plan = EPMixPlan(EPMixKind.BLEND, r.outEnd - duration, inFrom, duration, 0.0, 0.0, null)
    if (match != null) {
      val grid = match.outGrid
      val bar = 4 * grid.period
      // The first downbeat inside the window, so the mix stays within the crossfade.
      var start = grid.downbeatAtOrAfter(r.outEnd - duration)
      if (start < earliest(r)) start += bar
      val inStart = match.inGrid.downbeatAtOrAfter(inFrom)
      if (r.outEnd - start >= minimum && inStart < inFrom + bar + 0.01) {
        plan.mixStart = start
        plan.inStart = inStart
        plan.duration = r.outEnd - start
        plan.ratio = match.ratio
        plan.outGrid = grid
        plan.inPeriod = match.inPeriod
      }
    }
    val d = plan.duration
    plan.outFade = if (useOutro) d else minOf(r.fadeLength, d)
    plan.inFade = if (useIntro) minOf(d, maxOf(1.0, intro)) else minOf(r.fadeLength, d)
    var swap = if (useIntro) minOf(d, intro / plan.ratio) else d / 2
    plan.outGrid?.let { grid ->
      swap = grid.downbeatAtOrBefore(plan.mixStart + swap + 2 * grid.period) - plan.mixStart
      swap = minOf(d - grid.period, maxOf(grid.period * 4, swap))
    }
    plan.swapAt = swap.coerceIn(0.0, d)
    return plan
  }

  private fun beat(r: EPMixRequest, match: EPBeatMatch?): EPMixPlan? {
    match ?: return null
    val grid = match.outGrid
    val inStart = match.inGrid.downbeatAtOrAfter(r.inStart)
    val minBars = (if (r.vocalsEnd == null) EPMix.MIN_BEATS else EPMix.MIN_LYRIC_BEATS) / 4
    val room = inRoom(r, inStart, minBars * 4 * match.inPeriod)
    val earliest = maxOf(r.position + 2 * grid.period, r.vocalsEnd ?: Double.NEGATIVE_INFINITY)
    // The longest phrase that fits in the crossfade and before the incoming vocals, and starts after now and after the
    // outgoing vocals; none fitting is a plain crossfade.
    var bars = 0.0
    var mixStart = 0.0
    for (candidate in PHRASE_BARS) {
      if (candidate < minBars || candidate * 4 * grid.period > cap(r) + 0.01 || candidate * 4 * match.inPeriod > room + 0.01) continue
      val start = grid.downbeatAtOrBefore(r.outEnd - candidate * 4 * grid.period)
      if (start >= earliest) {
        bars = candidate
        mixStart = start
        break
      }
    }
    val inTo = minOf(r.inStart + EPMix.CUE, r.inEnd ?: Double.POSITIVE_INFINITY)
    if (bars == 0.0 || inStart >= inTo) return null
    val duration = bars * 4 * grid.period
    // The bass goes over on the bar at the middle (the end, for a one-bar mix).
    val swapBars = if (bars >= 2) kotlin.math.floor(bars / 2) else 1.0
    return EPMixPlan(
      EPMixKind.BEAT, mixStart, inStart, duration, duration / 2, duration / 2,
      swapBars * 4 * grid.period, match.ratio, grid, match.inPeriod,
    )
  }
}
