import { createRoot } from 'react-dom/client'
import { QueryClientProvider } from '@tanstack/react-query'
import { Layout } from './app/Layout'
import { queryClient } from './app/queries'
import './app/style.css'

const root = document.getElementById('root')
if (!root) throw new Error('Missing dashboard mount point')

createRoot(root).render(
  <QueryClientProvider client={queryClient}>
    <Layout />
  </QueryClientProvider>,
)
