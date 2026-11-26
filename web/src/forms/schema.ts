import { z } from 'zod'
import type { ConfigSchema, SchemaProperty } from '../api/types'

export type Scalar = string | number | boolean
export interface Choice { value: Scalar; label: string }
export interface Field {
  name: string
  path: string
  kind: NonNullable<SchemaProperty['type']> | 'choice' | 'json'
  title: string
  help?: string
  required: boolean
  schema: SchemaProperty
  fields?: Field[]
  choices?: Choice[]
}

export function readConfigSchema(raw: unknown): ConfigSchema | undefined {
  try {
    const json = typeof raw === 'string' ? raw : JSON.stringify(raw)
    if (!json || new TextEncoder().encode(json).byteLength > 64 * 1024) return
    const schema = (typeof raw === 'string' ? JSON.parse(raw) : raw) as ConfigSchema | undefined
    if (schema?.type !== 'object' || (schema.properties !== undefined &&
      (!schema.properties || Array.isArray(schema.properties) || typeof schema.properties !== 'object'))) return
    return schema
  } catch { return undefined }
}

export function choicesFor(schema: SchemaProperty): Choice[] | undefined {
  if (schema.enum?.length) return schema.enum.map((value) => ({ value, label: String(value) }))
  if (schema.oneOf?.length && schema.oneOf.every((option) => option.const !== undefined || option.enum?.length === 1)) {
    return schema.oneOf.map((option) => {
      const value = option.const ?? option.enum![0]
      return { value, label: option.title ?? String(value) }
    })
  }
  return undefined
}

export function fieldsFromSchema(schema: ConfigSchema | SchemaProperty, prefix = '', depth = 0): Field[] {
  return Object.entries(schema.properties ?? {}).map(([name, property]) => {
    const path = prefix ? `${prefix}.${name}` : name
    const choices = choicesFor(property)
    const kind = choices ? 'choice' : property.type ?? 'json'
    const required = schema.required?.includes(name) ?? false
    return {
      name, path, kind: kind === 'object' && depth > 0 ? 'json' : kind,
      schema: property, required, choices,
      title: property.title ?? name, help: property.description,
      fields: kind === 'object' && depth === 0 ? fieldsFromSchema(property, path, depth + 1) : undefined,
    }
  })
}

export function zodFromSchema(schema: SchemaProperty): z.ZodTypeAny {
  const choices = choicesFor(schema)
  if (choices) {
    return z.any().refine((value) => choices.some((choice) => value === choice.value), '请选择有效值')
  }
  if (schema.const !== undefined) return z.literal(schema.const)
  if (schema.oneOf?.length) {
    const validators = schema.oneOf.map(zodFromSchema)
    return z.any().refine((value) => validators.filter((validator) => validator.safeParse(value).success).length === 1, '值必须恰好匹配一个允许的结构')
  }
  switch (schema.type) {
    case 'object': {
      const fields = Object.fromEntries(Object.entries(schema.properties ?? {}).map(([name, child]) => {
        const field = zodFromSchema(child)
        return [name, schema.required?.includes(name) ? field : field.optional()]
      }))
      const object = z.object(fields)
      return schema.additionalProperties === false ? object.strict() : object.passthrough()
    }
    case 'array': {
      let array = z.array(schema.items ? zodFromSchema(schema.items) : z.unknown())
      if (schema.minItems !== undefined) array = array.min(schema.minItems)
      if (schema.maxItems !== undefined) array = array.max(schema.maxItems)
      return array
    }
    case 'integer':
    case 'number': {
      let number = z.number({ required_error: '请输入数值', invalid_type_error: '请输入有效数值' }).finite()
      if (schema.type === 'integer') number = number.int('请输入整数')
      if (schema.minimum !== undefined) number = number.min(schema.minimum, `最小值为 ${schema.minimum}`)
      if (schema.maximum !== undefined) number = number.max(schema.maximum, `最大值为 ${schema.maximum}`)
      if (schema.multipleOf !== undefined && schema.multipleOf > 0) number = number.multipleOf(schema.multipleOf, `必须是 ${schema.multipleOf} 的倍数`)
      return number
    }
    case 'boolean':
      return z.boolean({ required_error: '请选择开关状态' })
    case 'string': {
      let string = z.string({ required_error: '必填' })
      if (schema.minLength !== undefined) string = string.min(schema.minLength, `至少 ${schema.minLength} 个字符`)
      if (schema.maxLength !== undefined) string = string.max(schema.maxLength, `最多 ${schema.maxLength} 个字符`)
      if (schema.pattern !== undefined) {
        try { string = string.regex(new RegExp(schema.pattern), '格式不符合要求') }
        catch { return z.never({ invalid_type_error: '插件配置包含无效正则表达式' }) }
      }
      return string
    }
    default:
      return z.unknown()
  }
}

function numericInput(value: unknown) {
  if (typeof value !== 'string') return value
  return value.trim() === '' ? undefined : Number(value)
}

export function schemaDefaults(schema: ConfigSchema | SchemaProperty): Record<string, unknown> {
  return Object.fromEntries(Object.entries(schema.properties ?? {}).flatMap(([name, child]) => {
    if (child.default !== undefined) return [[name, child.default]]
    if (child.type === 'object') {
      const defaults = schemaDefaults(child)
      if (Object.keys(defaults).length) return [[name, defaults]]
    }
    return []
  }))
}

export function formValues(
  schema: ConfigSchema | SchemaProperty, config: Record<string, unknown>, prefix = '', depth = 0,
): Record<string, unknown> {
  const values = { ...config }
  for (const field of fieldsFromSchema(schema, prefix, depth)) {
    const value = config[field.name]
    if (value === undefined) continue
    if (field.kind === 'array' || field.kind === 'json') values[field.name] = JSON.stringify(value)
    if (field.fields && value && typeof value === 'object') {
      values[field.name] = formValues(field.schema, value as Record<string, unknown>, field.path, depth + 1)
    }
  }
  return values
}

export function parseForm(schema: ConfigSchema, values: Record<string, unknown>) {
  const malformed: string[] = []
  function parse(fields: Field[], input: Record<string, unknown>) {
    const output = { ...input }
    for (const field of fields) {
      const value = input[field.name]
      if (value === null && (field.kind === 'choice' || field.kind === 'boolean')) {
        delete output[field.name]
        continue
      }
      if (field.fields && value && typeof value === 'object') {
        output[field.name] = parse(field.fields, value as Record<string, unknown>)
      } else if (typeof value === 'string' && (field.kind === 'array' || field.kind === 'json')) {
        try { output[field.name] = value.trim() ? JSON.parse(value) : undefined }
        catch { malformed.push(field.path) }
      } else if (field.kind === 'number' || field.kind === 'integer') {
        output[field.name] = numericInput(value)
      }
    }
    return output
  }
  const output = parse(fieldsFromSchema(schema), values)
  if (malformed.length) return { data: undefined, errors: malformed.map((path) => ({ path, message: '请输入有效 JSON' })) }
  const result = zodFromSchema(schema).safeParse(output)
  if (result.success) return { data: result.data as Record<string, unknown>, errors: [] }
  return { data: undefined, errors: result.error.issues.map((issue) => ({
    path: issue.path.join('.'), message: issue.message,
  })) }
}
