import { create } from 'zustand'
import type { InstanceDisplayState, Instance } from '../api/types'
import type { Message } from '../ws/protocol'

export type Connection = 'connecting' | 'connected' | 'reconnecting' | 'disconnected' | 'protocol_incompatible'
export type StreamEvent = Extract<Message, { type: 'event' }>
export const instanceStatus: Record<InstanceDisplayState, [string, string]> = {
  discovered: ['已发现', 'muted'], loaded: ['已加载', 'info'], created: ['已创建', 'info'], configured: ['已配置', 'info'],
  stopping: ['停止中', 'warning'], stopped: ['已停止', 'muted'],
  running: ['运行中', 'ok'], paused: ['已暂停', 'warning'], failed: ['失败', 'error'],
  stalled: ['等待调度', 'warning'], creating: ['正在创建', 'info'], removed: ['已移除', 'muted'],
}

interface View {
  connection: Connection
  streamError: string
  selection: string
  range: number
  theme: 'dark' | 'light'
}

export const useView = create<View>(() => ({
  connection: 'connecting',
  streamError: '',
  selection: '',
  range: 600,
  theme: 'dark',
}))

export function streamId(instance: Instance): number | undefined {
  const id = instance.stream_id ?? (/^\d+$/.test(instance.id) ? Number(instance.id) : undefined)
  return id !== undefined && Number.isInteger(id) && id > 0 && id <= 0xffffffff ? id : undefined
}
