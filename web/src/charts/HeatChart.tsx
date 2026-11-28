import { useEffect, useRef } from 'react'
import { init, use } from 'echarts/core'
import { BarChart, GaugeChart, HeatmapChart, PieChart } from 'echarts/charts'
import { GridComponent, TooltipComponent, VisualMapComponent } from 'echarts/components'
import { CanvasRenderer } from 'echarts/renderers'
import type { ChartReader } from './TimeChart'

use([GaugeChart, BarChart, GaugeChart, HeatmapChart, PieChart, GridComponent, TooltipComponent, VisualMapComponent, CanvasRenderer])

export interface HeatData {
  names: string[]
  times: string[]
  values: [number, number, number][]
  min: number
  max: number
}
export interface AggregateData { names: string[]; values: number[] }

export default function HeatChart({ read, theme, type = 'heatmap' }: {
  read: ChartReader<HeatData | AggregateData>; theme: string; type?: 'heatmap' | 'bar' | 'pie' | 'gauge'
}) {
  const ref = useRef<HTMLDivElement>(null)
  useEffect(() => {
    const mount = ref.current
    if (!mount) return
    const css = getComputedStyle(mount)
    const color = (name: string) => css.getPropertyValue(name).trim()
    const axis = color('--chart-axis')
    const grid = color('--chart-grid')
    const palette = Array.from({ length: 5 }, (_, i) => color(`--chart-series-${i + 1}`))
    const chart = init(mount)
    const observer = new ResizeObserver(() => chart.resize())
    observer.observe(mount)
    const unsubscribe = read((data) => {
      const common = { animation: false, color: palette, textStyle: { color: axis }, tooltip: { confine: true } }
      if (type === 'heatmap' && 'times' in data) {
        chart.setOption({
          ...common,
          grid: { top: 10, left: 58, right: 12, bottom: 41 },
          xAxis: { type: 'category', data: data.times, axisLabel: { color: axis, hideOverlap: true }, axisLine: { lineStyle: { color: grid } } },
          yAxis: { type: 'category', data: data.names, axisLabel: { color: axis, width: 50, overflow: 'truncate' } },
          visualMap: { min: data.min, max: data.max, orient: 'horizontal', left: 'center', bottom: 0, calculable: false,
            textStyle: { color: axis }, inRange: { color: [color('--heat-low'), palette[0], palette[1]] } },
          series: [{ type: 'heatmap', data: data.values, progressive: 1000 }],
        })
      } else if (type === 'gauge' && !('times' in data)) {
        chart.setOption({ ...common, series: [{ type: 'gauge', min: 0, max: 100, radius: '85%', progress: { show: true }, axisLabel: { color: axis }, detail: { color: axis, formatter: '{value}%' }, data: data.values.length ? [{ name: data.names[0], value: Math.round(data.values[0] * 100) / 100 }] : [] }] })
      } else if (type === 'pie' && !('times' in data)) {
        chart.setOption({ ...common, series: [{ type: 'pie', radius: ['38%', '70%'],
          label: { color: axis }, data: data.names.map((name, index) => ({ name, value: data.values[index] })) }] })
      } else if (type === 'bar' && !('times' in data)) {
        chart.setOption({ ...common, grid: { top: 10, left: 48, right: 12, bottom: 43 },
          xAxis: { type: 'category', data: data.names, axisLabel: { color: axis, hideOverlap: true } },
          yAxis: { type: 'value', axisLabel: { color: axis }, splitLine: { lineStyle: { color: grid } } },
          series: [{ type: 'bar', data: data.values }],
        })
      }
    })
    return () => {
      unsubscribe()
      observer.disconnect()
      chart.dispose()
    }
  }, [read, theme, type])
  return <div className="chart" ref={ref} role="img" aria-label={type === 'heatmap' ? '实时指标热力图' : '指标聚合图'} />
}
