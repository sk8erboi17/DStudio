#!/usr/bin/env node
/*
 * The launcher must select the OpenAI-compatible structured tool protocol for
 * EVERY remote model backend, not only a locally served llama.cpp endpoint.
 *
 * Behaviour under test (src/dstudio.c spawn_agent / spawn_design): when a
 * runtime launches with modelBackend=remote, the host exports
 * DS4UI_REMOTE_TOOL_PROTOCOL=openai into the spawned Agent/Cowork/Design
 * process. The native runtime reads that env (patch/ds4-agent-jsonl:
 * ds4ui_remote_structured) to send a `tools` schema and consume structured
 * tool_calls, instead of the client-side DSML text parser that foreign cloud
 * models reproduce poorly. Before this change only an owned local model got
 * the structured protocol; cloud (https) and LAN-host (http) remotes fell back
 * to DSML, which is why GSA/Agent failed on the DeepSeek cloud.
 *
 * This is a real host spawn: the production TEST_SERVER starts the real
 * ds4-agent-jsonl against a DEAD remote URL with NO API key — no model is
 * loaded, no network request is made and no tokens are spent. The test reads
 * the spawned child's actual environment and asserts the protocol. A separate
 * live test (tests/live/gsa_cloud_loop_test.mjs) exercises the full loop
 * against the real DeepSeek endpoint.
 *
 * Usage: node tests/integration/remote_agent_tool_protocol_test.mjs [dstudio-server-test]
 */
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import {
  artifactRunDir,
  csrfHeaders,
  jsonFetch,
  sleep,
  startDStudio,
  writeArtifact,
} from '../support/real_harness.mjs';

const SCOPE =
  'Real host /api/start spawn of ds4-agent-jsonl against a dead remote URL; ' +
  'no model, no network, no tokens. Asserts the launcher exports the structured ' +
  'tool protocol for all remote backends.';

const serverArg = process.argv[2] || 'tests/.build/dstudio-server-test';
const outDir = artifactRunDir('remote-agent-tool-protocol');
const receipt = { scope: SCOPE, startedAt: new Date().toISOString(), cases: [] };

function readProcessEnv(pid) {
  if (process.platform === 'linux') {
    try {
      return fs.readFileSync(`/proc/${pid}/environ`, 'utf8').split('\0');
    } catch { return []; }
  }
  // macOS/BSD: `ps eww` appends the environment after the command string.
  try {
    const out = execFileSync('ps', ['eww', '-o', 'command=', '-p', String(pid)], { encoding: 'utf8' });
    return out.trim().split(/\s+/);
  } catch { return []; }
}

function agentChildPid(serverPid) {
  // The native runtime is a direct fork+execv child of the launcher.
  for (let i = 0; i < 50; i++) {
    try {
      const pids = execFileSync('pgrep', ['-P', String(serverPid), '-f', 'ds4-agent-jsonl'], { encoding: 'utf8' })
        .split(/\s+/).map(Number).filter((n) => n > 1);
      if (pids.length) return pids[0];
    } catch { /* not spawned yet */ }
  }
  return 0;
}

async function protocolForRemote(server, label, remoteBaseUrl) {
  const res = await jsonFetch(server.baseUrl, '/api/start', {
    method: 'POST',
    headers: csrfHeaders,
    // No remoteApiKey: the dead URL is never contacted. remoteModel defaults
    // to "ds4". The agent process spawns regardless of model reachability.
    body: JSON.stringify({ mode: 'agent', modelBackend: 'remote', remoteBaseUrl, remoteModel: 'ds4' }),
    timeoutMs: 30_000,
  });
  assert.ok(res.ok, `start(${label}) failed: ${JSON.stringify(res)}`);
  let pid = 0;
  for (let i = 0; i < 50 && !pid; i++) { pid = agentChildPid(server.child.pid); if (!pid) await sleep(200); }
  assert.ok(pid, `no ds4-agent-jsonl child spawned for ${label}`);
  const env = readProcessEnv(pid);
  const protocol = env.find((e) => e.startsWith('DS4UI_REMOTE_TOOL_PROTOCOL='));
  const row = { label, remoteBaseUrl, agentPid: pid, protocol: protocol || '(absent)' };
  receipt.cases.push(row);
  await jsonFetch(server.baseUrl, '/api/stop', { method: 'POST', headers: csrfHeaders, body: '{}', timeoutMs: 10_000 });
  for (let i = 0; i < 30; i++) { try { process.kill(pid, 0); await sleep(100); } catch { break; } }
  return protocol;
}

let server;
try {
  server = await startDStudio({ binaryArg: serverArg, label: 'remote-tool-protocol', env: { DS4UI_TEST_MODE: '1' } });
  // A cloud API endpoint (https) and a LAN DStudio host (http) are the two
  // remote shapes; both must get the structured protocol ("conforme a tutti").
  const cases = [
    ['cloud-https', 'https://api.deepseek.invalid'],
    ['lan-http', 'http://127.0.0.1:59999'],
  ];
  for (const [label, url] of cases) {
    const protocol = await protocolForRemote(server, label, url);
    assert.equal(protocol, 'DS4UI_REMOTE_TOOL_PROTOCOL=openai',
      `${label}: launcher must export the structured tool protocol for a remote backend`);
  }
  receipt.result = 'PASS';
  console.log(`remote_agent_tool_protocol: PASS (${receipt.cases.length} remote backends -> openai); receipts: ${outDir}`);
} catch (error) {
  receipt.result = 'FAIL';
  receipt.error = error?.stack || String(error);
  console.error(`remote_agent_tool_protocol: FAIL — ${error?.message || error}`);
  process.exitCode = 1;
} finally {
  if (server) { try { await server.stop(); } catch {} }
  writeArtifact(outDir, 'receipt.json', `${JSON.stringify(receipt, null, 2)}\n`);
}
