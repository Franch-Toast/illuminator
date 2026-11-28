import { FIRST_FRAME_SEQUENCE } from './protocol'

// The server frame sequence remains connection-wide across subscription changes.
export class Sequence {
  private expected = FIRST_FRAME_SEQUENCE
  // Zero is the RESYNC baseline before a valid frame has been received.
  private lastGood = 0n

  get lastKnown() { return this.lastGood }

  observe(seq: number) {
    if (seq < this.expected) return { kind: 'stale' } as const
    const lastGood = this.lastGood
    const gap = seq !== this.expected
    this.expected = seq + 1
    if (gap) return { kind: 'gap', lastGood } as const
    this.lastGood = BigInt(seq)
    return { kind: 'next' } as const
  }

  resync(lastGood: bigint, frameSeq: number) {
    this.lastGood = lastGood
    // RESYNC itself consumes its header sequence. Its payload is the recovery baseline.
    this.expected = Math.max(this.expected, frameSeq + 1)
  }
}
