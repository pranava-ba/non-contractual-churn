import type { EChartsCoreOption } from 'echarts/core';
import type { Histogram, PitSummary } from './types';

export interface HistogramOptions {
  /** Names the chart for screen readers: ECharts builds its aria description from the title. */
  title: string;
  seriesName: string;
  xLabel: string;
  fmt: (n: number) => string;
}

export function histogramOption(h: Histogram, o: HistogramOptions): EChartsCoreOption {
  if (h.edges.length !== h.counts.length + 1) {
    throw new Error('edges must have counts.length + 1 entries');
  }
  const labels = h.counts.map((_, i) => `${o.fmt(h.edges[i])}–${o.fmt(h.edges[i + 1])}`);
  return {
    title: { text: o.title, show: false },
    aria: { enabled: true },
    tooltip: { trigger: 'axis', axisPointer: { type: 'shadow' } },
    grid: { left: 56, right: 16, top: 24, bottom: 56 },
    xAxis: {
      type: 'category',
      data: labels,
      name: o.xLabel,
      nameLocation: 'middle',
      nameGap: 38,
      axisLabel: { hideOverlap: true }
    },
    yAxis: { type: 'value', name: 'Customers', minInterval: 1 },
    series: [
      { name: o.seriesName, type: 'bar', data: h.counts, barCategoryGap: '8%', itemStyle: { color: '#2563eb' } }
    ]
  };
}

const PIT_EDGES = ['0', '0.1', '0.2', '0.3', '0.4', '0.5', '0.6', '0.7', '0.8', '0.9', '1'];

/** PIT histogram: ten bars and a dashed line at the count a calibrated model would give each bin (n / 10). */
export function pitHistogramOptions(pit: PitSummary): EChartsCoreOption {
  const labels = pit.bins.map((_, i) => `${PIT_EDGES[i]}–${PIT_EDGES[i + 1]}`);
  return {
    title: { text: 'Calibration check (PIT histogram)', show: false },
    aria: { enabled: true },
    tooltip: { trigger: 'axis', axisPointer: { type: 'shadow' } },
    grid: { left: 56, right: 16, top: 24, bottom: 56 },
    xAxis: {
      type: 'category',
      data: labels,
      name: 'Where the actual outcome fell in the forecast',
      nameLocation: 'middle',
      nameGap: 38,
      axisLabel: { hideOverlap: true }
    },
    yAxis: { type: 'value', name: 'Customers', minInterval: 1 },
    series: [
      {
        name: 'Customers',
        type: 'bar',
        data: pit.bins,
        barCategoryGap: '8%',
        itemStyle: { color: '#2563eb' },
        markLine: {
          silent: true,
          symbol: 'none',
          lineStyle: { color: '#64748b', type: 'dashed' },
          label: { position: 'insideEndTop' },
          data: [{ yAxis: pit.n / 10, label: { formatter: 'Expected if calibrated' } }]
        }
      }
    ]
  };
}
