import type {
  FitMode,
  IntervalMode,
  JobInfo,
  JobList,
  JobSummary,
  ResultsPage,
  ResultsQuery,
  Retention
} from './types';

export class ApiError extends Error {
  status: number;
  constructor(status: number, message: string) {
    super(message);
    this.name = 'ApiError';
    this.status = status;
  }
}

async function parse<T>(res: Response): Promise<T> {
  if (res.ok) return (await res.json()) as T;
  let message = `Request failed (HTTP ${res.status})`;
  try {
    const body = await res.json();
    if (body && typeof body.error === 'string') message = body.error;
  } catch {
    /* non-JSON error body: keep the generic message */
  }
  throw new ApiError(res.status, message);
}

export function createApi(fetchFn: typeof fetch = (...a) => fetch(...a)) {
  async function call<T>(url: string, init?: RequestInit): Promise<T> {
    // Every request identifies itself as this UI. The API requires the header on
    // state-changing routes (refit), and a cross-origin page cannot send it without a CORS
    // preflight. The server-side proxy sets it too (same-origin requests only).
    const headers = new Headers(init?.headers);
    headers.set('x-pareto-client', 'ui');
    let res: Response;
    try {
      res = await fetchFn(url, { ...init, headers });
    } catch {
      throw new ApiError(0, 'Could not reach the server');
    }
    return parse<T>(res);
  }

  return {
    uploadCsv: (
      file: File,
      fitMode: FitMode = 'auto',
      intervalMode: IntervalMode = 'auto',
      retention?: Retention,
      name?: string
    ) => {
      // No retention argument: the server applies its own default.
      let query = `fit_mode=${fitMode}&interval_mode=${intervalMode}`;
      if (retention?.mode === 'keep') query += `&retention=keep&retention_days=${retention.days}`;
      else if (retention?.mode === 'delete') query += '&retention=delete';
      if (name?.trim()) query += `&name=${encodeURIComponent(name.trim())}`;
      return call<{ job_id: string }>(`/api/uploads?${query}`, {
        method: 'POST',
        headers: { 'content-type': 'text/csv' },
        body: file
      });
    },
    deleteJob: (id: string) =>
      call<{ deleted: boolean }>(`/api/jobs/${encodeURIComponent(id)}`, { method: 'DELETE' }),
    refitJob: (id: string) =>
      call<{ job_id: string }>(`/api/jobs/${encodeURIComponent(id)}/refit`, { method: 'POST' }),
    listJobs: (page = 1) => call<JobList>(`/api/jobs?page=${page}&page_size=50`),
    getJob: (id: string) => call<JobInfo>(`/api/jobs/${encodeURIComponent(id)}`),
    getResults: (id: string, q: ResultsQuery) => {
      const p = new URLSearchParams({
        page: String(q.page),
        page_size: String(q.pageSize),
        sort: q.sort,
        order: q.order
      });
      if (q.quality) p.set('quality', q.quality);
      if (q.q) p.set('q', q.q);
      if (q.segment) p.set('segment', q.segment);
      return call<ResultsPage>(`/api/jobs/${encodeURIComponent(id)}/results?${p}`);
    },
    getSummary: (id: string) => call<JobSummary>(`/api/jobs/${encodeURIComponent(id)}/summary`)
  };
}

export const exportUrl = (id: string) => `/api/jobs/${encodeURIComponent(id)}/export.csv`;

export const api = createApi();
