<script lang="ts">
  import { goto } from '$app/navigation';
  import { api, ApiError } from '$lib/api';
  import { pollJob, PollTimeoutError, type PollOptions } from '$lib/poller';
  import Dashboard from '$lib/components/Dashboard.svelte';
  import RetentionPanel from '$lib/components/RetentionPanel.svelte';
  import type { JobInfo } from '$lib/types';

  let { id, pollOptions = {} }: { id: string; pollOptions?: Partial<PollOptions> } = $props();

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
    const ctl = new AbortController();
    pollJob(jobId, { ...pollOptions, getJob: api.getJob, onUpdate: (j) => (job = j), signal: ctl.signal }).catch((e) => {
      if (e?.name === 'AbortError') return;
      if (e instanceof PollTimeoutError) timedOut = true;
      else if (e instanceof ApiError && (e.status === 404 || e.status === 400)) notFound = true;
      else netError = e instanceof ApiError ? e.message : 'Lost contact with the server';
    });
    return () => ctl.abort();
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
    <h1>Your forecast</h1>
    <p class="fit" data-testid="fit-info">
      Fitted with: <strong>{job.fit_method === 'mcmc' ? 'High-precision (MCMC)' : 'Fast estimator'}</strong>
      <!-- can_refit === true only: an API too old to send it gets no button (conservative). -->
      {#if job.fit_method !== 'mcmc' && job.can_refit === true}
        <button onclick={refit} disabled={refitting}>
          {refitting ? 'Starting…' : 'Refit with high-precision MCMC'}
        </button>
      {/if}
    </p>
    {#if job.fit_note}<p class="note">{job.fit_note}</p>{/if}
    {#if job.interval_method}
      <p class="fit" data-testid="interval-info">
        CLV range: <strong>{job.interval_method === 'conformal'
          ? 'Calibrated (90%, backtested on your history)'
          : 'Model-based (90%, uncalibrated)'}</strong>
      </p>
    {/if}
    {#if job.interval_note}<p class="note">{job.interval_note}</p>{/if}
    {#if refitError}<p class="errors" role="alert">{refitError}</p>{/if}
    <RetentionPanel {job} />
    {#key id}
      <Dashboard jobId={id} intervalMethod={job.interval_method} />
    {/key}
  </div>
{/if}

<style>
  .note {
    color: var(--warn);
  }
  .errors {
    color: var(--bad);
  }
  p button,
  .fit button {
    margin-left: 0.75rem;
    background: var(--accent);
    color: #fff;
    border: 0;
    border-radius: 8px;
    padding: 0.35rem 0.8rem;
    cursor: pointer;
  }
  .fit button:disabled {
    opacity: 0.6;
    cursor: wait;
  }
</style>
