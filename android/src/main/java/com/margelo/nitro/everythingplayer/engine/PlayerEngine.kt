package com.margelo.nitro.everythingplayer.engine

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import androidx.core.content.ContextCompat
import android.media.AudioAttributes as PlatformAudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.net.ConnectivityManager
import android.net.Network
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import androidx.annotation.OptIn
import androidx.media3.common.util.UnstableApi
import androidx.media3.session.MediaSession
import java.util.concurrent.Executors
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.sin

private enum class EPProbeState { IDLE, PENDING, DONE, FAILED }

private class EPRateGlide(val from: Float, val start: Double)

/** A track being reloaded after it failed on the network (or stalled), at the position it got to. */
private class EPRecovery(val trackId: String, var position: Double, val since: Long) {
  var attempts = 0
  var pending = false
  var playingSince: Long? = null
}

private fun epEase(p: Double): Double {
  val x = p.coerceIn(0.0, 1.0)
  return x * x * (3 - 2 * x)
}

@OptIn(UnstableApi::class)
object EPPlayerEngine : EPPipelineDelegate {
  var onStateChange: ((EPState, EPError?) -> Unit)? = null
  var onActiveTrackChanged: ((EPActiveTrackChange) -> Unit)? = null
  var onProgress: ((EPProgress, Int?, String?) -> Unit)? = null
  var onError: ((EPError) -> Unit)? = null
  var onQueueEnded: ((Int?, String?, Double) -> Unit)? = null
  var onRemote: ((EPRemoteEvent) -> Unit)? = null
  var onVideoQualityChanged: ((EPVideoQualityState, String?) -> Unit)? = null
  var sabrCallbacks: EPSabrCallbackProvider? = null
  var downloadedResolver: ((EPTrack) -> Boolean)? = null
  var localSabrResolver: ((EPTrack) -> EPLocalSabrMedia?)? = null

  private const val FADE_FRAME_MS = 16L
  private val main = Handler(Looper.getMainLooper())
  private val sabrPool = EPSabrWarmPool()
  private var sabrTicks = 0
  private val lock = Any()
  private lateinit var appContext: Context

  @Volatile var isSetup = false
    private set
  @Volatile var setupOptions = EPSetupOptions()
    private set
  @Volatile var updateOptions = EPUpdateOptions()
    private set

  private var queue = mutableListOf<EPTrack>()
  private var activeIndex: Int? = null
  private var state = EPState.NONE
  private var lastError: EPError? = null
  private var repeatMode = EPRepeatMode.OFF
  private var crossfadeSeconds = 0.0
  private var volume = 1f
  private var rate = 1f
  private var playWhenReady = false
  private var hasPlayed = false
  private var pendingSeek: Double? = null
  @Volatile private var qualityRange = EPVideoQualityRange()
  @Volatile private var activePipeline: EPPipeline? = null

  private var primary: EPPipeline? = null
  private var secondary: EPPipeline? = null
  private var fading = false
  private var fadeStart: Double? = null
  private var fadeDuration = 0.0
  private var mixPlan: EPMixPlan? = null
  private var cueing = false
  private var djFailed = false
  private var mixSession = 0
  private var probeSession = -1
  private val probes = mutableListOf<EPAudioProbe>()
  private var inProbe = EPProbeState.IDLE
  private var planning = false
  private var lastPlanAt = 0L
  private val planner = Executors.newSingleThreadExecutor()
  private var rateGlide: EPRateGlide? = null
  private var resumeAfterFocusGain = false
  private var interrupted = false
  private var recovery: EPRecovery? = null
  private var stallPosition = 0.0
  private var stallSince: Long? = null
  private val recoveryTick = Runnable { reloadForRecovery() }
  private val networkCallback = object : ConnectivityManager.NetworkCallback() {
    override fun onAvailable(network: Network) {
      main.post { recoverNow() }
    }
  }
  @Volatile private var snapshot = EPProgress(0.0, 0.0, 0.0)

  var session: MediaSession? = null
    private set
  private var audioFocus: EPAudioFocus? = null

  private val tick = object : Runnable {
    override fun run() {
      onTick()
      main.postDelayed(this, 100)
    }
  }

  private val fadeTick = object : Runnable {
    override fun run() {
      if (!fading) return
      if (mixPlan != null) stepMix() else stepFade()
      main.postDelayed(this, FADE_FRAME_MS)
    }
  }

  private val progressTick = object : Runnable {
    override fun run() {
      val interval = updateOptions.progressUpdateEventInterval
      if (interval <= 0) return
      if (getState() == EPState.PLAYING) onProgress?.invoke(getProgress(), getActiveIndex(), currentTrackId())
      main.postDelayed(this, (interval * 1000).toLong())
    }
  }

  private fun onMain(block: () -> Unit) {
    if (Looper.myLooper() == Looper.getMainLooper()) block() else main.post(block)
  }

  private inline fun <T> locked(block: () -> T): T = synchronized(lock, block)

  fun setup(context: Context, options: EPSetupOptions) {
    appContext = context.applicationContext
    setupOptions = options
    qualityRange = options.videoQualityRange
    EPMediaCache.configure(appContext, options.cacheMaxSizeMB, options.cacheMaxAgeSeconds, options.persistentCache)
    isSetup = true
    // Set up again (a reload of the JS side): the callback is registered once.
    val connectivity = appContext.getSystemService(ConnectivityManager::class.java)
    runCatching { connectivity?.unregisterNetworkCallback(networkCallback) }
    runCatching { connectivity?.registerDefaultNetworkCallback(networkCallback) }
    onMain {
      audioFocus = EPAudioFocus(appContext, { change -> handleFocusChange(change) }, { becomingNoisy() })
      main.removeCallbacks(tick)
      main.post(tick)
    }
  }

  fun update(options: EPUpdateOptions) {
    updateOptions = options
    onMain {
      main.removeCallbacks(progressTick)
      if (options.progressUpdateEventInterval > 0) main.postDelayed(progressTick, (options.progressUpdateEventInterval * 1000).toLong())
      refreshSessionPlayer()
    }
  }

  fun getQueue(): List<EPTrack> = locked { queue.toList() }
  fun getActiveIndex(): Int? = locked { activeIndex }
  fun getState(): EPState = locked { state }
  fun getLastError(): EPError? = locked { lastError }
  fun getRepeatMode(): EPRepeatMode = locked { repeatMode }
  fun getVolume(): Float = locked { volume }
  fun getRate(): Float = locked { rate }
  fun isPlayWhenReady(): Boolean = locked { playWhenReady }

  fun getVideoQuality(): EPVideoQualityState = activePipeline?.videoQuality ?: EPVideoQualityState()

  fun getVideoQualityRange(): EPVideoQualityRange = qualityRange

  fun setVideoQualityRange(range: EPVideoQualityRange) {
    qualityRange = range
    onMain {
      val p = primary
      val manual = p?.videoQuality?.takeIf { !it.auto }?.selectedId
      runCatching { p?.setVideoQuality(manual, range) }
      runCatching { secondary?.setVideoQuality(null, range) }
    }
  }

  fun setVideoQuality(id: String?) {
    val p = activePipeline
    if (p == null) {
      if (id != null) throw EPError(EPErrorCode.UNKNOWN, "No active track")
      return
    }
    p.setVideoQuality(id, qualityRange)
  }

  val activeTrackId: String? get() = currentTrackId()

  private fun currentTrackId(): String? = locked { activeIndex?.let { queue.getOrNull(it)?.id } }

  fun getProgress(): EPProgress {
    if (Looper.myLooper() == Looper.getMainLooper()) snapshot = computeProgress()
    val seek = locked { pendingSeek }
    val s = snapshot
    return if (seek != null) s.copy(position = seek, buffered = maxOf(s.buffered, seek)) else s
  }

  private fun computeProgress(): EPProgress {
    val (track, seek) = locked { activeIndex?.let { queue.getOrNull(it) } to pendingSeek }
    track ?: return EPProgress(0.0, 0.0, 0.0)
    val p = primary
    val duration = track.trimEnd(p?.mediaDuration) ?: 0.0
    val position = seek ?: p?.currentTime ?: track.trimStart
    val buffered = p?.bufferedTime ?: position
    val upper = if (duration > 0) duration else maxOf(position, buffered)
    return EPProgress(position.coerceIn(0.0, upper), duration, maxOf(position, buffered).coerceAtMost(upper))
  }

  fun setRepeatMode(mode: EPRepeatMode) {
    locked { repeatMode = mode }
    onMain { invalidateSecondaryIfStale() }
  }

  fun setCrossFade(seconds: Double) {
    locked { crossfadeSeconds = maxOf(0.0, seconds) }
  }

  fun setVolume(value: Float) {
    locked { volume = value }
    onMain { if (!fading) primary?.volume = value }
  }

  fun setRate(value: Float) {
    locked { rate = value }
    onMain {
      rateGlide = null
      primary?.rate = value
      secondary?.rate = value
    }
  }

  fun setEqualizer(gains: FloatArray) {
    EPEqualizerSettings.set(gains)
  }

  fun add(tracks: List<EPTrack>, before: Int?) {
    if (tracks.isEmpty()) return
    val needsLoad = locked {
      val wasEmpty = queue.isEmpty()
      val at = before?.takeIf { it in 0..queue.size } ?: queue.size
      queue.addAll(at, tracks)
      activeIndex?.let { if (at <= it) activeIndex = it + tracks.size }
      if (activeIndex == null && wasEmpty) {
        activeIndex = 0
        true
      } else false
    }
    onMain {
      if (needsLoad) {
        emitActiveChange(null, null, 0.0)
        loadActive(null)
      }
      invalidateSecondaryIfStale()
      preloadUpcoming()
    }
  }

  fun remove(indexes: List<Int>) {
    var removedActive = false
    var lastIndex: Int? = null
    var lastId: String? = null
    val lastPosition = getProgress().position
    locked {
      for (index in indexes.distinct().sortedDescending()) {
        if (index !in queue.indices) continue
        val removed = queue.removeAt(index)
        val a = activeIndex ?: continue
        if (index == a) {
          removedActive = true
          lastIndex = a
          lastId = removed.id
        } else if (index < a) {
          activeIndex = a - 1
        }
      }
      if (removedActive) activeIndex = if (queue.isEmpty()) null else minOf(lastIndex ?: 0, queue.size - 1)
    }
    onMain {
      if (removedActive) {
        emitActiveChange(lastIndex, lastId, lastPosition)
        if (getActiveIndex() == null) {
          releasePipelines()
          setState(EPState.NONE)
        } else {
          loadActive(null)
        }
      }
      invalidateSecondaryIfStale()
    }
  }

  fun removeUpcoming() {
    locked {
      val a = activeIndex ?: return@locked
      while (queue.size > a + 1) queue.removeAt(queue.size - 1)
    }
    onMain { invalidateSecondaryIfStale() }
  }

  fun move(from: Int, to: Int) {
    locked {
      if (from !in queue.indices || to !in queue.indices || from == to) return@locked
      val t = queue.removeAt(from)
      queue.add(to, t)
      val a = activeIndex ?: return@locked
      activeIndex = when {
        a == from -> to
        from < a && to >= a -> a - 1
        from > a && to <= a -> a + 1
        else -> a
      }
    }
    onMain { invalidateSecondaryIfStale() }
  }

  fun setQueue(tracks: List<EPTrack>) {
    val lastPosition = getProgress().position
    var keep = false
    var lastIndex: Int? = null
    var lastId: String? = null
    locked {
      lastIndex = activeIndex
      lastId = activeIndex?.let { queue.getOrNull(it)?.id }
      queue = tracks.toMutableList()
      val newIndex = lastId?.let { id -> tracks.indexOfFirst { it.id == id }.takeIf { it >= 0 } }
      if (newIndex != null) {
        activeIndex = newIndex
        keep = true
      } else {
        activeIndex = if (tracks.isEmpty()) null else 0
      }
    }
    onMain {
      invalidateSecondaryIfStale()
      if (keep) return@onMain
      emitActiveChange(lastIndex, lastId, lastPosition)
      if (getActiveIndex() == null) {
        releasePipelines()
        setState(EPState.NONE)
      } else {
        loadActive(null)
      }
    }
  }

  fun newQueue(tracks: List<EPTrack>, startIndex: Int) {
    val lastPosition = getProgress().position
    var lastIndex: Int? = null
    var lastId: String? = null
    locked {
      lastIndex = activeIndex
      lastId = activeIndex?.let { queue.getOrNull(it)?.id }
      queue = tracks.toMutableList()
      activeIndex = if (tracks.isEmpty()) null else startIndex.coerceIn(0, tracks.size - 1)
      pendingSeek = null
      playWhenReady = true
    }
    onMain {
      invalidateSecondaryIfStale()
      emitActiveChange(lastIndex, lastId, lastPosition)
      if (getActiveIndex() == null) {
        releasePipelines()
        setState(EPState.NONE)
      } else {
        audioFocus?.request()
        startService()
        loadActive(null)
      }
    }
  }

  /** Supply the media of a deferred track (every queue entry with this id). */
  fun resolveTrack(id: String, resolved: EPTrack) {
    val touched = locked {
      var any = false
      for (i in queue.indices) {
        val t = queue[i]
        if (t.id != id) continue
        queue[i] = t.copy(
          url = resolved.url,
          sabr = resolved.sabr,
          contentType = resolved.contentType,
          userAgent = resolved.userAgent,
          headers = resolved.headers,
          duration = t.duration ?: resolved.duration,
          deferred = false,
        )
        any = true
      }
      any
    }
    if (!touched) return
    onMain {
      if (currentTrackId() == id && primary == null && getState() == EPState.LOADING) {
        loadActive(locked { pendingSeek })
      } else {
        preloadUpcoming()
      }
    }
  }

  fun updateMetadata(index: Int, track: EPTrack) {
    val isActive = locked {
      val t = queue.getOrNull(index) ?: return@locked false
      t.title = track.title
      t.artist = track.artist
      t.album = track.album
      t.artwork = track.artwork
      t.animatedArtwork = track.animatedArtwork
      t.animatedArtworkTall = track.animatedArtworkTall
      track.duration?.let { t.duration = it }
      t.lyricsStart = track.lyricsStart
      t.lyricsEnd = track.lyricsEnd
      index == activeIndex
    }
    if (isActive) onMain { refreshSessionPlayer() }
  }

  fun skip(index: Int, initialPosition: Double?) {
    if (locked { index !in queue.indices }) throw EPError(EPErrorCode.UNKNOWN, "Index $index is out of bounds")
    onMain { transition(index, initialPosition, manual = true) }
  }

  fun skipToNext(initialPosition: Double?) {
    val next = locked { nextIndex(ignoringRepeatTrack = true) } ?: throw EPError(EPErrorCode.UNKNOWN, "There is no next track")
    onMain { transition(next, initialPosition, manual = true) }
  }

  fun skipToPrevious(initialPosition: Double?) {
    val previous = locked {
      val a = activeIndex
      when {
        a == null -> null
        a > 0 -> a - 1
        repeatMode == EPRepeatMode.QUEUE && queue.isNotEmpty() -> queue.size - 1
        else -> null
      }
    }
    if (previous == null) {
      if (getActiveIndex() == null) throw EPError(EPErrorCode.UNKNOWN, "There is no previous track")
      seekTo(initialPosition ?: 0.0)
      return
    }
    onMain { transition(previous, initialPosition, manual = true) }
  }

  private fun nextIndex(ignoringRepeatTrack: Boolean): Int? {
    val a = activeIndex ?: return null
    if (queue.isEmpty()) return null
    if (!ignoringRepeatTrack && repeatMode == EPRepeatMode.TRACK) return a
    if (a + 1 < queue.size) return a + 1
    return if (repeatMode == EPRepeatMode.QUEUE) 0 else null
  }

  fun play() {
    locked { playWhenReady = true }
    onMain {
      // Asked to play: whatever took focus is over (taking it back doesn't report a gain).
      interrupted = false
      audioFocus?.request()
      startService()
      val st = getState()
      val p = primary
      if (st == EPState.ENDED || st == EPState.STOPPED || p == null) {
        if (getActiveIndex() == null) return@onMain
        loadActive(if (st == EPState.ENDED) null else locked { pendingSeek })
        return@onMain
      }
      if (p.status is EPPipelineStatus.Failed) {
        retry()
        return@onMain
      }
      p.play()
      if (fading && mixPlan?.started != false) secondary?.play()
      syncState()
    }
  }

  fun pause() {
    locked { playWhenReady = false }
    onMain {
      val recovering = recovery?.pending == true
      cancelRecovery()
      primary?.pause()
      secondary?.pause()
      // A failed track waiting to be reloaded: paused now, and play() reloads it.
      if (recovering) setState(EPState.PAUSED) else syncState()
    }
  }

  fun stop() {
    locked {
      playWhenReady = false
      pendingSeek = null
    }
    onMain {
      cancelRecovery()
      releasePipelines()
      sabrPool.clear()
      setState(EPState.STOPPED)
      audioFocus?.abandon()
    }
  }

  fun reset() {
    locked {
      playWhenReady = false
      pendingSeek = null
      queue.clear()
      activeIndex = null
      hasPlayed = false
    }
    onMain {
      cancelRecovery()
      releasePipelines()
      sabrPool.clear()
      setState(EPState.NONE)
      audioFocus?.abandon()
    }
  }

  fun retry() {
    onMain {
      if (getActiveIndex() == null) return@onMain
      loadActive(primary?.currentTime)
    }
  }

  fun seekTo(seconds: Double) {
    val target = locked {
      val track = activeIndex?.let { queue.getOrNull(it) } ?: return@locked null
      val upper = track.trimEnd(primary?.mediaDuration) ?: maxOf(seconds, track.trimStart)
      seconds.coerceIn(track.trimStart, maxOf(track.trimStart, upper)).also { pendingSeek = it }
    } ?: return
    onProgress?.invoke(getProgress(), getActiveIndex(), currentTrackId())
    onMain {
      // Waiting to reload a failed track: reload it at the new position now.
      if (recovery?.pending == true) {
        recovery?.position = target
        recoverNow()
        return@onMain
      }
      cancelFade()
      if (rateGlide != null) {
        rateGlide = null
        primary?.rate = locked { rate }
      }
      val p = primary
      if (p != null && getState() != EPState.ENDED) p.seek(target) else loadActive(target)
    }
  }

  fun seekBy(offset: Double) {
    val base = locked { pendingSeek } ?: getProgress().position
    seekTo(base + offset)
  }

  private fun makePipeline(track: EPTrack): EPPipeline {
    val sabr = track.sabr
    val pipeline: EPPipeline = if (sabr != null) {
      val local = localSabrResolver?.invoke(track)
      EPSabrPipeline(appContext, track, sabr, setupOptions, sabrCallbacks, local, if (local == null) sabrPool else null, qualityRange)
    } else {
      EPExoPipeline(appContext, track, setupOptions, downloadedResolver?.invoke(track) == true, qualityRange)
    }
    pipeline.delegate = this
    pipeline.rate = locked { rate }
    return pipeline
  }

  private fun loadActive(position: Double?) {
    if (!::appContext.isInitialized) return
    cancelFade()
    releasePipelines()
    val (track, autoplay) = locked { activeIndex?.let { queue.getOrNull(it) } to playWhenReady }
    track ?: return
    val start = position ?: track.trimStart
    locked {
      pendingSeek = if (start > track.trimStart) start else null
      lastError = null
    }
    if (track.deferred) {
      // Media not resolved yet: wait in LOADING; resolveTrack() loads it.
      setState(EPState.LOADING)
      preloadUpcoming()
      return
    }
    val pipeline = makePipeline(track)
    pipeline.volume = locked { volume }
    primary = pipeline
    activePipeline = pipeline
    setState(EPState.LOADING)
    pipeline.load(start)
    pipeline.attachVideo()
    refreshSessionPlayer()
    if (autoplay) {
      audioFocus?.request()
      pipeline.play()
    }
    preloadUpcoming()
  }

  private fun releasePipelines() {
    val p = primary
    val s = secondary
    primary = null
    activePipeline = null
    secondary = null
    endFade()
    resetMixSession()
    rateGlide = null
    p?.delegate = null
    s?.delegate = null
    p?.teardown()
    s?.teardown()
    EPVideoHub.clear()
  }

  private fun transition(index: Int, initialPosition: Double?, manual: Boolean) {
    val lastPosition = getProgress().position
    val lastIndex = getActiveIndex()
    val lastId = currentTrackId()
    val targetId = locked { queue.getOrNull(index)?.id }
    val s = secondary
    if (s != null && s.track.id == targetId && initialPosition == null && !(manual && fading)) {
      promoteSecondary(lastIndex, lastId, lastPosition, index)
      return
    }
    cancelRecovery()
    locked { activeIndex = index }
    emitActiveChange(lastIndex, lastId, lastPosition)
    loadActive(initialPosition)
  }

  private fun promoteSecondary(lastIndex: Int?, lastId: String?, lastPosition: Double, newIndex: Int) {
    val next = secondary ?: return
    val glideFrom = if (mixPlan != null) next.rate else null
    // Not mid-crossfade: the preloaded track may have been cued muted (DJ beat analysis
    // plays up to EPMix.CUE seconds of its intro), so rewind it before it becomes audible.
    val rewind = !fading
    if (rewind) cueing = false
    val old = primary
    primary = next
    activePipeline = next
    secondary = null
    endFade()
    locked {
      activeIndex = newIndex
      pendingSeek = null
    }
    old?.delegate = null
    old?.teardown()
    next.volume = locked { volume }
    next.bassCut = 0f
    if (rewind) {
      next.rate = locked { rate }
      val start = next.track.trimStart
      if (abs(next.currentTime - start) > 0.05) next.seek(start)
    }
    rateGlide = if (glideFrom != null && glideFrom != locked { rate }) EPRateGlide(glideFrom, next.currentTime) else null
    next.attachVideo()
    if (isPlayWhenReady()) next.play()
    emitActiveChange(lastIndex, lastId, lastPosition)
    refreshSessionPlayer()
    syncState()
    preloadUpcoming()
    onVideoQualityChanged?.invoke(next.videoQuality, next.track.id)
  }

  private fun cancelFade() {
    if (!fading) return
    endFade()
    val s = secondary
    secondary = null
    s?.delegate = null
    s?.teardown()
    primary?.volume = locked { volume }
    primary?.bassCut = 0f
  }

  private fun endFade() {
    fading = false
    fadeStart = null
    mixPlan = null
    main.removeCallbacks(fadeTick)
  }

  private fun invalidateSecondaryIfStale() {
    val s = secondary ?: return
    val nextId = locked { nextIndex(false)?.let { queue.getOrNull(it)?.id } }
    if (s.track.id != nextId || getRepeatMode() == EPRepeatMode.TRACK) {
      if (fading) {
        cancelFade()
      } else {
        secondary = null
        s.delegate = null
        s.teardown()
      }
    }
  }

  override fun onPipelineStatus(pipeline: EPPipeline, status: EPPipelineStatus) {
    if (pipeline === secondary) {
      if (status == EPPipelineStatus.Ended && fading) finishFade()
      return
    }
    if (pipeline !== primary) return
    when (status) {
      EPPipelineStatus.Ready, EPPipelineStatus.Playing -> {
        locked { pendingSeek = null }
        val r = recovery
        if (status == EPPipelineStatus.Playing && r != null && r.playingSince == null) {
          r.playingSince = SystemClock.elapsedRealtime()
          r.attempts = 0
        }
      }
      EPPipelineStatus.Ended -> {
        handleTrackEnded()
        return
      }
      else -> Unit
    }
    syncState()
  }

  override fun onPipelineError(pipeline: EPPipeline, error: EPError) {
    if (pipeline === secondary) {
      if (fading) {
        cancelFade()
      } else {
        secondary = null
        pipeline.delegate = null
        pipeline.teardown()
      }
      return
    }
    if (pipeline !== primary) return
    if (recover(pipeline, error)) return
    recovery = null
    locked {
      lastError = error
      pendingSeek = null
    }
    setState(EPState.ERROR, error)
    onError?.invoke(error)
  }

  /**
   * Schedules a reload of the active track after it failed on the network (the media host answering 5xx, timing out
   * or the connection dropping) while it should be playing, at the position it reached: state stays BUFFERING
   * meanwhile. Reloads back off from EPRecover.FIRST_DELAY_MS to MAX_DELAY_MS, and go at once when the network comes
   * back; after EPRecover.WINDOW_MS of failing the error is reported. False when it isn't one to recover from.
   */
  private fun recover(pipeline: EPPipeline, error: EPError): Boolean {
    if (error.errorCode != EPErrorCode.NETWORK_ERROR || !isPlayWhenReady() || interrupted || pipeline.track.id != currentTrackId()) return false
    val now = SystemClock.elapsedRealtime()
    val position = locked { pendingSeek } ?: pipeline.currentTime
    val r = recovery?.takeIf { it.trackId == pipeline.track.id && (it.playingSince?.let { since -> now - since < EPRecover.HEALTHY_MS } ?: true) }
      ?: EPRecovery(pipeline.track.id, position, now)
    if (now - r.since >= EPRecover.WINDOW_MS) return false
    main.removeCallbacks(recoveryTick)
    r.position = position
    r.playingSince = null
    r.pending = true
    recovery = r
    val delay = minOf(EPRecover.MAX_DELAY_MS, EPRecover.FIRST_DELAY_MS shl minOf(r.attempts, 10))
    android.util.Log.w("EPNet", "${r.trackId} failed (${error.message}) at $position; reloading in ${delay}ms (attempt ${r.attempts + 1})")
    setState(EPState.BUFFERING)
    main.postDelayed(recoveryTick, delay)
    return true
  }

  private fun reloadForRecovery() {
    val r = recovery ?: return
    if (!r.pending) return
    r.pending = false
    if (!isPlayWhenReady() || interrupted || currentTrackId() != r.trackId) {
      recovery = null
      return
    }
    // A stalled track that started playing again by itself needs no reload.
    if (primary?.status == EPPipelineStatus.Playing) {
      r.playingSince = SystemClock.elapsedRealtime()
      return
    }
    r.attempts += 1
    stallSince = null
    loadActive(r.position)
  }

  /** The network is back (or the position changed): a reload that's waiting goes now. */
  private fun recoverNow() {
    if (recovery?.pending != true) return
    main.removeCallbacks(recoveryTick)
    reloadForRecovery()
  }

  private fun cancelRecovery() {
    main.removeCallbacks(recoveryTick)
    recovery = null
    stallSince = null
  }

  /** Buffering (or loading) with the position stuck for EPRecover.STALL_TIMEOUT_MS counts as a network failure. */
  private fun watchStall(p: EPPipeline) {
    val stuck = p.status == EPPipelineStatus.Buffering || p.status == EPPipelineStatus.Loading
    if (!stuck || interrupted || fading || recovery?.pending == true) {
      stallSince = null
      val since = recovery?.playingSince
      if (since != null && SystemClock.elapsedRealtime() - since >= EPRecover.HEALTHY_MS) recovery = null
      return
    }
    val now = SystemClock.elapsedRealtime()
    val position = p.currentTime
    val since = stallSince
    if (since == null || abs(position - stallPosition) >= 0.05) {
      stallPosition = position
      stallSince = now
      return
    }
    if (now - since < EPRecover.STALL_TIMEOUT_MS) return
    stallSince = null
    recover(p, EPError(EPErrorCode.NETWORK_ERROR, "No progress for ${EPRecover.STALL_TIMEOUT_MS / 1000}s while buffering"))
  }

  override fun onPipelineDuration(pipeline: EPPipeline) {}

  override fun onPipelineVideoQuality(pipeline: EPPipeline) {
    if (pipeline === primary) onVideoQualityChanged?.invoke(pipeline.videoQuality, pipeline.track.id)
  }

  private fun syncState() {
    val p = primary ?: return
    val (pwr, played) = locked { playWhenReady to hasPlayed }
    val newState = when (p.status) {
      EPPipelineStatus.Idle, EPPipelineStatus.Loading -> EPState.LOADING
      EPPipelineStatus.Buffering -> EPState.BUFFERING
      EPPipelineStatus.Ready -> if (pwr) EPState.BUFFERING else if (played) EPState.PAUSED else EPState.READY
      EPPipelineStatus.Playing -> {
        locked { hasPlayed = true }
        if (pwr) EPState.PLAYING else EPState.PAUSED
      }
      EPPipelineStatus.Ended -> EPState.ENDED
      is EPPipelineStatus.Failed -> return
    }
    setState(newState)
  }

  private fun setState(newState: EPState, error: EPError? = null) {
    val changed = locked {
      if (state == newState) return@locked false
      state = newState
      if (newState != EPState.ERROR) lastError = null
      true
    }
    if (changed) onStateChange?.invoke(newState, error)
  }

  private fun emitActiveChange(lastIndex: Int?, lastTrackId: String?, lastPosition: Double) {
    onActiveTrackChanged?.invoke(EPActiveTrackChange(lastIndex, lastTrackId, lastPosition, getActiveIndex(), currentTrackId()))
  }

  private fun handleTrackEnded() {
    val (mode, active) = locked { repeatMode to activeIndex }
    if (mode == EPRepeatMode.TRACK && active != null) {
      val start = locked { queue[active].trimStart }
      locked { pendingSeek = null }
      primary?.seek(start)
      if (isPlayWhenReady()) primary?.play()
      return
    }
    if (fading && secondary != null) {
      finishFade()
      return
    }
    val next = locked { nextIndex(ignoringRepeatTrack = true) }
    if (next == null) {
      val position = getProgress().position
      setState(EPState.ENDED)
      onQueueEnded?.invoke(active, currentTrackId(), position)
      return
    }
    transition(next, null, manual = false)
  }

  private fun finishFade() {
    val next = locked { nextIndex(ignoringRepeatTrack = true) }
    if (next == null || secondary == null) {
      cancelFade()
      return
    }
    promoteSecondary(getActiveIndex(), currentTrackId(), getProgress().position, next)
  }

  private fun onTick() {
    snapshot = computeProgress()
    sabrTicks += 1
    if (sabrTicks % 300 == 0) warmUpcomingSabr()
    val p = primary ?: return
    if (!::appContext.isInitialized) return
    if (!isPlayWhenReady()) return
    watchStall(p)
    applyRateGlide(p)
    val track = p.track
    val fadeLength = locked { crossfadeSeconds }
    val mode = getRepeatMode()
    val vol = getVolume()
    val end = track.trimEnd(p.mediaDuration) ?: return
    val remaining = end - p.currentTime
    val nextIdx = locked { nextIndex(false) }
    val canFade = fadeLength > 0 && mode != EPRepeatMode.TRACK && (end - track.trimStart) >= 2 * fadeLength
    val dj = canFade && updateOptions.djCrossfade
    val lookahead = fadeLength + if (dj) EPMix.PREPARE else 0.0

    if (secondary == null && nextIdx != null && mode != EPRepeatMode.TRACK && remaining <= lookahead + 8 && remaining > 0.25 &&
      !locked { queue[nextIdx].deferred }) {
      val nextTrack = locked { queue[nextIdx] }
      val pipeline = makePipeline(nextTrack)
      pipeline.volume = if (canFade) 0f else vol
      secondary = pipeline
      resetMixSession()
      pipeline.load(nextTrack.trimStart)
    }

    val s = secondary ?: return
    if (!canFade || getState() != EPState.PLAYING) return
    if (dj && !djFailed) {
      if (mixPlan?.started != true) prepareMix(p, s, end, remaining, fadeLength)
      return
    }
    if (fading || remaining > fadeLength) return
    if (dj) queued(track).vocalsEnd(end)?.let { if (p.currentTime < it) return }
    if (s.status != EPPipelineStatus.Ready && s.status != EPPipelineStatus.Playing) return
    fading = true
    fadeStart = p.currentTime
    fadeDuration = maxOf(0.05, minOf(fadeLength, remaining))
    s.volume = 0f
    s.play()
    main.post(fadeTick)
  }

  private fun stepFade() {
    val p = primary ?: return
    val s = secondary ?: return
    val start = fadeStart ?: return
    if (!isPlayWhenReady()) return
    val end = p.track.trimEnd(p.mediaDuration) ?: return
    val position = p.currentTime
    val vol = getVolume()
    val progress = ((position - start) / fadeDuration).coerceIn(0.0, 1.0)
    val eased = progress * progress * (3 - 2 * progress)
    p.volume = vol * cos(eased * PI / 2).toFloat()
    s.volume = vol * sin(eased * PI / 2).toFloat()
    if (progress >= 1 || end - position <= 0.05) finishFade()
  }

  private fun resetMixSession() {
    mixSession++
    probes.forEach { it.cancel() }
    probes.clear()
    inProbe = EPProbeState.IDLE
    planning = false
    lastPlanAt = 0L
    cueing = false
    djFailed = false
  }

  private fun probeSource(track: EPTrack): Pair<Uri, Map<String, String>>? {
    if (track.sabr != null || track.sourceType != EPSourceType.RAW) return null
    val uri = Uri.parse(track.url ?: return null)
    return uri to if (uri.scheme == "http" || uri.scheme == "https") track.requestHeaders else emptyMap()
  }

  private fun startProbes(p: EPPipeline, s: EPPipeline, end: Double) {
    if (probeSession == mixSession) return
    probeSession = mixSession
    val session = mixSession
    inProbe = EPProbeState.FAILED
    val outFrom = maxOf(p.track.trimStart, end - EPMix.PROBE)
    val outBeats = p.beats
    val outSource = probeSource(p.track)
    if (outBeats != null && outSource != null && !outBeats.covered(maxOf(outFrom, end - EPMix.ALIGN_WINDOW), end)) {
      probes.add(EPAudioProbe.start(appContext, outSource.first, outSource.second, outFrom, end, outBeats) {})
    }
    val inBeats = s.beats
    val inSource = probeSource(s.track)
    if (inBeats != null && inSource != null) {
      inProbe = EPProbeState.PENDING
      val from = s.track.trimStart
      probes.add(EPAudioProbe.start(appContext, inSource.first, inSource.second, from, from + EPMix.PROBE, inBeats) { ok ->
        if (mixSession == session) inProbe = if (ok) EPProbeState.DONE else EPProbeState.FAILED
      })
    }
  }

  private fun queued(track: EPTrack): EPTrack = locked { queue.firstOrNull { it.id == track.id } } ?: track

  private fun sameAlbum(a: EPTrack, b: EPTrack): Boolean {
    val x = a.album?.trim()?.lowercase().orEmpty()
    return x.isNotEmpty() && x == b.album?.trim()?.lowercase()
  }

  private fun prepareMix(p: EPPipeline, s: EPPipeline, end: Double, remaining: Double, fadeLength: Double) {
    when (s.status) {
      EPPipelineStatus.Ready, EPPipelineStatus.Playing, EPPipelineStatus.Buffering -> {}
      is EPPipelineStatus.Failed -> return
      else -> {
        if (remaining <= fadeLength + 1 && mixPlan == null) failMix(s)
        return
      }
    }
    val outBeats = p.beats ?: return failMix(s)
    val inBeats = s.beats ?: return failMix(s)
    startProbes(p, s, end)
    val inFrom = s.track.trimStart
    val inTo = minOf(inFrom + EPMix.CUE, s.track.trimEnd(s.mediaDuration) ?: Double.POSITIVE_INFINITY)
    if (mixPlan == null && !inBeats.covered(inFrom, inTo)) {
      if (remaining <= fadeLength + 1) return failMix(s)
      if (inProbe != EPProbeState.PENDING && (!cueing || s.status == EPPipelineStatus.Ready)) {
        cueing = true
        s.volume = 0f
        s.play()
      }
      return
    }
    if (cueing) {
      cueing = false
      s.pause()
    }
    val now = SystemClock.elapsedRealtime()
    if (planning || now - lastPlanAt < EPMix.PLAN_INTERVAL_MS) return
    planning = true
    lastPlanAt = now
    val session = mixSession
    val request = EPMixRequest(
      outBeats, inBeats, p.track.trimStart, end, p.currentTime, inFrom, s.track.trimEnd(s.mediaDuration),
      fadeLength, locked { rate }.toDouble(), sameAlbum(p.track, s.track),
      queued(p.track).vocalsEnd(end), queued(s.track).vocalsStart,
    )
    planner.execute {
      val plan = runCatching { EPMixPlanner.plan(request) }.getOrNull()
      main.post {
        if (mixSession != session) return@post
        planning = false
        consider(plan)
      }
    }
  }

  private fun consider(plan: EPMixPlan?) {
    val p = primary ?: return
    val s = secondary ?: return
    if (djFailed || mixPlan?.started == true) return
    val end = p.track.trimEnd(p.mediaDuration) ?: return
    val fadeLength = locked { crossfadeSeconds }
    val userRate = locked { rate }.toDouble()
    val position = p.currentTime
    if (plan == null) {
      if (mixPlan == null && end - position <= fadeLength + EPMix.PLAN_LEAD) failMix(s)
      return
    }
    val current = mixPlan
    if (current != null && (current.kind == EPMixKind.ALIGN || plan.kind != EPMixKind.ALIGN)) return
    val lead = (plan.mixStart - position) / maxOf(0.1, userRate)
    if (lead <= 0.2 || (plan.kind != EPMixKind.ALIGN && lead > EPMix.PLAN_LEAD)) return
    mixPlan = plan
    fading = true
    s.volume = 0f
    s.bassCut = if (plan.swapAt == null) 0f else 1f
    s.rate = (userRate * plan.ratio).toFloat()
    if (s.status == EPPipelineStatus.Playing || abs(s.currentTime - plan.inStart) > 0.05) s.seek(plan.inStart)
    main.removeCallbacks(fadeTick)
    main.post(fadeTick)
  }

  private fun failMix(s: EPPipeline, rewind: Boolean = true) {
    djFailed = true
    if (cueing) {
      cueing = false
      s.pause()
    }
    s.volume = 0f
    s.rate = locked { rate }
    if (rewind && abs(s.currentTime - s.track.trimStart) > 0.05) s.seek(s.track.trimStart)
  }

  private fun abortMix(s: EPPipeline) {
    endFade()
    failMix(s, rewind = false)
  }

  private fun slideMix(s: EPPipeline, plan: EPMixPlan, late: Double) {
    if (plan.kind == EPMixKind.ALIGN) return abortMix(s)
    val step = plan.outGrid?.let { 4 * it.period } ?: late
    val shift = ceil(late / step) * step
    if (plan.duration - shift < EPMix.SLIDE_MIN) return abortMix(s)
    plan.mixStart += shift
    plan.duration -= shift
    plan.outFade = minOf(plan.outFade, plan.duration)
    plan.inFade = minOf(plan.inFade, plan.duration)
    plan.swapAt = plan.swapAt?.let { (it - shift).coerceIn(0.0, plan.duration) }
  }

  private fun stepMix() {
    val p = primary ?: return
    val s = secondary ?: return
    val plan = mixPlan ?: return
    if (!isPlayWhenReady()) return
    val userRate = locked { rate }.toDouble()
    val vol = getVolume()
    val elapsed = p.currentTime - plan.mixStart
    if (!plan.started) {
      if (s.status != EPPipelineStatus.Ready && s.status != EPPipelineStatus.Playing) {
        if (elapsed > 0.5) slideMix(s, plan, elapsed)
        return
      }
      if (elapsed < -(FADE_FRAME_MS / 1000.0) * userRate) return
      plan.started = true
      plan.lastRate = s.rate
      s.play()
      return
    }

    plan.frames++
    val grid = plan.outGrid
    if ((plan.kind == EPMixKind.ALIGN || grid != null) && s.status == EPPipelineStatus.Playing && plan.frames % 6 == 0) {
      var error = (s.currentTime - plan.inStart) / plan.ratio - elapsed
      if (grid != null) {
        var beats = (s.currentTime - plan.inStart) / plan.inPeriod - elapsed / grid.period
        beats -= Math.rint(beats)
        error = beats * grid.period
      }
      val seconds = error / userRate
      val limit = if (abs(seconds) > 0.05) 0.06 else 0.02
      val target = (userRate * plan.ratio * (1 + (-seconds * EPMix.GAIN).coerceIn(-limit, limit))).toFloat()
      if (abs(target - plan.lastRate) > 0.0005f) {
        s.rate = target
        plan.lastRate = target
      }
    }

    val outP = ((elapsed - (plan.duration - plan.outFade)) / maxOf(0.001, plan.outFade)).coerceIn(0.0, 1.0)
    val inP = (elapsed / maxOf(0.001, plan.inFade)).coerceIn(0.0, 1.0)
    if (plan.kind == EPMixKind.ALIGN || plan.kind == EPMixKind.SEGUE) {
      p.volume = vol * (1 - outP).toFloat()
      s.volume = vol * inP.toFloat()
    } else {
      p.volume = vol * cos(epEase(outP) * PI / 2).toFloat()
      s.volume = vol * sin(epEase(inP) * PI / 2).toFloat()
    }
    plan.swapAt?.let { swapAt ->
      val ramp = grid?.let { it.period / 4 } ?: 0.25
      val swap = ((elapsed - swapAt) / ramp + 1).coerceIn(0.0, 1.0).toFloat()
      p.bassCut = swap
      s.bassCut = 1 - swap
    }
    if (elapsed >= plan.duration) finishFade()
  }

  private fun applyRateGlide(p: EPPipeline) {
    val glide = rateGlide ?: return
    val user = locked { rate }
    val progress = ((p.currentTime - glide.start) / EPMix.GLIDE_SECONDS).coerceIn(0.0, 1.0)
    p.rate = glide.from + (user - glide.from) * epEase(progress).toFloat()
    if (progress >= 1) rateGlide = null
  }

  private fun warmUpcomingSabr() {
    val (tracks, options) = locked {
      val a = activeIndex
      if (a == null || a >= queue.size) return@locked emptyList<EPTrack>() to setupOptions
      val out = mutableListOf<EPTrack>()
      var i: Int = a
      var remaining = maxOf(0, minOf(setupOptions.sabrPoolAhead, queue.size - 1))
      while (remaining-- > 0) {
        i += 1
        if (i >= queue.size) {
          if (repeatMode != EPRepeatMode.QUEUE) break
          i = 0
        }
        out.add(queue[i])
      }
      out to setupOptions
    }
    val candidates = tracks.filter { it.sabr != null && !it.deferred && localSabrResolver?.invoke(it) == null }
    sabrPool.warm(candidates, options, sabrCallbacks)
  }

  private fun preloadUpcoming() {
    warmUpcomingSabr()
    val upcoming = locked {
      val a = activeIndex ?: return@locked emptyList()
      queue.drop(a + 1).take(maxOf(0, setupOptions.preloadNext))
    }
    for (track in upcoming) {
      if (track.deferred || track.sourceType != EPSourceType.RAW || downloadedResolver?.invoke(track) == true) continue
      val url = track.url ?: continue
      val uri = Uri.parse(url)
      if (uri.scheme != "http" && uri.scheme != "https") continue
      EPMediaCache.prefetch(appContext, uri, track.requestHeaders, 512L * 1024)
    }
  }

  fun handleRemote(event: EPRemoteEvent) {
    onRemote?.invoke(event)
    if (!setupOptions.autoHandleRemoteEvents) return
    when (event) {
      EPRemoteEvent.Play -> play()
      EPRemoteEvent.Pause -> pause()
      EPRemoteEvent.Stop -> stop()
      EPRemoteEvent.Next -> runCatching { skipToNext(null) }
      EPRemoteEvent.Previous -> runCatching { skipToPrevious(null) }
      is EPRemoteEvent.Seek -> seekTo(event.position)
      is EPRemoteEvent.JumpForward -> seekBy(event.interval)
      is EPRemoteEvent.JumpBackward -> seekBy(-event.interval)
      else -> Unit
    }
  }

  private fun handleFocusChange(change: Int) {
    val auto = setupOptions.autoHandleInterruptions
    when (change) {
      AudioManager.AUDIOFOCUS_LOSS -> {
        interrupted = true
        cancelRecovery()
        resumeAfterFocusGain = false
        if (auto) pause()
        onRemote?.invoke(EPRemoteEvent.Duck(paused = true, permanent = true))
      }
      AudioManager.AUDIOFOCUS_LOSS_TRANSIENT, AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
        interrupted = true
        cancelRecovery()
        resumeAfterFocusGain = getState() == EPState.PLAYING || getState() == EPState.BUFFERING
        if (auto) pause()
        onRemote?.invoke(EPRemoteEvent.Duck(paused = true, permanent = false))
      }
      AudioManager.AUDIOFOCUS_GAIN -> {
        interrupted = false
        val resume = resumeAfterFocusGain
        resumeAfterFocusGain = false
        if (resume && auto) play()
        onRemote?.invoke(EPRemoteEvent.Duck(paused = !resume, permanent = false))
      }
    }
  }

  fun becomingNoisy() {
    if (setupOptions.autoHandleInterruptions) pause()
  }

  private fun refreshSessionPlayer() {
    val exo = primary?.exoPlayer ?: return
    val player = EPSessionPlayer(exo, this)
    val s = session
    if (s == null) {
      session = MediaSession.Builder(appContext, player).setId("everythingplayer").build()
      PlaybackService.instance?.attach(session!!)
    } else {
      s.player = player
    }
  }

  private fun startService() {
    if (PlaybackService.instance != null) return
    runCatching { appContext.startService(Intent(appContext, PlaybackService::class.java)) }
  }

  fun onTaskRemoved() {
    when (updateOptions.appKilledBehavior) {
      EPAppKilledBehavior.CONTINUE -> Unit
      EPAppKilledBehavior.PAUSE -> pause()
      EPAppKilledBehavior.STOP_AND_REMOVE -> {
        stop()
        onMain {
          session?.release()
          session = null
          PlaybackService.instance?.stopSelf()
        }
      }
    }
  }
}

class EPAudioFocus(
  private val context: Context,
  private val listener: (Int) -> Unit,
  private val onNoisy: () -> Unit,
) {
  private val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
  private val callback = AudioManager.OnAudioFocusChangeListener {
    if (it == AudioManager.AUDIOFOCUS_LOSS) {
      held = false
      unregisterNoisy()
    }
    listener(it)
  }
  private val noisyReceiver = object : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
      if (intent.action == AudioManager.ACTION_AUDIO_BECOMING_NOISY) onNoisy()
    }
  }
  private var noisyRegistered = false

  private fun registerNoisy() {
    if (noisyRegistered) return
    noisyRegistered = true
    ContextCompat.registerReceiver(context, noisyReceiver, IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY), ContextCompat.RECEIVER_NOT_EXPORTED)
  }

  private fun unregisterNoisy() {
    if (!noisyRegistered) return
    noisyRegistered = false
    runCatching { context.unregisterReceiver(noisyReceiver) }
  }
  private var request: AudioFocusRequest? = null
  private var held = false

  fun request() {
    registerNoisy()
    if (held) return
    held = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
      val r = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
        .setAudioAttributes(
          PlatformAudioAttributes.Builder()
            .setUsage(PlatformAudioAttributes.USAGE_MEDIA)
            .setContentType(PlatformAudioAttributes.CONTENT_TYPE_MUSIC)
            .build(),
        )
        .setOnAudioFocusChangeListener(callback)
        .setWillPauseWhenDucked(true)
        .build()
      request = r
      audioManager.requestAudioFocus(r) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
    } else {
      @Suppress("DEPRECATION")
      audioManager.requestAudioFocus(callback, AudioManager.STREAM_MUSIC, AudioManager.AUDIOFOCUS_GAIN) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
    }
  }

  fun abandon() {
    unregisterNoisy()
    if (!held) return
    held = false
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
      request?.let { audioManager.abandonAudioFocusRequest(it) }
    } else {
      @Suppress("DEPRECATION")
      audioManager.abandonAudioFocus(callback)
    }
  }
}
