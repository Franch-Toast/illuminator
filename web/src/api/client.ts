import type { Feature, Health, Instance, MetricsResponse, Operation, Plugin, ProblemDetails } from './types'

const base = '/api/v1'
const messages: Record<string, string> = {
  permission_required: '需要额外权限才能启用此功能',
  invalid_argument: '请求参数无效',
  invalid_query: '指标查询参数无效',
  not_found: '资源不存在',
  plugin_not_found: '插件不存在',
  instance_not_found: '实例不存在',
  operation_not_found: '操作不存在',
  series_not_found: '指标不存在',
  conflict: '操作与当前状态冲突',
  revision_conflict: '配置已被他人修改',
  precondition_failed: '配置已被他人修改',
  operation_in_flight: '已有操作正在执行',
  plugin_has_instances: '请先移除插件实例',
  instance_exists: '实例已存在',
  idempotency_key_reuse: '请求标识已被使用',
  payload_too_large: '请求体超过 1 MiB',
  schema_validation_failed: '配置校验失败',
  incompatible: '插件与宿主不兼容',
  too_many_requests: '操作队列已满',
  internal: '服务端处理失败',
  unavailable: '服务当前不可用',
}

export class ApiError extends Error {
  readonly code: string
  constructor(readonly problem: ProblemDetails) {
    const code = problem.type?.split(/[\/#]/).pop() ?? ''
    super(messages[code] ?? problem.title ?? `请求失败 (HTTP ${problem.status})`)
    this.name = 'ApiError'
    this.code = code
  }
  get revisionConflict() {
    return this.problem.status === 412 || this.code === 'revision_conflict' ||
      (this.problem.status === 409 && this.problem.current_revision !== undefined)
  }
}

export async function responseError(response: Response): Promise<ApiError> {
  let problem: Partial<ProblemDetails> = {}
  try { problem = await response.json() ?? {} } catch { /* HTTP status remains available. */ }
  return new ApiError({ ...problem, status: response.status })
}

export type Fetcher = (path: string, request?: RequestInit) => Promise<Response>
export interface PendingOperation { kind: 'accepted'; location: string; instanceId: string | null }
export type FeatureChange = PendingOperation | { kind: 'completed'; resource: Feature }

function operationPath(location: string | null): string {
  if (!location) throw new Error('操作响应缺少 Location')
  // Follow only an operations resource on the backend that accepted the mutation.
  const origin = globalThis.location?.origin ?? 'http://illuminator.local'
  const url = new URL(location, origin)
  if (url.origin !== origin) {
    throw new Error('操作响应指向其他服务')
  }
  if (!/^\/api\/v1\/operations\/[^/]+$/.test(url.pathname)) throw new Error('操作响应包含无效的 Location')
  return url.pathname
}

export function createApi(fetcher: Fetcher = (path, request) => fetch(path, request)) {
  async function request(path: string, options?: RequestInit) {
    const response = await fetcher(path, options)
    if (!response.ok) throw await responseError(response)
    return response
  }

  const get = async <T>(path: string, signal?: AbortSignal): Promise<T> =>
    (await request(path, { signal, cache: 'no-store' })).json() as Promise<T>

  async function change(path: string, method: string, body?: unknown, extra?: Record<string, string>): Promise<PendingOperation> {
    const headers = new Headers(extra)
    if (!headers.has('Idempotency-Key')) headers.set('Idempotency-Key', randomId())
    if (body !== undefined) headers.set('Content-Type', 'application/json')
    const response = await request(base + path, { method, headers, body: body === undefined ? undefined : JSON.stringify(body) })
    if (response.status !== 202 && response.status !== 200) throw new Error('变更请求未返回操作资源')
    return { kind: 'accepted', location: operationPath(response.headers.get('Location')), instanceId: response.headers.get('X-Instance-Id') }
  }

  async function featureChange(id: string, action: string, method: string, body?: unknown, extra?: Record<string, string>): Promise<FeatureChange> {
    const headers = new Headers(extra)
    if (!headers.has('Idempotency-Key')) headers.set('Idempotency-Key', randomId())
    if (body !== undefined) headers.set('Content-Type', 'application/json')
    const response = await request(`${base}/features/${encodeURIComponent(id)}${action}`, {
      method, headers, body: body === undefined ? undefined : JSON.stringify(body),
    })
    if (response.status === 200 && response.headers.get('Idempotent-Replayed') !== 'true') {
      return { kind: 'completed', resource: await response.json() as Feature }
    }
    if (response.status !== 202 && response.status !== 200) throw new Error('变更请求返回未知状态')
    return { kind: 'accepted', location: operationPath(response.headers.get('Location')), instanceId: response.headers.get('X-Instance-Id') }
  }

  return {
    features: (signal?: AbortSignal) => get<{ catalog_revision?: number; features: Feature[] }>(base + '/features', signal),
    feature: (id: string, signal?: AbortSignal) => get<Feature>(`${base}/features/${encodeURIComponent(id)}`, signal),
    enableFeature: (id: string, config?: Record<string, unknown>, key?: string) =>
      featureChange(id, ':enable', 'POST', config === undefined ? {} : { config }, key ? { 'Idempotency-Key': key } : undefined),
    disableFeature: (id: string, key?: string) =>
      featureChange(id, ':disable', 'POST', undefined, key ? { 'Idempotency-Key': key } : undefined),
    patchFeature: (id: string, revision: number, config: Record<string, unknown>, force = false, key?: string) =>
      featureChange(id, force ? '?force=1' : '', 'PATCH', { config, revision }, {
        'If-Match': force ? '*' : `"rev-${revision}"`, ...(key ? { 'Idempotency-Key': key } : {}),
      }),
    health: (signal?: AbortSignal) => get<Health>(base + '/health', signal),
    plugins: (signal?: AbortSignal) => get<{ plugins: Plugin[] }>(base + '/plugins', signal),
    plugin: (id: string, version: string, signal?: AbortSignal) =>
      get<Plugin>(`${base}/plugins/${encodeURIComponent(id)}?version=${encodeURIComponent(version)}`, signal),
    instances: (signal?: AbortSignal) => get<{ instances: Instance[] }>(base + '/instances', signal),
    instance: (id: string, signal?: AbortSignal) => get<Instance>(`${base}/instances/${encodeURIComponent(id)}`, signal),
    operation: (location: string, signal?: AbortSignal) => get<Operation>(operationPath(location), signal),
    metrics: (query: URLSearchParams, signal?: AbortSignal) => get<MetricsResponse>(`${base}/metrics?${query}`, signal),
    pluginAction: (plugin: Pick<Plugin, 'id' | 'version'>, action: 'load' | 'unload') =>
      change(`/plugins/${encodeURIComponent(plugin.id)}:${action}`, 'POST', { version: plugin.version }),
    create: (pluginId: string, config: Record<string, unknown>, state: 'running' | 'paused' = 'running') =>
      change('/instances', 'POST', { plugin_id: pluginId, config, desired_state: state }),
    remove: (id: string) => change(`/instances/${encodeURIComponent(id)}`, 'DELETE'),
    patch: (id: string, revision: number, changes: { config?: Record<string, unknown>; desired_state?: 'running' | 'paused' }, force = false) =>
      change(`/instances/${encodeURIComponent(id)}${force ? '?force=1' : ''}`, 'PATCH', { ...changes, revision }, {
        'If-Match': force ? '*' : `"rev-${revision}"`,
      }),
  }
}

// crypto.randomUUID is available on secure origins. getRandomValues also works on plain HTTP.
export function randomId() {
  const bytes = crypto.getRandomValues(new Uint8Array(16))
  bytes[6] = (bytes[6] & 15) | 64
  bytes[8] = (bytes[8] & 63) | 128
  const hex = [...bytes].map((byte) => byte.toString(16).padStart(2, '0')).join('')
  return [hex.slice(0, 8), hex.slice(8, 12), hex.slice(12, 16), hex.slice(16, 20), hex.slice(20)].join('-')
}
