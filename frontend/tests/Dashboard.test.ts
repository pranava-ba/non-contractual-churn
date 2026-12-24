import { render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';

vi.mock('../src/lib/components/Chart.svelte', async () => ({
  default: (await import('./stubs/ChartStub.svelte')).default
}));

import Dashboard from '../src/lib/components/Dashboard.svelte';

const hist = (n: number) => ({ edges: Array.from({ length: n + 1 }, (_, i) => i), counts: Array(n).fill(1) });
const summary = {
  job_id: 'j',
  n_customers: 3,
  quality_counts: { ok: 3 },
  mean_p_alive: 0.5,
  total_expected_purchases: 6,
  has_clv: true,
  total_clv: 100,
  has_clv_interval: false,
  histograms: { p_alive: hist(10), expected_purchases: hist(20), clv_point: hist(20) }
};

describe('Dashboard (overview tab)', () => {
  const show = (over = {}) => render(Dashboard, { props: { summary: { ...summary, ...over } } });

  it('renders the totals and the three charts', () => {
    show();
    expect(screen.getByLabelText('Distribution of the still-active chance')).toBeInTheDocument();
    expect(screen.getByLabelText('Distribution of expected purchases')).toBeInTheDocument();
    expect(screen.getByLabelText('Distribution of customer lifetime value')).toBeInTheDocument();
    expect(screen.getByText('Total value (repeat customers)')).toBeInTheDocument();
  });

  it('hides the value chart when the job has no spend data', () => {
    show({ has_clv: false, total_clv: null, histograms: { ...summary.histograms, clv_point: null } });
    expect(screen.queryByLabelText('Distribution of customer lifetime value')).toBeNull();
    expect(screen.getByText(/no spend data in this upload/i)).toBeInTheDocument();
  });

  it('hides the value chart when no customer has a usable spend estimate', () => {
    show({ quality_counts: { clv_unavailable: 3 }, total_clv: 0 });
    expect(screen.queryByLabelText('Distribution of customer lifetime value')).toBeNull();
    expect(screen.getByText(/no customer has a usable spend estimate/i)).toBeInTheDocument();
  });
});
