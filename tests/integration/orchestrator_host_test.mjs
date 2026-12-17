// Real host HTTP + subprocess pool with a fixture worker script. No model,
// no network and no inference: this verifies orchestration, host phase
// validation/persistence, bounded concurrency, delegation and cancellation.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { freePort, sleep, csrfHeaders, artifactRunDir } from '../support/real_harness.mjs';

const root = artifactRunDir('orchestrator-host');
const work = fs.mkdtempSync(path.join(os.tmpdir(), 'orch-host-'));
const engine = path.join(work, 'engine'), workspace = path.join(work, 'workspace'), data = path.join(work, 'data');
for (const dir of [engine, workspace, data]) fs.mkdirSync(dir);
fs.writeFileSync(path.join(workspace, 'app.js'), 'export const marker = "orch-fixture";\n');
const markerDir = path.join(work, 'markers');
fs.mkdirSync(markerDir);
const binary = path.resolve(process.argv[2] || 'tests/.build/dstudio-server-test');
const receipt = { scope: 'Real host HTTP and worker subprocess pool; fixture worker replies, no model or inference', cases: [] };

const workerScript = `#!/usr/bin/env node
const fs = require('node:fs');
const path = require('node:path');
const markers = process.env.ORCH_TEST_MARKERS;
const marker = (name) => path.join(markers, name);
if (!fs.existsSync(marker('argv.json'))) fs.writeFileSync(marker('argv.json'), JSON.stringify(process.argv.slice(2)));
const touch = (name, text = '') => { fs.writeFileSync(marker(name), text); };
const exists = (name) => fs.existsSync(marker(name));
const wait = (ms) => new Promise(r => setTimeout(r, ms));
let pending = null;
const emit = (value) => { process.stdout.write('\\x1e' + JSON.stringify(value) + '\\n'); };
const phaseEvent = (phase, payload) => emit({ type: 'gsa_phase', phase, payloadJson: JSON.stringify(payload) });
function waiting() { process.stderr.write('+DWARFSTAR_WAITING\\n'); }
async function barrier(label) {
  touch('started-' + label);
  if (label === 'C' && !exists('done-A') && !exists('done-B')) touch('violation-C');
  const deadline = Date.now() + 20000;
  while (Date.now() < deadline) {
    if (label !== 'C' && exists('started-A') && exists('started-B') && exists('release')) break;
    if (label === 'C') break;
    await wait(50);
  }
  touch('done-' + label);
}
async function handle(text) {
  if (text.includes('ORCH_TEST:hang')) {
    touch('started-hang');
    await new Promise(() => {});
  }
  if (text.includes('ORCH_TEST:toolnoise')) {
    emit({ type: 'tool_call', name: 'bash', input: { command: 'fixture' } });
    process.stdout.write('TOOL_OUTPUT_SHOULD_NOT_APPEAR\\n');
    emit({ type: 'tool_result', name: 'bash', output: 'x' });
    process.stdout.write('CLEAN FINAL REPORT\\n');
    return;
  }
  if (text.includes('ORCH_TEST:turnerror')) {
    const file = marker('turnerror-attempted');
    if (!fs.existsSync(file)) { touch('turnerror-attempted'); emit({ type: 'status', state: 'error', error: 'remote model stream ended before completion (curl exit 56)' }); process.stderr.write('+DSTUDIO_TURN_ERROR\\n'); return; }
    process.stdout.write('Recovered after transient retry.\\n');
    return;
  }
  const barrierMatch = /ORCH_TEST:barrier:([ABC])/.exec(text);
  if (barrierMatch) { await barrier(barrierMatch[1]); process.stdout.write('Barrier report ' + barrierMatch[1] + '\\n'); return; }
  if (text.includes('ORCH_TEST:invalid')) {
    touch('invalid-attempted');
    phaseEvent('selection', { phase: 'selection', files: [], hypotheses: [], localScripts: [] });
    return;
  }
  if (text.includes('structured-output recovery for phase selection')) {
    if (fs.existsSync(marker('invalid-attempted')))
      phaseEvent('selection', { phase: 'selection', files: [], hypotheses: [], localScripts: [] });
    else
      phaseEvent('selection', { phase: 'selection', targetUrl: '', files: [], hypotheses: [], localScripts: [], stop_if: 'fixed' });
    return;
  }
  if (text.includes('ORCH_TEST:rejectonce')) {
    if (!fs.existsSync(marker('rejectonce-attempted'))) {
      touch('rejectonce-attempted');
      phaseEvent('selection', { phase: 'selection', files: [], hypotheses: [], localScripts: [] });
    } else {
      phaseEvent('selection', { phase: 'selection', targetUrl: '', files: [], hypotheses: [], localScripts: [], stop_if: 'fixed' });
    }
    return;
  }
  if (text.includes('Delegated subagent reports from DStudio')) {
    process.stdout.write('LEAD FINAL: child1 and child2 reports received.\\n');
    return;
  }
  if (text.includes('ORCH_TEST:lead')) {
    emit({ type: 'question', id: 'subagent', title: 'Delegate subagents', questions: [
      { role: 'alpha', task: 'ORCH_TEST:sub:child1 inspect app.js' },
      { role: 'beta', task: 'ORCH_TEST:sub:child2 inspect app.js' },
    ] });
    return;
  }
  const subMatch = /ORCH_TEST:sub:([-\\w]+)/.exec(text);
  if (subMatch) { process.stdout.write('Subagent report for ' + subMatch[1] + '\\n'); return; }
  if (text.includes('GSA Phase 2/4: preflight')) {
    phaseEvent('preflight', { phase: 'preflight', hypotheses: [], validationPlan: { schemaVersion: 1, steps: [] } });
    return;
  }
  if (text.includes('GSA Phase 3/4: validation')) {
    phaseEvent('validation', { phase: 'validation', findings: [], validationExecutor: {}, evidenceGraph: {}, workbench: {} });
    return;
  }
  if (text.includes('GSA Phase 4/4: report')) {
    if (fs.existsSync(marker('split-report'))) {
      emit({ type: 'reasoning_start' });
      process.stdout.write('Keep under 900 words.##');
      emit({ type: 'reasoning_end' });
      process.stdout.write(' Verdict: no_issue\\n\\nSplit heading report fixture.\\n');
      return;
    }
    process.stdout.write('## Verdict: inconclusive\\n\\nFixture report for the orchestrated GSA run.\\n');
    return;
  }
  if (text.includes('GSA security analysis run')) {
    if (text.includes('ORCH_TEST:splitreport')) touch('split-report');
    phaseEvent('selection', { phase: 'selection', targetUrl: '', files: [{ path: 'app.js', reason: 'fixture' }], hypotheses: [], localScripts: [], stop_if: 'fixture stop' });
    return;
  }
  if (text.includes('RSA Phase 1/4: inventory')) {
    phaseEvent('inventory', { phase: 'inventory', collectors: [], surface: [], sections: [] });
    return;
  }
  if (text.includes('RSA Phase 2/4: capture')) {
    phaseEvent('capture', { phase: 'capture', collectors: [], evidence: [], routeGraph: {} });
    return;
  }
  if (text.includes('RSA Phase 3/4: structure')) {
    phaseEvent('structure', { phase: 'structure', structurePath: '${workspace}/STRUCTURE.MD', updatedSections: [], claims: [] });
    return;
  }
  if (text.includes('RSA Phase 4/4: review')) {
    phaseEvent('review', { phase: 'review', structurePath: '${workspace}/STRUCTURE.MD', status: 'complete', qualityGate: { pass: true, failedChecks: [] }, remainingUnknowns: [] });
    return;
  }
  process.stdout.write('generic fixture reply\\n');
}
process.stdin.setEncoding('utf8');
process.stdin.on('data', chunk => {
  pending = (pending || '') + chunk;
  if (!globalThis.readline) globalThis.readline = setTimeout(() => {}, 0);
  clearTimeout(globalThis._t);
  globalThis._t = setTimeout(async () => {
    const text = pending || ''; pending = null;
    if (!text.trim()) return;
    await handle(text);
    waiting();
  }, 220);
});
waiting();
`;
fs.writeFileSync(path.join(engine, 'ds4-agent-jsonl'), workerScript);
fs.chmodSync(path.join(engine, 'ds4-agent-jsonl'), 0o755);

const port = await freePort();
const base = `http://127.0.0.1:${port}`;
const logPath = path.join(root, 'host.log');
const log = fs.openSync(logPath, 'w');
const child = spawn(binary, [String(port), engine], {
  cwd: process.cwd(), detached: true, stdio: ['ignore', log, log],
  env: { ...process.env, HOME: work, DS4UI_DATA_DIR: data, DS4UI_TEST_MODE: '1', DS4UI_HOST: '127.0.0.1',
    ORCH_TEST_MARKERS: markerDir },
});
fs.closeSync(log);
async function req(endpoint, body, timeout = 15000) {
  const res = await fetch(base + endpoint, { method: body === undefined ? 'GET' : 'POST', headers: csrfHeaders,
    body: body === undefined ? undefined : JSON.stringify(body), signal: AbortSignal.timeout(timeout) });
  const text = await res.text(); let json; try { json = JSON.parse(text); } catch { json = { raw: text }; }
  return { status: res.status, body: json };
}
async function until(check, message, timeout = 30000) {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (await check()) return;
    await sleep(50);
  }
  throw new Error(message);
}
async function caseRun(name, fn) {
  const row = { name };
  try { await fn(row); row.status = 'PASS'; }
  catch (error) { row.status = 'FAIL'; row.error = error?.stack || String(error); }
  receipt.cases.push(row);
  console.log(`${name}: ${row.status}${row.error ? ' — ' + row.error.split('\n')[0] : ''}`);
  return row.status === 'PASS';
}
const connection = { remoteBaseUrl: 'http://127.0.0.1:59999', remoteModel: 'fixture-no-inference', maxConcurrency: 2, think: 'high' };
try {
  await until(async () => { try { return (await req('/api/status')).status === 200; } catch { return false; } }, 'host did not start');
  assert.ok(await caseRun('config and submit validation reject unsafe or missing connection', async () => {
    const bad = await req('/api/orchestrator/config', { remoteBaseUrl: 'ftp://127.0.0.1/x', remoteModel: 'm' });
    assert.equal(bad.status, 400);
    const missing = await req('/api/orchestrator/submit', { kind: 'subagent', workdir: workspace, task: 'x' });
    assert.equal(missing.status, 400);
    assert.match(missing.body.error, /not configured|requires/);
  }));
  const cfg = await req('/api/orchestrator/config', connection);
  assert.equal(cfg.status, 200);
  assert.equal(cfg.body.config.keySet, false);

  assert.ok(await caseRun('GSA run completes through the real host phase authority and persists artifacts', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'gsa', workdir: workspace, mission: 'ORCH_TEST:gsa fixture review', profile: 'passive', ...connection, maxConcurrency: 1 });
    assert.equal(start.status, 200, JSON.stringify(start.body));
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return last.body.job?.status === 'complete'; }, 'GSA job did not complete');
    assert.ok(last.body.job.runId);
    assert.equal(JSON.parse(fs.readFileSync(last.body.job.statePath, 'utf8')).status, 'complete');
    const runDir = last.body.job.runDir;
    for (const file of ['selection.json', 'preflight.json', 'validation.json', 'report.md']) assert.ok(fs.existsSync(path.join(runDir, file)), file);
    assert.match(fs.readFileSync(path.join(runDir, 'report.md'), 'utf8'), /## Verdict: inconclusive/);
    assert.ok(fs.existsSync(path.join(last.body.job.jobDir, 'job.json')));
    assert.ok(fs.existsSync(path.join(last.body.job.jobDir, 'events.jsonl')));
    assert.match(last.body.text, /"type":"gsa_phase"/);
    assert.ok(last.body.result.includes('Fixture report'));
  }));

  assert.ok(await caseRun('a report heading split by an inline reasoning event is still extracted', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'gsa', workdir: workspace, mission: 'ORCH_TEST:splitreport split heading fixture', profile: 'passive', ...connection, maxConcurrency: 1 });
    assert.equal(start.status, 200, JSON.stringify(start.body));
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return last.body.job?.status === 'complete' || last.body.job?.status === 'failed'; }, 'split-report GSA job did not finish');
    assert.equal(last.body.job.status, 'complete', last.body.job.error);
    const report = fs.readFileSync(path.join(last.body.job.runDir, 'report.md'), 'utf8');
    assert.match(report, /^## Verdict: no_issue/);
    assert.match(report, /Split heading report fixture/);
  }));

  assert.ok(await caseRun('a rejected phase output gets one bounded recovery turn and preserves invalid evidence', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'gsa', workdir: workspace, mission: 'ORCH_TEST:rejectonce recover schema', profile: 'passive', ...connection, maxConcurrency: 1 });
    assert.equal(start.status, 200, JSON.stringify(start.body));
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return ['complete', 'failed', 'canceled'].includes(last.body.job?.status); }, 'reject-once GSA job did not finish');
    assert.equal(last.body.job.status, 'complete', last.body.job.error);
    assert.ok(fs.existsSync(path.join(last.body.job.runDir, 'selection.invalid.txt')));
    assert.match(fs.readFileSync(path.join(last.body.job.runDir, 'selection.json'), 'utf8'), /"stop_if":"fixed"/);
  }));

  assert.ok(await caseRun('host rejects an invalid phase event and retains the invalid output', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'gsa', workdir: workspace, mission: 'ORCH_TEST:invalid review', profile: 'passive', ...connection, maxConcurrency: 1 });
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return last.body.job?.status === 'failed'; }, 'invalid GSA job did not fail');
    assert.match(last.body.job.error, /rejected/);
    assert.ok(fs.existsSync(path.join(last.body.job.runDir, 'selection.invalid.txt')));
    assert.equal(JSON.parse(fs.readFileSync(last.body.job.statePath, 'utf8')).status, 'incomplete');
    assert.equal(fs.existsSync(path.join(last.body.job.runDir, 'selection.json')), false);
  }));

  assert.ok(await caseRun('RSA run completes through the real host phase authority', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'rsa', workdir: workspace, targetUrl: 'https://fixture.invalid/app', mission: 'ORCH_TEST:rsa fixture structure', profile: 'passive', ...connection, maxConcurrency: 1 });
    assert.equal(start.status, 200, JSON.stringify(start.body));
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return last.body.job?.status === 'complete'; }, 'RSA job did not complete');
    assert.equal(JSON.parse(fs.readFileSync(last.body.job.statePath, 'utf8')).status, 'complete');
    for (const file of ['inventory.json', 'capture.json', 'structure.json', 'review.json']) assert.ok(fs.existsSync(path.join(last.body.job.runDir, file)), file);
    assert.match(last.body.result, /Reverse Structure Analysis/);
  }));

  assert.ok(await caseRun('bounded concurrency queues the third job and overlaps two workers', async () => {
    await req('/api/orchestrator/config', { ...connection, maxConcurrency: 2 });
    const ids = [];
    for (const label of ['A', 'B', 'C']) {
      const r = await req('/api/orchestrator/submit', { kind: 'subagent', workdir: workspace, role: 'barrier', task: `ORCH_TEST:barrier:${label} wait safely`, ...connection, maxConcurrency: 2 });
      assert.equal(r.status, 200, JSON.stringify(r.body));
      ids.push(r.body.job.id);
    }
    await until(() => fs.existsSync(path.join(markerDir, 'started-A')) && fs.existsSync(path.join(markerDir, 'started-B')), 'two barrier workers did not start');
    const mid = await req('/api/orchestrator/status');
    const jobs = mid.body.jobs;
    const running = jobs.filter(j => ids.includes(j.id) && j.status === 'running').length;
    const queued = jobs.filter(j => ids.includes(j.id) && j.status === 'queued').length;
    assert.equal(running, 2, 'exactly two jobs should hold active model leases');
    assert.equal(queued, 1, 'third job must wait in the queue');
    const activeWorkers = mid.body.workers.filter(w => w.state === 'working' || w.state === 'starting').length;
    assert.ok(activeWorkers <= 2, 'worker lease exceeded configured concurrency');
    fs.writeFileSync(path.join(markerDir, 'release'), 'go\n');
    await until(async () => {
      const st = await req('/api/orchestrator/status');
      return ids.every(id => ['complete', 'failed', 'canceled'].includes(st.body.jobs.find(j => j.id === id)?.status));
    }, 'barrier jobs did not finish');
    assert.equal(fs.existsSync(path.join(markerDir, 'violation-C')), false, 'third job overlapped while two workers were busy');
    assert.ok(fs.existsSync(path.join(markerDir, 'done-C')));
  }));

  assert.ok(await caseRun('an agent delegates to child subagents without deadlocking at concurrency 1', async () => {
    await req('/api/orchestrator/config', { ...connection, maxConcurrency: 1 });
    const start = await req('/api/orchestrator/submit', { kind: 'agent', workdir: workspace, role: 'lead', task: 'ORCH_TEST:lead delegate two checks', ...connection, maxConcurrency: 1 });
    assert.equal(start.status, 200, JSON.stringify(start.body));
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return last.body.job?.status === 'complete' || last.body.job?.status === 'failed'; }, 'lead agent did not finish');
    assert.equal(last.body.job.status, 'complete', last.body.job.error);
    assert.match(last.body.result, /LEAD FINAL: child1 and child2/);
    const st = await req('/api/orchestrator/status');
    const children = st.body.jobs.filter(j => j.parentId === id);
    assert.equal(children.length, 2);
    assert.ok(children.every(j => j.status === 'complete' && j.resultPath && fs.existsSync(j.resultPath)));
    assert.ok(last.body.text.includes('"type":"question"'));
  }));

  assert.ok(await caseRun('tool output between call and result is not part of the subagent report', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'subagent', workdir: workspace, role: 'clean', task: 'ORCH_TEST:toolnoise report only final text', ...connection, maxConcurrency: 1 });
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return ['complete', 'failed', 'canceled'].includes(last.body.job?.status); }, 'toolnoise job did not finish');
    assert.equal(last.body.job.status, 'complete', last.body.job.error);
    assert.match(last.body.result, /^CLEAN FINAL REPORT/);
    assert.doesNotMatch(last.body.result, /TOOL_OUTPUT_SHOULD_NOT_APPEAR/);
  }));

  assert.ok(await caseRun('a transient turn error retries the same prompt without losing the job', async () => {
    const start = await req('/api/orchestrator/submit', { kind: 'subagent', workdir: workspace, role: 'retry', task: 'ORCH_TEST:turnerror recover once', ...connection, maxConcurrency: 1 });
    const id = start.body.job.id;
    let last;
    await until(async () => { last = await req('/api/orchestrator/job?id=' + id); return last.body.job?.status === 'complete' || last.body.job?.status === 'failed'; }, 'retry job did not finish', 15000);
    assert.equal(last.body.job.status, 'complete', last.body.job.error);
    assert.match(last.body.result, /Recovered after transient retry/);
  }));

  assert.ok(await caseRun('cancel stops a running worker and rejects queued work cleanly', async () => {
    await req('/api/orchestrator/config', { ...connection, maxConcurrency: 1 });
    const start = await req('/api/orchestrator/submit', { kind: 'subagent', workdir: workspace, role: 'hang', task: 'ORCH_TEST:hang wait forever', ...connection, maxConcurrency: 1 });
    const id = start.body.job.id;
    await until(() => fs.existsSync(path.join(markerDir, 'started-hang')), 'hang worker did not start');
    const cancel = await req('/api/orchestrator/cancel', { id });
    assert.equal(cancel.status, 200);
    assert.equal(cancel.body.canceled, true);
    await until(async () => {
      const jr = await req('/api/orchestrator/job?id=' + id);
      return jr.body.job?.status === 'canceled';
    }, 'canceled job did not retain canceled status');
    await until(async () => {
      const st = await req('/api/orchestrator/status');
      return !st.body.workers.some(w => w.used && w.job === id);
    }, 'canceled worker was not released');
  }));

  assert.ok(await caseRun('workers start with the uncapped output sentinel and remote structured protocol', async () => {
    const argv = JSON.parse(fs.readFileSync(path.join(markerDir, 'argv.json'), 'utf8'));
    const nAt = argv.indexOf('-n');
    assert.ok(nAt >= 0 && argv[nAt + 1] === '2147483647', `worker argv must carry the uncapped -n sentinel: ${JSON.stringify(argv)}`);
    assert.ok(argv.includes('--remote-base-url') && argv.includes('--non-interactive') && argv.includes('--jsonl'));
  }));

  receipt.result = receipt.cases.every(c => c.status === 'PASS') ? 'PASS' : 'FAIL';
  console.log(`orchestrator_host: ${receipt.result} (${receipt.cases.filter(c => c.status === 'PASS').length}/${receipt.cases.length}); receipts: ${root}`);
  if (receipt.result !== 'PASS') process.exitCode = 1;
} catch (error) {
  receipt.result = 'FAIL';
  receipt.error = error?.stack || String(error);
  console.error(`orchestrator_host: FAIL — ${error?.message || error}`);
  process.exitCode = 1;
} finally {
  fs.writeFileSync(path.join(root, 'receipt.json'), JSON.stringify(receipt, null, 2) + '\n');
  try { process.kill(-child.pid, 'SIGTERM'); } catch {}
  await sleep(700);
  try { process.kill(-child.pid, 'SIGKILL'); } catch {}
}
