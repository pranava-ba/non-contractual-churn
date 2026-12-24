import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';

const goto = vi.fn();
const uploadCsv = vi.fn();
vi.mock('$app/navigation', () => ({ goto: (...a: unknown[]) => goto(...a) }));
vi.mock('$lib/api', async (orig) => {
  const actual = await orig<typeof import('../src/lib/api')>();
  return { ...actual, api: { uploadCsv: (...a: unknown[]) => uploadCsv(...a) } };
});

import { ApiError } from '../src/lib/api';
import Page from '../src/routes/+page.svelte';

const pick = async (file: File) =>
  fireEvent.change(screen.getByLabelText(/choose a csv/i), { target: { files: [file] } });

describe('upload page', () => {
  beforeEach(() => {
    goto.mockReset();
    uploadCsv.mockReset();
  });

  it('uploads a valid file and navigates to the job page', async () => {
    uploadCsv.mockResolvedValue({ job_id: 'job-42' });
    render(Page);
    await pick(
      new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' })
    );

    const button = await screen.findByRole('button', { name: /forecast/i });
    await fireEvent.click(button);

    await waitFor(() => expect(goto).toHaveBeenCalledWith('/jobs/job-42'));
  });

  it('defaults to auto and passes a changed precision mode to the upload', async () => {
    uploadCsv.mockResolvedValue({ job_id: 'job-7' });
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' }));
    const select = (await screen.findByLabelText(/precision/i)) as HTMLSelectElement;
    expect(select.value).toBe('auto');
    await fireEvent.change(select, { target: { value: 'mcmc' } });
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    await waitFor(() => expect(uploadCsv).toHaveBeenCalledWith(expect.any(File), 'mcmc', 'auto', undefined, 'log'));
  });

  it('sends interval_mode none when the file has no amount column', async () => {
    uploadCsv.mockResolvedValue({ job_id: 'job-8' });
    render(Page);
    await pick(new File(['customer_id,transaction_date\n1,2024-01-01\n'], 'log.csv', { type: 'text/csv' }));
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    await waitFor(() => expect(uploadCsv).toHaveBeenCalledWith(expect.any(File), 'auto', 'none', undefined, 'log'));
  });

  it('offers the CLV-range selector only when the file has an amount column', async () => {
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'a.csv', { type: 'text/csv' }));
    expect(await screen.findByLabelText(/value range/i)).toBeInTheDocument();
    await pick(new File(['customer_id,transaction_date\n1,2024-01-01\n'], 'b.csv', { type: 'text/csv' }));
    await waitFor(() => expect(screen.queryByLabelText(/value range/i)).toBeNull());
    expect(await screen.findByLabelText(/precision/i)).toBeInTheDocument();
  });

  it('shows header problems and does not offer to upload', async () => {
    render(Page);
    await pick(new File(['id,date\n1,2024-01-01\n'], 'log.csv', { type: 'text/csv' }));
    expect(await screen.findByText(/missing required column "customer_id"/i)).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: /forecast/i })).not.toBeInTheDocument();
  });

  it('warns when there is no amount column', async () => {
    render(Page);
    await pick(new File(['customer_id,transaction_date\n1,2024-01-01\n'], 'log.csv', { type: 'text/csv' }));
    expect(await screen.findByText(/no lifetime-value \(clv\) figures/i)).toBeInTheDocument();
  });

  it('shows the server error when the upload is rejected', async () => {
    uploadCsv.mockRejectedValue(new ApiError(400, 'transaction log is empty'));
    render(Page);
    await pick(new File(['customer_id,transaction_date\n1,2024-01-01\n'], 'log.csv', { type: 'text/csv' }));
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    expect(await screen.findByText('transaction log is empty')).toBeInTheDocument();
    expect(goto).not.toHaveBeenCalled();
  });
  it('defaults data retention to the server\'s standard period', async () => {
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' }));
    const select = (await screen.findByLabelText(/keep my file/i)) as HTMLSelectElement;
    expect(select.value).toBe('default');
    for (const name of ['Standard period', '7 days', '30 days', '90 days', 'Delete after forecasting']) {
      expect(screen.getByRole('option', { name })).toBeInTheDocument();
    }
    expect(screen.getByText('Your file is kept for the standard period.')).toBeInTheDocument();
    await fireEvent.change(select, { target: { value: '7' } });
    expect(screen.getByText('Your file is kept for 7 days.')).toBeInTheDocument();
    await fireEvent.change(select, { target: { value: 'delete' } });
    expect(screen.getByText('Your file is deleted as soon as the forecast is ready.')).toBeInTheDocument();
  });

  it('names the forecast after the file and sends an edited name', async () => {
    uploadCsv.mockResolvedValue({ job_id: 'job-n' });
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'q3_sales.csv', { type: 'text/csv' }));
    const name = (await screen.findByLabelText('Name')) as HTMLInputElement;
    expect(name.value).toBe('q3_sales');
    await fireEvent.input(name, { target: { value: 'Autumn' } });
    await fireEvent.click(screen.getByRole('button', { name: /forecast/i }));
    await waitFor(() =>
      expect(uploadCsv).toHaveBeenCalledWith(expect.any(File), 'auto', 'auto', undefined, 'Autumn')
    );
  });

  it('keeps the technical settings in a closed Advanced options section', async () => {
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' }));
    const details = (await screen.findByText('Advanced options')).closest('details') as HTMLDetailsElement;
    expect(details.open).toBe(false);
    for (const label of [/precision/i, /value range/i, /keep my file/i]) {
      expect(details).toContainElement(screen.getByLabelText(label));
    }
  });

  it('passes the chosen retention days to the upload', async () => {
    uploadCsv.mockResolvedValue({ job_id: 'job-9' });
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' }));
    await fireEvent.change(await screen.findByLabelText(/keep my file/i), { target: { value: '90' } });
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    await waitFor(() =>
      expect(uploadCsv).toHaveBeenCalledWith(expect.any(File), 'auto', 'auto', { mode: 'keep', days: 90 }, 'log')
    );
  });

  it('passes delete-after-forecast and warns that refit is then impossible', async () => {
    uploadCsv.mockResolvedValue({ job_id: 'job-10' });
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' }));
    await fireEvent.change(await screen.findByLabelText(/keep my file/i), { target: { value: 'delete' } });
    expect(screen.getByText(/no high-precision refit/i)).toBeInTheDocument();
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    await waitFor(() =>
      expect(uploadCsv).toHaveBeenCalledWith(expect.any(File), 'auto', 'auto', { mode: 'delete' }, 'log')
    );
  });

  it('shows the server message when it rejects the retention choice', async () => {
    uploadCsv.mockRejectedValue(new ApiError(400, 'retention_days must be an integer between 1 and 14'));
    render(Page);
    await pick(new File(['customer_id,transaction_date,amount\n1,2024-01-01,5\n'], 'log.csv', { type: 'text/csv' }));
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    expect(await screen.findByRole('alert')).toHaveTextContent(/between 1 and 14/);
  });
  it('loads the bundled sample dataset on request and lets the user forecast it', async () => {
    const csv = 'customer_id,transaction_date,amount\n1,1997-01-01,29.33\n';
    const fetchSpy = vi.spyOn(globalThis, 'fetch').mockResolvedValue(new Response(csv, { status: 200 }));
    uploadCsv.mockResolvedValue({ job_id: 'job-sample' });
    render(Page);
    await fireEvent.click(screen.getByRole('button', { name: /try the sample data/i }));
    expect(fetchSpy).toHaveBeenCalledWith('/cdnow_sample.csv');
    expect(await screen.findByText(/cdnow_sample\.csv/)).toBeInTheDocument();
    await fireEvent.click(await screen.findByRole('button', { name: /forecast/i }));
    await waitFor(() => expect(uploadCsv).toHaveBeenCalled());
    expect((uploadCsv.mock.calls[0][0] as File).name).toBe('cdnow_sample.csv');
    fetchSpy.mockRestore();
  });

  it('says so when the sample cannot be loaded', async () => {
    const fetchSpy = vi.spyOn(globalThis, 'fetch').mockResolvedValue(new Response('nope', { status: 404 }));
    render(Page);
    await fireEvent.click(screen.getByRole('button', { name: /try the sample data/i }));
    expect(await screen.findByRole('alert')).toHaveTextContent(/could not load the sample/i);
    fetchSpy.mockRestore();
  });

  it('loads the sample straight away when opened as /?sample=1', async () => {
    const fetchSpy = vi
      .spyOn(globalThis, 'fetch')
      .mockResolvedValue(new Response('customer_id,transaction_date\n1,1997-01-01\n', { status: 200 }));
    window.history.pushState({}, '', '/?sample=1');
    render(Page);
    expect(await screen.findByText(/cdnow_sample\.csv/)).toBeInTheDocument();
    expect(fetchSpy).toHaveBeenCalledWith('/cdnow_sample.csv');
    window.history.pushState({}, '', '/');
    fetchSpy.mockRestore();
  });
  it('loads the sample when asked by the tutorial while already open', async () => {
    const fetchSpy = vi
      .spyOn(globalThis, 'fetch')
      .mockResolvedValue(new Response('customer_id,transaction_date\n1,1997-01-01\n', { status: 200 }));
    render(Page);
    window.dispatchEvent(new CustomEvent('pnbd-load-sample'));
    expect(await screen.findByText(/cdnow_sample\.csv/)).toBeInTheDocument();
    fetchSpy.mockRestore();
  });
});

describe('other sample datasets', () => {
  it('loads the one picked and names the forecast after it', async () => {
    const fetchSpy = vi
      .spyOn(globalThis, 'fetch')
      .mockResolvedValue(new Response('customer_id,transaction_date\n1,2024-01-01\n'));
    render(Page);
    await fireEvent.click(screen.getByRole('button', { name: /grocery shop/i }));
    expect(fetchSpy).toHaveBeenCalledWith('/samples/grocery.csv');
    expect(await screen.findByLabelText('Name')).toHaveValue('Grocery shop');
    fetchSpy.mockRestore();
  });
});
