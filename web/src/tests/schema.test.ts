import { expect, it } from 'vitest'
import type { ConfigSchema } from '../api/types'
import { fieldsFromSchema, formValues, parseForm, readConfigSchema, schemaDefaults } from '../forms/schema'

const schema: ConfigSchema = {
  type: 'object', required: ['interval', 'filter'],
  properties: {
    interval: { type: 'integer', minimum: 100, maximum: 2000, multipleOf: 100, default: 1000 },
    enabled: { type: 'boolean', default: false },
    mode: { oneOf: [{ const: 'host', title: 'Host' }, { const: 'process' }], default: 'host' },
    ids: { type: 'array', items: { type: 'integer' }, minItems: 1 },
    filter: { type: 'object', required: ['name'], properties: { name: { type: 'string', pattern: '^[a-z]+$', default: 'cpu' } } },
  },
}

it('creates controls and nested defaults from the schema', () => {
  const fields = fieldsFromSchema(schema)
  expect(fields.map(({ kind }) => kind)).toEqual(['integer', 'boolean', 'choice', 'array', 'object'])
  expect(fields[2].choices).toEqual([{ value: 'host', label: 'Host' }, { value: 'process', label: 'process' }])
  expect(fields[4].fields?.[0]).toMatchObject({ path: 'filter.name', required: true })
  expect(schemaDefaults(schema)).toEqual({ interval: 1000, enabled: false, mode: 'host', filter: { name: 'cpu' } })
})

it('converts input values without dropping existing config keys', () => {
  const values = formValues(schema, { ...schemaDefaults(schema), interval: '300', ids: [1, 2], extra: 7 })
  expect(values.ids).toBe('[1,2]')
  expect(parseForm(schema, values).data).toEqual({ interval: 300, enabled: false, mode: 'host', ids: [1, 2], filter: { name: 'cpu' }, extra: 7 })
})

it('reports invalid ranges, invalid nested text and malformed JSON by field', () => {
  const values = { interval: '50', filter: { name: '123' } }
  expect(parseForm(schema, values).errors.map(({ path }) => path)).toEqual(expect.arrayContaining(['interval', 'filter.name']))
  expect(parseForm(schema, { ...values, ids: '[1,' }).errors).toMatchObject([{ path: 'ids' }])
})

it('accepts exactly 64 KiB of config schema and rejects larger strings and objects', () => {
  const base = { type: 'object', properties: {}, description: '' }
  const overhead = JSON.stringify(base).length
  const boundary = { ...base, description: 'x'.repeat(64 * 1024 - overhead) }
  const oversized = { ...boundary, description: boundary.description + 'x' }
  expect(readConfigSchema(JSON.stringify(boundary))).toEqual(boundary)
  expect(readConfigSchema(boundary)).toEqual(boundary)
  expect(readConfigSchema(JSON.stringify(oversized))).toBeUndefined()
  expect(readConfigSchema(oversized)).toBeUndefined()
})

it('measures config schema as UTF-8 bytes and safely rejects non-JSON objects', () => {
  const multibyte = { type: 'object', properties: {}, description: '中'.repeat(22000) }
  expect(JSON.stringify(multibyte).length).toBeLessThan(64 * 1024)
  expect(readConfigSchema(multibyte)).toBeUndefined()
  expect(readConfigSchema(JSON.stringify(multibyte))).toBeUndefined()
  const circular = { type: 'object', properties: {}, self: {} }
  circular.self = circular
  expect(readConfigSchema(circular)).toBeUndefined()
  expect(readConfigSchema(undefined)).toBeUndefined()
})
