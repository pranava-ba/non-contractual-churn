<script lang="ts">
  import { pitHistogramOptions } from '$lib/chartOptions';
  import type { IntervalMethod, PitSummary } from '$lib/types';
  import Chart from './Chart.svelte';

  let { pit, intervalMethod = null }: { pit: PitSummary | null; intervalMethod?: IntervalMethod | null } = $props();

  // Mirrors the backend's kMinPitSamples: below this the KS test is too weak for a verdict.
  const MIN_VERDICT_N = 100;
  const verdict = $derived(pit !== null && pit.n >= MIN_VERDICT_N);
</script>

<section data-testid="pit-card">
  <h3>Calibration check</h3>
  {#if pit === null}
    <p class="muted">
      Calibration check needs at least 26 weeks of earlier history and 100 customers, and the CLV range set to
      Automatic or Calibrated.
    </p>
  {:else}
    <Chart label="Calibration check (PIT histogram)" option={pitHistogramOptions(pit)} />
    {#if verdict}
      {#if pit.calibrated}
        <p class="verdict ok">Forecasts look well calibrated on your earlier history.</p>
      {:else}
        <p class="verdict bad">
          Forecasts are miscalibrated on your earlier history (KS {pit.ks.toFixed(2)} vs {pit.ks_critical_5pct.toFixed(2)} allowed).{intervalMethod ===
          'conformal'
            ? ' The CLV range is corrected for this when set to Calibrated.'
            : ''}
        </p>
      {/if}
      <p class="muted">
        Based on {pit.n} customers: KS {pit.ks.toFixed(2)} vs {pit.ks_critical_5pct.toFixed(2)} allowed.
      </p>
    {/if}
    <p class="muted">
      How to read this: a flat histogram means well calibrated; a U shape means intervals too narrow; a hump means too
      wide.
    </p>
  {/if}
</section>

<style>
  section {
    background: var(--card);
    border: 1px solid var(--line);
    border-radius: 12px;
    padding: 1rem;
  }
  h3 {
    margin: 0 0 0.5rem;
    font-size: 1rem;
  }
  p {
    margin: 0.5rem 0 0;
  }
  .muted {
    color: var(--muted, inherit);
    font-size: 0.9rem;
  }
  .ok {
    color: var(--good, inherit);
  }
  .bad {
    color: var(--warn);
  }
  .verdict {
    font-weight: 600;
  }
</style>
