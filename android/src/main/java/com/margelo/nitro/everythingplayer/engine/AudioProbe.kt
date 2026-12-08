package com.margelo.nitro.everythingplayer.engine

import android.content.Context
import android.media.AudioFormat
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.Looper
import java.nio.ByteOrder
import java.util.concurrent.Executors

class EPAudioProbe private constructor() {
  @Volatile private var cancelled = false

  fun cancel() {
    cancelled = true
  }

  private fun run(context: Context, uri: Uri, headers: Map<String, String>, from: Double, to: Double, into: EPBeatAnalyzer): Boolean {
    val extractor = MediaExtractor()
    var codec: MediaCodec? = null
    try {
      if (uri.scheme == "http" || uri.scheme == "https") extractor.setDataSource(uri.toString(), headers)
      else extractor.setDataSource(context, uri, headers)
      val index = (0 until extractor.trackCount).firstOrNull {
        extractor.getTrackFormat(it).getString(MediaFormat.KEY_MIME)?.startsWith("audio/") == true
      } ?: return false
      extractor.selectTrack(index)
      val format = extractor.getTrackFormat(index)
      val decoder = MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME)!!)
      codec = decoder
      decoder.configure(format, null, null, 0)
      decoder.start()
      extractor.seekTo((from * 1_000_000).toLong(), MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
      var sampleRate = format.getInteger(MediaFormat.KEY_SAMPLE_RATE)
      var channels = format.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
      var encoding = AudioFormat.ENCODING_PCM_16BIT
      val info = MediaCodec.BufferInfo()
      val limitUs = (to * 1_000_000).toLong()
      var inputDone = false
      while (!cancelled) {
        if (!inputDone) {
          val slot = decoder.dequeueInputBuffer(10_000)
          if (slot >= 0) {
            val size = decoder.getInputBuffer(slot)?.let { extractor.readSampleData(it, 0) } ?: -1
            if (size < 0 || extractor.sampleTime > limitUs) {
              decoder.queueInputBuffer(slot, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
              inputDone = true
            } else {
              decoder.queueInputBuffer(slot, 0, size, extractor.sampleTime, 0)
              extractor.advance()
            }
          }
        }
        val out = decoder.dequeueOutputBuffer(info, 10_000)
        if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
          val changed = decoder.outputFormat
          sampleRate = changed.getInteger(MediaFormat.KEY_SAMPLE_RATE)
          channels = changed.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
          if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N && changed.containsKey(MediaFormat.KEY_PCM_ENCODING)) {
            encoding = changed.getInteger(MediaFormat.KEY_PCM_ENCODING)
          }
        } else if (out >= 0) {
          val buffer = decoder.getOutputBuffer(out)
          if (buffer != null && info.size > 0 && channels > 0) {
            buffer.position(info.offset)
            buffer.limit(info.offset + info.size)
            val view = buffer.slice().order(ByteOrder.nativeOrder())
            val samples = when (encoding) {
              AudioFormat.ENCODING_PCM_FLOAT -> view.asFloatBuffer().let { b -> FloatArray(b.remaining()) { b.get(it) } }
              else -> view.asShortBuffer().let { b -> FloatArray(b.remaining()) { b.get(it) / 32768f } }
            }
            into.push(samples, channels, samples.size / channels, sampleRate.toDouble(), info.presentationTimeUs / 1_000_000.0, 1)
          }
          decoder.releaseOutputBuffer(out, false)
          if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0 || info.presentationTimeUs > limitUs) return true
        }
      }
      return false
    } catch (_: Exception) {
      return false
    } finally {
      runCatching { codec?.stop() }
      runCatching { codec?.release() }
      extractor.release()
    }
  }

  companion object {
    private val executor = Executors.newSingleThreadExecutor()
    private val main = Handler(Looper.getMainLooper())

    fun start(context: Context, uri: Uri, headers: Map<String, String>, from: Double, to: Double, into: EPBeatAnalyzer, completion: (Boolean) -> Unit): EPAudioProbe {
      val probe = EPAudioProbe()
      executor.execute {
        val ok = probe.run(context, uri, headers, from, to, into)
        main.post { completion(ok && !probe.cancelled) }
      }
      return probe
    }
  }
}
