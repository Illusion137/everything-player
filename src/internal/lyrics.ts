import type {
  NativeHeardWord,
  NativeLyricsSyncType,
  NativeParsedLyrics,
  NativeTrackAlignment,
  NativeTrackVocals,
} from '../specs/LyricsSync.nitro'
import type {
  HeardWord,
  LinedLyrics,
  LyricsLine,
  LyricsSyncType,
  ParsedLyrics,
  TrackAlignment,
  TrackVocals,
} from '../types/Lyrics'

const toSyncType: Record<LyricsSyncType, NativeLyricsSyncType> = {
  NONE: 'none',
  LINE: 'line',
  WORD: 'word',
  SYLLABLE: 'syllable',
}

const fromSyncType: Record<NativeLyricsSyncType, LyricsSyncType> = {
  none: 'NONE',
  line: 'LINE',
  word: 'WORD',
  syllable: 'SYLLABLE',
}

const toHeardWord = (w: HeardWord): NativeHeardWord => ({
  text: w.text,
  startMs: w.start_ms,
  endMs: w.end_ms,
  probability: w.probability,
})

const fromHeardWord = (w: NativeHeardWord): HeardWord => ({
  text: w.text,
  start_ms: w.startMs,
  end_ms: w.endMs,
  probability: w.probability,
})

export function toNativeAlignment(a: TrackAlignment): NativeTrackAlignment {
  return {
    durationMs: a.duration_ms,
    frameMs: a.frame_ms,
    alphabet: a.alphabet,
    letterScale: a.letter_scale,
    letters: a.letters,
    loudness: a.loudness,
    words: a.words.words.map(toHeardWord),
    downbeatsMs: a.beat_grid.downbeats_ms,
    repeats: a.repeats.map((r) => ({
      startMs: r.start_ms,
      endMs: r.end_ms,
      lagMs: r.lag_ms,
    })),
  }
}

export function fromNativeAlignment(a: NativeTrackAlignment): TrackAlignment {
  return {
    duration_ms: a.durationMs,
    frame_ms: a.frameMs,
    alphabet: a.alphabet,
    letter_scale: a.letterScale,
    letters: a.letters,
    loudness: a.loudness,
    words: { words: a.words.map(fromHeardWord) },
    beat_grid: { beats_ms: [], downbeats_ms: a.downbeatsMs },
    repeats: a.repeats.map((r) => ({
      start_ms: r.startMs,
      end_ms: r.endMs,
      lag_ms: r.lagMs,
    })),
  }
}

export function toNativeVocals(v: TrackVocals): NativeTrackVocals {
  return {
    hopMs: v.hop_ms,
    windowMs: v.window_ms,
    durationMs: v.duration_ms,
    voice: v.voice,
    segments: v.segments.map((s) => ({ startMs: s.start_ms, endMs: s.end_ms })),
    rhythmBeatsMs: v.rhythm?.beats_ms,
    words: v.words?.words.map(toHeardWord),
    speechHopMs: v.speech?.hop_ms,
    speechVoice: v.speech?.voice,
    beatGridBeatsMs: v.beat_grid?.beats_ms,
  }
}

export function fromNativeVocals(v: NativeTrackVocals): TrackVocals {
  return {
    hop_ms: v.hopMs,
    window_ms: v.windowMs,
    duration_ms: v.durationMs,
    voice: v.voice,
    segments: v.segments.map((s) => ({ start_ms: s.startMs, end_ms: s.endMs })),
    rhythm: v.rhythmBeatsMs ? { beats_ms: v.rhythmBeatsMs } : null,
    words: v.words ? { words: v.words.map(fromHeardWord) } : null,
    speech:
      v.speechHopMs !== undefined && v.speechVoice
        ? { hop_ms: v.speechHopMs, voice: v.speechVoice }
        : null,
    beat_grid: v.beatGridBeatsMs
      ? { beats_ms: v.beatGridBeatsMs, downbeats_ms: [] }
      : null,
  }
}

export function toNativeParsed(
  lyrics: LinedLyrics<LyricsLine>
): NativeParsedLyrics {
  return {
    syncType: toSyncType[lyrics.sync_type],
    lines: lyrics.lines.map((line) => ({
      text: line.text,
      startMs: line.start_ms ?? undefined,
      endMs: line.end_ms ?? undefined,
      segments: line.segments?.map((s) => ({
        text: s.text,
        startMs: s.start_ms,
        endMs: s.end_ms ?? undefined,
      })),
    })),
  }
}

/** Native result back as lyrics, keeping any extra fields (translations, ...) of `original`'s lines */
export function fromNativeParsed<L extends LyricsLine>(
  native: NativeParsedLyrics,
  original?: LinedLyrics<L>
): LinedLyrics<L> {
  const keep =
    original?.lines.length === native.lines.length ? original.lines : undefined
  return {
    ...original,
    sync_type: fromSyncType[native.syncType],
    lines: native.lines.map((line, i) => {
      const { segments: _, ...rest } = (keep?.[i] ?? {}) as L
      const out = {
        ...rest,
        text: line.text,
        start_ms: line.startMs ?? null,
        end_ms: line.endMs ?? null,
      } as L
      if (line.segments) {
        out.segments = line.segments.map((s) => ({
          text: s.text,
          start_ms: s.startMs,
          end_ms: s.endMs ?? null,
        }))
      }
      return out
    }),
  }
}

export function parsedOrUndefined(
  lyrics: ParsedLyrics | null
): NativeParsedLyrics | undefined {
  return lyrics ? toNativeParsed(lyrics) : undefined
}
