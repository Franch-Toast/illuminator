import { afterEach, expect, it, vi } from 'vitest'
import { StreamClient, type Transport } from '../ws/client'
import { decodeFrame, decodeSubscribe, encodeFrame, encodeHeartbeat, encodeResync, Frame, parseHeader } from '../ws/protocol'
import type { WorkerInput, WorkerOutput } from '../workers/decode.worker'
import { Sequence } from '../ws/sequence'
import { aligned } from '../panels/model'

vi.mock('../state/view', () => {
  const state = { dictionary: new Map(), events: [] }
  return { useView: { getState: () => state, setState: (update: object | ((previous: object) => object)) =>
    Object.assign(state, typeof update === 'function' ? update(state) : update) } }
})

afterEach(() => vi.unstubAllGlobals())

it('distinguishes the missing sequence from stale frames and continues after RESYNC', () => {
  const sequence = new Sequence()
  expect(sequence.observe(0)).toEqual({ kind: 'next' })
  expect(sequence.observe(3)).toEqual({ kind: 'gap', lastGood: 0n })
  expect(sequence.observe(1)).toEqual({ kind: 'stale' })
  expect(sequence.observe(4)).toEqual({ kind: 'next' })
  sequence.resync(0n, 4)
  expect(sequence.observe(5)).toEqual({ kind: 'next' })
})

it('sends a RESYNC and resubscribes when the server sequence skips, then resubscribes after server RESYNC', () => {
  class DecodeWorker {
    onmessage: ((event: { data: WorkerOutput }) => void) | null = null
    postMessage(data: WorkerInput) {
      if (data.kind === 'frame') {
        this.onmessage?.({ data: { kind: 'frame', header: data.header, generation: data.generation, message: decodeFrame(data.buffer) } })
      }
    }
    terminate() {}
  }
  vi.stubGlobal('Worker', DecodeWorker)
  const sent: ArrayBuffer[] = []
  const transport: Transport = {
    onopen: null, onmessage: null, onerror: null, onclose: null,
    send: (buffer) => sent.push(buffer), close: () => {},
  }
  const client = new StreamClient(() => transport, () => {})
  const receive = (data: ArrayBuffer) => transport.onmessage?.({ data })
  client.start()
  try {
    client.subscribe({ instanceIds: [11, 11], metrics: ['cpu', 'cpu'], cadence: 1000, maxPoints: 2000 })
    receive(encodeFrame(Frame.Hello, 0, 28, (view) => {
      view.setUint16(0, 1, true)
      view.setUint32(24, 5000, true)
    }))
    expect(sent).toHaveLength(0)
    receive(encodeFrame(Frame.Dict, 1, 4, () => {}))
    expect(decodeSubscribe(sent[0])).toMatchObject({ instanceIds: [11], metrics: ['cpu'], since: 0n })
    receive(encodeHeartbeat(Frame.Ping, 3, 12n))
    expect(sent.slice(1).map((frame) => parseHeader(frame).type)).toEqual([Frame.Resync, Frame.Subscribe, Frame.Pong])
    expect(decodeFrame(sent[1])).toMatchObject({ lastGood: 1n })
    expect(client.points.snapshot().gaps).toHaveLength(1)
    receive(encodeResync(4, 1n, 2, 1))
    expect(decodeSubscribe(sent.at(-1)!)).toMatchObject({ instanceIds: [11], since: 0n })
  } finally { client.stop() }
})

it('inserts a null sample to break lines at a known gap', () => {
  expect(aligned([{
    entry: { id: 1, type: 2, metric: 'cpu', labels: {}, unit: '', deleted: false },
    points: [{ time: 10, value: 2 }, { time: 14, value: 5 }],
  }], [{ from: 10, to: 14 }])).toEqual([[10, 12, 14], [2, null, 5]])
})
