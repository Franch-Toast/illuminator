import type { Subscription } from './protocol'

export type Demand = Omit<Subscription, 'since'> & { historySeconds?: number }
// SUBSCRIBE replaces the connection set; only this coordinator owns that set.
export class SubscriptionCoordinator {
  private owners = new Map<string, Demand>()
  private signature = ''
  constructor(private changed: (demand: Demand) => void) {}
  set(owner: string, demand?: Demand) {
    if (demand) this.owners.set(owner, demand)
    else this.owners.delete(owner)
    const combined = this.snapshot()
    const signature = JSON.stringify(combined)
    if (signature !== this.signature) { this.signature = signature; this.changed(combined) }
  }
  release(owner: string) { this.set(owner) }
  snapshot(): Demand {
    const demands = [...this.owners.values()].filter((d) => d.instanceIds.length)
    return {
      instanceIds: [...new Set(demands.flatMap((d) => d.instanceIds))].sort((a, b) => a - b),
      metrics: demands.some((d) => !d.metrics.length) ? [] : [...new Set(demands.flatMap((d) => d.metrics))].sort(),
      cadence: 1000, maxPoints: Math.max(2000, ...demands.map((d) => d.maxPoints)),
      historySeconds: Math.max(0, ...demands.map((d) => d.historySeconds ?? 0)),
    }
  }
}
