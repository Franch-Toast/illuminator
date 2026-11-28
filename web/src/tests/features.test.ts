import { afterEach, expect, it, vi } from 'vitest'
import { createApi } from '../api/client'
import { mockControl, mockFetch } from '../api/mock'
const api = createApi(mockFetch)
afterEach(() => { vi.useRealTimers(); mockControl.failNext = ''; mockControl.queueFull = false })

it('distinguishes a completed 200 Feature from an accepted 202 operation and reuses idempotency keys', async () => {
  vi.useFakeTimers()
  expect((await api.enableFeature('cpu_proc')).kind).toBe('completed')
  const first = await api.disableFeature('cpu_proc', 'disable-once')
  const replay = await api.disableFeature('cpu_proc', 'disable-once')
  expect(first.kind).toBe('accepted')
  expect(replay).toEqual(first)
  await expect(api.enableFeature('cpu_proc', {}, 'disable-once')).rejects.toMatchObject({ problem: { status: 409 } })
  await vi.advanceTimersByTimeAsync(850)
  expect((await api.disableFeature('cpu_proc')).kind).toBe('completed')
  const enable = await api.enableFeature('cpu_proc')
  expect(enable.kind).toBe('accepted')
  await vi.advanceTimersByTimeAsync(850)
  expect(await api.feature('cpu_proc')).toMatchObject({ state: 'enabled', instances: [{ state: 'running' }] })
})

it('keeps actual state after failed disable, handles revision, validation, permission and queue errors', async () => {
  vi.useFakeTimers()
  const before = await api.feature('cpu_proc')
  await expect(api.patchFeature('cpu_proc', before.revision - 1, before.config)).rejects.toMatchObject({ problem: { status: 412 } })
  await expect(api.patchFeature('cpu_proc', before.revision, { interval_ms: 5 })).rejects.toMatchObject({ problem: { status: 422 } })
  await expect(api.enableFeature('cpu_ebpf')).rejects.toMatchObject({ code: 'permission_required', problem: { status: 409 } })
  mockControl.queueFull = true
  await expect(api.disableFeature('cpu_proc')).rejects.toMatchObject({ problem: { status: 429 } })
  mockControl.queueFull = false
  mockControl.failNext = 'disable'
  const change = await api.disableFeature('cpu_proc')
  if (change.kind !== 'accepted') throw Error('expected operation')
  await expect(api.disableFeature('cpu_proc')).rejects.toMatchObject({ problem: { status: 409 } })
  await vi.advanceTimersByTimeAsync(850)
  expect((await api.operation(change.location)).state).toBe('failed')
  expect(await api.feature('cpu_proc')).toMatchObject({ state: 'enabled', desired_enabled: false, instances: [{ state: 'running' }] })
})

it('reports a failed enable without fabricating an instance and permits a fresh retry', async () => {
  vi.useFakeTimers()
  await api.disableFeature('cpu_proc')
  await vi.advanceTimersByTimeAsync(850)
  mockControl.failNext = 'enable'
  const change = await api.enableFeature('cpu_proc', undefined, 'failing-enable')
  if (change.kind !== 'accepted') throw Error('expected accepted')
  await vi.advanceTimersByTimeAsync(850)
  expect((await api.operation(change.location)).state).toBe('failed')
  expect(await api.feature('cpu_proc')).toMatchObject({ state: 'failed', instances: [], desired_enabled: true })
  expect(await api.enableFeature('cpu_proc', undefined, 'failing-enable')).toEqual(change)
  const retry = await api.enableFeature('cpu_proc')
  expect(retry.kind).toBe('accepted')
  await vi.advanceTimersByTimeAsync(850)
  expect(await api.feature('cpu_proc')).toMatchObject({ state: 'enabled', instances: [{ state: 'running' }] })
})
