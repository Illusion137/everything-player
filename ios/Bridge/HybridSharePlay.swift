import Foundation
import NitroModules

final class HybridSharePlay: HybridSharePlaySpec {
  private let transport = EPMultipeer()
  private var callback: ((NativeSharePlayEvent) -> Void)?
  private let lock = NSLock()

  override init() {
    super.init()
    transport.onEvent = { [weak self] e in self?.forward(e) }
  }

  private func forward(_ e: EPMultipeer.Event) {
    guard let type = NativeSharePlayEventType(fromString: e.type), let callback = lock.sync({ self.callback }) else { return }
    callback(NativeSharePlayEvent(
      type: type, peerId: e.peerId, name: e.name,
      state: e.state.flatMap(NativeSharePlayPeerState.init(fromString:)),
      data: e.data, transferId: e.transferId, path: e.path, progress: e.progress, message: e.message))
  }

  func start(role: NativeSharePlayRole, displayName: String) throws {
    transport.start(role: role == .host ? .host : .guest, name: displayName)
  }

  func stop() throws { transport.stop() }
  func connect(peerId: String) throws { transport.connect(peerId) }
  func respond(peerId: String, accept: Bool) throws { transport.respond(peerId, accept: accept) }
  func disconnect(peerId: String) throws { transport.disconnect(peerId) }
  func send(peerId: String, data: String) throws { transport.send(peerId, data) }

  func sendFile(peerId: String, transferId: String, path: String) throws {
    transport.sendFile(peerId, transferId: transferId, path: path)
  }

  func exportMedia(trackId: String) throws -> Promise<NativeMediaBundle?> {
    Promise.async { () -> NativeMediaBundle? in
      guard let bundle = EPDownloads.shared.exportBundle(trackId) else { return nil }
      return NativeMediaBundle(
        trackId: trackId, record: bundle.record,
        files: bundle.files.map { NativeMediaFile(name: $0.name, path: $0.url.path, size: Double($0.size)) })
    }
  }

  func importMedia(track: NativeTrack, record: String, files: [NativeMediaFile]) throws -> Promise<NativeTrack> {
    Promise.async {
      try EPDownloads.shared.importBundle(
        track: EPTrack(native: track), record: record,
        files: files.map { (name: $0.name, path: $0.path) })
      return track
    }
  }

  func removeMedia(trackId: String) throws -> Promise<Void> {
    Promise.async { EPDownloads.shared.remove(trackId) }
  }

  func setOnEvent(callback: @escaping (NativeSharePlayEvent) -> Void) throws {
    lock.sync { self.callback = callback }
  }
}
