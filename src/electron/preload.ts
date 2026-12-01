import { contextBridge, ipcRenderer } from 'electron'
import {
  BRIDGE_GLOBAL,
  HOST_CHANNEL,
  SHAREPLAY_CHANNEL,
  SHAREPLAY_EVENT_CHANNEL,
  type HostBridge,
  type SharePlayWireEvent,
} from './shared'

export function exposeEverythingPlayer(): void {
  const bridge: HostBridge = {
    invoke: (request) => ipcRenderer.invoke(HOST_CHANNEL, request),
    sharePlay: (request) => ipcRenderer.invoke(SHAREPLAY_CHANNEL, request),
    onSharePlayEvent: (listener) => {
      const handler = (_event: unknown, payload: SharePlayWireEvent) => listener(payload)
      ipcRenderer.on(SHAREPLAY_EVENT_CHANNEL, handler)
      return () => ipcRenderer.removeListener(SHAREPLAY_EVENT_CHANNEL, handler)
    },
  }
  if (process.contextIsolated) contextBridge.exposeInMainWorld(BRIDGE_GLOBAL, bridge)
  else (globalThis as Record<string, unknown>)[BRIDGE_GLOBAL] = bridge
}
