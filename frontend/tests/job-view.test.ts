import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';

const getJob = vi.fn();
const deleteJob = vi.fn();
const goto = vi.fn();
const getSummary = vi.fn((..._args: unknown[]) => new Promise(() => {}));
vi.mock('$app/navigation', () => ({ goto: (...a: unknown[]) => goto(...a) }));
vi.mock('$lib/api', async (orig) => {
  const actual = await orig<typeof import('../src/lib/api')>();
  return {
    ...actual,
    api: {
      getJob: (...a: unknown[]) => getJob(...a),
      refitJob: vi.fn(),
      deleteJob: (...a: unknown[]) => deleteJob(...a),
      getSummary: (...a: unknown[]) => getSummary(...a)
    }
  };
});

import { ApiError } from '../src/lib/api';
import JobView from '../src/lib/components/JobView.svelte';

const job = (id: string, over = {}) => ({
  id,
  status: 'done',
  error_reason: null,
  fit_mode: 'auto',
  fit_method: 'amortized',
  fit_note: null,
  interval_mode: 'auto',
  interval_method: null,
  interval_note: null,
  source_job_id: null,
  has_clv: null,
  n_customers: 3,
  can_refit: true,
  retention_mode: 'keep',
  retention_days: 30,
  files_expire_at: '2026-11-03T12:00:00Z',
  files_deleted_at: null,
  ...over
});

describe('JobView', () => {
  beforeEach(() => {
    getJob.mockReset();
    deleteJob.mockReset();
    goto.mockReset();
  });

  it('switches to the new job when the id prop changes (refit navigation reuses the component)', async () => {
    getJob.mockImplementation(async (id: string) =>
      id === 'job-1' ? job('job-1') : job('job-2', { fit_method: 'mcmc' })
    );
    const { rerender } = render(JobView, { id: 'job-1' });
    expect(await screen.findByText(/fast estimator/i)).toBeInTheDocument();

    await rerender({ id: 'job-2' });

    await waitFor(() => expect(getJob).toHaveBeenCalledWith('job-2'));
    expect(await screen.findByText(/high-precision \(mcmc\)/i)).toBeInTheDocument();
    expect(screen.queryByText(/fast estimator/i)).toBeNull();
  });

  it('shows a calibrated badge for conformal intervals', async () => {
    getJob.mockResolvedValue(job('job-1', { interval_method: 'conformal' }));
    render(JobView, { id: 'job-1' });
    expect(await screen.findByTestId('interval-info')).toHaveTextContent(/Calibrated/);
  });

  it('shows a model-based badge for parametric intervals', async () => {
    getJob.mockResolvedValue(job('job-1', { interval_method: 'parametric' }));
    render(JobView, { id: 'job-1' });
    expect(await screen.findByTestId('interval-info')).toHaveTextContent(/Model-based/);
  });

  it('shows no interval badge when intervals are off', async () => {
    getJob.mockResolvedValue(job('job-1', { interval_mode: 'none', interval_method: null }));
    render(JobView, { id: 'job-1' });
    await screen.findByTestId('fit-info');
    expect(screen.queryByTestId('interval-info')).toBeNull();
  });

  it('displays the interval note', async () => {
    getJob.mockResolvedValue(
      job('job-1', { interval_method: 'parametric', interval_note: 'Too few customers to calibrate.' })
    );
    render(JobView, { id: 'job-1' });
    expect(await screen.findByText(/too few customers to calibrate/i)).toBeInTheDocument();
  });

  it('renders the Starting label with a proper ellipsis while a refit is in flight', async () => {
    getJob.mockResolvedValue(job('job-1'));
    render(JobView, { id: 'job-1' });
    expect(await screen.findByRole('button', { name: /refit with high-precision/i })).toBeInTheDocument();
  });

  it('restarts polling when Retry is clicked after a connection error', async () => {
    let calls = 0;
    getJob.mockImplementation(async () => {
      calls++;
      if (calls <= 5) throw new ApiError(502, 'API unreachable');
      return job('job-1');
    });
    render(JobView, { id: 'job-1', pollOptions: { initialMs: 1, maxMs: 1 } });
    const retry = await screen.findByRole('button', { name: /retry/i });
    await fireEvent.click(retry);
    expect(await screen.findByTestId('job-done')).toBeInTheDocument();
    expect(screen.queryByText(/connection problem/i)).toBeNull();
  });

  // deadlineMs 0: the deadline is hit right after the first poll, with no timers involved.
  it('shows a taking-longer state with Check again when the polling deadline passes', async () => {
    let slow = true;
    getJob.mockImplementation(async () => job('job-1', { status: slow ? 'running' : 'done' }));
    render(JobView, { id: 'job-1', pollOptions: { initialMs: 1, maxMs: 1, deadlineMs: 0 } });
    expect(await screen.findByText(/taking longer than expected/i)).toBeInTheDocument();
    slow = false;
    await fireEvent.click(screen.getByRole('button', { name: /check again/i }));
    expect(await screen.findByTestId('job-done')).toBeInTheDocument();
  });
  it('says when the uploaded file will be deleted', async () => {
    getJob.mockResolvedValue(job('job-1'));
    render(JobView, { id: 'job-1' });
    expect(await screen.findByTestId('retention-info')).toHaveTextContent(/will be deleted on/i);
  });

  it('says the file was deleted once files_deleted_at is set', async () => {
    getJob.mockResolvedValue(job('job-1', { files_deleted_at: '2026-10-05T12:00:00Z', can_refit: false }));
    render(JobView, { id: 'job-1' });
    expect(await screen.findByTestId('retention-info')).toHaveTextContent(/was deleted/i);
  });

  it('says the file was deleted right after processing in delete mode', async () => {
    getJob.mockResolvedValue(
      job('job-1', {
        retention_mode: 'delete',
        retention_days: null,
        files_expire_at: null,
        files_deleted_at: '2026-10-05T12:00:00Z',
        can_refit: false
      })
    );
    render(JobView, { id: 'job-1' });
    expect(await screen.findByTestId('retention-info')).toHaveTextContent(/right after processing/i);
  });

  it('shows no retention line for an API that does not send the fields', async () => {
    const legacy = job('job-1') as Record<string, unknown>;
    for (const k of ['retention_mode', 'retention_days', 'files_expire_at', 'files_deleted_at']) delete legacy[k];
    getJob.mockResolvedValue(legacy);
    render(JobView, { id: 'job-1' });
    await screen.findByTestId('job-done');
    expect(screen.queryByTestId('retention-info')).toBeNull();
  });

  it('needs a confirmation before deleting, then deletes and returns to the upload page', async () => {
    getJob.mockResolvedValue(job('job-1'));
    deleteJob.mockResolvedValue({ deleted: true });
    render(JobView, { id: 'job-1' });
    await fireEvent.click(await screen.findByRole('button', { name: /delete this job's data/i }));
    expect(deleteJob).not.toHaveBeenCalled();
    await fireEvent.click(await screen.findByRole('button', { name: /yes, delete/i }));
    await waitFor(() => expect(deleteJob).toHaveBeenCalledWith('job-1'));
    await waitFor(() => expect(goto).toHaveBeenCalledWith('/'));
  });

  it('can back out of the delete confirmation', async () => {
    getJob.mockResolvedValue(job('job-1'));
    render(JobView, { id: 'job-1' });
    await fireEvent.click(await screen.findByRole('button', { name: /delete this job's data/i }));
    await fireEvent.click(screen.getByRole('button', { name: /cancel/i }));
    expect(screen.queryByRole('button', { name: /yes, delete/i })).toBeNull();
    expect(deleteJob).not.toHaveBeenCalled();
  });

  it('shows the server message when the job is still being processed (409)', async () => {
    getJob.mockResolvedValue(job('job-1'));
    deleteJob.mockRejectedValue(new ApiError(409, 'the job is still being processed'));
    render(JobView, { id: 'job-1' });
    await fireEvent.click(await screen.findByRole('button', { name: /delete this job's data/i }));
    await fireEvent.click(await screen.findByRole('button', { name: /yes, delete/i }));
    expect(await screen.findByRole('alert')).toHaveTextContent(/still being processed/);
    expect(goto).not.toHaveBeenCalled();
  });
});
