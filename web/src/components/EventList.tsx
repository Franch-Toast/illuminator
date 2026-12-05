import { useQuery } from '@tanstack/react-query'
import { eventsQuery } from '../api/queries'

export function EventList({ instanceIds }: { instanceIds?: number[] }) {
  const events = useQuery(eventsQuery).data.filter((e) => !instanceIds || e.instanceId === 0 || instanceIds.includes(e.instanceId))
  return events.length ? <ul className="event-list">{events.slice(0, 12).map((e, i) => <li key={`${e.time}-${i}`}><time className="mono muted">{new Date(Number(e.time / 1_000_000n)).toLocaleTimeString()}</time><strong>{e.code}</strong><span>{e.message}</span></li>)}</ul> : <p className="muted">暂无事件</p>
}
