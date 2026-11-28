import { afterEach, expect, it, vi } from 'vitest'
import { StreamClient, type Transport } from '../ws/client'
import { decodeFrame, decodeSubscribe, encodeFrame, encodeHeartbeat, encodeResync, Frame, parseHeader } from '../ws/protocol'
import type { WorkerInput, WorkerOutput } from '../workers/decode.worker'
import { Sequence } from '../ws/sequence'
import { aligned } from '../panels/model'
import { useView } from '../state/view'
afterEach(() => { vi.unstubAllGlobals(); vi.useRealTimers() })
class DecodeWorker {
  onmessage: ((event: { data: WorkerOutput }) => void) | null = null
  postMessage(data: WorkerInput) {
    if (data.kind === 'frame') {
      try { this.onmessage?.({ data: { kind: 'frame', header: data.header, generation: data.generation, message: decodeFrame(data.buffer) } }) }
      catch (e) { this.onmessage?.({ data: { kind: 'error', generation: data.generation, error: String(e), terminal: true } }) }
    }
  }
  terminate() {}
}
function setup() {
  vi.stubGlobal('Worker', DecodeWorker)
  const sent: ArrayBuffer[] = []
  const transport: Transport = { onopen: null, onmessage: null, onerror: null, onclose: null, send: (buffer) => sent.push(buffer), close: vi.fn() }
  const factory = vi.fn(() => transport)
  const event = vi.fn()
  const client = new StreamClient(factory, event)
  client.start()
  const receive = (data: ArrayBuffer) => transport.onmessage?.({ data })
  return { sent, transport, client, receive, factory, event }
}
const hello = (seq = 0, version = 2, headerVersion = 2) => encodeFrame(Frame.Hello, seq, 28, (v) => {
  v.setUint16(0, version, true); v.setBigUint64(12, 1_800_000_000_000_000_000n, true); v.setUint32(24, 5000, true)
}, 0, headerVersion)
const dict = (seq: number, more = false) => encodeFrame(Frame.Dict, seq, 4, () => {}, more ? 2 : 0)

it('distinguishes missing sequence from stale frames', () => {
  const sequence = new Sequence()
  expect(sequence.observe(0)).toEqual({ kind: 'next' })
  expect(sequence.observe(3)).toEqual({ kind: 'gap', lastGood: 0n })
  expect(sequence.observe(1)).toEqual({ kind: 'stale' })
  sequence.resync(0n, 4)
  expect(sequence.observe(5)).toEqual({ kind: 'next' })
})
it('waits for full DICT including empty terminator after handshake and every RESYNC', () => {
  const { client, receive, sent } = setup()
  try {
    client.subscriptions.set('cpu', { instanceIds: [11, 11], metrics: ['cpu', 'cpu'], cadence: 1000, maxPoints: 2000, historySeconds: 60 })
    receive(hello()); receive(dict(1, true))
    expect(sent).toHaveLength(0)
    receive(dict(2))
    expect(decodeSubscribe(sent[0])).toMatchObject({ instanceIds: [11], metrics: ['cpu'] })
    expect(decodeSubscribe(sent[0]).since).toBeGreaterThan(1_700_000_000_000_000_000n)
    receive(encodeHeartbeat(Frame.Ping, 4, 12n))
    expect(sent.slice(1).map((frame) => parseHeader(frame).type)).toEqual([Frame.Resync, Frame.Pong])
    expect(client.dictionaryReady).toBe(false)
    receive(encodeResync(5, 2n)); expect(sent).toHaveLength(3)
    receive(dict(6, true)); expect(sent).toHaveLength(3)
    receive(dict(7)); expect(sent).toHaveLength(4)
    expect(client.points.snapshot().gaps.length).toBeGreaterThan(0)
  } finally { client.stop() }
})
it.each([[1, 1], [1, 2], [2, 1], [3, 3]])('stops retries for header/HELLO versions %s/%s', (version, header) => {
  vi.useFakeTimers()
  const { client, receive, factory, transport } = setup()
  receive(hello(0, version, header))
  expect(useView.getState().connection).toBe('protocol_incompatible')
  expect(transport.close).toHaveBeenCalled()
  vi.advanceTimersByTime(30000)
  expect(factory).toHaveBeenCalledTimes(1)
  client.stop()
})
it('retries transport failure and reports a full resource refresh after reconnect', () => {
  vi.useFakeTimers()
  const { client, receive, factory, transport, event } = setup()
  receive(hello()); receive(dict(1))
  transport.onclose?.(); vi.advanceTimersByTime(500)
  expect(factory).toHaveBeenCalledTimes(2)
  receive(hello()); receive(dict(1))
  expect(event).toHaveBeenCalledWith('reconnected')
  client.stop()
})
it('inserts a null sample to break a line at known gaps', () => {
  expect(aligned([{ entry: { id: 1, instanceId: 1, type: 2, metric: 'cpu', labels: {}, unit: '', deleted: false }, points: [{ time: 10, value: 2 }, { time: 14, value: 5 }] }], [{ from: 10, to: 14 }])).toEqual([[10, 12, 14], [2, null, 5]])
})
