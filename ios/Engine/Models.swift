import Foundation

enum EPSourceType: String {
  case raw, hls, sabr
}

enum EPState: String {
  case none, ready, playing, paused, stopped, buffering, loading, error, ended
}

enum EPRepeatMode: String {
  case off, track, queue
}

enum EPErrorCode: String {
  case sabrCallbackFailed = "sabr-callback-failed"
  case sabrUnsupported = "sabr-unsupported"
  case sabrStreamFailed = "sabr-stream-failed"
  case sourceError = "source-error"
  case networkError = "network-error"
  case decodeError = "decode-error"
  case unknown
}

struct EPError: Error, CustomStringConvertible {
  let code: EPErrorCode
  let message: String
  var trackId: String?

  init(_ code: EPErrorCode, _ message: String, trackId: String? = nil) {
    self.code = code
    self.message = message
    self.trackId = trackId
  }

  var description: String { "\(code.rawValue): \(message)" }

  static func from(_ error: Error, default code: EPErrorCode = .unknown) -> EPError {
    if let e = error as? EPError { return e }
    // AVFoundation wraps the cause (a URL error, or one of ours) as its underlying error.
    var ns: NSError? = error as NSError
    while let n = ns {
      if let e = (n as Error) as? EPError { return e }
      if n.domain == NSURLErrorDomain { return EPError(.networkError, n.localizedDescription) }
      ns = n.userInfo[NSUnderlyingErrorKey] as? NSError
    }
    return EPError(code, String(describing: error))
  }
}

struct EPSabrFormat: Codable {
  var itag: Int
  var lastModified: String
  var xtags: String?
  var mimeType: String?
  var bitrate: Int
  var averageBitrate: Int?
  var approxDurationMs: Int
  var contentLength: Int?
  var width: Int?
  var height: Int?
  var fps: Int?
  var quality: String?
  var qualityLabel: String?
  var audioQuality: String?
  var audioSampleRate: Int?
  var audioChannels: Int?
  var audioTrackId: String?
  var language: String?
  var isDrc: Bool?
  var isVb: Bool?
  var isSr: Bool?
  var isHdr: Bool?
  var isDubbed: Bool?
  var isAutoDubbed: Bool?
  var isDescriptive: Bool?
  var isSecondary: Bool?
  var isOriginal: Bool?
}

struct EPSabrInfo: Codable {
  var videoId: String
  var serverAbrStreamingUrl: String
  var videoPlaybackUstreamerConfig: String
  var formats: [EPSabrFormat]
  var poToken: String
  var clientName: Int
  var clientVersion: String
  var cookie: String?
  var duration: Double
}

struct EPTrack: Codable {
  var id: String
  var title: String
  var artist: String
  var album: String?
  var artwork: String?
  var animatedArtwork: String?
  var animatedArtworkTall: String?
  var duration: Double?
  var startTime: Double?
  var endTime: Double?
  var url: String?
  var sabr: EPSabrInfo?
  var userAgent: String?
  var contentType: String?
  var headers: [String: String]
  /// Media not resolved yet (JS resolves it on demand). Optional so stored records decode.
  var deferred: Bool? = nil
  var lyricsStart: Double? = nil
  var lyricsEnd: Double? = nil

  var isDeferred: Bool { deferred == true }

  var vocalsStart: Double? {
    guard let lyricsStart, lyricsStart.isFinite, lyricsStart > trimStart else { return nil }
    return lyricsStart
  }

  func vocalsEnd(before end: Double) -> Double? {
    guard let lyricsEnd, lyricsEnd.isFinite else { return nil }
    return min(end, max(trimStart, lyricsEnd))
  }

  var sourceType: EPSourceType {
    if sabr != nil { return .sabr }
    if let contentType = contentType?.lowercased(),
       contentType == "application/vnd.apple.mpegurl" || contentType == "application/x-mpegurl" {
      return .hls
    }
    if let url, let parsed = URL(string: url), parsed.path.lowercased().hasSuffix(".m3u8") {
      return .hls
    }
    return .raw
  }

  var requestHeaders: [String: String] {
    var h = headers
    if let userAgent, h["User-Agent"] == nil { h["User-Agent"] = userAgent }
    if let cookie = sabr?.cookie, h["Cookie"] == nil { h["Cookie"] = cookie }
    return h
  }

  var trimStart: Double { max(0, startTime ?? 0) }

  func trimEnd(mediaDuration: Double?) -> Double? {
    guard let endTime else { return duration ?? mediaDuration }
    guard let mediaDuration, mediaDuration > trimStart else { return endTime }
    return min(endTime, mediaDuration)
  }
}

struct EPVideoQualityRange: Equatable, Codable {
  var minHeight: Int?
  var maxHeight: Int?
  var maxBitrate: Int?

  func contains(height: Int?, bitrate: Int) -> Bool {
    let h = height ?? 0
    if let minHeight, h < minHeight { return false }
    if let maxHeight, h > maxHeight { return false }
    if let maxBitrate, maxBitrate > 0, bitrate > maxBitrate { return false }
    return true
  }

  func pick<T>(_ items: [T], height: (T) -> Int?, bitrate: (T) -> Int, budget: Int? = nil) -> T? {
    guard !items.isEmpty else { return nil }
    let sorted = items.sorted { (height($0) ?? 0, bitrate($0)) < (height($1) ?? 0, bitrate($1)) }
    let inRange = sorted.filter { contains(height: height($0), bitrate: bitrate($0)) }
    if let budget {
      let pool = inRange.isEmpty ? sorted : inRange
      return pool.last { bitrate($0) <= budget } ?? pool.first
    }
    if let best = inRange.last { return best }
    if let maxHeight, sorted.allSatisfy({ (height($0) ?? 0) > maxHeight }) { return sorted.first }
    if let maxBitrate, maxBitrate > 0, let fitting = sorted.last(where: { bitrate($0) <= maxBitrate }) { return fitting }
    if let minHeight, sorted.allSatisfy({ (height($0) ?? 0) < minHeight }) { return sorted.last }
    return sorted.first
  }
}

struct EPVideoQuality: Equatable {
  var id: String
  var width: Int?
  var height: Int?
  var fps: Double?
  var bitrate: Int
  var label: String
  var codec: String?
}

struct EPVideoQualityState: Equatable {
  var qualities: [EPVideoQuality] = []
  var selectedId: String?
  var auto = true
}

struct EPSetupOptions {
  var cacheMaxSizeMB: Double = 256
  var cacheMaxAgeSeconds: Double = 7 * 24 * 3600
  var preloadNext: Int = 1
  var sabrPoolAhead: Int = 1
  var persistentCache: Bool = true
  var forwardBufferSeconds: Double = 30
  var maxBufferBytes: Int = 16 * 1024 * 1024
  var enableVideo: Bool = false
  var autoHandleRemoteEvents: Bool = true
  var autoHandleInterruptions: Bool = true
  var sabrCallbackTimeoutMs: Double = 21000
  var videoQualityRange = EPVideoQualityRange(maxHeight: 720)
}

struct EPUpdateOptions {
  var capabilities: [String] = []
  var progressUpdateEventInterval: Double = 0
  var forwardJumpInterval: Double = 15
  var backwardJumpInterval: Double = 15
  var djCrossfade = false
}

struct EPProgress {
  var position: Double
  var duration: Double
  var buffered: Double
}

enum EPRemoteEvent {
  case play, pause, stop, next, previous
  case seek(Double)
  case jumpForward(Double)
  case jumpBackward(Double)
  case duck(paused: Bool, permanent: Bool)
  case playId(String, Int?)
  case playSearch(String)
  case skip(Int)
  case like, dislike, bookmark
}

enum EPEqualizer {
  static let frequencies: [Float] = [31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
  static let minGain: Float = -12
  static let maxGain: Float = 12
}

enum EPMix {
  static let prepare: Double = 60
  static let planLead: Double = 10
  static let planInterval: Double = 1
  static let startLead: Double = 1
  static let cue: Double = 20
  static let probe: Double = 45
  static let alignWindow: Double = 30
  static let alignHead: Double = 4.5
  static let alignMatch: Double = 1.5
  static let alignThreshold: Double = 0.4
  static let alignMinOverlap: Double = 0.3
  static let alignFade: Double = 3
  static let segueFade: Double = 0.03
  static let segueGap: Double = 0.3
  static let silenceDb: Float = -55
  static let silenceSkip: Double = 0.5
  static let quietDb: Float = 8
  static let minReference: Double = 20
  static let minIntroData: Double = 8
  static let introScan: Double = 45
  static let minBlend: Double = 4
  static let maxBlend: Double = 30
  static let minBeats: Double = 8
  static let minLyricBeats: Double = 4
  static let minConfidence: Double = 0.15
  static let maxStretch: Double = 0.08
  static let gain: Double = 2
  static let glideSeconds: Double = 12
  /// How far ahead of mixStart the incoming track is prerolled and scheduled to start in sync.
  static let syncLead: Double = 0.5
  /// The smallest rate step for a pipeline whose rate changes aren't seamless (each one is a short gap).
  static let coarseRateStep: Float = 0.01
  static let slideMin: Double = 1.5
}

enum EPRecover {
  /// Waits between reloads of a track that failed on the network: doubling from the first, up to the last
  static let firstDelay: Double = 1
  static let maxDelay: Double = 15
  /// How long a track keeps being reloaded before its error is reported
  static let window: Double = 10 * 60
  /// Buffering or loading this long without the position moving counts as a network failure
  static let stallTimeout: Double = 20
  /// Playing this long ends a recovery, so a later failure starts again from the first delay
  static let healthy: Double = 30
}

enum EPBlend {
  static let bassFrequency: Float = 180
  static let bassCutGain: Float = -24
  static let silenceLevel: Float = 0.008
  static let silenceHold: Double = 1.0
  static let silenceLookahead: Double = 12
  static let introWait: Double = 1.5
  static let minFade: Double = 1.5
  static let frameInterval: Double = 1.0 / 60.0

  static func ease(_ p: Double) -> Double {
    let x = min(1, max(0, p))
    return x * x * (3 - 2 * x)
  }

  static func window(_ p: Double, from: Double, to: Double) -> Double {
    ease((p - from) / (to - from))
  }
}

extension NSLocking {
  func sync<T>(_ body: () throws -> T) rethrows -> T {
    lock()
    defer { unlock() }
    return try body()
  }
}

func onMain(_ block: @escaping () -> Void) {
  if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
}
