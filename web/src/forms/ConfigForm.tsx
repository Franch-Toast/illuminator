import { useEffect, useId, useState } from 'react'
import { Controller, useForm, type Control, type FieldErrors, type UseFormRegister } from 'react-hook-form'
import type { ConfigSchema } from '../api/types'
import { ApiError } from '../api/client'
import { Button, Input } from '../components/ui/primitives'
import { fieldsFromSchema, formValues, parseForm, type Field } from './schema'

type Values = Record<string, unknown>

interface Props {
  schema: ConfigSchema
  config: Values
  revision?: number
  layout?: Record<string, unknown>
  busy: boolean
  submit: (config: Values, revision?: number, force?: boolean) => Promise<number | undefined>
  reload?: () => Promise<{ config: Values; revision: number }>
}

export function ConfigForm({ schema, config, revision, layout, busy, submit, reload }: Props) {
  const [baseline, setBaseline] = useState(revision)
  const [error, setError] = useState<unknown>()
  const [confirmation, setConfirmation] = useState('')
  const [reloading, setReloading] = useState(false)
  const { control, register, handleSubmit, reset, setError: setFieldError, clearErrors, formState } = useForm<Values>({
    defaultValues: formValues(schema, config),
  })
  useEffect(() => {
    if (!formState.isDirty && revision !== baseline) {
      reset(formValues(schema, config))
      setBaseline(revision)
    }
  }, [baseline, config, formState.isDirty, reset, revision, schema])

  const save = (force = false) => handleSubmit(async (values) => {
    setConfirmation('')
    clearErrors()
    const parsed = parseForm(schema, values)
    if (!parsed.data) {
      parsed.errors.forEach(({ path, message }) => setFieldError(path || 'root', { message }))
      return
    }
    setError(undefined)
    try {
      const applied = await submit(parsed.data, baseline, force)
      reset(formValues(schema, parsed.data))
      setBaseline(applied ?? baseline)
      setConfirmation(applied === undefined ? '操作已完成' : `已应用 rev-${applied}`)
    } catch (caught) {
      if (caught instanceof ApiError) {
        caught.problem.errors?.forEach(({ path, message }) =>
          setFieldError(path.replace(/^\//, '').replaceAll('/', '.') || 'root', { message }))
      }
      setError(caught)
    }
  })

  const refresh = async () => {
    if (!reload) return
    setReloading(true)
    try {
      const current = await reload()
      reset(formValues(schema, current.config))
      setBaseline(current.revision)
      setError(undefined)
    } catch (caught) {
      setError(caught)
    } finally {
      setReloading(false)
    }
  }

  const fields = fieldsFromSchema(schema)
  const order = Array.isArray(layout?.order) ? layout.order.filter((item): item is string => typeof item === 'string') : []
  const groups = Array.isArray(layout?.groups) ? layout.groups as { title?: unknown; fields?: unknown }[] : []
  const help = layout?.help && typeof layout.help === 'object' ? layout.help as Record<string, unknown> : {}
  const byName = new Map(fields.map((field) => [field.name, {
    ...field, help: typeof help[field.name] === 'string' ? help[field.name] as string : field.help,
  }]))
  const conflict = error instanceof ApiError && error.revisionConflict ? error : undefined
  const highlighted = new Set(Object.keys(conflict?.problem.diff ?? {}))
  const render = (field: Field) => <FormField key={field.path} {...{ field, control, register, highlighted, errors: formState.errors }} />
  return <form className="config-form" noValidate onSubmit={save()} aria-busy={busy || reloading}>
    {error instanceof Error && <div className="alert alert-error" role="alert">
      <strong>{error.message}</strong>
      {error instanceof ApiError && error.problem.detail && error.problem.detail !== error.message && <p>{error.problem.detail}</p>}
      {conflict?.problem.diff && <pre>{JSON.stringify(conflict.problem.diff, null, 2)}</pre>}
      {conflict && <div className="actions">
        <Button variant="outline" onClick={refresh} disabled={!reload || busy || reloading}>重新加载</Button>
        <Button variant="danger" onClick={save(true)} disabled={busy || reloading}>以我为准覆盖</Button>
      </div>}
    </div>}
    <fieldset disabled={busy || reloading}>
      {groups.map((group, index) => {
        if (!group || !Array.isArray(group.fields)) return null
        const selected = group.fields.flatMap((name) => {
          const field = typeof name === 'string' ? byName.get(name) : undefined
          if (!field) return []
          byName.delete(field.name)
          return [field]
        })
        return selected.length > 0 && <fieldset key={index} className="field-group">
          {typeof group.title === 'string' && <legend>{group.title}</legend>}
          {selected.map(render)}
        </fieldset>
      })}
      {[...new Set([...order, ...byName.keys()])].flatMap((name) => {
        const field = byName.get(name)
        return field ? [render(field)] : []
      })}
    </fieldset>
    {formState.errors.root?.message && <p className="field-error" role="alert">{formState.errors.root.message}</p>}
    {confirmation && <p className="notice" role="status">{confirmation}</p>}
    {revision !== undefined && <p className="muted">基线 rev-{baseline}</p>}
    <Button type="submit" disabled={busy || reloading || !!conflict || (revision !== undefined && !formState.isDirty)}>
      {busy ? '正在应用…' : revision === undefined ? '创建并启动' : '应用配置'}
    </Button>
  </form>
}

function FormField({ field, control, register, errors, highlighted }: {
  field: Field; control: Control<Values>; register: UseFormRegister<Values>; errors: FieldErrors<Values>; highlighted: Set<string>
}) {
  const id = useId()
  const error = errorAt(errors, field.path)
  const conflict = highlighted.has(field.path) || highlighted.has(field.name)
  const inputProps = { id, 'aria-invalid': !!error, 'aria-describedby': field.help || error ? `${id}-help` : undefined }
  const { schema } = field
  if (field.fields) return <fieldset className={conflict ? 'field-group conflicting-field' : 'field-group'}>
    <legend>{field.title}</legend>
    {field.help && <p className="muted">{field.help}</p>}
    {error && <p className="field-error" role="alert">{error}</p>}
    {field.fields.map((child) => <FormField key={child.path} field={child} {...{ control, register, errors, highlighted }} />)}
  </fieldset>

  return <div className={conflict ? "form-field conflicting-field" : "form-field"}>
    <label htmlFor={id}>{field.title}{field.required && <span aria-hidden="true"> *</span>}</label>
    {field.kind === 'choice' || field.kind === 'boolean' ?
      <Controller control={control} name={field.path} render={({ field: input }) => {
        const choices = field.choices ?? [{ value: true, label: '启用' }, { value: false, label: '关闭' }]
        const index = choices.findIndex((option) => option.value === input.value)
        return <select {...inputProps} required={field.required} className="field" ref={input.ref}
          value={index < 0 ? '' : String(index)} onBlur={input.onBlur}
          onChange={(event) => { input.onChange(event.target.value === '' ? null : choices[Number(event.target.value)].value) }}>
          <option value="" disabled={field.required}>请选择</option>
          {choices.map((option, index) => <option value={index} key={index}>{option.label}</option>)}
        </select>
      }} /> : field.kind === 'array' || field.kind === 'json' ?
      <textarea {...inputProps} {...register(field.path)} className="field" rows={3} spellCheck={false}
        required={field.required} placeholder={field.kind === 'array' ? '[]' : '{}'} /> :
      <Input {...inputProps} {...register(field.path)} type={field.kind === 'number' || field.kind === 'integer' ? 'number' : 'text'}
        required={field.required} min={schema.minimum} max={schema.maximum}
        step={schema.multipleOf ?? (field.kind === 'integer' ? 1 : 'any')} />}
    {(field.help || error) && <div id={`${id}-help`} className={error ? 'field-error' : 'muted'}>
      {error ?? field.help}
    </div>}
  </div>
}

function errorAt(errors: FieldErrors<Values>, path: string) {
  let value: unknown = errors
  for (const segment of path.split('.')) {
    value = value && typeof value === 'object' ? (value as Record<string, unknown>)[segment] : undefined
  }
  return value && typeof value === 'object' && 'message' in value ? String(value.message) : undefined
}
