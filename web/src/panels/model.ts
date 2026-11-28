import type { PanelSpec, SummarySpec, UiSchema } from '../api/types'
import type { Series, Gap } from '../ws/points'

export const maxPoints = 2000
export const maxSeries = 128

export function normalizeUiSchema(raw: unknown): UiSchema | undefined {
  try {
    const value: unknown = typeof raw === 'string' ? JSON.parse(raw) : raw
    if (!value || typeof value !== 'object') return
    const schema = value as UiSchema
    if (!Number.isInteger(schema.version) || !Array.isArray(schema.panels) || schema.panels.length > 64) return
    if (schema.summary !== undefined && !Array.isArray(schema.summary)) return
    const ids = new Set<string>()
    for (const panel of schema.panels) {
      if (!panel || typeof panel.id !== 'string' || !panel.id || ids.has(panel.id) ||
        typeof panel.type !== 'string' || typeof panel.title !== 'string' ||
        !Number.isInteger(panel.span) || panel.span < 1 || panel.span > 12 || typeof panel.query?.metric !== 'string') return
      ids.add(panel.id)
    }
    if (schema.version > 1) console.warn(`ui_schema version ${schema.version} is newer than the frontend protocol`)
    return schema
  } catch { return undefined }
}

export function matches(panel: PanelSpec, series: Series) {
  if (panel.query.metric === '*') {
    if (panel.type !== 'table' && panel.type !== 'list') return false
  } else if (panel.query.metric !== series.entry.metric) return false
  return Object.entries(panel.query.labels ?? {}).every(([key, value]) => series.entry.labels[key] === value) &&
    !Object.entries(panel.query.exclude_labels ?? {}).some(([key, value]) => series.entry.labels[key] === value)
}

export function seriesName(panel: PanelSpec, series: Series) {
  const groups = panel.query.group_by?.length ? panel.query.group_by : Object.keys(series.entry.labels)
  return groups.map((key) => series.entry.labels[key]).filter(Boolean).join(' · ') || series.entry.metric
}

export function rangeSeries(panel: PanelSpec, series: Series[], range: number, frozen = false, instanceIds?: number[], now = Date.now() / 1000) {
  const owned = instanceIds ? series.filter((line) => instanceIds.includes(line.entry.instanceId ?? 0)) : series
  const reference = frozen ? Math.max(...owned.map((line) => line.points.at(-1)?.time ?? 0), 0) : now
  const cutoff = reference - range
  const limit = Math.max(1, Math.min(maxSeries, numericOption(panel, 'max_series') ?? maxSeries))
  return owned.filter((entry) => matches(panel, entry)).slice(0, limit)
    .map(({ entry, points, gaps }) => ({ entry, gaps, points: points.filter((point) => point.time >= cutoff) }))
    .filter((entry) => entry.points.length)
}

export function numericOption(panel: PanelSpec, key: string) {
  const value = panel.options?.[key]
  return typeof value === 'number' && Number.isFinite(value) ? value : undefined
}

export function aligned(series: Series[], gaps: Gap[], stack = false): [number[], ...(number | null)[][]] {
  const breaks = new Set(gaps.flatMap(({ from, to }) => from !== undefined && to !== undefined && to > from ? [(from + to) / 2] : []))
  const timestamps = new Set<number>(breaks)
  for (const line of series) for (const point of line.points) timestamps.add(point.time)
  const times = [...timestamps].sort((a, b) => a - b).slice(-maxPoints)
  const values = series.map((line) => {
    const ownBreaks = line.gaps ? new Set(line.gaps.flatMap(({ from, to }) => from !== undefined && to !== undefined && to > from ? [(from + to) / 2] : [])) : breaks
    const points = new Map(line.points.map(({ time, value }) => [time, typeof value === 'number' ? value : null]))
    return times.map((time) => ownBreaks.has(time) ? null : points.get(time) ?? null)
  })
  if (stack) {
    for (let i = 1; i < values.length; i++) {
      for (let j = 0; j < times.length; j++) {
        const current = values[i][j]
        const previous = values[i - 1][j]
        if (current !== null && previous !== null) values[i][j] = current + previous
      }
    }
  }
  return [times, ...values]
}

export function formatValue(value: number, unit?: string) {
  if (unit === 'bytes') {
    const exp = Math.max(0, Math.min(4, Math.floor(Math.log(Math.abs(value) || 1) / Math.log(1024))))
    return `${(value / 1024 ** exp).toLocaleString(undefined, { maximumFractionDigits: 1 })} ${['B', 'KiB', 'MiB', 'GiB', 'TiB'][exp]}`
  }
  const num = value.toLocaleString(undefined, { maximumFractionDigits: 2 })
  if (unit === 'per_second') return `${num}/s`
  if (unit === 'percent') return `${num}%`
  if (unit === 'seconds') return `${num} s`
  return unit && unit !== 'count' ? `${num} ${unit}` : num
}

export function mergePanels(previous: PanelSpec[], incoming: PanelSpec[]) {
  const byId = new Map(incoming.map((panel) => [panel.id, panel]))
  const existing = previous.flatMap((panel) => {
    const match = byId.get(panel.id)
    byId.delete(panel.id)
    return match ? [match] : []
  })
  return [...existing, ...byId.values()]
}

export function summarySpecs(schema?: UiSchema): SummarySpec[] {
  const raw = schema?.summary ?? schema?.panels.filter((p) => p.type === 'stat').map((p) => ({ ...p.query, title: p.title, unit: p.unit, stat: 'last' as const })) ?? []
  return raw.filter((s) => typeof s?.metric === 'string' && ['last', 'max', 'avg'].includes(s.stat)).slice(0, 4)
}
