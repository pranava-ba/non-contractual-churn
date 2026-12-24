<script lang="ts">
  import { afterNavigate } from '$app/navigation';
  import { page } from '$app/state';
  import { onMount } from 'svelte';
  import { api } from '$lib/api';
  import type { JobListItem } from '$lib/types';
  import QuitButton from './QuitButton.svelte';
  import HelpTour from './HelpTour.svelte';

  let jobs = $state<JobListItem[]>([]);
  let total = $state(0);
  let failed = $state(false);
  let open = $state(false);
  let pages = 1;
  let seq = 0; // discards replies that arrive after a newer load started

  // Reloads every page the user has opened, so a deleted forecast disappears from all of them.
  async function load() {
    const mine = ++seq;
    try {
      const replies = await Promise.all(Array.from({ length: pages }, (_, i) => api.listJobs(i + 1)));
      if (mine !== seq) return;
      jobs = replies.flatMap((r) => r.jobs);
      total = replies[0].total;
      failed = false;
    } catch {
      if (mine === seq) failed = true;
    }
  }

  function older() {
    pages += 1;
    void load();
  }

  const unfinished = $derived(jobs.some((j) => j.status === 'queued' || j.status === 'running'));
  $effect(() => {
    if (!unfinished) return;
    const timer = setInterval(load, 5000);
    return () => clearInterval(timer);
  });

  onMount(load);
  afterNavigate(() => {
    open = false;
    void load();
  });
</script>

<aside>
  <div class="top">
    <a href="/" class="brand">CLV Forecasts</a>
    <button type="button" class="menu" aria-expanded={open} aria-controls="sidebar-body" onclick={() => (open = !open)}>Menu</button>
  </div>
  <div class="body" id="sidebar-body" class:open>
    <a href="/" class="primary">+ New forecast</a>
    <nav aria-label="Your forecasts">
      <h2>Your forecasts</h2>
      {#if failed}
        <p class="muted">Past forecasts unavailable</p>
      {:else}
        <ul>
          {#each jobs as j (j.id)}
            <li>
              <a href={`/jobs/${j.id}`} aria-current={page.url.pathname === `/jobs/${j.id}` ? 'page' : undefined}>
                <span class="name">{j.name}</span>
                {#if j.status !== 'done'}<span class="state {j.status}">{j.status}</span>{/if}
              </a>
            </li>
          {/each}
        </ul>
        {#if total > jobs.length}<button type="button" onclick={older}>Show older</button>{/if}
      {/if}
    </nav>
  </div>
  <div class="foot"><HelpTour /><QuitButton /></div>
</aside>

<style>
  aside {
    background: var(--side);
    border-right: 1px solid var(--line);
    padding: 1rem 0.75rem;
    display: flex;
    flex-direction: column;
    gap: 1rem;
  }
  .top {
    display: flex;
    justify-content: space-between;
    align-items: center;
  }
  .brand {
    font: 600 1.05rem var(--head);
    color: var(--fg);
    text-decoration: none;
  }
  .menu {
    display: none;
  }
  .body {
    display: flex;
    flex-direction: column;
    gap: 1rem;
  }
  .primary {
    text-align: center;
  }
  h2 {
    font-size: 0.75rem;
    color: var(--muted);
    text-transform: uppercase;
    margin: 0 0.4rem 0.4rem;
  }
  ul {
    list-style: none;
    margin: 0 0 0.5rem;
    padding: 0;
  }
  li a {
    display: flex;
    justify-content: space-between;
    gap: 0.5rem;
    padding: 0.4rem;
    border-radius: var(--radius);
    color: var(--fg);
    text-decoration: none;
  }
  li a:hover,
  li a[aria-current='page'] {
    background: var(--card);
  }
  li a[aria-current='page'] {
    box-shadow: inset 2px 0 var(--accent);
  }
  .name {
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .state {
    font-size: 0.75rem;
    color: var(--muted);
  }
  .state.failed {
    color: var(--bad);
  }
  .muted {
    color: var(--muted);
    margin: 0 0.4rem;
  }
  .foot {
    display: flex;
    gap: 0.5rem;
    flex-wrap: wrap;
    margin-top: auto;
  }
  @media (max-width: 800px) {
    aside {
      border-right: 0;
      border-bottom: 1px solid var(--line);
    }
    .menu {
      display: inline-block;
    }
    .body {
      display: none;
    }
    .body.open {
      display: flex;
    }
  }
</style>
