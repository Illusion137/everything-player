import AVFoundation
import CryptoKit
import UIKit

final class EPAnimatedArtworkStore {
  static let shared = EPAnimatedArtworkStore()

  private static let maxFiles = 40
  private let dir: URL
  private let queue = DispatchQueue(label: "everythingplayer.animated-artwork")
  private let session = URLSession(configuration: .default)
  private var videoWaiters: [String: [(URL?) -> Void]] = [:]
  private var previewWaiters: [String: [(UIImage?) -> Void]] = [:]
  private let previews = NSCache<NSString, UIImage>()

  private init() {
    let caches = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
    dir = caches.appendingPathComponent("EverythingPlayer/AnimatedArtwork", isDirectory: true)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    previews.countLimit = 8
    queue.async { self.prune() }
  }

  func prefetch(_ source: String) {
    preview(source) { _ in }
  }

  func video(_ source: String, completion: @escaping (URL?) -> Void) {
    queue.async { self.resolveVideo(source, completion: completion) }
  }

  func preview(_ source: String, completion: @escaping (UIImage?) -> Void) {
    if let image = previews.object(forKey: source as NSString) {
      completion(image)
      return
    }
    queue.async {
      if let image = self.previews.object(forKey: source as NSString) {
        completion(image)
        return
      }
      if self.previewWaiters[source] != nil {
        self.previewWaiters[source]?.append(completion)
        return
      }
      self.previewWaiters[source] = [completion]
      self.resolveVideo(source) { url in
        guard let url else { return self.finishPreview(source, nil) }
        let generator = AVAssetImageGenerator(asset: AVURLAsset(url: url))
        generator.appliesPreferredTrackTransform = true
        generator.requestedTimeToleranceBefore = .zero
        generator.requestedTimeToleranceAfter = .zero
        generator.generateCGImagesAsynchronously(forTimes: [NSValue(time: .zero)]) { _, cgImage, _, _, _ in
          self.queue.async { self.finishPreview(source, cgImage.map { UIImage(cgImage: $0) }) }
        }
      }
    }
  }

  private func finishPreview(_ source: String, _ image: UIImage?) {
    if let image { previews.setObject(image, forKey: source as NSString) }
    let waiters = previewWaiters.removeValue(forKey: source) ?? []
    waiters.forEach { $0(image) }
  }

  private func resolveVideo(_ source: String, completion: @escaping (URL?) -> Void) {
    guard let url = URL(string: source) else { return completion(nil) }
    if url.isFileURL {
      return completion(FileManager.default.fileExists(atPath: url.path) ? url : nil)
    }
    let local = localURL(for: url)
    if FileManager.default.fileExists(atPath: local.path) {
      try? FileManager.default.setAttributes([.modificationDate: Date()], ofItemAtPath: local.path)
      return completion(local)
    }
    if videoWaiters[source] != nil {
      videoWaiters[source]?.append(completion)
      return
    }
    videoWaiters[source] = [completion]
    session.downloadTask(with: url) { tmp, response, _ in
      var result: URL?
      let ok = (response as? HTTPURLResponse).map { (200..<300).contains($0.statusCode) } ?? true
      if let tmp, ok {
        try? FileManager.default.removeItem(at: local)
        if (try? FileManager.default.moveItem(at: tmp, to: local)) != nil { result = local }
      }
      self.queue.async {
        let waiters = self.videoWaiters.removeValue(forKey: source) ?? []
        waiters.forEach { $0(result) }
      }
    }.resume()
  }

  private func localURL(for url: URL) -> URL {
    let digest = SHA256.hash(data: Data(url.absoluteString.utf8)).map { String(format: "%02x", $0) }.joined()
    let ext = ["mp4", "m4v", "mov"].contains(url.pathExtension.lowercased()) ? url.pathExtension.lowercased() : "mp4"
    return dir.appendingPathComponent(digest).appendingPathExtension(ext)
  }

  private func prune() {
    let fm = FileManager.default
    guard let files = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.contentModificationDateKey]),
          files.count > Self.maxFiles else { return }
    let dated = files.map { ($0, (try? $0.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast) }
    dated.sorted { $0.1 > $1.1 }.dropFirst(Self.maxFiles).forEach { try? fm.removeItem(at: $0.0) }
  }
}
