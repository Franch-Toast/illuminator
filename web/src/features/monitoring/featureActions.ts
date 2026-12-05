import { useRef, useState } from 'react'
import { useIsMutating, useMutation, useQuery } from '@tanstack/react-query'
import { ApiError, randomId } from '../../api/client'
import type { Feature, Operation } from '../../api/types'
import { api, featureQuery, invalidateResources, operationQuery, queryClient, stream, waitForOperation, OperationError } from '../../api/queries'

export function useFeatureAction(feature: Feature) {
  const lock = useRef(false)
  const request = useRef<{ signature: string; key: string }>()
  const [location, setLocation] = useState('')
  const progress = useQuery({ ...operationQuery(location), enabled: !!location }).data
  const mutationKey = ['feature-change', feature.id]
  const pending = useIsMutating({ mutationKey }) > 0
  const mutation = useMutation({
    mutationKey,
    mutationFn: async (change: { action: 'enable' | 'disable' | 'patch'; config?: Record<string, unknown>; revision?: number; force?: boolean }) => {
      const signature = JSON.stringify(change)
      if (request.current?.signature !== signature) request.current = { signature, key: randomId() }
      const key = request.current.key
      if (change.action === 'disable') stream.freeze(feature.id, feature.instances.flatMap((i) => i.stream_id ?? []))
      const result = change.action === 'enable' ? await api.enableFeature(feature.id, change.config, key)
        : change.action === 'disable' ? await api.disableFeature(feature.id, key)
        : await api.patchFeature(feature.id, change.revision ?? feature.revision, change.config ?? {}, change.force, key)
      let operation: Operation | undefined
      if (result.kind === 'accepted') { setLocation(result.location); operation = await waitForOperation(result, () => {}) }
      else queryClient.setQueryData(featureQuery(feature.id).queryKey, result.resource)
      const current = result.kind === 'completed' ? result.resource : await api.feature(feature.id)
      queryClient.setQueryData(featureQuery(feature.id).queryKey, current)
      if (change.action === 'enable') stream.releaseFrozen(feature.id)
      request.current = undefined
      return { feature: current, operation }
    },
    onSettled: async (_data, error) => {
      await invalidateResources()
      if (error) {
        if (error instanceof ApiError || error instanceof OperationError) request.current = undefined
        try {
          const current = await api.feature(feature.id)
          queryClient.setQueryData(featureQuery(feature.id).queryKey, current)
          if (current.instances.some((i) => i.state === 'running')) stream.releaseFrozen(feature.id)
        } catch { /* Keep the last actual snapshot until a retry succeeds. */ }
      }
    },
  })
  const run = async (action: 'enable' | 'disable' | 'patch', config?: Record<string, unknown>, revision?: number, force?: boolean) => {
    if (lock.current || queryClient.isMutating({ mutationKey })) throw new Error('已有操作正在执行')
    lock.current = true; setLocation('')
    try { return await mutation.mutateAsync({ action, config, revision, force }) }
    finally { lock.current = false }
  }
  return { run, busy: pending || ['enabling', 'disabling'].includes(feature.state), error: mutation.error, progress }
}
