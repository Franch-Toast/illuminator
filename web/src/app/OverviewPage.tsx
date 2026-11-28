import { useEffect, useMemo, useState } from 'react'
import { Activity, ArrowUpRight, Clock3, Layers, ShieldCheck } from 'lucide-react'
import type { Feature, Health, PanelSpec, SummarySpec } from '../api/types'
import { useQuery } from '@tanstack/react-query'
import { Button, Card, Status } from '../components/ui/primitives'
import { formatValue, normalizeUiSchema, rangeSeries, summarySpecs } from '../panels/model'
import { resolvePanel } from '../panels/registry'
import { PanelBoundary } from '../panels/PanelBoundary'
import { useView } from '../state/view'
import { eventsQuery, stream } from './queries'
export function useSamplingTick() {
  const [tick, setTick] = useState(0)
  useEffect(() => {
    const update = () => setTick((value) => value + 1)
    const unlisten = stream.points.listen(update)
    const timer = setInterval(update, 5000)
    return () => { unlisten(); clearInterval(timer) }
  }, [])
  return tick
}
export function EventList({ instanceIds }: { instanceIds?: number[] }) {
  const events = useQuery(eventsQuery).data.filter((e) => !instanceIds || e.instanceId === 0 || instanceIds.includes(e.instanceId))
  return events.length ? <ul className="event-list">{events.slice(0, 12).map((e, i) => <li key={`${e.time}-${i}`}><time className="mono muted">{new Date(Number(e.time / 1_000_000n)).toLocaleTimeString()}</time><strong>{e.code}</strong><span>{e.message}</span></li>)}</ul> : <p className="muted">暂无事件</p>
}
export function OverviewPage({ features, health, open }: { features: Feature[]; health?: Health; open: (id: string) => void }) {
  useSamplingTick()
  const enabled = features.filter((f) => f.instances.some((i) => i.state === 'running'))
  const demand = JSON.stringify(enabled.map((f) => ({ ids: f.instances.flatMap((i) => i.stream_id ?? []), metrics: summarySpecs(normalizeUiSchema(f.ui_schema)).map((s) => s.metric) })))
  useEffect(() => {
    const requests = JSON.parse(demand) as { ids: number[]; metrics: string[] }[]
    stream.subscriptions.set('overview', { instanceIds: requests.flatMap((r) => r.ids), metrics: requests.flatMap((r) => r.metrics), cadence: 1000, maxPoints: 2000, historySeconds: 600 })
    return () => stream.subscriptions.release('overview')
  }, [demand])
  const ids = enabled.flatMap((f) => f.instances.flatMap((i) => i.stream_id ?? []))
  const snapshot = stream.points.snapshot(ids)
  const latest = Math.max(0, ...snapshot.series.map((s) => s.points.at(-1)?.time ?? 0))
  const age = latest ? Math.max(0, Math.floor(stream.points.now() - latest)) : undefined
  const dropped = features.reduce((sum, f) => sum + f.instances.reduce((n, i) => n + (i.stats?.dropped_samples ?? 0) + (i.stats?.dropped_data_frames ?? 0), 0), 0)
  return <>
    <div className="dashboard-head"><div><p className="eyebrow">SYSTEM OVERVIEW</p><h1>性能概览</h1><p className="muted intro">掌握系统运行状态，按需开启采集功能。</p></div><Status tone={health?.status === 'ok' ? 'ok' : 'warning'}>{health?.status === 'ok' ? '系统健康' : health ? '需要关注' : '健康状态未知'}</Status></div>
    <div className="health-grid">
      <Card className="health-card"><ShieldCheck /><p className="muted">服务状态</p><strong>{health?.status === 'ok' ? '正常运行' : health?.status === 'degraded' ? '降级运行' : '等待服务'}</strong><small className="muted">{health?.version ?? '—'}</small></Card>
      <Card className="health-card"><Layers /><p className="muted">运行功能</p><strong>{enabled.length}<span> / {features.length}</span></strong><small className="muted">左侧勾选控制采集</small></Card>
      <Card className="health-card"><Clock3 /><p className="muted">数据新鲜度</p><strong>{age === undefined ? '等待采样' : `${age} 秒前`}</strong><small className={age !== undefined && age > 10 ? 'field-error' : 'muted'}>{age !== undefined && age > 10 ? '采样已过期，请检查连接' : '依据服务端时间'}</small></Card>
      <Card className="health-card"><Activity /><p className="muted">丢弃计数</p><strong>{dropped.toLocaleString()}</strong><small className="muted">{dropped ? '存在数据缺口' : '样本与数据帧'}</small></Card>
    </div>
    <div className="section-heading"><h2>功能摘要</h2><span className="muted">实时趋势 · 当前会话</span></div>
    {!enabled.length && <Card className="empty-page"><h2>开始观察系统</h2><p className="muted">在左侧勾选需要的监控功能，采集启动后将显示摘要与趋势。</p></Card>}
    <div className="summary-grid">{enabled.map((feature) => <SummaryCard key={feature.id} feature={feature} open={() => open(feature.id)} />)}</div>
    <Card className="events-card"><div className="section-heading"><h2>最近事件</h2><span className="muted">最多保留 100 条</span></div><EventList /></Card>
  </>
}
function SummaryCard({ feature, open }: { feature: Feature; open: () => void }) {
  const { theme, range } = useView()
  const summaries = useMemo(() => summarySpecs(normalizeUiSchema(feature.ui_schema)), [feature.ui_schema])
  const ids = useMemo(() => feature.instances.flatMap((i) => i.stream_id ?? []), [feature.instances])
  return <Card className="summary-card"><div className="summary-title"><h3>{feature.title ?? feature.id}</h3><Button size="icon" variant="ghost" aria-label={`查看 ${feature.title ?? feature.id}`} onClick={open}><ArrowUpRight /></Button></div>
    {!summaries.length && <p className="muted">暂无摘要定义，可进入功能查看全部面板。</p>}
    {summaries.map((spec, index) => <SummaryMetric key={`${spec.metric}-${index}`} {...{ spec, ids, theme, range, feature }} />)}
  </Card>
}
function SummaryMetric({ spec, ids, theme, range, feature }: { spec: SummarySpec; ids: number[]; theme: 'dark' | 'light'; range: number; feature: Feature }) {
  const panel = useMemo<PanelSpec>(() => ({ id: `summary-${spec.metric}`, type: 'timeseries', title: spec.title ?? spec.metric, span: 12, unit: spec.unit, query: { metric: spec.metric, labels: spec.labels }, options: { mini: true } }), [spec])
  const first = rangeSeries(panel, stream.points.snapshot(ids).series, range, false, ids, stream.points.now())[0]
  const values = first?.points.flatMap((p) => typeof p.value === 'number' ? [p.value] : []) ?? []
  const value = !values.length ? undefined : spec.stat === 'max' ? Math.max(...values) : spec.stat === 'avg' ? values.reduce((a, b) => a + b, 0) / values.length : values.at(-1)
  const Panel = resolvePanel('timeseries')
  return <div className="summary-metric"><div><span className="muted">{spec.title ?? spec.metric}</span><strong>{value === undefined ? '等待采样' : formatValue(value, spec.unit)}</strong></div>
    <div className="sparkline"><PanelBoundary><Panel {...{ panel, theme, streamIds: ids, instanceId: feature.id, points: stream.points, timeRange: range, frozen: false }} /></PanelBoundary></div>
  </div>
}
