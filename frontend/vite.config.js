import { defineConfig } from 'vite'
import react from '@vitejs/plugin-react'

export default defineConfig({
  plugins: [react()],
  // Puerto propio para no chocar con otros proyectos de Vite (que usan 5173).
  server: { port: 5180, strictPort: true },
})
