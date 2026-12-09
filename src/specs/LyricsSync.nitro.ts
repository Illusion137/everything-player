import type { HybridObject } from 'react-native-nitro-modules'

export type NativeLyricsSyncType = 'none' | 'line' | 'word' | 'syllable'

export interface NativeLyricsSegment {
  text: string
  startMs: number
  endMs?: number
}

export interface NativeLyricsLine {
  text: string
  startMs?: number
  endMs?: number
  segments?: NativeLyricsSegment[]
}

export interface NativeParsedLyrics {
  syncType: NativeLyricsSyncType
  lines: NativeLyricsLine[]
}

export interface NativeHeardWord {
  text: string
  startMs: number
  endMs: number
  probability: number
}

export interface NativeVocalSegment {
  startMs: number
  endMs: number
}

export interface NativeVocalRepeat {
  startMs: number
  endMs: number
  lagMs: number
}

export interface NativeTrackVocals {
  hopMs: number
  windowMs: number
  durationMs: number
  voice: number[]
  segments: NativeVocalSegment[]
  rhythmBeatsMs?: number[]
  words?: NativeHeardWord[]
  speechHopMs?: number
  speechVoice?: number[]
  beatGridBeatsMs?: number[]
}

export interface NativeTrackAlignment {
  durationMs: number
  frameMs: number
  alphabet: string
  letterScale: number
  letters: string
  loudness: string
  words: NativeHeardWord[]
  downbeatsMs: number[]
  repeats: NativeVocalRepeat[]
}

export interface NativeHeardSync {
  lyrics: NativeParsedLyrics
  picked: string
}

/** Unsynced → synced lyrics alignment, run on Nitro's thread pool */
export interface LyricsSync
  extends HybridObject<{ ios: 'c++'; android: 'c++' }> {
  letterLineSync(
    plain: string,
    alignment: NativeTrackAlignment
  ): Promise<NativeParsedLyrics | undefined>
  letterWordSync(
    plain: string,
    alignment: NativeTrackAlignment
  ): Promise<NativeParsedLyrics | undefined>
  letterWordSyncLines(
    lyrics: NativeParsedLyrics,
    alignment: NativeTrackAlignment
  ): Promise<NativeParsedLyrics | undefined>
  canHear(plain: string, vocals: NativeTrackVocals): boolean
  heardLineSync(
    plain: string,
    vocals: NativeTrackVocals
  ): Promise<NativeHeardSync | undefined>
  vocalLineSync(
    plain: string,
    vocals: NativeTrackVocals
  ): Promise<NativeParsedLyrics | undefined>
  vocalWordSync(
    lyrics: NativeParsedLyrics,
    vocals: NativeTrackVocals
  ): Promise<NativeParsedLyrics | undefined>
  syllableWordSync(
    lyrics: NativeParsedLyrics
  ): Promise<NativeParsedLyrics | undefined>
}
