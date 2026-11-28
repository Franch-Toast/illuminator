import { decodeFrame, ProtocolError, type Header, type Message, type SeriesEntry } from '../ws/protocol'
import { ownerKey } from '../ws/points'
export type WorkerInput =
  | { kind: 'frame'; generation: number; header: Header; buffer: ArrayBuffer }
  | { kind: 'reset'; dictionary: boolean; version: number; generation: number }
  | { kind: 'restore'; entries: SeriesEntry[]; version: number; generation: number }
export type WorkerOutput =
  | { kind: 'frame'; generation: number; header: Header; message: Message }
  | { kind: 'error'; generation: number; error: string; terminal?: boolean }
const dictionary = new Map<number, SeriesEntry>()
let version = 2
let generation = 0
const worker = self as unknown as {
  onmessage: (event: MessageEvent<WorkerInput>) => void
  postMessage: (output: WorkerOutput, transfers?: Transferable[]) => void
}
worker.onmessage = ({ data }) => {
  if (data.kind === 'reset' || data.kind === 'restore') {
    generation = data.generation; version = data.version
    if (data.kind === 'restore' || data.dictionary) dictionary.clear()
    if (data.kind === 'restore') for (const entry of data.entries) dictionary.set(entry.id, entry)
    return
  }
  if (data.generation !== generation) return
  try {
    if (data.header.version !== version) throw new ProtocolError('protocol_incompatible：连接与帧版本不一致')
    const message = decodeFrame(data.buffer, data.header, dictionary)
    if (message.type === 'dict') for (const entry of message.entries) {
      if (entry.deleted) {
        const current = dictionary.get(entry.id)
        if (current && ownerKey(current) === ownerKey(entry)) dictionary.delete(entry.id)
      } else dictionary.set(entry.id, entry)
    }
    const transfers: Transferable[] = []
    if (message.type === 'data') for (const chunk of message.chunks) transfers.push(chunk.timestamps.buffer, chunk.values.buffer)
    worker.postMessage({ kind: 'frame', header: data.header, generation, message }, transfers)
  } catch (error) { worker.postMessage({ kind: 'error', generation, error: String(error), terminal: error instanceof ProtocolError }) }
}
