import helloHex from './fixtures/ws-v2-hello.hex?raw'
import { describe, expect, it } from 'vitest'
import {
  decodeFrame, decodeSubscribe, encodeFrame, encodeHeartbeat, encodeSubscribe, Frame, parseHeader, ValueType, type SeriesEntry,
} from '../ws/protocol'

function batch(type = ValueType.Gauge as number, absolute = false) {
  const tsBytes = absolute ? 16 : 8
  const chunkBytes = 16 + tsBytes + 16
  return encodeFrame(Frame.Data, 8, 32 + chunkBytes, (view) => {
    view.setUint32(0, 0x31424c49, true)
    view.setUint16(4, 1, true)
    view.setUint16(6, 1, true)
    view.setUint32(8, 1, true)
    view.setUint32(12, chunkBytes, true)
    view.setBigUint64(16, 5_000_000_000n, true)
    view.setUint32(32, 12, true)
    view.setUint32(36, 2, true)
    view.setUint32(40, chunkBytes, true)
    view.setUint8(44, Number(absolute))
    view.setUint8(45, type)
    if (absolute) {
      view.setBigUint64(48, 5_000_000_000n, true)
      view.setBigUint64(56, 5_100_000_000n, true)
    } else {
      view.setUint32(52, 100_000, true)
    }
    if (type === ValueType.Gauge) {
      view.setFloat64(48 + tsBytes, 1.5, true)
      view.setFloat64(56 + tsBytes, 3.25, true)
    } else {
      view.setBigUint64(48 + tsBytes, 10n, true)
      view.setBigUint64(56 + tsBytes, 45n, true)
    }
  }, 1)
}

describe('binary stream', () => {
  it('decodes the same HELLO bytes verified by the C++ encoder test', () => {
    const bytes = Uint8Array.from(helloHex.trim().match(/../g)!, (pair) => Number.parseInt(pair, 16))
    const header = parseHeader(bytes.buffer)
    expect(header).toEqual({ version: 2, type: Frame.Hello, seq: 1, flags: 0 })
    expect(decodeFrame(bytes.buffer, header)).toMatchObject({
      type: 'hello',
      session: 0x1122334455667788n,
      time: 0x8877665544332211n,
    })
  })

  it('checks the 16-byte header and exact payload length', () => {
    const buffer = encodeHeartbeat(Frame.Ping, 9, 123n)
    expect(parseHeader(buffer)).toEqual({ version: 2, type: 5, seq: 9, flags: 0 })
    expect(decodeFrame(buffer)).toEqual({ type: 'ping', time: 123n })
    expect(() => parseHeader(buffer.slice(0, 15))).toThrow(/帧头不完整/)
    expect(() => parseHeader(buffer.slice(0, -1))).toThrow(/负载长度/)
  })

  it('reads delta-gauge and absolute-counter vectors', () => {
    const gauge = decodeFrame(batch())
    const counter = decodeFrame(batch(ValueType.Counter, true))
    if (gauge.type !== 'data' || counter.type !== 'data') throw new Error('expected DATA')
    expect(gauge.flags).toBe(1)
    expect([...gauge.chunks[0].timestamps]).toEqual([5, 5.1])
    expect([...gauge.chunks[0].values]).toEqual([1.5, 3.25])
    expect([...counter.chunks[0].timestamps]).toEqual([5, 5.1])
    expect([...counter.chunks[0].values]).toEqual([10, 45])
    expect(counter.chunks[0].lastNs).toBe(5_100_000_000n)
  })

  it('rejects truncated chunks and missing dictionary entries', () => {
    const malformed = batch()
    new DataView(malformed).setUint32(16 + 36, 100000, true)
    expect(() => decodeFrame(malformed)).toThrow(/时间数组越界/)
    expect(() => decodeFrame(batch(), undefined, new Map())).toThrow(/未知或类型不匹配/)
    const series: SeriesEntry = { id: 12, type: ValueType.Gauge, metric: 'cpu', unit: 'percent', deleted: false, labels: {} }
    expect(decodeFrame(batch(), undefined, new Map([[12, series]])).type).toBe('data')
  })

  it('serializes deduplicable subscription sets and clamps cadence', () => {
    const request = { instanceIds: [1, 42], metrics: ['cpu.usage', '温度'], cadence: 55, maxPoints: 2000, since: 12_345n }
    expect(decodeSubscribe(encodeSubscribe(6, request))).toEqual({ ...request, cadence: 100 })
  })
})

it('decodes mock HELLO, DICT and DATA using the production frame reader', async () => {
  const { mockTransport } = await import('../api/mock')
  const transport = mockTransport()
  const frames: ArrayBuffer[] = []
  transport.onmessage = ({ data }) => frames.push(data)
  try {
    await new Promise<void>((resolve) => queueMicrotask(() => queueMicrotask(resolve)))
    expect(frames.map(parseHeader)).toMatchObject([
      { type: Frame.Hello, seq: 1 },
      { type: Frame.Dict, seq: 2 },
      { type: Frame.Dict, seq: 3 },
    ])
    const hello = decodeFrame(frames[0])
    const dictionary = decodeFrame(frames[1])
    if (hello.type !== 'hello' || dictionary.type !== 'dict') throw new Error('expected HELLO and DICT')
    transport.send(encodeSubscribe(1, { instanceIds: [1], metrics: ['cpu.usage'], cadence: 1000, maxPoints: 2000, since: hello.time - 10_000_000_000n }))
    await new Promise<void>((resolve) => queueMicrotask(resolve))
    const data = decodeFrame(frames[3], undefined, new Map(dictionary.entries.map((entry) => [entry.id, entry])))
    if (data.type !== 'data') throw new Error('expected DATA')
    expect(data.chunks).toHaveLength(9)
    expect(data.chunks[0].values.length).toBeGreaterThanOrEqual(10)
  } finally { transport.close() }
})
