package com.margelo.nitro.everythingplayer.engine

import android.content.Context
import android.net.Uri
import com.google.android.gms.nearby.Nearby
import com.google.android.gms.nearby.connection.AdvertisingOptions
import com.google.android.gms.nearby.connection.ConnectionInfo
import com.google.android.gms.nearby.connection.ConnectionLifecycleCallback
import com.google.android.gms.nearby.connection.ConnectionResolution
import com.google.android.gms.nearby.connection.ConnectionsClient
import com.google.android.gms.nearby.connection.ConnectionsStatusCodes
import com.google.android.gms.nearby.connection.DiscoveredEndpointInfo
import com.google.android.gms.nearby.connection.DiscoveryOptions
import com.google.android.gms.nearby.connection.EndpointDiscoveryCallback
import com.google.android.gms.nearby.connection.Payload
import com.google.android.gms.nearby.connection.PayloadCallback
import com.google.android.gms.nearby.connection.PayloadTransferUpdate
import com.google.android.gms.nearby.connection.Strategy
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap

/**
 * SharePlay transport over Google Nearby Connections (Bluetooth / Wi-Fi, no router needed; Android only).
 *
 * Star topology: the host advertises and accepts; guests discover and request a connection.
 * Bytes payloads are capped at 32 KB, so messages are split into chunks. Files go as FILE payloads,
 * announced first so the receiver can map Nearby's payload id back to the SharePlay transfer id.
 */
class EPSharePlayNearby(private val context: Context) {
  data class Event(
    val type: String,
    val peerId: String? = null,
    val name: String? = null,
    val state: String? = null,
    val data: String? = null,
    val transferId: String? = null,
    val path: String? = null,
    val progress: Double? = null,
    val message: String? = null,
  )

  var onEvent: ((Event) -> Unit)? = null

  private companion object {
    const val SERVICE_ID = "com.everythingplayer.shareplay"
    const val KIND_MESSAGE: Byte = 'M'.code.toByte()
    const val KIND_CHUNK: Byte = 'C'.code.toByte()
    const val KIND_FILE: Byte = 'F'.code.toByte()
    const val CHUNK_SIZE = 30 * 1024
  }

  private class Partial(val count: Int) {
    val parts = arrayOfNulls<ByteArray>(count)
    var received = 0
  }

  private val client: ConnectionsClient = Nearby.getConnectionsClient(context)
  private var role: String? = null
  private var name = ""
  private val names = ConcurrentHashMap<String, String>()
  private val partials = ConcurrentHashMap<String, Partial>()
  /** Incoming FILE payload id → (peer, transfer id). */
  private val incomingTransfers = ConcurrentHashMap<Long, Pair<String, String>>()
  private val incomingFiles = ConcurrentHashMap<Long, Payload>()
  private val lastProgress = ConcurrentHashMap<Long, Double>()
  /** Outgoing FILE payload id → (peer, transfer id). */
  private val outgoingTransfers = ConcurrentHashMap<Long, Pair<String, String>>()

  private val incomingDir: File
    get() = File(context.cacheDir, "everythingplayer-shareplay-incoming").apply { mkdirs() }

  private fun emit(e: Event) = onEvent?.invoke(e)

  fun start(role: String, displayName: String) {
    stop()
    this.role = role
    this.name = displayName.ifEmpty { "Everything Player" }
    val strategy = Strategy.P2P_STAR
    if (role == "host") {
      client.startAdvertising(name, SERVICE_ID, lifecycle, AdvertisingOptions.Builder().setStrategy(strategy).build())
        .addOnFailureListener { emit(Event("error", message = "Could not advertise: ${it.message}")) }
    } else {
      client.startDiscovery(SERVICE_ID, discovery, DiscoveryOptions.Builder().setStrategy(strategy).build())
        .addOnFailureListener { emit(Event("error", message = "Could not discover: ${it.message}")) }
    }
  }

  fun stop() {
    client.stopAdvertising()
    client.stopDiscovery()
    client.stopAllEndpoints()
    role = null
    names.clear()
    partials.clear()
    incomingTransfers.clear()
    incomingFiles.clear()
    outgoingTransfers.clear()
    lastProgress.clear()
    incomingDir.deleteRecursively()
  }

  fun connect(peerId: String) {
    client.requestConnection(name, peerId, lifecycle)
      .addOnFailureListener { emit(Event("peer-state", peerId, state = "disconnected", message = it.message)) }
    emit(Event("peer-state", peerId, names[peerId], state = "connecting"))
  }

  fun respond(peerId: String, accept: Boolean) {
    if (accept) client.acceptConnection(peerId, payloads) else client.rejectConnection(peerId)
  }

  fun disconnect(peerId: String) = client.disconnectFromEndpoint(peerId)

  fun send(peerId: String, text: String) {
    val bytes = text.toByteArray(Charsets.UTF_8)
    if (bytes.size + 1 <= CHUNK_SIZE) {
      client.sendPayload(peerId, Payload.fromBytes(byteArrayOf(KIND_MESSAGE) + bytes))
      return
    }
    val id = UUID.randomUUID().toString().substring(0, 8).toByteArray(Charsets.US_ASCII)
    val count = (bytes.size + CHUNK_SIZE - 1) / CHUNK_SIZE
    for (i in 0 until count) {
      val slice = bytes.copyOfRange(i * CHUNK_SIZE, minOf(bytes.size, (i + 1) * CHUNK_SIZE))
      val header = ByteBuffer.allocate(1 + 8 + 4 + 4).put(KIND_CHUNK).put(id).putInt(i).putInt(count).array()
      client.sendPayload(peerId, Payload.fromBytes(header + slice))
    }
  }

  fun sendFile(peerId: String, transferId: String, path: String) {
    val file = File(path)
    val payload = try {
      Payload.fromFile(file)
    } catch (e: Exception) {
      emit(Event("file-failed", peerId, transferId = transferId, message = e.message))
      return
    }
    outgoingTransfers[payload.id] = peerId to transferId
    val announce = JSONObject().put("payloadId", payload.id).put("transferId", transferId).toString()
    client.sendPayload(peerId, Payload.fromBytes(byteArrayOf(KIND_FILE) + announce.toByteArray(Charsets.UTF_8)))
    client.sendPayload(peerId, payload).addOnFailureListener {
      outgoingTransfers.remove(payload.id)
      emit(Event("file-failed", peerId, transferId = transferId, message = it.message))
    }
  }

  private val discovery = object : EndpointDiscoveryCallback() {
    override fun onEndpointFound(endpointId: String, info: DiscoveredEndpointInfo) {
      if (info.serviceId != SERVICE_ID) return
      names[endpointId] = info.endpointName
      emit(Event("peer-found", endpointId, info.endpointName))
    }

    override fun onEndpointLost(endpointId: String) {
      emit(Event("peer-lost", endpointId))
    }
  }

  private val lifecycle = object : ConnectionLifecycleCallback() {
    override fun onConnectionInitiated(endpointId: String, info: ConnectionInfo) {
      names[endpointId] = info.endpointName
      if (role == "host") {
        emit(Event("join-request", endpointId, info.endpointName))
      } else {
        // The guest asked to connect, so it accepts its side right away.
        client.acceptConnection(endpointId, payloads)
      }
    }

    override fun onConnectionResult(endpointId: String, resolution: ConnectionResolution) {
      val ok = resolution.status.statusCode == ConnectionsStatusCodes.STATUS_OK
      emit(Event("peer-state", endpointId, names[endpointId], state = if (ok) "connected" else "disconnected",
        message = if (ok) null else resolution.status.statusMessage))
    }

    override fun onDisconnected(endpointId: String) {
      emit(Event("peer-state", endpointId, names[endpointId], state = "disconnected"))
    }
  }

  private val payloads = object : PayloadCallback() {
    override fun onPayloadReceived(endpointId: String, payload: Payload) {
      when (payload.type) {
        Payload.Type.BYTES -> onBytes(endpointId, payload.asBytes() ?: return)
        Payload.Type.FILE -> incomingFiles[payload.id] = payload
        else -> Unit
      }
    }

    override fun onPayloadTransferUpdate(endpointId: String, update: PayloadTransferUpdate) {
      val id = update.payloadId
      outgoingTransfers[id]?.let { (peer, transferId) ->
        when (update.status) {
          PayloadTransferUpdate.Status.SUCCESS -> outgoingTransfers.remove(id)
          PayloadTransferUpdate.Status.FAILURE, PayloadTransferUpdate.Status.CANCELED -> {
            outgoingTransfers.remove(id)
            emit(Event("file-failed", peer, transferId = transferId, message = "Transfer ${update.status}"))
          }
        }
        return
      }
      val (peer, transferId) = incomingTransfers[id] ?: return
      when (update.status) {
        PayloadTransferUpdate.Status.IN_PROGRESS -> {
          if (update.totalBytes <= 0) return
          val p = update.bytesTransferred.toDouble() / update.totalBytes
          if (p - (lastProgress[id] ?: 0.0) >= 0.02) {
            lastProgress[id] = p
            emit(Event("file-progress", peer, transferId = transferId, progress = p))
          }
        }
        PayloadTransferUpdate.Status.SUCCESS -> finishIncoming(id, peer, transferId)
        PayloadTransferUpdate.Status.FAILURE, PayloadTransferUpdate.Status.CANCELED -> {
          incomingTransfers.remove(id)
          incomingFiles.remove(id)
          lastProgress.remove(id)
          emit(Event("file-failed", peer, transferId = transferId, message = "Transfer ${update.status}"))
        }
      }
    }
  }

  private fun onBytes(peerId: String, bytes: ByteArray) {
    if (bytes.isEmpty()) return
    when (bytes[0]) {
      KIND_MESSAGE -> emit(Event("message", peerId, data = String(bytes, 1, bytes.size - 1, Charsets.UTF_8)))
      KIND_CHUNK -> {
        if (bytes.size < 17) return
        val buf = ByteBuffer.wrap(bytes)
        buf.get()
        val idBytes = ByteArray(8).also { buf.get(it) }
        val index = buf.int
        val count = buf.int
        if (count <= 0 || index !in 0 until count) return
        val key = peerId + ":" + String(idBytes, Charsets.US_ASCII)
        val partial = partials.getOrPut(key) { Partial(count) }
        if (partial.parts[index] == null) {
          partial.parts[index] = bytes.copyOfRange(17, bytes.size)
          partial.received += 1
        }
        if (partial.received == partial.count) {
          partials.remove(key)
          val out = ByteArrayOutputStream()
          partial.parts.forEach { out.write(it!!) }
          emit(Event("message", peerId, data = out.toString("UTF-8")))
        }
      }
      KIND_FILE -> {
        val o = runCatching { JSONObject(String(bytes, 1, bytes.size - 1, Charsets.UTF_8)) }.getOrNull() ?: return
        incomingTransfers[o.getLong("payloadId")] = peerId to o.getString("transferId")
      }
    }
  }

  private fun finishIncoming(payloadId: Long, peerId: String, transferId: String) {
    incomingTransfers.remove(payloadId)
    lastProgress.remove(payloadId)
    val payload = incomingFiles.remove(payloadId)
    val file = payload?.asFile()
    if (file == null) {
      emit(Event("file-failed", peerId, transferId = transferId, message = "Received file is missing"))
      return
    }
    val safe = transferId.map { if (it.isLetterOrDigit() || it == '-') it else '_' }.joinToString("")
    val dest = File(incomingDir, safe)
    try {
      val uri: Uri? = file.asUri()
      if (uri != null) {
        context.contentResolver.openInputStream(uri)?.use { input -> dest.outputStream().use { input.copyTo(it) } }
          ?: throw IllegalStateException("Cannot open received file")
        runCatching { context.contentResolver.delete(uri, null, null) }
      } else {
        @Suppress("DEPRECATION")
        val source = file.asJavaFile() ?: throw IllegalStateException("Received file is missing")
        if (!source.renameTo(dest)) {
          source.copyTo(dest, overwrite = true)
          source.delete()
        }
      }
      emit(Event("file-received", peerId, transferId = transferId, path = dest.absolutePath))
    } catch (e: Exception) {
      emit(Event("file-failed", peerId, transferId = transferId, message = e.message))
    }
  }
}
