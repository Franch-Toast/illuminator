import { useEffect, useMemo, useState, type CSSProperties } from 'react'
import { useQuery } from '@tanstack/react-query'
import type { Instance, PanelSpec, Plugin } from '../api/types'
import { Button, Card, Status } from '../components/ui/primitives'
import { instanceStatus, useView, streamId } from '../state/view'
import { loadLayout, saveLayout } from '../state/layout'
import { normalizeUiSchema } from '../panels/model'
import { resolvePanel } from '../panels/registry'
import { PanelBoundary } from '../panels/PanelBoundary'
import { pluginQuery, stream } from './queries'

export function Dashboard({ instance, selection, plugin, loading, openDetails }: {
  instance?: Instance; selection: string; plugin?: Plugin; loading: boolean; openDetails: (id: string) => void
}) {
  const [remembered, setRemembered] = useState<Instance>()
  const [rememberedPlugin, setRememberedPlugin] = useState<Plugin>()
  useEffect(() => {
    if (instance) {
      setRemembered(instance)
      setRememberedPlugin(plugin)
      return
    }
    if (remembered?.id !== selection) return
    const timer = setTimeout(() => {
      setRemembered(undefined)
      setRememberedPlugin(undefined)
    }, 500)
    return () => clearTimeout(timer)
  }, [instance, plugin, remembered?.id, selection])

  const current = instance ?? (remembered?.id === selection ? remembered : undefined)
  const source = plugin ?? (current && !instance ? rememberedPlugin : undefined)
  return current ? <InstanceDashboard key={current.id} instance={current} plugin={source}
    removed={!instance} openDetails={() => openDetails(current.id)} />
    : <EmptyDashboard loading={loading} selection={selection} />
}

function EmptyDashboard({ loading, selection }: { loading: boolean; selection: string }) {
  useEffect(() => stream.subscribe(), [])
  return <Card className="empty-page" role={loading ? 'status' : undefined}>
    <h1>{loading ? '正在读取实例…' : selection ? '实例已移除' : '暂无监控实例'}</h1>
    {!loading && <p className="muted">{selection ? '从顶栏选择可用实例。' : '从插件目录加载插件并创建实例。'}</p>}
  </Card>
}

function InstanceDashboard({ instance, plugin, removed, openDetails }: {
  instance: Instance; plugin?: Plugin; removed: boolean; openDetails: () => void
}) {
  const query = useQuery({ ...pluginQuery({ id: instance.plugin_id, version: instance.version }), enabled: !removed })
  const range = useView((state) => state.range)
  const theme = useView((state) => state.theme)
  const raw = query.data?.ui_schema ?? instance.ui_schema
  const schema = useMemo(() => normalizeUiSchema(raw), [raw])
  const [panels, setPanels] = useState<PanelSpec[]>(() => loadLayout(instance.id, schema?.panels ?? []))
  const [gap, setGap] = useState(false)
  const [hasPoints, setHasPoints] = useState(false)
  const [capped, setCapped] = useState(false)
  const streamNumber = streamId(instance)
  const frozen = removed || instance.state !== 'running'
  useEffect(() => {
    if (!schema) return
    const next = loadLayout(instance.id, schema.panels)
    setPanels(next)
    saveLayout(instance.id, next)
  }, [instance.id, schema])
  const updateLayout = (next: PanelSpec[]) => {
    setPanels(next)
    saveLayout(instance.id, next)
  }
  const movePanel = (index: number, offset: number) => {
    const next = [...panels]
    const destination = index + offset
    if (destination < 0 || destination >= next.length) return
    ;[next[index], next[destination]] = [next[destination], next[index]]
    updateLayout(next)
  }
  useEffect(() => {
    if (!schema || streamNumber === undefined) {
      stream.subscribe()
      return
    }
    const all = schema.panels.some((panel) => ['table', 'list'].includes(panel.type) && panel.query.metric === '*')
    const metrics = all ? [] : schema.panels.map((panel) => panel.query.metric).filter((metric) => metric !== '*')
    stream.subscribe({ instanceIds: [streamNumber], metrics, cadence: 1000, maxPoints: 2000, historySeconds: 600 }, frozen)
  }, [frozen, schema, streamNumber])
  useEffect(() => {
    const update = () => {
      const { series, gaps } = stream.points.snapshot()
      const cutoff = Date.now() / 1000 - range
      setHasPoints(series.some((line) => (line.points.at(-1)?.time ?? -Infinity) >= cutoff))
      setGap(gaps.some((gap) => gap.to === undefined || gap.to >= cutoff))
      setCapped(series.some((line) => line.points.length >= 2000 && line.points[0].time >= cutoff))
    }
    update()
    const unlisten = stream.points.listen(update)
    const timer = setInterval(update, 5000)
    return () => { unlisten(); clearInterval(timer) }
  }, [range])
  const [status, tone] = removed ? instanceStatus.removed : instanceStatus[instance.state] ?? [instance.state, 'muted']
  return <>
    <div className="dashboard-head">
      <div>
        <div className="context">{plugin?.display_name ?? query.data?.display_name ?? instance.plugin_id} <span>· {instance.version}</span></div>
        <div className="headline"><h1>{schema?.title || instance.id}</h1><Status tone={tone}>{status}</Status></div>
        <p className="dashboard-meta"><span className="mono">{instance.id}</span><span>rev-{instance.applied_revision}</span>
          {instance.desired_revision !== instance.applied_revision && <span>等待应用 rev-{instance.desired_revision}</span>}</p>
      </div>
      <Button onClick={openDetails} variant="outline" disabled={removed}>实例详情</Button>
    </div>
    {query.isError && <div className="alert alert-error" role="alert">
      <span>面板定义加载失败 · {query.error.message}</span>
      <Button variant="outline" onClick={() => { void query.refetch() }}>重试</Button>
    </div>}
    {query.isPending && !raw && !removed && <p className="muted" role="status">正在加载面板…</p>}
    {streamNumber === undefined && <div className="alert" role="status">实例缺少流订阅 ID，配置与运行统计仍可查看。</div>}
    {gap && <div className="alert gap-alert" role="status">数据缺口 · 连接恢复后会从最后可信时间继续。</div>}
    {capped && <div className="alert" role="status">已达到单图 2,000 点上限，请缩短时间范围。</div>}
    {raw !== undefined && !schema && <Card className="raw-schema"><h2>原始面板定义</h2>
      <p className="muted">无法读取面板布局。</p><pre>{typeof raw === 'string' ? raw : JSON.stringify(raw, null, 2)}</pre>
    </Card>}
    {schema && panels.length === 0 && <Card className="empty-page"><p>插件暂无面板</p></Card>}
    {schema && <div className="panels">
      {panels.map((panel, index) => {
        const Panel = resolvePanel(panel.type)
        return <Card key={panel.id} className={`panel panel-${panel.type === 'stat' ? 'stat' : 'regular'}`}
          style={{ '--span': panel.span } as CSSProperties}>
          <div className="panel-head"><h2>{panel.title}</h2>{panel.unit && <span className="panel-unit">{panel.unit === 'percent' ? '%' : panel.unit}</span>}</div>
          <div className="panel-layout-controls" role="group" aria-label={`${panel.title} 布局`}>
            <Button variant="outline" disabled={index === 0 || removed} onClick={() => movePanel(index, -1)} aria-label={`${panel.title} 前移`}>前移</Button>
            <Button variant="outline" disabled={index === panels.length - 1 || removed} onClick={() => movePanel(index, 1)} aria-label={`${panel.title} 后移`}>后移</Button>
            <label>面板宽度 <select aria-label={`${panel.title} 面板宽度`} value={panel.span} disabled={removed}
              onChange={(event) => updateLayout(panels.map((item) => item.id === panel.id ? { ...item, span: Number(event.target.value) } : item))}>
              {Array.from({ length: 12 }, (_, i) => <option key={i + 1} value={i + 1}>{i + 1}/12</option>)}
            </select></label>
          </div>
          <PanelBoundary key={panel.type}>
            <Panel {...{ panel, timeRange: range, instanceId: instance.id, points: stream.points, theme, frozen }} />
          </PanelBoundary>
          {!hasPoints && !frozen && ['timeseries', 'heatmap', 'bar', 'pie'].includes(panel.type) &&
            <p className="chart-empty">等待采样</p>}
          {frozen && <div className="panel-overlay"><Status tone={tone}>{status}</Status></div>}
        </Card>
      })}
    </div>}
  </>
}
