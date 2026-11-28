import { useEffect, useRef } from 'react'
import uPlot from 'uplot'
import 'uplot/dist/uPlot.min.css'
import type { Gap } from '../ws/points'

type Model = {
  data: uPlot.AlignedData
  names: string[]
  gaps: Gap[]
  min?: number
  max?: number
}
export type ChartReader<T> = (update: (data: T) => void) => () => void

export default function TimeChart({ read, unit, theme, mini = false }: {
  read: ChartReader<Model>; unit?: string; theme: string; mini?: boolean
}) {
  const element = useRef<HTMLDivElement>(null)
  useEffect(() => {
    const mount = element.current
    if (!mount) return
    let chart: uPlot | undefined
    let signature = ''
    let gaps: Gap[] = []
    const css = getComputedStyle(mount)
    const axis = css.getPropertyValue('--chart-axis').trim()
    const grid = css.getPropertyValue('--chart-grid').trim()
    const palette = Array.from({ length: 5 }, (_, index) => css.getPropertyValue(`--chart-series-${index + 1}`).trim())
    const setSize = () => chart?.setSize({ width: Math.max(1, mount.clientWidth), height: mount.clientHeight })
    const resize = new ResizeObserver(setSize)
    resize.observe(mount)
    const unsubscribe = read((model) => {
      gaps = model.gaps
      const nextSignature = JSON.stringify([model.names, model.min, model.max])
      if (chart && signature === nextSignature) {
        chart.setData(model.data)
        return
      }
      chart?.destroy()
      signature = nextSignature
      const options: uPlot.Options = {
        width: Math.max(1, mount.clientWidth), height: Math.max(1, mount.clientHeight),
        legend: { show: false },
        padding: mini ? [4, 2, 4, 2] : undefined,
        axes: mini ? [{ show: false }, { show: false }] : [
          { stroke: axis, grid: { stroke: grid }, ticks: { stroke: grid } },
          { stroke: axis, grid: { stroke: grid }, ticks: { stroke: grid }, values: (_self, values) => values.map((v) => unit === 'percent' ? `${v}%` : String(v)) },
        ],
        scales: {
          y: model.min === undefined && model.max === undefined ? {} : {
            range: (_self, min, max) => [model.min ?? min, model.max ?? max],
          },
        },
        series: [{}, ...model.names.map((label, index) => ({
          label, stroke: palette[index % palette.length], width: 2, spanGaps: false, points: { show: false },
        }))],
        hooks: {
          drawClear: [(u) => {
            const { ctx, bbox } = u
            ctx.save()
            ctx.fillStyle = 'rgba(132, 140, 155, 0.22)'
            for (const gap of gaps) {
              const start = gap.from === undefined ? bbox.left : u.valToPos(gap.from, 'x', true)
              const end = gap.to === undefined ? bbox.left + bbox.width : u.valToPos(gap.to, 'x', true)
              const left = Math.max(bbox.left, start)
              const right = Math.min(bbox.left + bbox.width, end)
              if (right >= left) ctx.fillRect(left, bbox.top, Math.max(2, right - left), bbox.height)
            }
            ctx.restore()
          }],
        },
      }
      chart = new uPlot(options, model.data, mount)
    })
    return () => {
      resize.disconnect()
      unsubscribe()
      chart?.destroy()
    }
  }, [read, unit, theme, mini])
  return <div className="chart" ref={element} role="img" aria-label="实时指标时序图" />
}
