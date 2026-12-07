import { lazy, Suspense, useCallback, useEffect, useMemo, useRef, type ComponentType } from 'react'
import type { PanelSpec } from '../api/types'
import type { AggregateData, HeatData } from '../charts/HeatChart'
import type { StreamPoints, Series, Gap } from '../ws/points'
import { aligned, formatValue, maxPoints, numericOption, rangeSeries, seriesName } from './model'

const TimeChart = lazy(() => import('../charts/TimeChart'))
const HeatChart = lazy(() => import('../charts/HeatChart'))

export interface PanelProps {
  panel: PanelSpec
  streamIds?: number[]
  instanceId: string
  timeRange: number
  points: StreamPoints
  theme: 'light' | 'dark'
  frozen: boolean
}

function useRead<T>(props: PanelProps, map: (series: Series[], gaps: Gap[], panel: PanelSpec) => T) {
  const { panel, points, timeRange, frozen } = props
  return useCallback((update: (value: T) => void) => {
    const refresh = () => {
      const snapshot = points.snapshot(props.streamIds)
      update(map(rangeSeries(panel, snapshot.series, timeRange, frozen, props.streamIds, points.now()), snapshot.gaps, panel))
    }
    refresh()
    return frozen ? () => {} : points.listen(refresh)
  }, [panel, points, timeRange, frozen, map, props.streamIds])
}

const chartData = (series: Series[], gaps: Gap[], panel: PanelSpec) => ({
  data: aligned(series, gaps, panel.options?.stack === true), gaps,
  names: series.map((item) => seriesName(panel, item)),
  min: numericOption(panel, 'y_min'), max: numericOption(panel, 'y_max'),
})

function TimeSeriesPanel(props: PanelProps) {
  const read = useRead(props, chartData)
  return <Suspense fallback={<p className="muted" role="status">正在加载图表…</p>}>
    <TimeChart read={read} unit={props.panel.unit} theme={props.theme} mini={props.panel.options?.mini === true} />
  </Suspense>
}

const heatData = (series: Series[], gaps: Gap[], panel: PanelSpec): HeatData => {
  const [times, ...rows] = aligned(series, gaps)
  // Sample columns only for visibility on narrow canvases.
  const stride = Math.max(1, Math.ceil(times.length / 100))
  const names = series.map((item) => seriesName(panel, item))
  const values: HeatData['values'] = []
  const labels: string[] = []
  for (let i = 0; i < times.length; i += stride) {
    const time = times[i]
    labels.push(new Date(time * 1000).toLocaleTimeString(undefined, { hour12: false }))
    rows.forEach((row, rowIndex) => {
      const value = row[i]
      if (value !== null) values.push([labels.length - 1, rowIndex, value])
    })
  }
  const samples = values.map((item) => item[2])
  const min = numericOption(panel, 'y_min') ?? (panel.unit === 'percent' ? 0 : Math.min(0, ...samples))
  const max = numericOption(panel, 'y_max') ?? (panel.unit === 'percent' ? 100 : Math.max(1, ...samples))
  return { names, times: labels, values, min, max }
}

const aggregateData = (series: Series[], _gaps: Gap[], panel: PanelSpec): AggregateData => {
  const entries = series.flatMap((item) => {
    const value = item.points.at(-1)?.value
    if (typeof value === 'number') return [{ name: seriesName(panel, item), value }]
    return Array.isArray(value) ? value.map((count, index) => ({ name: `${seriesName(panel, item)} · ${index + 1}`, value: count })) : []
  })
  return { names: entries.map((item) => item.name), values: entries.map((item) => item.value) }
}

function HeatmapPanel(props: PanelProps) {
  const read = useRead<HeatData | AggregateData>(props, heatData)
  return <Suspense fallback={<p className="muted" role="status">正在加载热力图…</p>}>
    <HeatChart read={read} theme={props.theme} />
  </Suspense>
}

function AggregatePanel(props: PanelProps) {
  const read = useRead<HeatData | AggregateData>(props, aggregateData)
  return <Suspense fallback={<p className="muted" role="status">正在加载聚合图…</p>}>
    <HeatChart read={read} theme={props.theme} type={props.panel.type === 'gauge' ? 'gauge' : props.panel.type === 'pie' ? 'pie' : 'bar'} />
  </Suspense>
}

function textRead(props: PanelProps, render: (series: Series[]) => void) {
  const update = () => render(rangeSeries(props.panel, props.points.snapshot(props.streamIds).series, props.timeRange, props.frozen, props.streamIds, props.points.now()))
  update()
  return props.frozen ? undefined : props.points.listen(update)
}

function StatPanel(props: PanelProps) {
  const valueRef = useRef<HTMLSpanElement>(null)
  const labelRef = useRef<HTMLSpanElement>(null)
  useEffect(() => textRead(props, (series) => {
    const first = series[0]
    const samples = first?.points.flatMap((p) => typeof p.value === 'number' ? [p.value] : []) ?? []
    const value = !samples.length ? undefined : props.panel.options?.stat === 'max' ? Math.max(...samples) : props.panel.options?.stat === 'avg' ? samples.reduce((a, b) => a + b, 0) / samples.length : samples.at(-1)
    if (valueRef.current) valueRef.current.textContent = typeof value === 'number' ? formatValue(value, props.panel.unit ?? first.entry.unit) : '—'
    if (labelRef.current) labelRef.current.textContent = first ? seriesName(props.panel, first) : '等待采样'
  }), [props])
  return <div className="stat"><span className="stat-value" ref={valueRef}>—</span><span className="muted" ref={labelRef}>等待采样</span></div>
}

function TablePanel(props: PanelProps) {
  const body = useRef<HTMLTableSectionElement>(null)
  useEffect(() => textRead(props, (series) => {
    const rows = series.slice(0, maxPoints).map((item) => {
      const row = document.createElement('tr')
      const point = item.points.at(-1)
      const value = point?.value
      const formatted = typeof value === 'number' ? formatValue(value, item.entry.unit) : Array.isArray(value) ? value.join(', ') : '—'
      for (const text of [item.entry.metric, Object.entries(item.entry.labels).map(([k, v]) => `${k}=${v}`).join(', ') || '—', formatted]) {
        const cell = row.insertCell()
        cell.textContent = text
      }
      return row
    })
    if (rows.length === 0) {
      const row = document.createElement('tr')
      const cell = row.insertCell()
      cell.colSpan = 3
      cell.textContent = '暂无指标'
      rows.push(row)
    }
    body.current?.replaceChildren(...rows)
  }), [props])
  return <div className="table-scroll"><table aria-label={props.panel.title}>
    <thead><tr><th scope="col">指标</th><th scope="col">标签</th><th scope="col">最新值</th></tr></thead>
    <tbody ref={body} />
  </table></div>
}

export function JsonPanel({ panel }: PanelProps) {
  const content = useMemo(() => JSON.stringify(panel, null, 2), [panel])
  return <div>
    <p className="muted">此面板类型需要更新前端。</p>
    <pre>{content}</pre>
  </div>
}

function FlamegraphPanel() { return <p className="muted">火焰图面板已注册，等待 profile 数据源。</p> }

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-015-schema-driven-panels.md
export const panelRegistry = new Map<string, ComponentType<PanelProps>>([
  ['timeseries', TimeSeriesPanel], ['heatmap', HeatmapPanel], ['stat', StatPanel], ['gauge', AggregatePanel],
  ['flamegraph', FlamegraphPanel], ['table', TablePanel], ['list', TablePanel], ['bar', AggregatePanel], ['pie', AggregatePanel],
])
export const resolvePanel = (type: string) => panelRegistry.get(type) ?? JsonPanel
