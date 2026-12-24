<script lang="ts">
  import { goto } from '$app/navigation';
  import { onMount } from 'svelte';
  import { LOAD_SAMPLE_EVENT, SAMPLES, type Sample } from '$lib/sample';
  import { api, ApiError } from '$lib/api';
  import { validateFile } from '$lib/csvHeader';
  import Dropzone from '$lib/components/Dropzone.svelte';
  import type { FitMode, IntervalMode, Retention } from '$lib/types';

  let file = $state<File | null>(null);
  let problems = $state<string[]>([]);
  let hasAmount = $state(true);
  let serverError = $state('');
  let busy = $state(false);
  let name = $state('');
  let fitMode = $state<FitMode>('auto');
  let intervalMode = $state<IntervalMode>('auto');
  // 'default' sends nothing, so the server applies its own default period (an operator may have
  // set any); '7' | '30' | '90' keep the upload that many days (the server rejects a number above
  // its maximum with a message); 'delete' removes it once the forecast is ready.
  let retentionChoice = $state('default');
  const retention = (): Retention | undefined => {
    if (retentionChoice === 'default') return undefined;
    return retentionChoice === 'delete' ? { mode: 'delete' } : { mode: 'keep', days: Number(retentionChoice) };
  };

  const retentionLine = $derived(
    retentionChoice === 'delete'
      ? 'Your file is deleted as soon as the forecast is ready.'
      : retentionChoice === 'default'
        ? 'Your file is kept for the standard period.'
        : `Your file is kept for ${retentionChoice} days.`
  );

  async function onselect(f: File) {
    file = null;
    serverError = '';
    const check = await validateFile(f);
    problems = check.errors;
    hasAmount = check.hasAmount;
    if (check.ok) {
      file = f;
      name = f.name.replace(/\.csv$/i, '');
    }
  }

  let sampleError = $state('');

  // Loads a bundled sample as if the user had picked the file.
  async function loadSample(sample: Sample = SAMPLES[0]) {
    sampleError = '';
    try {
      const res = await fetch(sample.url);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      const blob = await res.blob();
      const filename = sample.url.split('/').pop() as string;
      await onselect(new File([blob], filename, { type: 'text/csv' }));
      if (file) name = sample.title;
    } catch {
      sampleError = 'Could not load the sample data.';
    }
  }

  // The tutorial's last step sends people here as /?sample=1.
  onMount(() => {
    if (new URLSearchParams(window.location.search).get('sample') === '1') void loadSample();
    const onRequest = () => void loadSample();
    window.addEventListener(LOAD_SAMPLE_EVENT, onRequest);
    return () => window.removeEventListener(LOAD_SAMPLE_EVENT, onRequest);
  });

  async function submit() {
    if (!file) return;
    busy = true;
    serverError = '';
    try {
      const { job_id } = await api.uploadCsv(file, fitMode, hasAmount ? intervalMode : 'none', retention(), name);
      await goto(`/jobs/${job_id}`);
    } catch (e) {
      serverError = e instanceof ApiError ? e.message : 'Upload failed';
    } finally {
      busy = false;
    }
  }
</script>

<h1>New forecast</h1>
<p class="lede">
  One row per purchase, with columns <code>customer_id</code>, <code>transaction_date</code> and (optional)
  <code>amount</code>. You get per-customer forecasts of who is still active, what they will buy and what they are worth.
</p>

<Dropzone {onselect} disabled={busy} />

<p class="sample">
  No file handy?
  <button type="button" class="link" onclick={() => loadSample()} disabled={busy}>Try the sample data</button>
  (6,919 purchases, 2,357 customers: the CDNOW CD-store data).
</p>
<details class="samples">
  <summary>More sample datasets ({SAMPLES.length - 1})</summary>
  <ul>
    {#each SAMPLES.slice(1) as sample (sample.url)}
      <li>
        <button type="button" class="link" onclick={() => loadSample(sample)} disabled={busy}>{sample.title}</button>
        <span>{sample.about}. {sample.source}.</span>
      </li>
    {/each}
  </ul>
</details>
{#if sampleError}<p class="errors" role="alert">{sampleError}</p>{/if}

{#if problems.length}
  <ul class="errors" role="alert">
    {#each problems as p}<li>{p}</li>{/each}
  </ul>
{/if}

{#if file}
  <div class="ready card">
    <p><strong>{file.name}</strong> ({(file.size / 1024).toFixed(0)} KB)</p>
    {#if !hasAmount}
      <p class="note">
        No <code>amount</code> column — purchase forecasts only, no lifetime-value (CLV) figures.
      </p>
    {/if}
    <label class="field">Name <input type="text" bind:value={name} maxlength="120" disabled={busy} /></label>
    <details>
      <summary>Advanced options</summary>
      <label class="field">
        Precision
        <select bind:value={fitMode} disabled={busy}>
          <option value="auto">Automatic</option>
          <option value="fast">Fast</option>
          <option value="mcmc">High precision (slower)</option>
        </select>
      </label>
      <p class="help">Automatic uses high precision (MCMC) for small customer lists.</p>
      {#if hasAmount}
        <label class="field">
          Value range
          <select bind:value={intervalMode} disabled={busy}>
            <option value="auto">Automatic</option>
            <option value="conformal">Calibrated on your history</option>
            <option value="parametric">Model-based</option>
            <option value="none">None</option>
          </select>
        </label>
        <p class="help">
          Calibrated ranges are backtested on your history; model-based ones are faster and uncalibrated.
        </p>
      {/if}
      <label class="field">
        Keep my file
        <select bind:value={retentionChoice} disabled={busy}>
          <option value="default">Standard period</option>
          <option value="7">7 days</option>
          <option value="30">30 days</option>
          <option value="90">90 days</option>
          <option value="delete">Delete after forecasting</option>
        </select>
      </label>
      <p class="help">Keeping the file lets you re-run the high-precision refit.</p>
    </details>
    <p class="help">{retentionLine}</p>
    {#if retentionChoice === 'delete'}
      <p class="note">No high-precision refit will be possible later; your forecast results are kept.</p>
    {/if}
    <button class="primary" onclick={submit} disabled={busy}>{busy ? 'Uploading…' : 'Upload and forecast'}</button>
  </div>
{/if}

{#if serverError}<p class="errors" role="alert">{serverError}</p>{/if}

<style>
  .lede {
    color: var(--muted);
    max-width: 46rem;
  }
  .errors {
    color: var(--bad);
  }
  .note {
    color: var(--warn);
  }
  .sample {
    color: var(--muted);
  }
  .samples {
    color: var(--muted);
  }
  .samples summary {
    color: var(--fg);
  }
  .samples li {
    margin: 0.35rem 0;
  }
  .link {
    background: none;
    border: 0;
    padding: 0;
    color: var(--accent);
    font: inherit;
    text-decoration: underline;
    cursor: pointer;
  }
  .ready {
    margin-top: 1rem;
    max-width: 34rem;
  }
  .field {
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: 1rem;
    margin: 0.75rem 0 0.25rem;
  }
  .field input,
  .field select {
    width: 16rem;
    max-width: 65%;
  }
  .help {
    color: var(--muted);
    font-size: 0.85rem;
    margin: 0.25rem 0 0.5rem;
  }
  summary {
    cursor: pointer;
    margin: 0.75rem 0;
  }
</style>
