// @vitest-environment node
import { readFileSync } from 'node:fs';
import { describe, expect, it } from 'vitest';
import { SAMPLES } from '../src/lib/sample';

describe('sample datasets', () => {
  it('offers several, each with a source and a readable file', () => {
    expect(SAMPLES.length).toBeGreaterThanOrEqual(9);
    expect(new Set(SAMPLES.map((s) => s.url)).size).toBe(SAMPLES.length);
    for (const s of SAMPLES) {
      expect(s.source, s.title).not.toBe('');
      const lines = readFileSync(`static${s.url}`, 'utf8').split(/\r?\n/);
      expect(lines[0], s.url).toMatch(/^customer_id,transaction_date(,amount)?$/);
      expect(lines.length, s.url).toBeGreaterThan(500);
    }
  });
});
