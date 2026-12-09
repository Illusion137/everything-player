export type LyricsSyncType = 'NONE' | 'LINE' | 'WORD' | 'SYLLABLE'

/** A word (WORD sync) or syllable (SYLLABLE sync); text keeps trailing whitespace so segments join back into the line */
export interface LyricsSegment {
  text: string
  start_ms: number
  end_ms: number | null
}

export interface LyricsLine {
  text: string
  /** Null for unsynced lyrics */
  start_ms: number | null
  end_ms: number | null
  segments?: LyricsSegment[]
}

export interface ParsedLyrics {
  sync_type: LyricsSyncType
  lines: LyricsLine[]
}

/** Parsed lyrics whose lines may carry more than a LyricsLine, such as a translation */
export type LinedLyrics<L extends LyricsLine = LyricsLine> = Omit<ParsedLyrics, 'lines'> & { lines: L[] }

export interface HeardWord {
  text: string
  start_ms: number
  end_ms: number
  /** Whisper's confidence, 0-1 */
  probability: number
}

export interface VocalSegment {
  start_ms: number
  end_ms: number
}

/** A vocal passage sung again `lag_ms` later */
export interface VocalRepeat {
  start_ms: number
  end_ms: number
  lag_ms: number
}

/** Voice activity of a track's vocals, plus what the heard-word aligner reads (each null when not analyzed) */
export interface TrackVocals {
  hop_ms: number
  window_ms: number
  duration_ms: number
  /** Voice probability (0-1) of the window `[i * hop_ms, i * hop_ms + window_ms)` */
  voice: number[]
  segments: VocalSegment[]
  rhythm: { beats_ms: number[] } | null
  words: { words: HeardWord[] } | null
  speech: { hop_ms: number; voice: number[] } | null
  beat_grid: { beats_ms: number[]; downbeats_ms: number[] } | null
}

/** What plain lyrics are aligned against, from the separated vocals of the track's media file */
export interface TrackAlignment {
  duration_ms: number
  /** Length of one frame of `letters` and `loudness` */
  frame_ms: number
  /** CTC labels, blank first */
  alphabet: string
  letter_scale: number
  /** Base64, frame-major: one byte per `alphabet` entry per frame, `round(-log p * letter_scale)` capped at 255 */
  letters: string
  /** Base64, one byte per frame: `round(127.5 * sqrt(min(4, rms / p90)))` of the vocals stem */
  loudness: string
  words: { words: HeardWord[] }
  beat_grid: { beats_ms: number[]; downbeats_ms: number[] }
  repeats: VocalRepeat[]
}
