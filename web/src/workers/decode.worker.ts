import { decodeFrame, type Chunk, type Header, type Message, type SeriesEntry } from '../ws/protocol'

export type WorkerInput =
  | { kind: 'frame'; generation: number; header: Header; buffer: ArrayBuffer }
  | { kind: 'reset'; dictionary: boolean }
  | { kind: 'restore'; entries: SeriesEntry[] }

export type WorkerOutput =
  | { kind: 'frame'; generation: number; header: Header; message: Message }
  | { kind: 'error'; generation: number; error: string }

const dictionary = new Map<number, SeriesEntry>()
const rings = new Map<number, { timestamps: Float64Array; values: Float64Array; cursor: number }>()
const ringSize = 600

function retain(chunk: Chunk) {
  if (chunk.bucketCount) return
  const ring = rings.get(chunk.id) ?? {
    timestamps: new Float64Array(ringSize),
    values: new Float64Array(ringSize),
    cursor: 0,
  }
  for (let i = Math.max(0, chunk.timestamps.length - ringSize); i < chunk.timestamps.length; i++) {
    ring.timestamps[ring.cursor] = chunk.timestamps[i]
    ring.values[ring.cursor] = chunk.values[i]
    ring.cursor = (ring.cursor + 1) % ringSize
  }
  rings.set(chunk.id, ring)
}

const worker = self as unknown as {
  onmessage: (event: MessageEvent<WorkerInput>) => void
  postMessage: (output: WorkerOutput, transfers?: Transferable[]) => void
}

worker.onmessage = ({ data }) => {
  if (data.kind === 'reset') {
    if (data.dictionary) dictionary.clear()
    rings.clear()
    return
  }
  if (data.kind === 'restore') {
    dictionary.clear()
    for (const entry of data.entries) dictionary.set(entry.id, entry)
    return
  }
  try {
    const message = decodeFrame(data.buffer, data.header, dictionary)
    if (message.type === 'dict') {
      for (const entry of message.entries) {
        if (entry.deleted) {
          dictionary.delete(entry.id)
          rings.delete(entry.id)
        } else dictionary.set(entry.id, entry)
      }
    }
    if (message.type === 'resync') {
      if (message.reason === 3 || message.reason === 4) dictionary.clear()
      rings.clear()
    }
    const transfers: Transferable[] = []
    if (message.type === 'data') {
      for (const chunk of message.chunks) {
        retain(chunk)
        transfers.push(chunk.timestamps.buffer, chunk.values.buffer)
      }
    }
    worker.postMessage({ kind: 'frame', header: data.header, generation: data.generation, message }, transfers)
  } catch (error) {
    worker.postMessage({ kind: 'error', generation: data.generation, error: String(error) })
  }
}
