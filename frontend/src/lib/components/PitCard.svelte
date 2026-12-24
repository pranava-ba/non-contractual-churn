<script lang="ts">
  import { pitHistogramOptions } from '$lib/chartOptions';
  import type { IntervalMethod, PitSummary } from '$lib/types';
  import Chart from './Chart.svelte';

  let { pit, intervalMethod = null }: { pit: PitSummary | null; intervalMethod?: IntervalMethod | null } = $props();

  // Mirrors the backend's kMinPitSamples: below this the KS test is too weak for a verdict.
  const MIN_VERDICT_N = 100;
  const verdict = $derived(pit !== null && pit.n >= MIN_VERDICT_N);

  // "KS x vs y allowed" with two decimals, adding precision (up to 6) if rounding would make the two look equal
  // next to a different verdict; if even that fails (ks barely above the limit), say so in words.
  function ksPhrase(ks: number, crit: number): string {
    for (let d = 2; d <= 6; d++) {
      const a = ks.toFixed(d);
      const b = crit.toFixed(d);
      if (a !== b || ks === crit) return `KS ${a} vs ${b} allowed`;
    }
    return `KS ${ks.toFixed(6)} (just above the allowed ${crit.toFixed(6)})`;
  }
  const ksText = $derived(pit ? ksPhrase(pit.ks, pit.ks_critical_5pct) : '');
  const perBar = $derived(pit ? Number((pit.n / 10).toFixed(1)) : 0);
</script>

<section data-testid="pit-card">
  <h3>Calibration check</h3>
  {#if pit === null}
    <p class="muted">
      Calibration check needs at least 26 weeks of earlier history and 100 customers, and the value range set to
      Automatic or Calibrated. It is also skipped for very large uploads or if the backtest could not run (see any
      note above).
    </p>
  {:else}
    <Chart label="Calibration check (PIT histogram)" option={pitHistogramOptions(pit)} />
    {#if verdict}
      {#if pit.calibrated}
        <p class="verdict ok">Forecasts look well calibrated on your earlier history.</p>
      {:else}
        <p class="verdict bad">
          Forecasts are miscalibrated on your earlier history ({ksText}).{intervalMethod ===
          'conformal'
            ? ' The value range is corrected for this when set to Calibrated.'
            : ''}
        </p>
      {/if}
    {/if}
    <p class="muted">
      Based on {pit.n} customers; expected about {perBar} per bar if calibrated.{verdict && pit.calibrated
        ? ` ${ksText}.`
        : ''}
    </p>
    <p class="muted">
      How to read this: each customer's PIT is the share of simulated purchase counts at or below what they actually
      bought. A flat histogram means well calibrated; a U shape means forecasts too confident; a hump means not
      confident enough. More customers near 0 means they bought fewer than forecast (the model over-predicts); near 1
      means they bought more (it under-predicts).
    </p>
  {/if}
</section>

<style>
  section {
    background: var(--card);
    border: 1px solid var(--line);
    border-radius: var(--radius);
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
    color: var(--muted);
    font-size: 0.9rem;
  }
  .ok {
    color: var(--good);
  }
  .bad {
    color: var(--warn);
  }
  .verdict {
    font-weight: 600;
  }
</style>
