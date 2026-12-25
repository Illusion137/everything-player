import { installHost } from '../electron/engine/host'
import { createTauriHost } from './host'

installHost(createTauriHost)

export * from '../electron/index'
export { default } from '../electron/index'
