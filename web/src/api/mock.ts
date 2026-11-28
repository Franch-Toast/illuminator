import type { ConfigSchema, Feature, Instance, Operation, Plugin, UiSchema } from './types'
import type { Fetcher } from './client'
import { readConfigSchema, zodFromSchema } from '../forms/schema'
import type { Transport } from '../ws/client'
import { decodeSubscribe, encodeFrame, encodeHeartbeat, encodeResync, FIRST_FRAME_SEQUENCE, Frame, parseHeader, ValueType } from '../ws/protocol'

const cpuSchema: ConfigSchema = {
  type: 'object',
  properties: {
    interval_ms: { type: 'number', title: '采样间隔', description: '采样周期（毫秒）', minimum: 100, maximum: 10000, multipleOf: 100, default: 1000 },
    include_per_cpu: { type: 'boolean', title: '按 CPU 展开', default: true },
    mode: { type: 'string', title: '统计模式', enum: ['host', 'process'], default: 'host' },
  },
  required: ['interval_ms', 'mode'],
}

const cpuUi: UiSchema = {
  version: 1,
  title: 'CPU 监控',
  order: 10,
  config_form: 'auto',
  summary: [{ metric: 'cpu.usage', labels: { cpu: 'total' }, unit: 'percent', stat: 'last', title: '总 CPU' }, { metric: 'system.load1', unit: 'count', stat: 'last', title: 'Load 1m' }],
  panels: [
    { id: 'cpu.total', type: 'timeseries', title: 'CPU 总占用', span: 7, unit: 'percent', query: { metric: 'cpu.usage', labels: { cpu: 'total' } }, options: { y_min: 0, y_max: 100 } },
    { id: 'cpu.per', type: 'heatmap', title: '每核占用', span: 5, unit: 'percent', query: { metric: 'cpu.usage', group_by: ['cpu'], exclude_labels: { cpu: 'total' } } },
    { id: 'cpu.load', type: 'stat', title: 'Load 1m', span: 3, unit: 'count', query: { metric: 'system.load1' } },
    { id: 'cpu.raw', type: 'table', title: '原始指标', span: 9, query: { metric: '*' } },
  ],
}

const plugins: Plugin[] = [
  { id: 'cpu_proc', version: '1.0.0', display_name: 'CPU / proc', kind: 'source', capabilities: ['metrics'], auto_create: true, state: 'loaded', abi_major: 1, abi_minor: 0, config_schema: cpuSchema, ui_schema: cpuUi },
  { id: 'cpu_ebpf', version: '0.4.0', display_name: 'CPU / eBPF', kind: 'source', capabilities: ['metrics', 'events'], state: 'available', abi_major: 1, abi_minor: 0, config_schema: cpuSchema, ui_schema: cpuUi },
  { id: 'legacy_gpu', version: '2.0.0', display_name: 'GPU (legacy ABI)', kind: 'source', capabilities: ['metrics'], state: 'incompatible', abi_major: 2, abi_minor: 0, load_error: 'abi_major_mismatch: plugin=2 host=1' },
  { id: 'disk_io', version: '0.9.1', display_name: 'Disk I/O', kind: 'source', capabilities: ['metrics'], state: 'failed', abi_major: 1, abi_minor: 0, load_error: 'dlopen: missing symbol il_plugin_entry' },
]

const instances: Instance[] = [
  { id: 'cpu0', stream_id: 1, plugin_id: 'cpu_proc', version: '1.0.0', state: 'running', desired_state: 'running', applied_revision: 7, desired_revision: 7, priority: 10, band: 'normal', config: { interval_ms: 1000, include_per_cpu: true, mode: 'host' }, config_schema: cpuSchema, ui_schema: cpuUi, stats: { step_us_ewma: 132, step_overruns: 0, dropped_samples: 0, dropped_data_frames: 0, series_count: 10, stalled_count: 0 } },
]

const featureConfig = new Map<string, { config: Record<string, unknown>; revision: number; desired: boolean; failed?: string }>()
export const mockControl = { failNext: '' as '' | 'enable' | 'disable' | 'patch', queueFull: false }
function featureSnapshot(plugin: Plugin): Feature {
  const current = instances.filter((instance) => instance.plugin_id === plugin.id)
  const saved = featureConfig.get(plugin.id)
  const defaults = { interval_ms: 1000, include_per_cpu: true, mode: 'host' }
  const active = [...operations.values()].find((op) => op.target === plugin.id && ['pending', 'running'].includes(op.state))
  const reason = plugin.id === 'cpu_ebpf' ? 'permission_required' : plugin.state === 'incompatible' ? 'incompatible' : plugin.id === 'disk_io' ? 'missing' : undefined
  return {
    id: plugin.id, plugin_id: plugin.id, title: plugin.display_name, description: `实时采集与分析 ${plugin.display_name ?? plugin.id} 指标`, group: '系统资源',
    state: active ? active.kind === 'feature_disable' ? 'disabling' : 'enabling' : saved?.failed && !current.length ? 'failed' : current.length ? 'enabled' : 'disabled',
    desired_enabled: saved?.desired ?? !!current.length,
    availability: { can_enable: !reason, reason_code: reason, message: reason === 'permission_required' ? '此功能需要 root 权限' : plugin.load_error },
    config: current[0]?.config ?? saved?.config ?? defaults, default_config: defaults,
    revision: current[0]?.applied_revision ?? saved?.revision ?? 0,
    instances: current, config_schema: plugin.config_schema, ui_schema: plugin.ui_schema,
    last_error: saved?.failed ? { message: saved.failed } : null, active_operation: active ?? null,
  }
}

const operations = new Map<string, Operation>()
const listeners = new Set<(code: string, message: string, instanceId?: number) => void>()
const subscribers = new Set<() => void>()
const replay = new Map<string, { body: string; path: string; response: Response; expires: number }>()
const timeNs = () => BigInt(Date.now()) * 1_000_000n
let instanceCounter = 2
let operationCounter = 1

const emit = (code: string, message: string, instanceId?: number) =>
  listeners.forEach((listener) => listener(code, message, instanceId))

function json(body: unknown, status = 200, headers?: HeadersInit) {
  return Response.json(body, { status, headers })
}

function problem(status: number, type: string, detail: string, extra: Record<string, unknown> = {}) {
  return json({ status, type, title: detail, detail, ...extra }, status, { 'Content-Type': 'application/problem+json' })
}

function accepted(kind: string, target: string, apply: () => void, revision?: number, instanceId?: string) {
  const id = `op-${operationCounter++}`
  const operation: Operation = {
    id, kind, target, state: 'pending', created_at: new Date().toISOString(),
    from_rev: revision === undefined ? undefined : revision - 1, to_rev: revision,
  }
  operations.set(id, operation)
  if (operations.size > 200) operations.delete(operations.keys().next().value!)
  setTimeout(() => {
    operation.state = 'running'
    operation.started_at = new Date().toISOString()
    emit('operation_updated', id)
    setTimeout(() => {
      try {
        apply()
        operation.state = 'succeeded'
      } catch (error) {
        operation.state = 'failed'
        operation.error = { code: 'config', message: String(error) }
      }
      operation.finished_at = new Date().toISOString()
      emit('operation_updated', id)
    }, 650)
  }, 200)
  const headers = new Headers({ Location: `/api/v1/operations/${id}`, 'X-Request-Id': id })
  if (instanceId) headers.set('X-Instance-Id', instanceId)
  return json({ id }, 202, headers)
}

const inFlight = (target: string) =>
  [...operations.values()].some((operation) => operation.target === target && ['pending', 'running'].includes(operation.state))

function validation(schema: ConfigSchema, config: unknown) {
  const result = zodFromSchema(schema).safeParse(config)
  return result.success ? undefined : problem(422, 'schema_validation_failed', '配置校验失败', {
    errors: result.error.issues.map(({ path, message }) => ({ path: path.join('.'), message })),
  })
}

export const mockFetch: Fetcher = async (path, request) => {
  const url = new URL(path, 'http://illuminator.local')
  const segments = url.pathname.split('/').slice(3).map(decodeURIComponent)
  const method = request?.method ?? 'GET'
  const key = new Headers(request?.headers).get('Idempotency-Key')
  const body = typeof request?.body === 'string' ? request.body : ''
  const now = Date.now()
  for (const [key, entry] of replay) if (entry.expires <= now) replay.delete(key)
  const previous = key ? replay.get(key) : undefined
  if (previous) {
    if (previous.body !== body || previous.path !== method + ':' + path) return problem(409, 'idempotency_key_reuse', '请求标识已被使用')
    const headers = new Headers(previous.response.headers)
    headers.set('Idempotent-Replayed', 'true')
    return json(await previous.response.clone().json(), previous.response.status, headers)
  }
  const response = mockResponse(segments, method, url, body ? JSON.parse(body) : {}, new Headers(request?.headers))
  if (key && response.ok && method !== 'GET') replay.set(key, { body, path: method + ':' + path, response: response.clone(), expires: now + 60_000 })
  return response
}

function mockResponse(
  [resource, id]: string[], method: string, url: URL,
  body: Record<string, unknown>, headers: Headers,
): Response {
  if (resource === 'features') {
    const match = /^(.*):(enable|disable)$/.exec(id ?? '')
    const plugin = plugins.find((p) => p.id === (match?.[1] ?? id))
    if (method === 'GET' && id === undefined) return json({ catalog_revision: 1, features: plugins.map(featureSnapshot) })
    if (!plugin) return problem(404, 'not_found', '功能不存在')
    const feature = featureSnapshot(plugin)
    if (method === 'GET') return json(feature)
    if (mockControl.queueFull) return problem(429, 'too_many_requests', '操作队列已满')
    if (feature.active_operation) return problem(409, 'operation_in_flight', '功能操作正在执行', { operation: feature.active_operation })
    const action = method === 'PATCH' ? 'patch' : match?.[2]
    if (!action) return problem(404, 'not_found', '功能操作不存在')
    if (action === 'enable' && !feature.availability.can_enable) return problem(409, feature.availability.reason_code ?? 'unavailable', feature.availability.message ?? '功能不可用')
    const config = action === 'patch' ? body.config : { ...feature.config, ...body.config as object }
    if (action !== 'disable') {
      const schema = readConfigSchema(plugin.config_schema)
      const error = schema ? validation(schema, config) : undefined
      if (error) return error
    }
    if (action === 'patch') {
      const force = headers.get('If-Match') === '*' && url.searchParams.get('force') === '1'
      if (!force && (body.revision !== feature.revision || headers.get('If-Match') !== `"rev-${feature.revision}"`)) {
        return problem(412, 'precondition_failed', '配置已被他人修改', { current_revision: feature.revision, current: feature })
      }
    }
    if (action === 'disable' && !feature.instances.length) return json(feature)
    if (action === 'enable' && feature.instances.length && JSON.stringify(config) === JSON.stringify(feature.config)) return json(feature)
    const revision = action === 'disable' ? feature.revision : feature.revision + 1
    const streamId = action === 'enable' && !feature.instances.length ? instanceCounter++ : feature.instances[0]?.stream_id
    featureConfig.set(plugin.id, { config: feature.config, revision: feature.revision, desired: action !== 'disable' })
    return accepted(`feature_${action}`, plugin.id, () => {
      if (mockControl.failNext === action) {
        mockControl.failNext = ''
        featureConfig.set(plugin.id, { config: feature.config, revision: feature.revision, desired: action !== 'disable', failed: '模拟执行失败，请根据实际状态重试' })
        emit('feature_updated', plugin.id)
        throw new Error('模拟执行失败')
      }
      if (action === 'disable') {
        for (const item of feature.instances) instances.splice(instances.indexOf(item), 1)
      } else if (feature.instances.length) {
        for (const item of feature.instances) { item.config = config as Instance['config']; item.applied_revision = item.desired_revision = revision }
      } else {
        plugin.state = 'loaded'
        instances.push({ id: plugin.id, stream_id: streamId, plugin_id: plugin.id, version: plugin.version, state: 'running', desired_state: 'running',
          applied_revision: revision, desired_revision: revision, priority: 10, config: config as Instance['config'], config_schema: plugin.config_schema, ui_schema: plugin.ui_schema,
          stats: { step_us_ewma: 94, step_overruns: 0, dropped_samples: 0, dropped_data_frames: 0, series_count: 10, stalled_count: 0 } })
      }
      featureConfig.set(plugin.id, { config: action === 'disable' ? feature.config : config as Instance['config'], revision, desired: action !== 'disable' })
      emit('feature_updated', plugin.id, streamId)
      subscribers.forEach((refresh) => refresh())
    }, revision, action === 'enable' ? plugin.id : undefined)
  }
  if (method === 'GET') {
    if (resource === 'health') return json({
      status: 'ok', version: '0.1.0-mock', uptime_s: Math.floor(performance.now() / 1000), ws_clients: subscribers.size,
      instances: Object.fromEntries(['running', 'paused', 'failed'].map((state) => [state, instances.filter((i) => i.state === state).length])),
    })
    if (resource === 'plugins') {
      if (id === undefined) {
        return json({ plugins: plugins.filter((p) => !url.searchParams.has('state') || p.state === url.searchParams.get('state')).map(
          ({ config_schema: _config, ui_schema: _ui, ...plugin }) => plugin,
        ) })
      }
      const plugin = plugins.find((p) => p.id === id && (!url.searchParams.has('version') || p.version === url.searchParams.get('version')))
      return plugin ? json({ ...plugin, instances: instances.filter((i) => i.plugin_id === id && i.version === plugin.version) }) :
        problem(404, 'plugin_not_found', '插件不存在')
    }
    if (resource === 'instances') {
      if (id === undefined) return json({ instances: instances.filter((i) => !url.searchParams.has('plugin') || i.plugin_id === url.searchParams.get('plugin')).map(
        ({ config_schema: _config, ui_schema: _ui, ...instance }) => instance,
      ) })
      const instance = instances.find((i) => i.id === id)
      return instance ? json(instance) : problem(404, 'instance_not_found', '实例不存在')
    }
    if (resource === 'operations') {
      if (id === undefined) return json({ operations: [...operations.values()] })
      const operation = operations.get(id)
      return operation ? json(operation) : problem(404, 'operation_not_found', '操作不存在')
    }
    if (resource === 'metrics' || (resource === 'catalog' && id === 'series')) {
      const name = url.searchParams.get('instance')
      const metric = url.searchParams.get('metric')
      const selected = instances.filter((instance) => (!name || instance.id === name) && instance.stream_id !== undefined)
      const time = Date.now()
      const limit = Math.max(1, Math.min(2000, Number(url.searchParams.get('max_points') ?? 120) || 1))
      const series = selected.flatMap((instance) => metricsFor(instance.stream_id!).filter((entry) => !metric || entry.metric === metric).map((entry) => {
        const common = { series_id: entry.id, instance: instance.id, metric: entry.metric, labels: entry.labels, unit: entry.unit, type: 'gauge' }
        if (resource === 'catalog') return { ...common, first_ts: new Date(time - limit * 1000).toISOString(), last_ts: new Date(time).toISOString(), points: limit }
        const from = url.searchParams.has('from') ? Date.parse(url.searchParams.get('from')!) : time - limit * 1000
        const to = url.searchParams.has('to') ? Date.parse(url.searchParams.get('to')!) : time
        const start = Number.isFinite(from) ? from : time - limit * 1000
        const end = Number.isFinite(to) && to >= start ? to : time
        const points = Array.from({ length: limit }, (_, index) => {
          const t = start + (end - start) * index / Math.max(1, limit - 1)
          const value = sample(entry, t / 1000)
          return { t, min: value, max: value, avg: value, last: value, count: 1 }
        })
        return { ...common, points }
      }))
      return json({ series })
    }
    return problem(404, 'not_found', '资源不存在')
  }
  if (resource === 'plugins' && method === 'POST') {
    const operation = /^(.*):(load|unload)$/.exec(id ?? '')
    const plugin = plugins.find((p) => p.id === operation?.[1] && (body.version === undefined || p.version === body.version))
    if (!operation || !plugin) return problem(404, 'plugin_not_found', '插件不存在')
    if (inFlight(plugin.id)) return problem(409, 'operation_in_flight', '插件操作正在执行')
    const action = operation[2]
    if (action === 'load' && plugin.state === 'incompatible') return problem(422, 'incompatible', plugin.load_error ?? '')
    if (action === 'unload' && !body.force && instances.some((i) => i.plugin_id === plugin.id && i.version === plugin.version)) {
      return problem(409, 'plugin_has_instances', '插件仍有实例')
    }
    return accepted(`plugin_${action}`, plugin.id, () => {
      plugin.state = action === 'load' ? 'loaded' : 'available'
      if (action === 'load') delete plugin.load_error
      emit('catalog_changed', plugin.id)
    })
  }
  if (resource === 'instances' && method === 'POST' && !id) {
    const plugin = plugins.find((p) => p.id === body.plugin_id && p.state === 'loaded')
    if (!plugin) return problem(404, 'plugin_not_found', '插件未加载')
    const schema = readConfigSchema(plugin.config_schema)
    const stream_id = instanceCounter++
    const instanceId = typeof body.instance_id === 'string' ? body.instance_id : String(stream_id)
    if (instances.some((i) => i.id === instanceId) || inFlight(instanceId)) return problem(409, 'instance_exists', '实例已存在')
    const error = schema ? validation(schema, body.config) : undefined
    if (error) return error
    return accepted('instance_create', instanceId, () => {
      const state = body.desired_state === 'paused' ? 'paused' : 'running'
      instances.push({
        id: instanceId, stream_id, plugin_id: plugin.id, version: plugin.version, state, desired_state: state,
        priority: Number(body.priority ?? 10), config: body.config as Instance['config'], applied_revision: 1, desired_revision: 1,
        stats: { step_us_ewma: 85, step_overruns: 0, dropped_samples: 0, dropped_data_frames: 0, series_count: 10, stalled_count: 0 },
      })
      emit('instance_state', '实例已创建', stream_id)
      subscribers.forEach((refresh) => refresh())
    }, 1, instanceId)
  }
  if (resource === 'instances' && id) {
    const instance = instances.find((i) => i.id === id)
    if (!instance) return problem(404, 'instance_not_found', '实例不存在')
    if (inFlight(id)) return problem(409, 'operation_in_flight', '实例操作正在执行')
    if (method === 'DELETE') {
      return accepted('instance_delete', id, () => {
        instances.splice(instances.indexOf(instance), 1)
        emit('instance_state', '实例已移除', instance.stream_id)
        subscribers.forEach((refresh) => refresh())
      })
    }
    if (method === 'PATCH') {
      const revision = instance.applied_revision
      const match = headers.get('If-Match')
      if (!match && body.revision === undefined) return problem(409, 'revision_conflict', '需要指定 revision')
      if (match !== '*' && match !== `"rev-${body.revision}"`) return problem(400, 'invalid_argument', 'revision 标记不一致')
      if (match !== '*' ? body.revision !== revision : url.searchParams.get('force') !== '1') {
        const config = (body.config ?? {}) as Instance['config']
        const diff = Object.fromEntries(Object.keys({ ...instance.config, ...config })
          .filter((key) => JSON.stringify(instance.config[key]) !== JSON.stringify(config[key]))
          .map((key) => [key, { current: instance.config[key], submitted: config[key] }]))
        return problem(412, 'precondition_failed', '配置已被他人修改', { current_revision: revision, diff })
      }
      if (body.config !== undefined) {
        const schema = readConfigSchema(plugins.find((p) => p.id === instance.plugin_id && p.version === instance.version)?.config_schema)
        const error = schema ? validation(schema, body.config) : undefined
        if (error) return error
      }
      return accepted('instance_update', id, () => {
        if (body.config !== undefined) instance.config = body.config as Instance['config']
        if (body.desired_state === 'paused' || body.desired_state === 'running') {
          instance.state = instance.desired_state = body.desired_state
        }
        instance.applied_revision = instance.desired_revision = revision + 1
        emit('instance_state', `已应用 rev-${revision + 1}`, instance.stream_id)
      }, revision + 1)
    }
  }
  return problem(404, 'not_found', '资源不存在')
}

const metricsFor = (instanceId: number) => [
  ...['total', ...Array.from({ length: 8 }, (_, index) => String(index))].map((cpu, index) => ({
    instanceId, id: instanceId * 16 + index, metric: 'cpu.usage', unit: 'percent', labels: { cpu } as Record<string, string>,
  })),
  { instanceId, id: instanceId * 16 + 9, metric: 'system.load1', unit: 'count', labels: {} as Record<string, string> },
]


function sample(entry: ReturnType<typeof metricsFor>[number], time: number) {
  const wave = Math.sin(time * .41 + entry.id * .8) * 12 + Math.sin(time * 1.1 + entry.id * .37) * 8
  if (entry.metric === 'system.load1') return 1.4 + wave / 45
  const level = entry.labels.cpu === 'total' ? 35 : 18 + (entry.id % 6) * 8
  return Math.max(0, Math.min(100, level + wave))
}

const encoder = new TextEncoder()

function writeDict(seq: number, entries: ReturnType<typeof metricsFor>, deleted = false, more = false) {
  const encoded = entries.map((entry) => ({
    ...entry, strings: [entry.metric, entry.unit, ...Object.entries(entry.labels).flat()].map((value) => encoder.encode(value)),
  }))
  const bytes = encoded.reduce((sum, entry) => sum + 12 + entry.strings.reduce((n, str) => n + str.length + 2, 0), 4)
  return encodeFrame(Frame.Dict, seq, bytes, (view) => {
    let offset = 4
    view.setUint32(0, entries.length, true)
    const str = (value: Uint8Array) => {
      view.setUint16(offset, value.length, true)
      new Uint8Array(view.buffer, view.byteOffset + offset + 2, value.length).set(value)
      offset += value.length + 2
    }
    for (const entry of encoded) {
      view.setUint32(offset, entry.id, true)
      view.setUint32(offset + 4, entry.instanceId, true)
      view.setUint8(offset + 8, ValueType.Gauge)
      view.setUint8(offset + 9, Number(deleted))
      offset += 10
      str(entry.strings[0])
      str(entry.strings[1])
      view.setUint16(offset, Object.keys(entry.labels).length, true)
      offset += 2
      entry.strings.slice(2).forEach(str)
    }
  }, more ? 2 : 0)
}

function writeData(seq: number, entries: ReturnType<typeof metricsFor>, from: bigint, count: number, period: number) {
  const timestamps = Math.ceil(count / 2) * 8
  const chunkSize = 16 + timestamps + count * 8
  return encodeFrame(Frame.Data, seq, 32 + entries.length * chunkSize, (view) => {
    view.setUint32(0, 0x31424c49, true)
    view.setUint16(4, 1, true)
    view.setUint16(6, 1, true)
    view.setUint32(8, entries.length, true)
    view.setUint32(12, entries.length * chunkSize, true)
    view.setBigUint64(16, from, true)
    entries.forEach((entry, index) => {
      const offset = 32 + index * chunkSize
      view.setUint32(offset, entry.id, true)
      view.setUint32(offset + 4, count, true)
      view.setUint32(offset + 8, chunkSize, true)
      view.setUint8(offset + 13, ValueType.Gauge)
      for (let n = 0; n < count; n++) {
        const tick = Number(from / 1_000_000n) / 1000 + n * period / 1000
        view.setUint32(offset + 16 + n * 4, n * period * 1000, true)
        view.setFloat64(offset + 16 + timestamps + n * 8, sample(entry, tick), true)
      }
    })
  })
}

export function mockTransport(): Transport {
  let seq = FIRST_FRAME_SEQUENCE
  let interval: ReturnType<typeof setInterval> | undefined
  let subscribed = new Set<number>()
  let closed = false
  let dictionary = new Set<number>()
  const deliver = (data: ArrayBuffer) => queueMicrotask(() => { if (!closed) transport.onmessage?.({ data }) })
  const refresh = () => {
    const current = new Set(instances.flatMap((entry) => entry.stream_id ?? []))
    for (const id of dictionary) if (!current.has(id)) deliver(writeDict(seq++, metricsFor(id), true))
    deliver(writeDict(seq++, [...current].flatMap(metricsFor), false, true))
    deliver(writeDict(seq++, []))
    dictionary = current
  }
  const event = (code: string, message: string, instanceId = 0) => {
    const name = encoder.encode(code)
    const text = encoder.encode(message)
    deliver(encodeFrame(Frame.Event, seq++, 20 + name.length + text.length, (view) => {
      view.setUint8(0, 1)
      view.setUint32(4, instanceId, true)
      view.setBigUint64(8, timeNs(), true)
      view.setUint16(16, name.length, true)
      new Uint8Array(view.buffer, view.byteOffset + 18, name.length).set(name)
      view.setUint16(18 + name.length, text.length, true)
      new Uint8Array(view.buffer, view.byteOffset + 20 + name.length, text.length).set(text)
    }))
  }
  const heartbeat = setInterval(() => deliver(encodeHeartbeat(Frame.Ping, seq++, timeNs())), 5000)
  const transport: Transport = {
    onopen: null, onmessage: null, onclose: null, onerror: null,
    close: () => {
      closed = true
      clearInterval(interval)
      clearInterval(heartbeat)
      listeners.delete(event)
      subscribers.delete(refresh)
    },
    send: (buffer) => {
      if (parseHeader(buffer).type === Frame.Resync) {
        clearInterval(interval)
        deliver(encodeResync(seq++, BigInt(Math.max(0, seq - 2))))
        refresh()
        return
      }
      if (parseHeader(buffer).type !== Frame.Subscribe) return
      const { instanceIds, metrics, cadence, maxPoints, since } = decodeSubscribe(buffer)
      clearInterval(interval)
      subscribed = new Set(instanceIds)
      const filter = () => instances.filter((i) => i.state === 'running' && i.stream_id !== undefined && subscribed.has(i.stream_id))
        .flatMap((i) => metricsFor(i.stream_id!))
        .filter((e) => metrics.length === 0 || metrics.includes(e.metric))
      const emitData = (count: number) => {
        const entries = filter()
        if (!entries.length || !count) return
        const end = timeNs()
        const period = BigInt(cadence) * 1_000_000n
        const start = end - BigInt(count - 1) * period
        const pointsPerFrame = Math.max(1, Math.floor(maxPoints / entries.length))
        for (let i = 0; i < count; i += pointsPerFrame) {
          deliver(writeData(seq++, entries, start + BigInt(i) * period, Math.min(pointsPerFrame, count - i), cadence))
        }
      }
      const count = since === 0n ? 0 : Math.max(0, Math.floor(Number(timeNs() - since) / 1e6 / cadence))
      emitData(Math.min(600, count))
      interval = setInterval(() => emitData(1), cadence)
    },
  }
  queueMicrotask(() => {
    if (closed) return
    listeners.add(event)
    subscribers.add(refresh)
    transport.onopen?.()
    deliver(encodeFrame(Frame.Hello, seq++, 28, (view) => {
      view.setUint16(0, 2, true)
      view.setBigUint64(4, 1n, true)
      view.setBigUint64(12, timeNs(), true)
      view.setUint32(24, 5000, true)
    }))
    refresh()
  })
  return transport
}
