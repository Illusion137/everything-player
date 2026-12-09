import { Image } from 'react-native'
import { NitroModules } from 'react-native-nitro-modules'
import type { EverythingPlayer } from '../specs/EverythingPlayer.nitro'
import type { DownloadManager } from '../specs/DownloadManager.nitro'
import type { SharePlay } from '../specs/SharePlay.nitro'
import type { LyricsSync } from '../specs/LyricsSync.nitro'
import type { Platform } from './native'

export const nitroPlatform: Platform = {
  createPlayer: () =>
    NitroModules.createHybridObject<EverythingPlayer>('EverythingPlayer'),
  createDownloads: () =>
    NitroModules.createHybridObject<DownloadManager>('DownloadManager'),
  createSharePlay: () =>
    NitroModules.createHybridObject<SharePlay>('SharePlay'),
  createLyrics: () => NitroModules.createHybridObject<LyricsSync>('LyricsSync'),
  resolveArtwork: (artwork) => Image.resolveAssetSource(artwork)?.uri,
}
