<script lang="ts">
  import { onMount } from 'svelte';

  let available = $state(false);
  let closed = $state(false);
  let error = $state('');

  onMount(async () => {
    try {
      available = (await (await fetch('/quit')).json()).available === true;
    } catch {
      available = false;
    }
  });

  async function quit() {
    if (!window.confirm('Quit the app? A forecast that is still running will be lost.')) return;
    error = '';
    try {
      const res = await fetch('/quit', { method: 'POST', headers: { 'x-pareto-client': 'ui' } });
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      closed = true;
    } catch {
      error = 'Could not quit. Close the app’s black window instead.';
    }
  }
</script>

{#if available}<button type="button" onclick={quit}>Quit app</button>{/if}
{#if error}<p role="alert">{error}</p>{/if}
{#if closed}
  <div class="closed" role="alertdialog" aria-label="App closed">
    <p>The app has closed. You can close this tab.</p>
    <p class="muted">To use it again, start ParetoNBD.exe.</p>
  </div>
{/if}

<style>
  .closed {
    position: fixed;
    inset: 0;
    z-index: 100;
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    background: var(--bg);
    text-align: center;
  }
  .muted {
    color: var(--muted);
  }
</style>
