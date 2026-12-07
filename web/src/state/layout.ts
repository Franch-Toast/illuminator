import type { PanelSpec } from '../api/types'

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-015-schema-driven-panels.md
export const layoutVersion = 2
export const layoutKey = (featureId: string) => `il.layout.feature.${featureId}`
interface SavedPanel { id: string; span: number; order: number; hidden?: boolean; height?: 'small' | 'medium' | 'large' }
const memory = new Map<string, string>()
const migrated = new Set<string>()
export function saveLayout(featureId: string, panels: PanelSpec[]): void {
  const raw = JSON.stringify({ version: layoutVersion, panels: panels.map(({ id, span, hidden = false, height = 'medium' }, order) => ({ id, span, order, hidden, height })) })
  memory.set(layoutKey(featureId), raw)
  try { localStorage.setItem(layoutKey(featureId), raw) } catch { /* The memory copy remains usable. */ }
}
function parse(raw: string, defaults: PanelSpec[], legacy = false): PanelSpec[] | undefined {
  const saved = JSON.parse(raw)
  if (saved?.version !== (legacy ? 1 : layoutVersion) || !Array.isArray(saved.panels) || saved.panels.length > 64) return
  const ids = new Set<string>(), orders = new Set<number>()
  for (const p of saved.panels) {
    if (!p || typeof p.id !== 'string' || !p.id || ids.has(p.id) || !Number.isInteger(p.span) || p.span < 1 || p.span > 12 || !Number.isInteger(p.order) || p.order < 0 || orders.has(p.order) ||
      (p.hidden !== undefined && typeof p.hidden !== 'boolean') || (p.height !== undefined && !['small', 'medium', 'large'].includes(p.height))) return
    ids.add(p.id); orders.add(p.order)
  }
  const incoming = new Map(defaults.map((p) => [p.id, p]))
  return [...saved.panels as SavedPanel[]].sort((a, b) => a.order - b.order).flatMap<PanelSpec>((position) => {
    const panel = incoming.get(position.id); incoming.delete(position.id)
    return panel ? [{ ...panel, span: position.span, hidden: position.hidden ?? false, height: position.height ?? 'medium' as const }] : []
  }).concat([...incoming.values()])
}
export function loadLayout(featureId: string, defaults: PanelSpec[], oldInstanceId?: string): PanelSpec[] {
  const key = layoutKey(featureId)
  let raw: string | null | undefined
  try { raw = localStorage.getItem(key) } catch { raw = memory.get(key) }
  if (raw) { try { return parse(raw, defaults) ?? defaults } catch { return defaults } }
  if (!migrated.has(featureId) && oldInstanceId) {
    migrated.add(featureId)
    try {
      const old = localStorage.getItem(`il.layout.${oldInstanceId}`)
      const panels = old ? parse(old, defaults, true) : undefined
      if (panels) { saveLayout(featureId, panels); return panels }
    } catch { /* Invalid legacy data does not prevent rendering. */ }
  }
  return defaults
}
