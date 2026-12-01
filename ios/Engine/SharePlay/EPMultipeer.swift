import Foundation
import MultipeerConnectivity

/// SharePlay transport over MultipeerConnectivity (Wi-Fi, peer-to-peer Wi-Fi and Bluetooth; Apple devices only).
///
/// Star topology: the host advertises and accepts invitations; guests browse and invite the host.
/// Requires `NSLocalNetworkUsageDescription` and `NSBonjourServices` = `_ep-shareplay._tcp`, `_ep-shareplay._udp`.
final class EPMultipeer: NSObject {
  enum Role { case host, guest }

  struct Event {
    var type: String
    var peerId: String?
    var name: String?
    var state: String?
    var data: String?
    var transferId: String?
    var path: String?
    var progress: Double?
    var message: String?
  }

  static let serviceType = "ep-shareplay"

  var onEvent: ((Event) -> Void)?

  private let lock = NSRecursiveLock()
  private var role: Role?
  private var me: MCPeerID?
  private var session: MCSession?
  private var advertiser: MCNearbyServiceAdvertiser?
  private var browser: MCNearbyServiceBrowser?
  private var ids: [MCPeerID: String] = [:]
  private var peers: [String: MCPeerID] = [:]
  private var invitations: [String: (Bool, MCSession?) -> Void] = [:]
  private var progressObservers: [String: NSKeyValueObservation] = [:]

  private lazy var incomingDirectory: URL = {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent("ep-shareplay-incoming", isDirectory: true)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    return dir
  }()

  private func emit(_ event: Event) { onEvent?(event) }

  private func id(for peer: MCPeerID) -> String {
    lock.lock(); defer { lock.unlock() }
    if let existing = ids[peer] { return existing }
    let id = UUID().uuidString
    ids[peer] = id
    peers[id] = peer
    return id
  }

  private func peer(_ id: String) -> MCPeerID? {
    lock.lock(); defer { lock.unlock() }
    return peers[id]
  }

  private static func displayName(_ name: String) -> String {
    var trimmed = name.isEmpty ? "Everything Player" : name
    while trimmed.utf8.count > 63 { trimmed.removeLast() }
    return trimmed
  }

  func start(role: Role, name: String) {
    stop()
    let me = MCPeerID(displayName: Self.displayName(name))
    let session = MCSession(peer: me, securityIdentity: nil, encryptionPreference: .required)
    session.delegate = self
    lock.lock()
    self.role = role
    self.me = me
    self.session = session
    lock.unlock()
    switch role {
    case .host:
      let advertiser = MCNearbyServiceAdvertiser(peer: me, discoveryInfo: ["v": "1"], serviceType: Self.serviceType)
      advertiser.delegate = self
      lock.sync { self.advertiser = advertiser }
      advertiser.startAdvertisingPeer()
    case .guest:
      let browser = MCNearbyServiceBrowser(peer: me, serviceType: Self.serviceType)
      browser.delegate = self
      lock.sync { self.browser = browser }
      browser.startBrowsingForPeers()
    }
  }

  func stop() {
    lock.lock()
    let (advertiser, browser, session, pending) = (self.advertiser, self.browser, self.session, invitations)
    self.advertiser = nil
    self.browser = nil
    self.session = nil
    self.role = nil
    self.me = nil
    invitations = [:]
    ids = [:]
    peers = [:]
    progressObservers = [:]
    lock.unlock()
    advertiser?.stopAdvertisingPeer()
    browser?.stopBrowsingForPeers()
    pending.values.forEach { $0(false, nil) }
    session?.disconnect()
    try? FileManager.default.removeItem(at: incomingDirectory)
  }

  func connect(_ peerId: String) {
    guard let peer = peer(peerId), let browser = lock.sync({ self.browser }), let session = lock.sync({ self.session }) else {
      emit(Event(type: "peer-state", peerId: peerId, state: "disconnected", message: "Unknown host"))
      return
    }
    browser.invitePeer(peer, to: session, withContext: nil, timeout: 30)
  }

  func respond(_ peerId: String, accept: Bool) {
    let handler: ((Bool, MCSession?) -> Void)? = lock.sync { invitations.removeValue(forKey: peerId) }
    handler?(accept, accept ? lock.sync({ self.session }) : nil)
  }

  func disconnect(_ peerId: String) {
    // MCSession can't drop a single peer; the host asks the guest to leave over the protocol,
    // and a guest disconnecting from its only peer (the host) is a full disconnect.
    if lock.sync({ role }) == .guest { lock.sync({ session })?.disconnect() }
  }

  func send(_ peerId: String, _ text: String) {
    guard let peer = peer(peerId), let session = lock.sync({ self.session }) else { return }
    do {
      try session.send(Data(text.utf8), toPeers: [peer], with: .reliable)
    } catch {
      emit(Event(type: "error", peerId: peerId, message: error.localizedDescription))
    }
  }

  func sendFile(_ peerId: String, transferId: String, path: String) {
    guard let peer = peer(peerId), let session = lock.sync({ self.session }) else {
      emit(Event(type: "file-failed", peerId: peerId, transferId: transferId, message: "Peer not connected"))
      return
    }
    session.sendResource(at: URL(fileURLWithPath: path), withName: transferId, toPeer: peer) { [weak self] error in
      if let error {
        self?.emit(Event(type: "file-failed", peerId: peerId, transferId: transferId, message: error.localizedDescription))
      }
    }
  }
}

extension EPMultipeer: MCSessionDelegate {
  func session(_ session: MCSession, peer peerID: MCPeerID, didChange state: MCSessionState) {
    let s: String
    switch state {
    case .connecting: s = "connecting"
    case .connected: s = "connected"
    case .notConnected: s = "disconnected"
    @unknown default: return
    }
    emit(Event(type: "peer-state", peerId: id(for: peerID), name: peerID.displayName, state: s))
  }

  func session(_ session: MCSession, didReceive data: Data, fromPeer peerID: MCPeerID) {
    guard let text = String(data: data, encoding: .utf8) else { return }
    emit(Event(type: "message", peerId: id(for: peerID), data: text))
  }

  func session(_ session: MCSession, didStartReceivingResourceWithName resourceName: String, fromPeer peerID: MCPeerID, with progress: Progress) {
    let peerId = id(for: peerID)
    var last = 0.0
    let observer = progress.observe(\.fractionCompleted) { [weak self] p, _ in
      let value = p.fractionCompleted
      guard value - last >= 0.02 else { return }
      last = value
      self?.emit(Event(type: "file-progress", peerId: peerId, transferId: resourceName, progress: value))
    }
    lock.sync { progressObservers[resourceName] = observer }
  }

  func session(_ session: MCSession, didFinishReceivingResourceWithName resourceName: String, fromPeer peerID: MCPeerID, at localURL: URL?, withError error: Error?) {
    lock.sync { progressObservers[resourceName] = nil }
    let peerId = id(for: peerID)
    guard let localURL, error == nil else {
      emit(Event(type: "file-failed", peerId: peerId, transferId: resourceName, message: error?.localizedDescription ?? "Transfer failed"))
      return
    }
    // The system deletes `localURL` when this callback returns, so move it first.
    let safe = String(resourceName.map { $0.isLetter || $0.isNumber || $0 == "-" ? $0 : "_" })
    let dest = incomingDirectory.appendingPathComponent(safe)
    do {
      try FileManager.default.createDirectory(at: incomingDirectory, withIntermediateDirectories: true)
      try? FileManager.default.removeItem(at: dest)
      try FileManager.default.moveItem(at: localURL, to: dest)
      emit(Event(type: "file-received", peerId: peerId, transferId: resourceName, path: dest.path))
    } catch {
      emit(Event(type: "file-failed", peerId: peerId, transferId: resourceName, message: error.localizedDescription))
    }
  }

  func session(_ session: MCSession, didReceive stream: InputStream, withName streamName: String, fromPeer peerID: MCPeerID) {
    stream.close()
  }
}

extension EPMultipeer: MCNearbyServiceAdvertiserDelegate {
  func advertiser(_ advertiser: MCNearbyServiceAdvertiser, didReceiveInvitationFromPeer peerID: MCPeerID, withContext context: Data?, invitationHandler: @escaping (Bool, MCSession?) -> Void) {
    let peerId = id(for: peerID)
    lock.sync { invitations[peerId] = invitationHandler }
    emit(Event(type: "join-request", peerId: peerId, name: peerID.displayName))
  }

  func advertiser(_ advertiser: MCNearbyServiceAdvertiser, didNotStartAdvertisingPeer error: Error) {
    emit(Event(type: "error", message: "Could not advertise: \(error.localizedDescription)"))
  }
}

extension EPMultipeer: MCNearbyServiceBrowserDelegate {
  func browser(_ browser: MCNearbyServiceBrowser, foundPeer peerID: MCPeerID, withDiscoveryInfo info: [String: String]?) {
    guard info?["v"] == "1" else { return }
    emit(Event(type: "peer-found", peerId: id(for: peerID), name: peerID.displayName))
  }

  func browser(_ browser: MCNearbyServiceBrowser, lostPeer peerID: MCPeerID) {
    emit(Event(type: "peer-lost", peerId: id(for: peerID)))
  }

  func browser(_ browser: MCNearbyServiceBrowser, didNotStartBrowsingForPeers error: Error) {
    emit(Event(type: "error", message: "Could not browse: \(error.localizedDescription)"))
  }
}
