// @vitest-environment node
import { existsSync, mkdtempSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { describe, expect, it } from 'vitest';
import { handleQuit } from '../src/lib/server/quit';

const file = () => join(mkdtempSync(join(tmpdir(), 'quit-')), 'quit.request');
const post = (headers: Record<string, string>) =>
  new Request('http://app.test/quit', { method: 'POST', headers });
const ours = { 'x-pareto-client': 'ui', 'sec-fetch-site': 'same-origin' };

describe('handleQuit', () => {
  it('is only available when the launcher gave a quit file', async () => {
    expect(await (await handleQuit(new Request('http://app.test/quit'), undefined)).json()).toEqual({ available: false });
    expect(await (await handleQuit(new Request('http://app.test/quit'), file())).json()).toEqual({ available: true });
    expect((await handleQuit(post(ours), undefined)).status).toBe(404);
  });

  it('writes the quit file for the app itself', async () => {
    const f = file();
    expect((await handleQuit(post(ours), f)).status).toBe(202);
    expect(existsSync(f)).toBe(true);
  });

  it('refuses other sites and requests without the client header', async () => {
    const f = file();
    expect((await handleQuit(post({ ...ours, 'sec-fetch-site': 'cross-site' }), f)).status).toBe(403);
    expect((await handleQuit(post({ 'sec-fetch-site': 'same-origin' }), f)).status).toBe(403);
    expect(existsSync(f)).toBe(false);
  });
});
