package com.margelo.nitro.everythingplayer

import androidx.annotation.Keep
import com.facebook.proguard.annotations.DoNotStrip
import com.margelo.nitro.NitroModules
import com.margelo.nitro.core.Promise
import com.margelo.nitro.everythingplayer.engine.EPError
import com.margelo.nitro.everythingplayer.engine.EPErrorCode
import com.margelo.nitro.everythingplayer.engine.EPSharePlayMedia
import com.margelo.nitro.everythingplayer.engine.EPSharePlayNearby
import org.json.JSONObject
import java.io.File

@DoNotStrip
@Keep
class HybridSharePlay : HybridSharePlaySpec() {
  private val context
    get() = NitroModules.applicationContext
      ?: throw EPError(EPErrorCode.UNKNOWN, "React context is not available yet")

  @Volatile private var callback: ((NativeSharePlayEvent) -> Unit)? = null
  private var nearby: EPSharePlayNearby? = null

  private fun transport(): EPSharePlayNearby =
    nearby ?: EPSharePlayNearby(context.applicationContext).also { t ->
      t.onEvent = { e -> forward(e) }
      nearby = t
    }

  private fun forward(e: EPSharePlayNearby.Event) {
    val type = NativeSharePlayEventType.values().firstOrNull { it.wire() == e.type } ?: return
    val state = e.state?.let { s -> NativeSharePlayPeerState.values().firstOrNull { it.name.lowercase() == s } }
    callback?.invoke(NativeSharePlayEvent(type, e.peerId, e.name, state, e.data, e.transferId, e.path, e.progress, e.message))
  }

  /** `PEER_FOUND` → `peer-found`. */
  private fun NativeSharePlayEventType.wire(): String = name.lowercase().replace('_', '-')

  override fun start(role: NativeSharePlayRole, displayName: String) =
    transport().start(if (role == NativeSharePlayRole.HOST) "host" else "guest", displayName)

  override fun stop() {
    nearby?.stop()
  }

  override fun connect(peerId: String) = transport().connect(peerId)
  override fun respond(peerId: String, accept: Boolean) = transport().respond(peerId, accept)
  override fun disconnect(peerId: String) = transport().disconnect(peerId)
  override fun send(peerId: String, data: String) = transport().send(peerId, data)
  override fun sendFile(peerId: String, transferId: String, path: String) = transport().sendFile(peerId, transferId, path)

  override fun exportMedia(trackId: String): Promise<NativeMediaBundle?> {
    val ctx = context
    return Promise.async {
      val bundle = EPSharePlayMedia.export(ctx, trackId) ?: return@async null
      NativeMediaBundle(
        trackId,
        bundle.record.toString(),
        bundle.files.map { (name, file) -> NativeMediaFile(name, file.absolutePath, file.length().toDouble()) }.toTypedArray(),
      )
    }
  }

  override fun importMedia(track: NativeTrack, record: String, files: Array<NativeMediaFile>): Promise<NativeTrack> {
    val ctx = context
    return Promise.async {
      val playable = EPSharePlayMedia.import(
        ctx,
        track.toEngine(),
        JSONObject(record),
        files.associate { it.name to File(it.path) },
      )
      playable.toNative()
    }
  }

  override fun removeMedia(trackId: String): Promise<Unit> {
    val ctx = context
    return Promise.async { EPSharePlayMedia.remove(ctx, trackId) }
  }

  override fun setOnEvent(callback: (event: NativeSharePlayEvent) -> Unit) {
    this.callback = callback
  }
}
