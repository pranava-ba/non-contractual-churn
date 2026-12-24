import { writeFile } from 'node:fs/promises';
import { CLIENT_HEADER, CLIENT_HEADER_VALUE, isSameOrigin } from './proxy';

/**
 * "Quit app": the launcher passes a file path in PARETO_QUIT_FILE and stops everything once that
 * file appears. Without it (a development server) there is nothing to quit.
 */
export async function handleQuit(request: Request, quitFile: string | undefined): Promise<Response> {
  if (request.method === 'GET') return Response.json({ available: !!quitFile });
  if (!quitFile) return Response.json({ error: 'not found' }, { status: 404 });
  // Only this UI may stop the app: another site cannot send the header without a preflight.
  if (request.headers.get(CLIENT_HEADER) !== CLIENT_HEADER_VALUE || !isSameOrigin(request))
    return Response.json({ error: 'forbidden' }, { status: 403 });
  await writeFile(quitFile, 'quit\n');
  return new Response(null, { status: 202 });
}
