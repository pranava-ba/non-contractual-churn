<script lang="ts">
  import { histogramOption } from '$lib/chartOptions';
  import { formatMoney, formatNum, formatPct } from '$lib/format';
  import type { JobSummary } from '$lib/types';
  import Chart from './Chart.svelte';
  import SummaryTiles from './SummaryTiles.svelte';

  let { summary }: { summary: JobSummary } = $props();

  // Same rule as SummaryTiles' value tile: figures, and at least one customer they cover.
  const clvHistogram = $derived(
    summary.has_clv && (summary.quality_counts.ok ?? 0) > 0 ? (summary.histograms.clv_point ?? null) : null
  );
</script>

<SummaryTiles {summary} />
<div class="charts">
  <section class="card">
    <h3 title="P(alive)">How likely is each customer to still be active?</h3>
    <Chart
      label="Distribution of the still-active chance"
      option={histogramOption(summary.histograms.p_alive, {
        title: 'Distribution of the still-active chance',
        seriesName: 'Customers',
        xLabel: 'Still active',
        fmt: formatPct
      })}
    />
  </section>
  <section class="card">
    <h3>Expected purchases per customer</h3>
    <Chart
      label="Distribution of expected purchases"
      option={histogramOption(summary.histograms.expected_purchases, {
        title: 'Distribution of expected purchases',
        seriesName: 'Customers',
        xLabel: 'Expected purchases',
        fmt: formatNum
      })}
    />
  </section>
  {#if clvHistogram}
    <section class="card">
      <h3>Customer lifetime value</h3>
      <Chart
        label="Distribution of customer lifetime value"
        option={histogramOption(clvHistogram, {
          title: 'Distribution of customer lifetime value',
          seriesName: 'Customers',
          xLabel: 'Value',
          fmt: formatMoney
        })}
      />
    </section>
  {/if}
</div>

<style>
  .charts {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(20rem, 1fr));
    gap: 1.25rem;
    margin-top: 1.5rem;
  }
  h3 {
    margin: 0 0 0.5rem;
    font-size: 1rem;
  }
</style>
