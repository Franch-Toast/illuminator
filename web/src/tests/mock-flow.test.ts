import { expect, it, vi } from 'vitest'
import { createApi } from '../api/client'
import { mockFetch, mockTransport } from '../api/mock'
import { decodeFrame, Frame, parseHeader, type Message } from '../ws/protocol'

it('creates, pauses, resumes, reconfigures and removes an instance with WS state events', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout', 'setInterval', 'clearInterval'] })
  const api = createApi(mockFetch)
  const stream = mockTransport()
  const events: Extract<Message, { type: 'event' }>[] = []
  stream.onmessage = ({ data }) => {
    if (parseHeader(data).type === Frame.Event) {
      const event = decodeFrame(data)
      if (event.type === 'event') events.push(event)
    }
  }
  const finish = async (pending: { location: string }) => {
    await vi.advanceTimersByTimeAsync(850)
    expect((await api.operation(pending.location)).state).toBe('succeeded')
  }
  try {
    const pending = await api.create('cpu_proc', { interval_ms: 1000, mode: 'host' })
    const id = pending.instanceId!
    await finish(pending)
    const instance = await api.instance(id)
    expect(instance).toMatchObject({ id, state: 'running', applied_revision: 1 })
    await finish(await api.patch(id, 1, { desired_state: 'paused' }))
    expect((await api.instance(id)).state).toBe('paused')
    await finish(await api.patch(id, 2, { config: { interval_ms: 2200, mode: 'process' } }))
    await finish(await api.patch(id, 3, { desired_state: 'running' }))
    expect(await api.instance(id)).toMatchObject({
      state: 'running', applied_revision: 4, config: { interval_ms: 2200, mode: 'process' },
    })
    await finish(await api.remove(id))
    await expect(api.instance(id)).rejects.toMatchObject({ code: 'instance_not_found' })
    expect(events.filter(({ code, instanceId }) => code === 'instance_state' && instanceId === instance.stream_id)).toHaveLength(5)
  } finally {
    stream.close()
    vi.useRealTimers()
  }
})
