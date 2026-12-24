import type { Handle } from '@sveltejs/kit';
import { env } from '$env/dynamic/private';
import { proxyRequest } from '$lib/server/proxy';

// The Drogon API has no CORS support, so the browser only ever talks to this server's own
// origin under /api/*, and this hook forwards those requests to the real API.
export const handle: Handle = async ({ event, resolve }) => {
  if (event.url.pathname.startsWith('/api/')) {
    // 127.0.0.1, not localhost: the API listens on IPv4 loopback only, and Node may resolve
    // localhost to ::1 first.
    const base = env.API_BASE_URL ?? 'http://127.0.0.1:8080';
    return proxyRequest(event.request, event.url.pathname.slice('/api'.length), event.url.search, base);
  }
  return resolve(event);
};
