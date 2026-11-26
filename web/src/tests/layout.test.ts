// @vitest-environment jsdom
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import type { PanelSpec } from '../api/types'
import { layoutKey, layoutVersion, loadLayout, saveLayout } from '../state/layout'

const defaults: PanelSpec[] = ['cpu', 'memory'].map((id) => ({
  id, type: 'stat', title: id, span: 6, query: { metric: id },
}))
let storage: Map<string, string>

beforeEach(() => {
  storage = new Map()
  vi.stubGlobal('localStorage', {
    getItem: vi.fn((key: string) => storage.get(key) ?? null),
    setItem: vi.fn((key: string, value: string) => { storage.set(key, value) }),
  })
})
afterEach(() => vi.unstubAllGlobals())

it('writes a versioned layout under the instance id and restores order and span', () => {
  const moved = [{ ...defaults[1], span: 12 }, defaults[0]]
  saveLayout('instance-1', moved)
  expect(JSON.parse(storage.get('il.layout.instance-1')!)).toEqual({
    version: layoutVersion, panels: [{ id: 'memory', span: 12, order: 0 }, { id: 'cpu', span: 6, order: 1 }],
  })
  expect(loadLayout('instance-1', defaults)).toEqual(moved)
  expect(loadLayout('instance-2', defaults)).toEqual(defaults)
})

it.each(['{broken', 'null', '{"version":1,"panels":{}}',
  '{"version":1,"panels":[{"id":"cpu","span":13,"order":0}]}',
  '{"version":1,"panels":[{"id":"cpu","span":6,"order":0},{"id":"cpu","span":6,"order":1}]}',
])('falls back to defaults for a corrupt layout: %s', (raw) => {
  storage.set(layoutKey('instance-1'), raw)
  expect(loadLayout('instance-1', defaults)).toEqual(defaults)
})

it('falls back to defaults when the saved version does not match', () => {
  storage.set(layoutKey('instance-1'), JSON.stringify({ version: layoutVersion + 1, panels: [] }))
  expect(loadLayout('instance-1', defaults)).toEqual(defaults)
})

it('appends new panels, prunes removed ones and uses updated schema metadata', () => {
  saveLayout('instance-1', [{ ...defaults[1], span: 12 }, defaults[0]])
  const added = { ...defaults[0], id: 'disk' }
  const updated = { ...defaults[1], title: 'New title' }
  expect(loadLayout('instance-1', [added, updated])).toEqual([{ ...updated, span: 12 }, added])
  expect(defaults[1].span).toBe(6)
})

it('keeps working when browser storage is denied or full', () => {
  vi.stubGlobal('localStorage', {
    getItem: () => { throw new DOMException('denied', 'SecurityError') },
    setItem: () => { throw new DOMException('full', 'QuotaExceededError') },
  })
  expect(loadLayout('instance-1', defaults)).toEqual(defaults)
  expect(() => saveLayout('instance-1', defaults)).not.toThrow()
})
