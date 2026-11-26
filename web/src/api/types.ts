export type PluginState = 'available' | 'loaded' | 'incompatible' | 'failed'
export type InstanceState = 'running' | 'paused' | 'failed' | 'stalled' | 'creating' | 'removed'
export type OperationState = 'pending' | 'running' | 'succeeded' | 'failed' | 'cancelled'

export interface PanelQuery {
  metric: string
  labels?: Record<string, string>
  group_by?: string[]
}

export interface PanelSpec {
  id: string
  type: string
  title: string
  span: number
  unit?: string
  query: PanelQuery
  options?: Record<string, unknown>
}

export interface UiSchema {
  version: number
  title: string
  panels: PanelSpec[]
  config_form?: 'auto' | Record<string, unknown>
  order?: number
}

export interface ConfigSchema {
  type: 'object'
  properties: Record<string, SchemaProperty>
  required?: string[]
  additionalProperties?: boolean
  [key: string]: unknown
}

export interface SchemaProperty {
  type?: 'string' | 'number' | 'integer' | 'boolean' | 'array' | 'object'
  const?: string | number | boolean
  oneOf?: SchemaProperty[]
  pattern?: string
  minLength?: number
  maxLength?: number
  required?: string[]
  additionalProperties?: boolean
  title?: string
  description?: string
  default?: unknown
  minimum?: number
  maximum?: number
  multipleOf?: number
  minItems?: number
  maxItems?: number
  enum?: Array<string | number | boolean>
  items?: SchemaProperty
  properties?: Record<string, SchemaProperty>
}

export interface Plugin {
  id: string
  version: string
  display_name?: string
  kind: string
  capabilities: string[] | number
  state: PluginState
  abi_major: number
  abi_minor: number
  load_error?: string
  path?: string
  mtime?: string
  update_available?: boolean
  config_schema?: unknown
  metric_schema?: unknown
  ui_schema?: unknown
  instances?: Instance[]
  file_missing?: boolean
  auto_create?: boolean
}

export interface InstanceStats {
  step_us_ewma: number
  step_overruns: number
  dropped_samples: number
  dropped_data_frames: number
  series_count: number
  stalled_count: number
}

export interface Instance {
  id: string
  plugin_id: string
  stream_id?: number
  version: string
  state: InstanceState
  desired_state: 'running' | 'paused'
  applied_revision: number
  desired_revision: number
  priority: number
  band?: string
  config: Record<string, unknown>
  config_schema?: unknown
  ui_schema?: unknown
  stats: InstanceStats
}

export interface Operation {
  id: string
  kind: string
  target: string
  state: OperationState
  from_rev?: number
  to_rev?: number
  error?: { code: string; message: string }
  created_at: string
  started_at?: string
  finished_at?: string
}

export interface Health {
  status: 'ok' | 'degraded' | 'shutting_down'
  version: string
  uptime_s: number
  instances: { running: number; paused: number; failed: number }
  ws_clients: number
}

export interface ProblemDetails {
  type?: string
  title?: string
  status: number
  detail?: string
  errors?: Array<{ path: string; message: string }>
  current_revision?: number
  diff?: Record<string, unknown>
}

export interface MetricPoint {
  t: number
  min: number
  max: number
  avg: number
  last: number
  count: number
}

export interface MetricSeries {
  series_id: number
  instance: string
  metric: string
  labels: Record<string, string>
  unit?: string
  type: string
  points: MetricPoint[]
}

export interface MetricsResponse { series: MetricSeries[] }
