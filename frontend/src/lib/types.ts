export type JobStatus = 'queued' | 'running' | 'done' | 'failed';
export type DataQuality = 'ok' | 'insufficient_history' | 'forecast_unavailable' | 'clv_unavailable';

export type FitMode = 'auto' | 'fast' | 'mcmc';
export type FitMethod = 'amortized' | 'mcmc';

export type IntervalMode = 'auto' | 'conformal' | 'parametric' | 'none';
export type IntervalMethod = 'conformal' | 'parametric';

/** What happens to the uploaded file: kept for `days`, or deleted as soon as the forecast is ready. */
export type Retention = { mode: 'keep'; days: number } | { mode: 'delete' };

export interface JobListItem {
  id: string;
  name: string;
  status: JobStatus;
  created_at: string;
  n_customers: number | null;
}

export interface JobList {
  total: number;
  jobs: JobListItem[];
}

export interface JobInfo {
  id: string;
  /** An older API omits it. */
  name?: string;
  status: JobStatus;
  error_reason: string | null;
  fit_mode: FitMode;
  fit_method: FitMethod | null;
  fit_note: string | null;
  interval_mode: IntervalMode;
  interval_method: IntervalMethod | null;
  interval_note: string | null;
  source_job_id: string | null;
  /** Whether the CLV figures are real. null until the job is done. */
  has_clv: boolean | null;
  /** Cohort size from the upload's validation parse; null for jobs created before it was stored. */
  n_customers: number | null;
  /**
   * Whether POST /jobs/{id}/refit would be accepted (done, not already MCMC, small enough for
   * MCMC, no refit pending). An older API omits it; the UI then offers no refit.
   */
  can_refit: boolean;
  /** Retention fields: an older API omits them, and the UI then shows no retention line. */
  retention_mode?: 'keep' | 'delete';
  retention_days?: number | null;
  /** ISO timestamp the uploaded file is deleted at; null once deleted or in delete mode. */
  files_expire_at?: string | null;
  /** ISO timestamp the uploaded file was deleted at; null while it still exists. */
  files_deleted_at?: string | null;
}

export interface CustomerRow {
  customer_id: string;
  expected_purchases: number;
  p_alive: number;
  clv_point: number;
  clv_lower: number;
  clv_upper: number;
  data_quality: DataQuality;
}

export type SortKey = 'customer_id' | 'expected_purchases' | 'p_alive' | 'clv_point' | 'data_quality';

export interface ResultsQuery {
  page: number;
  pageSize: number;
  sort: SortKey;
  order: 'asc' | 'desc';
  quality: DataQuality | '';
  q: string;
  segment?: 'slipping';
}

export interface ResultsPage {
  job_id: string;
  page: number;
  page_size: number;
  total: number;
  customers: CustomerRow[];
}

export interface Histogram {
  edges: number[];
  counts: number[];
}

/** Backtest PIT summary (Uniform(0,1) under a calibrated model). */
export interface PitSummary {
  /** Ten equal-width bins on [0,1]. */
  bins: number[];
  n: number;
  /** One-sample Kolmogorov-Smirnov statistic against Uniform(0,1). */
  ks: number;
  ks_critical_5pct: number;
  calibrated: boolean;
}

/** Posterior summary of one Pareto/NBD parameter: mean, sd, and a 90% credible interval. */
export interface ParamStat {
  mean: number;
  sd: number;
  lo: number;
  hi: number;
}

/** Posterior summary of the model parameters from a high-precision (MCMC) fit. */
export interface ParamSummary {
  r: ParamStat;
  alpha: ParamStat;
  s: ParamStat;
  beta: ParamStat;
}

export interface JobSummary {
  job_id: string;
  n_customers: number;
  quality_counts: Partial<Record<DataQuality, number>>;
  mean_p_alive: number;
  total_expected_purchases: number;
  /** False when the upload had no usable spend data: every clv_* is a 0.0 placeholder. */
  has_clv: boolean;
  /** null when has_clv is false. */
  total_clv: number | null;
  has_clv_interval: boolean;
  histograms: { p_alive: Histogram; expected_purchases: Histogram; clv_point: Histogram | null };
  /** null when no backtest ran (too little history, too few customers, or CLV range off); absent on an older API. */
  pit?: PitSummary | null;
  /** null for an amortized fit (no posterior); absent on an older API. */
  params?: ParamSummary | null;
  /** Valuable customers who may be leaving: null without value figures; absent on an older API. */
  slipping?: { count: number; total_clv: number } | null;
}
