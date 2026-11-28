import { useEffect, useMemo, useState, type CSSProperties } from 'react'
import { ArrowDown, ArrowUp, GripVertical, Settings2, SlidersHorizontal } from 'lucide-react'
import type { Feature, PanelSpec } from '../api/types'
import { Alert, Button, Card, Checkbox, Select, SelectContent, SelectItem, SelectTrigger, SelectValue, Status } from '../components/ui/primitives'
import { loadLayout, saveLayout } from '../state/layout'
import { normalizeUiSchema, rangeSeries } from '../panels/model'
import { resolvePanel } from '../panels/registry'
import { PanelBoundary } from '../panels/PanelBoundary'
import { useView } from '../state/view'
import { stream } from './queries'
import { useFeatureAction } from './featureActions'
import { featureStatus } from './FeatureSidebar'
import { OperationProgress } from './operation'
import { useSamplingTick } from './OverviewPage'
export function FeaturePage({ feature, settings }: { feature: Feature; settings: () => void }) {
  const action = useFeatureAction(feature)
  const schema = useMemo(() => normalizeUiSchema(feature.ui_schema), [feature.ui_schema])
  const { range, theme } = useView()
  const [editing, setEditing] = useState(false)
  const [panels, setPanels] = useState<PanelSpec[]>(() => loadLayout(feature.id, schema?.panels ?? [], feature.instances[0]?.id))
  const [dragging, setDragging] = useState<string>()
  const [announcement, setAnnouncement] = useState('')
  useSamplingTick()
  useEffect(() => { setPanels(loadLayout(feature.id, schema?.panels ?? [], feature.instances[0]?.id)) }, [feature.id, schema, feature.instances[0]?.id])
  const update = (next: PanelSpec[]) => { setPanels(next); saveLayout(feature.id, next) }
  const move = (index: number, destination: number) => {
    if (destination < 0 || destination >= panels.length || index < 0) return
    const next = [...panels]; const [item] = next.splice(index, 1); next.splice(destination, 0, item); update(next)
    setAnnouncement(`${item.title} 已移至第 ${destination + 1} 位`)
  }
  const runningIds = useMemo(() => feature.instances.filter((i) => i.state === 'running').flatMap((i) => i.stream_id ?? []), [feature.instances])
  const allIds = useMemo(() => feature.instances.flatMap((i) => i.stream_id ?? []), [feature.instances])
  const frozen = !runningIds.length
  const retired = stream.retired.get(feature.id)
  const ids = retired && frozen ? retired.instanceIds : allIds
  const points = retired && frozen ? retired.points : stream.points
  const demand = JSON.stringify({ ids: runningIds, metrics: panels.filter((p) => !p.hidden).map((p) => p.query.metric) })
  useEffect(() => {
    const request = JSON.parse(demand) as { ids: number[]; metrics: string[] }
    if (request.ids.length) stream.subscriptions.set(`feature:${feature.id}`, { instanceIds: request.ids, metrics: request.metrics.includes('*') ? [] : request.metrics, cadence: 1000, maxPoints: 2000, historySeconds: Math.max(600, range) })
    else stream.subscriptions.release(`feature:${feature.id}`)
    return () => stream.subscriptions.release(`feature:${feature.id}`)
  }, [demand, feature.id, range])
  useEffect(() => () => { stream.releaseFrozen(feature.id) }, [feature.id])
  const [label, tone] = featureStatus[feature.state]
  const hasRun = allIds.length || !!retired
  return <>
    <div className="dashboard-head"><div><p className="eyebrow">{feature.group ?? 'MONITORING'}</p><div className="headline"><h1>{schema?.title ?? feature.title ?? feature.id}</h1><Status tone={tone}>{label}</Status></div><p className="muted intro">{feature.description ?? feature.id}</p></div>
      <div className="actions"><Button variant="outline" onClick={() => setEditing(!editing)} disabled={!schema || !hasRun}><SlidersHorizontal />{editing ? '完成布局' : '编辑布局'}</Button><Button variant="outline" onClick={settings}><Settings2 />功能设置</Button></div></div>
    <OperationProgress busy={action.busy} progress={action.progress} />
    {action.error && <Alert className="alert-error">{action.error.message}</Alert>}
    {!hasRun && <Card className="empty-page"><h2>{feature.state === 'failed' ? '功能启动失败' : '尚未启用此功能'}</h2><p className="muted intro">{feature.availability.message ?? '启用后开始采集，面板将在首个样本到达后更新。'}</p>
      <Button disabled={!feature.availability.can_enable || action.busy} onClick={() => { void action.run('enable').catch(() => {}) }}>{action.busy ? '正在启用…' : '启用功能'}</Button></Card>}
    {!!hasRun && <>
      {frozen && <Alert role="status"><span>{retired ? `已停用 · 冻结快照 ${new Date(retired.frozenAt).toLocaleTimeString()}（仅本会话，离开分区释放）` : '采集已暂停，正在显示当前数据'}</span><Button variant="outline" disabled={action.busy || !feature.availability.can_enable} onClick={() => { void action.run('enable').catch(() => {}) }}>重新启用</Button></Alert>}
      {points.snapshot(ids).gaps.length > 0 && <Alert role="status">数据缺口 · 恢复采样后会按各序列安全水位回补。</Alert>}
      {!schema && <Card className="raw-schema"><h2>无法读取面板定义</h2><pre>{JSON.stringify(feature.ui_schema, null, 2)}</pre></Card>}
      {schema && !panels.length && <Card className="empty-page">此功能尚未声明面板</Card>}
      {schema && panels.length > 0 && panels.every((p) => p.hidden) && !editing && <Alert>面板均已隐藏，可进入「编辑布局」恢复。</Alert>}
      <p className="sr-only" role="status" aria-live="polite">{announcement}</p>
      <div className="panels">{panels.map((panel, index) => {
        if (panel.hidden && !editing) return null
        const Panel = resolvePanel(panel.type)
        const hasPoints = rangeSeries(panel, points.snapshot(ids).series, range, frozen, ids, points.now()).length > 0
        return <Card key={panel.id} className={`panel panel-${panel.type} height-${panel.height ?? 'medium'} ${panel.hidden ? 'panel-hidden' : ''}`} style={{ '--span': panel.span } as CSSProperties}
          onDragOver={(e) => { if (editing) e.preventDefault() }} onDrop={(e) => { e.preventDefault(); if (dragging) move(panels.findIndex((p) => p.id === dragging), index); setDragging(undefined) }}>
          <div className="panel-head"><h2>{panel.title}</h2><span className="panel-unit">{panel.unit === 'percent' ? '%' : panel.unit === 'per_second' ? '/s' : panel.unit}</span></div>
          {editing && <div className="panel-layout-controls" role="group" aria-label={`${panel.title} 布局`}>
            <Button draggable variant="ghost" size="icon" aria-label={`拖动 ${panel.title}`} onDragStart={() => setDragging(panel.id)} onDragEnd={() => setDragging(undefined)}><GripVertical /></Button>
            <Button size="icon" variant="outline" disabled={index === 0} aria-label={`${panel.title} 前移`} onClick={() => move(index, index - 1)}><ArrowUp /></Button>
            <Button size="icon" variant="outline" disabled={index === panels.length - 1} aria-label={`${panel.title} 后移`} onClick={() => move(index, index + 1)}><ArrowDown /></Button>
            <Select value={String(panel.span)} onValueChange={(value) => update(panels.map((p) => p.id === panel.id ? { ...p, span: Number(value) } : p))}><SelectTrigger aria-label={`${panel.title} 面板宽度`}><SelectValue /></SelectTrigger><SelectContent>{Array.from({ length: 12 }, (_, i) => <SelectItem key={i} value={String(i + 1)}>{i + 1}/12</SelectItem>)}</SelectContent></Select>
            <Select value={panel.height ?? 'medium'} onValueChange={(value) => update(panels.map((p) => p.id === panel.id ? { ...p, height: value as PanelSpec['height'] } : p))}><SelectTrigger aria-label={`${panel.title} 面板高度`}><SelectValue /></SelectTrigger><SelectContent><SelectItem value="small">紧凑</SelectItem><SelectItem value="medium">标准</SelectItem><SelectItem value="large">加高</SelectItem></SelectContent></Select>
            <label className="hide-panel"><Checkbox checked={!panel.hidden} onCheckedChange={(checked) => update(panels.map((p) => p.id === panel.id ? { ...p, hidden: !checked } : p))} aria-label={`显示 ${panel.title}`} />显示</label>
          </div>}
          {!panel.hidden && <PanelBoundary key={panel.type}><Panel {...{ panel, timeRange: range, streamIds: ids, instanceId: feature.id, points, theme, frozen }} /></PanelBoundary>}
          {!hasPoints && !panel.hidden && <p className="chart-empty" role="status">{frozen ? '冻结快照没有样本' : '等待采样'}</p>}
        </Card>
      })}</div>
    </>}
  </>
}
