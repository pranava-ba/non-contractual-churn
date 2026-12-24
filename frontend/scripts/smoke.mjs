// End-to-end check through the frontend proxy against a LIVE stack (not a unit test: it needs
// Postgres, Redis, api_server, worker and the frontend running). Usage: node scripts/smoke.mjs [baseUrl] [csv] [apiBaseUrl]
import { readFile } from 'node:fs/promises';
import { fileURLToPath } from 'node:url';

const base = process.argv[2] ?? 'http://localhost:5173';
const csvPath = process.argv[3] ?? fileURLToPath(new URL('../../models/ingest_sample.csv', import.meta.url));

// Throw (rather than process.exit) so open fetch connections close cleanly -- a hard exit with
// live undici sockets trips a libuv assertion on Windows.
const fail = (msg) => {
  throw new Error(msg);
};
const ok = (msg) => console.log(`ok   ${msg}`);

async function get(path) {
  const res = await fetch(base + path);
  if (!res.ok) fail(`${path} -> HTTP ${res.status}`);
  return res;
}

async function waitDone(job_id, seconds = 60) {
  let job = { status: 'queued' };
  for (let i = 0; i < seconds && job.status !== 'done' && job.status !== 'failed'; i++) {
    await new Promise((r) => setTimeout(r, 1000));
    job = await (await get(`/api/jobs/${job_id}`)).json();
  }
  if (job.status !== 'done') fail(`job ended as '${job.status}' (is the worker running?)`);
  return job;
}

async function upload(csv, mode, intervalMode, extra = {}) {
  const params = new URLSearchParams();
  if (mode) params.set('fit_mode', mode);
  if (intervalMode) params.set('interval_mode', intervalMode);
  for (const [k, v] of Object.entries(extra)) params.set(k, v);
  const q = [...params].length ? `?${params}` : '';
  const up = await fetch(`${base}/api/uploads${q}`, { method: 'POST', headers: { 'content-type': 'text/csv' }, body: csv });
  if (!up.ok) fail(`upload -> HTTP ${up.status} ${await up.text()}`);
  return (await up.json()).job_id;
}

async function main() {
  const csv = await readFile(csvPath);
  const job_id = await upload(csv, 'fast', undefined, { name: 'smoke' });
  ok(`uploaded (fit_mode=fast), job ${job_id}`);
  const fast = await waitDone(job_id);
  if (fast.fit_method !== 'amortized') fail(`fast job used '${fast.fit_method}', expected amortized`);
  ok('job done, fitted with the amortized estimator');

  // High-precision refit of the same upload (MCMC subprocess); allow a few minutes.
  const t0 = Date.now();
  const refit = await fetch(`${base}/api/jobs/${job_id}/refit`, { method: 'POST', headers: { 'x-pareto-client': 'ui' } });
  if (!refit.ok) fail(`refit -> HTTP ${refit.status} ${await refit.text()}`);
  const refit_id = (await refit.json()).job_id;
  const mc = await waitDone(refit_id, 600);
  if (mc.source_job_id !== job_id) fail(`refit source_job_id is ${mc.source_job_id}`);
  if (mc.fit_method !== 'mcmc') fail(`refit used '${mc.fit_method}' (${mc.fit_note ?? 'no note'}), expected mcmc`);
  ok(`refit done with MCMC in ${((Date.now() - t0) / 1000).toFixed(1)} s`);
  const mcSummary = await (await get(`/api/jobs/${refit_id}/summary`)).json();
  for (const k of ['r', 'alpha', 's', 'beta']) {
    const q = mcSummary.params?.[k];
    if (!q || !(q.mean > 0) || !(q.lo <= q.hi)) fail(`MCMC summary has no valid posterior for ${k}`);
  }
  const fastSummary = await (await get(`/api/jobs/${job_id}/summary`)).json();
  if (fastSummary.params !== null) fail('amortized summary should have params: null');
  ok('MCMC summary serves the posterior of r, alpha, s, beta; the amortized one serves null');

  // fit_mode=auto picks MCMC for a cohort inside the small-cohort window, else the fast path.
  const tAuto = Date.now();
  const auto_id = await upload(csv);
  const auto = await waitDone(auto_id, 600);
  ok(`auto upload used '${auto.fit_method}' in ${((Date.now() - tAuto) / 1000).toFixed(1)} s; interval_method '${auto.interval_method}'${auto.interval_note ? ` (${auto.interval_note})` : ''}`);

  // interval_mode=parametric: model-based CLV range, reported on the job and in the summary.
  const par_id = await upload(csv, 'fast', 'parametric');
  const par = await waitDone(par_id, 120);
  if (par.interval_method !== 'parametric') fail(`parametric job reports interval_method '${par.interval_method}'`);
  const parSummary = await (await get(`/api/jobs/${par_id}/summary`)).json();
  if (parSummary.has_clv_interval !== true) fail('parametric summary has_clv_interval is not true');
  ok('interval_mode=parametric: method reported, summary has a CLV interval');

  const summary = await (await get(`/api/jobs/${job_id}/summary`)).json();
  if (!(summary.n_customers > 0)) fail('summary has no customers');
  if (summary.histograms.p_alive.counts.length !== 10) fail('p_alive histogram should have 10 bins');
  if (!('pit' in summary)) fail('summary has no pit field');
  if (summary.pit !== null) fail('3-customer sample should have pit: null');
  ok(`summary: ${summary.n_customers} customers, mean P(alive) ${summary.mean_p_alive.toFixed(3)}`);

  const list = await (await get('/api/jobs')).json();
  if (list.jobs.find((j) => j.id === job_id)?.name !== 'smoke') fail('GET /jobs does not list the upload by name');
  ok(`list: ${list.total} forecasts, this one named 'smoke'`);
  if (!summary.slipping) fail('summary has no slipping field');
  const slip = await (await get(`/api/jobs/${job_id}/results?segment=slipping`)).json();
  if (slip.total !== summary.slipping.count) fail(`slipping: card says ${summary.slipping.count}, list has ${slip.total}`);
  ok(`slipping away: ${slip.total}, card and list agree`);

  const results = await (await get(`/api/jobs/${job_id}/results?page=1&page_size=5&sort=p_alive&order=desc`)).json();
  if (results.customers.length === 0) fail('results page is empty');
  ok(`results: ${results.total} rows, top P(alive) ${results.customers[0].p_alive.toFixed(3)}`);

  const exp = await (await get(`/api/jobs/${job_id}/export.csv`)).text();
  if (!exp.startsWith('customer_id,expected_purchases,p_alive')) fail('export header is wrong');
  ok(`export: ${exp.trim().split('\n').length - 1} data rows`);

  const badMode = await fetch(`${base}/api/uploads?fit_mode=bogus`, { method: 'POST', headers: { 'content-type': 'text/csv' }, body: csv });
  if (badMode.status !== 400) fail(`bogus fit_mode should be 400, got ${badMode.status}`);
  ok('unknown fit_mode rejected with 400');

  const badInterval = await fetch(`${base}/api/uploads?interval_mode=bogus`, { method: 'POST', headers: { 'content-type': 'text/csv' }, body: csv });
  if (badInterval.status !== 400) fail(`bogus interval_mode should be 400, got ${badInterval.status}`);
  ok('unknown interval_mode rejected with 400');

  const bad = await fetch(`${base}/api/uploads`, { method: 'POST', headers: { 'content-type': 'text/csv' }, body: 'a,b\n1,2\n' });
  if (bad.status !== 400) fail(`bad upload should be 400, got ${bad.status}`);
  ok('bad CSV rejected with 400');

  // CSRF-style guards (audit I7): an upload not declared as text/csv is refused, and a refit
  // the browser marks as cross-site never gets the X-Pareto-Client header from the proxy.
  const plain = await fetch(`${base}/api/uploads`, { method: 'POST', headers: { 'content-type': 'text/plain' }, body: csv });
  // 415 from the API (dev server); the production web server's own cross-site form check answers 403 first.
  if (plain.status !== 415 && plain.status !== 403) fail(`text/plain upload should be 415 or 403, got ${plain.status}`);
  ok(`text/plain upload rejected with ${plain.status}`);
  const crossSite = await fetch(`${base}/api/jobs/${job_id}/refit`, {
    method: 'POST',
    headers: { origin: 'http://evil.example', 'x-pareto-client': 'ui' }
  });
  if (crossSite.status !== 403) fail(`cross-site refit should be 403, got ${crossSite.status}`);
  ok('cross-site refit rejected with 403');
  // Retention: delete-after-forecast removes the upload but keeps the results; the job page's
  // DELETE goes through the proxy; the API itself refuses it without the UI header.
  const del_id = await upload(csv, 'fast', 'none', { retention: 'delete' });
  const delJob = await waitDone(del_id, 120);
  if (delJob.retention_mode !== 'delete') fail(`retention_mode is '${delJob.retention_mode}', expected delete`);
  if (!delJob.files_deleted_at) fail('retention=delete job has no files_deleted_at');
  if (delJob.can_refit !== false) fail('retention=delete job should not be refittable');
  const kept = await (await get(`/api/jobs/${del_id}/results?page=1&page_size=5`)).json();
  if (kept.total === 0) fail('results vanished after the upload was deleted');
  const refitGone = await fetch(`${base}/api/jobs/${del_id}/refit`, { method: 'POST', headers: { 'x-pareto-client': 'ui' } });
  if (refitGone.status !== 409) fail(`refit after file deletion should be 409, got ${refitGone.status}`);
  ok('retention=delete: upload gone, results kept, refit refused with 409');

  const keepRes = await fetch(`${base}/api/uploads?retention=keep&retention_days=0`, { method: 'POST', headers: { 'content-type': 'text/csv' }, body: csv });
  if (keepRes.status !== 400) fail(`retention_days=0 should be 400, got ${keepRes.status}`);
  ok('retention_days=0 rejected with 400');

  const direct = process.argv[4] ?? 'http://127.0.0.1:8080';
  const noHeader = await fetch(`${direct}/jobs/${del_id}`, { method: 'DELETE' });
  if (noHeader.status !== 403) fail(`DELETE without the UI header should be 403, got ${noHeader.status}`);
  ok('DELETE without the X-Pareto-Client header rejected with 403');
  const del = await fetch(`${base}/api/jobs/${del_id}`, { method: 'DELETE' });
  if (del.status !== 200) fail(`DELETE through the proxy should be 200, got ${del.status}`);
  const gone = await fetch(`${base}/api/jobs/${del_id}`);
  if (gone.status !== 404) fail(`deleted job should be 404, got ${gone.status}`);
  ok('DELETE through the proxy: 200, then the job is 404');
  console.log('SMOKE PASSED');
}

main().catch((e) => {
  console.error(`FAIL ${e.message}`);
  process.exitCode = 1;
});
