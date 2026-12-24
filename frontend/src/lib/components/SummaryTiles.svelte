<script lang="ts">
  import type { JobSummary } from '$lib/types';
  import { formatInt, formatMoney, formatNum, formatPct, showsValue, valueCaption } from '$lib/format';

  let { summary }: { summary: JobSummary } = $props();

  const noForecast = $derived(summary.quality_counts.forecast_unavailable ?? 0);
  const showValue = $derived(showsValue(summary));

  // Each statistic states what IS left out of it (audit M7): the forecast statistics keep every
  // customer except those with no forecast, while the value total keeps only repeat customers
  // with a usable spend estimate.
  const forecastCaption = $derived(
    noForecast > 0
      ? `Still-active and expected-purchase figures exclude ${formatInt(noForecast)} ${noForecast === 1 ? 'customer' : 'customers'} whose forecast could not be computed.`
      : ''
  );
  const clvCaption = $derived(valueCaption(summary));
</script>

<div class="tiles">
  <div class="tile"><span class="k">Customers</span><span class="v">{formatInt(summary.n_customers)}</span></div>
  <div class="tile">
    <span class="k">Expected purchases (total)</span><span class="v">{formatNum(summary.total_expected_purchases)}</span>
  </div>
  <div class="tile"><span class="k" title="Mean P(alive)">Still active (average)</span><span class="v">{formatPct(summary.mean_p_alive)}</span></div>
  {#if showValue && summary.total_clv !== null}
    <div class="tile">
      <span class="k" title="Customer lifetime value (CLV)">Total value (repeat customers)</span><span class="v">{formatMoney(summary.total_clv)}</span>
    </div>
  {/if}
</div>
{#if !summary.has_clv}
  <p class="note">No spend data in this upload, so no lifetime-value figures.</p>
{:else if !showValue}
  <p class="note">No customer has a usable spend estimate, so no lifetime-value figures.</p>
{/if}
{#if forecastCaption}<p class="note">{forecastCaption}</p>{/if}
{#if clvCaption}<p class="note">{clvCaption}</p>{/if}

<style>
  .tiles {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(12rem, 1fr));
    gap: 1rem;
  }
  .tile {
    background: var(--card);
    border: 1px solid var(--line);
    border-radius: var(--radius);
    padding: 1rem;
    display: flex;
    flex-direction: column;
  }
  .k {
    color: var(--muted);
    font-size: 0.85rem;
  }
  .v {
    font-size: 1.6rem;
    font-weight: 600;
  }
  .note {
    color: var(--muted);
    font-size: 0.9rem;
  }
</style>
