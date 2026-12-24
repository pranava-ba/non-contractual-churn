// @vitest-environment node
// (server-side code: real sockets and Node's fetch, not jsdom)
import net from 'node:net';
import { describe, expect, it, vi } from 'vitest';
import { proxyRequest } from '../src/lib/server/proxy';

describe('proxyRequest', () => {
  it('forwards method, path, query and body to the API base', async () => {
    const fetchFn = vi.fn(async () => new Response('{"job_id":"abc"}', { status: 200 }));
    const req = new Request('http://app.test/api/uploads', {
      method: 'POST',
      headers: { 'content-type': 'text/csv', host: 'app.test', connection: 'keep-alive' },
      body: 'customer_id,transaction_date\n1,2024-01-01\n'
    });

    const res = await proxyRequest(req, '/uploads', '?x=1', 'http://api.test:8080', fetchFn);

    expect(res.status).toBe(200);
    expect(await res.json()).toEqual({ job_id: 'abc' });
    const [url, init] = fetchFn.mock.calls[0] as unknown as [string, RequestInit];
    expect(url).toBe('http://api.test:8080/uploads?x=1');
    expect(init.method).toBe('POST');
    const sent = new Headers(init.headers);
    expect(sent.get('content-type')).toBe('text/csv');
    expect(sent.has('host')).toBe(false); // hop-by-hop / origin-specific headers dropped
    expect(sent.has('connection')).toBe(false);
    expect((init as RequestInit & { duplex?: string }).duplex).toBe('half');
  });

  it('sends no body for GET and strips encoding headers from the response', async () => {
    const fetchFn = vi.fn(
      async () =>
        new Response('a,b\n', {
          status: 200,
          headers: { 'content-type': 'text/csv', 'content-encoding': 'gzip', 'content-length': '4' }
        })
    );
    const req = new Request('http://app.test/api/jobs/1/export.csv');

    const res = await proxyRequest(req, '/jobs/1/export.csv', '', 'http://api.test:8080', fetchFn);

    const init = (fetchFn.mock.calls[0] as unknown as [string, RequestInit])[1];
    expect(init.body).toBeUndefined();
    expect(res.headers.get('content-type')).toBe('text/csv');
    expect(res.headers.has('content-encoding')).toBe(false);
    expect(res.headers.has('content-length')).toBe(false);
  });

  // The API cuts an export short when its database fails mid-stream; fetch() then errors the
  // body stream. The proxy must pass that error through, never turn it into a clean end of file.
  it('propagates an upstream body that fails mid-stream as a failed body', async () => {
    const body = new ReadableStream<Uint8Array>({
      start(controller) {
        controller.enqueue(new TextEncoder().encode('customer_id,expected_purchases\n'));
        controller.error(new TypeError('terminated'));
      }
    });
    const fetchFn = vi.fn(async () => new Response(body, { status: 200, headers: { 'content-type': 'text/csv' } }));
    const res = await proxyRequest(
      new Request('http://app.test/api/jobs/1/export.csv'),
      '/jobs/1/export.csv',
      '',
      'http://api.test:8080',
      fetchFn
    );
    expect(res.status).toBe(200);
    await expect(res.text()).rejects.toThrow();
  });

  // The API closes every export connection but says keep-alive (so a cut-short export is
  // detected). A pooled socket could then be reused for the next request just before the close
  // lands; a private, non-pooled dispatcher per export keeps that race away from other requests.
  it('sends an export through a private dispatcher and everything else through the default pool', async () => {
    const fetchFn = vi.fn(async () => new Response('a,b\n', { status: 200 }));
    const dispatcher = { close: vi.fn(async () => {}) };
    const makeDispatcher = vi.fn(() => dispatcher);
    await proxyRequest(
      new Request('http://app.test/api/jobs/1/export.csv'),
      '/jobs/1/export.csv',
      '',
      'http://api.test:8080',
      fetchFn,
      makeDispatcher
    );
    await proxyRequest(
      new Request('http://app.test/api/jobs/1/results'),
      '/jobs/1/results',
      '?page=1',
      'http://api.test:8080',
      fetchFn,
      makeDispatcher
    );
    expect(makeDispatcher).toHaveBeenCalledTimes(1);
    const calls = fetchFn.mock.calls as unknown as [string, RequestInit & { dispatcher?: unknown }][];
    expect(calls[0][1].dispatcher).toBe(dispatcher);
    expect(calls[1][1].dispatcher).toBeUndefined();
  });

  it('builds a real non-pooled undici dispatcher for exports by default', async () => {
    const fetchFn = vi.fn(async () => new Response('a,b\n', { status: 200 }));
    await proxyRequest(
      new Request('http://app.test/api/jobs/1/export.csv'),
      '/jobs/1/export.csv',
      '',
      'http://api.test:8080',
      fetchFn
    );
    const init = (fetchFn.mock.calls[0] as unknown as [string, RequestInit & { dispatcher?: { dispatch?: unknown } }])[1];
    expect(typeof init.dispatcher?.dispatch).toBe('function');
  });

  describe('releases the private export dispatcher on every outcome', () => {
    const stub = () => ({ close: vi.fn(async () => {}), destroy: vi.fn(async () => {}) });
    const exportVia = (fetchFn: typeof fetch, d: ReturnType<typeof stub>) =>
      proxyRequest(
        new Request('http://app.test/api/jobs/1/export.csv'),
        '/jobs/1/export.csv',
        '',
        'http://api.test:8080',
        fetchFn,
        () => d
      );

    it('closes it after a complete body', async () => {
      const d = stub();
      const res = await exportVia(vi.fn(async () => new Response('a,b\n1,2\n')) as unknown as typeof fetch, d);
      expect(await res.text()).toBe('a,b\n1,2\n');
      expect(d.close).toHaveBeenCalledTimes(1);
      expect(d.destroy).not.toHaveBeenCalled();
    });

    it('destroys it when the upstream body fails mid-stream', async () => {
      const d = stub();
      const body = new ReadableStream<Uint8Array>({
        start(c) {
          c.enqueue(new TextEncoder().encode('a,b\n'));
          c.error(new TypeError('terminated'));
        }
      });
      const res = await exportVia(vi.fn(async () => new Response(body)) as unknown as typeof fetch, d);
      await expect(res.text()).rejects.toThrow();
      expect(d.destroy).toHaveBeenCalledTimes(1);
    });

    it('destroys it and cancels upstream when the consumer cancels', async () => {
      const d = stub();
      const upstreamCancel = vi.fn();
      const body = new ReadableStream<Uint8Array>({
        start(c) {
          c.enqueue(new TextEncoder().encode('a,b\n'));
        },
        cancel: upstreamCancel
      });
      const res = await exportVia(vi.fn(async () => new Response(body)) as unknown as typeof fetch, d);
      const reader = res.body!.getReader();
      await reader.read();
      await reader.cancel('client went away');
      expect(d.destroy).toHaveBeenCalledTimes(1);
      expect(upstreamCancel).toHaveBeenCalled();
    });

    it('destroys it when the API is unreachable', async () => {
      const d = stub();
      const res = await exportVia(
        vi.fn(async () => {
          throw new TypeError('fetch failed');
        }) as unknown as typeof fetch,
        d
      );
      expect(res.status).toBe(502);
      expect(d.destroy).toHaveBeenCalledTimes(1);
    });
  });

  // End to end over a real socket with the default (undici) fetch and Agent: a cut-short chunked
  // export -- what the API sends when its database fails mid-export -- must fail the proxied body.
  describe('against a real server', () => {
    const serve = async (payload: string) => {
      const server = net.createServer((s) =>
        s.once('data', () => {
          s.write(payload);
          s.end();
        })
      );
      await new Promise<void>((r) => server.listen(0, '127.0.0.1', () => r()));
      return { server, base: `http://127.0.0.1:${(server.address() as net.AddressInfo).port}` };
    };
    const head = 'HTTP/1.1 200 OK\r\nconnection: keep-alive\r\ncontent-type: text/csv\r\ntransfer-encoding: chunked\r\n\r\n';
    const chunk = '6\r\na,b,c\n\r\n';

    it('fails a cut-short export', async () => {
      const { server, base } = await serve(head + chunk);
      try {
        const res = await proxyRequest(new Request('http://app.test/api/jobs/1/export.csv'), '/jobs/1/export.csv', '', base);
        expect(res.status).toBe(200);
        await expect(res.text()).rejects.toThrow();
      } finally {
        server.close();
      }
    });

    it('passes a complete export through', async () => {
      const { server, base } = await serve(head + chunk + '0\r\n\r\n');
      try {
        const res = await proxyRequest(new Request('http://app.test/api/jobs/1/export.csv'), '/jobs/1/export.csv', '', base);
        expect(await res.text()).toBe('a,b,c\n');
      } finally {
        server.close();
      }
    });
  });

  it('returns 502 with a JSON error when the API is unreachable', async () => {
    const fetchFn = vi.fn(async () => {
      throw new TypeError('fetch failed');
    });
    const res = await proxyRequest(
      new Request('http://app.test/api/jobs/1'),
      '/jobs/1',
      '',
      'http://api.test:8080',
      fetchFn
    );
    expect(res.status).toBe(502);
    expect((await res.json()).error).toMatch(/unreachable/i);
  });
});

describe('proxyRequest X-Pareto-Client marking', () => {
  const upstreamHeaders = async (req: Request) => {
    const fetchFn = vi.fn(async () => new Response('{}', { status: 200 }));
    await proxyRequest(req, '/jobs/1/refit', '', 'http://api.test:8080', fetchFn);
    return new Headers((fetchFn.mock.calls[0] as unknown as [string, RequestInit])[1].headers);
  };

  it('marks a request with no Origin (same-origin GET, server-side caller) as the UI', async () => {
    const sent = await upstreamHeaders(new Request('http://app.test/api/jobs/1'));
    expect(sent.get('x-pareto-client')).toBe('ui');
  });

  it('marks a same-origin POST as the UI', async () => {
    const sent = await upstreamHeaders(
      new Request('http://app.test/api/jobs/1/refit', {
        method: 'POST',
        headers: { origin: 'http://app.test', 'sec-fetch-site': 'same-origin' }
      })
    );
    expect(sent.get('x-pareto-client')).toBe('ui');
  });

  it('never marks a cross-site request, even one that sent the header itself', async () => {
    const byOrigin = await upstreamHeaders(
      new Request('http://app.test/api/jobs/1/refit', {
        method: 'POST',
        headers: { origin: 'http://evil.test', 'x-pareto-client': 'ui' }
      })
    );
    expect(byOrigin.has('x-pareto-client')).toBe(false);

    const byFetchSite = await upstreamHeaders(
      new Request('http://app.test/api/jobs/1/refit', {
        method: 'POST',
        headers: { 'sec-fetch-site': 'cross-site' }
      })
    );
    expect(byFetchSite.has('x-pareto-client')).toBe(false);
  });

  // When the browser sends Sec-Fetch-Site it is the whole answer: it cannot be forged by a page,
  // and unlike an Origin comparison it is not fooled by a TLS-terminating or host-rewriting proxy
  // that makes request.url's origin differ from the one the browser saw.
  it('trusts Sec-Fetch-Site same-origin even when Origin differs from the proxied request URL', async () => {
    const sent = await upstreamHeaders(
      new Request('http://app.internal:3000/api/jobs/1/refit', {
        method: 'POST',
        headers: { origin: 'https://app.example.com', 'sec-fetch-site': 'same-origin' }
      })
    );
    expect(sent.get('x-pareto-client')).toBe('ui');
  });

  it('marks a request with Sec-Fetch-Site none (typed URL, bookmark) as the UI', async () => {
    const sent = await upstreamHeaders(
      new Request('http://app.test/api/jobs/1', { headers: { 'sec-fetch-site': 'none' } })
    );
    expect(sent.get('x-pareto-client')).toBe('ui');
  });

  it('strips the header for any other Sec-Fetch-Site value, even with a matching Origin', async () => {
    for (const site of ['cross-site', 'same-site', 'bogus']) {
      const sent = await upstreamHeaders(
        new Request('http://app.test/api/jobs/1/refit', {
          method: 'POST',
          headers: { origin: 'http://app.test', 'sec-fetch-site': site, 'x-pareto-client': 'ui' }
        })
      );
      expect(sent.has('x-pareto-client'), site).toBe(false);
    }
  });

  it('falls back to comparing Origin only when Sec-Fetch-Site is absent', async () => {
    const matching = await upstreamHeaders(
      new Request('http://app.test/api/jobs/1/refit', {
        method: 'POST',
        headers: { origin: 'http://app.test' }
      })
    );
    expect(matching.get('x-pareto-client')).toBe('ui');

    const foreign = await upstreamHeaders(
      new Request('http://app.test/api/jobs/1/refit', {
        method: 'POST',
        headers: { origin: 'http://evil.test', 'x-pareto-client': 'ui' }
      })
    );
    expect(foreign.has('x-pareto-client')).toBe(false);
  });
});

describe('proxyRequest and Expect: 100-continue', () => {
  it('does not pass it on: fetch refuses the header, so curl uploads would get a 502', async () => {
    const fetchFn = vi.fn(async () => new Response('{}', { status: 200 }));
    const req = new Request('http://app.test/api/uploads', {
      method: 'POST',
      headers: { 'content-type': 'text/csv', expect: '100-continue' },
      body: 'a'
    });
    await proxyRequest(req, '/uploads', '', 'http://api.test:8080', fetchFn);
    const [, init] = fetchFn.mock.calls[0] as unknown as [string, RequestInit];
    expect(new Headers(init.headers).has('expect')).toBe(false);
  });
});
