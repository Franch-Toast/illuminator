import { expect, it, vi } from 'vitest'
import { createApi, responseError } from '../api/client'
import { mockFetch } from '../api/mock'

it('maps problem type URI and keeps revision, diff and field details', async () => {
  const error = await responseError(Response.json({
    type: 'https://illuminator.local/problems/revision_conflict',
    current_revision: 9, diff: { cadence: 100 }, errors: [{ path: '/cadence', message: 'too low' }],
  }, { status: 409 }))
  expect(error).toMatchObject({ code: 'revision_conflict', revisionConflict: true, problem: { current_revision: 9, diff: { cadence: 100 } } })
  expect(error.message).toBe('配置已被他人修改')
  expect((await responseError(new Response('upstream error', { status: 503 }))).message).toContain('503')
})

it('sends revision headers and follows a 202 Location', async () => {
  const fetcher = vi.fn(async (_path: string, _request?: RequestInit) => new Response(null, {
    status: 202, headers: { Location: '/api/v1/operations/44' },
  }))
  const pending = await createApi(fetcher).patch('cpu/1', 7, { config: { interval: 1000 } })
  const [path, request] = fetcher.mock.calls[0]
  expect(path).toBe('/api/v1/instances/cpu%2F1')
  expect(new Headers(request?.headers).get('If-Match')).toBe('"rev-7"')
  expect(new Headers(request?.headers).get('Idempotency-Key')).toMatch(/^[a-f0-9-]{36}$/)
  expect(JSON.parse(String(request?.body))).toEqual({ revision: 7, config: { interval: 1000 } })
  expect(pending.location).toBe('/api/v1/operations/44')
})

it('preserves a stale revision as a recoverable REST error in mock mode', async () => {
  const api = createApi(mockFetch)
  await expect(api.patch('cpu0', 6, { config: { interval_ms: 2000 } })).rejects.toMatchObject({
    revisionConflict: true, problem: { status: 412, current_revision: 7 },
  })
})

it('runs the mock 202 operation lifecycle and updates the REST catalog', async () => {
  vi.useFakeTimers()
  const api = createApi(mockFetch)
  try {
    const pending = await api.pluginAction({ id: 'cpu_ebpf', version: '0.4.0' }, 'load')
    expect((await api.operation(pending.location)).state).toBe('pending')
    await vi.advanceTimersByTimeAsync(200)
    expect((await api.operation(pending.location)).state).toBe('running')
    await vi.advanceTimersByTimeAsync(650)
    expect((await api.operation(pending.location)).state).toBe('succeeded')
    expect((await api.plugin('cpu_ebpf', '0.4.0')).state).toBe('loaded')
  } finally { vi.useRealTimers() }
})

it('follows the original operation on an idempotent feature replay', async () => {
  const fetcher = vi.fn(async (path: string, _request?: RequestInit) =>
    path.endsWith(':enable') ? Response.json({ id: 'op-1', state: 'pending' }, {
      headers: { Location: '/api/v1/operations/op-1', 'Idempotent-Replayed': 'true' },
    }) : Response.json({ id: 'op-1', state: 'succeeded' }),
  )
  const api = createApi(fetcher)
  const result = await api.enableFeature('cpu_proc', {}, 'same-operation')
  expect(result).toMatchObject({ kind: 'accepted', location: '/api/v1/operations/op-1' })
  if (result.kind !== 'accepted') throw new Error('expected operation replay')
  expect((await api.operation(result.location)).state).toBe('succeeded')
  expect(fetcher.mock.calls[1][1]?.cache).toBe('no-store')
})
