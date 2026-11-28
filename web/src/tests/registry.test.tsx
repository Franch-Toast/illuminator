import { expect, it } from 'vitest'
import { renderToStaticMarkup } from 'react-dom/server'
import { JsonPanel, resolvePanel } from '../panels/registry'
import { mergePanels, normalizeUiSchema } from '../panels/model'
import { StreamPoints } from '../ws/points'

const panel = { id: 'test', type: 'new-panel', title: 'Test', span: 12, query: { metric: 'cpu' } }

it('renders unknown panel types as read-only JSON', () => {
  const Panel = resolvePanel('future-chart')
  expect(Panel).toBe(JsonPanel)
  expect(resolvePanel('__proto__')).toBe(JsonPanel)
  expect(resolvePanel('stat')).not.toBe(resolvePanel('gauge'))
  const html = renderToStaticMarkup(<Panel panel={panel} points={new StreamPoints()} theme="dark" timeRange={600} instanceId="1" frozen={false} />)
  expect(html).toContain('此面板类型需要更新前端')
  expect(html).toContain('new-panel')
})

it('rejects malformed panel schemas and keeps existing panel order', () => {
  expect(normalizeUiSchema('{broken')).toBeUndefined()
  expect(normalizeUiSchema({ version: 1, panels: [{ ...panel, span: 13 }] })).toBeUndefined()
  expect(mergePanels([panel], [{ ...panel, id: 'new' }, { ...panel, title: 'Updated' }]).map(({ title }) => title)).toEqual(['Updated', 'Test'])
})

it('prioritizes explicit summary and filters excluded labels without changing wire queries', async () => {
  const { summarySpecs, matches, formatValue } = await import('../panels/model')
  const base = { version: 1, title: 'CPU', panels: [{ ...panel, type: 'stat' }] }
  expect(summarySpecs(base)).toMatchObject([{ metric: 'cpu', stat: 'last' }])
  expect(summarySpecs({ ...base, summary: [] })).toEqual([])
  expect(summarySpecs({ ...base, summary: Array.from({ length: 6 }, () => ({ metric: 'cpu', stat: 'max' as const })) })).toHaveLength(4)
  const spec = { ...panel, query: { metric: 'cpu', exclude_labels: { cpu: 'total' } } }
  const series = { entry: { id: 1, instanceId: 1, metric: 'cpu', labels: { cpu: 'total' }, type: 2, unit: 'percent', deleted: false }, points: [] }
  expect(matches(spec, series)).toBe(false)
  expect(matches(spec, { ...series, entry: { ...series.entry, labels: { cpu: '0' } } })).toBe(true)
  expect(formatValue(42, 'per_second')).toBe('42/s')
})
