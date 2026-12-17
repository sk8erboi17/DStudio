// Production UI with a simulated host and Agent runtime: a main Agent asks to
// delegate through the structured question(subagent) event, DStudio submits
// orchestrator jobs through the host API, polls their reports, and returns
// them to the Agent as the next user turn. Authored replies; no model/network.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { chromium, webkit } from 'playwright';
import { uiMockServer, jsonReply, requestBody, seedUi } from '../support/ui_mock_server.mjs';

const browserName = process.env.DSTUDIO_TEST_BROWSER || 'chromium';
assert.ok(['chromium', 'webkit'].includes(browserName));
fs.mkdirSync('tests/.artifacts/ui-subagent', { recursive: true });
const dir = fs.mkdtempSync(`tests/.artifacts/ui-subagent/${browserName}-`);
const workspace = '/tmp/dstudio-subagent-ui-fixture';
const now = Date.now();
const receipt = { scope: 'Production UI; SIMULATED Agent runtime, host and orchestrator HTTP; authored replies, no inference or network', browserName, cases: [] };
let raw = '', working = false, mode = 'agent';
const sends = [], submits = [], cancelled = [];
const jobs = new Map();
let sequence = 0;
const event = value => '\x1e' + JSON.stringify(value) + '\n';
const server = await uiMockServer(async (req, res, url) => {
  if (url.pathname === '/api/status') {
    jsonReply(res, { mode, running: true, ready: true, loadPct: 100, stage: 'Ready (simulated)',
      agentWorking: working, agentSessionWorking: false, workdir: workspace, ds4dirOk: true, webdirOk: true,
      lan: false, modelFile: 'gguf/DeepSeek-V4-Flash-Vision-Exp-test.gguf', nativeVisionActive: false,
      variant: 'flash', variants: { flash: true }, config: { ctx: 65536, power: 100 } });
    return true;
  }
  if (url.pathname === '/api/start') { mode = (await requestBody(req)).mode || 'agent'; jsonReply(res, { ok: true }); return true; }
  if (url.pathname === '/api/agent/send') {
    const body = await requestBody(req);
    sends.push(body);
    raw += `\x01USER\x02${body.displayPrompt || ''}\x01ENDUSER\x02\n`;
    working = true;
    if (sends.length === 1) {
      raw += event({ type: 'question', id: 'subagent', title: 'Delegate subagents', questions: [
        { role: 'alpha', task: 'Inspect alpha' },
        { role: 'beta', task: 'Inspect beta' },
      ] });
      setTimeout(() => { working = false; }, 60);
    } else {
      raw += 'Final answer after subagent reports.\n';
      setTimeout(() => { working = false; }, 60);
    }
    jsonReply(res, { ok: true, from: 0, at: Buffer.byteLength(raw) });
    return true;
  }
  if (url.pathname === '/api/agent/poll') {
    const bytes = Buffer.from(raw), since = Number(url.searchParams.get('since')) || 0;
    jsonReply(res, { base: 0, len: bytes.length, text: bytes.subarray(since).toString('utf8'), working,
      sessionWorking: false, ready: true, loadPct: 100 });
    return true;
  }
  if (url.pathname === '/api/orchestrator/submit') {
    const body = await requestBody(req);
    submits.push(body);
    const id = `sub-ui-${++sequence}`;
    const job = { id, kind: body.kind, status: 'complete', phase: 'task', parentId: '', runId: '', workdir: workspace,
      runDir: '', statePath: '', structurePath: '', jobDir: `/tmp/orch/${id}`, resultPath: `/tmp/orch/${id}/result.md`,
      error: '', createdMs: now, startedMs: now, finishedMs: now + 1, updatedMs: now + 1 };
    jobs.set(id, { job, result: `Report from ${body.role}: verified fixture result.` });
    jsonReply(res, { ok: true, job });
    return true;
  }
  if (url.pathname === '/api/orchestrator/job') {
    const id = url.searchParams.get('id'), record = jobs.get(id);
    if (!record) { jsonReply(res, { ok: false, error: 'missing job' }, 404); return true; }
    jsonReply(res, { ok: true, job: record.job, base: 0, len: 0, working: false, text: '', result: record.result });
    return true;
  }
  if (url.pathname === '/api/orchestrator/cancel') { cancelled.push(await requestBody(req)); jsonReply(res, { ok: true, canceled: true }); return true; }
  if (url.pathname === '/api/design-systems' || url.pathname === '/api/user-skills') { jsonReply(res, { ok: true, designSystems: [], skills: [] }); return true; }
  if (url.pathname === '/api/updates/check') { jsonReply(res, { ok: true, sections: [] }); return true; }
  if (url.pathname === '/api/task-graphs') { jsonReply(res, { ok: true, graphs: [] }); return true; }
  if (url.pathname === '/api/fs/list') { jsonReply(res, { ok: true, path: workspace, entries: 0, dirs: [] }); return true; }
  if (url.pathname === '/api/gsa/tools') { jsonReply(res, { ok: true, gsaTools: { tools: [] } }); return true; }
  return false;
});
const browser = await ({ chromium, webkit })[browserName].launch();
const page = await browser.newPage({ viewport: { width: 1280, height: 860 } });
page.setDefaultTimeout(10000);
const evidence = await seedUi(page, server.origin, { theme: 'dark',
  settings: { workdirs: { agent: workspace }, chatBackend: 'deepseek', deepseekApiKey: 'sk-fixture-cloud',
    deepseekModel: 'deepseek-v4-flash', thinkLevel: 'high', agentHarness: 'native' },
  chats: [{ id: 'subagent-agent', mode: 'agent', title: 'Subagent fixture', createdAt: now, updatedAt: now,
    workdir: workspace, messages: [], transcript: '' }] });
let shot = 0;
const capture = name => page.screenshot({ path: path.join(dir, `${String(shot++).padStart(2, '0')}-${name}.png`) });
const until = (fn, arg) => page.waitForFunction(fn, arg, { timeout: 12000 });
async function step(name, fn) {
  const row = { name };
  try { await fn(row); row.status = 'PASS'; }
  catch (error) { row.status = 'FAIL'; row.error = error.stack; process.exitCode = 1; await capture(`fail-${name.replace(/\W+/g, '-')}`).catch(() => {}); }
  receipt.cases.push(row);
  console.log(`${row.status} ${name}${row.error ? `\n${row.error}` : ''}`);
  if (row.status === 'FAIL') throw Error(`stopped after: ${name}`);
}
try {
  await page.goto(server.origin);
  await page.locator('#tab-agent').click();
  const dialog = page.locator('#workdir-dialog');
  if (await dialog.isVisible().catch(() => false)) {
    await dialog.getByRole('button', { name: /^(Start|Launch)/ }).click();
  }
  await page.locator('#loading-overlay').waitFor({ state: 'hidden' }).catch(() => {});

  await step('the main Agent delegates through question(subagent), runs both jobs and receives the reports', async row => {
    await page.locator('#composer-input').fill('Coordinate two independent reviews');
    await page.locator('#btn-send').click();
    await page.waitForTimeout(100);
    await until(() => document.querySelectorAll('#agent-view .seg--sys').length >= 1);
    assert.equal(sends.length, 1, 'first user turn reached the Agent');
    const deadline = Date.now() + 12000;
    while (submits.length < 2 && Date.now() < deadline) await page.waitForTimeout(100);
    assert.equal(submits.length, 2, 'both delegated subagent jobs were submitted');
    assert.deepEqual(submits.map(s => [s.kind, s.role, s.task, s.workdir, s.remoteBaseUrl, s.remoteModel]),
      [['subagent', 'alpha', 'Inspect alpha', workspace, 'https://api.deepseek.com', 'deepseek-v4-flash'],
       ['subagent', 'beta', 'Inspect beta', workspace, 'https://api.deepseek.com', 'deepseek-v4-flash']]);
    assert.ok(submits.every(s => s.remoteApiKey === 'sk-fixture-cloud'));
    while (sends.length < 2 && Date.now() < deadline) await page.waitForTimeout(100);
    assert.equal(sends.length, 2, 'reports were returned as the next Agent turn');
    assert.match(sends[1].prompt, /Subagent reports from DStudio/);
    assert.match(sends[1].prompt, /Report from alpha: verified fixture result\./);
    assert.match(sends[1].prompt, /Report from beta: verified fixture result\./);
    assert.match(sends[1].prompt, /not automatically verified/);
    const text = await page.locator('#agent-view').innerText();
    assert.match(text, /Delegating to 2 subagents: alpha, beta/);
    await until(() => /Final answer after subagent reports\./.test(document.querySelector('#agent-view').textContent));
    assert.equal(cancelled.length, 0);
    row.submits = submits.length;
    await capture('delegation-complete');
  });

  receipt.result = receipt.cases.every(c => c.status === 'PASS') ? 'PASS' : 'FAIL';
  console.log(`ui_subagent (${browserName}, simulated HTTP, no inference): ${receipt.cases.filter(c => c.status === 'PASS').length}/${receipt.cases.length}; receipt: ${path.join(dir, 'receipt.json')}`);
  if (receipt.result !== 'PASS') process.exitCode = 1;
} catch (error) {
  receipt.result = 'FAIL'; receipt.error = error?.stack || String(error);
  console.error(`ui_subagent: FAIL — ${error?.message || error}`);
  process.exitCode = 1;
} finally {
  fs.writeFileSync(path.join(dir, 'receipt.json'), JSON.stringify(receipt, null, 2) + '\n');
  await browser.close();
  await server.close();
}
