import { render, screen } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import SummaryTiles from '../src/lib/components/SummaryTiles.svelte';
import type { JobSummary } from '../src/lib/types';

const hist = { edges: [0, 1], counts: [0] };
const base: JobSummary = {
  job_id: 'j',
  n_customers: 1234,
  quality_counts: { ok: 1200, insufficient_history: 34 },
  mean_p_alive: 0.6234,
  total_expected_purchases: 4567.8,
  has_clv: true,
  total_clv: 98765.4321,
  has_clv_interval: false,
  histograms: { p_alive: hist, expected_purchases: hist, clv_point: hist }
};

describe('SummaryTiles', () => {
  it('shows the headline numbers, formatted', () => {
    render(SummaryTiles, { props: { summary: base } });
    expect(screen.getByText('1,234')).toBeInTheDocument();
    expect(screen.getByText('62.3%')).toBeInTheDocument();
    expect(screen.getByText('98,765.43')).toBeInTheDocument();
  });

  it('labels the CLV tile as covering repeat customers only', () => {
    render(SummaryTiles, { props: { summary: base } });
    expect(screen.getByText('Total value (repeat customers)')).toBeInTheDocument();
  });

  it('states what each statistic leaves out, per statistic', () => {
    render(SummaryTiles, {
      props: {
        summary: {
          ...base,
          n_customers: 100,
          quality_counts: { ok: 60, insufficient_history: 30, clv_unavailable: 6, forecast_unavailable: 4 }
        }
      }
    });
    // Forecast statistics drop only customers whose forecast could not be computed.
    expect(
      screen.getByText(/Still-active and expected-purchase figures exclude 4 customers whose forecast could not be computed/i)
    ).toBeInTheDocument();
    // The CLV total covers only the 60 repeat customers with a usable spend estimate.
    const clv = screen.getByText(/Total value covers 60 of 100 customers/i);
    expect(clv).toHaveTextContent(/30 one-time buyers/i);
    expect(clv).toHaveTextContent(/6 repeat customers without a usable spend estimate/i);
    expect(clv).toHaveTextContent(/4 without a forecast/i);
  });

  it('adds no caption when nothing is excluded', () => {
    render(SummaryTiles, {
      props: { summary: { ...base, n_customers: 5, quality_counts: { ok: 5 } } }
    });
    expect(screen.queryByText(/exclude/i)).not.toBeInTheDocument();
    expect(screen.queryByText(/Total value covers/i)).not.toBeInTheDocument();
  });

  // Gamma-Gamma was fitted (has_clv) but every repeat customer is clv_unavailable: no tile
  // claiming "$0.00", no "covers 0 of N" caption, one explanatory line instead.
  it('with CLV but no customer covered hides the tile and explains why in one line', () => {
    render(SummaryTiles, {
      props: {
        summary: {
          ...base,
          n_customers: 10,
          total_clv: 0,
          quality_counts: { insufficient_history: 7, clv_unavailable: 3 }
        }
      }
    });
    expect(screen.queryByText(/total value/i)).not.toBeInTheDocument();
    expect(screen.queryByText(/covers 0 of/i)).not.toBeInTheDocument();
    expect(
      screen.getByText('No customer has a usable spend estimate, so no lifetime-value figures.')
    ).toBeInTheDocument();
  });

  it('without CLV hides the tile and explains why in one line', () => {
    render(SummaryTiles, {
      props: {
        summary: {
          ...base,
          has_clv: false,
          total_clv: null,
          quality_counts: { ok: 1200, insufficient_history: 34 },
          histograms: { p_alive: hist, expected_purchases: hist, clv_point: null }
        }
      }
    });
    expect(screen.queryByText(/total value/i)).not.toBeInTheDocument();
    expect(
      screen.getByText('No spend data in this upload, so no lifetime-value figures.')
    ).toBeInTheDocument();
    // The forecast tiles are unaffected.
    expect(screen.getByText('62.3%')).toBeInTheDocument();
  });
});
