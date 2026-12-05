import { useEffect, useState } from 'react'
import { useQuery } from '@tanstack/react-query'
import { Alert, Button, Skeleton, TooltipProvider } from '../components/ui/primitives'
import { useView } from '../state/view'
import { featuresQuery, healthQuery, stream } from '../api/queries'
import { FeatureSidebar } from '../features/monitoring/FeatureSidebar'
import { TopBar } from './TopBar'
import { OverviewPage } from './OverviewPage'
import { FeaturePage } from '../features/monitoring/FeaturePage'
import { FeatureSettingsSheet } from '../features/monitoring/FeatureSettingsSheet'
export function AppShell() {
  const catalog = useQuery(featuresQuery)
  const health = useQuery(healthQuery)
  const { selection, theme, streamError } = useView()
  const [settings, setSettings] = useState<string>()
  const features = [...(catalog.data?.features ?? [])].sort((a, b) => (a.order ?? 100) - (b.order ?? 100) || a.id.localeCompare(b.id))
  const selected = features.find((f) => f.id === selection)
  const settingsFeature = features.find((f) => f.id === settings)
  useEffect(() => { stream.start(); return () => stream.stop() }, [])
  useEffect(() => { document.documentElement.dataset.theme = theme }, [theme])
  return <TooltipProvider delayDuration={300}><div className="app-shell">
    <a className="skip-link" href="#main-view">跳转到主要内容</a>
    <TopBar />
    <div className="workspace">
      <FeatureSidebar features={features} selected={selection} select={(id) => useView.setState({ selection: id })} loading={catalog.isPending} failed={catalog.isError} retry={() => { void catalog.refetch() }} />
      <main id="main-view" className="main" tabIndex={-1}>
        {(catalog.isError || health.isError) && <Alert className="alert-error"><span>{catalog.error?.message ?? health.error?.message} {catalog.data && '· 正在显示旧快照，状态可能已过期'}</span><Button variant="outline" onClick={() => { void catalog.refetch(); void health.refetch() }}>重新读取</Button></Alert>}
        {streamError && <Alert className="alert-error"><span>{streamError}</span>{useView.getState().connection === 'protocol_incompatible' && <Button variant="outline" onClick={() => location.reload()}>刷新页面</Button>}</Alert>}
        {catalog.isPending ? <div role="status" aria-label="正在加载功能"><Skeleton /><Skeleton className="mt-4" /></div>
          : selected ? <FeaturePage key={selected.id} feature={selected} settings={() => setSettings(selected.id)} />
          : selection ? <Alert>功能已从目录移除<Button variant="outline" onClick={() => useView.setState({ selection: '' })}>回到概览</Button></Alert>
          : <OverviewPage features={features} health={health.data} open={(id) => useView.setState({ selection: id })} />}
      </main>
    </div>
    {settingsFeature && <FeatureSettingsSheet feature={settingsFeature} close={() => setSettings(undefined)} />}
  </div></TooltipProvider>
}
