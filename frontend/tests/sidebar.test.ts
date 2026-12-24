import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';

const listJobs = vi.fn();
const navigated: (() => void)[] = [];
const page = vi.hoisted(() => ({ url: new URL('http://x/jobs/b') }));
vi.mock('$app/navigation', () => ({ afterNavigate: (f: () => void) => navigated.push(f) }));
vi.mock('$app/state', () => ({ page }));
vi.mock('$lib/api', () => ({ api: { listJobs: (...a: unknown[]) => listJobs(...a) } }));

import Sidebar from '../src/lib/components/Sidebar.svelte';

const item = (id: string, over = {}) => ({
  id, name: `name ${id}`, status: 'done', created_at: '2026-01-01T00:00:00Z', n_customers: 3, ...over
});
const reply = (jobs: unknown[], total = jobs.length) => Promise.resolve({ total, jobs });

describe('Sidebar', () => {
  beforeEach(() => {
    listJobs.mockReset();
    navigated.length = 0;
  });

  it('lists forecasts as links and marks the current one', async () => {
    listJobs.mockReturnValue(reply([item('a'), item('b')]));
    render(Sidebar);
    const current = await screen.findByRole('link', { name: /name b/ });
    expect(current).toHaveAttribute('href', '/jobs/b');
    expect(current).toHaveAttribute('aria-current', 'page');
    expect(screen.getByRole('link', { name: /name a/ })).not.toHaveAttribute('aria-current');
  });

  it('shows the state of unfinished forecasts', async () => {
    listJobs.mockReturnValue(
      reply([item('a', { status: 'running' }), item('c', { status: 'queued' }), item('d', { status: 'failed' })])
    );
    render(Sidebar);
    expect(await screen.findByText('running')).toBeInTheDocument();
    expect(screen.getByText('queued')).toBeInTheDocument();
    expect(screen.getByText('failed')).toBeInTheDocument();
  });

  it('keeps "New forecast" when the list cannot be loaded', async () => {
    listJobs.mockRejectedValue(new Error('old API'));
    render(Sidebar);
    expect(await screen.findByText('Past forecasts unavailable')).toBeInTheDocument();
    expect(screen.getByRole('link', { name: /new forecast/i })).toHaveAttribute('href', '/');
  });

  it('drops a deleted forecast on the next navigation', async () => {
    listJobs.mockReturnValueOnce(reply([item('a'), item('b')])).mockReturnValue(reply([item('b')]));
    render(Sidebar);
    await screen.findByRole('link', { name: /name a/ });
    navigated.forEach((f) => f());
    await waitFor(() => expect(screen.queryByRole('link', { name: /name a/ })).toBeNull());
  });

  it('appends older forecasts on request', async () => {
    listJobs.mockImplementation((n: number) => reply([item(n === 1 ? 'a' : 'z')], 2));
    render(Sidebar);
    await fireEvent.click(await screen.findByRole('button', { name: /show older/i }));
    expect(await screen.findByRole('link', { name: /name z/ })).toBeInTheDocument();
    expect(screen.getByRole('link', { name: /name a/ })).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: /show older/i })).toBeNull();
  });

  it('toggles the narrow-screen menu', async () => {
    listJobs.mockReturnValue(reply([]));
    render(Sidebar);
    const menu = screen.getByRole('button', { name: /menu/i });
    expect(menu).toHaveAttribute('aria-expanded', 'false');
    await fireEvent.click(menu);
    expect(menu).toHaveAttribute('aria-expanded', 'true');
  });
});

describe('Sidebar tour', () => {
  it('keeps the tour and its button outside the part that narrow screens collapse', async () => {
    localStorage.clear();
    listJobs.mockReturnValue(reply([]));
    render(Sidebar);
    const collapsible = document.getElementById('sidebar-body')!;
    expect(collapsible).not.toContainElement(await screen.findByRole('dialog'));
    expect(collapsible).not.toContainElement(screen.getByRole('button', { name: /open the tutorial/i }));
  });
});
