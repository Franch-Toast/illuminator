import type { Chunk, SeriesEntry } from './protocol'

export interface Point { time: number; value: number | number[] | null }
export interface Series { entry: SeriesEntry; points: Point[] }
export interface Gap { from?: number; to?: number }

export class StreamPoints {
  private series = new Map<number, Series>()
  private listeners = new Set<() => void>()
  private gaps: Gap[] = []
  private lastTime?: number
  private offset = 0

  clock(serverTime: bigint) {
    const seconds = Number(serverTime / 1000n) / 1e6
    this.offset = seconds < 1_000_000_000 ? Date.now() / 1000 - seconds : 0
  }

  listen(listener: () => void) {
    this.listeners.add(listener)
    return () => { this.listeners.delete(listener) }
  }

  gap() {
    if (this.gaps.at(-1)?.to === undefined && this.gaps.length) return
    this.gaps = [...this.gaps.slice(-19), { from: this.lastTime }]
    this.notify()
  }

  clear() {
    this.series.clear()
    this.gaps = []
    this.lastTime = undefined
    this.notify()
  }

  bind(entry: SeriesEntry) {
    const existing = this.series.get(entry.id)
    if (!existing) return
    if (existing.entry.metric !== entry.metric || existing.entry.type !== entry.type ||
      JSON.stringify(existing.entry.labels) !== JSON.stringify(entry.labels)) {
      this.remove(entry.id)
    } else {
      existing.entry = entry
    }
  }

  remove(id: number) {
    if (this.series.delete(id)) this.notify()
  }

  snapshot() { return { series: [...this.series.values()], gaps: this.gaps } }

  append(chunks: Chunk[], dictionary: ReadonlyMap<number, SeriesEntry>) {
    let firstNewTime = Infinity
    for (const chunk of chunks) {
      const entry = dictionary.get(chunk.id)
      if (!entry) continue
      const points = this.series.get(chunk.id)?.points ?? []
      for (let index = 0; index < chunk.timestamps.length; index++) {
        const time = chunk.timestamps[index] + this.offset
        if (time <= (points.at(-1)?.time ?? -Infinity)) continue
        firstNewTime = Math.min(firstNewTime, time)
        this.lastTime = Math.max(this.lastTime ?? time, time)
        const buckets = chunk.bucketCount
        const value = buckets
          ? Array.from(chunk.values.subarray(index * buckets, (index + 1) * buckets))
          : Number.isFinite(chunk.values[index]) ? chunk.values[index] : null
        points.push({ time, value })
      }
      if (points.length > 2000) points.splice(0, points.length - 2000)
      this.series.set(chunk.id, { entry, points })
    }
    const latestGap = this.gaps.at(-1)
    if (latestGap && latestGap.to === undefined && firstNewTime < Infinity) {
      latestGap.to = firstNewTime
    }
    this.notify()
  }

  private notify() { this.listeners.forEach((listener) => listener()) }
}
