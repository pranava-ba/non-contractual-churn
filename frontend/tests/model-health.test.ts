import { render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';

vi.mock('$app/navigation', () => ({ goto: vi.fn() }));
vi.mock('../src/lib/components/Chart.svelte', async () => ({
  default: (await import('./stubs/ChartStub.svelte')).default
}));

import ModelHealth from '../src/lib/components/ModelHealth.svelte';

const job = { id: 'j', status: 'done', fit_method: 'mcmc', interval_method: null, interval_note: null, fit_note: null };
const stat = { mean: 1, sd: 0.1, lo: 0.8, hi: 1.2 };
const show = (summary: unknown) =>
  render(ModelHealth, { props: { job: job as never, summary: summary as never, onrefit: () => {} } });

describe('ModelHealth', () => {
  it('shows the calibration and parameter cards once the summary is in', () => {
    show({ pit: null, params: { r: stat, alpha: stat, s: stat, beta: stat } });
    expect(screen.getByTestId('pit-card')).toBeInTheDocument();
    expect(screen.getByTestId('params-card')).toBeInTheDocument();
  });

  it('shows no parameter card for a fast fit or an older API', () => {
    show({});
    expect(screen.getByTestId('pit-card')).toBeInTheDocument();
    expect(screen.queryByTestId('params-card')).toBeNull();
  });

  it('shows the fit details before the summary arrives', () => {
    show(null);
    expect(screen.getByTestId('fit-info')).toHaveTextContent('High-precision (MCMC)');
    expect(screen.queryByTestId('pit-card')).toBeNull();
  });
});
