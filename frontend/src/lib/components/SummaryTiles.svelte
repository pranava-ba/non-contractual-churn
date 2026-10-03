<script lang="ts">
  import type { JobSummary } from '$lib/types';
  import { formatInt, formatMoney, formatNum, formatPct } from '$lib/format';

  let { summary }: { summary: JobSummary } = $props();

  const counts = $derived(summary.quality_counts);
  const noForecast = $derived(counts.forecast_unavailable ?? 0);
  const noSpendEstimate = $derived(counts.clv_unavailable ?? 0);
  const oneTime = $derived(counts.insufficient_history ?? 0);
  const clvCovered = $derived(counts.ok ?? 0);
  // CLV figures exist only when the job has them AND at least one customer is covered: a
  // Gamma-Gamma fit whose repeat customers are all clv_unavailable would otherwise show "$0.00".
  const showClv = $derived(summary.has_clv && summary.total_clv !== null && clvCovered > 0);

  const plural = (n: number, one: string, many: string) => `${formatInt(n)} ${n === 1 ? one : many}`;

  // Each statistic states what IS left out of it (audit M7): the forecast statistics keep every
  // customer except those with no forecast, while the CLV total keeps only repeat customers
  // with a usable spend estimate.
  const forecastCaption = $derived(
    noForecast > 0
      ? `Mean P(alive) and expected purchases exclude ${plural(noForecast, 'customer', 'customers')} whose forecast could not be computed.`
      : ''
  );
  const clvCaption = $derived.by(() => {
    if (!showClv || summary.n_customers - clvCovered <= 0) return '';
    const left: string[] = [];
    if (oneTime > 0) left.push(plural(oneTime, 'one-time buyer', 'one-time buyers'));
    if (noSpendEstimate > 0)
      left.push(plural(noSpendEstimate, 'repeat customer', 'repeat customers') + ' without a usable spend estimate');
    if (noForecast > 0) left.push(`${formatInt(noForecast)} without a forecast`);
    return `Total CLV covers ${formatInt(clvCovered)} of ${formatInt(summary.n_customers)} customers; left out: ${left.join(', ')}.`;
  });
</script>

<div class="tiles">
  <div class="tile"><span class="k">Customers</span><span class="v">{formatInt(summary.n_customers)}</span></div>
  <div class="tile">
    <span class="k">Expected purchases (total)</span><span class="v">{formatNum(summary.total_expected_purchases)}</span>
  </div>
  <div class="tile"><span class="k">Mean P(alive)</span><span class="v">{formatPct(summary.mean_p_alive)}</span></div>
  {#if showClv && summary.total_clv !== null}
    <div class="tile">
      <span class="k">Total CLV (repeat customers)</span><span class="v">{formatMoney(summary.total_clv)}</span>
    </div>
  {/if}
</div>
{#if !summary.has_clv}
  <p class="note">No spend data in this upload, so no lifetime-value figures.</p>
{:else if !showClv}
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
    border-radius: 12px;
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
