import { render, screen } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';

const getSummary = vi.fn();
vi.mock('$lib/api', async (orig) => {
  const actual = await orig<typeof import('../src/lib/api')>();
  return {
    ...actual,
    api: {
      getSummary: (...a: unknown[]) => getSummary(...a),
      getResults: () => new Promise(() => {}) // keep the table in its loading state
    }
  };
});
vi.mock('../src/lib/components/Chart.svelte', async () => ({
  default: (await import('./stubs/ChartStub.svelte')).default
}));

import { ApiError } from '../src/lib/api';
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

describe('Dashboard', () => {
  beforeEach(() => {
    getSummary.mockReset();
  });

  it('loads the summary and renders the three charts', async () => {
    getSummary.mockResolvedValue(summary);
    render(Dashboard, { props: { jobId: 'j' } });
    expect(await screen.findByLabelText('Distribution of P(alive)')).toBeInTheDocument();
    expect(screen.getByLabelText('Distribution of expected purchases')).toBeInTheDocument();
    expect(screen.getByLabelText('Distribution of customer lifetime value')).toBeInTheDocument();
    expect(getSummary).toHaveBeenCalledWith('j');
  });

  it('hides the CLV chart and the CLV columns when the job has no CLV', async () => {
    getSummary.mockResolvedValue({
      ...summary,
      has_clv: false,
      total_clv: null,
      histograms: { ...summary.histograms, clv_point: null }
    });
    render(Dashboard, { props: { jobId: 'j' } });
    await screen.findByLabelText('Distribution of P(alive)');
    expect(screen.queryByLabelText('Distribution of customer lifetime value')).not.toBeInTheDocument();
    expect(screen.queryByText(/total clv/i)).not.toBeInTheDocument();
    expect(screen.getByText(/no spend data in this upload/i)).toBeInTheDocument();
    expect(screen.queryByRole('columnheader', { name: /clv/i })).not.toBeInTheDocument();
  });

  // The CLV-range gate lives in CustomerTable alone (showRange = hasClv && hasClvInterval); the
  // Dashboard passes the summary's raw flags. An inconsistent summary still shows no range.
  it('shows no CLV range column for a job without CLV even if the summary claims an interval', async () => {
    getSummary.mockResolvedValue({
      ...summary,
      has_clv: false,
      total_clv: null,
      has_clv_interval: true,
      histograms: { ...summary.histograms, clv_point: null }
    });
    render(Dashboard, { props: { jobId: 'j' } });
    await screen.findByLabelText('Distribution of P(alive)');
    expect(screen.queryByRole('columnheader', { name: /clv range/i })).not.toBeInTheDocument();
    expect(screen.queryByRole('columnheader', { name: /^clv$/i })).not.toBeInTheDocument();
  });

  it('hides the CLV chart when no customer has a usable CLV (has_clv but ok = 0)', async () => {
    getSummary.mockResolvedValue({
      ...summary,
      quality_counts: { clv_unavailable: 3 },
      total_clv: 0
    });
    render(Dashboard, { props: { jobId: 'j' } });
    await screen.findByLabelText('Distribution of P(alive)');
    expect(screen.queryByLabelText('Distribution of customer lifetime value')).not.toBeInTheDocument();
    expect(screen.getByText(/no customer has a usable spend estimate/i)).toBeInTheDocument();
  });

  it('shows the CLV chart, tile and column when the job has CLV', async () => {
    getSummary.mockResolvedValue({ ...summary, has_clv_interval: true });
    render(Dashboard, { props: { jobId: 'j' } });
    expect(await screen.findByLabelText('Distribution of customer lifetime value')).toBeInTheDocument();
    expect(screen.getByText('Total CLV (repeat customers)')).toBeInTheDocument();
    expect(screen.getByRole('columnheader', { name: /^clv$/i })).toBeInTheDocument();
    expect(screen.getByRole('columnheader', { name: /clv range/i })).toBeInTheDocument();
  });

  it('renders the PIT card with a chart when the summary has pit', async () => {
    getSummary.mockResolvedValue({
      ...summary,
      pit: { bins: Array(10).fill(15), n: 150, ks: 0.02, ks_critical_5pct: 0.11, calibrated: true }
    });
    render(Dashboard, { props: { jobId: 'j', intervalMethod: 'conformal' } });
    expect(await screen.findByLabelText('Calibration check (PIT histogram)')).toBeInTheDocument();
    expect(screen.getByText('Forecasts look well calibrated on your earlier history.')).toBeInTheDocument();
  });

  it.each([['null', { pit: null }], ['absent (legacy API)', {}]])(
    'shows the explanation and no PIT chart when pit is %s',
    async (_n, extra) => {
      getSummary.mockResolvedValue({ ...summary, ...extra });
      render(Dashboard, { props: { jobId: 'j' } });
      await screen.findByLabelText('Distribution of P(alive)');
      expect(screen.getByText(/Calibration check needs at least 26 weeks/)).toBeInTheDocument();
      expect(screen.queryByLabelText('Calibration check (PIT histogram)')).not.toBeInTheDocument();
    }
  );

  it('renders the model parameters card for an MCMC fit', async () => {
    const stat = (m: number) => ({ mean: m, sd: m / 10, lo: m * 0.8, hi: m * 1.2 });
    getSummary.mockResolvedValue({
      ...summary,
      params: { r: stat(0.7), alpha: stat(11), s: stat(2), beta: stat(13) }
    });
    render(Dashboard, { props: { jobId: 'j' } });
    expect(await screen.findByTestId('params-card')).toBeInTheDocument();
    expect(screen.getByTestId('param-beta')).toBeInTheDocument();
  });

  it.each([['null', { params: null }], ['absent (legacy API)', {}]])(
    'shows no model parameters card when params is %s',
    async (_n, extra) => {
      getSummary.mockResolvedValue({ ...summary, ...extra });
      render(Dashboard, { props: { jobId: 'j' } });
      await screen.findByLabelText('Distribution of P(alive)');
      expect(screen.queryByTestId('params-card')).not.toBeInTheDocument();
    }
  );

  it('shows an error when the summary cannot be loaded', async () => {
    getSummary.mockRejectedValue(new ApiError(500, 'Request failed (HTTP 500)'));
    render(Dashboard, { props: { jobId: 'j' } });
    expect(await screen.findByRole('alert')).toHaveTextContent('Request failed (HTTP 500)');
  });
});
