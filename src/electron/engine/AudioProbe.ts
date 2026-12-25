import type { BeatAnalyzer } from './BeatAnalyzer'
import type { Host } from './host'

const PROBE_RATE = 22050

export type ProbeSource =
  | { kind: 'file'; path: string }
  | { kind: 'url'; url: string; headers: Record<string, string> }

export class AudioProbe {
  private cancelled = false

  static start(
    host: Host,
    source: ProbeSource,
    from: number,
    to: number,
    into: BeatAnalyzer,
    done: (ok: boolean) => void
  ): AudioProbe {
    const probe = new AudioProbe()
    probe
      .run(host, source, from, to, into)
      .then(
        (ok) => done(ok && !probe.cancelled),
        () => done(false)
      )
    return probe
  }

  cancel(): void {
    this.cancelled = true
  }

  private async load(host: Host, source: ProbeSource): Promise<ArrayBuffer | undefined> {
    if (source.kind === 'file') {
      if (!host.files) return undefined
      const bytes = await host.files.read(source.path)
      return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength) as ArrayBuffer
    }
    await host.prepare(source.url, source.headers)
    const response = await fetch(host.mediaUrl(source.url), host.managesHeaders ? undefined : { headers: source.headers })
    return response.ok ? response.arrayBuffer() : undefined
  }

  private async run(host: Host, source: ProbeSource, from: number, to: number, into: BeatAnalyzer): Promise<boolean> {
    const data = await this.load(host, source)
    if (!data || this.cancelled) return false
    const buffer = await new OfflineAudioContext(1, 1, PROBE_RATE).decodeAudioData(data)
    if (this.cancelled) return false
    const rate = buffer.sampleRate
    const start = Math.max(0, Math.floor(from * rate))
    const end = Math.min(buffer.length, Math.ceil(to * rate))
    if (end <= start) return false
    const channels: Float32Array[] = []
    for (let c = 0; c < buffer.numberOfChannels; c++) channels.push(buffer.getChannelData(c).subarray(start, end))
    into.push(channels, end - start, rate, start / rate, 0.02, 1)
    return true
  }
}
