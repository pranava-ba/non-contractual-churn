<script lang="ts">
  import { TABS, type TabId } from '$lib/tabs';

  let { current, onselect }: { current: TabId; onselect: (id: TabId) => void } = $props();
  const buttons: HTMLButtonElement[] = $state([]);

  function onkeydown(e: KeyboardEvent, i: number) {
    const last = TABS.length - 1;
    const next =
      e.key === 'ArrowRight' ? (i === last ? 0 : i + 1)
      : e.key === 'ArrowLeft' ? (i === 0 ? last : i - 1)
      : e.key === 'Home' ? 0
      : e.key === 'End' ? last
      : null;
    if (next === null) return;
    e.preventDefault();
    buttons[next]?.focus();
    onselect(TABS[next].id);
  }
</script>

<div role="tablist" aria-label="Forecast sections">
  {#each TABS as t, i (t.id)}
    <button
      type="button"
      role="tab"
      id={`tab-${t.id}`}
      aria-selected={current === t.id}
      aria-controls="tabpanel"
      tabindex={current === t.id ? 0 : -1}
      bind:this={buttons[i]}
      onclick={() => onselect(t.id)}
      onkeydown={(e) => onkeydown(e, i)}>{t.label}</button
    >
  {/each}
</div>

<style>
  [role='tablist'] {
    display: flex;
    gap: 1.25rem;
    border-bottom: 1px solid var(--line);
    margin: 0.75rem 0 1.25rem;
    overflow-x: auto;
  }
  button {
    background: none;
    border: 0;
    border-bottom: 2px solid transparent;
    border-radius: 0;
    padding: 0.4rem 0;
    color: var(--muted);
    white-space: nowrap;
  }
  button[aria-selected='true'] {
    color: var(--fg);
    border-bottom-color: var(--accent);
  }
  button:focus-visible {
    outline-offset: -2px;
  }
</style>
