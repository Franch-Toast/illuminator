import type { Chunk, SeriesEntry } from './protocol'

export interface Point { time: number; value: number | number[] | null }
export interface Gap { from?: number; to?: number }
export interface Series { entry: SeriesEntry; points: Point[]; gaps?: Gap[] }
const labelsKey = (labels: Record<string, string>) => JSON.stringify(Object.entries(labels).sort(([a], [b]) => a.localeCompare(b)))
export const ownerKey = (entry: SeriesEntry) => JSON.stringify([entry.instanceId, entry.metric, entry.type, labelsKey(entry.labels)])

export class StreamPoints {
  private series = new Map<number, Series>()
  private listeners = new Set<() => void>()
  private watermarks = new Map<number, bigint>()
  private pendingGap = false
  private clockNs = 0n
  private clockAt = 0
  private readonlyMode = false

  clock(serverTime: bigint) { if (this.readonlyMode) return; this.clockNs = serverTime; this.clockAt = performance.now() }
  now() { return this.clockNs ? Number(this.clockNs / 1000n) / 1e6 + (performance.now() - this.clockAt) / 1000 : Date.now() / 1000 }
  listen(listener: () => void) { this.listeners.add(listener); return () => { this.listeners.delete(listener) } }
  gap() {
    if (this.readonlyMode) return
    this.pendingGap = true
    for (const series of this.series.values()) {
      series.gaps ??= []
      if (series.gaps.length && series.gaps.at(-1)?.to === undefined) continue
      series.gaps = [...series.gaps.slice(-19), { from: series.points.at(-1)?.time }]
    }
    this.notify()
  }
  // Explicit reset only; never used for a local subscription change.
  clear() { if (this.readonlyMode) return; this.series.clear(); this.watermarks.clear(); this.pendingGap = false; this.notify() }
  resetWatermarks() { if (this.readonlyMode) return; this.watermarks.clear() }
  bind(entry: SeriesEntry) {
    if (this.readonlyMode) return
    const existing = this.series.get(entry.id)
    if (existing && ownerKey(existing.entry) !== ownerKey(entry)) this.remove(entry.id)
    else if (existing) existing.entry = entry
  }
  remove(id: number, expected?: SeriesEntry) {
    if (this.readonlyMode) return
    const existing = this.series.get(id)
    if (expected && existing && ownerKey(existing.entry) !== ownerKey(expected)) return
    this.watermarks.delete(id)
    if (this.series.delete(id)) this.notify()
  }
  snapshot(instanceIds?: number[]) {
    const series = [...this.series.values()].filter((line) => !instanceIds || instanceIds.includes(line.entry.instanceId ?? 0))
    const gaps = series.flatMap((line) => line.gaps ?? [])
    if (!gaps.length && this.pendingGap) gaps.push({})
    return { series, gaps }
  }
  watermark(instanceIds: number[], metrics: string[], dictionary: ReadonlyMap<number, SeriesEntry>) {
    const selected = [...dictionary.values()].filter((entry) => instanceIds.includes(entry.instanceId ?? 0) && (!metrics.length || metrics.includes(entry.metric)))
    if (!selected.length) return 0n
    return selected.reduce((min, entry) => {
      const value = this.watermarks.get(entry.id) ?? 0n
      return value < min ? value : min
    }, this.watermarks.get(selected[0].id) ?? 0n)
  }
  freeze(instanceIds: number[]) {
    const result = new StreamPoints()
    const snapshot = this.snapshot(instanceIds)
    for (const line of snapshot.series.slice(0, 128)) {
      const clone = structuredClone({ ...line, points: line.points.slice(-2000) })
      for (const point of clone.points) { if (Array.isArray(point.value)) Object.freeze(point.value); Object.freeze(point) }
      Object.freeze(clone.points); Object.freeze(clone.entry.labels); Object.freeze(clone.entry)
      if (clone.gaps) { clone.gaps.forEach(Object.freeze); Object.freeze(clone.gaps) }
      Object.freeze(clone)
      result.series.set(clone.entry.id, clone)
    }
    result.clockNs = this.clockNs; result.clockAt = this.clockAt; result.readonlyMode = true
    return result
  }
  append(chunks: Chunk[], dictionary: ReadonlyMap<number, SeriesEntry>) {
    if (this.readonlyMode) return
    for (const chunk of chunks) {
      const entry = dictionary.get(chunk.id)
      if (!entry || entry.deleted) continue
      this.bind(entry)
      const line = this.series.get(chunk.id) ?? { entry, points: [], gaps: this.pendingGap ? [{}] : [] }
      const watermark = this.watermarks.get(chunk.id) ?? 0n
      let firstNewTime: number | undefined
      for (let index = 0; index < chunk.timestamps.length; index++) {
        const time = chunk.timestamps[index]
        if (time <= (line.points.at(-1)?.time ?? -Infinity) || time < Number(watermark / 1000n) / 1e6) continue
        firstNewTime ??= time
        const buckets = chunk.bucketCount
        const value = buckets ? Array.from(chunk.values.subarray(index * buckets, (index + 1) * buckets)) : Number.isFinite(chunk.values[index]) ? chunk.values[index] : null
        line.points.push({ time, value })
      }
      if (line.points.length > 2000) line.points.splice(0, line.points.length - 2000)
      const gap = line.gaps?.at(-1)
      if (gap && gap.to === undefined && firstNewTime !== undefined) gap.to = firstNewTime
      this.series.set(chunk.id, line)
      if (chunk.lastNs > watermark) this.watermarks.set(chunk.id, chunk.lastNs)
    }
    while (this.series.size > 512) this.remove(this.series.keys().next().value!)
    this.pendingGap = false
    this.notify()
  }
  private notify() { this.listeners.forEach((listener) => listener()) }
}
