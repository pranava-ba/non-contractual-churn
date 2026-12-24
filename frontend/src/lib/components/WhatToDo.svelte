<script lang="ts">
  import { formatInt, formatMoney, formatPct, showsValue, valueCaption } from '$lib/format';
  import type { JobSummary } from '$lib/types';

  let { summary }: { summary: JobSummary } = $props();

  // Below this many backtested customers the calibration test is too weak for a verdict (same
  // threshold as PitCard).
  const MIN_VERDICT_N = 100;
  const pit = $derived(summary.pit && summary.pit.n >= MIN_VERDICT_N ? summary.pit : null);
  const noForecast = $derived((summary.quality_counts.forecast_unavailable ?? 0) >= summary.n_customers);
  const percent = $derived(`${Math.round(summary.mean_p_alive * 100)}%`);
  const value = $derived(showsValue(summary) && summary.total_clv !== null ? summary.total_clv : null);
  const slipping = $derived(summary.slipping && summary.slipping.count > 0 ? summary.slipping : null);
  const verdict = $derived(
    !pit
      ? { text: 'The forecast was not checked against your past data', short: 'Not checked' }
      : pit.calibrated
        ? { text: 'The forecast matched your past data', short: 'Matched' }
        : { text: 'The forecast did not match your past data well', short: 'Did not match' }
  );
  const caption = $derived(valueCaption(summary));
</script>

<p class="headline" data-testid="headline">
  {#if noForecast}
    No forecast could be computed for these customers.
  {:else}
    About {percent} of your customers are still active.{#if value !== null}
      {' '}Their expected value totals {formatMoney(value)}.
    {/if}
  {/if}
</p>
{#if value !== null}
  <p class="muted">Value means customer lifetime value (CLV). {caption}</p>
{/if}

{#if slipping}
  <div class="card action">
    <div>
      <strong
        >{formatInt(slipping.count)}
        {slipping.count === 1 ? 'valuable customer' : 'valuable customers'} may be slipping away</strong
      >
      <p class="muted">
        Worth {formatMoney(slipping.total_clv)}. Top quarter by value, less than 50% likely to still be active.
      </p>
    </div>
    <a class="primary" href="?tab=customers&segment=slipping">See them</a>
  </div>
{/if}

<div class="card action">
  <div>
    <strong>{verdict.text}</strong>
    <p class="muted">
      {pit ? 'Based on testing the forecast against your own earlier history.' : 'Model health says what the check needs.'}
    </p>
  </div>
  <a href="?tab=health">Model health</a>
</div>

<dl>
  <div><dt>Customers</dt><dd>{formatInt(summary.n_customers)}</dd></div>
  <div>
    <dt title="Mean P(alive)">Still active</dt>
    <dd>{noForecast ? '—' : formatPct(summary.mean_p_alive)}</dd>
  </div>
  <div><dt>Expected purchases</dt><dd>{formatInt(summary.total_expected_purchases)}</dd></div>
  <div><dt>Past-data check</dt><dd>{verdict.short}</dd></div>
</dl>

<style>
  .headline {
    font: 600 1.4rem/1.35 var(--head);
    margin: 0 0 0.5rem;
    max-width: 40rem;
  }
  .muted {
    color: var(--muted);
    font-size: 0.85rem;
    margin: 0.15rem 0 0;
  }
  .action {
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: 1rem;
    margin-top: 0.75rem;
  }
  .action a {
    white-space: nowrap;
  }
  dl {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(9rem, 1fr));
    gap: 1rem;
    margin-top: 1.5rem;
  }
  dl div {
    border-top: 2px solid var(--line);
    padding-top: 0.4rem;
  }
  dt {
    color: var(--muted);
    font-size: 0.8rem;
  }
  dd {
    margin: 0;
    font: 600 1.4rem var(--head);
  }
</style>
