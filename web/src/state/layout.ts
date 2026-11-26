import type { PanelSpec } from '../api/types'

export const layoutVersion = 1
export const layoutKey = (instanceId: string) => `il.layout.${instanceId}`
interface SavedPanel { id: string; span: number; order: number }

// Persist only user-controlled placement; titles, queries and types stay in the schema.
export function saveLayout(instanceId: string, panels: PanelSpec[]): void {
  try {
    localStorage.setItem(layoutKey(instanceId), JSON.stringify({
      version: layoutVersion,
      panels: panels.map(({ id, span }, order) => ({ id, span, order })),
    }))
  } catch { /* Storage can be unavailable or full; the current layout still works. */ }
}

export function loadLayout(instanceId: string, defaults: PanelSpec[]): PanelSpec[] {
  try {
    const raw = localStorage.getItem(layoutKey(instanceId))
    if (!raw) return defaults
    const saved = JSON.parse(raw)
    if (saved?.version !== layoutVersion || !Array.isArray(saved.panels) || saved.panels.length > 64) return defaults
    const ids = new Set<string>()
    const orders = new Set<number>()
    for (const panel of saved.panels) {
      if (!panel || typeof panel.id !== 'string' || !panel.id || ids.has(panel.id) ||
        !Number.isInteger(panel.span) || panel.span < 1 || panel.span > 12 ||
        !Number.isInteger(panel.order) || panel.order < 0 || orders.has(panel.order)) return defaults
      ids.add(panel.id)
      orders.add(panel.order)
    }
    const incoming = new Map(defaults.map((panel) => [panel.id, panel]))
    const panels = [...saved.panels as SavedPanel[]].sort((a, b) => a.order - b.order).flatMap((position) => {
      const panel = incoming.get(position.id)
      incoming.delete(position.id)
      return panel ? [{ ...panel, span: position.span }] : []
    })
    // Removed panels are pruned on the next save; newly declared panels go last.
    return [...panels, ...incoming.values()]
  } catch { return defaults }
}
