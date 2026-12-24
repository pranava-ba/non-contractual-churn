import { sveltekit } from '@sveltejs/kit/vite';
import { svelteTesting } from '@testing-library/svelte/vite';
import { defineConfig } from 'vitest/config';

export default defineConfig({
  plugins: [sveltekit(), svelteTesting()],
  // echarts is only reached through dynamic import(), so Vite's dev dep scan misses it. Without
  // this it re-optimises mid-first-load and the page mixes old/new svelte chunks, logging an
  // uncaught "Cannot read properties of undefined (reading 'call')" (dev only; prod is clean).
  optimizeDeps: {
    include: ['echarts/core', 'echarts/charts', 'echarts/components', 'echarts/renderers']
  },
  test: {
    environment: 'jsdom',
    include: ['tests/**/*.test.ts'],
    setupFiles: ['tests/setup.ts']
  }
});
