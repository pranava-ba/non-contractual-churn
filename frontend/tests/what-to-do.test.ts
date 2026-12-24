import { render, screen } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import WhatToDo from '../src/lib/components/WhatToDo.svelte';
import type { JobSummary } from '../src/lib/types';

const hist = { edges: [0, 1], counts: [0] };
const base: JobSummary = {
  job_id: 'j',
  n_customers: 100,
  quality_counts: { ok: 100 },
  mean_p_alive: 0.412,
  total_expected_purchases: 190,
  has_clv: true,
  total_clv: 68000,
  has_clv_interval: false,
  histograms: { p_alive: hist, expected_purchases: hist, clv_point: hist },
  slipping: { count: 12, total_clv: 1900 },
  pit: { bins: Array(10).fill(15), n: 150, ks: 0.02, ks_critical_5pct: 0.11, calibrated: true }
};
const show = (over: Partial<JobSummary> = {}) =>
  render(WhatToDo, { props: { summary: { ...base, ...over } } });

describe('WhatToDo', () => {
  it('leads with who is active and what their value totals', () => {
    show();
    expect(screen.getByTestId('headline')).toHaveTextContent(
      'About 41% of your customers are still active. Their expected value totals 68,000.00.'
    );
  });

  it('links the slipping-away card to the filtered customer list', () => {
    show();
    expect(screen.getByText('12 valuable customers may be slipping away')).toBeInTheDocument();
    expect(screen.getByText(/top quarter by value, less than 50% likely/i)).toHaveTextContent('Worth 1,900.00.');
    expect(screen.getByRole('link', { name: 'See them' })).toHaveAttribute(
      'href', '?tab=customers&segment=slipping'
    );
  });

  it('uses the singular for one customer', () => {
    show({ slipping: { count: 1, total_clv: 5 } });
    expect(screen.getByText('1 valuable customer may be slipping away')).toBeInTheDocument();
  });

  it.each([['null', null], ['missing', undefined], ['zero', { count: 0, total_clv: 0 }]])(
    'hides the slipping card when it is %s',
    (_n, slipping) => {
      show({ slipping });
      expect(screen.queryByText(/slipping away/i)).toBeNull();
    }
  );

  it.each([
    ['The forecast matched your past data', base.pit],
    ['The forecast did not match your past data well', { ...base.pit!, calibrated: false }],
    ['The forecast was not checked against your past data', null],
    ['The forecast was not checked against your past data', { ...base.pit!, n: 40 }]
  ])('says "%s"', (text, pit) => {
    show({ pit });
    expect(screen.getByText(text)).toBeInTheDocument();
    expect(screen.getByRole('link', { name: 'Model health' })).toHaveAttribute('href', '?tab=health');
  });

  it('shows no value figures at all without spend data', () => {
    show({ has_clv: false, total_clv: null, slipping: null });
    expect(screen.getByTestId('headline')).toHaveTextContent('About 41% of your customers are still active.');
    expect(document.body.textContent).not.toMatch(/value totals|0\.00/);
  });

  it('does not report 0% when no forecast could be computed', () => {
    show({ quality_counts: { forecast_unavailable: 100 }, mean_p_alive: 0, has_clv: false, total_clv: null });
    expect(screen.getByTestId('headline')).toHaveTextContent('No forecast could be computed for these customers.');
  });
});

describe('WhatToDo without a check', () => {
  it('does not claim history is the reason, or that a test ran', () => {
    show({ pit: null });
    expect(screen.getByText('The forecast was not checked against your past data')).toBeInTheDocument();
    expect(document.body.textContent).not.toMatch(/not enough history|based on testing/i);
  });
});
