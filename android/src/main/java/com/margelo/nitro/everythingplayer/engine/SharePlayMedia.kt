package com.margelo.nitro.everythingplayer.engine

import android.content.Context
import android.net.Uri
import androidx.annotation.OptIn
import androidx.media3.common.C
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.DataSpec
import androidx.media3.datasource.cache.CacheDataSource
import org.json.JSONObject
import java.io.File

/**
 * Media bundles for SharePlay on Android.
 *
 * - SABR downloads are plain files (EPSabrDownloads) and travel as-is.
 * - Progressive downloads live in ExoPlayer's download cache; they're read out into one file to send,
 *   and receivers play that file directly (the track's url is pointed at it).
 * - HLS downloads are many cached segments; they aren't bundled, so peers stream the URL instead.
 */
@OptIn(UnstableApi::class)
object EPSharePlayMedia {
  data class Bundle(val record: JSONObject, val files: List<Pair<String, File>>)

  private fun directory(context: Context): File = File(context.filesDir, "everythingplayer-shareplay").apply { mkdirs() }

  private fun safe(trackId: String) = trackId.map { if (it.isLetterOrDigit() || it == '-' || it == '_') it else '_' }.joinToString("")

  /** A media file received in an earlier session step (host relaying a guest's track). */
  private fun importedFile(context: Context, trackId: String): File? =
    directory(context).listFiles()?.firstOrNull { it.name.startsWith(safe(trackId) + ".") && !it.name.endsWith(".part") }

  fun export(context: Context, trackId: String): Bundle? {
    EPSabrDownloads.exportBundle(context, trackId)?.let { (record, files) ->
      return Bundle(record, files.map { it.name to it })
    }
    importedFile(context, trackId)?.let { file ->
      return Bundle(JSONObject().put("kind", "file").put("name", file.name), listOf(file.name to file))
    }
    val download = EPDownloads.manager(context).downloadIndex.getDownload(trackId) ?: return null
    if (download.state != androidx.media3.exoplayer.offline.Download.STATE_COMPLETED) return null
    val request = download.request
    if (request.mimeType?.contains("mpegurl", ignoreCase = true) == true || request.streamKeys.isNotEmpty()) return null
    val ext = request.uri.lastPathSegment?.substringAfterLast('.', "")?.takeIf { it.length in 1..5 } ?: "media"
    val out = File(directory(context), "${safe(trackId)}.export.$ext")
    if (!out.exists() || out.length() == 0L) {
      val part = File(out.path + ".part")
      val source = CacheDataSource.Factory()
        .setCache(EPMediaCache.downloads(context))
        .setUpstreamDataSourceFactory(null)
        .createDataSource()
      try {
        source.open(DataSpec.Builder().setUri(request.uri).setKey(request.customCacheKey).build())
        part.outputStream().use { output ->
          val buffer = ByteArray(64 * 1024)
          while (true) {
            val n = source.read(buffer, 0, buffer.size)
            if (n == C.RESULT_END_OF_INPUT) break
            output.write(buffer, 0, n)
          }
        }
      } catch (e: Exception) {
        part.delete()
        return null
      } finally {
        runCatching { source.close() }
      }
      part.renameTo(out)
    }
    return Bundle(JSONObject().put("kind", "file").put("name", out.name), listOf(out.name to out))
  }

  /** Install received files. Returns the track to play. */
  fun import(context: Context, track: EPTrack, record: JSONObject, files: Map<String, File>): EPTrack {
    if (record.optString("kind") == "sabr") {
      EPSabrDownloads.importBundle(context, track, record, files)
      return track
    }
    val (name, source) = files.entries.firstOrNull()?.toPair() ?: throw EPError(EPErrorCode.UNKNOWN, "SharePlay bundle is empty")
    val ext = name.substringAfterLast('.', "media")
    val dest = File(directory(context), "${safe(track.id)}.$ext")
    dest.delete()
    if (!source.renameTo(dest)) {
      source.copyTo(dest, overwrite = true)
      source.delete()
    }
    return track.copy(url = Uri.fromFile(dest).toString(), headers = emptyMap(), userAgent = null)
  }

  fun remove(context: Context, trackId: String) {
    EPSabrDownloads.remove(context, trackId)
    directory(context).listFiles()?.filter { it.name.startsWith(safe(trackId) + ".") }?.forEach { it.delete() }
  }
}
