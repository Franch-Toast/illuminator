import { useEffect, useId, useMemo, useRef, type ReactNode } from 'react'
import { useQuery } from '@tanstack/react-query'
import type { ConfigSchema, Plugin } from '../api/types'
import { Button, Status } from '../components/ui/primitives'
import { ConfigForm } from '../forms/ConfigForm'
import { readConfigSchema, schemaDefaults } from '../forms/schema'
import { normalizeUiSchema } from '../panels/model'
import { instanceStatus, streamId, useView } from '../state/view'
import { api, instanceQuery, pluginQuery } from './queries'
import { OperationProgress, useOperation } from './operation'

function Drawer({ title, close, children }: { title: string; close: () => void; children: ReactNode }) {
  const ref = useRef<HTMLDialogElement>(null)
  const heading = useId()
  useEffect(() => {
    const dialog = ref.current
    const trigger = document.activeElement
    dialog?.showModal()
    return () => {
      dialog?.close()
      if (trigger instanceof HTMLElement && trigger.isConnected) trigger.focus()
    }
  }, [])
  return <dialog className="drawer" ref={ref} aria-labelledby={heading} onCancel={(event) => { event.preventDefault(); close() }}
    onClick={(event) => { if (event.target === event.currentTarget) close() }}>
    <div className="drawer-inner">
      <div className="drawer-head"><h2 id={heading}>{title}</h2>
        <Button variant="ghost" onClick={close} aria-label="关闭实例详情">×</Button>
      </div>
      {children}
    </div>
  </dialog>
}

const emptySchema: ConfigSchema = { type: 'object', properties: {} }
const statNames: Record<string, string> = {
  step_us_ewma: '调度耗时 (µs)', step_overruns: '调度超时', dropped_samples: '丢弃样本',
  dropped_data_frames: '丢弃帧', series_count: '指标序列', stalled_count: '调度停滞',
  series_overflow: '标签基数超限',
}
const displayTime = (time: bigint) => time >= 1_000_000_000_000_000_000n
  ? new Date(Number(time / 1_000_000n)).toLocaleTimeString()
  : `${Number(time / 1_000_000n) / 1000} s`

export function InstanceDrawer({ instanceId, close }: { instanceId: string; close: () => void }) {
  const detail = useQuery(instanceQuery(instanceId))
  const instance = detail.data
  const plugin = useQuery({ ...pluginQuery({ id: instance?.plugin_id ?? '', version: instance?.version ?? '' }), enabled: !!instance })
  const events = useView((state) => state.events)
  const operation = useOperation()
  const rawConfigSchema = instance?.config_schema ?? plugin.data?.config_schema
  const schema = useMemo(() => readConfigSchema(rawConfigSchema), [rawConfigSchema])
  const panelSchema = useMemo(() => normalizeUiSchema(instance?.ui_schema ?? plugin.data?.ui_schema), [instance?.ui_schema, plugin.data?.ui_schema])
  const layout = typeof panelSchema?.config_form === 'object' ? panelSchema.config_form : undefined
  const [label, tone] = instance ? instanceStatus[instance.state] ?? [instance.state, 'muted'] : ['', 'muted']
  const id = instance ? streamId(instance) : undefined
  const relevant = events.filter((event) => event.instanceId === 0 || event.instanceId === id)
  return <Drawer title={`实例 ${instanceId}`} close={close}>
    {detail.isPending && <p className="muted" role="status">正在读取实例…</p>}
    {detail.isError && <div className="alert alert-error" role="alert"><span>{detail.error.message}</span>
      <Button variant="outline" onClick={() => { void detail.refetch() }}>重试</Button></div>}
    {instance && <>
      <div className="drawer-status"><Status tone={tone}>{label}</Status><span className="mono">rev-{instance.applied_revision}</span></div>
      <div className="actions">
        <Button variant="outline" disabled={operation.busy || instance.state === 'removed'} onClick={() => {
          const desired_state = instance.state === 'running' ? 'paused' : 'running'
          void operation.run(() => api.patch(instance.id, instance.applied_revision, { desired_state })).catch(() => {})
        }}>{instance.state === 'running' ? '暂停实例' : '启动实例'}</Button>
        <Button variant="ghost" disabled={operation.busy} onClick={() => {
          void operation.run(() => api.remove(instance.id)).then(close).catch(() => {})
        }}>移除实例</Button>
      </div>
      <OperationProgress busy={operation.busy} progress={operation.progress} />
      {operation.error && <p className="field-error" role="alert">{operation.error.message}</p>}
      <section className="drawer-section">
        <h3>配置</h3>
        {schema ? <ConfigForm schema={schema} config={instance.config} revision={instance.applied_revision} layout={layout} busy={operation.busy}
          submit={async (config, revision, force) => {
            const { operation: result } = await operation.run(() => api.patch(instance.id, revision ?? instance.applied_revision, { config }, force))
            return result.to_rev ?? (await api.instance(instance.id)).applied_revision
          }}
          reload={async () => {
            const result = await detail.refetch()
            if (!result.data || result.error) throw result.error ?? new Error('读取当前配置失败')
            return { config: result.data.config, revision: result.data.applied_revision }
          }} /> : <p className="muted">{plugin.isPending ? '正在读取配置定义…' : plugin.error?.message ?? (rawConfigSchema ? '配置定义格式无效' : '插件没有配置定义')}</p>}
      </section>
      <section className="drawer-section">
        <h3>运行统计</h3>
        <dl className="stats">{Object.entries(instance.stats ?? {}).map(([name, value]) =>
          <div key={name}><dt>{statNames[name] ?? name}</dt><dd>{typeof value === 'number' ? value.toLocaleString() : String(value)}</dd></div>,
        )}</dl>
      </section>
      <section className="drawer-section">
        <h3>最近事件</h3>
        {relevant.length ? <ul className="event-list">{relevant.slice(0, 20).map((e, i) =>
          <li key={`${e.time}-${e.code}-${i}`}><span className="mono muted">{displayTime(e.time)}</span><strong>{e.code}</strong><span>{e.message}</span></li>,
        )}</ul> : <p className="muted">暂无事件</p>}
      </section>
    </>}
  </Drawer>
}

export function CreateDrawer({ plugin, close, created }: { plugin: Plugin; close: () => void; created: (id: string | null) => void }) {
  const detail = useQuery(pluginQuery(plugin))
  const operation = useOperation()
  const rawSchema = detail.data?.config_schema
  const schema = useMemo(() => rawSchema === undefined ? emptySchema : readConfigSchema(rawSchema), [rawSchema])
  const config = useMemo(() => schema ? schemaDefaults(schema) : {}, [schema])
  const ui = useMemo(() => normalizeUiSchema(detail.data?.ui_schema), [detail.data?.ui_schema])
  return <Drawer title={`创建 ${detail.data?.display_name ?? plugin.display_name ?? plugin.id} 实例`} close={close}>
    {detail.isPending && <p className="muted" role="status">正在读取配置定义…</p>}
    {detail.isError && <div className="alert alert-error" role="alert"><span>{detail.error.message}</span>
      <Button onClick={() => { void detail.refetch() }}>重试</Button></div>}
    {detail.data && !schema && <p className="field-error" role="alert">配置定义格式无效。</p>}
    {detail.data && schema && <ConfigForm schema={schema} config={config} busy={operation.busy}
      layout={typeof ui?.config_form === 'object' ? ui.config_form : undefined}
      submit={async (values) => {
        const { instanceId, operation: result } = await operation.run(() => api.create(plugin.id, values))
        created(instanceId ?? result.target)
        return result.to_rev
      }} />}
    <OperationProgress busy={operation.busy} progress={operation.progress} />
  </Drawer>
}
