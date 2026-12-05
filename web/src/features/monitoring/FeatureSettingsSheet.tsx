import { useRef } from 'react'
import { useQuery } from '@tanstack/react-query'
import type { Feature } from '../../api/types'
import { Alert, Button, Sheet, SheetContent, SheetDescription, SheetTitle, Status, Tabs, TabsContent, TabsList, TabsTrigger } from '../../components/ui/primitives'
import { ConfigForm } from '../../forms/ConfigForm'
import { readConfigSchema } from '../../forms/schema'
import { normalizeUiSchema } from '../../panels/model'
import { api, featureQuery, queryClient } from '../../api/queries'
import { useFeatureAction } from './featureActions'
import { featureStatus } from './FeatureSidebar'
import { EventList } from '../../components/EventList'
import { OperationProgress } from '../../components/operation'
const statNames: Record<string, string> = { step_us_ewma: '调度耗时 (µs)', step_overruns: '调度超时', dropped_samples: '丢弃样本', dropped_data_frames: '丢弃数据帧', series_count: '指标序列', stalled_count: '调度停滞' }
export function FeatureSettingsSheet({ feature: supplied, close }: { feature: Feature; close: () => void }) {
  const detail = useQuery(featureQuery(supplied.id))
  const feature = detail.data ?? supplied
  const action = useFeatureAction(feature)
  const schema = readConfigSchema(feature.config_schema)
  const ui = normalizeUiSchema(feature.ui_schema)
  const [status, tone] = featureStatus[feature.state]
  const trigger = useRef(document.activeElement)
  return <Sheet open onOpenChange={(open) => { if (!open) close() }}><SheetContent onCloseAutoFocus={(event) => {
    event.preventDefault()
    const target = trigger.current
    if (target instanceof HTMLElement && target.isConnected) target.focus()
  }}>
    <SheetTitle className="sheet-title">{feature.title ?? feature.id} · 功能设置</SheetTitle>
    <SheetDescription className="muted">配置采样参数，查看运行统计与最近事件。</SheetDescription>
    <div className="sheet-status"><Status tone={tone}>{status}</Status><span className="mono muted">rev-{feature.revision}</span></div>
    {detail.isError && <Alert className="alert-error">{detail.error.message}<Button variant="outline" onClick={() => { void detail.refetch() }}>重试</Button></Alert>}
    <OperationProgress busy={action.busy} progress={action.progress} />
    <Tabs defaultValue="config"><TabsList aria-label="功能设置页签"><TabsTrigger value="config">配置</TabsTrigger><TabsTrigger value="stats">运行统计</TabsTrigger><TabsTrigger value="events">事件</TabsTrigger></TabsList>
      <TabsContent value="config">
        {schema ? <ConfigForm key={feature.id} schema={schema} config={feature.config} revision={feature.revision} layout={typeof ui?.config_form === 'object' ? ui.config_form : undefined} busy={action.busy}
          submit={async (config, revision, force) => (await action.run('patch', config, revision, force)).feature.revision}
          reload={async () => { const next = await api.feature(feature.id); queryClient.setQueryData(featureQuery(feature.id).queryKey, next); return { config: next.config, revision: next.revision } }} />
          : <p className="muted">{feature.config_schema ? '配置定义格式无效，仅可查看运行信息。' : '此功能没有可编辑配置。'}</p>}
      </TabsContent>
      <TabsContent value="stats">{feature.instances.length ? feature.instances.map((instance) => <section key={instance.id} className="drawer-section"><h3>{instance.id} · {instance.state}</h3><dl className="stats">{Object.entries(instance.stats ?? {}).map(([name, value]) => <div key={name}><dt>{statNames[name] ?? name}</dt><dd>{Number(value).toLocaleString()}</dd></div>)}</dl></section>) : <p className="muted">功能未运行，暂无实例统计。</p>}</TabsContent>
      <TabsContent value="events"><EventList instanceIds={feature.instances.flatMap((i) => i.stream_id ?? [])} /></TabsContent>
    </Tabs>
  </SheetContent></Sheet>
}
