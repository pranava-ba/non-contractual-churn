import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';

const goto = vi.fn();
vi.mock('$app/navigation', () => ({ goto: (...a: unknown[]) => goto(...a) }));

import HelpTour from '../src/lib/components/HelpTour.svelte';
import Tutorial from '../src/lib/components/Tutorial.svelte';

const KEY = 'pnbd.tutorial.hidden';

describe('HelpTour (first-run tutorial)', () => {
  beforeEach(() => {
    localStorage.clear();
    goto.mockReset();
  });

  it('opens on the first visit', async () => {
    render(HelpTour);
    expect(await screen.findByRole('dialog', { name: /welcome/i })).toBeInTheDocument();
    expect(screen.getByTestId('tutorial-step')).toHaveTextContent('Step 1 of 5');
  });

  it('stays closed once the user chose not to see it again', async () => {
    localStorage.setItem(KEY, '1');
    render(HelpTour);
    // onMount has run once the Help button is there; the dialog must not have opened.
    await screen.findByRole('button', { name: /open the tutorial/i });
    expect(screen.queryByRole('dialog')).toBeNull();
  });

  it('remembers "Don\'t show this again" when the dialog is closed', async () => {
    render(HelpTour);
    await screen.findByRole('dialog');
    await fireEvent.click(screen.getByLabelText(/don.t show this again/i));
    await fireEvent.click(screen.getByRole('button', { name: /^close$/i }));
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
    expect(localStorage.getItem(KEY)).toBe('1');
  });

  it('does not remember anything when the box is left unticked', async () => {
    render(HelpTour);
    await screen.findByRole('dialog');
    await fireEvent.click(screen.getByRole('button', { name: /^close$/i }));
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
    expect(localStorage.getItem(KEY)).toBeNull();
  });

  it('the Help button reopens it, with the box already ticked, and unticking it forgets the choice', async () => {
    localStorage.setItem(KEY, '1');
    render(HelpTour);
    await fireEvent.click(await screen.findByRole('button', { name: /open the tutorial/i }));
    const box = (await screen.findByLabelText(/don.t show this again/i)) as HTMLInputElement;
    expect(box.checked).toBe(true);
    await fireEvent.click(box);
    await fireEvent.click(screen.getByRole('button', { name: /^close$/i }));
    await waitFor(() => expect(localStorage.getItem(KEY)).toBeNull());
  });

  it('Escape closes it', async () => {
    render(HelpTour);
    await screen.findByRole('dialog');
    await fireEvent.keyDown(screen.getByRole('dialog'), { key: 'Escape' });
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
  });

  it('steps through to the sample data and sends the user to the upload page with it', async () => {
    render(HelpTour);
    await screen.findByRole('dialog');
    for (let n = 2; n <= 5; n++) {
      await fireEvent.click(screen.getByRole('button', { name: /^next$/i }));
      expect(screen.getByTestId('tutorial-step')).toHaveTextContent(`Step ${n} of 5`);
    }
    expect(screen.queryByRole('button', { name: /^next$/i })).toBeNull();
    // On the upload page itself the page is asked directly (navigating to the same route would
    // not re-run its start-up check).
    const asked = vi.fn();
    window.addEventListener('pnbd-load-sample', asked);
    await fireEvent.click(screen.getByRole('button', { name: /try the sample data/i }));
    window.removeEventListener('pnbd-load-sample', asked);
    expect(asked).toHaveBeenCalledTimes(1);
    expect(goto).not.toHaveBeenCalled();
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
  });

  it('from another page the sample button navigates to the upload page with the request', async () => {
    window.history.pushState({}, '', '/jobs/abc');
    render(HelpTour);
    await screen.findByRole('dialog');
    for (let n = 2; n <= 5; n++) await fireEvent.click(screen.getByRole('button', { name: /^next$/i }));
    await fireEvent.click(screen.getByRole('button', { name: /try the sample data/i }));
    expect(goto).toHaveBeenCalledWith('/?sample=1');
    window.history.pushState({}, '', '/');
  });

  it('still opens when localStorage is unavailable', async () => {
    const spy = vi.spyOn(Storage.prototype, 'getItem').mockImplementation(() => {
      throw new Error('blocked');
    });
    render(HelpTour);
    expect(await screen.findByRole('dialog')).toBeInTheDocument();
    spy.mockRestore();
  });
});

describe('Tutorial', () => {
  it('goes back and forth and restarts at step 1 when reopened', async () => {
    const { rerender } = render(Tutorial, { props: { open: true } });
    await fireEvent.click(screen.getByRole('button', { name: /^next$/i }));
    await fireEvent.click(screen.getByRole('button', { name: /^next$/i }));
    expect(screen.getByTestId('tutorial-step')).toHaveTextContent('Step 3 of 5');
    await fireEvent.click(screen.getByRole('button', { name: /^back$/i }));
    expect(screen.getByTestId('tutorial-step')).toHaveTextContent('Step 2 of 5');
    await rerender({ open: false });
    await rerender({ open: true });
    expect(screen.getByTestId('tutorial-step')).toHaveTextContent('Step 1 of 5');
  });

  it('explains the required columns', async () => {
    render(Tutorial, { props: { open: true } });
    await fireEvent.click(screen.getByRole('button', { name: /^next$/i }));
    expect(screen.getByText(/customer_id: any text or number/)).toBeInTheDocument();
    expect(screen.getByText(/transaction_date: when they bought/)).toBeInTheDocument();
    expect(screen.getByText(/amount \(optional\)/)).toBeInTheDocument();
  });
});

describe('tutorial wording', () => {
  it('uses the names on screen', async () => {
    render(Tutorial, { props: { open: true } });
    const text: string[] = [];
    for (let i = 0; i < 5; i++) {
      text.push(screen.getByRole('dialog').textContent ?? '');
      const next = screen.queryByRole('button', { name: 'Next' });
      if (next) await fireEvent.click(next);
    }
    const all = text.join(' ');
    expect(all).toMatch(/Advanced options/);
    expect(all).toMatch(/What to do/);
    expect(all).toMatch(/Still active/);
    expect(all).not.toMatch(/P\(alive\)|CLV range/);
  });
});
