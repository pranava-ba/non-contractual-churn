<script lang="ts">
  import { goto } from '$app/navigation';
  import { onMount } from 'svelte';
  import { LOAD_SAMPLE_EVENT } from '$lib/sample';
  import Tutorial from './Tutorial.svelte';

  const KEY = 'pnbd.tutorial.hidden';

  let open = $state(false);
  let hideNext = $state(false);

  // localStorage can throw (private windows, blocked site data): the tour then simply shows on
  // every visit, which is the safe failure.
  function isHidden(): boolean {
    try {
      return localStorage.getItem(KEY) === '1';
    } catch {
      return false;
    }
  }
  function remember(hide: boolean) {
    try {
      if (hide) localStorage.setItem(KEY, '1');
      else localStorage.removeItem(KEY);
    } catch {
      /* not persisted */
    }
  }

  onMount(() => {
    hideNext = isHidden();
    if (!hideNext) open = true;
  });

  // Persist the checkbox when the dialog closes, however it was closed.
  let wasOpen = false;
  $effect(() => {
    if (wasOpen && !open) remember(hideNext);
    wasOpen = open;
  });

  // On the upload page, ask it to load the sample (navigating to /?sample=1 from / would reuse the
  // page and never run its start-up check); from any other page, go there with the request.
  function tryTheSample() {
    if (window.location.pathname === '/') window.dispatchEvent(new CustomEvent(LOAD_SAMPLE_EVENT));
    else void goto('/?sample=1');
  }
</script>

<button type="button" class="help" onclick={() => (open = true)} aria-label="Open the tutorial">Help</button>
<Tutorial bind:open bind:hideNext onsample={tryTheSample} />

<style>
  .help {
    background: transparent;
    border: 1px solid var(--line);
    color: var(--fg);
    border-radius: var(--radius);
    padding: 0.25rem 0.8rem;
    cursor: pointer;
  }
</style>
