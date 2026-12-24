import { env } from '$env/dynamic/private';
import { handleQuit } from '$lib/server/quit';
import type { RequestHandler } from './$types';

export const GET: RequestHandler = ({ request }) => handleQuit(request, env.PARETO_QUIT_FILE);
export const POST: RequestHandler = ({ request }) => handleQuit(request, env.PARETO_QUIT_FILE);
