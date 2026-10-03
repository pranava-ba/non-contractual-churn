// Headers that describe the browser<->frontend hop, not the frontend<->API hop.
const DROP_REQUEST = new Set(['host', 'connection', 'keep-alive', 'transfer-encoding', 'upgrade', 'content-length']);
// fetch() has already decoded the upstream body, so these would now be wrong.
const DROP_RESPONSE = new Set(['content-encoding', 'content-length', 'transfer-encoding', 'connection']);

// The API refuses state-changing calls (POST /jobs/{id}/refit) without this header. A
// cross-origin page cannot set a custom header without a CORS preflight, so the API itself is
// safe; the proxy must not undo that by adding the header to a request another site made.
export const CLIENT_HEADER = 'x-pareto-client';
export const CLIENT_HEADER_VALUE = 'ui';

// True unless the browser says the request came from another site: a cross-origin request
// always carries an Origin header (for POST) and Sec-Fetch-Site; a same-origin GET may carry
// neither, and a non-browser client (the smoke script, curl) carries neither.
function isSameOrigin(request: Request): boolean {
  const site = request.headers.get('sec-fetch-site');
  if (site && site !== 'same-origin' && site !== 'none') return false;
  const origin = request.headers.get('origin');
  if (origin && origin !== new URL(request.url).origin) return false;
  return true;
}

export async function proxyRequest(
  request: Request,
  apiPath: string,
  search: string,
  base: string,
  fetchFn: typeof fetch = fetch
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
  const init: RequestInit & { duplex?: 'half' } = {
    method: request.method,
    headers,
    body: hasBody ? request.body : undefined,
    duplex: 'half' // required by Node's fetch when streaming a request body
  };

  let upstream: Response;
  try {
    upstream = await fetchFn(base + apiPath + search, init);
  } catch {
    return new Response(JSON.stringify({ error: 'API unreachable' }), {
      status: 502,
      headers: { 'content-type': 'application/json' }
    });
  }

  const out = new Headers();
  upstream.headers.forEach((value, key) => {
    if (!DROP_RESPONSE.has(key.toLowerCase())) out.set(key, value);
  });
  return new Response(upstream.body, { status: upstream.status, headers: out });
}
