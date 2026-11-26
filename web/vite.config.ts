import { defineConfig } from 'vite'
import tailwindcss from '@tailwindcss/vite'

export default defineConfig({
  plugins: [tailwindcss()],
  server: {
    port: 5173,
    proxy: {
      '/api': { target: 'http://127.0.0.1:8090', ws: true },
    },
  },
  worker: {
    format: 'es',
  },
  build: {
    target: 'es2022',
  },
})
