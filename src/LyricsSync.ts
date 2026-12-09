import { nativeLyrics } from './internal/native'
import {
  fromNativeParsed,
  toNativeAlignment,
  toNativeParsed,
  toNativeVocals,
} from './internal/lyrics'
import type {
  LinedLyrics,
  LyricsLine,
  ParsedLyrics,
  TrackAlignment,
  TrackVocals,
} from './types/Lyrics'

/**
 * Plain (unsynced) lyrics → synced lyrics, aligned against a track's analysis off the JS thread. Each method resolves
 * null when the timings can't be trusted, so the lyrics stay unsynced.
 */
const LyricsSync = {
  /** Line timings from the letters' (CTC) alignment */
  async letterLineSync(
    plain: string,
    alignment: TrackAlignment
  ): Promise<ParsedLyrics | null> {
    const result = await nativeLyrics().letterLineSync(
      plain,
      toNativeAlignment(alignment)
    )
    return result ? fromNativeParsed(result) : null
  },

  /** Word timings from the letters' alignment */
  async letterWordSync(
    plain: string,
    alignment: TrackAlignment
  ): Promise<ParsedLyrics | null> {
    const result = await nativeLyrics().letterWordSync(
      plain,
      toNativeAlignment(alignment)
    )
    return result ? fromNativeParsed(result) : null
  },

  /** Word timings for line-synced lyrics, each line's letters aligned within its own timestamps */
  async letterWordSyncLines<L extends LyricsLine>(
    lyrics: LinedLyrics<L>,
    alignment: TrackAlignment
  ): Promise<LinedLyrics<L> | null> {
    const result = await nativeLyrics().letterWordSyncLines(
      toNativeParsed(lyrics),
      toNativeAlignment(alignment)
    )
    return result ? fromNativeParsed(result, lyrics) : null
  },

  /** Whether `heardLineSync` can work on these lyrics: Whisper words were analyzed and the lyrics are mostly Latin */
  canHear(plain: string, vocals: TrackVocals): boolean {
    return nativeLyrics().canHear(plain, toNativeVocals(vocals))
  },

  /** Line timings anchored on the words Whisper heard, picking the candidate placement with the least held-out error */
  async heardLineSync(
    plain: string,
    vocals: TrackVocals
  ): Promise<{ lyrics: ParsedLyrics; picked: string } | null> {
    const result = await nativeLyrics().heardLineSync(
      plain,
      toNativeVocals(vocals)
    )
    return result
      ? { lyrics: fromNativeParsed(result.lyrics), picked: result.picked }
      : null
  },

  /** Line timings from voice activity alone */
  async vocalLineSync(
    plain: string,
    vocals: TrackVocals
  ): Promise<ParsedLyrics | null> {
    const result = await nativeLyrics().vocalLineSync(
      plain,
      toNativeVocals(vocals)
    )
    return result ? fromNativeParsed(result) : null
  },

  /** Word timings for line-synced lyrics from voice activity and heard words */
  async vocalWordSync<L extends LyricsLine>(
    lyrics: LinedLyrics<L>,
    vocals: TrackVocals
  ): Promise<LinedLyrics<L> | null> {
    const result = await nativeLyrics().vocalWordSync(
      toNativeParsed(lyrics),
      toNativeVocals(vocals)
    )
    return result ? fromNativeParsed(result, lyrics) : null
  },

  /** Word timings spread over each line by syllables, for line-synced lyrics without analysis */
  async syllableWordSync<L extends LyricsLine>(
    lyrics: LinedLyrics<L>
  ): Promise<LinedLyrics<L> | null> {
    const result = await nativeLyrics().syllableWordSync(toNativeParsed(lyrics))
    return result ? fromNativeParsed(result, lyrics) : null
  },

  /** A section header such as `[Chorus]` */
  isHeader(line: string): boolean {
    return /^\s*\[[^\]]*\]\s*$/.test(line)
  },
}

export default LyricsSync
