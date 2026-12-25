import AVFoundation
import Network

enum EPLocalMedia {
  case file(URL)
  case sabr(EPLocalSabrMedia)
}

private struct EPFadeState {
  var introStart: Double
  var start: Double?
  var duration: Double
  var quiet: Bool
}

private enum EPProbeState {
  case idle, pending, done, failed
}

private struct EPRateGlide {
  var from: Float
  var start: Double
}

/// A track being reloaded after it failed on the network (or stalled), at the position it got to.
private struct EPRecovery {
  var trackId: String
  var position: Double
  var since: Double
  var attempts = 0
  var pending: DispatchWorkItem?
  var playingSince: Double?
}

struct EPActiveTrackChange {
  var lastIndex: Int?
  var lastTrackId: String?
  var lastPosition: Double
  var index: Int?
  var trackId: String?
}

final class EPPlayerEngine: EPPipelineDelegate {
  static let shared = EPPlayerEngine()

  var onStateChange: ((EPState, EPError?) -> Void)?
  var onActiveTrackChanged: ((EPActiveTrackChange) -> Void)?
  var onProgress: ((EPProgress, Int?, String?) -> Void)?
  var onError: ((EPError) -> Void)?
  var onQueueEnded: ((Int?, String?, Double) -> Void)?
  var onRemote: ((EPRemoteEvent) -> Void)?
  var onVideoQualityChanged: ((EPVideoQualityState, String?) -> Void)?
  var sabrCallbacks: EPSabrCallbackProvider?
  var localMediaResolver: ((EPTrack) -> EPLocalMedia?)?

  private let lock = NSRecursiveLock()
  private(set) var isSetup = false
  private(set) var setupOptions = EPSetupOptions()
  private var updateOptions = EPUpdateOptions()
  private var queue: [EPTrack] = []
  private var activeIndex: Int?
  private var state: EPState = .none
  private var lastError: EPError?
  private var repeatModeValue: EPRepeatMode = .off
  private var crossfadeSeconds: Double = 0
  private var volumeValue: Float = 1
  private var rateValue: Float = 1
  private var playWhenReady = false
  private var hasPlayed = false
  private var pendingSeek: Double?

  private var primary: EPPipeline?
  private var secondary: EPPipeline?
  private let sabrPool = EPSabrWarmPool()
  private var sabrTicks = 0
  private var fading = false
  private var fadeState: EPFadeState?
  private var fadeTimer: DispatchSourceTimer?
  private var quietSince: Double?
  private var mixPlan: EPMixPlan?
  private var cueing = false
  private var djFailed = false
  private var mixSession = 0
  private var probeSession = -1
  private var probes: [EPAudioProbe] = []
  private var inProbe = EPProbeState.idle
  private var planning = false
  private var lastPlanAt = 0.0
  private var rateGlide: EPRateGlide?
  private var tickTimer: DispatchSourceTimer?
  private var progressTimer: DispatchSourceTimer?
  private var resumeAfterInterruption = false
  private var interrupted = false
  private var recovery: EPRecovery?
  private var stallWatch: (position: Double, since: Double)?
  private let pathMonitor = NWPathMonitor()

  private let session = EPAudioSession()
  private let remote = EPRemoteCommands()
  private let nowPlaying = EPNowPlaying()

  private init() {
    remote.handler = { [weak self] event in self?.handleRemote(event) }
    remote.isPlaying = { [weak self] in
      guard let self else { return false }
      return self.locked { self.playWhenReady }
    }
    session.onInterruption = { [weak self] began, shouldResume in self?.handleInterruption(began: began, shouldResume: shouldResume) }
    session.onOldDeviceUnavailable = { [weak self] in
      guard let self, self.setupOptions.autoHandleInterruptions else { return }
      self.pause()
    }
    session.onWillResignActive = { [weak self] in
      guard let self, self.locked({ self.playWhenReady }) else { return }
      self.session.activate()
    }
    pathMonitor.pathUpdateHandler = { [weak self] path in
      guard path.status == .satisfied else { return }
      DispatchQueue.main.async { self?.recoverNow() }
    }
    pathMonitor.start(queue: DispatchQueue(label: "everythingplayer.path"))
    session.onMediaServicesReset = { [weak self] in
      guard let self else { return }
      self.session.configure()
      guard self.locked({ self.playWhenReady }) else { return }
      self.session.activate()
      EPAudioGraph.shared.ensureRunning()
      self.play()
    }
  }

  private func locked<T>(_ body: () -> T) -> T {
    lock.lock(); defer { lock.unlock() }
    return body()
  }

  func setup(_ options: EPSetupOptions) {
    locked {
      setupOptions = options
      isSetup = true
    }
    EPMediaCache.shared.configure(maxSizeMB: options.cacheMaxSizeMB, maxAgeSeconds: options.cacheMaxAgeSeconds, persistent: options.persistentCache)
    onMain {
      self.session.configure()
      self.startTickTimer()
      self.applyRemoteCommands()
    }
  }

  func update(_ options: EPUpdateOptions) {
    locked { updateOptions = options }
    onMain {
      self.applyRemoteCommands()
      self.restartProgressTimer()
    }
  }

  private func applyRemoteCommands() {
    let o = locked { updateOptions }
    remote.configure(capabilities: Set(o.capabilities), forwardInterval: o.forwardJumpInterval, backwardInterval: o.backwardJumpInterval)
  }

  func getQueue() -> [EPTrack] { locked { queue } }
  func getActiveIndex() -> Int? { locked { activeIndex } }
  func getState() -> EPState { locked { state } }
  func getLastError() -> EPError? { locked { lastError } }
  func getRepeatMode() -> EPRepeatMode { locked { repeatModeValue } }
  func getVolume() -> Float { locked { volumeValue } }
  func getRate() -> Float { locked { rateValue } }

  func getProgress() -> EPProgress {
    locked {
      guard let index = activeIndex, index < queue.count else { return EPProgress(position: 0, duration: 0, buffered: 0) }
      let track = queue[index]
      let duration = track.trimEnd(mediaDuration: primary?.mediaDuration) ?? 0
      let position: Double
      if let pendingSeek { position = pendingSeek } else { position = primary?.currentTime ?? track.trimStart }
      let buffered = primary?.bufferedTime ?? position
      let upper = duration > 0 ? duration : max(position, buffered)
      return EPProgress(position: min(max(0, position), upper), duration: duration, buffered: min(max(position, buffered), upper))
    }
  }

  func setRepeatMode(_ mode: EPRepeatMode) {
    locked { repeatModeValue = mode }
    onMain { self.invalidateSecondaryIfStale() }
  }

  func setCrossFade(_ seconds: Double) {
    locked { crossfadeSeconds = max(0, seconds) }
  }

  func setVolume(_ volume: Float) {
    locked { volumeValue = volume }
    onMain {
      if !self.fading { self.primary?.volume = volume }
    }
  }

  func setRate(_ rate: Float) {
    locked { rateValue = rate }
    onMain {
      self.rateGlide = nil
      self.primary?.rate = rate
      self.secondary?.rate = rate
      self.refreshNowPlaying()
    }
  }

  func setEqualizer(_ gains: [Float]) {
    EPEqualizerSettings.shared.set(gains)
  }

  func getVideoQuality() -> EPVideoQualityState {
    locked { primary }?.videoQuality ?? EPVideoQualityState()
  }

  func getVideoQualityRange() -> EPVideoQualityRange { locked { setupOptions.videoQualityRange } }

  func setVideoQualityRange(_ range: EPVideoQualityRange) {
    locked { setupOptions.videoQualityRange = range }
    onMain {
      let manual = self.primary.flatMap { p in p.videoQuality.auto ? nil : p.videoQuality.selectedId }
      try? self.primary?.setVideoQuality(manual, range: range)
      try? self.secondary?.setVideoQuality(nil, range: range)
    }
  }

  func setVideoQuality(_ id: String?) throws {
    let range = getVideoQualityRange()
    guard let primary = locked({ primary }) else {
      if id != nil { throw EPError(.unknown, "No active track") }
      return
    }
    try primary.setVideoQuality(id, range: range)
  }

  func add(_ tracks: [EPTrack], before: Int?) {
    guard !tracks.isEmpty else { return }
    let needsLoad: Bool = locked {
      let wasEmpty = queue.isEmpty
      let at = before.flatMap { $0 >= 0 && $0 <= queue.count ? $0 : nil } ?? queue.count
      queue.insert(contentsOf: tracks, at: at)
      if let a = activeIndex, at <= a { activeIndex = a + tracks.count }
      if activeIndex == nil && wasEmpty {
        activeIndex = 0
        return true
      }
      return false
    }
    onMain {
      if needsLoad {
        self.emitActiveChange(lastIndex: nil, lastTrackId: nil, lastPosition: 0)
        self.loadActive(at: nil)
      }
      self.invalidateSecondaryIfStale()
      self.preloadUpcoming()
    }
  }

  func remove(_ indexes: [Int]) {
    var removedActive = false
    var lastId: String?
    var lastIndex: Int?
    let lastPosition = getProgress().position
    locked {
      for index in Set(indexes).sorted(by: >) where index >= 0 && index < queue.count {
        queue.remove(at: index)
        guard let a = activeIndex else { continue }
        if index == a {
          removedActive = true
          lastIndex = a
        } else if index < a {
          activeIndex = a - 1
        }
      }
      if removedActive {
        lastId = primary?.track.id
        activeIndex = queue.isEmpty ? nil : min(lastIndex ?? 0, queue.count - 1)
      }
    }
    onMain {
      if removedActive {
        self.emitActiveChange(lastIndex: lastIndex, lastTrackId: lastId, lastPosition: lastPosition)
        if self.getActiveIndex() == nil {
          self.releasePipelines()
          self.setState(.none)
          self.nowPlaying.setTrack(nil)
        } else {
          self.loadActive(at: nil)
        }
      }
      self.invalidateSecondaryIfStale()
    }
  }

  func removeUpcoming() {
    locked {
      guard let a = activeIndex, a + 1 < queue.count else { return }
      queue.removeSubrange((a + 1)...)
    }
    onMain { self.invalidateSecondaryIfStale() }
  }

  func move(from: Int, to: Int) {
    locked {
      guard from >= 0, from < queue.count, to >= 0, to < queue.count, from != to else { return }
      let t = queue.remove(at: from)
      queue.insert(t, at: to)
      guard let a = activeIndex else { return }
      if a == from {
        activeIndex = to
      } else if from < a && to >= a {
        activeIndex = a - 1
      } else if from > a && to <= a {
        activeIndex = a + 1
      }
    }
    onMain { self.invalidateSecondaryIfStale() }
  }

  func setQueue(_ tracks: [EPTrack]) {
    let lastPosition = getProgress().position
    let (keep, lastIndex, lastId): (Bool, Int?, String?) = locked {
      let activeId = activeIndex.flatMap { $0 < queue.count ? queue[$0].id : nil }
      let li = activeIndex
      queue = tracks
      if let activeId, let newIndex = tracks.firstIndex(where: { $0.id == activeId }) {
        activeIndex = newIndex
        return (true, li, activeId)
      }
      activeIndex = tracks.isEmpty ? nil : 0
      return (false, li, activeId)
    }
    onMain {
      self.invalidateSecondaryIfStale()
      guard !keep else { return }
      self.emitActiveChange(lastIndex: lastIndex, lastTrackId: lastId, lastPosition: lastPosition)
      if self.getActiveIndex() == nil {
        self.releasePipelines()
        self.setState(.none)
        self.nowPlaying.setTrack(nil)
      } else {
        self.loadActive(at: nil)
      }
    }
  }

  func newQueue(_ tracks: [EPTrack], startIndex: Int) {
    let lastPosition = getProgress().position
    let (lastIndex, lastId): (Int?, String?) = locked {
      let r = (activeIndex, currentTrackId())
      queue = tracks
      activeIndex = tracks.isEmpty ? nil : min(max(0, startIndex), tracks.count - 1)
      pendingSeek = nil
      playWhenReady = true
      return r
    }
    onMain {
      self.invalidateSecondaryIfStale()
      self.emitActiveChange(lastIndex: lastIndex, lastTrackId: lastId, lastPosition: lastPosition)
      if self.getActiveIndex() == nil {
        self.releasePipelines()
        self.setState(.none)
        self.nowPlaying.setTrack(nil)
      } else {
        self.session.activate()
        self.loadActive(at: nil)
      }
    }
  }

  /// Supply the media of a deferred track (every queue entry with this id).
  func resolveTrack(id: String, with resolved: EPTrack) {
    let touched: Bool = locked {
      var any = false
      for i in queue.indices where queue[i].id == id {
        queue[i].url = resolved.url
        queue[i].sabr = resolved.sabr
        queue[i].contentType = resolved.contentType
        queue[i].headers = resolved.headers
        queue[i].userAgent = resolved.userAgent
        if queue[i].duration == nil { queue[i].duration = resolved.duration }
        queue[i].deferred = nil
        any = true
      }
      return any
    }
    guard touched else { return }
    onMain {
      if self.currentTrackId() == id, self.primary == nil, self.getState() == .loading {
        self.loadActive(at: self.locked { self.pendingSeek })
      } else {
        self.preloadUpcoming()
      }
    }
  }

  func updateMetadata(index: Int, track: EPTrack) {
    let isActive: Bool = locked {
      guard index >= 0, index < queue.count else { return false }
      var t = queue[index]
      t.title = track.title
      t.artist = track.artist
      t.album = track.album
      t.artwork = track.artwork
      t.animatedArtwork = track.animatedArtwork
      t.animatedArtworkTall = track.animatedArtworkTall
      if let d = track.duration { t.duration = d }
      t.lyricsStart = track.lyricsStart
      t.lyricsEnd = track.lyricsEnd
      queue[index] = t
      return index == activeIndex
    }
    if isActive { onMain { self.refreshNowPlaying(trackChanged: true) } }
  }

  func skip(to index: Int, initialPosition: Double?) throws {
    let ok = locked { index >= 0 && index < queue.count }
    guard ok else { throw EPError(.unknown, "Index \(index) is out of bounds") }
    onMain { self.transition(to: index, initialPosition: initialPosition, manual: true) }
  }

  func skipToNext(initialPosition: Double?) throws {
    guard let next = locked({ nextIndex(ignoringRepeatTrack: true) }) else {
      throw EPError(.unknown, "There is no next track")
    }
    onMain { self.transition(to: next, initialPosition: initialPosition, manual: true) }
  }

  func skipToPrevious(initialPosition: Double?) throws {
    let previous: Int? = locked {
      guard let a = activeIndex else { return nil }
      if a > 0 { return a - 1 }
      return repeatModeValue == .queue && !queue.isEmpty ? queue.count - 1 : nil
    }
    guard let previous else {
      guard getActiveIndex() != nil else { throw EPError(.unknown, "There is no previous track") }
      seekTo(initialPosition ?? 0)
      return
    }
    onMain { self.transition(to: previous, initialPosition: initialPosition, manual: true) }
  }

  private func nextIndex(ignoringRepeatTrack: Bool) -> Int? {
    guard let a = activeIndex, !queue.isEmpty else { return nil }
    if !ignoringRepeatTrack && repeatModeValue == .track { return a }
    if a + 1 < queue.count { return a + 1 }
    return repeatModeValue == .queue ? 0 : nil
  }

  func play() {
    locked { playWhenReady = true }
    onMain {
      // Asked to play: an interruption that never reported its end is over.
      self.interrupted = false
      self.session.activate()
      if self.getState() == .ended || self.getState() == .stopped || self.primary == nil {
        guard self.getActiveIndex() != nil else { return }
        let start = self.getState() == .ended ? nil : self.locked { self.pendingSeek }
        self.loadActive(at: start)
        return
      }
      if case .failed = self.primary?.status { self.retry(); return }
      self.primary?.play()
      if self.fading && self.mixPlan?.started != false { self.secondary?.play() }
      self.syncState()
    }
  }

  func pause() {
    locked { playWhenReady = false }
    onMain {
      let recovering = self.recovery?.pending != nil
      self.cancelRecovery()
      self.primary?.pause()
      self.secondary?.pause()
      // A failed track waiting to be reloaded: paused now, and play() reloads it.
      if recovering { self.setState(.paused) } else { self.syncState() }
    }
  }

  func stop() {
    locked {
      playWhenReady = false
      pendingSeek = nil
    }
    onMain {
      self.cancelRecovery()
      self.releasePipelines()
      self.sabrPool.clear()
      self.setState(.stopped)
      self.refreshNowPlaying()
    }
  }

  func reset() {
    locked {
      playWhenReady = false
      pendingSeek = nil
      queue = []
      activeIndex = nil
      hasPlayed = false
    }
    onMain {
      self.cancelRecovery()
      self.releasePipelines()
      self.sabrPool.clear()
      self.setState(.none)
      self.nowPlaying.setTrack(nil)
    }
  }

  func retry() {
    onMain {
      guard self.getActiveIndex() != nil else { return }
      let position = self.primary?.currentTime
      self.loadActive(at: position)
    }
  }

  func seekTo(_ seconds: Double) {
    let target: Double? = locked {
      guard let a = activeIndex, a < queue.count else { return nil }
      let track = queue[a]
      let upper = track.trimEnd(mediaDuration: primary?.mediaDuration) ?? max(seconds, track.trimStart)
      let clamped = min(max(seconds, track.trimStart), upper)
      pendingSeek = clamped
      return clamped
    }
    guard let target else { return }
    let progress = getProgress()
    onProgress?(progress, getActiveIndex(), currentTrackId())
    onMain {
      // Waiting to reload a failed track: reload it at the new position now.
      if self.recovery?.pending != nil {
        self.recovery?.position = target
        self.recoverNow()
        return
      }
      self.cancelFade()
      if self.rateGlide != nil {
        self.rateGlide = nil
        self.primary?.rate = self.locked { self.rateValue }
      }
      if let primary = self.primary {
        primary.seek(to: target)
      } else {
        self.loadActive(at: target)
      }
      self.refreshNowPlaying()
    }
  }

  func seekBy(_ offset: Double) {
    let base = locked { pendingSeek } ?? getProgress().position
    seekTo(base + offset)
  }

  var activeTrackId: String? { currentTrackId() }

  private func currentTrackId() -> String? {
    locked { activeIndex.flatMap { $0 < queue.count ? queue[$0].id : nil } }
  }

  private func makePipeline(for track: EPTrack) -> EPPipeline {
    let options = locked { setupOptions }
    let local = localMediaResolver?(track)
    let pipeline: EPPipeline
    switch (track.sabr, local) {
    case let (sabr?, .sabr(media)):
      pipeline = EPSabrPipeline(track: track, sabr: sabr, options: options, callbacks: sabrCallbacks, local: media)
    case let (_, .file(url)) where track.sourceType == .hls && url.pathExtension.lowercased() == "m3u8":
      pipeline = EPHLSPipeline(track: track, options: options, localURL: url)
    case let (_, .file(url)):
      pipeline = EPAVPlayerPipeline(track: track, options: options, localURL: url)
    case let (sabr?, _):
      pipeline = EPSabrPipeline(track: track, sabr: sabr, options: options, callbacks: sabrCallbacks, local: nil, warmPool: sabrPool)
    case _ where track.sourceType == .hls:
      pipeline = EPHLSPipeline(track: track, options: options, localURL: nil)
    default:
      pipeline = EPAVPlayerPipeline(track: track, options: options, localURL: nil)
    }
    pipeline.delegate = self
    pipeline.rate = locked { rateValue }
    return pipeline
  }

  private func loadActive(at position: Double?) {
    cancelFade()
    releasePipelines()
    let (track, autoplay): (EPTrack?, Bool) = locked {
      guard let a = activeIndex, a < queue.count else { return (nil, false) }
      return (queue[a], playWhenReady)
    }
    guard let track else { return }
    let start = position ?? track.trimStart
    locked {
      pendingSeek = start > track.trimStart ? start : nil
      lastError = nil
    }
    if track.isDeferred {
      // Media not resolved yet: wait in `.loading`; resolveTrack() loads it.
      setState(.loading)
      refreshNowPlaying(trackChanged: true)
      preloadUpcoming()
      return
    }
    let pipeline = makePipeline(for: track)
    pipeline.volume = locked { volumeValue }
    locked { primary = pipeline }
    setState(.loading)
    refreshNowPlaying(trackChanged: true)
    pipeline.load(at: start)
    if autoplay {
      session.activate()
      pipeline.play()
    }
    preloadUpcoming()
  }

  private func releasePipelines() {
    let (p, s): (EPPipeline?, EPPipeline?) = locked {
      let r = (primary, secondary)
      primary = nil
      secondary = nil
      return r
    }
    endFade()
    resetMixSession()
    rateGlide = nil
    p?.delegate = nil
    s?.delegate = nil
    p?.teardown()
    s?.teardown()
    EPVideoHub.shared.setSource(nil)
  }

  private func transition(to index: Int, initialPosition: Double?, manual: Bool) {
    let lastPosition = getProgress().position
    let (lastIndex, lastId): (Int?, String?) = locked { (activeIndex, currentTrackId()) }
    let targetId: String? = locked { index < queue.count ? queue[index].id : nil }
    if let secondary, secondary.track.id == targetId, initialPosition == nil, !(manual && fading) {
      promoteSecondary(lastIndex: lastIndex, lastId: lastId, lastPosition: lastPosition, newIndex: index)
      return
    }
    cancelRecovery()
    locked { activeIndex = index }
    emitActiveChange(lastIndex: lastIndex, lastTrackId: lastId, lastPosition: lastPosition)
    loadActive(at: initialPosition)
  }

  private func promoteSecondary(lastIndex: Int?, lastId: String?, lastPosition: Double, newIndex: Int) {
    guard let next = secondary else { return }
    let glideFrom: Float? = mixPlan != nil ? next.rate : nil
    NSLog("[EPDJ] promote fading=%d nextT=%.2f status=%@", fading ? 1 : 0, next.currentTime, String(describing: next.status))
    // Not mid-crossfade: the preloaded track may have been cued muted (DJ beat analysis
    // plays up to EPMix.cue seconds of its intro), so rewind it before it becomes audible.
    let rewind = !fading
    if rewind { cueing = false }
    let old: EPPipeline? = locked {
      let o = primary
      primary = next
      secondary = nil
      activeIndex = newIndex
      pendingSeek = nil
      return o
    }
    endFade()
    old?.delegate = nil
    old?.teardown()
    next.volume = locked { volumeValue }
    next.bassCut = 0
    if rewind {
      next.rate = locked { rateValue }
      let start = next.track.trimStart
      if Swift.abs(next.currentTime - start) > 0.05 { next.seek(to: start) }
    }
    if let glideFrom, glideFrom != locked({ rateValue }) {
      rateGlide = EPRateGlide(from: glideFrom, start: next.currentTime)
    } else {
      rateGlide = nil
    }
    EPVideoHub.shared.setSource(next.videoSource)
    if locked({ playWhenReady }) { next.play() }
    emitActiveChange(lastIndex: lastIndex, lastTrackId: lastId, lastPosition: lastPosition)
    refreshNowPlaying(trackChanged: true)
    syncState()
    preloadUpcoming()
    onVideoQualityChanged?(next.videoQuality, next.track.id)
  }

  private func cancelFade() {
    guard fading else { return }
    endFade()
    let s = locked { () -> EPPipeline? in
      let s = secondary
      secondary = nil
      return s
    }
    s?.delegate = nil
    s?.teardown()
    primary?.volume = locked { volumeValue }
    primary?.bassCut = 0
  }

  private func endFade() {
    fading = false
    fadeState = nil
    mixPlan = nil
    quietSince = nil
    fadeTimer?.cancel()
    fadeTimer = nil
  }

  private func invalidateSecondaryIfStale() {
    warmUpcomingSabr()
    guard let secondary else { return }
    let nextId: String? = locked { nextIndex(ignoringRepeatTrack: false).flatMap { $0 < queue.count ? queue[$0].id : nil } }
    if secondary.track.id != nextId || locked({ repeatModeValue }) == .track {
      if fading { cancelFade() } else {
        locked { self.secondary = nil }
        secondary.delegate = nil
        secondary.teardown()
      }
    }
  }

  func pipeline(_ pipeline: EPPipeline, didChange status: EPPipelineStatus) {
    NSLog("[EPDJ] status %@ %@ t=%.2f", pipeline === secondary ? "SEC" : (pipeline === primary ? "PRI" : "OLD"), String(describing: status), pipeline.currentTime)
    if pipeline === secondary {
      if status == .ended, fading { finishFade() }
      return
    }
    guard pipeline === primary else { return }
    switch status {
    case .ready, .playing:
      locked { pendingSeek = nil }
      if let source = pipeline.videoSource { EPVideoHub.shared.setSource(source) }
      if status == .playing, recovery != nil, recovery?.playingSince == nil {
        recovery?.playingSince = ProcessInfo.processInfo.systemUptime
        recovery?.attempts = 0
      }
    case .ended:
      handleTrackEnded()
      return
    default:
      break
    }
    syncState()
  }

  func pipeline(_ pipeline: EPPipeline, didFail error: EPError) {
    NSLog("[EPDJ] FAIL %@ %@", pipeline === secondary ? "SEC" : "PRI", error.message)
    if pipeline === secondary {
      if fading { cancelFade() } else {
        locked { secondary = nil }
        pipeline.delegate = nil
        pipeline.teardown()
      }
      return
    }
    guard pipeline === primary else { return }
    if recover(from: pipeline, error: error) { return }
    recovery = nil
    locked {
      lastError = error
      pendingSeek = nil
    }
    setState(.error, error: error)
    onError?(error)
  }

  func pipelineDidUpdateDuration(_ pipeline: EPPipeline) {
    if pipeline === primary { refreshNowPlaying() }
  }

  func pipelineDidChangeVideoQuality(_ pipeline: EPPipeline) {
    guard pipeline === primary else { return }
    onVideoQualityChanged?(pipeline.videoQuality, pipeline.track.id)
  }

  private func syncState() {
    guard let primary else { return }
    let (pwr, played) = locked { (playWhenReady, hasPlayed) }
    let newState: EPState
    switch primary.status {
    case .idle, .loading: newState = .loading
    case .buffering: newState = .buffering
    case .ready: newState = pwr ? .buffering : (played ? .paused : .ready)
    case .playing:
      newState = pwr ? .playing : .paused
      locked { hasPlayed = true }
    case .ended: newState = .ended
    case .failed: return
    }
    setState(newState)
    refreshNowPlaying()
  }

  private func setState(_ newState: EPState, error: EPError? = nil) {
    let changed: Bool = locked {
      guard state != newState else { return false }
      state = newState
      if newState != .error { lastError = nil }
      return true
    }
    guard changed else { return }
    onStateChange?(newState, error)
  }

  private func emitActiveChange(lastIndex: Int?, lastTrackId: String?, lastPosition: Double) {
    let (index, id) = locked { (activeIndex, currentTrackId()) }
    onActiveTrackChanged?(EPActiveTrackChange(lastIndex: lastIndex, lastTrackId: lastTrackId, lastPosition: lastPosition, index: index, trackId: id))
  }

  /**
   Schedules a reload of the active track after it failed on the network (the media host answering 5xx, timing out
   or the connection dropping) while it should be playing, at the position it reached: state stays `.buffering`
   meanwhile. Reloads back off from EPRecover.firstDelay to maxDelay, and go at once when the network comes back;
   after EPRecover.window of failing the error is reported. False when it isn't one to recover from.
   */
  private func recover(from pipeline: EPPipeline, error: EPError) -> Bool {
    guard error.code == .networkError, locked({ playWhenReady }), !interrupted, pipeline.track.id == currentTrackId() else { return false }
    let now = ProcessInfo.processInfo.systemUptime
    let position = locked { pendingSeek } ?? pipeline.currentTime
    var r = recovery.flatMap { r in
      r.trackId == pipeline.track.id && (r.playingSince.map { now - $0 < EPRecover.healthy } ?? true) ? r : nil
    } ?? EPRecovery(trackId: pipeline.track.id, position: position, since: now)
    guard now - r.since < EPRecover.window else { return false }
    r.pending?.cancel()
    r.position = position
    r.playingSince = nil
    let delay = min(EPRecover.maxDelay, EPRecover.firstDelay * pow(2, Double(r.attempts)))
    let work = DispatchWorkItem { [weak self] in self?.reloadForRecovery() }
    r.pending = work
    recovery = r
    NSLog("[EPNet] %@ failed (%@) at %.2f; reloading in %.0fs (attempt %d)", r.trackId, error.message, position, delay, r.attempts + 1)
    setState(.buffering)
    DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    return true
  }

  private func reloadForRecovery() {
    guard var r = recovery, r.pending != nil else { return }
    r.pending = nil
    guard locked({ playWhenReady }), !interrupted, currentTrackId() == r.trackId else {
      recovery = nil
      return
    }
    // A stalled track that started playing again by itself needs no reload.
    if let primary, primary.status == .playing {
      r.playingSince = ProcessInfo.processInfo.systemUptime
      recovery = r
      return
    }
    r.attempts += 1
    recovery = r
    stallWatch = nil
    loadActive(at: r.position)
  }

  /// The network is back (or the position changed): a reload that's waiting goes now.
  private func recoverNow() {
    guard let work = recovery?.pending else { return }
    work.cancel()
    reloadForRecovery()
  }

  private func cancelRecovery() {
    recovery?.pending?.cancel()
    recovery = nil
    stallWatch = nil
  }

  /// Buffering (or loading) with the position stuck for EPRecover.stallTimeout counts as a network failure.
  private func watchStall(_ primary: EPPipeline) {
    guard primary.status == .buffering || primary.status == .loading, !interrupted, !fading, recovery?.pending == nil else {
      stallWatch = nil
      if let since = recovery?.playingSince, ProcessInfo.processInfo.systemUptime - since >= EPRecover.healthy { recovery = nil }
      return
    }
    let now = ProcessInfo.processInfo.systemUptime
    let position = primary.currentTime
    guard let watch = stallWatch, Swift.abs(watch.position - position) < 0.05 else {
      stallWatch = (position, now)
      return
    }
    guard now - watch.since >= EPRecover.stallTimeout else { return }
    stallWatch = nil
    _ = recover(from: primary, error: EPError(.networkError, "No progress for \(Int(EPRecover.stallTimeout))s while buffering"))
  }

  private func handleTrackEnded() {
    NSLog("[EPDJ] trackEnded fading=%d sec=%d", fading ? 1 : 0, secondary != nil ? 1 : 0)
    let (mode, active) = locked { (repeatModeValue, activeIndex) }
    if mode == .track, let active {
      let start = locked { queue[active].trimStart }
      locked { pendingSeek = nil }
      primary?.seek(to: start)
      if locked({ playWhenReady }) { primary?.play() }
      return
    }
    if fading, secondary != nil {
      finishFade()
      return
    }
    guard let next = locked({ nextIndex(ignoringRepeatTrack: true) }) else {
      let position = getProgress().position
      setState(.ended)
      onQueueEnded?(active, currentTrackId(), position)
      refreshNowPlaying()
      return
    }
    transition(to: next, initialPosition: nil, manual: false)
  }

  private func finishFade() {
    guard let next = locked({ nextIndex(ignoringRepeatTrack: true) }), secondary != nil else {
      cancelFade()
      return
    }
    let lastPosition = getProgress().position
    let (lastIndex, lastId) = locked { (activeIndex, currentTrackId()) }
    promoteSecondary(lastIndex: lastIndex, lastId: lastId, lastPosition: lastPosition, newIndex: next)
  }

  private func startTickTimer() {
    guard tickTimer == nil else { return }
    let timer = DispatchSource.makeTimerSource(queue: .main)
    timer.schedule(deadline: .now() + 0.1, repeating: 0.1)
    timer.setEventHandler { [weak self] in self?.tick() }
    tickTimer = timer
    timer.resume()
  }

  private func restartProgressTimer() {
    progressTimer?.cancel()
    progressTimer = nil
    let interval = locked { updateOptions.progressUpdateEventInterval }
    guard interval > 0 else { return }
    let timer = DispatchSource.makeTimerSource(queue: .main)
    timer.schedule(deadline: .now() + interval, repeating: interval)
    timer.setEventHandler { [weak self] in
      guard let self, self.getState() == .playing else { return }
      self.onProgress?(self.getProgress(), self.getActiveIndex(), self.currentTrackId())
    }
    progressTimer = timer
    timer.resume()
  }

  private func tick() {
    guard let primary, locked({ playWhenReady }) else { return }
    sabrTicks += 1
    if sabrTicks % 300 == 0 { warmUpcomingSabr() }
    watchStall(primary)
    applyRateGlide(primary)
    let (track, fadeLength, mode, volume, djOption) = locked { (primary.track, crossfadeSeconds, repeatModeValue, volumeValue, updateOptions.djCrossfade) }
    guard let end = track.trimEnd(mediaDuration: primary.mediaDuration) else { return }
    let position = primary.currentTime
    let remaining = end - position
    let nextIdx = locked { nextIndex(ignoringRepeatTrack: false) }
    let canFade = fadeLength > 0 && mode != .track && (end - track.trimStart) >= 2 * fadeLength
    let dj = canFade && djOption

    let lookahead = canFade ? fadeLength + (dj ? EPMix.prepare : EPBlend.silenceLookahead) : 0
    if secondary == nil, let nextIdx, mode != .track, remaining <= lookahead + 8, remaining > 0.25,
       !locked({ queue[nextIdx].isDeferred }) {
      let nextTrack = locked { queue[nextIdx] }
      let pipeline = makePipeline(for: nextTrack)
      pipeline.volume = canFade ? 0 : volume
      locked { secondary = pipeline }
      NSLog("[EPDJ] secondary created %@ remaining=%.2f end=%.2f", nextTrack.id, remaining, end)
      resetMixSession()
      pipeline.load(at: nextTrack.trimStart)
    }

    guard canFade, let secondary, getState() == .playing else { return }
    if dj && !djFailed {
      if mixPlan?.started != true { prepareMix(primary, secondary, end: end, remaining: remaining, fadeLength: fadeLength) }
      return
    }
    guard !fading else { return }
    if dj, let vocalsEnd = queued(track).vocalsEnd(before: end), position < vocalsEnd { return }
    let quiet = reachedTrailingSilence(primary, position: position, remaining: remaining, fadeLength: fadeLength)
    guard remaining <= fadeLength || quiet, secondary.status == .ready || secondary.status == .playing else { return }
    beginFade(secondary, quiet: quiet)
  }

  private func reachedTrailingSilence(_ primary: EPPipeline, position: Double, remaining: Double, fadeLength: Double) -> Bool {
    guard primary.track.endTime == nil,
          remaining <= fadeLength + EPBlend.silenceLookahead, remaining > EPBlend.minFade,
          let level = primary.level, level < EPBlend.silenceLevel else {
      quietSince = nil
      return false
    }
    let since = quietSince.flatMap { $0 <= position ? $0 : nil } ?? position
    quietSince = since
    return position - since >= EPBlend.silenceHold
  }

  private func beginFade(_ secondary: EPPipeline, quiet: Bool) {
    NSLog("[EPDJ] beginFade quiet=%d", quiet ? 1 : 0)
    fading = true
    secondary.volume = 0
    secondary.bassCut = 1
    secondary.play()
    fadeState = EPFadeState(introStart: secondary.currentTime, start: nil, duration: 0, quiet: quiet)
    startFadeTimer()
  }

  private func startFadeTimer() {
    guard fadeTimer == nil else { return }
    let timer = DispatchSource.makeTimerSource(queue: .main)
    timer.schedule(deadline: .now(), repeating: EPBlend.frameInterval)
    timer.setEventHandler { [weak self] in
      guard let self else { return }
      if self.mixPlan != nil { self.stepMix() } else { self.stepFade() }
    }
    fadeTimer = timer
    timer.resume()
  }

  private func resetMixSession() {
    mixSession += 1
    probes.forEach { $0.cancel() }
    probes = []
    inProbe = .idle
    planning = false
    lastPlanAt = 0
    cueing = false
    djFailed = false
  }

  private func probeSource(_ track: EPTrack) -> (url: URL, headers: [String: String])? {
    if let local = localMediaResolver?(track) {
      guard case let .file(url) = local, url.pathExtension.lowercased() != "m3u8" else { return nil }
      return (url, [:])
    }
    guard track.sabr == nil, track.sourceType == .raw, let raw = track.url, let url = URL(string: raw) else { return nil }
    return (url, url.isFileURL ? [:] : track.requestHeaders)
  }

  private func startProbes(_ primary: EPPipeline, _ secondary: EPPipeline, end: Double) {
    guard probeSession != mixSession else { return }
    probeSession = mixSession
    let session = mixSession
    inProbe = .failed
    let outFrom = max(primary.track.trimStart, end - EPMix.probe)
    if let outBeats = primary.beats, let source = probeSource(primary.track),
       !outBeats.covered(from: max(outFrom, end - EPMix.alignWindow), to: end) {
      probes.append(EPAudioProbe.start(url: source.url, headers: source.headers, from: outFrom, to: end, into: outBeats) { _ in })
    }
    if let inBeats = secondary.beats, let source = probeSource(secondary.track) {
      inProbe = .pending
      let from = secondary.track.trimStart
      probes.append(EPAudioProbe.start(url: source.url, headers: source.headers, from: from, to: from + EPMix.probe, into: inBeats) { [weak self] ok in
        guard let self, self.mixSession == session else { return }
        self.inProbe = ok ? .done : .failed
      })
    }
  }

  private func queued(_ track: EPTrack) -> EPTrack {
    locked { queue.first { $0.id == track.id } } ?? track
  }

  private func sameAlbum(_ a: EPTrack, _ b: EPTrack) -> Bool {
    let x = a.album?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() ?? ""
    let y = b.album?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() ?? ""
    return !x.isEmpty && x == y
  }

  private func prepareMix(_ primary: EPPipeline, _ secondary: EPPipeline, end: Double, remaining: Double, fadeLength: Double) {
    if Int(remaining * 10) % 20 == 0 { NSLog("[EPDJ] prepare rem=%.2f sec=%@ beats=%d/%d cov=%d cueing=%d plan=%d", remaining, String(describing: secondary.status), primary.beats != nil ? 1 : 0, secondary.beats != nil ? 1 : 0, (secondary.beats?.covered(from: secondary.track.trimStart, to: secondary.track.trimStart + EPMix.cue) ?? false) ? 1 : 0, cueing ? 1 : 0, mixPlan != nil ? 1 : 0) }
    switch secondary.status {
    case .ready, .playing, .buffering: break
    case .failed: return
    default:
      if remaining <= fadeLength + 1 && mixPlan == nil { failMix(secondary) }
      return
    }
    guard let outBeats = primary.beats, let inBeats = secondary.beats else { return failMix(secondary) }
    startProbes(primary, secondary, end: end)
    let inFrom = secondary.track.trimStart
    let inTo = min(inFrom + EPMix.cue, secondary.track.trimEnd(mediaDuration: secondary.mediaDuration) ?? .infinity)
    if mixPlan == nil && !inBeats.covered(from: inFrom, to: inTo) {
      if remaining <= fadeLength + 1 { return failMix(secondary) }
      if inProbe != .pending && (!cueing || secondary.status == .ready) {
        cueing = true
        secondary.volume = 0
        secondary.play()
      }
      return
    }
    if cueing {
      cueing = false
      secondary.pause()
    }
    let now = ProcessInfo.processInfo.systemUptime
    guard !planning, now - lastPlanAt >= EPMix.planInterval else { return }
    planning = true
    lastPlanAt = now
    let session = mixSession
    let request = EPMixRequest(
      out: outBeats, into: inBeats, outStart: primary.track.trimStart, outEnd: end, position: primary.currentTime,
      inStart: inFrom, inEnd: secondary.track.trimEnd(mediaDuration: secondary.mediaDuration),
      fadeLength: fadeLength, rate: Double(locked { rateValue }), sameAlbum: sameAlbum(primary.track, secondary.track),
      vocalsEnd: queued(primary.track).vocalsEnd(before: end), vocalsStart: queued(secondary.track).vocalsStart)
    EPMixPlanner.queue.async { [weak self] in
      let plan = EPMixPlanner.plan(request)
      DispatchQueue.main.async {
        guard let self, self.mixSession == session else { return }
        self.planning = false
        self.consider(plan)
      }
    }
  }

  private func consider(_ plan: EPMixPlan?) {
    NSLog("[EPDJ] consider plan=%@ pos=%.2f", plan.map { "\($0.kind) start=\($0.mixStart) in=\($0.inStart) dur=\($0.duration)" } ?? "nil", primary?.currentTime ?? -1)
    guard let primary, let secondary, !djFailed, mixPlan?.started != true,
          let end = primary.track.trimEnd(mediaDuration: primary.mediaDuration) else { return }
    let (fadeLength, rate) = locked { (crossfadeSeconds, Double(rateValue)) }
    let position = primary.currentTime
    guard let plan else {
      if mixPlan == nil && end - position <= fadeLength + EPMix.planLead { failMix(secondary) }
      return
    }
    if let current = mixPlan, current.kind == .align || plan.kind != .align { return }
    let lead = (plan.mixStart - position) / max(0.1, rate)
    guard lead > 0.2, plan.kind == .align || lead <= EPMix.planLead else { return }
    mixPlan = plan
    fading = true
    secondary.volume = 0
    secondary.bassCut = plan.swapAt == nil ? 0 : 1
    secondary.rate = Float(rate * plan.ratio)
    if secondary.status == .playing || Swift.abs(secondary.currentTime - plan.inStart) > 0.05 {
      secondary.seek(to: plan.inStart)
    }
    startFadeTimer()
  }

  private func failMix(_ secondary: EPPipeline, rewind: Bool = true) {
    NSLog("[EPDJ] failMix rewind=%d", rewind ? 1 : 0)
    djFailed = true
    if cueing {
      cueing = false
      secondary.pause()
    }
    secondary.volume = 0
    secondary.rate = locked { rateValue }
    if rewind, Swift.abs(secondary.currentTime - secondary.track.trimStart) > 0.05 { secondary.seek(to: secondary.track.trimStart) }
  }

  private func abortMix() {
    guard let secondary else { return }
    endFade()
    failMix(secondary, rewind: false)
  }

  private func slideMix(_ plan: EPMixPlan, late: Double) {
    guard plan.kind != .align else { return abortMix() }
    let step = plan.outGrid.map { 4 * $0.period } ?? late
    let shift = (late / step).rounded(.up) * step
    var next = plan
    next.mixStart += shift
    next.duration -= shift
    guard next.duration >= EPMix.slideMin else { return abortMix() }
    next.outFade = min(next.outFade, next.duration)
    next.inFade = min(next.inFade, next.duration)
    next.swapAt = next.swapAt.map { max(0, min(next.duration, $0 - shift)) }
    mixPlan = next
  }

  private func stepMix() {
    guard fading, let primary, let secondary, var plan = mixPlan, locked({ playWhenReady }) else { return }
    let (volume, rate) = locked { (volumeValue, Double(rateValue)) }
    let elapsed = primary.currentTime - plan.mixStart
    if !plan.started {
      guard secondary.status == .ready || secondary.status == .playing else {
        if elapsed > 0.5 { slideMix(plan, late: elapsed) }
        return
      }
      // Scheduled to start the moment the outgoing track reaches mixStart: AVPlayer takes ~100 ms to start on its own,
      // which an aligned mix hears as an echo and a rate lock can't win back (each rate change restarts AVPlayer).
      if secondary.status == .ready, elapsed >= -EPMix.syncLead * rate, elapsed < 0,
         let host = primary.hostTime(at: plan.mixStart), secondary.play(from: plan.inStart, at: host) {
        plan.started = true
        plan.synced = true
        plan.lastRate = secondary.rate
        mixPlan = plan
        NSLog("[EPDJ] mix scheduled in sync elapsed=%.3f", elapsed)
        return
      }
      guard elapsed >= -EPBlend.frameInterval * rate else { return }
      plan.started = true
      NSLog("[EPDJ] mix started elapsed=%.3f sec=%.2f", elapsed, secondary.currentTime)
      plan.lastRate = secondary.rate
      mixPlan = plan
      secondary.play()
      return
    }

    plan.frames += 1
    let locking = !plan.synced && (plan.kind == .align || plan.outGrid != nil)
    // A rate change that restarts playback is worth making only now and then.
    let every = secondary.smoothRate ? 6 : 30
    if locking, secondary.status == .playing, plan.frames % every == 0 {
      var error = (secondary.currentTime - plan.inStart) / plan.ratio - elapsed
      if let grid = plan.outGrid {
        var beats = (secondary.currentTime - plan.inStart) / plan.inPeriod - elapsed / grid.period
        beats -= beats.rounded()
        error = beats * grid.period
      }
      let seconds = error / rate
      let limit = Swift.abs(seconds) > 0.05 ? 0.06 : 0.02
      let target = Float(rate * plan.ratio * (1 + max(-limit, min(limit, -seconds * EPMix.gain))))
      if Swift.abs(target - plan.lastRate) > (secondary.smoothRate ? 0.0005 : 0.005) {
        secondary.rate = target
        plan.lastRate = target
      }
    }
    mixPlan = plan

    let outP = min(1, max(0, (elapsed - (plan.duration - plan.outFade)) / max(0.001, plan.outFade)))
    let inP = min(1, max(0, elapsed / max(0.001, plan.inFade)))
    if plan.kind == .align || plan.kind == .segue {
      primary.volume = volume * Float(1 - outP)
      secondary.volume = volume * Float(inP)
    } else {
      primary.volume = volume * Float(cos(EPBlend.ease(outP) * .pi / 2))
      secondary.volume = volume * Float(sin(EPBlend.ease(inP) * .pi / 2))
    }
    if let swapAt = plan.swapAt {
      let ramp = plan.outGrid.map { $0.period / 4 } ?? 0.25
      let swap = Float(min(1, max(0, (elapsed - swapAt) / ramp + 1)))
      primary.bassCut = swap
      secondary.bassCut = 1 - swap
    }
    if elapsed >= plan.duration { finishFade() }
  }

  private func applyRateGlide(_ primary: EPPipeline) {
    guard let glide = rateGlide else { return }
    let user = locked { rateValue }
    let p = min(1, max(0, (primary.currentTime - glide.start) / EPMix.glideSeconds))
    let target = glide.from + (user - glide.from) * Float(EPBlend.ease(p))
    // AVPlayer gaps on each rate change: there the glide moves in 1% steps, not every tick.
    if p >= 1 || primary.smoothRate || Swift.abs(target - primary.rate) >= EPMix.coarseRateStep { primary.rate = target }
    if p >= 1 { rateGlide = nil }
  }

  private func stepFade() {
    guard fading, let primary, let secondary, var fade = fadeState else { return }
    guard locked({ playWhenReady }), let end = primary.track.trimEnd(mediaDuration: primary.mediaDuration) else { return }
    let (volume, fadeLength) = locked { (volumeValue, crossfadeSeconds) }
    let position = primary.currentTime
    let remaining = end - position
    if fade.start == nil {
      let elapsed = secondary.currentTime - fade.introStart
      let audible = elapsed >= 0.1 && (secondary.level ?? 1) >= EPBlend.silenceLevel
      let waited = elapsed >= EPBlend.introWait || secondary.track.startTime != nil
      guard audible || waited || remaining <= EPBlend.minFade else { return }
      fade.start = position
      fade.duration = fade.quiet ? min(fadeLength, EPBlend.minFade) : max(0.05, min(fadeLength, remaining))
      fadeState = fade
    }
    let p = min(1, max(0, (position - (fade.start ?? position)) / fade.duration))
    let t = EPBlend.ease(p)
    let swap = Float(EPBlend.window(p, from: 0.4, to: 0.6))
    primary.volume = volume * Float(cos(t * .pi / 2))
    secondary.volume = volume * Float(sin(t * .pi / 2))
    primary.bassCut = swap
    secondary.bassCut = 1 - swap
    if p >= 1 || remaining <= 0.05 { finishFade() }
  }

  private func warmUpcomingSabr() {
    let (tracks, options): ([EPTrack], EPSetupOptions) = locked {
      guard let a = activeIndex, a < queue.count else { return ([], setupOptions) }
      var out: [EPTrack] = []
      var i = a
      for _ in 0..<max(0, min(setupOptions.sabrPoolAhead, queue.count - 1)) {
        i += 1
        if i >= queue.count {
          guard repeatModeValue == .queue else { break }
          i = 0
        }
        out.append(queue[i])
      }
      return (out, setupOptions)
    }
    let candidates = tracks.filter { $0.sabr != nil && !$0.isDeferred && localMediaResolver?($0) == nil }
    sabrPool.warm(candidates, options: options, provider: sabrCallbacks)
  }

  private func preloadUpcoming() {
    warmUpcomingSabr()
    let (count, tracks): (Int, [EPTrack]) = locked {
      guard let a = activeIndex else { return (0, []) }
      let n = max(0, setupOptions.preloadNext)
      return (n, Array(queue.dropFirst(a + 1).prefix(n)))
    }
    guard count > 0 else { return }
    let bytes = Int64(512 * 1024)
    for track in tracks where !track.isDeferred && track.sourceType == .raw && localMediaResolver?(track) == nil {
      guard let raw = track.url, let url = URL(string: raw), !url.isFileURL else { continue }
      EPMediaCache.shared.prefetch(url, headers: track.requestHeaders, bytes: bytes)
    }
  }

  private func refreshNowPlaying(trackChanged: Bool = false) {
    let (track, playing, rate): (EPTrack?, Bool, Float) = locked {
      (activeIndex.flatMap { $0 < queue.count ? queue[$0] : nil }, state == .playing, rateValue)
    }
    if trackChanged { nowPlaying.setTrack(track) }
    guard let track else { return }
    let progress = getProgress()
    nowPlaying.update(position: progress.position, duration: track.trimEnd(mediaDuration: primary?.mediaDuration), rate: rate, playing: playing)
  }

  private func handleRemote(_ event: EPRemoteEvent) {
    if case .play = event { session.holdForRemotePlay() }
    onRemote?(event)
    guard locked({ setupOptions.autoHandleRemoteEvents }) else { return }
    switch event {
    case .play: play()
    case .pause: pause()
    case .stop: stop()
    case .next: try? skipToNext(initialPosition: nil)
    case .previous: try? skipToPrevious(initialPosition: nil)
    case let .seek(t): seekTo(t)
    case let .jumpForward(i): seekBy(i)
    case let .jumpBackward(i): seekBy(-i)
    default: break
    }
  }

  private func handleInterruption(began: Bool, shouldResume: Bool) {
    let auto = locked { setupOptions.autoHandleInterruptions }
    interrupted = began
    if began {
      cancelRecovery()
      resumeAfterInterruption = getState() == .playing || getState() == .buffering
      if auto { pause() }
      onRemote?(.duck(paused: true, permanent: false))
    } else {
      let resume = shouldResume && resumeAfterInterruption
      resumeAfterInterruption = false
      if resume && auto {
        EPAudioGraph.shared.ensureRunning()
        play()
      }
      onRemote?(.duck(paused: !resume, permanent: !shouldResume))
    }
  }
}
