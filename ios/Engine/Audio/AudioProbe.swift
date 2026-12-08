import AVFoundation

final class EPAudioProbe {
  private static let queue = DispatchQueue(label: "everythingplayer.probe", qos: .utility)
  private let lock = NSLock()
  private var cancelled = false

  private var isCancelled: Bool {
    lock.lock(); defer { lock.unlock() }
    return cancelled
  }

  func cancel() {
    lock.lock(); cancelled = true; lock.unlock()
  }

  @discardableResult
  static func start(url: URL, headers: [String: String], from: Double, to: Double, into analyzer: EPBeatAnalyzer, completion: @escaping (Bool) -> Void) -> EPAudioProbe {
    let probe = EPAudioProbe()
    queue.async {
      let ok = probe.run(url: url, headers: headers, from: from, to: to, into: analyzer)
      DispatchQueue.main.async { completion(ok && !probe.isCancelled) }
    }
    return probe
  }

  private func run(url: URL, headers: [String: String], from: Double, to: Double, into analyzer: EPBeatAnalyzer) -> Bool {
    let asset = AVURLAsset(url: url, options: headers.isEmpty ? nil : ["AVURLAssetHTTPHeaderFieldsKey": headers])
    guard !isCancelled, let track = asset.tracks(withMediaType: .audio).first,
          let reader = try? AVAssetReader(asset: asset) else { return false }
    let duration = asset.duration.seconds
    let start = max(0, from)
    let end = duration.isFinite && duration > 0 ? min(to, duration) : to
    guard end > start else { return false }
    reader.timeRange = CMTimeRange(
      start: CMTime(seconds: start, preferredTimescale: 48000),
      end: CMTime(seconds: end, preferredTimescale: 48000))
    let output = AVAssetReaderTrackOutput(track: track, outputSettings: [
      AVFormatIDKey: kAudioFormatLinearPCM,
      AVLinearPCMBitDepthKey: 32,
      AVLinearPCMIsFloatKey: true,
      AVLinearPCMIsNonInterleaved: false,
      AVLinearPCMIsBigEndianKey: false,
    ])
    output.alwaysCopiesSampleData = false
    guard reader.canAdd(output) else { return false }
    reader.add(output)
    guard reader.startReading() else { return false }
    var samples: [Float] = []
    while let buffer = output.copyNextSampleBuffer() {
      if isCancelled {
        reader.cancelReading()
        return false
      }
      let time = CMSampleBufferGetPresentationTimeStamp(buffer).seconds
      guard time.isFinite,
            let description = CMSampleBufferGetFormatDescription(buffer),
            let format = CMAudioFormatDescriptionGetStreamBasicDescription(description)?.pointee,
            let block = CMSampleBufferGetDataBuffer(buffer) else { continue }
      let channels = Int(format.mChannelsPerFrame)
      let frames = CMSampleBufferGetNumSamples(buffer)
      let length = CMBlockBufferGetDataLength(block)
      guard channels > 0, frames > 0, length >= frames * channels * 4 else { continue }
      if samples.count < frames * channels { samples = [Float](repeating: 0, count: frames * channels) }
      samples.withUnsafeMutableBytes { raw in
        _ = CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: frames * channels * 4, destination: raw.baseAddress!)
      }
      samples.withUnsafeBufferPointer { ptr in
        let base = ptr.baseAddress!
        analyzer.push((0..<channels).map { base.advanced(by: $0) }, stride: channels, frames: frames, sampleRate: format.mSampleRate, at: time, stream: 1)
      }
    }
    return reader.status == .completed
  }
}
