import type { LyricsBackend } from '../../internal/native'
import {
  fromNativeAlignment,
  fromNativeParsed,
  fromNativeVocals,
  parsedOrUndefined,
} from '../../internal/lyrics'
import { LetterSync } from '../../lyrics/LetterSync'
import { LyricsAlign } from '../../lyrics/LyricsAlign'
import type {
  NativeHeardSync,
  NativeParsedLyrics,
  NativeTrackAlignment,
  NativeTrackVocals,
} from '../../specs/LyricsSync.nitro'

export class ElectronLyrics implements LyricsBackend {
  async letterLineSync(
    plain: string,
    alignment: NativeTrackAlignment
  ): Promise<NativeParsedLyrics | undefined> {
    return parsedOrUndefined(
      LetterSync.line_sync(plain, fromNativeAlignment(alignment))
    )
  }

  async letterWordSync(
    plain: string,
    alignment: NativeTrackAlignment
  ): Promise<NativeParsedLyrics | undefined> {
    return parsedOrUndefined(
      LetterSync.word_sync(plain, fromNativeAlignment(alignment))
    )
  }

  async letterWordSyncLines(
    lyrics: NativeParsedLyrics,
    alignment: NativeTrackAlignment
  ): Promise<NativeParsedLyrics | undefined> {
    return parsedOrUndefined(
      LetterSync.word_sync_lines(
        fromNativeParsed(lyrics),
        fromNativeAlignment(alignment)
      )
    )
  }

  canHear(plain: string, vocals: NativeTrackVocals): boolean {
    return LyricsAlign.can_hear(plain, fromNativeVocals(vocals))
  }

  async heardLineSync(
    plain: string,
    vocals: NativeTrackVocals
  ): Promise<NativeHeardSync | undefined> {
    const heard = LyricsAlign.heard_line_sync(plain, fromNativeVocals(vocals))
    const lyrics = heard && parsedOrUndefined(heard.lyrics)
    return lyrics ? { lyrics, picked: heard.picked } : undefined
  }

  async vocalLineSync(
    plain: string,
    vocals: NativeTrackVocals
  ): Promise<NativeParsedLyrics | undefined> {
    return parsedOrUndefined(
      LyricsAlign.line_sync(plain, fromNativeVocals(vocals))
    )
  }

  async vocalWordSync(
    lyrics: NativeParsedLyrics,
    vocals: NativeTrackVocals
  ): Promise<NativeParsedLyrics | undefined> {
    return parsedOrUndefined(
      LyricsAlign.word_sync(fromNativeParsed(lyrics), fromNativeVocals(vocals))
    )
  }

  async syllableWordSync(
    lyrics: NativeParsedLyrics
  ): Promise<NativeParsedLyrics | undefined> {
    return parsedOrUndefined(
      LyricsAlign.syllable_word_sync(fromNativeParsed(lyrics))
    )
  }
}
