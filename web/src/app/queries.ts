import { QueryClient, queryOptions } from '@tanstack/react-query'
import { createApi, type PendingOperation } from '../api/client'
import type { Operation, Plugin } from '../api/types'
import { StreamClient, webSocketTransport } from '../ws/client'

export const mock = import.meta.env.VITE_MOCK === '1'
const mockBackend = import.meta.env.VITE_MOCK === '1' ? await import('../api/mock') : undefined
export const api = createApi(mockBackend?.mockFetch)

export const queryClient = new QueryClient({
  defaultOptions: { queries: { staleTime: 15_000, retry: 1 } },
})

export const catalogQuery = queryOptions({ queryKey: ['catalog'], queryFn: ({ signal }) => api.plugins(signal) })
export const instancesQuery = queryOptions({ queryKey: ['instances'], queryFn: ({ signal }) => api.instances(signal) })
export const healthQuery = queryOptions({
  queryKey: ['health'], queryFn: ({ signal }) => api.health(signal), refetchInterval: 5000,
})

export const pluginQuery = (plugin: Pick<Plugin, 'id' | 'version'>) => queryOptions({
  queryKey: ['plugin', plugin.id, plugin.version],
  queryFn: ({ signal }) => api.plugin(plugin.id, plugin.version, signal),
})

export const instanceQuery = (id: string) => queryOptions({
  queryKey: ['instance', id],
  queryFn: ({ signal }) => api.instance(id, signal),
})

export const operationQuery = (location: string) => queryOptions({
  queryKey: ['operation', location],
  queryFn: ({ signal }) => api.operation(location, signal),
  staleTime: 0,
})

export function invalidateResources() {
  return Promise.all(['catalog', 'instances', 'instance', 'health', 'plugin'].map((key) =>
    queryClient.invalidateQueries({ queryKey: [key] }),
  ))
}

export const stream = new StreamClient(mockBackend?.mockTransport ?? webSocketTransport, (code) => {
  if (code === 'operation_updated') {
    void queryClient.invalidateQueries({ queryKey: ['operation'] })
  }
  if (/^(catalog|plugin|instance)([._-]|$)/.test(code)) void invalidateResources()
})

export class OperationError extends Error {
  constructor(operation: Operation) {
    super(operation.error ? `${operation.error.code} · ${operation.error.message}` :
      operation.state === 'cancelled' ? '操作已取消' : '操作失败')
  }
}

export async function waitForOperation(
  pending: PendingOperation, progress: (operation: Operation) => void,
) {
  const deadline = Date.now() + 60_000
  while (Date.now() < deadline) {
    const operation = await queryClient.fetchQuery(operationQuery(pending.location))
    progress(operation)
    if (operation.state === 'succeeded') return operation
    if (operation.state === 'failed' || operation.state === 'cancelled') throw new OperationError(operation)
    await new Promise<void>((resolve) => setTimeout(resolve, 500))
  }
  throw new Error('等待操作完成超时，可刷新状态后重试')
}
