<script lang="ts">
  import { goto } from '$app/navigation';
  import { onMount } from 'svelte';
  import { LOAD_SAMPLE_EVENT, SAMPLE_URL } from '$lib/sample';
  import { api, ApiError } from '$lib/api';
  import { validateFile } from '$lib/csvHeader';
  import Dropzone from '$lib/components/Dropzone.svelte';
  import type { FitMode, IntervalMode, Retention } from '$lib/types';

  let file = $state<File | null>(null);
  let problems = $state<string[]>([]);
  let hasAmount = $state(true);
  let serverError = $state('');
  let busy = $state(false);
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

  async function onselect(f: File) {
    file = null;
    serverError = '';
    const check = await validateFile(f);
    problems = check.errors;
    hasAmount = check.hasAmount;
    if (check.ok) file = f;
  }

  let sampleError = $state('');

  // Loads the bundled CDNOW sample as if the user had picked the file.
  async function loadSample() {
    sampleError = '';
    try {
      const res = await fetch(SAMPLE_URL);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      const blob = await res.blob();
      await onselect(new File([blob], 'cdnow_sample.csv', { type: 'text/csv' }));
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
      const { job_id } = await api.uploadCsv(file, fitMode, hasAmount ? intervalMode : 'none', retention());
      await goto(`/jobs/${job_id}`);
    } catch (e) {
      serverError = e instanceof ApiError ? e.message : 'Upload failed';
    } finally {
      busy = false;
    }
  }
</script>

<h1>Upload a transaction log</h1>
<p class="lede">
  One row per purchase, with columns <code>customer_id</code>, <code>transaction_date</code> and (optional)
  <code>amount</code>. You get per-customer purchase, retention and lifetime-value forecasts back.
</p>

<Dropzone {onselect} disabled={busy} />

<p class="sample">
  No file handy?
  <button type="button" class="link" onclick={loadSample} disabled={busy}>Try the sample data</button>
  (6,919 purchases, 2,357 customers: the CDNOW CD-store data).
</p>
{#if sampleError}<p class="errors" role="alert">{sampleError}</p>{/if}

{#if problems.length}
  <ul class="errors" role="alert">
    {#each problems as p}<li>{p}</li>{/each}
  </ul>
{/if}

{#if file}
  <div class="ready">
    <p><strong>{file.name}</strong> ({(file.size / 1024).toFixed(0)} KB)</p>
    {#if !hasAmount}
      <p class="note">
        No <code>amount</code> column — purchase forecasts only, no lifetime-value (CLV) figures.
      </p>
    {/if}
    <label class="precision">
      Precision
      <select bind:value={fitMode} disabled={busy}>
        <option value="auto">Automatic (high-precision for small cohorts)</option>
        <option value="fast">Fast</option>
        <option value="mcmc">High-precision (MCMC, slower)</option>
      </select>
    </label>
    {#if hasAmount}
      <label class="precision">
        CLV range
        <select bind:value={intervalMode} disabled={busy}>
          <option value="auto">Automatic (calibrated when the data allows)</option>
          <option value="conformal">Calibrated (backtest on your history)</option>
          <option value="parametric">Model-based (fast, uncalibrated)</option>
          <option value="none">None (point estimates only)</option>
        </select>
      </label>
    {/if}
    <label class="precision">
      Data retention
      <select bind:value={retentionChoice} disabled={busy}>
        <option value="default">Keep my uploaded file for the standard period (lets you re-run the high-precision refit)</option>
        <option value="7">Keep my uploaded file for 7 days (lets you re-run the high-precision refit)</option>
        <option value="30">Keep my uploaded file for 30 days (lets you re-run the high-precision refit)</option>
        <option value="90">Keep my uploaded file for 90 days (lets you re-run the high-precision refit)</option>
        <option value="delete">Delete my file as soon as the forecast is ready</option>
      </select>
    </label>
    {#if retentionChoice === 'delete'}
      <p class="note">No high-precision refit will be possible later; your forecast results are kept.</p>
    {/if}
    <button onclick={submit} disabled={busy}>{busy ? 'Uploading…' : 'Upload and forecast'}</button>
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
  }
  .precision {
    display: block;
    margin: 0.75rem 0;
  }
  button {
    background: var(--accent);
    color: #fff;
    border: 0;
    border-radius: 8px;
    padding: 0.6rem 1.2rem;
    font-size: 1rem;
    cursor: pointer;
  }
  button:disabled {
    opacity: 0.6;
    cursor: wait;
  }
</style>
