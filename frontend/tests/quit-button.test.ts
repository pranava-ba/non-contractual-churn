import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import QuitButton from '../src/lib/components/QuitButton.svelte';

const server = (available: boolean) =>
  vi.spyOn(globalThis, 'fetch').mockImplementation(async (_u, init) =>
    init?.method === 'POST' ? new Response(null, { status: 202 }) : new Response(JSON.stringify({ available }))
  );
const posts = (spy: ReturnType<typeof server>) => spy.mock.calls.filter((c) => c[1]?.method === 'POST');
afterEach(() => vi.restoreAllMocks());

describe('QuitButton', () => {
  it('quits after a confirmation and says the app has closed', async () => {
    const spy = server(true);
    vi.spyOn(window, 'confirm').mockReturnValue(true);
    render(QuitButton);
    await fireEvent.click(await screen.findByRole('button', { name: 'Quit app' }));
    expect(await screen.findByRole('alertdialog')).toHaveTextContent('The app has closed');
    expect(posts(spy)).toHaveLength(1);
  });

  it('does nothing when the confirmation is cancelled', async () => {
    const spy = server(true);
    vi.spyOn(window, 'confirm').mockReturnValue(false);
    render(QuitButton);
    await fireEvent.click(await screen.findByRole('button', { name: 'Quit app' }));
    expect(posts(spy)).toHaveLength(0);
  });

  it('is not shown when the app cannot be quit from the page', async () => {
    const spy = server(false);
    render(QuitButton);
    await vi.waitFor(() => expect(spy).toHaveBeenCalled());
    await new Promise((r) => setTimeout(r, 20));
    expect(screen.queryByRole('button', { name: 'Quit app' })).toBeNull();
  });
});
