<script lang="ts">
  import type { ParamSummary } from '$lib/types';

  let { params }: { params: ParamSummary } = $props();

  const rows = $derived([
    { key: 'r', name: 'r', meaning: 'purchase-rate shape', p: params.r },
    { key: 'alpha', name: 'α (alpha)', meaning: 'purchase-rate scale', p: params.alpha },
    { key: 's', name: 's', meaning: 'dropout-rate shape', p: params.s },
    { key: 'beta', name: 'β (beta)', meaning: 'dropout-rate scale', p: params.beta }
  ]);

  const num = (v: number) => (v >= 100 ? v.toFixed(0) : v >= 10 ? v.toFixed(1) : v.toFixed(2));

  // Ratios of the posterior means: the average customer's purchase rate is r / alpha per week while
  // active, and the average dropout rate is s / beta per week, so a customer stays around for about
  // beta / (s - 1) weeks (finite only when s > 1).
  const perWeek = $derived(params.r.mean / params.alpha.mean);
  const lifetime = $derived(params.s.mean > 1 ? params.beta.mean / (params.s.mean - 1) : null);
</script>

<section data-testid="params-card">
  <h3>Model parameters</h3>
  <table>
    <thead>
      <tr><th>Parameter</th><th>Estimate</th><th>90% range</th><th>Meaning</th></tr>
    </thead>
    <tbody>
      {#each rows as row (row.key)}
        <tr data-testid={`param-${row.key}`}>
          <th scope="row">{row.name}</th>
          <td>{num(row.p.mean)}</td>
          <td>{num(row.p.lo)} to {num(row.p.hi)}</td>
          <td class="muted">{row.meaning}</td>
        </tr>
      {/each}
    </tbody>
  </table>
  <p data-testid="params-summary">
    A typical active customer buys about <strong>{perWeek.toFixed(2)}</strong> times a week{#if lifetime !== null},
      and stays active for about <strong>{lifetime.toFixed(0)}</strong> weeks{/if}.
  </p>
  <p class="muted">
    From the high-precision (MCMC) fit: the estimate is the posterior mean and the range runs from the 5th to the 95th
    percentile of the posterior. A wide range means the data pins that parameter down less.
  </p>
</section>

<style>
  table {
    border-collapse: collapse;
    width: 100%;
    max-width: 40rem;
  }
  th,
  td {
    text-align: left;
    padding: 0.3rem 0.6rem;
    border-bottom: 1px solid var(--border, #ddd);
  }
  .muted {
    color: var(--muted);
  }
</style>
