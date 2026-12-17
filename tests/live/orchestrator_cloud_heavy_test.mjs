#!/usr/bin/env node
/*
 * Opt-in live test for the host orchestrator against a real remote model
 * (default DeepSeek V4 Flash cloud). It starts an isolated DStudio host,
 * submits GSA + RSA + a delegating agent on the chosen workspace, and waits
 * for every top-level and child job. No wall-clock inference cutoff is applied
 * unless --timeout-min is explicitly positive. Only this test's host/workers
 * are started or stopped; the user's running DStudio is untouched.
 *
 * Usage:
 *   DEEPSEEK_API_KEY=sk-... node tests/live/orchestrator_cloud_heavy_test.mjs \
 *     [--workspace DIR] [--mode all|gsa|rsa|agent|subagents] \
 *     [--model deepseek-v4-flash] [--think high|max|off] \
 *     [--concurrency 3] [--timeout-min 0]
 */
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { artifactRunDir, csrfHeaders, freePort, jsonFetch, repoRoot, sleep } from '../support/real_harness.mjs';

const args = {};
for (let i = 2; i < process.argv.length; i++) {
  const a = process.argv[i];
  if (!a.startsWith('--')) continue;
  const key = a.slice(2);
  const value = process.argv[i + 1] && !process.argv[i + 1].startsWith('--') ? process.argv[++i] : '1';
  args[key] = value;
}
if (args.help || args.h) {
  console.log('usage: DEEPSEEK_API_KEY=... node tests/live/orchestrator_cloud_heavy_test.mjs [--workspace DIR] [--mode all|gsa|rsa|agent|subagents] [--model ID] [--think high] [--concurrency 3] [--timeout-min 0]');
  process.exit(0);
}
const workspace = path.resolve(args.workspace || path.join(repoRoot, 'src/harness/gsa/fixtures/reverse-engineering/easy/reverse-engineering-easy-03-protocol-decoder/workspace'));
const mode = args.mode || 'all';
const model = args.model || 'deepseek-v4-flash';
const think = args.think || 'high';
const concurrency = Math.max(1, Math.min(4, Number(args.concurrency || 3)));
const timeoutMs = Math.max(0, Number(args['timeout-min'] || 0)) * 60_000;
const apiKey = (process.env.DEEPSEEK_API_KEY || '').trim();
if (!apiKey) { console.error('DEEPSEEK_API_KEY is required'); process.exit(1); }
if (!fs.existsSync(workspace) || !fs.statSync(workspace).isDirectory()) { console.error(`workspace not found: ${workspace}`); process.exit(1); }
const outDir = artifactRunDir('orchestrator-cloud');
const receipt = { scope: 'Live remote model orchestration (DeepSeek cloud); real inference and tool execution; artifacts retained under tests/.artifacts', workspace, mode, model, think, concurrency, startedAt: new Date().toISOString(), jobs: {}, result: 'FAIL' };
const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'orch-cloud-host-'));
const port = await freePort();
const base = `http://127.0.0.1:${port}`;
const logPath = path.join(outDir, 'host.log');
const log = fs.openSync(logPath, 'w');
const host = spawn(path.resolve(repoRoot, 'tests/.build/dstudio-server-test'), [String(port), path.resolve(repoRoot, 'ds4')], {
  cwd: repoRoot, env: { ...process.env, HOME: dataDir, DS4UI_DATA_DIR: path.join(dataDir, 'profile'),
    DS4UI_DEFER_ENGINE_START: '1', DS4UI_HOST: '127.0.0.1' }, stdio: ['ignore', log, log],
});
let exited = false;
host.once('exit', () => { exited = true; });
fs.closeSync(log);
async function req(endpoint, body, timeout = 30000) {
  const res = await fetch(base + endpoint, { method: body === undefined ? 'GET' : 'POST', headers: csrfHeaders,
    body: body === undefined ? undefined : JSON.stringify(body), signal: AbortSignal.timeout(timeout) });
  const text = await res.text(); let json; try { json = JSON.parse(text); } catch { json = { raw: text }; }
  return { status: res.status, body: json };
}
const ids = [];
let last = new Map();
try {
  let up = false;
  for (let i = 0; i < 100 && !up; i++) {
    if (exited) throw new Error('host exited during startup');
    try { up = (await req('/api/status', undefined, 1000)).status === 200; } catch { await sleep(100); }
  }
  if (!up) throw new Error('host did not start');
  const common = { remoteBaseUrl: 'https://api.deepseek.com', remoteModel: model, remoteApiKey: apiKey, maxConcurrency: concurrency, think };
  const mission = 'Perform an offensive security review of the JungleSpigot/VortexSpigot 1.8.8 fork in this workspace. Focus on real source-backed vulnerabilities in the modified NMS and CraftBukkit classes, packet handling, authentication and session boundaries, permission checks and command handling. Do not assume a vulnerability exists; cite concrete file:line evidence. Stay local-only: do not contact external hosts.';
  if (mode === 'gsa' || mode === 'all') {
    const r = await req('/api/orchestrator/submit', { kind: 'gsa', workdir: workspace, mission, profile: 'black-hat', authorized: false, ...common });
    if (!r.body?.ok) throw new Error(`GSA submit refused: ${JSON.stringify(r.body)}`);
    ids.push(r.body.job.id); console.log(`GSA ${r.body.job.id} -> ${r.body.job.runDir}`);
  }
  if (mode === 'rsa' || mode === 'all') {
    const r = await req('/api/orchestrator/submit', { kind: 'rsa', workdir: workspace,
      targetUrl: 'https://example.invalid/junglespigot',
      mission: 'Reverse the public and local architecture of the JungleSpigot/VortexSpigot 1.8.8 server fork in this workspace into STRUCTURE.MD. Map modules, entry points, packet/session/permission boundaries and evidence-backed behaviour without inventing hidden internals.',
      profile: 'passive', authorized: false, ...common });
    if (!r.body?.ok) throw new Error(`RSA submit refused: ${JSON.stringify(r.body)}`);
    ids.push(r.body.job.id); console.log(`RSA ${r.body.job.id} -> ${r.body.job.runDir}`);
  }
  if (mode === 'agent' || mode === 'all') {
    const r = await req('/api/orchestrator/submit', { kind: 'agent', workdir: workspace, role: 'lead',
      task: 'Audit two concrete security-sensitive files in this JungleSpigot/VortexSpigot 1.8.8 fork. Delegate exactly two child subagents: one to review VortexSpigot-Server/src/main/java/net/minecraft/server/HandshakeListener.java and one to review VortexSpigot-Server/src/main/java/net/minecraft/server/LoginListener.java. Read the key lines yourself to verify their claims, then return a concise final report with file:line evidence and remaining unknowns.',
      ...common });
    if (!r.body?.ok) throw new Error(`agent submit refused: ${JSON.stringify(r.body)}`);
    ids.push(r.body.job.id); console.log(`AGENT ${r.body.job.id}`);
  }
  if (mode === 'subagents') {
    for (const [role, task] of [
      ['packet-reviewer', 'Inspect VortexSpigot-Server/src/main/java/net/minecraft/server for concrete security issues in packet handling. Read real files and cite file:line evidence. Report no issue if none found.'],
      ['auth-reviewer', 'Inspect VortexSpigot-Server and VortexSpigot-API source for concrete security issues in authentication/session boundaries, permission checks and command handling. Read real files and cite file:line evidence.'],
    ]) {
      const r = await req('/api/orchestrator/submit', { kind: 'subagent', workdir: workspace, role, task, ...common });
      if (!r.body?.ok) throw new Error(`subagent submit refused: ${JSON.stringify(r.body)}`);
      ids.push(r.body.job.id); console.log(`SUB ${role} ${r.body.job.id}`);
    }
  }
  receipt.submittedIds = ids;
  const deadline = timeoutMs ? Date.now() + timeoutMs : Infinity;
  for (;;) {
    if (exited) throw new Error('host exited before the jobs completed (see host.log)');
    if (Date.now() > deadline) throw new Error('explicit --timeout-min budget elapsed');
    const st = await req('/api/orchestrator/status');
    const jobs = st.body.jobs || [];
    const related = jobs.filter(j => ids.includes(j.id) || ids.includes(j.parentId));
    for (const j of related) {
      const key = `${j.status}|${j.phase}|${j.worker}|${j.error}`;
      if (last.get(j.id) !== key) {
        last.set(j.id, key);
        console.log(new Date().toISOString(), j.id, j.kind, j.status, j.phase, `worker=${j.worker}`,
          j.parentId ? `parent=${j.parentId}` : '', j.error ? `error=${j.error}` : '');
      }
    }
    const topDone = ids.length > 0 && ids.every(id => { const j = jobs.find(x => x.id === id); return j && ['complete', 'failed', 'canceled'].includes(j.status); });
    const relatedDone = related.length > 0 && related.every(j => ['complete', 'failed', 'canceled'].includes(j.status));
    if (topDone && relatedDone) break;
    await sleep(2000);
  }
  const finalStatus = await req('/api/orchestrator/status');
  fs.writeFileSync(path.join(outDir, 'status.json'), JSON.stringify(finalStatus.body, null, 2) + '\n');
  const related = finalStatus.body.jobs.filter(j => ids.includes(j.id) || ids.includes(j.parentId));
  let ok = ids.length > 0;
  for (const j of related) {
    const jr = await req('/api/orchestrator/job?id=' + encodeURIComponent(j.id));
    const result = String(jr.body.result || '').slice(0, 4000);
    receipt.jobs[j.id] = { kind: j.kind, status: j.status, phase: j.phase, parentId: j.parentId || '',
      runId: j.runId, runDir: j.runDir, resultPath: j.resultPath, error: j.error, transcriptBytes: jr.body.len || 0 };
    fs.writeFileSync(path.join(outDir, `${j.id}.transcript.log`), jr.body.text || '');
    if (result) fs.writeFileSync(path.join(outDir, `${j.id}.result.md`), result);
    console.log(`FINAL ${j.id} ${j.kind} ${j.status} ${j.phase} result=${j.resultPath || '(none)'}${j.error ? ` error=${j.error}` : ''}`);
    if (j.status !== 'complete') ok = false;
    if (!j.parentId && (j.kind === 'gsa' || j.kind === 'rsa') && !/report|review/.test(j.phase)) ok = false;
  }
  receipt.result = ok ? 'PASS' : 'FAIL';
  if (!ok) process.exitCode = 1;
} catch (error) {
  receipt.error = error?.stack || String(error);
  console.error(`orchestrator_cloud_heavy: FAIL — ${error?.message || error}`);
  process.exitCode = 1;
} finally {
  receipt.finishedAt = new Date().toISOString();
  fs.writeFileSync(path.join(outDir, 'receipt.json'), JSON.stringify(receipt, null, 2) + '\n');
  try { host.kill('SIGTERM'); } catch {}
  await sleep(1200);
  if (!exited) { try { host.kill('SIGKILL'); } catch {} }
  try { fs.rmSync(dataDir, { recursive: true, force: true }); } catch {}
  console.log(`orchestrator_cloud_heavy: ${receipt.result}; receipts: ${outDir}`);
}
