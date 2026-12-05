import { useRef, useState } from 'react'
import { useMutation } from '@tanstack/react-query'
import type { PendingOperation } from '../api/client'
import type { Operation } from '../api/types'
import { invalidateResources, waitForOperation } from '../api/queries'

const operationText: Record<Operation['state'], string> = {
  pending: '排队中', running: '执行中', succeeded: '已完成', failed: '失败', cancelled: '已取消',
}

export function useOperation() {
  const [progress, setProgress] = useState<Operation>()
  const running = useRef(false)
  const mutation = useMutation({
    mutationFn: async (submit: () => Promise<PendingOperation>) => {
      const pending = await submit()
      const operation = await waitForOperation(pending, setProgress)
      return { operation, instanceId: pending.instanceId }
    },
    onSettled: async () => { await invalidateResources() },
  })
  const run = async (submit: () => Promise<PendingOperation>) => {
    if (running.current) throw new Error('已有操作正在执行')
    running.current = true
    setProgress(undefined)
    try { return await mutation.mutateAsync(submit) }
    finally { running.current = false }
  }
  return { run, busy: mutation.isPending, progress, error: mutation.error }
}

export function OperationProgress({ busy, progress }: { busy: boolean; progress?: Operation }) {
  if (!busy) return null
  return <div className="op-progress" role="status">
    <progress aria-label="操作进度" />
    <span>{progress ? operationText[progress.state] : '正在提交…'}</span>
  </div>
}
