import { useEffect, useState } from 'react'
import type { StreamPoints } from './points'

export function useSamplingTick(points: StreamPoints) {
  const [tick, setTick] = useState(0)
  useEffect(() => {
    const update = () => setTick((value) => value + 1)
    const unlisten = points.listen(update)
    const timer = setInterval(update, 5000)
    return () => { unlisten(); clearInterval(timer) }
  }, [points])
  return tick
}
