// @vitest-environment jsdom
import '@testing-library/jest-dom/vitest'
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { cleanup, fireEvent, render, screen, waitFor, within } from '@testing-library/react'
import userEvent from '@testing-library/user-event'
import { QueryClientProvider } from '@tanstack/react-query'
import type { WorkerInput, WorkerOutput } from '../workers/decode.worker'
import { decodeFrame, type SeriesEntry } from '../ws/protocol'
vi.hoisted(() => vi.stubEnv('VITE_MOCK', '1'))
vi.mock('../charts/TimeChart', () => ({ default: () => <div role="img" aria-label="趋势图" /> }))
vi.mock('../charts/HeatChart', () => ({ default: () => <div role="img" aria-label="热力图" /> }))
import { AppShell } from '../app/AppShell'
import { api, queryClient, stream } from '../api/queries'
import { mockControl } from '../api/mock'
import { useView } from '../state/view'
class DecodeWorker {
  onmessage: ((event: { data: WorkerOutput }) => void) | null = null
  dictionary = new Map<number, SeriesEntry>()
  postMessage(data: WorkerInput) {
    if (data.kind === 'reset') { this.dictionary.clear(); return }
    if (data.kind !== 'frame') return
    const message = decodeFrame(data.buffer, data.header, this.dictionary)
    if (message.type === 'dict') for (const entry of message.entries) { if (entry.deleted) this.dictionary.delete(entry.id); else this.dictionary.set(entry.id, entry) }
    this.onmessage?.({ data: { kind: 'frame', header: data.header, generation: data.generation, message } })
  }
  terminate() {}
}
beforeEach(async () => {
  vi.stubGlobal('Worker', DecodeWorker)
  vi.stubGlobal('ResizeObserver', class { observe() {} disconnect() {} unobserve() {} })
  mockControl.failNext = ''; mockControl.queueFull = false
  queryClient.clear(); queryClient.setDefaultOptions({ queries: { retry: false }, mutations: { retry: false } })
  stream.points.clear(); stream.retired.clear()
  useView.setState({ selection: '', connection: 'connecting', streamError: '', theme: 'dark' })
  const result = await api.enableFeature('cpu_proc')
  if (result.kind === 'accepted') await new Promise((resolve) => setTimeout(resolve, 900))
})
afterEach(() => { cleanup(); stream.stop(); queryClient.clear(); vi.restoreAllMocks(); vi.unstubAllGlobals() })
function mount() { return render(<QueryClientProvider client={queryClient}><AppShell /></QueryClientProvider>) }
const cpuPage = async (user: ReturnType<typeof userEvent.setup>) => { await user.click(await within(screen.getByRole('complementary', { name: '功能导航' })).findByRole('button', { name: /CPU \/ proc/ })); await screen.findByRole('heading', { name: 'CPU 监控' }) }
it('keeps switch and navigation separate, shows first-sample wait and filters search', async () => {
  const user = userEvent.setup(); const enable = vi.spyOn(api, 'enableFeature'); mount()
  await screen.findByRole('heading', { name: '性能概览' })
  await cpuPage(user)
  expect(enable).not.toHaveBeenCalled()
  const input = screen.getByRole('searchbox', { name: '搜索功能' })
  await user.type(input, 'unmatched')
  expect(screen.getByText('没有匹配的功能')).toBeInTheDocument()
})
it('sends one disable while pending, freezes chart and enables with a new stream', async () => {
  const user = userEvent.setup(); const disable = vi.spyOn(api, 'disableFeature'); mount(); await cpuPage(user)
  await waitFor(() => expect(stream.points.snapshot().series.length).toBeGreaterThan(0))
  const oldId = (await api.feature('cpu_proc')).instances[0].stream_id
  const toggle = screen.getByRole('checkbox', { name: '停用 CPU / proc' })
  await user.click(toggle); fireEvent.click(toggle)
  expect(disable).toHaveBeenCalledTimes(1)
  expect(toggle).toBeDisabled()
  await screen.findByText(/已停用 · 冻结快照/, {}, { timeout: 5000 })
  expect(stream.retired.get('cpu_proc')?.points.snapshot().series.length).toBeGreaterThan(0)
  await waitFor(() => expect(screen.getByRole('button', { name: '重新启用' })).toBeEnabled(), { timeout: 5000 })
  await user.click(screen.getByRole('button', { name: '重新启用' }))
  await waitFor(async () => { const current = (await api.feature('cpu_proc')).instances[0]?.stream_id; expect(current).toBeDefined(); expect(current).not.toBe(oldId) }, { timeout: 5000 })
  await waitFor(() => expect(stream.retired.has('cpu_proc')).toBe(false))
}, 15000)
it('keeps the actual enabled snapshot when disable fails and allows a new retry', async () => {
  const user = userEvent.setup(); mount(); await cpuPage(user)
  mockControl.failNext = 'disable'
  await user.click(screen.getByRole('checkbox', { name: '停用 CPU / proc' }))
  await waitFor(() => expect(screen.getByRole('checkbox', { name: '停用 CPU / proc' })).toBeEnabled(), { timeout: 5000 })
  expect((await api.feature('cpu_proc')).state).toBe('enabled')
  expect(screen.getAllByText(/模拟执行失败/).length).toBeGreaterThan(0)
  expect(stream.retired.has('cpu_proc')).toBe(false)
}, 10000)
it('supports keyboard Sheet focus trap, escape close and focus restoration', async () => {
  const user = userEvent.setup(); mount(); await cpuPage(user)
  const settings = screen.getByRole('button', { name: '功能设置' })
  settings.focus(); await user.keyboard('{Enter}')
  const dialog = await screen.findByRole('dialog', { name: /功能设置/ })
  expect(dialog).toContainElement(document.activeElement as HTMLElement)
  await user.click(within(dialog).getByRole('tab', { name: '运行统计' }))
  expect(within(dialog).getByText('调度耗时 (µs)')).toBeInTheDocument()
  await user.keyboard('{Escape}')
  await waitFor(() => expect(screen.queryByRole('dialog')).not.toBeInTheDocument())
  expect(settings).toHaveFocus()
})
it('shows disabled guidance without subscriptions and keyboard layout alternatives', async () => {
  const user = userEvent.setup(); mount(); await cpuPage(user)
  await user.click(screen.getByRole('button', { name: '编辑布局' }))
  const previous = screen.getByRole('button', { name: '每核占用 前移' })
  previous.focus(); await user.keyboard('{Enter}')
  expect(screen.getByText('每核占用 已移至第 1 位')).toBeInTheDocument()
  await user.click(screen.getByRole('button', { name: /CPU \/ eBPF/ }))
  expect(screen.getByRole('heading', { name: '尚未启用此功能' })).toBeInTheDocument()
  expect(screen.getByRole('button', { name: '启用功能' })).toBeDisabled()
  expect(stream.subscriptions.snapshot().instanceIds).toEqual([])
})

it('shows waiting for the first sample before data arrives', async () => {
  const { FeaturePage } = await import('../features/monitoring/FeaturePage')
  const feature = await api.feature('cpu_proc')
  stream.points.clear()
  render(<QueryClientProvider client={queryClient}><FeaturePage feature={feature} settings={() => {}} /></QueryClientProvider>)
  expect(screen.getAllByText('等待采样').length).toBeGreaterThan(0)
})
