import { render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';

vi.mock('../src/lib/components/Chart.svelte', async () => ({
  default: (await import('./stubs/ChartStub.svelte')).default
}));

import PitCard from '../src/lib/components/PitCard.svelte';

const pit = (over: object = {}) => ({
  bins: [10, 10, 10, 10, 10, 10, 10, 10, 10, 10],
  n: 100,
  ks: 0.03,
  ks_critical_5pct: 0.136,
  calibrated: true,
  ...over
});

describe('PitCard', () => {
  it('explains why there is no check when pit is null, with no chart', () => {
    render(PitCard, { props: { pit: null, intervalMethod: null } });
    expect(
      screen.getByText(
        /^Calibration check needs at least 26 weeks of earlier history and 100 customers, and the value range set to Automatic or Calibrated\. It is also skipped for very large uploads or if the backtest could not run/
      )
    ).toBeInTheDocument();
    expect(screen.queryByRole('img')).not.toBeInTheDocument();
  });

  it('shows the chart but no verdict when fewer than 100 customers', () => {
    render(PitCard, { props: { pit: pit({ n: 60, calibrated: false }), intervalMethod: 'conformal' } });
    expect(screen.getByRole('img', { name: /calibration/i })).toBeInTheDocument();
    expect(screen.queryByText(/look well calibrated/)).not.toBeInTheDocument();
    expect(screen.queryByText(/miscalibrated/)).not.toBeInTheDocument();
  });

  it('shows the calibrated verdict with the numbers', () => {
    render(PitCard, { props: { pit: pit(), intervalMethod: 'conformal' } });
    expect(screen.getByText('Forecasts look well calibrated on your earlier history.')).toBeInTheDocument();
    expect(screen.getByText(/100 customers/)).toBeInTheDocument();
    expect(screen.getByText(/KS 0\.03 vs 0\.14 allowed/)).toBeInTheDocument();
  });

  it('shows the miscalibrated verdict with the correction clause for conformal', () => {
    render(PitCard, {
      props: { pit: pit({ ks: 0.12, ks_critical_5pct: 0.04, n: 800, calibrated: false }), intervalMethod: 'conformal' }
    });
    expect(
      screen.getByText(
        'Forecasts are miscalibrated on your earlier history (KS 0.12 vs 0.04 allowed). The value range is corrected for this when set to Calibrated.'
      )
    ).toBeInTheDocument();
  });

  it('omits the correction clause for non-conformal intervals', () => {
    render(PitCard, {
      props: { pit: pit({ ks: 0.12, ks_critical_5pct: 0.04, n: 800, calibrated: false }), intervalMethod: 'parametric' }
    });
    expect(
      screen.getByText('Forecasts are miscalibrated on your earlier history (KS 0.12 vs 0.04 allowed).')
    ).toBeInTheDocument();
    expect(screen.queryByText(/corrected for this/)).not.toBeInTheDocument();
  });

  it('shows differing numbers next to a miscalibrated verdict even when they round alike', () => {
    render(PitCard, { props: { pit: pit({ ks: 0.0705, ks_critical_5pct: 0.068, n: 400, calibrated: false }), intervalMethod: 'parametric' } });
    const m = screen.getByText(/miscalibrated/).textContent!.match(/KS ([\d.]+) vs ([\d.]+) allowed/)!;
    expect(m[1]).not.toBe(m[2]);
  });

  it('says "just above" when ks exceeds the limit by less than the display precision', () => {
    render(PitCard, { props: { pit: pit({ ks: 0.068 + 1e-9, ks_critical_5pct: 0.068, n: 400, calibrated: false }), intervalMethod: 'parametric' } });
    const text = screen.getByText(/miscalibrated/).textContent!;
    expect(text).toMatch(/just above the allowed 0\.068000/);
    expect(text).not.toMatch(/vs/);
  });

  it('states the expected count per bar for screen readers', () => {
    render(PitCard, { props: { pit: pit({ n: 150 }), intervalMethod: 'conformal' } });
    expect(screen.getByText(/expected about 15 per bar if calibrated/)).toBeInTheDocument();
  });

  it('explains how to read the histogram', () => {
    render(PitCard, { props: { pit: pit(), intervalMethod: 'conformal' } });
    expect(screen.getByText(/flat histogram means well calibrated/i)).toBeInTheDocument();
    expect(screen.getByText(/U shape means forecasts too confident/i)).toBeInTheDocument();
    expect(screen.getByText(/hump means not confident enough/i)).toBeInTheDocument();
  });
});
