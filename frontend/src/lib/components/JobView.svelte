<script lang="ts">
  import { goto } from '$app/navigation';
  import { api, ApiError } from '$lib/api';
  import { pollJob, PollTimeoutError, type PollOptions } from '$lib/poller';
  import CustomerTable from '$lib/components/CustomerTable.svelte';
  import Dashboard from '$lib/components/Dashboard.svelte';
  import ExportBar from '$lib/components/ExportBar.svelte';
  import ModelHealth from '$lib/components/ModelHealth.svelte';
  import RetentionPanel from '$lib/components/RetentionPanel.svelte';
  import Tabs from '$lib/components/Tabs.svelte';
  import WhatToDo from '$lib/components/WhatToDo.svelte';
  import { toTab, type TabId } from '$lib/tabs';
  import type { DataQuality, JobInfo, JobSummary } from '$lib/types';

  let {
    id,
    tab = null,
    segment = null,
    pollOptions = {}
  }: { id: string; tab?: string | null; segment?: string | null; pollOptions?: Partial<PollOptions> } = $props();

  // The address is the source (a reload or a card's link must land on the same view), but a click
  // shows the tab at once and then updates the address.
  let current = $state<TabId>('todo');
  let slipping = $state(false);
  $effect.pre(() => {
    current = toTab(tab);
    slipping = segment === 'slipping';
  });
  const show = (query: string) => goto(query, { keepFocus: true, noScroll: true });
  function selectTab(next: TabId) {
    current = next;
    slipping = false;
    show(`?tab=${next}`);
  }
  function showSlipping() {
    slipping = true;
    show('?tab=customers&segment=slipping');
  }
  function clearSegment() {
    slipping = false;
    show('?tab=customers');
  }

  let summary = $state<JobSummary | null>(null);
  let summaryError = $state('');
  const qualities = $derived(Object.keys(summary?.quality_counts ?? {}) as DataQuality[]);

  let job = $state<JobInfo | null>(null);
  let notFound = $state(false);
  let netError = $state('');
  let timedOut = $state(false);
  // Bumped by the Retry / Check again buttons; read inside the polling effect so it re-runs.
  let attempt = $state(0);
  let refitting = $state(false);
  let refitError = $state('');

  async function refit() {
    refitting = true;
    refitError = '';
    try {
      const { job_id } = await api.refitJob(id);
      await goto(`/jobs/${job_id}`);
    } catch (e) {
      refitError = e instanceof ApiError ? e.message : 'Could not start the refit';
    } finally {
      refitting = false;
    }
  }

  // SvelteKit reuses this component when navigating between /jobs/A and /jobs/B (the refit
  // button does exactly that), so polling is keyed on `id` rather than started once on mount.
  $effect(() => {
    const jobId = id;
    void attempt;
    job = null;
    notFound = false;
    netError = '';
    timedOut = false;
    refitError = '';
    summary = null;
    summaryError = '';
    const ctl = new AbortController();
    pollJob(jobId, { ...pollOptions, getJob: api.getJob, onUpdate: (j) => (job = j), signal: ctl.signal }).catch((e) => {
      if (e?.name === 'AbortError') return;
      if (e instanceof PollTimeoutError) timedOut = true;
      else if (e instanceof ApiError && (e.status === 404 || e.status === 400)) notFound = true;
      else netError = e instanceof ApiError ? e.message : 'Lost contact with the server';
    });
    return () => ctl.abort();
  });

  // One summary per finished job, shared by the tabs.
  const doneId = $derived(job?.status === 'done' ? id : null);
  $effect(() => {
    const wanted = doneId;
    if (!wanted) return;
    api.getSummary(wanted).then(
      (s) => {
        if (wanted === id) summary = s;
      },
      (e) => {
        if (wanted === id) summaryError = e instanceof ApiError ? e.message : 'Could not load the results';
      }
    );
  });
</script>

{#if notFound}
  <h1>Job not found</h1>
  <p>We couldn't find that job. <a href="/">Upload a file</a> to start a new one.</p>
{:else if netError}
  <h1>Connection problem</h1>
  <p role="alert">{netError}. <button type="button" onclick={() => attempt++}>Retry</button></p>
{:else if timedOut}
  <h1>Taking longer than expected</h1>
  <p role="status">
    This forecast is still {job?.status ?? 'queued'} after a long wait. It may still finish.
    <button type="button" onclick={() => attempt++}>Check again</button>
  </p>
{:else if !job || job.status === 'queued' || job.status === 'running'}
  <h1>Working on your forecast…</h1>
  <p aria-live="polite">Status: <strong>{job?.status ?? 'queued'}</strong>. This page updates automatically.</p>
{:else if job.status === 'failed'}
  <h1>Forecast failed</h1>
  <p role="alert">{job.error_reason ?? 'The job failed for an unknown reason.'}</p>
  <RetentionPanel {job} />
  <p><a href="/">Upload another file</a></p>
{:else}
  <div data-testid="job-done">
    <h1>{job.name ?? 'Your forecast'}</h1>
    <Tabs {current} onselect={selectTab} />
    <div id="tabpanel" role="tabpanel" aria-labelledby={`tab-${current}`}>
      {#if current === 'health'}
        <ModelHealth {job} {summary} {refitting} {refitError} onrefit={refit} />
      {/if}
      {#if summaryError}
        <p role="alert" class="errors">{summaryError}</p>
      {:else if !summary}
        <p>Loading results…</p>
      {:else if current === 'todo'}
        <WhatToDo {summary} />
      {:else if current === 'overview'}
        <Dashboard {summary} />
      {:else if current === 'customers'}
        <ExportBar jobId={id} qualityCounts={summary.quality_counts} />
        {#if slipping}
          <p>
            <button type="button" onclick={clearSegment} aria-label="Remove the slipping away filter">
              Slipping away ✕
            </button>
          </p>
        {:else if summary.slipping && summary.slipping.count > 0}
          <p>
            <button type="button" onclick={showSlipping}>Show slipping away ({summary.slipping.count})</button>
          </p>
        {/if}
        {#key `${id}/${slipping}`}
          <CustomerTable
            jobId={id}
            hasClv={summary.has_clv}
            hasClvInterval={summary.has_clv_interval}
            {qualities}
            segment={slipping ? 'slipping' : null}
          />
        {/key}
      {/if}
    </div>
  </div>
{/if}

<style>
  .errors {
    color: var(--bad);
  }
  p[role] button {
    margin-left: 0.75rem;
  }
</style>
