<script lang="ts">
  import type { JobInfo, JobSummary } from '$lib/types';
  import ParamsCard from './ParamsCard.svelte';
  import PitCard from './PitCard.svelte';
  import RetentionPanel from './RetentionPanel.svelte';

  let {
    job,
    summary,
    refitting = false,
    refitError = '',
    onrefit
  }: {
    job: JobInfo;
    summary: JobSummary | null;
    refitting?: boolean;
    refitError?: string;
    onrefit: () => void;
  } = $props();
</script>

<p data-testid="fit-info">
  Fitted with: <strong>{job.fit_method === 'mcmc' ? 'High-precision (MCMC)' : 'Fast estimator'}</strong>
  <!-- can_refit === true only: an API too old to send it gets no button (conservative). -->
  {#if job.fit_method !== 'mcmc' && job.can_refit === true}
    <button type="button" class="primary" onclick={onrefit} disabled={refitting}>
      {refitting ? 'Starting…' : 'Refit with high-precision MCMC'}
    </button>
  {/if}
</p>
{#if job.fit_note}<p class="note">{job.fit_note}</p>{/if}
{#if job.interval_method}
  <p data-testid="interval-info">
    Value range: <strong>{job.interval_method === 'conformal'
      ? 'Calibrated (90%, backtested on your history)'
      : 'Model-based (90%, uncalibrated)'}</strong>
  </p>
{/if}
{#if job.interval_note}<p class="note">{job.interval_note}</p>{/if}
{#if refitError}<p class="errors" role="alert">{refitError}</p>{/if}

{#if summary}
  <div class="cards">
    <!-- A legacy API reply without the field renders the same as null. -->
    <PitCard pit={summary.pit ?? null} intervalMethod={job.interval_method} />
    <!-- Only an MCMC fit has a posterior; amortized fits and older replies show no card. -->
    {#if summary.params}<ParamsCard params={summary.params} />{/if}
  </div>
{/if}

<RetentionPanel {job} />

<style>
  p button {
    margin-left: 0.75rem;
  }
  .note {
    color: var(--warn);
  }
  .errors {
    color: var(--bad);
  }
  .cards {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(20rem, 1fr));
    gap: 1.25rem;
    margin: 1rem 0;
  }
</style>
