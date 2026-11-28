import { expect, it } from 'vitest'
import { StreamPoints } from '../ws/points'
import { SubscriptionCoordinator } from '../ws/subscriptions'
import { decodeFrame, type SeriesEntry } from '../ws/protocol'
import { rangeSeries } from '../panels/model'
const entry = (id: number, instanceId: number): SeriesEntry => ({ id, instanceId, metric: 'cpu', type: 2, unit: 'percent', labels: { cpu: 'total' }, deleted: false })
const chunk = (id: number, value: number, time = 10) => ({ id, timestamps: Float64Array.of(time), values: Float64Array.of(value), lastNs: BigInt(time) * 1_000_000_000n })
it('decodes fixed v1/v2 DICT bytes with explicit owner only in v2', () => {
  const fixture = (hex: string) => Uint8Array.from(hex.match(/../g)!.map((v) => parseInt(v, 16))).buffer
  const v1 = decodeFrame(fixture('494c010201000000130000000000000001000000070000000200030063707500000000'))
  const v2 = decodeFrame(fixture('494c020201000000170000000000000001000000070000002a0000000200030063707500000000'))
  expect(v1).toMatchObject({ entries: [{ id: 7, metric: 'cpu' }] })
  expect(v2).toMatchObject({ entries: [{ id: 7, instanceId: 42, metric: 'cpu' }] })
})
it('isolates same metric/labels, clears owner changes and ignores stale tombstones', () => {
  const points = new StreamPoints(); const a = entry(1, 11); const b = entry(2, 22)
  const dictionary = new Map([[1, a], [2, b]])
  points.append([chunk(1, 30), chunk(2, 90)], dictionary)
  const panel = { id: 'p', title: 'CPU', type: 'stat', span: 6, query: { metric: 'cpu' } }
  expect(rangeSeries(panel, points.snapshot().series, 60, true, [11])[0].points[0].value).toBe(30)
  const frozen = points.freeze([11])
  points.bind(entry(1, 33)); dictionary.set(1, entry(1, 33)); points.append([chunk(1, 55)], dictionary)
  points.remove(1, a)
  expect(points.snapshot([33]).series).toHaveLength(1)
  expect(frozen.snapshot([11]).series[0].points[0].value).toBe(30)
  expect(Object.isFrozen(frozen.snapshot().series[0].points)).toBe(true)
})
it('uses min per-series watermark and preserves local subscription data', () => {
  const points = new StreamPoints(); const dictionary = new Map([[1, entry(1, 11)], [2, entry(2, 11)]])
  points.append([chunk(1, 1, 20), chunk(2, 2, 12)], dictionary)
  expect(points.watermark([11], [], dictionary)).toBe(12_000_000_000n)
  points.gap(); points.append([chunk(1, 3, 22)], dictionary)
  expect(points.snapshot().series[1].gaps?.at(-1)?.to).toBeUndefined()
  expect(points.snapshot().series[0].gaps?.at(-1)?.to).toBe(22)
})
it('unions owners, preserves wildcard and only removes unreferenced demands', () => {
  const changes: unknown[] = []; const coordinator = new SubscriptionCoordinator((d) => changes.push(d))
  const demand = { instanceIds: [1, 1], metrics: ['cpu', 'cpu'], cadence: 1000, maxPoints: 2000 }
  coordinator.set('overview', demand); coordinator.set('page', { ...demand, instanceIds: [1, 2], metrics: [] })
  expect(coordinator.snapshot()).toMatchObject({ instanceIds: [1, 2], metrics: [] })
  coordinator.release('overview'); expect(coordinator.snapshot().instanceIds).toEqual([1, 2])
  coordinator.release('page'); expect(coordinator.snapshot().instanceIds).toEqual([])
  expect(changes).toHaveLength(3)
})
