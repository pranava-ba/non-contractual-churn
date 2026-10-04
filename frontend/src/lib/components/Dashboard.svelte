<script lang="ts">
  import { onMount } from 'svelte';
  import { api, ApiError } from '$lib/api';
  import { histogramOption } from '$lib/chartOptions';
  import { formatMoney, formatNum, formatPct } from '$lib/format';
  import type { DataQuality, IntervalMethod, JobSummary } from '$lib/types';
  import Chart from './Chart.svelte';
  import CustomerTable from './CustomerTable.svelte';
  import ExportBar from './ExportBar.svelte';
  import ParamsCard from './ParamsCard.svelte';
  import PitCard from './PitCard.svelte';
  import SummaryTiles from './SummaryTiles.svelte';

  let { jobId, intervalMethod = null }: { jobId: string; intervalMethod?: IntervalMethod | null } = $props();
  let summary = $state<JobSummary | null>(null);
  let error = $state('');

  onMount(async () => {
    try {
      summary = await api.getSummary(jobId);
    } catch (e) {
      error = e instanceof ApiError ? e.message : 'Could not load the dashboard';
    }
  });

  // Same rule as SummaryTiles' CLV tile: CLV figures, and at least one customer they cover.
  const clvHistogram = $derived(
    summary?.has_clv && (summary.quality_counts.ok ?? 0) > 0 ? (summary.histograms.clv_point ?? null) : null
  );
  const qualities = $derived(Object.keys(summary?.quality_counts ?? {}) as DataQuality[]);
</script>

{#if error}
  <p role="alert" class="err">{error}</p>
{:else if !summary}
  <p>Loading results…</p>
{:else}
  <SummaryTiles {summary} />
  <ExportBar {jobId} qualityCounts={summary.quality_counts} />
  <div class="charts">
    <section>
      <h3>How likely is each customer to still be active?</h3>
      <Chart
        label="Distribution of P(alive)"
        option={histogramOption(summary.histograms.p_alive, {
          title: 'Distribution of P(alive)',
          seriesName: 'Customers',
          xLabel: 'P(alive)',
          fmt: formatPct
        })}
      />
    </section>
    <section>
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
      <section>
        <h3>Customer lifetime value</h3>
        <Chart
          label="Distribution of customer lifetime value"
          option={histogramOption(clvHistogram, {
            title: 'Distribution of customer lifetime value',
            seriesName: 'Customers',
            xLabel: 'CLV',
            fmt: formatMoney
          })}
        />
      </section>
    {/if}
    <!-- A legacy API reply without the field renders the same as null. -->
    <PitCard pit={summary.pit ?? null} {intervalMethod} />
    <!-- Only an MCMC fit has a posterior; amortized fits and older replies show no card. -->
    {#if summary.params}<ParamsCard params={summary.params} />{/if}
  </div>
  <CustomerTable
    {jobId}
    hasClv={summary.has_clv}
    hasClvInterval={summary.has_clv_interval}
    {qualities}
  />
{/if}

<style>
  .err {
    color: var(--bad);
  }
  .charts {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(20rem, 1fr));
    gap: 1.25rem;
    margin-top: 1.5rem;
  }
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
</style>
