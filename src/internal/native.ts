import type { HybridObject } from 'react-native-nitro-modules'
import type { EverythingPlayer } from '../specs/EverythingPlayer.nitro'
import type { DownloadManager } from '../specs/DownloadManager.nitro'
import type { SharePlay } from '../specs/SharePlay.nitro'
import type { LyricsSync } from '../specs/LyricsSync.nitro'
import type { Artwork } from '../types/Track'

type HybridKeys = keyof HybridObject<{ ios: 'swift'; android: 'kotlin' }>

export type PlayerBackend = Omit<EverythingPlayer, HybridKeys>
export type DownloadBackend = Omit<DownloadManager, HybridKeys>
export type SharePlayBackend = Omit<SharePlay, HybridKeys>
export type LyricsBackend = Omit<LyricsSync, HybridKeys>

export interface Platform {
  createPlayer(): PlayerBackend
  createDownloads(): DownloadBackend
  createSharePlay(): SharePlayBackend
  createLyrics(): LyricsBackend
  resolveArtwork(artwork: Exclude<Artwork, string>): string | undefined
}

let platform: Platform | undefined
let player: PlayerBackend | undefined
let downloads: DownloadBackend | undefined
let sharePlay: SharePlayBackend | undefined
let lyrics: LyricsBackend | undefined

export function installPlatform(next: Platform): void {
  platform = next
}

function current(): Platform {
  if (!platform) {
    throw new Error('[react-native-everything-player] no platform installed')
  }
  return platform
}

export function nativePlayer(): PlayerBackend {
  player ??= current().createPlayer()
  return player
}

export function nativeDownloads(): DownloadBackend {
  downloads ??= current().createDownloads()
  return downloads
}

export function nativeSharePlay(): SharePlayBackend {
  sharePlay ??= current().createSharePlay()
  return sharePlay
}

export function nativeLyrics(): LyricsBackend {
  lyrics ??= current().createLyrics()
  return lyrics
}

export function resolveArtworkSource(
  artwork: Exclude<Artwork, string>
): string | undefined {
  return current().resolveArtwork(artwork)
}
