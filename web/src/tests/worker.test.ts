import { afterEach, expect, it, vi } from 'vitest'
import type { WorkerInput, WorkerOutput } from '../workers/decode.worker'
import { encodeFrame, Frame, parseHeader } from '../ws/protocol'
afterEach(() => vi.unstubAllGlobals())
it('ignores old generations, restores the negotiated version and reports terminal mismatch', async () => {
  const outputs: WorkerOutput[] = []
  const worker = { onmessage: (_event: { data: WorkerInput }) => {}, postMessage: (output: WorkerOutput) => outputs.push(output) }
  vi.stubGlobal('self', worker)
  await import('../workers/decode.worker')
  const receive = (data: WorkerInput) => worker.onmessage({ data })
  receive({ kind: 'reset', dictionary: true, version: 2, generation: 4 })
  const dict = encodeFrame(Frame.Dict, 1, 4, () => {})
  receive({ kind: 'frame', generation: 3, header: parseHeader(dict), buffer: dict })
  expect(outputs).toHaveLength(0)
  receive({ kind: 'frame', generation: 4, header: parseHeader(dict), buffer: dict })
  expect(outputs[0]).toMatchObject({ kind: 'frame', generation: 4, message: { type: 'dict', entries: [] } })
  receive({ kind: 'restore', version: 2, generation: 5, entries: [] })
  const v1 = encodeFrame(Frame.Dict, 2, 4, () => {}, 0, 1)
  receive({ kind: 'frame', generation: 5, header: parseHeader(v1), buffer: v1 })
  expect(outputs.at(-1)).toMatchObject({ kind: 'error', generation: 5, terminal: true })
})
