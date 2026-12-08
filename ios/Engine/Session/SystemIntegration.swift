import AVFoundation
import MediaPlayer
import UIKit

final class EPAudioSession {
  var onInterruption: ((_ began: Bool, _ shouldResume: Bool) -> Void)?
  var onOldDeviceUnavailable: (() -> Void)?
  var onWillResignActive: (() -> Void)?
  var onMediaServicesReset: (() -> Void)?
  private var tokens: [NSObjectProtocol] = []
  private var remoteTask = UIBackgroundTaskIdentifier.invalid
  private static let remoteHold: Double = 10

  init() {
    let center = NotificationCenter.default
    let session = AVAudioSession.sharedInstance()
    tokens.append(center.addObserver(forName: AVAudioSession.interruptionNotification, object: session, queue: .main) { [weak self] note in
      guard let info = note.userInfo,
            let raw = info[AVAudioSessionInterruptionTypeKey] as? UInt,
            let type = AVAudioSession.InterruptionType(rawValue: raw) else { return }
      if type == .began {
        self?.onInterruption?(true, false)
      } else {
        let opts = AVAudioSession.InterruptionOptions(rawValue: info[AVAudioSessionInterruptionOptionKey] as? UInt ?? 0)
        self?.onInterruption?(false, opts.contains(.shouldResume))
      }
    })
    tokens.append(center.addObserver(forName: AVAudioSession.routeChangeNotification, object: session, queue: .main) { [weak self] note in
      guard let raw = note.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt,
            AVAudioSession.RouteChangeReason(rawValue: raw) == .oldDeviceUnavailable else { return }
      self?.onOldDeviceUnavailable?()
    })
    tokens.append(center.addObserver(forName: AVAudioSession.mediaServicesWereResetNotification, object: session, queue: .main) { [weak self] _ in
      self?.onMediaServicesReset?()
    })
    tokens.append(center.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: .main) { [weak self] _ in
      self?.onWillResignActive?()
    })
  }

  func configure() {
    let session = AVAudioSession.sharedInstance()
    guard session.category != .playback || session.mode != .default || session.routeSharingPolicy != .longFormAudio else { return }
    try? session.setCategory(.playback, mode: .default, policy: .longFormAudio)
  }

  func activate() {
    configure()
    try? AVAudioSession.sharedInstance().setActive(true)
  }

  func holdForRemotePlay() {
    activate()
    guard remoteTask == .invalid else { return }
    remoteTask = UIApplication.shared.beginBackgroundTask { [weak self] in self?.releaseRemoteHold() }
    DispatchQueue.main.asyncAfter(deadline: .now() + Self.remoteHold) { [weak self] in self?.releaseRemoteHold() }
  }

  private func releaseRemoteHold() {
    guard remoteTask != .invalid else { return }
    UIApplication.shared.endBackgroundTask(remoteTask)
    remoteTask = .invalid
  }
}

final class EPRemoteCommands {
  var handler: ((EPRemoteEvent) -> Void)?
  var isPlaying: () -> Bool = { false }
  private var registered: [(MPRemoteCommand, Any)] = []

  func configure(capabilities: Set<String>, forwardInterval: Double, backwardInterval: Double) {
    let center = MPRemoteCommandCenter.shared()
    registered.forEach { $0.0.removeTarget($0.1) }
    registered = []

    func bind(_ command: MPRemoteCommand, _ capability: String, _ make: @escaping (MPRemoteCommandEvent) -> EPRemoteEvent?) {
      let enabled = capabilities.contains(capability)
      command.isEnabled = enabled
      guard enabled else { return }
      let target = command.addTarget { [weak self] event in
        guard let self, let mapped = make(event) else { return .commandFailed }
        self.handler?(mapped)
        return .success
      }
      registered.append((command, target))
    }

    bind(center.playCommand, "play") { _ in .play }
    bind(center.pauseCommand, "pause") { _ in .pause }
    bind(center.stopCommand, "stop") { _ in .stop }
    bind(center.nextTrackCommand, "skip-to-next") { _ in .next }
    bind(center.previousTrackCommand, "skip-to-previous") { _ in .previous }
    bind(center.changePlaybackPositionCommand, "seek-to") { e in
      (e as? MPChangePlaybackPositionCommandEvent).map { .seek($0.positionTime) }
    }
    center.skipForwardCommand.preferredIntervals = [NSNumber(value: forwardInterval)]
    center.skipBackwardCommand.preferredIntervals = [NSNumber(value: backwardInterval)]
    bind(center.skipForwardCommand, "jump-forward") { e in
      .jumpForward((e as? MPSkipIntervalCommandEvent)?.interval ?? forwardInterval)
    }
    bind(center.skipBackwardCommand, "jump-backward") { e in
      .jumpBackward((e as? MPSkipIntervalCommandEvent)?.interval ?? backwardInterval)
    }
    bind(center.likeCommand, "like") { _ in .like }
    bind(center.dislikeCommand, "dislike") { _ in .dislike }
    bind(center.bookmarkCommand, "bookmark") { _ in .bookmark }

    let togglePlay = capabilities.contains("play") || capabilities.contains("pause")
    center.togglePlayPauseCommand.isEnabled = togglePlay
    if togglePlay {
      let target = center.togglePlayPauseCommand.addTarget { [weak self] _ in
        guard let self else { return .commandFailed }
        self.handler?(self.isPlaying() ? .pause : .play)
        return .success
      }
      registered.append((center.togglePlayPauseCommand, target))
    }
  }
}

final class EPNowPlaying {
  private var artworkKey: String?
  private var artwork: MPMediaItemArtwork?
  private var animatedKey: [String?]?
  private var animated: [String: Any] = [:]
  private var info: [String: Any] = [:]

  func setTrack(_ track: EPTrack?) {
    guard let track else {
      info = [:]
      artworkKey = nil
      artwork = nil
      animatedKey = nil
      animated = [:]
      MPNowPlayingInfoCenter.default().nowPlayingInfo = nil
      return
    }
    info = [
      MPMediaItemPropertyTitle: track.title,
      MPMediaItemPropertyArtist: track.artist,
    ]
    if let album = track.album { info[MPMediaItemPropertyAlbumTitle] = album }
    let staticKey = track.artwork ?? (track.animatedArtwork ?? track.animatedArtworkTall).map { "animated:" + $0 }
    if staticKey != artworkKey {
      artworkKey = staticKey
      artwork = nil
      loadArtwork(track)
    }
    if let artwork { info[MPMediaItemPropertyArtwork] = artwork }
    let nextAnimatedKey = [track.animatedArtwork, track.animatedArtworkTall]
    if nextAnimatedKey != animatedKey {
      animatedKey = nextAnimatedKey
      animated = [:]
      if #available(iOS 26.0, *) { animated = Self.animatedEntries(track) }
    }
    info.merge(animated) { _, new in new }
    MPNowPlayingInfoCenter.default().nowPlayingInfo = info
  }

  func update(position: Double, duration: Double?, rate: Float, playing: Bool) {
    guard !info.isEmpty else { return }
    info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = position
    if let duration, duration > 0 { info[MPMediaItemPropertyPlaybackDuration] = duration }
    info[MPNowPlayingInfoPropertyPlaybackRate] = playing ? Double(rate) : 0
    info[MPNowPlayingInfoPropertyDefaultPlaybackRate] = Double(rate)
    MPNowPlayingInfoCenter.default().nowPlayingInfo = info
    MPNowPlayingInfoCenter.default().playbackState = playing ? .playing : .paused
  }

  @available(iOS 26.0, *)
  private static func animatedEntries(_ track: EPTrack) -> [String: Any] {
    let supported = Set(MPNowPlayingInfoCenter.supportedAnimatedArtworkKeys)
    let store = EPAnimatedArtworkStore.shared
    var entries: [String: Any] = [:]
    for (key, source) in [
      (MPNowPlayingInfoProperty1x1AnimatedArtwork, track.animatedArtwork),
      (MPNowPlayingInfoProperty3x4AnimatedArtwork, track.animatedArtworkTall),
    ] {
      guard let source, supported.contains(key) else { continue }
      store.prefetch(source)
      entries[key] = MPMediaItemAnimatedArtwork(
        artworkID: source,
        previewImageRequestHandler: { _, completion in store.preview(source, completion: completion) },
        videoAssetFileURLRequestHandler: { _, completion in store.video(source, completion: completion) })
    }
    return entries
  }

  private func loadArtwork(_ track: EPTrack) {
    let key = artworkKey
    let apply: (UIImage) -> Void = { [weak self] image in
      DispatchQueue.main.async {
        guard let self, self.artworkKey == key else { return }
        let art = MPMediaItemArtwork(boundsSize: image.size) { _ in image }
        self.artwork = art
        self.info[MPMediaItemPropertyArtwork] = art
        MPNowPlayingInfoCenter.default().nowPlayingInfo = self.info
      }
    }
    guard let urlString = track.artwork else {
      if let source = track.animatedArtwork ?? track.animatedArtworkTall {
        EPAnimatedArtworkStore.shared.preview(source) { image in image.map(apply) }
      }
      return
    }
    guard let url = URL(string: urlString) else { return }
    if url.isFileURL {
      if let image = UIImage(contentsOfFile: url.path) { apply(image) }
      return
    }
    URLSession.shared.dataTask(with: url) { data, _, _ in
      if let data, let image = UIImage(data: data) { apply(image) }
    }.resume()
  }
}
