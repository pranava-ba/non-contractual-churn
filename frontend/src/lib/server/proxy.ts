import { Agent, fetch as undiciFetch } from 'undici';

// Headers that describe the browser<->frontend hop, not the frontend<->API hop.
const DROP_REQUEST = new Set(['host', 'connection', 'keep-alive', 'transfer-encoding', 'upgrade', 'content-length',
  // Node's server has already answered "100 Continue"; fetch() throws on this header.
  'expect']);
// fetch() has already decoded the upstream body, so these would now be wrong.
const DROP_RESPONSE = new Set(['content-encoding', 'content-length', 'transfer-encoding', 'connection']);

// The API refuses state-changing calls (POST /jobs/{id}/refit) without this header. A
// cross-origin page cannot set a custom header without a CORS preflight, so the API itself is
// safe; the proxy must not undo that by adding the header to a request another site made.
export const CLIENT_HEADER = 'x-pareto-client';
export const CLIENT_HEADER_VALUE = 'ui';

// Whether the request came from this UI rather than from another site.
// - Sec-Fetch-Site present (every current browser sends it, and a page cannot forge it): it alone
//   decides. 'same-origin' (the UI's own fetches) and 'none' (a typed URL or bookmark) count as
//   the UI; anything else ('same-site', 'cross-site', ...) does not. Origin is not compared in
//   this case: behind a TLS-terminating or host-rewriting proxy request.url's origin can differ
//   from the one the browser used, and that must not lock the UI out of its own API.
// - Sec-Fetch-Site absent (older browsers, curl, the smoke script): a request whose Origin header
//   names another origin is cross-site; one with no Origin, or a matching one, is the UI.
export function isSameOrigin(request: Request): boolean {
  const site = request.headers.get('sec-fetch-site');
  if (site !== null) return site === 'same-origin' || site === 'none';
  const origin = request.headers.get('origin');
  if (origin && origin !== new URL(request.url).origin) return false;
  return true;
}

// A dispatcher used for one request only. Both methods are optional so tests can pass a stub.
export interface PrivateDispatcher {
  close?: () => Promise<void> | void; // graceful: after a complete body
  destroy?: () => Promise<void> | void; // immediate: after an error or a cancelled body
}

// The API closes every CSV export connection after the body but answers 'connection:
// keep-alive' (with 'close', fetch would accept a cut-short export as complete). A pooled socket
// could therefore be handed to the next request just before that close arrives, failing that
// request. So each export gets its own single-connection undici Agent -- a connection no other
// request uses -- and the request goes through undici's own fetch, so the Agent and the fetch
// that drives it always come from the same undici version (the built-in fetch of an older Node
// bundles a different undici).
export const newExportDispatcher = (): PrivateDispatcher => new Agent({ connections: 1 });

const isExportPath = (apiPath: string) => apiPath.endsWith('/export.csv');

// Passes `body` through unchanged and calls `done(true)` once it has been read to the end, or
// `done(false)` if it fails or the consumer cancels it (the upstream body is cancelled too).
function notifyWhenSettled(body: ReadableStream<Uint8Array>, done: (complete: boolean) => void) {
  const reader = body.getReader();
  return new ReadableStream<Uint8Array>({
    async pull(controller) {
      try {
        const { done: finished, value } = await reader.read();
        if (finished) {
          controller.close();
          done(true);
        } else {
          controller.enqueue(value);
        }
      } catch (e) {
        controller.error(e);
        done(false);
      }
    },
    async cancel(reason) {
      done(false);
      await reader.cancel(reason).catch(() => {});
    }
  });
}

export async function proxyRequest(
  request: Request,
  apiPath: string,
  search: string,
  base: string,
  fetchFn?: typeof fetch,
  makeExportDispatcher: () => PrivateDispatcher = newExportDispatcher
): Promise<Response> {
  const headers = new Headers();
  request.headers.forEach((value, key) => {
    if (!DROP_REQUEST.has(key.toLowerCase())) headers.set(key, value);
  });
  // Every same-origin request reaches the API marked as coming from this UI; a cross-site one
  // never does, whatever header it sent.
  if (isSameOrigin(request)) headers.set(CLIENT_HEADER, CLIENT_HEADER_VALUE);
  else headers.delete(CLIENT_HEADER);

  const hasBody = request.method !== 'GET' && request.method !== 'HEAD';
  const init: RequestInit & { duplex?: 'half'; dispatcher?: PrivateDispatcher } = {
    method: request.method,
    headers,
    body: hasBody ? request.body : undefined,
    duplex: 'half' // required by Node's fetch when streaming a request body
  };
  const dispatcher = isExportPath(apiPath) ? makeExportDispatcher() : undefined;
  if (dispatcher) init.dispatcher = dispatcher;
  // Releases the private dispatcher exactly once: closed after a complete body, destroyed after
  // a failure or a cancel, so no Agent outlives its request.
  let released = false;
  const release = (complete: boolean) => {
    if (!dispatcher || released) return;
    released = true;
    const end = complete ? dispatcher.close : (dispatcher.destroy ?? dispatcher.close);
    void Promise.resolve(end?.call(dispatcher)).catch(() => {});
  };
  // Injected fetchFn (tests) for everything; otherwise undici's fetch for an export (it drives
  // the undici Agent) and the built-in fetch for the rest.
  const doFetch: typeof fetch =
    fetchFn ?? (dispatcher ? (undiciFetch as unknown as typeof fetch) : fetch);

  let upstream: Response;
  try {
    upstream = await doFetch(base + apiPath + search, init);
  } catch {
    release(false);
    return new Response(JSON.stringify({ error: 'API unreachable' }), {
      status: 502,
      headers: { 'content-type': 'application/json' }
    });
  }

  const out = new Headers();
  upstream.headers.forEach((value, key) => {
    if (!DROP_RESPONSE.has(key.toLowerCase())) out.set(key, value);
  });
  if (dispatcher && !upstream.body) release(true);
  const body =
    dispatcher && upstream.body ? notifyWhenSettled(upstream.body, release) : upstream.body;
  return new Response(body, { status: upstream.status, headers: out });
}
