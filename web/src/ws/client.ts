import { useView } from '../state/view'
import type { WorkerInput, WorkerOutput } from '../workers/decode.worker'
import {
  encodeHeartbeat, encodeResync, encodeSubscribe, Frame,
  parseHeader, type Subscription,
} from './protocol'
import { StreamPoints } from './points'
import { Sequence } from './sequence'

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

type SubscriptionRequest = Omit<Subscription, 'since'> & { historySeconds?: number }

export class StreamClient {
  readonly points = new StreamPoints()
  private transport?: Transport
  private worker?: Worker
  private sequence = new Sequence()
  private sendSequence = 0
  private generation = 0
  private lastTrusted = 0n
  private session?: bigint
  private subscription?: SubscriptionRequest
  private subscriptionKey = ''
  private paused = false
  private discardDataThrough = -1
  private receivedSeq = -1
  private hello = false
  private dictionaryReady = false
  private active = false
  private retry = 500
  private retryTimer?: ReturnType<typeof setTimeout>
  private heartbeatTimer?: ReturnType<typeof setTimeout>
  private heartbeatPeriod = 5000
  private serverTime = 0n
  private serverReceivedAt = 0

  constructor(private readonly factory: () => Transport, private readonly onEvent: (code: string) => void) {}

  start() {
    if (this.active) return
    this.active = true
    this.connect()
  }

  stop() {
    this.active = false
    clearTimeout(this.retryTimer)
    clearTimeout(this.heartbeatTimer)
    this.worker?.terminate()
    this.worker = undefined
    this.disconnect()
    useView.setState({ connection: 'disconnected' })
  }

  subscribe(request?: SubscriptionRequest, paused = false) {
    const normalized = request ? { ...request, metrics: [...new Set(request.metrics)].sort(),
      instanceIds: [...new Set(request.instanceIds)].sort((a, b) => a - b) } : undefined
    const key = normalized ? JSON.stringify(normalized) : ''
    if (key === this.subscriptionKey && paused === this.paused) return
    const sameInstances = this.subscription?.instanceIds.join() === normalized?.instanceIds.join()
    this.subscriptionKey = key
    this.subscription = normalized
    this.paused = paused
    this.discardDataThrough = this.receivedSeq
    if (!sameInstances) {
      this.lastTrusted = 0n
      this.points.clear()
      this.resetWorker(false)
    }
    this.sendSubscription(this.lastTrusted)
  }

  private makeWorker() {
    const worker = new Worker(new URL('../workers/decode.worker.ts', import.meta.url), { type: 'module' })
    worker.onmessage = ({ data }: MessageEvent<WorkerOutput>) => {
      if (worker === this.worker) this.decoded(data)
    }
    worker.onerror = () => {
      if (worker !== this.worker) return
      worker.terminate()
      this.generation++
      this.makeWorker()
      useView.setState({ streamError: '解码器重启，正在重新同步' })
      if (!this.hello || !this.dictionaryReady) {
        this.disconnectAndRetry()
        return
      }
      this.worker?.postMessage({ kind: 'restore', entries: [...useView.getState().dictionary.values()] } satisfies WorkerInput)
      this.recover(this.sequence.lastKnown)
    }
    this.worker = worker
  }

  private resetWorker(dictionary: boolean) {
    this.worker?.postMessage({ kind: 'reset', dictionary } satisfies WorkerInput)
  }

  private connect() {
    this.sequence = new Sequence()
    this.discardDataThrough = this.receivedSeq = -1
    this.sendSequence = 0
    this.hello = false
    this.dictionaryReady = false
    useView.setState({ dictionary: new Map() })
    this.generation++
    if (!this.worker) this.makeWorker()
    this.resetWorker(true)
    let transport: Transport
    try { transport = this.factory() } catch (error) {
      useView.setState({ streamError: String(error) })
      this.disconnectAndRetry()
      return
    }
    this.transport = transport
    transport.onopen = () => this.watchHeartbeat()
    transport.onclose = () => { if (this.transport === transport) this.disconnectAndRetry() }
    transport.onerror = () => { if (this.transport === transport) this.disconnectAndRetry() }
    transport.onmessage = ({ data }) => {
      if (this.transport !== transport) return
      try {
        const header = parseHeader(data)
        const sequence = this.sequence.observe(header.seq)
        this.receivedSeq = Math.max(this.receivedSeq, header.seq)
        if (sequence.kind === 'stale') return
        if (header.type === Frame.Resync) this.discardDataThrough = header.seq
        if (sequence.kind === 'gap' && header.type !== Frame.Resync) {
          if (!this.hello) throw new Error('HELLO 序列缺失')
          this.recover(sequence.lastGood)
          if (header.type === Frame.Data) return
        }
        this.watchHeartbeat()
        this.worker?.postMessage({ kind: 'frame', generation: this.generation, header, buffer: data } satisfies WorkerInput, [data])
      } catch (error) {
        useView.setState({ streamError: String(error) })
        this.disconnectAndRetry()
      }
    }
  }

  private decoded(output: WorkerOutput) {
    if (output.generation !== this.generation) return
    if (output.kind === 'error') {
      useView.setState({ streamError: output.error })
      this.disconnectAndRetry()
      return
    }
    const { message, header } = output
    if (message.type === 'hello') {
      const changed = this.session !== undefined && this.session !== message.session
      this.session = message.session
      if (changed) {
        this.lastTrusted = 0n
        this.points.clear()
      }
      this.serverTime = message.time
      this.serverReceivedAt = performance.now()
      this.points.clock(message.time)
      this.hello = true
      this.heartbeatPeriod = Math.max(1000, message.heartbeat)
      this.watchHeartbeat()
      this.retry = 500
      useView.setState({ connection: 'connected', streamError: '' })
    } else if (!this.hello) {
      this.disconnectAndRetry()
    } else if (message.type === 'dict') {
      const dictionary = new Map(useView.getState().dictionary)
      for (const entry of message.entries) {
        if (entry.deleted) {
          dictionary.delete(entry.id)
          this.points.remove(entry.id)
        } else {
          this.points.bind(entry)
          dictionary.set(entry.id, entry)
        }
      }
      useView.setState({ dictionary })
      if (!this.dictionaryReady && !message.more) {
        this.dictionaryReady = true
        this.sendSubscription(this.lastTrusted)
      }
    } else if (message.type === 'data' && this.subscription && !this.paused && header.seq > this.discardDataThrough) {
      this.points.append(message.chunks, useView.getState().dictionary)
      if (useView.getState().streamError) useView.setState({ streamError: '' })
      for (const chunk of message.chunks) {
        if (chunk.lastNs > this.lastTrusted) this.lastTrusted = chunk.lastNs
      }
      if (message.flags & 1) this.points.gap()
    } else if (message.type === 'event') {
      useView.setState(({ events }) => ({ events: [message, ...events].slice(0, 100) }))
      this.onEvent(message.code)
    } else if (message.type === 'ping') {
      this.transport?.send(encodeHeartbeat(Frame.Pong, this.sendSequence++, message.time))
    } else if (message.type === 'resync') {
      this.sequence.resync(message.lastGood, header.seq)
      if (message.reason === 3 || message.reason === 4) {
        this.lastTrusted = 0n
        useView.setState({ dictionary: new Map() })
      }
      this.recover()
    }
  }

  private recover(lastGood?: bigint) {
    this.points.gap()
    this.discardDataThrough = this.receivedSeq
    this.resetWorker(false)
    if (lastGood !== undefined) this.transport?.send(encodeResync(this.sendSequence++, lastGood))
    this.sendSubscription(this.lastTrusted)
  }

  private sendSubscription(since: bigint) {
    if (!this.hello || !this.dictionaryReady || !this.transport) return
    const empty = { instanceIds: [], metrics: [], cadence: 1000, maxPoints: 2000 }
    const request: SubscriptionRequest = this.paused ? empty : this.subscription ?? empty
    if (since === 0n && request.historySeconds && this.serverTime) {
      const elapsed = BigInt(Math.max(0, Math.floor(performance.now() - this.serverReceivedAt))) * 1_000_000n
      const start = this.serverTime + elapsed - BigInt(request.historySeconds) * 1_000_000_000n
      since = start > 0n ? start : 1n
    }
    this.transport.send(encodeSubscribe(this.sendSequence++, { ...request, since }))
  }

  private watchHeartbeat() {
    clearTimeout(this.heartbeatTimer)
    this.heartbeatTimer = setTimeout(() => this.disconnectAndRetry(), 3 * this.heartbeatPeriod)
  }

  private disconnect() {
    const transport = this.transport
    this.transport = undefined
    transport?.close()
  }

  private disconnectAndRetry() {
    this.disconnect()
    clearTimeout(this.heartbeatTimer)
    if (!this.active || this.retryTimer) return
    this.generation++
    this.points.gap()
    useView.setState({ connection: 'reconnecting' })
    this.retryTimer = setTimeout(() => {
      this.retryTimer = undefined
      this.connect()
    }, this.retry)
    this.retry = Math.min(this.retry * 2, 8000)
  }
}
