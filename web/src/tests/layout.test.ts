// @vitest-environment jsdom
import { expect, it, vi, beforeEach, afterEach } from 'vitest'
import type { PanelSpec } from '../api/types'
import { layoutKey, layoutVersion, loadLayout, saveLayout } from '../state/layout'
const defaults: PanelSpec[] = ['cpu', 'memory'].map((id) => ({ id, type: 'stat', title: id, span: 6, query: { metric: id } }))
let storage: Map<string, string>
beforeEach(() => { storage = new Map(); vi.stubGlobal('localStorage', { getItem: (key: string) => storage.get(key) ?? null, setItem: (key: string, value: string) => storage.set(key, value) }) })
afterEach(() => vi.unstubAllGlobals())
it('persists only stable feature placement, visibility and height in v2', () => {
  saveLayout('cpu_proc', [{ ...defaults[1], span: 12, height: 'large', hidden: true }, defaults[0]])
  expect(JSON.parse(storage.get(layoutKey('cpu_proc'))!)).toEqual({ version: layoutVersion, panels: [{ id: 'memory', span: 12, height: 'large', hidden: true, order: 0 }, { id: 'cpu', span: 6, height: 'medium', hidden: false, order: 1 }] })
  expect(loadLayout('cpu_proc', defaults, 'new-run')[0]).toMatchObject({ id: 'memory', height: 'large', hidden: true })
})
it.each(['{bad', 'null', '{"version":2,"panels":{}}', '{"version":2,"panels":[{"id":"cpu","span":13,"order":0}]}', '{"version":2,"panels":[{"id":"cpu","span":6,"order":0,"height":"huge"}]}', '{"version":2,"panels":[{"id":"cpu","span":6,"order":0},{"id":"cpu","span":6,"order":1}]}'])('rejects corrupt layout %s', (raw) => { storage.set(layoutKey('corrupt'), raw); expect(loadLayout('corrupt', defaults)).toEqual(defaults) })
it('migrates legacy instance layout once and ignores future changes to legacy keys', () => {
  storage.set('il.layout.instance-7', JSON.stringify({ version: 1, panels: [{ id: 'memory', span: 12, order: 0 }] }))
  expect(loadLayout('migration-feature', defaults, 'instance-7')[0]).toMatchObject({ id: 'memory', span: 12 })
  expect(storage.has(layoutKey('migration-feature'))).toBe(true)
  storage.set('il.layout.instance-8', JSON.stringify({ version: 1, panels: [] }))
  expect(loadLayout('migration-feature', defaults, 'instance-8')[0].id).toBe('memory')
})
it('appends new schema panels, removes old ones and uses updated metadata', () => {
  saveLayout('schema-change', [defaults[1], defaults[0]])
  expect(loadLayout('schema-change', [{ ...defaults[1], title: 'Updated' }, { ...defaults[0], id: 'new' }]).map((p) => p.title)).toEqual(['Updated', 'cpu'])
})
it('keeps the saved layout in memory when browser storage is blocked or full', () => {
  vi.stubGlobal('localStorage', { getItem: () => { throw Error('denied') }, setItem: () => { throw Error('full') } })
  expect(loadLayout('blocked-storage', defaults)).toEqual(defaults)
  saveLayout('blocked-storage', [{ ...defaults[0], span: 12 }])
  expect(loadLayout('blocked-storage', defaults)[0].span).toBe(12)
})
