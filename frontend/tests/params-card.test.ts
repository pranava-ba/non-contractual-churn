import { render, screen, within } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';

import ParamsCard from '../src/lib/components/ParamsCard.svelte';

const p = (mean: number) => ({ mean, sd: mean / 10, lo: mean * 0.8, hi: mean * 1.2 });
const params = (over: object = {}) => ({ r: p(0.7), alpha: p(11), s: p(2), beta: p(13), ...over });

describe('ParamsCard', () => {
  it('lists the four parameters with estimate and 90% range', () => {
    render(ParamsCard, { props: { params: params() } });
    const r = screen.getByTestId('param-r');
    expect(within(r).getByText('0.70')).toBeInTheDocument();
    expect(within(r).getByText('0.56 to 0.84')).toBeInTheDocument();
    const alpha = screen.getByTestId('param-alpha');
    expect(within(alpha).getByText('11.0')).toBeInTheDocument();
    expect(within(alpha).getByText('8.80 to 13.2')).toBeInTheDocument();
    expect(screen.getByTestId('param-s')).toBeInTheDocument();
    expect(screen.getByTestId('param-beta')).toBeInTheDocument();
  });

  it('states the purchase rate and lifetime from the posterior means', () => {
    render(ParamsCard, { props: { params: params() } });
    // r / alpha = 0.7 / 11 = 0.06 per week; beta / (s - 1) = 13 / 1 = 13 weeks.
    const sentence = screen.getByTestId('params-summary');
    expect(sentence).toHaveTextContent(/about 0\.06 times a week/);
    expect(sentence).toHaveTextContent(/stays active for about 13 weeks/);
  });

  it('leaves out the lifetime when s is 1 or less (the mean lifetime is then unbounded)', () => {
    render(ParamsCard, { props: { params: params({ s: p(0.6) }) } });
    const sentence = screen.getByTestId('params-summary');
    expect(sentence).toHaveTextContent(/times a week/);
    expect(sentence).not.toHaveTextContent(/stays active/);
  });
});
