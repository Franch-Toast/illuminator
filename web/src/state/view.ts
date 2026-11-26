import { create } from 'zustand'
import type { Instance, Plugin } from '../api/types'
import type { Message, SeriesEntry } from '../ws/protocol'

export type Connection = 'connecting' | 'connected' | 'reconnecting' | 'disconnected'
export type StreamEvent = Extract<Message, { type: 'event' }>
export const pluginKey = (plugin: Pick<Plugin, 'id' | 'version' | 'abi_major'>) =>
  JSON.stringify([plugin.id, plugin.abi_major, plugin.version])

export const instanceStatus: Record<Instance['state'], [string, string]> = {
  running: ['运行中', 'ok'], paused: ['已暂停', 'warning'], failed: ['失败', 'error'],
  stalled: ['等待调度', 'warning'], creating: ['正在创建', 'info'], removed: ['已移除', 'muted'],
}

interface View {
  connection: Connection
  streamError: string
  dictionary: Map<number, SeriesEntry>
  catalog: Plugin[]
  instances: Instance[]
  selection: string
  range: number
  theme: 'dark' | 'light'
  events: StreamEvent[]
}

export const useView = create<View>(() => ({
  connection: 'connecting',
  streamError: '',
  dictionary: new Map(),
  catalog: [],
  instances: [],
  selection: '',
  range: 600,
  theme: 'dark',
  events: [],
}))

export function streamId(instance: Instance): number | undefined {
  const id = instance.stream_id ?? (/^\d+$/.test(instance.id) ? Number(instance.id) : undefined)
  return id !== undefined && Number.isInteger(id) && id > 0 && id <= 0xffffffff ? id : undefined
}
