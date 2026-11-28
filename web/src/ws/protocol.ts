export const Frame = {
  Hello: 1, Dict: 2, Data: 3, Event: 4,
  Ping: 5, Pong: 6, Subscribe: 7, Resync: 8,
} as const

export const ValueType = { Counter: 1, Gauge: 2, Histogram: 3, Event: 4, Profile: 5 } as const

export const PROTOCOL_VERSION = 2
export const FIRST_FRAME_SEQUENCE = 1
export class ProtocolError extends Error { readonly code = 'protocol_incompatible' }
export interface Header { version: number; type: number; seq: number; flags: number }
export interface Subscription { instanceIds: number[]; metrics: string[]; cadence: number; maxPoints: number; since: bigint }
export interface SeriesEntry { instanceId?: number; id: number; type: number; metric: string; unit: string; labels: Record<string, string>; deleted: boolean }
export interface Chunk {
  id: number
  timestamps: Float64Array
  values: Float64Array
  lastNs: bigint
  bucketCount?: number
}

export type Message =
  | { type: 'hello'; version: number; session: bigint; time: bigint; capabilities: number; heartbeat: number }
  | { type: 'dict'; entries: SeriesEntry[]; more: boolean }
  | { type: 'data'; chunks: Chunk[]; flags: number }
  | { type: 'event'; severity: number; instanceId: number; time: bigint; code: string; message: string }
  | { type: 'ping' | 'pong'; time: bigint }
  | { type: 'resync'; reason: number; lastGood: bigint; dropped: number }

const HEADER_SIZE = 16
const BATCH_SIZE = 32
const CHUNK_SIZE = 16
const encoder = new TextEncoder()
const decoder = new TextDecoder('utf-8', { fatal: true })
const align8 = (size: number) => Math.ceil(size / 8) * 8

function check(condition: unknown, message: string): asserts condition {
  if (!condition) throw new Error(message)
}

export function parseHeader(buffer: ArrayBuffer): Header {
  check(buffer.byteLength >= HEADER_SIZE, '帧头不完整')
  const view = new DataView(buffer)
  check(view.getUint16(0, true) === 0x4c49, '无效的 IL 帧头')
  const version = view.getUint8(2)
  if (version !== 1 && version !== 2) throw new ProtocolError('protocol_incompatible：未知协议版本，请刷新前端')
  const type = view.getUint8(3)
  const flags = view.getUint32(12, true)
  check(type >= Frame.Hello && type <= Frame.Resync, '未知帧类型')
  check(view.getUint32(8, true) === buffer.byteLength - HEADER_SIZE, '负载长度不匹配')
  check(type === Frame.Data ? (flags & ~7) === 0 : type === Frame.Dict && version === 2 ? (flags & ~2) === 0 : flags === 0, '无效的帧标记')
  return { version, type, seq: view.getUint32(4, true), flags }
}

class Reader {
  private offset = 0
  constructor(private readonly view: DataView) {}
  private take(bytes: number) {
    const start = this.offset
    check(start + bytes <= this.view.byteLength, '帧负载不完整')
    this.offset += bytes
    return start
  }
  u8() { return this.view.getUint8(this.take(1)) }
  u16() { return this.view.getUint16(this.take(2), true) }
  u32() { return this.view.getUint32(this.take(4), true) }
  u64() { return this.view.getBigUint64(this.take(8), true) }
  str() {
    const size = this.u16()
    return decoder.decode(new Uint8Array(this.view.buffer, this.view.byteOffset + this.take(size), size))
  }
  skip(bytes: number) { this.take(bytes) }
  get remaining() { return this.view.byteLength - this.offset }
  end() { check(this.remaining === 0, '帧负载含多余字节') }
}

export function decodeFrame(buffer: ArrayBuffer, header = parseHeader(buffer), dictionary?: ReadonlyMap<number, SeriesEntry>): Message {
  const payload = new DataView(buffer, HEADER_SIZE)
  const reader = new Reader(payload)
  let message: Message
  switch (header.type) {
    case Frame.Hello: {
      const version = reader.u16()
      if (version !== header.version || (version !== 1 && version !== 2)) throw new ProtocolError('protocol_incompatible：帧头与 HELLO 版本不一致')
      check(reader.u16() === 0, 'HELLO 保留字段无效')
      message = { type: 'hello', version, session: reader.u64(), time: reader.u64(), capabilities: reader.u32(), heartbeat: reader.u32() }
      break
    }
    case Frame.Dict: {
      check(payload.byteLength <= 4 * 1024 * 1024, '字典帧超过 4 MiB')
      const count = reader.u32()
      check(count <= reader.remaining / (header.version === 2 ? 16 : 12), '字典条目数超出负载')
      const entries: SeriesEntry[] = []
      let more = header.version === 2 && (header.flags & 2) !== 0
      for (let i = 0; i < count; i++) {
        const id = reader.u32()
        const instanceId = header.version === 2 ? reader.u32() : undefined
        const type = reader.u8()
        const flags = reader.u8()
        const metric = reader.str()
        const unit = reader.str()
        const count = reader.u16()
        check(count <= 16, '字典标签数超出上限')
        const labels: [string, string][] = []
        for (let label = 0; label < count; label++) labels.push([reader.str(), reader.str()])
        entries.push({ id, ...(instanceId === undefined ? {} : { instanceId }), type, metric, unit, labels: Object.fromEntries(labels), deleted: (flags & 1) !== 0 })
        if (header.version === 1) more ||= (flags & 2) !== 0
      }
      message = { type: 'dict', entries, more }
      break
    }
    case Frame.Data:
      return { type: 'data', chunks: decodeBatch(payload, dictionary), flags: header.flags }
    case Frame.Event: {
      const severity = reader.u8()
      reader.skip(3)
      message = { type: 'event', severity, instanceId: reader.u32(), time: reader.u64(), code: reader.str(), message: reader.str() }
      break
    }
    case Frame.Ping:
    case Frame.Pong:
      message = { type: header.type === Frame.Ping ? 'ping' : 'pong', time: reader.u64() }
      break
    case Frame.Resync:
      message = { type: 'resync', reason: reader.u32(), lastGood: reader.u64(), dropped: reader.u32() }
      break
    default:
      throw new Error('意外的服务端帧')
  }
  reader.end()
  return message
}

function decodeBatch(batch: DataView, dictionary?: ReadonlyMap<number, SeriesEntry>): Chunk[] {
  check(batch.byteLength >= BATCH_SIZE, 'BatchHeader 不完整')
  check(batch.getUint32(0, true) === 0x31424c49 && batch.getUint16(4, true) === 1, '无效的 BatchHeader')
  const chunks = batch.getUint32(8, true)
  const bytes = batch.getUint32(12, true)
  const base = batch.getBigUint64(16, true)
  check(bytes === batch.byteLength - BATCH_SIZE && chunks <= bytes / CHUNK_SIZE, 'Batch 长度不匹配')
  const result: Chunk[] = []
  let offset = BATCH_SIZE
  for (let i = 0; i < chunks; i++) {
    check(offset + CHUNK_SIZE <= batch.byteLength, 'ChunkHeader 不完整')
    const id = batch.getUint32(offset, true)
    const count = batch.getUint32(offset + 4, true)
    const size = batch.getUint32(offset + 8, true)
    const encoding = batch.getUint8(offset + 12)
    const type = batch.getUint8(offset + 13)
    check(count > 0 && size >= CHUNK_SIZE && size % 8 === 0 && offset + size <= batch.byteLength, '无效的 Chunk 长度')
    check(encoding === 0 || encoding === 1, '未知的时间编码')
    check(!dictionary || dictionary.get(id)?.type === type, 'DATA 引用了未知或类型不匹配的 series')
    const stride = encoding === 0 ? 4 : 8
    const tsStart = offset + CHUNK_SIZE
    const valueStart = tsStart + align8(count * stride)
    const valueBytes = offset + size - valueStart
    check(valueBytes >= 0, 'Chunk 时间数组越界')
    if (type === ValueType.Counter || type === ValueType.Gauge || type === ValueType.Histogram) {
      const bucketCount = type === ValueType.Histogram ? valueBytes / (count * 8) : 1
      check(Number.isInteger(bucketCount) && bucketCount > 0 && valueBytes === count * bucketCount * 8, 'Chunk 数据长度不匹配')
      const timestamps = new Float64Array(count)
      const values = new Float64Array(count * bucketCount)
      let lastNs = 0n
      for (let n = 0; n < count; n++) {
        const at = tsStart + n * stride
        const timestamp = encoding === 0 ? base + BigInt(batch.getUint32(at, true)) * 1000n : batch.getBigUint64(at, true)
        check(timestamp >= lastNs, 'Chunk 时间必须非递减')
        lastNs = timestamp
        timestamps[n] = Number(timestamp / 1000n) / 1e6
      }
      for (let n = 0; n < values.length; n++) {
        const at = valueStart + n * 8
        values[n] = type === ValueType.Gauge ? batch.getFloat64(at, true) : Number(batch.getBigUint64(at, true))
      }
      result.push({ id, timestamps, values, lastNs, bucketCount: type === ValueType.Histogram ? bucketCount : undefined })
    }
    offset += size
  }
  check(offset === batch.byteLength, 'Batch 存在多余字节')
  return result
}

export function encodeFrame(type: number, seq: number, size: number, write: (view: DataView) => void, flags = 0, version = PROTOCOL_VERSION) {
  const buffer = new ArrayBuffer(HEADER_SIZE + size)
  const header = new DataView(buffer)
  header.setUint16(0, 0x4c49, true)
  header.setUint8(2, version)
  header.setUint8(3, type)
  header.setUint32(4, seq, true)
  header.setUint32(8, size, true)
  header.setUint32(12, flags, true)
  write(new DataView(buffer, HEADER_SIZE))
  return buffer
}

export function encodeSubscribe(seq: number, subscription: Subscription) {
  const { instanceIds, cadence, maxPoints, since } = subscription
  const metrics = subscription.metrics.map((metric) => encoder.encode(metric))
  const bytes = 24 + instanceIds.length * 4 + metrics.reduce((sum, metric) => sum + 2 + metric.length, 0)
  return encodeFrame(Frame.Subscribe, seq, bytes, (view) => {
    let offset = 0
    const u32 = (value: number) => { view.setUint32(offset, value, true); offset += 4 }
    u32(instanceIds.length)
    instanceIds.forEach(u32)
    u32(metrics.length)
    for (const metric of metrics) {
      check(metric.length <= 65535, '指标名超出协议长度')
      view.setUint16(offset, metric.length, true)
      offset += 2
      new Uint8Array(view.buffer, view.byteOffset + offset, metric.length).set(metric)
      offset += metric.length
    }
    u32(Math.max(100, cadence))
    u32(maxPoints)
    view.setBigUint64(offset, since, true)
  })
}

export function decodeSubscribe(buffer: ArrayBuffer): Subscription {
  check(parseHeader(buffer).type === Frame.Subscribe, '需要 SUBSCRIBE 帧')
  const reader = new Reader(new DataView(buffer, HEADER_SIZE))
  const count = reader.u32()
  check(count <= reader.remaining / 4, '订阅实例数量超出负载')
  const instanceIds = Array.from({ length: count }, () => reader.u32())
  const metricCount = reader.u32()
  check(metricCount <= reader.remaining / 2, '订阅指标数量超出负载')
  const metrics = Array.from({ length: metricCount }, () => reader.str())
  const result = { instanceIds, metrics, cadence: reader.u32(), maxPoints: reader.u32(), since: reader.u64() }
  reader.end()
  return result
}

export const encodeHeartbeat = (type: number, seq: number, time: bigint) =>
  encodeFrame(type, seq, 8, (view) => view.setBigUint64(0, time, true))

export const encodeResync = (seq: number, lastGood: bigint, reason = 1, dropped = 0) =>
  encodeFrame(Frame.Resync, seq, 16, (view) => {
    view.setUint32(0, reason, true)
    view.setBigUint64(4, lastGood, true)
    view.setUint32(12, dropped, true)
  })
