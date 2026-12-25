# react-native-everything-player

A full-featured React Native media player built on [Nitro Modules](https://github.com/mrousavy/nitro). The public API mirrors `react-native-track-player` (RNTP) so migration is mostly an import change.

- **Audio-first**: audio-only by default; video can be enabled with a flag (see [Video](#video)).
- **Sources**: direct URLs, HLS, and YouTube SABR, auto-detected per track.
- **Native engines**: iOS (Swift, SABR via `swift-googlevideo`) and Android (Kotlin/ExoPlayer, SABR via a Kotlin port of `googlevideo`).
- **Electron**: the same TypeScript API backed by a renderer engine (MediaSource + Web Audio, SABR via vendored `googlevideo`, HLS via shaka-player). See [Electron](#electron).

---

# Interfaces

## StreamingInfo

How a track's media is located. A bare string is shorthand for a direct/HLS URL; the object form is used for SABR.

```ts
type StreamingInfo = string /* url */ | SabrStreamingInfo;

interface SabrStreamingInfo {
    videoId: string;
    serverAbrStreamingUrl: string;
    videoPlaybackUstreamerConfig: string;
    formats: SabrFormat[];            // all adaptive formats from the player response
    poToken: string;                  // cold-start placeholder; real token comes from onMintPoToken
    clientInfo: { clientName: number; clientVersion: string }; // clientName is the numeric client id
    cookie?: string;
    duration: number;                 // seconds
    callbacks: {
        /** Return fresh PoToken bytes. Called whenever the server rejects/expects a new token. */
        onMintPoToken: () => Promise<Uint8Array>;
        /** Called when the server requests a player reload (e.g. expired URL). */
        onReloadPlayerResponse: (playbackContext: ReloadPlaybackContext) => Promise<{
            videoPlaybackUstreamerConfig: string;
            serverAbrStreamingUrl: string;
        }>;
    };
}
```

### Source autodetection

The player picks an engine per track; callers never choose one explicitly.

| Condition | Engine |
| --- | --- |
| `streamingInfo` is an object with `serverAbrStreamingUrl` | SABR |
| String URL ending in `.m3u8`, or `contentType` is `application/vnd.apple.mpegurl` / `application/x-mpegURL` | HLS |
| Any other string URL | Raw (progressive) playback |

### SABR lifecycle

1. The app resolves a `SabrStreamingInfo` (player request, decipher URL, collect formats) and attaches it to the `Track`.
2. Native starts streaming with the **placeholder** `poToken` so playback begins without waiting on BotGuard.
3. `onMintPoToken` is called to obtain a real token; native swaps it in for subsequent requests.
4. If the server responds with a reload directive, native calls `onReloadPlayerResponse(playbackContext)` and continues with the returned `serverAbrStreamingUrl` and `videoPlaybackUstreamerConfig`.
5. If a callback rejects or times out, the track emits `PlaybackError` (code `sabr-callback-failed`) rather than retrying forever.

Callbacks are async JS functions invoked from native, possibly more than once and concurrently with playback. They must be idempotent.

### SABR sessions
The first response of every new SABR session carries a server backoff of about 4 s before any media is sent; requests later in the same session do not. To keep that cost to once per track:
- Seeks, including seeks after the track ended, reuse the live session (about 100–150 ms to audio).
- `sabrPoolAhead` upcoming SABR tracks get a session opened in advance: one handshake request, no media downloaded. Skipping to such a track adopts the session and starts in a few hundred ms. Pooled sessions are refreshed after 4 minutes.
- If a reused session fails before producing audio, playback retries once on a fresh session instead of erroring.
- Response bodies are parsed as they stream in, so audio starts before the full response has arrived.
- Changing the video quality still opens a new session for the new format; already-buffered audio keeps playing across it.

## Track

```ts
interface Track {
    id?: string;                       // generated if omitted
    title: string;
    artist: string;
    album?: string;
    artwork?: Artwork;
    animatedArtwork?: AnimatedArtwork; // looping video cover; see below
    duration?: number;                 // seconds
    startTime?: number;                // trim: begin playback here (seconds)
    endTime?: number;                  // trim: end playback here; crossfade respects this
    lyricsStart?: number;              // seconds (media time) the first lyric line starts; DJ mix tries to finish before it
    lyricsEnd?: number;                // seconds (media time) the last lyric line ends; DJ mix never starts before it
    streamingInfo: StreamingInfo | (() => Promise<StreamingInfo>);  // static, or resolved on demand
    upgradeArtwork?: () => Promise<Artwork>;  // fetched once the track enters the playback window
    userAgent?: string;
    contentType?: string;              // hint used by autodetection
    headers?: Record<string, string>;
    otherData?: Record<string, any>;   // opaque to the player, returned as-is
}
```

### Lazy resolution
Metadata is often available long before playback info. Pass an async function as `streamingInfo` and the player resolves it only when needed:
- **Window.** Only the previous, current and next tracks are resolved, the current one first (then next, then previous). Tracks further away keep their metadata and resolve as playback reaches them. With `RepeatMode.Queue` the window wraps around.
- **Once.** Each resolver runs at most once per track id; the result (URL or SABR info) is reused for seeks, replays and downloads.
- **Waiting.** If playback reaches a track that's still resolving, the player stays in `Loading` and starts as soon as it resolves. Gapless/crossfade preloading only uses resolved tracks.
- **Failure.** If a resolver throws, the track is removed from the queue and `PlaybackTrackResolveFailed` fires with `{ track, index, error }`. If it was the active track, playback moves to the next one (or stops if it was the last).
- **Artwork.** `upgradeArtwork`, if set, runs once when the track enters the window, and its result replaces `artwork` everywhere (queue, now playing). Errors keep the old artwork.
- `DownloadManager.download` resolves the track first if needed.

### Animated artwork
`type AnimatedArtwork = Artwork | { square?: Artwork; tall?: Artwork }`

Each value is a short, cleanly looping video file (`.mp4`/`.mov`/`.m4v`, H.264 or HEVC) given as a URL, a `file://` path or a `require()`d asset. A plain value is the square (1:1) artwork; `tall` is the 3:4 artwork used on the full-screen lock screen.

- iOS 26+: sent to the system Now Playing UI (lock screen, Control Center, Dynamic Island) as `MPMediaItemAnimatedArtwork`. Remote videos are downloaded once and kept in `Caches/EverythingPlayer/AnimatedArtwork` (the 40 most recently used are kept). The first frame is used as the preview image. HLS (`.m3u8`) sources aren't supported, so resolve them to a progressive file first.
- iOS < 26: ignored, except that when `artwork` is unset the video's first frame becomes the static artwork.
- Android and Electron: kept on the track (and in downloads) but not shown. Media3 and the Media Session API only take still images.

> Open question: the draft used snake_case (`streaming_info`, `user_agent`, ...). camelCase is used here to match RNTP; revert if you prefer the original.

## Enums

- `State`: `None | Ready | Playing | Paused | Stopped | Buffering | Loading | Error | Ended`
- `RepeatMode`: `Off | Track | Queue`
- `Capability`: `Play | Pause | Stop | SkipToNext | SkipToPrevious | SeekTo | JumpForward | JumpBackward | PlayFromSearch | ...`

---

# Functions

## Setup

| Function | Description |
| --- | --- |
| `isSetup() -> boolean` | Whether `setupPlayer` has completed. |
| `setupPlayer(options) -> Promise<void>` | Initialise the native engine. |
| `updateOptions(options) -> Promise<void>` | Update capabilities and behaviour at any time. |

`setupPlayer` options:
- `cacheConfig`: see [Caching](#caching-and-preloading)
- `enableVideo?: boolean` (default `false`): see [Video](#video)
- `videoQuality?: { minHeight?, maxHeight?, maxBitrate? }` (default `{ maxHeight: 720 }`): initial video quality range, see [Video quality](#video-quality)
- `sabrPoolAhead?: number` (default `1`): how many upcoming SABR tracks get a pre-opened session, see [SABR sessions](#sabr-sessions). `<= 0` keeps only the current track's session.

`updateOptions` options:
- `capabilities: Capability[]`, e.g. `Play, Pause, SkipToNext, SkipToPrevious, SeekTo, PlayFromSearch, ...`
- `progressUpdateEventInterval: number` (seconds; `0` disables)

## Playback options

| Function | Description |
| --- | --- |
| `setRepeatMode(mode: RepeatMode)` | `Off`, `Track`, or `Queue`. |
| `setEqualizer(bands: number[])` | Gain in dB per band; see [Equalizer](#equalizer). |
| `setCrossFade(seconds: number)` | `0` disables. See [Crossfade](#crossfade-and-trimming). |
| `getVideoQualities() -> { qualities, selected?, auto }` | Video qualities of the active track. |
| `setVideoQuality(id?: string)` | Pin a quality by `id`; `undefined` returns to automatic selection within the range. |
| `setVideoQualityRange(range)` / `getVideoQualityRange()` | Bounds used for automatic selection, new tracks and downloads. |

## Queue

| Function | Description |
| --- | --- |
| `newQueue(tracks, startIndex = 0)` | Clear the queue, add `tracks`, make `startIndex` the active track and start playing. Only the window around `startIndex` is resolved. |
| `addTrack(track)` / `addTracks(tracks)` | Append to the queue. |
| `removeTrack(index)` | Remove a track. |
| `getQueue() -> Track[]` | Current queue. |
| `getActiveTrackIndex() -> number \| undefined` | Index of the active track. |

## Transport

`play()`, `pause()`, `seekTo(seconds)`, `skipToNext()`, `skipToPrevious()`

## State

| Function | Description |
| --- | --- |
| `getProgress() -> { position, duration, buffered }` | All values in seconds. |
| `getPlaybackState() -> State` | Current state. |

## Events

`addEventListener(event, callback)` returns a subscription with `.remove()`.

Remote events: `RemoteDuck`, `RemotePrevious`, `RemoteNext`, `RemotePause`, `RemotePlay`, `RemoteSeek`.
Player events: `PlaybackState`, `PlaybackActiveTrackChanged`, `PlaybackProgressUpdated`, `PlaybackError`, `PlaybackQueueEnded`, `PlaybackVideoQualityChanged`, `PlaybackTrackResolveFailed`.

---

# Features

## SABR playback
Uses [`swift-googlevideo`](#swift-googlevideo) on iOS. See [SABR lifecycle](#sabr-lifecycle) for the callback contract.

## Video
Audio only by default. Setting `enableVideo: true` in `setupPlayer` allows video formats to be selected and exposes a `VideoSurface` component to render them.

```tsx
<VideoSurface style={{ width: '100%', aspectRatio: 16 / 9 }} />
```

With `enableVideo: false` the player never selects or downloads video formats (SABR) and ignores video tracks (HLS).

### Shared buffer
When video is enabled, every `VideoSurface` that is created renders from a **shared buffer** of the active stream rather than opening its own connection or decoder:
- The player decodes the stream once; surfaces are consumers of that single buffer.
- Mounting more surfaces (e.g. mini-player plus full-screen player) costs no extra network or decode work, and all stay in sync with the audio clock.
- A surface mounted mid-track shows the current frame immediately, and unmounting one never interrupts playback or affects other surfaces.
- On track change the buffer is swapped; surfaces follow the active track automatically.

### Video quality
`setupPlayer({ videoQuality })` sets the initial range. Automatic selection picks the best quality inside it; `useVideoQualities()` / `getVideoQualities()` list what the active track offers and `setVideoQuality(id)` pins one.

| Source | Qualities | Switching |
| --- | --- | --- |
| SABR (iOS) | H.264 formats (`id` is the itag) | Restarts only the stream behind the playhead; already-buffered audio keeps playing, video resumes at the new format. |
| HLS (iOS) | H.264/AAC variants | Automatic mode adapts per segment to measured bandwidth inside the range; a pinned variant switches immediately without interrupting audio. |
| Raw / Android | ExoPlayer video tracks (Android); range caps only (iOS raw) | ExoPlayer track selection. |

Open questions: how the buffer is shared natively (iOS: a single `AVPlayerItemVideoOutput` / `CVPixelBuffer` feed fanned out to each surface's layer; Android: one ExoPlayer video output with surfaces attached/detached), and whether frames are dropped for hidden surfaces.

## Seeking
`seekTo(seconds)` clamps to `[0, duration]` and behaves per source type. Reference: `RNTPvE/SwiftAudioEx` `AVPlayerWrapper.seek(to:)` and `SabrOpusPlayer.seek(to:)`.

| Source | Behavior |
| --- | --- |
| Raw / HLS | Native seek with zero tolerance. A seek requested before the item exists is stored and applied once loading finishes. |
| SABR | Seek inside the live session: abort the in-flight request, drop buffered segments, and send the next request with `player_time_ms = target`. Adjusting the displayed clock alone is not enough, because the server keeps sending from where it left off. A new session is only opened when the current one has failed. |
| Cached file (SABR download) | Restart the decode pipeline at the target offset without re-fetching. |

Rules carried over from the reference implementation:
- **Freeze position at the target.** While a seek reloads (state `Loading`), `getProgress().position` reports the target, not `0`. Otherwise the scrubber snaps back, and a concurrent `seekBy` would compound off the wrong position.
- **Generation counter.** Each pipeline restart increments a generation id. Callbacks from a cancelled pipeline (end-of-stream, errors) check it and exit silently, so a stale pipeline can't trigger "finished" or "failed" for the new one.
- **Keep the audio engine running** across a seek and reuse it if the PCM format matches; only the decode pipeline restarts.
- **Clamp using the best known duration:** the `Track.duration` passed in, else the stream's duration, else the target itself.
- **`seekBy(offset)`** is `seekTo(position + offset)` for SABR, using the frozen position if a seek is in flight.
- `seekTo` emits `PlaybackProgressUpdated` with the target immediately, and `Buffering`/`Loading` is exposed until audio resumes.
- Seeking beyond `endTime` (see trimming) clamps to `endTime`.

### Never buffer whole streams
**Hard rule:** the player must never download or buffer an entire stream before (or as a precondition for) playback, as a way of avoiding seek handling. Playback starts as soon as the first playable data arrives, and every seek is handled by restarting the source at the target position (see the table above).
- Buffering is a small rolling window ahead of the playhead, bounded by time and bytes.
- A seek never waits on data that hasn't been requested: it re-requests from the target and drops the old window.
- Sources that can't serve random access (SABR) are not "made seekable" by accumulating everything in memory; they are restarted at `startTimeMs`.
- Full downloads only happen through the explicit `DownloadManager` path, never as a side effect of playing.
- Note: `lib-origin/tools/youtube_audio_stream.ts` keeps every chunk of a track in memory to serve Range requests. That is acceptable for a desktop tool but must not be copied for the Android SABR path.

## Caching and preloading
`cacheConfig` (proposed fields, to be finalised):
- `maxSizeMB: number`
- `maxAgeSeconds: number`
- `preloadNext: number`: how many upcoming tracks to preload
- `persistent: boolean`: disk cache (iOS `URLCache`, Android `SimpleCache`) vs. memory only

## Crossfade and trimming
- `startTime` / `endTime` on a `Track` trim playback.
- Crossfade begins at `endTime - crossFade` (or the track's end if no `endTime`).
- Crossfade is skipped for tracks shorter than twice the fade length, for `RepeatMode.Track`, and cancelled by a manual skip.

### DJ crossfade
`updateOptions({ djCrossfade: true })` (default `false`) turns the crossfade into a planned DJ transition. `setCrossFade(seconds)` still sets the target length (it must be > 0). Each transition picks the first plan that fits:
1. **Perfect align.** If the outgoing track's last 30 s contain the opening of the next track (a "w/ transition" edit, a continuous mix, an album segue), the next track starts at exactly that point (located to a few ms with a spectral-flux fingerprint match) and replaces the outgoing one with a 3 s level-matched crossfade, at normal speed and held in sync. Tracks that share an `album` but don't overlap are joined gaplessly: the next track starts where the outgoing one goes silent, with its leading silence skipped.
2. **Intro / outro.** If the outgoing track has a quiet outro or the next track has a quiet intro (at least 4 s and at least the crossfade length, measured as more than 8 dB below the track's loud parts), the mix spans it (up to 30 s): the intro plays under the outro, so the next track's body arrives as the outgoing track ends, with the bass swapped at that point. It is beat-matched when both tracks have a steady tempo.
3. **Crossfade length.** Otherwise both tracks are beat-tracked, the incoming one is time-stretched (pitch preserved, up to ±8 %, with half/double-tempo matching) to the outgoing tempo, and the mix is `crossFade` seconds rounded to whole bars, dropped on a downbeat, with the bass swapping at the midpoint. If either track has no confident steady beat or the tempos are too far apart, it is a regular crossfade.

The analysis needs the outgoing track's tail and the next track's head ahead of time. Local files and direct URLs are decoded in the background for this (`AVAssetReader` / `MediaExtractor` / `decodeAudioData`). SABR and HLS use the decode-ahead buffer on iOS; otherwise the next track is cued muted for ~20 s and the outgoing tail is only known as it plays, so a perfect align can be missed there. During any beat-matched or aligned mix the tracks stay locked with small rate nudges; afterwards the new track glides back to the normal rate over ~12 s.

## Equalizer
`setEqualizer(bands)` takes 10 gains in dB (−12…+12) for 31, 62, 125, 250, 500, 1k, 2k, 4k, 8k, 16k Hz.
- iOS: SABR and HLS (including downloaded HLS) render through a shared `AVAudioEngine` graph with `AVAudioUnitEQ`; HLS is demuxed and decoded in-process (TS/fMP4, AAC/HE-AAC, AES-128) because AVPlayer cannot tap HLS audio. Raw URLs use an `MTAudioProcessingTap`. HLS streams the engine cannot decode (FairPlay/SAMPLE-AES, HEVC-only, AC-3) fall back to AVPlayer without EQ.
- Android: `android.media.audiofx.Equalizer` on each ExoPlayer audio session, with the 10 bands interpolated onto the device's bands.

## Downloads
`DownloadManager.download(track, { includeVideo?, videoQuality? })`. SABR downloads store audio and video as separate files (`audioPath`, `videoPath`); HLS downloads store the chosen rendition's segments with a local playlist (`localPath`), so offline playback uses the same engine (and EQ) as streaming.

## Background audio
iOS: `AVAudioSession` category `.playback`. Android: `MediaSessionService` as a foreground service.

## SharePlay
Nearby devices join one session, add songs to a shared queue, and play it in sync. (Not Apple's FaceTime SharePlay: this is a local, peer-to-peer feature with its own transport.)

```ts
import { SharePlay, SharePlayEvent } from 'react-native-everything-player'

// Host: the current queue becomes the session queue.
SharePlay.host({ name: 'Living room' })

// Guest
SharePlay.browse({ name: 'Ray' })
SharePlay.addEventListener(SharePlayEvent.Changed, (s) => {
  // s.hosts while browsing; s.queue, s.peers, s.currentId, s.drift once joined
})
SharePlay.join(hostId)

// Host or guest
await SharePlay.addToQueue(track)
await SharePlay.leave()
```

| | iOS | Android | Electron |
| --- | --- | --- | --- |
| Transport | MultipeerConnectivity | Google Nearby Connections | Wi-Fi: UDP broadcast discovery (port 47820) + TCP |
| Works without a router | Yes (peer-to-peer Wi-Fi / Bluetooth) | Yes (Bluetooth / Wi-Fi Direct) | No, same network |

Sessions are per platform: iPhones join iPhones, Android joins Android, Electron joins Electron.

How it works:
- **Star topology.** Guests connect only to the host. The host owns the queue and the clock, and relays everything.
- **Media, not links.** The device that adds a track downloads it (through `DownloadManager`) and sends the files. Every device plays its own local copy, so SABR tracks play on devices that can't fetch them, and request headers, cookies and PoTokens never leave the adding device. A guest's track appears in the queue once it's prepared; the host shows it as `transferring` until the files arrive. Tracks that can't be bundled (HLS on Android, which lives in ExoPlayer's segment cache) fall back to `stream` mode, where each device streams the URL itself.
- **Sync.** Guests estimate the host's clock from ping round-trips (best of the last 12), and the host broadcasts its track, position and play state on every change and once a second. Guests seek when they're more than 300 ms off and otherwise nudge their playback rate (up to ±5%) to close smaller gaps. `drift` in the snapshot shows the current offset.
- **Control.** The host's normal `TrackPlayer` controls (play, pause, skip, seek, rate) drive the session. Guests follow and can add to the queue. While hosting, add tracks with `SharePlay.addToQueue`, not `TrackPlayer.add`.
- **Cleanup.** Media received during a session, and downloads made only to share a track, are deleted on `leave()`. When the host leaves, guests stop and reset their queue.
- `autoAccept: false` emits `SharePlayEvent.JoinRequest`; answer with `SharePlay.respond(peerId, accept)`. `SharePlay.kick(peerId)` removes a guest.
- Audio only. DJ crossfade on the host is mirrored as a track change, so guests cut over instead of blending.

Setup:
- **iOS** `Info.plist`: `NSLocalNetworkUsageDescription`, and `NSBonjourServices` = `_ep-shareplay._tcp`, `_ep-shareplay._udp`.
- **Android**: the library declares the Nearby permissions. Request them at runtime before hosting or browsing: `BLUETOOTH_SCAN`, `BLUETOOTH_ADVERTISE`, `BLUETOOTH_CONNECT` and `NEARBY_WIFI_DEVICES` (Android 13+), or `ACCESS_FINE_LOCATION` (Android 12 and lower). Requires Google Play Services.
- **Electron**: needs `setupEverythingPlayer()` in main (and `exposeEverythingPlayer()` in preload with `contextIsolation`). The OS firewall may ask to allow incoming connections the first time a device hosts.

---

# Platforms

## iOS
Swift engine based on the SwiftAudioEx fork used in RNTPvE (queue, crossfade, equalizer, now-playing, remote commands). SABR is provided by `swift-googlevideo`.

## Android
Write out the Android track player (ExoPlayer, `MediaSessionService`) completely, but **stub out a `kotlin-googlevideo`** module until it is ready:
- Define the same interface the iOS SABR layer exposes (start stream, selected formats, byte/segment output, callbacks).
- The stub rejects SABR tracks with `PlaybackError` (code `sabr-unsupported`); direct and HLS playback work normally.
- Open question: when implemented, expose SABR to ExoPlayer via a custom `DataSource` or a loopback HTTP server with Range support (as in `lib-origin/tools/youtube_audio_stream.ts`, but without its keep-everything-in-memory buffer; see [Never buffer whole streams](#never-buffer-whole-streams)).

---

## Electron
The package resolves to an Electron/DOM build under the `electron` and `browser` export conditions (Vite and webpack renderer builds pick it automatically), so the import and every type stay the same:

```ts
import TrackPlayer, { DownloadManager, VideoSurface } from 'react-native-everything-player'
// or explicitly: 'react-native-everything-player/electron'
```

Main process (call before `app` is ready so the file scheme is registered as privileged):

```ts
import { setupEverythingPlayer } from 'react-native-everything-player/electron/main'

setupEverythingPlayer({ downloadsDir?, session?, webRequest? })
```

Preload, only needed when `contextIsolation` is on (renderers with `nodeIntegration` reach the main process directly):

```ts
import { exposeEverythingPlayer } from 'react-native-everything-player/electron/preload'

exposeEverythingPlayer()
```

The main helper provides:
- File storage for downloads under `userData/EverythingPlayer/downloads`, sandboxed to that directory.
- The `everything-player-file://` scheme with Range support, so downloaded media plays with `webSecurity` on and still runs through the equalizer.
- Per-URL request headers (`headers`, `userAgent`, SABR `cookie`) and CORS response headers through `session.webRequest`. Renderer `fetch` cannot set `User-Agent`, `Cookie`, `Origin` or `Referer` itself. If the app already uses `onBeforeSendHeaders` / `onHeadersReceived` / `onBeforeRedirect`, pass `webRequest: false` and call the exported `applyRequestHeaders`, `applyResponseHeaders` and `applyRedirect` from your own listeners.

Without the main helper, playback still works for sources that need neither custom headers nor CORS. Downloads then use Node `fs` directly if `nodeIntegration` is on, and are unavailable otherwise.

| Source | Electron engine |
| --- | --- |
| SABR | Vendored [`googlevideo`](https://github.com/LuanRT/googlevideo) (`src/electron/vendor/googlevideo`, commit in `COMMIT`) streaming into MediaSource. Opus/WebM audio is preferred; video picks avc1, then vp9, then av1 per height, limited to what `MediaSource.isTypeSupported` accepts. Same session model as iOS: in-session seeks, the `sabrPoolAhead` warm pool, one retry on a fresh session, and quality switches that keep buffered audio. |
| HLS | shaka-player (AES-128, ABR inside the quality range, pinned variants, live). |
| Raw | The media element directly. |
| Downloads | Raw files resume with Range requests. HLS downloads are decrypted segments plus a local playlist, played offline through shaka. SABR downloads are separate audio and video files plus a segment index, so offline seeks read only the needed bytes. |

The patches on top of upstream `googlevideo` mirror the iOS port: `SabrStream.seek()` (in-session seek that swaps output streams and re-sends init segments), `warm()`/parking for the warm pool, parking at end of stream instead of closing the session, backoff measured from when the policy arrived, and a `segment` event used to build download indexes. Adapter-only modules (`SabrStreamingAdapter`, `SabrUmpProcessor`, cache and request managers) are removed.

Every source goes through one Web Audio graph: a per-track gain for volume and crossfade, then the 10-band peaking EQ. `VideoSurface` renders a `div`. The most recently mounted surface hosts the playing `<video>`; other surfaces mirror its frames onto a canvas, and unmounting a surface never interrupts playback. Remote commands and now-playing info use the Media Session API (media keys, macOS Now Playing, Windows SMTC, MPRIS), limited to the `capabilities` that map onto it (play/pause, stop, next/previous, seek, jump). `RemoteDuck`, like, dislike and bookmark are never emitted. `cacheConfig.preloadNext` prefetches upcoming raw tracks. The other `cacheConfig` fields are left to Chromium's HTTP cache.

---

# Migrating from RNTP
API names follow RNTP (`setupPlayer`, `updateOptions`, `addEventListener`). Differences: `streamingInfo` replaces `url` (a bare string still works), plus trimming, crossfade and SABR.
