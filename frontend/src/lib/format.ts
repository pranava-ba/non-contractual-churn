import type { DataQuality, JobSummary } from './types';

const int = new Intl.NumberFormat('en-US', { maximumFractionDigits: 0 });
const money = new Intl.NumberFormat('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
const sig3 = new Intl.NumberFormat('en-US', { maximumSignificantDigits: 3 });

export const formatInt = (n: number) => int.format(n);
export const formatMoney = (n: number) => money.format(n);
export const formatPct = (p: number) => `${(p * 100).toFixed(1)}%`;
// 3 significant digits suit small values (0.0123), but would turn 1,497.6 into 1,500 -- from 100
// up, show whole numbers instead.
export const formatNum = (n: number) => (Math.abs(n) >= 100 ? int.format(n) : sig3.format(n));

export const QUALITY_LABEL: Record<DataQuality, string> = {
  ok: 'OK',
  insufficient_history: 'Low history',
  forecast_unavailable: 'No forecast',
  clv_unavailable: 'No value'
};

export const QUALITY_HELP: Record<DataQuality, string> = {
  ok: 'Full forecast and value.',
  insufficient_history:
    'Only one purchase on record, so the forecast is low-confidence. Any value shown rests on the cohort-wide average spend.',
  forecast_unavailable:
    'The forecast could not be computed for this customer. Values are shown as 0 and are not predictions.',
  clv_unavailable:
    'The forecast is fine, but spend per order is too uncertain, or average spend is zero or negative (for example refunds), so value cannot be estimated. value is shown as 0 and is not a prediction.'
};

// Value figures exist only when the job has them AND at least one customer is covered: a
// Gamma-Gamma fit whose repeat customers are all clv_unavailable would otherwise show "0.00".
export const showsValue = (s: JobSummary) =>
  s.has_clv && s.total_clv !== null && (s.quality_counts.ok ?? 0) > 0;

const plural = (n: number, one: string, many: string) => `${formatInt(n)} ${n === 1 ? one : many}`;

/** What the value total leaves out, or '' when it covers everyone (audit M7). */
export function valueCaption(s: JobSummary): string {
  const counts = s.quality_counts;
  const covered = counts.ok ?? 0;
  if (!showsValue(s) || s.n_customers - covered <= 0) return '';
  const oneTime = counts.insufficient_history ?? 0;
  const noSpend = counts.clv_unavailable ?? 0;
  const noForecast = counts.forecast_unavailable ?? 0;
  const left: string[] = [];
  if (oneTime > 0) left.push(plural(oneTime, 'one-time buyer', 'one-time buyers'));
  if (noSpend > 0) left.push(plural(noSpend, 'repeat customer', 'repeat customers') + ' without a usable spend estimate');
  if (noForecast > 0) left.push(`${formatInt(noForecast)} without a forecast`);
  return `Total value covers ${formatInt(covered)} of ${formatInt(s.n_customers)} customers; left out: ${left.join(', ')}.`;
}
