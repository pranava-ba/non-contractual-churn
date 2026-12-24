import { describe, expect, it } from 'vitest';
import { histogramOption, pitHistogramOptions } from '../src/lib/chartOptions';

const fmt = (n: number) => n.toFixed(1);

describe('histogramOption', () => {
  const h = { edges: [0, 1, 2, 3], counts: [5, 0, 7] };

  it('labels each bin with its range and carries the counts as bar data', () => {
    const o: any = histogramOption(h, { title: 'Distribution of P(alive)', seriesName: 'Customers', xLabel: 'P(alive)', fmt });
    expect(o.xAxis.data).toEqual(['0.0–1.0', '1.0–2.0', '2.0–3.0']);
    expect(o.series[0].type).toBe('bar');
    expect(o.series[0].data).toEqual([5, 0, 7]);
    expect(o.xAxis.name).toBe('P(alive)');
    expect(o.yAxis.name).toBe('Customers');
  });

  it('carries a hidden title so ECharts names the chart in its accessibility description', () => {
    const o: any = histogramOption(h, { title: 'Distribution of P(alive)', seriesName: 'Customers', xLabel: 'x', fmt });
    expect(o.title).toEqual({ text: 'Distribution of P(alive)', show: false });
  });

  it('enables accessibility descriptions and an axis tooltip', () => {
    const o: any = histogramOption(h, { title: 'T', seriesName: 'Customers', xLabel: 'x', fmt });
    expect(o.aria.enabled).toBe(true);
    expect(o.tooltip.trigger).toBe('axis');
  });

  it('rejects mismatched edges/counts', () => {
    expect(() => histogramOption({ edges: [0, 1], counts: [1, 2] }, { title: 't', seriesName: 's', xLabel: 'x', fmt })).toThrow(
      'edges must have counts.length + 1 entries'
    );
  });
});

describe('pitHistogramOptions', () => {
  const pit = { bins: [30, 12, 8, 10, 9, 11, 10, 7, 13, 40], n: 150, ks: 0.12, ks_critical_5pct: 0.11, calibrated: false };

  it('has ten labelled bins carrying the PIT counts', () => {
    const o: any = pitHistogramOptions(pit);
    expect(o.xAxis.data).toHaveLength(10);
    expect(o.xAxis.data[0]).toBe('0–0.1');
    expect(o.xAxis.data[9]).toBe('0.9–1');
    expect(o.series[0].type).toBe('bar');
    expect(o.series[0].data).toEqual(pit.bins);
    expect(o.yAxis.name).toBe('Customers');
  });

  it('marks the expected count n/10 with a labelled horizontal line', () => {
    const o: any = pitHistogramOptions(pit);
    const line = o.series[0].markLine.data[0];
    expect(line.yAxis).toBe(15);
    expect(line.label.formatter).toBe('Expected if calibrated');
    expect(o.aria.enabled).toBe(true);
  });
});

describe('dark theme', () => {
  it('draws both charts in the accent colour with muted text', () => {
    const h = histogramOption({ edges: [0, 1], counts: [1] }, { title: 't', seriesName: 's', xLabel: 'x', fmt });
    const p = pitHistogramOptions({ bins: Array(10).fill(1), n: 10, ks: 0, ks_critical_5pct: 1, calibrated: true });
    for (const o of [h, p] as any[]) {
      expect(o.series[0].itemStyle.color).toBe('#e8b34b');
      expect(o.textStyle.color).toBe('#8d95a3');
      expect(o.yAxis.splitLine.lineStyle.color).toBe('#2a2e36');
    }
  });
});
