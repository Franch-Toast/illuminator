import { useState } from 'react'
import { Activity, LayoutDashboard, Search } from 'lucide-react'
import type { Feature } from '../../api/types'
import { Button, Checkbox, Input, Status, Tooltip, TooltipContent, TooltipTrigger } from '../../components/ui/primitives'
import { useFeatureAction } from './featureActions'
import { OperationProgress } from '../../components/operation'

export const featureStatus = {
  enabled: ['已启用', 'ok'], disabled: ['未启用', 'muted'], enabling: ['启用中', 'info'], disabling: ['停用中', 'warning'], failed: ['失败', 'error'],
} as const
export function FeatureSwitch({ feature }: { feature: Feature }) {
  const action = useFeatureAction(feature)
  const running = feature.instances.some((i) => i.state === 'running' || i.state === 'paused')
  const checked = action.busy ? 'indeterminate' : running
  const disabled = action.busy || (!running && !feature.availability.can_enable)
  return <div className="feature-switch">
    <Tooltip><TooltipTrigger asChild><span className="switch-target">
      <Checkbox aria-label={`${running ? '停用' : '启用'} ${feature.title ?? feature.id}`} aria-busy={action.busy}
        checked={checked} disabled={disabled} onCheckedChange={() => { void action.run(running ? 'disable' : 'enable').catch(() => {}) }} />
    </span></TooltipTrigger><TooltipContent>{action.busy ? '等待操作完成' : feature.availability.message ?? (running ? '停用并保留当前快照' : '启用此功能')}</TooltipContent></Tooltip>
    {action.error && <span className="switch-error field-error" role="alert">{action.error.message}</span>}
    <OperationProgress busy={action.busy} progress={action.progress} />
  </div>
}
export function FeatureSidebar({ features, selected, select, loading, failed, retry }: {
  features: Feature[]; selected: string; select: (id: string) => void; loading: boolean; failed: boolean; retry: () => void
}) {
  const [search, setSearch] = useState('')
  const matched = features.filter((f) => `${f.title} ${f.id} ${f.group ?? ''}`.toLocaleLowerCase().includes(search.trim().toLocaleLowerCase()))
  const groups = [...new Set(matched.map((f) => f.group || '监控功能'))]
  return <aside className="sidebar" aria-label="功能导航">
    <Button variant="ghost" className="overview-link" aria-current={!selected ? 'page' : undefined} onClick={() => select('')}><LayoutDashboard />概览</Button>
    <div className="catalog-head"><h2>监控功能</h2><span className="catalog-count">{features.length}</span></div>
    <div className="sidebar-search"><Search size={15} aria-hidden="true" /><Input type="search" aria-label="搜索功能" placeholder="搜索功能…" value={search} onChange={(e) => setSearch(e.target.value)} /></div>
    {loading && <p className="muted" role="status">正在读取功能目录…</p>}
    {failed && <div role="alert" className="field-error">功能目录读取失败<Button variant="outline" size="sm" onClick={retry}>重试目录</Button></div>}
    {!loading && !failed && !features.length && <p className="muted">尚未发现功能插件</p>}
    {!!features.length && !matched.length && <p className="muted" role="status">没有匹配的功能</p>}
    {groups.map((group) => <section className="catalog-group" key={group}><h3>{group}</h3>{matched.filter((f) => (f.group || '监控功能') === group).map((feature) => {
      const [label, tone] = featureStatus[feature.state]
      return <div key={feature.id} className="feature-row" data-selected={selected === feature.id}>
        <FeatureSwitch feature={feature} />
        <button type="button" className="feature-link" aria-current={selected === feature.id ? 'page' : undefined} onClick={() => select(feature.id)}>
          <Activity size={16} aria-hidden="true" /><span><strong>{feature.title ?? feature.id}</strong><small>{label}</small></span><span className={`feature-state status-${tone}`} aria-hidden="true">●</span>
        </button>
        {!feature.availability.can_enable && <p className="feature-reason muted">{feature.availability.message ?? feature.availability.reason_code}</p>}
        {feature.last_error && <p className="feature-reason field-error">{typeof feature.last_error === 'string' ? feature.last_error : feature.last_error.message}</p>}
      </div>
    })}</section>)}
    <div className="sidebar-footer"><Status tone="info">插件化采集</Status><p className="muted">勾选启停 · 点击名称查看指标</p></div>
  </aside>
}
