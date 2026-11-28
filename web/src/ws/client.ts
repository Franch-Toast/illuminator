import { useView } from '../state/view'
import type { WorkerInput, WorkerOutput } from '../workers/decode.worker'
import {
  encodeHeartbeat, encodeResync, encodeSubscribe, FIRST_FRAME_SEQUENCE, Frame,
  parseHeader, decodeFrame, ProtocolError, PROTOCOL_VERSION, type SeriesEntry, type Message,
} from './protocol'
import { StreamPoints } from './points'
import { Sequence } from './sequence'
import { SubscriptionCoordinator, type Demand } from './subscriptions'
import { ownerKey } from './points'

export interface Transport {
  onopen: (() => void) | null
  onmessage: ((event: { data: ArrayBuffer }) => void) | null
  onclose: (() => void) | null
  onerror: (() => void) | null
  send(buffer: ArrayBuffer): void
  close(): void
}

export function webSocketTransport(): Transport {
  const { protocol, host } = location
  const socket = new WebSocket(`${protocol === 'https:' ? 'wss:' : 'ws:'}//${host}/api/v1/stream`)
  socket.binaryType = 'arraybuffer'
  const transport: Transport = {
    onopen: null, onmessage: null, onclose: null, onerror: null,
    send: (buffer) => { if (socket.readyState === WebSocket.OPEN) socket.send(buffer) },
    close: () => socket.close(),
  }
  socket.onopen = () => transport.onopen?.()
  socket.onmessage = (event) => {
    if (event.data instanceof ArrayBuffer) transport.onmessage?.(event)
    else socket.close(1002)
  }
  socket.onclose = () => transport.onclose?.()
  socket.onerror = () => transport.onerror?.()
  return transport
}

export class StreamClient {
  readonly points = new StreamPoints()
  readonly subscriptions = new SubscriptionCoordinator((demand) => { this.subscription = demand; this.sendSubscription() })
  readonly dictionary = new Map<number, SeriesEntry>()
  readonly retired = new Map<string, { points: StreamPoints; frozenAt: number; instanceIds: number[] }>()
  private transport?: Transport
  private worker?: Worker
  private sequence = new Sequence()
  private sendSequence = FIRST_FRAME_SEQUENCE
  private generation = 0
  private session?: bigint
  private subscription?: Demand
  private hello = false
  dictionaryReady = false
  private active = false
  private terminal = false
  private connectedBefore = false
  private retry = 500
  private retryTimer?: ReturnType<typeof setTimeout>
  private heartbeatTimer?: ReturnType<typeof setTimeout>
  private heartbeatPeriod = 5000
  private serverTime = 0n
  private serverReceivedAt = 0

  constructor(private readonly factory: () => Transport, private readonly onEvent: (code: string, event?: Extract<Message, { type: 'event' }>) => void) {}
  start() { if (this.active || this.terminal) return; this.active = true; this.connect() }
  stop() {
    this.active = false
    clearTimeout(this.retryTimer); this.retryTimer = undefined
    clearTimeout(this.heartbeatTimer)
    this.generation++; this.worker?.terminate(); this.worker = undefined
    this.disconnect()
    useView.setState({ connection: this.terminal ? 'protocol_incompatible' : 'disconnected' })
  }
  // Compatibility for debug dashboards; other callers use named owners.
  subscribe(request?: Demand, paused = false) { this.subscriptions.set('legacy', paused ? undefined : request) }
  freeze(featureId: string, instanceIds: number[]) {
    this.retired.delete(featureId)
    const snapshot = { points: this.points.freeze(instanceIds), frozenAt: Date.now(), instanceIds }
    this.retired.set(featureId, snapshot)
    while (this.retired.size > 8) this.retired.delete(this.retired.keys().next().value!)
    return snapshot
  }
  releaseFrozen(featureId: string) { this.retired.delete(featureId) }
  private resetWorker() {
    this.worker?.postMessage({ kind: 'reset', dictionary: true, version: PROTOCOL_VERSION, generation: this.generation } satisfies WorkerInput)
  }
  private makeWorker() {
    const worker = new Worker(new URL('../workers/decode.worker.ts', import.meta.url), { type: 'module' })
    worker.onmessage = ({ data }: MessageEvent<WorkerOutput>) => { if (worker === this.worker) this.decoded(data) }
    worker.onerror = () => {
      if (worker !== this.worker) return
      worker.terminate(); this.generation++; this.makeWorker()
      this.worker?.postMessage({ kind: 'restore', entries: [...this.dictionary.values()], version: PROTOCOL_VERSION, generation: this.generation } satisfies WorkerInput)
      this.recover(this.sequence.lastKnown)
    }
    this.worker = worker
  }
  private connect() {
    this.sequence = new Sequence(); this.sendSequence = FIRST_FRAME_SEQUENCE
    this.hello = false; this.dictionaryReady = false; this.dictionary.clear()
    this.generation++
    if (!this.worker) this.makeWorker()
    this.resetWorker()
    useView.setState({ connection: this.connectedBefore ? 'reconnecting' : 'connecting' })
    let transport: Transport
    try { transport = this.factory() } catch (error) { this.failure(error); return }
    this.transport = transport
    transport.onopen = () => this.watchHeartbeat()
    transport.onclose = () => { if (this.transport === transport) this.disconnectAndRetry() }
    transport.onerror = () => { if (this.transport === transport) this.disconnectAndRetry() }
    transport.onmessage = ({ data }) => {
      if (this.transport !== transport) return
      try {
        const header = parseHeader(data)
        if (header.version !== PROTOCOL_VERSION) throw new ProtocolError('protocol_incompatible：服务端协议不是 v2，请刷新或升级')
        const sequence = this.sequence.observe(header.seq)
        if (sequence.kind === 'stale') return
        if (header.type === Frame.Resync) {
          const message = decodeFrame(data, header)
          if (message.type !== 'resync') return
          this.sequence.resync(message.lastGood, header.seq)
          if (message.reason === 3 || message.reason === 4) this.points.resetWatermarks()
          this.recover()
          return
        }
        if (sequence.kind === 'gap') {
          this.recover(sequence.lastGood)
          if (header.type === Frame.Ping) {
            const message = decodeFrame(data, header)
            if (message.type === 'ping') transport.send(encodeHeartbeat(Frame.Pong, this.sendSequence++, message.time))
          }
          return
        }
        if (header.type === Frame.Data && (!this.dictionaryReady || !this.hello)) return
        this.watchHeartbeat()
        this.worker?.postMessage({ kind: 'frame', generation: this.generation, header, buffer: data } satisfies WorkerInput, [data])
      } catch (error) { this.failure(error) }
    }
  }
  private decoded(output: WorkerOutput) {
    if (output.generation !== this.generation) return
    if (output.kind === 'error') { this.failure(output.terminal ? new ProtocolError(output.error) : new Error(output.error)); return }
    const { message } = output
    if (message.type === 'hello') {
      if (message.version !== PROTOCOL_VERSION) { this.failure(new ProtocolError('protocol_incompatible：HELLO 版本不是 v2')); return }
      if (this.session !== undefined && this.session !== message.session) {
        this.points.resetWatermarks()
        // New process owns a new series namespace. Keep retired snapshots separate.
        for (const line of this.points.snapshot().series) this.points.remove(line.entry.id)
      }
      this.session = message.session; this.serverTime = message.time; this.serverReceivedAt = performance.now()
      this.points.clock(message.time); this.hello = true
      this.heartbeatPeriod = Math.max(1000, message.heartbeat); this.watchHeartbeat(); this.retry = 500
      useView.setState({ connection: 'connected', streamError: '' })
      if (this.connectedBefore) this.onEvent('reconnected')
      this.connectedBefore = true
    } else if (!this.hello) { this.failure(new Error('缺少 HELLO')); return }
    else if (message.type === 'dict') {
      for (const entry of message.entries) {
        if (entry.deleted) {
          const current = this.dictionary.get(entry.id)
          if (current && ownerKey(current) === ownerKey(entry)) this.dictionary.delete(entry.id)
          this.points.remove(entry.id, entry)
        } else { this.points.bind(entry); this.dictionary.set(entry.id, entry) }
      }
      if (!this.dictionaryReady && !message.more) { this.dictionaryReady = true; this.sendSubscription() }
    } else if (message.type === 'data' && this.dictionaryReady && this.subscription?.instanceIds.length) {
      const chunks = message.chunks.filter((chunk) => {
        const entry = this.dictionary.get(chunk.id)
        return entry && this.subscription!.instanceIds.includes(entry.instanceId ?? 0) && (!this.subscription!.metrics.length || this.subscription!.metrics.includes(entry.metric))
      })
      if (message.flags & 1) this.points.gap()
      this.points.append(chunks, this.dictionary)
      if (useView.getState().streamError) useView.setState({ streamError: '' })
    } else if (message.type === 'event') { this.onEvent(message.code, message) }
    else if (message.type === 'ping') this.transport?.send(encodeHeartbeat(Frame.Pong, this.sendSequence++, message.time))
  }
  private recover(lastGood?: bigint) {
    this.points.gap(); this.dictionaryReady = false; this.dictionary.clear(); this.generation++; this.resetWorker()
    if (lastGood !== undefined) this.transport?.send(encodeResync(this.sendSequence++, lastGood))
  }
  private sendSubscription() {
    if (!this.hello || !this.dictionaryReady || !this.transport) return
    const request = this.subscription ?? { instanceIds: [], metrics: [], cadence: 1000, maxPoints: 2000 }
    let since = this.points.watermark(request.instanceIds, request.metrics, this.dictionary)
    if (since === 0n && request.historySeconds && this.serverTime) {
      since = this.serverTime + BigInt(Math.max(0, Math.floor(performance.now() - this.serverReceivedAt))) * 1_000_000n - BigInt(request.historySeconds) * 1_000_000_000n
      if (since < 1n) since = 1n
    }
    this.transport.send(encodeSubscribe(this.sendSequence++, { ...request, since }))
  }
  private watchHeartbeat() { clearTimeout(this.heartbeatTimer); this.heartbeatTimer = setTimeout(() => this.disconnectAndRetry(), 3 * this.heartbeatPeriod) }
  private failure(error: unknown) {
    useView.setState({ streamError: String(error) })
    if (error instanceof ProtocolError) { this.terminal = true; this.stop() }
    else this.disconnectAndRetry()
  }
  private disconnect() { const transport = this.transport; this.transport = undefined; transport?.close() }
  private disconnectAndRetry() {
    this.disconnect(); clearTimeout(this.heartbeatTimer)
    if (!this.active || this.terminal || this.retryTimer) return
    this.generation++; this.dictionaryReady = false; this.points.gap()
    useView.setState({ connection: 'reconnecting' })
    this.retryTimer = setTimeout(() => { this.retryTimer = undefined; this.connect() }, this.retry)
    this.retry = Math.min(this.retry * 2, 8000)
  }
}
