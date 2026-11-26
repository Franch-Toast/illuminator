import { useEffect, useMemo, useState } from 'react'
import { useQuery, useQueries } from '@tanstack/react-query'
import type { Instance, Plugin, PluginState } from '../api/types'
import { ApiError } from '../api/client'
import { Badge, Button, Status } from '../components/ui/primitives'
import { useView, pluginKey, instanceStatus } from '../state/view'
import { api, catalogQuery, healthQuery, instancesQuery, mock, pluginQuery, stream } from './queries'
import { InstanceDrawer, CreateDrawer } from './drawers'
import { Dashboard } from './Dashboard'
import { OperationProgress, useOperation } from './operation'

const states: { state: PluginState; label: string; tone: string }[] = [
  { state: 'loaded', label: '已加载', tone: 'ok' },
  { state: 'available', label: '可用', tone: 'info' },
  { state: 'incompatible', label: '不兼容', tone: 'muted' },
  { state: 'failed', label: '失败', tone: 'error' },
]

type Drawer = { kind: 'instance'; id: string } | { kind: 'create'; plugin: Plugin }

export function Layout() {
  const catalog = useQuery(catalogQuery)
  const inventory = useQuery(instancesQuery)
  const health = useQuery(healthQuery)
  const connection = useView((state) => state.connection)
  const streamError = useView((state) => state.streamError)
  const selection = useView((state) => state.selection)
  const range = useView((state) => state.range)
  const theme = useView((state) => state.theme)
  const cachedCatalog = useView((state) => state.catalog)
  const cachedInstances = useView((state) => state.instances)
  const [drawer, setDrawer] = useState<Drawer>()
  const [expanded, setExpanded] = useState<Set<string>>(new Set())
  const [filter, setFilter] = useState('')

  useEffect(() => {
    stream.start()
    return () => stream.stop()
  }, [])
  useEffect(() => {
    if (catalog.data) useView.setState({ catalog: catalog.data.plugins })
  }, [catalog.data])
  useEffect(() => {
    if (inventory.data) useView.setState({ instances: inventory.data.instances })
  }, [inventory.data])
  useEffect(() => { document.documentElement.dataset.theme = theme }, [theme])

  const plugins: Plugin[] = catalog.data?.plugins ?? cachedCatalog
  const instances: Instance[] = inventory.data?.instances ?? cachedInstances
  const loaded = plugins.filter((plugin) => plugin.state === 'loaded')
  const sortQueries = useQueries({ queries: loaded.map(pluginQuery) })
  const detail = new Map<string, Plugin>()
  sortQueries.forEach(({ data }, index) => {
    if (data) detail.set(pluginKey(loaded[index]), data)
  })
  const visible = plugins.filter((plugin) => !filter.trim() ||
    `${plugin.id} ${plugin.display_name ?? ''} ${plugin.version}`.toLowerCase().includes(filter.trim().toLowerCase()))
  visible.sort((a, b) => (normalizeOrder(detail.get(pluginKey(a))) - normalizeOrder(detail.get(pluginKey(b)))) ||
    (a.display_name ?? a.id).localeCompare(b.display_name ?? b.id))
  const selected = instances.find((entry) => entry.id === selection) ?? (selection ? undefined : instances[0])
  const selectedKey = selected?.id ?? selection
  const selectedPlugin = selected && plugins.find((plugin) => plugin.id === selected.plugin_id && plugin.version === selected.version)
  useEffect(() => {
    if (!selection && selected) useView.setState({ selection: selected.id })
  }, [selected, selection])
  const healthStatus = health.data?.status
  const connectionLabel = { connecting: '正在连接', connected: '流已连接', reconnecting: '重新连接中', disconnected: '流已断开' }[connection]
  const error = catalog.error ?? inventory.error ?? health.error

  const setSelected = (id: string) => useView.setState({ selection: id })
  const create = (plugin: Plugin) => setDrawer({ kind: 'create', plugin })
  const toggle = (key: string) => setExpanded((current) => {
    const next = new Set(current)
    if (next.has(key)) next.delete(key)
    else next.add(key)
    return next
  })

  return <div className="shell">
    <a className="skip-link" href="#main-view">跳到监控面板</a>
    <header className="topbar">
      <div className="brand"><span className="brand-icon" aria-hidden="true"><i /><i /><i /></span>
        <span>Illuminator<small>性能监控</small></span>
      </div>
      <div className="topbar-controls">
        {mock && <Badge className="mock-badge">Mock</Badge>}
        <Status tone={health.isError ? 'error' : healthStatus === 'ok' ? 'ok' : 'warning'}>
          {health.isError ? '宿主不可达' : healthStatus === 'ok' ? '宿主正常' :
            healthStatus === 'degraded' ? '宿主降级' : healthStatus === 'shutting_down' ? '宿主关闭中' : '检查宿主'}
        </Status>
        <Status tone={connection === 'connected' ? 'ok' : 'warning'}>{connectionLabel}</Status>
        <select className="field toolbar-select" aria-label="选择实例" value={selected?.id ?? ''}
          onChange={(event) => setSelected(event.target.value)} disabled={instances.length === 0}>
          <option value="" disabled>选择实例</option>
          {instances.map((instance) => <option key={instance.id} value={instance.id}>{instance.id}</option>)}
        </select>
        <select className="field toolbar-select" aria-label="时间范围" value={range}
          onChange={(event) => useView.setState({ range: Number(event.target.value) })}>
          <option value={60}>最近 1 分钟</option><option value={300}>最近 5 分钟</option>
          <option value={600}>最近 10 分钟</option><option value={1800}>最近 30 分钟</option>
          <option value={3600}>最近 1 小时</option>
        </select>
        <Button variant="ghost" className="theme-button" onClick={() => useView.setState({ theme: theme === 'dark' ? 'light' : 'dark' })}
          aria-label={theme === 'dark' ? '切换到浅色主题' : '切换到深色主题'}>
          <span aria-hidden="true">{theme === 'dark' ? '☼' : '☾'}</span>
        </Button>
      </div>
    </header>
    <div className="workspace">
      <aside className="sidebar" aria-labelledby="catalog-title">
        <div className="catalog-head">
          <h2 id="catalog-title">插件目录</h2><span className="catalog-count">{plugins.length}</span>
        </div>
        <input className="field catalog-search" type="search" aria-label="搜索插件" placeholder="搜索插件"
          value={filter} onChange={(event) => setFilter(event.target.value)} />
        {catalog.isPending && <p className="muted" role="status">正在读取插件…</p>}
        {catalog.isError && <p className="field-error" role="alert">插件目录加载失败</p>}
        {!catalog.isPending && !catalog.isError && !visible.length && <p className="muted">{filter ? '没有匹配的插件' : '目录暂无插件'}</p>}
        {states.map(({ state, label, tone }) => {
          const entries = visible.filter((plugin) => plugin.state === state)
          return <section key={state} className="catalog-group">
            <h3><span aria-hidden="true" className={`group-dot group-${tone}`} />{label}
              <span className="catalog-count">{entries.length}</span></h3>
            {entries.map((plugin) => {
              const key = pluginKey(plugin)
              return <PluginRow key={key} plugin={plugin} info={detail.get(key)} isOpen={expanded.has(key)}
                toggle={() => toggle(key)} selected={selectedKey} select={setSelected} create={create}
                instances={instances.filter((i) => i.plugin_id === plugin.id && i.version === plugin.version)} />
            })}
          </section>
        })}
      </aside>
      <main id="main-view" className="main">
        {error && <div className="alert alert-error" role="alert">
          <div><strong>资源读取失败</strong><p>{error.message}</p></div>
          <Button variant="outline" onClick={() => { void Promise.all([catalog.refetch(), inventory.refetch(), health.refetch()]) }}>重试</Button>
        </div>}
        {streamError && <div className="alert" role="status">{streamError}</div>}
        <Dashboard instance={selected} selection={selectedKey} plugin={selectedPlugin}
          loading={inventory.isPending && !instances.length}
          openDetails={(id) => setDrawer({ kind: 'instance', id })} />
      </main>
    </div>
    {drawer?.kind === 'instance' && <InstanceDrawer key={drawer.id} instanceId={drawer.id} close={() => setDrawer(undefined)} />}
    {drawer?.kind === 'create' && <CreateDrawer key={pluginKey(drawer.plugin)} plugin={drawer.plugin}
      close={() => setDrawer(undefined)} created={(id) => { if (id) setSelected(id); setDrawer(undefined) }} />}
  </div>
}

function normalizeOrder(plugin?: Plugin) {
  const raw = plugin?.ui_schema
  return raw && typeof raw === 'object' && 'order' in raw && typeof raw.order === 'number' ? raw.order : 100
}

function PluginRow({ plugin, info, instances, isOpen, toggle, selected, select, create }: {
  plugin: Plugin; info?: Plugin; instances: Instance[]; isOpen: boolean; toggle: () => void
  selected: string; select: (id: string) => void; create: (plugin: Plugin) => void
}) {
  const operation = useOperation()
  const inUse = instances.length > 0
  const canLoad = plugin.state === 'available' || plugin.state === 'failed'
  const handle = async (action: 'load' | 'unload' | 'reload') => {
    try {
      if (action === 'reload') {
        await operation.run(() => api.pluginAction(plugin, 'unload'))
        await operation.run(() => api.pluginAction(plugin, 'load'))
      } else await operation.run(() => api.pluginAction(plugin, action))
    } catch { /* Error is displayed underneath the operation. */ }
  }
  return <div className={`plugin-row ${plugin.state === 'incompatible' ? 'plugin-disabled' : ''}`}>
    <button type="button" className="plugin-trigger" onClick={toggle} aria-expanded={isOpen} title={plugin.load_error}>
      <span className="plugin-indicator" aria-hidden="true">{isOpen ? '⌄' : '›'}</span>
      <span className="plugin-name">{info?.display_name ?? plugin.display_name ?? plugin.id}</span>
      <span className="plugin-version">{plugin.version}</span>
    </button>
    {plugin.load_error && <p className={plugin.state === 'failed' ? 'plugin-reason field-error' : 'plugin-reason muted'}>{plugin.load_error}</p>}
    {plugin.update_available && <Badge className="plugin-note">有更新</Badge>}
    {plugin.file_missing && <Badge className="plugin-note">文件已移除</Badge>}
    {isOpen && <div className="plugin-inner">
      {plugin.state === 'loaded' && <>
        <p className="muted">{instances.length} 个实例</p>
        {instances.map((instance) => <button key={instance.id} type="button" className="instance-item"
          aria-current={selected === instance.id ? 'true' : undefined} onClick={() => select(instance.id)}>
          <span>{instance.id}</span><Status tone={instanceStatus[instance.state]?.[1] ?? 'muted'}>{instanceStatus[instance.state]?.[0] ?? instance.state}</Status>
        </button>)}
        <div className="actions">
          <Button variant="outline" disabled={operation.busy} onClick={() => create(plugin)}>创建实例</Button>
          <Button variant="ghost" disabled={operation.busy || inUse} title={inUse ? '先移除插件实例' : undefined}
            onClick={() => { void handle(plugin.update_available ? 'reload' : 'unload') }}>
            {plugin.update_available ? '卸载并重载' : '卸载'}
          </Button>
        </div>
        {(plugin.auto_create || info?.auto_create) && !inUse && <p className="muted">加载完成，可以创建实例。</p>}
      </>}
      {canLoad && <Button variant="outline" disabled={operation.busy} onClick={() => { void handle('load') }}>
        {plugin.state === 'failed' ? '重试加载' : '加载'}
      </Button>}
    </div>}
    <OperationProgress busy={operation.busy} progress={operation.progress} />
    {operation.error && <p className="field-error" role="alert">{operation.error.message}
      {operation.error instanceof ApiError && operation.error.problem.detail ? ` · ${operation.error.problem.detail}` : ''}
    </p>}
  </div>
}
