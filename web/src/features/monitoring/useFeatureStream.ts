import { useEffect, useMemo } from 'react'
import type { Feature, PanelSpec } from '../../api/types'
import { stream } from '../../api/queries'
import { useSamplingTick } from '../../ws/useSamplingTick'

export function useFeatureStream(feature: Feature, panels: PanelSpec[], range: number) {
  useSamplingTick(stream.points)
  const runningIds = useMemo(() => feature.instances.filter((i) => i.state === 'running').flatMap((i) => i.stream_id ?? []), [feature.instances])
  const allIds = useMemo(() => feature.instances.flatMap((i) => i.stream_id ?? []), [feature.instances])
  const frozen = !runningIds.length
  const retired = stream.retired.get(feature.id)
  const ids = retired && frozen ? retired.instanceIds : allIds
  const points = retired && frozen ? retired.points : stream.points
  const demand = JSON.stringify({ ids: runningIds, metrics: panels.filter((p) => !p.hidden).map((p) => p.query.metric) })
  useEffect(() => {
    const request = JSON.parse(demand) as { ids: number[]; metrics: string[] }
    if (request.ids.length) stream.subscriptions.set(`feature:${feature.id}`, { instanceIds: request.ids, metrics: request.metrics.includes('*') ? [] : request.metrics, cadence: 1000, maxPoints: 2000, historySeconds: Math.max(600, range) })
    else stream.subscriptions.release(`feature:${feature.id}`)
    return () => stream.subscriptions.release(`feature:${feature.id}`)
  }, [demand, feature.id, range])
  useEffect(() => () => { stream.releaseFrozen(feature.id) }, [feature.id])
  return { ids, points, frozen, retired, hasRun: allIds.length > 0 || !!retired }
}
