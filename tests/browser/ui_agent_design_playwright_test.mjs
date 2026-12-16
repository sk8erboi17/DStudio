import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import assert from 'node:assert/strict';
import {additionalDesignIds} from '../support/design_additional_interactions.mjs';

const designFixtureIds = ['folio','signal','forma','grove','pulse','market','commons','atlas','canvas',...additionalDesignIds];

let chromium;
const browserKind = process.env.DSTUDIO_TEST_BROWSER || 'chromium';
try {
  chromium = (await import('playwright'))[browserKind];
} catch (e) {
  console.log('ui_agent_design_playwright_test: playwright missing, NOT RUN');
  process.exit(1);
}

const repoRoot = process.cwd();
const webRoot = path.resolve(process.env.DSTUDIO_TEST_WEB_ROOT || path.join(repoRoot, 'web'));
const starts = [];
const sends = [];
const steering = [];
let interrupts = 0;
let steerTurn = 0;
let steerApplied = false;
let goalGraph = null;
const goalControls = [];
const sessions = [];
const chatRequests = [];
const pdfPlanRequests = [];
const coworkAttachments = [];
let currentMode = 'server';
let currentWorkdir = '/tmp/dstudio-ui-test';
const staleAgentWorkdir = '/tmp/dstudio-missing-agent';
let failNextAgentSend = false;
let agentPollText = '';
let agentPollWorking = false;
let agentPollSessionWorking = false;
let agentPollDeliveredLen = 0;
let agentPollCaughtUp = 0;
let agentPollCount = 0;
let holdNextNewSession = false;
let releaseHeldNewSession = null;
// The engine writes each stdout line whole; the /list fixture delivers one in
// two halves. Output the test emits itself must not land between them.
let splitSessionFrameOpen = false;
let failNextNativeNewSession = false;
let designStartupAt = 0;
let designAnnotationFixture = false;
let holdDesignCatalog = false;
let releaseDesignCatalog = null;

function json(res, status, value) {
  const body = JSON.stringify(value);
  res.writeHead(status, {
    'content-type': 'application/json',
    'content-length': Buffer.byteLength(body),
  });
  res.end(body);
}

async function readBody(req) {
  const chunks = [];
  for await (const chunk of req) chunks.push(chunk);
  return Buffer.concat(chunks).toString('utf8');
}

const server = http.createServer(async (req, res) => {
  const url = new URL(req.url || '/', 'http://127.0.0.1');
  if (url.pathname === '/api/task-graph' && goalGraph) {
    json(res, 200, { ok: true, graph: goalGraph }); return;
  }
  if (/^\/api\/task-graph\/(pause|resume|cancel)$/.test(url.pathname) && goalGraph) {
    const body = JSON.parse(await readBody(req));
    assert.equal(body.graphId, goalGraph.graphId);
    assert.equal(body.expectedLastEventSeq, goalGraph.lastEventSeq);
    const action = url.pathname.split('/').at(-1); goalControls.push(action);
    goalGraph = { ...goalGraph, state: ({ pause: 'paused', resume: 'running', cancel: 'cancelled' })[action], lastEventSeq: goalGraph.lastEventSeq + 1 };
    json(res, 200, { ok: true, graph: goalGraph }); return;
  }
  if (url.pathname === '/api/agent/steer/status') {
    json(res, 200, { ok: true, turnId: String(steerTurn), open: agentPollWorking,
      inputs: steering.filter(x => x.expectedTurnId === String(steerTurn)).map(x => ({ id: x.inputId, state: steerApplied ? 'applied' : 'pending' })) });
    return;
  }
  if (url.pathname === '/api/agent/steer') {
    const body = JSON.parse(await readBody(req));
    assert.equal(body.expectedTurnId, String(steerTurn));
    assert.equal(agentPollWorking, true);
    steering.push(body);
    const admittedTurn = String(steerTurn);
    setTimeout(() => json(res, 200, { ok: true, turnId: admittedTurn, inputs: [{ id: body.inputId, state: 'pending' }] }), 400);
    setTimeout(() => {
      agentPollText += `\x01USER\x02${body.text}\x01ENDUSER\x02\n` +
        '\x1e' + JSON.stringify({ type: 'steering_applied', turnId: admittedTurn, inputId: body.inputId }) +
        '\nContext received in the same turn.\n';
      steerApplied = true;
      agentPollWorking = false;
      steerTurn++; // Volatile receipts already belong to the next phase when UI polls.
    }, 250);
    return;
  }
  if (url.pathname === '/api/status') {
    const designStartupMs = designStartupAt ? Date.now() - designStartupAt : Number.POSITIVE_INFINITY;
    const designStarting = currentMode === 'design' && designStartupMs < 2200;
    const designPrefillDone = designStartupMs < 1250 ? 0 : designStartupMs < 1750 ? 1024 : 3072;
    json(res, 200, {
      mode: currentMode,
      running: true,
      ready: !designStarting,
      loadPct: designStarting ? (designPrefillDone ? (85 + Math.floor(designPrefillDone * 14 / 4096)) : 85) : 100,
      stage: designStarting
        ? (designPrefillDone ? `Prefilling ${designPrefillDone} / 4096 tokens…` : 'Prefilling the context…')
        : 'Ready',
      agentWorking: agentPollWorking,
      agentSessionWorking: agentPollSessionWorking,
      workdir: currentWorkdir,
      config: { ctx: 65536 },
      ds4dirOk: true,
      webdirOk: true,
      lan: false,
      variants: { flash: true, pro: false },
      variant: 'flash',
      engineLine: designStarting
        ? (designPrefillDone
          ? `ds4-design: system prefill ${designPrefillDone}/4096 tokens (180.0 tok/s)`
          : 'ds4-design: context buffers 1392.12 MiB (ctx=65536, backend=metal)')
        : 'ui test ready',
    });
    return;
  }
  if (url.pathname === '/api/start' && req.method === 'POST') {
    const body = JSON.parse(await readBody(req) || '{}');
    starts.push(body);
    if (body.mode === 'design' && body.designSystem && !designFixtureIds.includes(body.designSystem)) {
      json(res, 400, { ok: false, code: 'invalid_design_system', error: 'Invalid design system fixture' });
      return;
    }
    if (body.workdir === staleAgentWorkdir) {
      json(res, 400, {
        ok: false,
        code: 'workdir_missing',
        mode: body.mode || 'agent',
        workdir: body.workdir,
        error: `workdir not found: ${body.workdir}`,
      });
      return;
    }
    currentMode = body.mode || 'server';
    if (currentMode === 'design') designStartupAt = Date.now();
    if (body.workdir) currentWorkdir = body.workdir;
    json(res, 200, { ok: true });
    return;
  }
  if (url.pathname === '/api/agent/send' && req.method === 'POST') {
    const body = JSON.parse(await readBody(req) || '{}');
    sends.push({ mode: currentMode, body, newSessionHeld: !!releaseHeldNewSession });
    if (body.orchestration === 'goal') {
      goalGraph = { graphId: 'ui-goal-fixture', goal: body.goalObjective, workspace: currentWorkdir,
        revision: 1, lastEventSeq: 1, state: 'running', nodes: [{ id: 'goal', action: 'agent.goal', attemptsStarted: 1, maxAttempts: 8 }] };
      json(res, 200, { ok: true, orchestration: 'goal', graphId: goalGraph.graphId, from: Buffer.byteLength(agentPollText) }); return;
    }
    if (body.displayPrompt === 'Native steering fixture') {
      steerTurn++; steerApplied = false;
      agentPollWorking = true; agentPollSessionWorking = false;
      const from = Buffer.byteLength(agentPollText);
      agentPollText += `\x01USER\x02${body.displayPrompt}\x01ENDUSER\x02\nWorking before the next tool boundary.\n`;
      json(res, 200, { ok: true, taskId: steerTurn, from, at: Buffer.byteLength(agentPollText) });
      return;
    }
    if (failNextAgentSend) {
      failNextAgentSend = false;
      json(res, 409, {
        ok: false,
        error: 'agent/design runtime is not active',
        mode: currentMode,
        running: false,
        ready: false,
        engineError: 'mock process exited',
      });
      return;
    }
    const from = Buffer.byteLength(agentPollText);
    if (/Selection persistence fixture/.test(body.displayPrompt || '')) {
      agentPollText += [
        '\x01USER\x02Selection persistence fixture\x01ENDUSER\x02\n',
        '\x1e' + JSON.stringify({
          type: 'tool_call',
          name: 'write',
          input: {
            path: 'src/SelectionFixture.java',
            content: 'public final class SelectionFixture { // selection-survives-refresh\\n}\\n',
          },
        }) + '\n',
        '\x1e' + JSON.stringify({
          type: 'tool_result',
          name: 'write',
          output: 'Wrote selection fixture',
        }) + '\n',
      ].join('');
      agentPollWorking = false;
    }
    if (/GSA parameter visibility fixture/.test(body.displayPrompt || '')) {
      agentPollText += [
        '\x01USER\x02GSA parameter visibility fixture\x01ENDUSER\x02\n',
        '\x1e' + JSON.stringify({
          type: 'tool_call',
          name: 'bash',
          input: {
            command: 'cd "/tmp/gsa/run-1" && "/tmp/gsa/bin/katana" -u "https://example.test/start?api_key=secret-query" -d 3 -jc -timeout 20 -H "Authorization: Bearer secret-header" -o "/tmp/gsa/run-1/katana.jsonl"',
          },
        }) + '\n',
        '\x1e' + JSON.stringify({
          type: 'tool_result',
          name: 'bash',
          output: 'https://example.test/\nhttps://example.test/archive\n',
        }) + '\n',
        '\x1e' + JSON.stringify({
          type: 'tool_call',
          name: 'bash',
          input: { command: 'trivy fs --scanners vuln,secret --format json --output report.json .' },
        }) + '\n',
        '\x1e' + JSON.stringify({ type: 'tool_result', name: 'bash', output: 'scan complete\n' }) + '\n',
      ].join('');
      agentPollWorking = false;
    }
    if (/Cowork document-table fixture/.test(body.displayPrompt || '')) {
      const table = {
        format: 'dstudio.document-table.v1', title: 'Course comparison', revision: 1,
        columns: [{ id: 'topic', label: 'Topic', type: 'text' }], totalRows: 1, checkedAt: '2026-09-05T00:00:00Z',
        rows: [{ id: 'course', label: 'Course A', cells: { topic: { status: 'sourced', value: 'Algebra',
          candidates: [{ value: 'Algebra', status: 'sourced', issues: [], evidence: [{ path: 'course.pdf', segment: 'page:2',
            quote: 'Topic: Algebra', sha256: 'a'.repeat(64), match: true }] }] } } }], checks: [], nextOffset: null,
      };
      agentPollText += [
        '\x01USER\x02Cowork document-table fixture\x01ENDUSER\x02\n',
        '\x1e' + JSON.stringify({ type: 'tool_call', name: 'document_table', input: { action: 'inspect', path: 'courses.table.json' } }) + '\n',
        '\x1e' + JSON.stringify({ type: 'tool_result', name: 'document_table', output: JSON.stringify(table) }) + '\n',
        'The course comparison is ready for review.\n',
      ].join('');
      agentPollWorking = false;
    }
    if (/Cowork streaming fixture/.test(body.displayPrompt || '')) {
      agentPollText += [
        `\x01USER\x02${body.displayPrompt || 'Cowork streaming fixture'}\x01ENDUSER\x02\n`,
        'I should inspect the source before reporting a result.\n',
        '\x1e' + JSON.stringify({ type: 'reasoning_end' }) + '\n',
        '\x1e' + JSON.stringify({ type: 'tool_call_begin', name: 'read_pdf' }) + '\n',
        '🛠️ Reading ',
        '\x1e' + JSON.stringify({ type: 'tool_call_param', param: 'path', path: '' }) + '\n',
        'inbox/quarterly-report.pdf 1:500...\n',
        '\x1e' + JSON.stringify({ type: 'tool_call_begin', name: 'read' }) + '\n',
        '🛠️ Reading ',
        '\x1e' + JSON.stringify({ type: 'tool_call_param', param: 'path', path: '' }) + '\n',
        'inbox/totals.csv 1:500...\n',
      ].join('');
      agentPollWorking = true;
      setTimeout(() => {
        agentPollText += [
        '\x1e' + JSON.stringify({
          type: 'tool_call',
          name: 'read_pdf',
          input: { path: 'inbox/quarterly-report.pdf' },
        }) + '\n',
        '\x1e' + JSON.stringify({
          type: 'tool_result',
          name: 'read_pdf',
          output: 'Read 12 pages and extracted the quarterly totals.',
        }) + '\n',
        '\x1e' + JSON.stringify({
          type: 'tool_call',
          name: 'read',
          input: { path: 'inbox/totals.csv' },
        }) + '\n',
        '\x1e' + JSON.stringify({
          type: 'tool_result',
          name: 'read',
          output: 'Read 48 rows of quarterly totals.',
        }) + '\n',
        ].join('');
        agentPollText += 'I created `deliverables/quarterly-summary.xlsx` from the source data';
      }, 700);
      setTimeout(() => {
        agentPollText += ' and verified its totals against the PDF.';
        agentPollWorking = false;
      }, 1800);
    }
    if (/Design a landing page/.test(body.displayPrompt || '')) {
      agentPollText += [
        `\x01USER\x02${body.displayPrompt}\x01ENDUSER\x02\n`,
        '\x1e' + JSON.stringify({ seq: 1, type: 'run_started', run_id: 'flicker-regression' }) + '\n',
      ].join('');
      agentPollSessionWorking = false;
      agentPollWorking = true;
      setTimeout(() => {
        agentPollText += '\x1e' + JSON.stringify({
          seq: 2,
          type: 'run_done',
          run_id: 'flicker-regression',
          payload: { phase: 'idle' },
        }) + '\n';
        agentPollWorking = false;
      }, 900);
    }
    json(res, 200, { ok: true, from, at: Buffer.byteLength(agentPollText) });
    return;
  }
  if (url.pathname === '/api/agent/poll') {
    const since = Math.max(0, Number(url.searchParams.get('since')) || 0);
    const raw = Buffer.from(agentPollText);
    const text = raw.subarray(Math.min(since, raw.length)).toString('utf8');
    agentPollDeliveredLen = raw.length;
    agentPollCount++;
    if (since >= raw.length && !agentPollWorking) agentPollCaughtUp++;
    json(res, 200, {
      base: 0,
      len: raw.length,
      working: agentPollWorking,
      sessionWorking: agentPollSessionWorking,
      ready: true,
      loadPct: 100,
      text,
    });
    return;
  }
  if (url.pathname === '/api/agent/interrupt' && req.method === 'POST') {
    interrupts++;
    json(res, 200, { ok: true });
    return;
  }
  if (url.pathname === '/api/cowork/attach-file' && req.method === 'POST') {
    const body = JSON.parse(await readBody(req) || '{}');
    coworkAttachments.push(body);
    json(res, 200, {
      ok: true,
      name: body.name || 'document.pdf',
      rel: `inbox/${body.name || 'document.pdf'}`,
    });
    return;
  }
  if (url.pathname === '/api/design/session' && req.method === 'POST') {
    const body = JSON.parse(await readBody(req) || '{}');
    if (agentPollWorking) {
      json(res, 409, { ok: false, error: 'agent is busy' });
      return;
    }
    sessions.push(body);
    if (body.action === 'list') {
      agentPollSessionWorking = true;
      agentPollWorking = true;
      const frame = '\x1e' + JSON.stringify({
        type: 'sessions',
        sessions: [{ sha: 'f1c7e2a9', title: 'Design a landing page', current: true }],
      }) + '\n';
      const splitAt = Math.floor(frame.length / 2);
      setTimeout(() => {
        agentPollText += frame.slice(0, splitAt);
        splitSessionFrameOpen = true;
      }, 350);
      setTimeout(() => {
        agentPollText += frame.slice(splitAt);
        splitSessionFrameOpen = false;
        agentPollWorking = false;
        agentPollSessionWorking = false;
      }, 1100);
    } else if (body.action === 'new' && holdNextNewSession) {
      // Only the test settles this /new. A timed fallback settled it while a
      // loaded host was still running the gallery steps, and the page then
      // (correctly) sent the prompt at once, which read as a race.
      holdNextNewSession = false;
      agentPollSessionWorking = true;
      agentPollWorking = true;
      releaseHeldNewSession = () => {
        agentPollWorking = false;
        agentPollSessionWorking = false;
        releaseHeldNewSession = null;
      };
    } else if (body.action === 'new') {
      const failed = failNextNativeNewSession;
      failNextNativeNewSession = false;
      agentPollSessionWorking = true;
      agentPollWorking = true;
      setTimeout(() => {
        agentPollText += failed
          ? '\x1e' + JSON.stringify({ type: 'session_status', level: 'error',
            message: 'new session failed: interrupted; previous session retained' }) + '\n'
          : currentMode === 'design'
          ? '\x1e' + JSON.stringify({ type: 'session_status', level: 'info', message: 'started a new session' }) + '\n'
          : 'new session started\n';
        agentPollWorking = false;
        agentPollSessionWorking = false;
      }, 120);
    }
    json(res, 200, { ok: true });
    return;
  }
  if (url.pathname === '/api/design/events') {
    json(res, 200, { ok: true, events: [] });
    return;
  }
  if (url.pathname === '/api/design/state') {
    json(res, 200, { ok: true, state: { seq: 0, phase: 'idle', todos: [] } });
    return;
  }
  if (url.pathname === '/api/design/artifacts') {
    json(res, 200, { ok: true, artifacts: [] });
    return;
  }
  if (url.pathname === '/api/design/files') {
    json(res, 200, {
      ok: true,
      files: designAnnotationFixture
        ? [{ name: 'landing.html', size: 640, mtime: 1700000000 }]
        : [],
    });
    return;
  }
  if (url.pathname === '/api/design/annotator.js') {
    res.writeHead(200, { 'content-type': 'text/javascript; charset=utf-8' });
    fs.createReadStream(path.join(webRoot, 'design-annotator.js')).pipe(res);
    return;
  }
  if (url.pathname === '/api/design/preview/fixture.css') {
    res.writeHead(200, { 'content-type': 'text/css; charset=utf-8' });
    res.end('#hero-copy { color: rgb(12, 74, 110); }');
    return;
  }
  if (url.pathname === '/api/design/preview/landing.html') {
    const bridge = url.searchParams.get('annotate') === '1'
      ? '<script src="/api/design/annotator.js" data-dstudio-preview-bridge="1"></script>'
      : '';
    res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
    res.end(`<!doctype html><html><head><link rel="stylesheet" href="fixture.css"><style>
      body { margin: 0; font: 18px system-ui; background: #f8fafc; }
      main { padding: 72px; }
      #hero-copy { width: 520px; min-height: 110px; padding: 24px; background: white; border-radius: 20px; }
    </style></head><body><main><section id="hero-copy"><h1>Record every creator you love.</h1><p>Selection fixture copy.</p></section></main>
    <script>document.documentElement.dataset.fixtureScript = 'ran';</script>${bridge}</body></html>`);
    return;
  }
  if (url.pathname === '/api/fs/list' && req.method === 'POST') {
    const body = JSON.parse(await readBody(req) || '{}');
    json(res, 200, { ok: true, path: body.path || '/tmp', entries: 3, dirs: [] });
    return;
  }
  if (url.pathname === '/api/store') {
    json(res, 200, { rev: 0, data: null });
    return;
  }
  if (url.pathname === '/api/storerev') {
    json(res, 200, { rev: 0 });
    return;
  }
  if (url.pathname.startsWith('/api/design-system-preview/') && url.pathname.endsWith('/tokens.css')) {
    // The gallery specimens read each pack's real tokens.css.
    const id = decodeURIComponent(url.pathname.split('/')[3] || '');
    const file = path.resolve('extension/design-systems', id, 'tokens.css');
    if (!/^[a-z0-9-]+$/.test(id) || !fs.existsSync(file)) { res.writeHead(404); res.end(); return; }
    res.writeHead(200, { 'content-type': 'text/css; charset=utf-8' });
    res.end(fs.readFileSync(file));
    return;
  }
  if (url.pathname.startsWith('/api/design-system-preview/')) {
    res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
    res.end('<!doctype html><html><body style="margin:0;font:20px system-ui;background:#0b1020;color:#f8fafc"><main style="padding:32px"><h1>Folio Components</h1><p>Original local design-system fixture</p></main></body></html>');
    return;
  }
  if (url.pathname === '/api/design-systems') {
    if (holdDesignCatalog) await new Promise(resolve => { releaseDesignCatalog = resolve; });
    // Same fields the native md_catalog reads from each pack's DESIGN.md.
    json(res, 200, { ok: true, designSystems: designFixtureIds.map(id => {
      const md = fs.readFileSync(path.resolve('extension/design-systems', id, 'DESIGN.md'), 'utf8');
      const field = key => (md.match(new RegExp(`^${key}:\\s*(.*)$`, 'm')) || [])[1]?.trim() || '';
      const bestFit = (md.split('\n').find(line => line.startsWith('Best fit:')) || '').slice('Best fit:'.length).trim();
      return { id, name: field('name') || id, description: field('description'), modes: field('modes'),
        category: field('ds4_category'), outputKinds: field('ds4_output_kinds'), upstream: field('ds4_upstream'),
        bestFit, available: true, hasComponents: id !== 'signal' };
    }) });
    return;
  }
  if (url.pathname === '/api/user-skills') {
    json(res, 200, { ok: true, skills: [
      { id: 'ecc-security-review', name: 'ecc-security-review', description: 'User-created security checklist and review patterns.', modes: '[agent,cowork]' },
      { id: 'superpowers-systematic-debugging', name: 'superpowers-systematic-debugging', description: 'User-created root-cause debugging workflow.', modes: '[agent]' },
      { id: 'anthropic-claude-code-security-review', name: 'anthropic-claude-code-security-review', description: 'User-created high-confidence branch security review.', modes: '[agent]' },
    ] });
    return;
  }
  if (url.pathname === '/v1/models') {
    json(res, 200, { data: [{ id: 'deepseek-v4-flash' }] });
    return;
  }
  if (url.pathname === '/v1/chat/completions' && req.method === 'POST') {
    const chatRequest = JSON.parse(await readBody(req) || '{}');
    if (chatRequest.stream === false) {
      assert.ok(chatRequest.messages[0].content.includes('semantic PDF read planner'), 'Unexpected simulated nonstreaming request');
      assert.equal(chatRequest.max_tokens, 140);
      pdfPlanRequests.push(chatRequest);
      json(res, 200, {choices: [{message: {content: JSON.stringify({mode: 'overview', pages: '', query: ''})}}]});
      return;
    }
    chatRequests.push(chatRequest);
    res.writeHead(200, {
      'content-type': 'text/event-stream; charset=utf-8',
      'cache-control': 'no-store',
    });
    const lastText = chatRequest.messages?.at(-1)?.content || '';
    if (lastText === 'Chat steering fixture') {
      res.write('data: {"choices":[{"delta":{"content":"Existing partial response."},"finish_reason":null}]}\n\n');
      const timeout = setTimeout(() => res.end('data: [DONE]\n\n'), 10000);
      res.on('close', () => clearTimeout(timeout));
      return;
    }
    if (lastText === 'Now focus on accessibility.') {
      res.write('data: {"choices":[{"delta":{"content":"Updated with the additional context."},"finish_reason":"stop"}]}\n\n');
      res.end('data: [DONE]\n\n'); return;
    }
    if (lastText.includes('Test exact chat speed')) {
      res.write('data: {"choices":[{"delta":{"content":"measured answer"},"finish_reason":null}]}\n\n');
      res.write('data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n');
      res.write('data: {"choices":[],"usage":{"prompt_tokens":10,"completion_tokens":2,"total_tokens":12,"prompt_tokens_details":{"cached_tokens":4,"cache_write_tokens":6},"ds4":{"decode_tokens_per_second":12.34,"decode_elapsed_seconds":0.162}}}\n\n');
      res.end('data: [DONE]\n\n');
      return;
    }
    await delay(250);
    res.write('data: {"choices":[{"delta":{"content":"partial answer"},"finish_reason":"stop"}]}\n\n');
    res.end();
    return;
  }

  const file = url.pathname === '/' ? path.join(webRoot, 'index.html') : path.join(webRoot, url.pathname);
  if (!file.startsWith(webRoot) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) {
    res.writeHead(404);
    res.end('not found');
    return;
  }
  res.writeHead(200, { 'content-type': file.endsWith('.html') ? 'text/html' : 'application/octet-stream' });
  fs.createReadStream(file).pipe(res);
});

await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
const port = server.address().port;

let browser;
try {
  browser = await chromium.launch();
} catch (e) {
  try {
    if (browserKind !== 'chromium') throw e;
    browser = await chromium.launch({ channel: 'chrome' });
  } catch (chromeError) {
    server.close();
    console.log('ui_agent_design_playwright_test: browser missing, NOT RUN');
    process.exit(1);
  }
}

async function waitFor(fn, label, details = () => '') {
  const start = Date.now();
  while (Date.now() - start < 5000) {
    if (fn()) return;
    await delay(50);
  }
  assert.fail(`${label}${details() ? `\n${details()}` : ''}`);
}

let page;
const pageErrors = [];
try {
  page = await browser.newPage();
  page.on('pageerror', (e) => pageErrors.push(e?.stack || e?.message || String(e)));
  page.on('console', (msg) => {
    if (msg.type() === 'error') pageErrors.push(msg.text());
  });
  await page.addInitScript(({ origin }) => {
    if (window.top !== window || location.origin !== origin) return;
    const now = Date.now();
    window.ds4PickDirectory = async ({ mode }) => (
      mode === 'design' ? '/tmp/dstudio-ui-design'
        : mode === 'cowork' ? '/tmp/dstudio-ui-cowork'
        : '/tmp/dstudio-ui-agent'
    );
    if (sessionStorage.getItem('dstudio-ui-preserve-storage') === '1') return;
    localStorage.setItem('ds4web.settings.v2', JSON.stringify({
      v: 2,
      onboarded: true,
      theme: 'light',
      model: 'deepseek-v4-flash',
      modelVariant: 'flash',
      thinkLevel: 'high',
      ctxSize: 65536,
      webMode: 'off',
      designSystem: 'retired-import',
      agentHarness: 'opencode',
      workdirs: { agent: '/tmp/dstudio-missing-agent', cowork: '/tmp/dstudio-ui-cowork', design: '/tmp/dstudio-ui-design' },
    }));
    localStorage.setItem('ds4web.chats.v2', JSON.stringify({
      v: 2,
      deleted: [],
      chats: [
        { id: 'chat-seed', mode: 'chat', title: 'Chat seed', createdAt: now, updatedAt: now, messages: [],
          pendingContext: [{ id: 'old-unsent', role: 'user', content: 'Recovered context from an interrupted turn.', steeringTurnId: 'old-turn' }] },
        { id: 'agent-seed', mode: 'agent', title: 'Agent seed', createdAt: now - 2, updatedAt: now - 2, messages: [], transcript: 'seed' },
        { id: 'cowork-seed', mode: 'cowork', title: 'Cowork seed', createdAt: now - 1, updatedAt: now - 1, messages: [], transcript: '' },
        { id: 'design-seed', mode: 'design', title: 'Design seed', createdAt: now - 1, updatedAt: now - 1, messages: [], transcript: 'seed' },
      ],
    }));
    localStorage.setItem('ds4web.active.v2', JSON.stringify({ v: 2, ids: { chat: 'chat-seed', agent: 'agent-seed', cowork: 'cowork-seed', design: 'design-seed' } }));
  }, { origin: `http://127.0.0.1:${port}` });

  await page.goto(`http://127.0.0.1:${port}/`, { waitUntil: 'domcontentloaded' });
  await page.locator('#composer-input').fill('Test exact chat speed');
  await page.locator('#btn-send').click();
  await page.getByText('decode 12.3 tok/s', { exact: true }).waitFor({ timeout: 5000 });
  assert.match(await page.locator('.msg__meta').last().textContent(), /2 tokens[\s\S]*decode 12\.3 tok\/s[\s\S]*4 cached/, 'Chat should render ds4 exact decode throughput from the final usage chunk');

  await page.locator('#composer-input').fill('Test incomplete chat stream');
  await page.locator('#btn-send').click();
  await page.locator('.msg__activity').waitFor({ timeout: 2000 });
  assert.equal(await page.locator('.msg__activity-label').textContent(), 'Preparing response');
  assert.equal(await page.locator('.msg__rate').count(), 0, 'chat should not show an estimated live token rate');
  await page.getByText(/Response incomplete: stream ended before data: \[DONE\]/).waitFor({ timeout: 5000 });
  await page.getByRole('button', { name: 'Continue' }).waitFor({ timeout: 5000 });
  assert.equal(chatRequests.length, 2, 'both complete and incomplete Chat requests should reach /v1/chat/completions');

  await page.locator('#composer-input').fill('Chat steering fixture');
  await page.locator('#btn-send').click();
  await page.getByText('Existing partial response.', { exact: true }).waitFor();
  assert.equal(await page.locator('#composer-input').isEnabled(), true);
  assert.equal(await page.locator('#btn-send').isVisible(), true);
  assert.equal(await page.locator('#btn-stop').isVisible(), true);
  await page.locator('#composer-input').fill('Now focus on accessibility.');
  await page.locator('#btn-send').click();
  await page.getByText('Updated with the additional context.', { exact: true }).waitFor();
  const continued = chatRequests.at(-1).messages;
  assert(continued.some(x => x.role === 'assistant' && x.content === 'Existing partial response.'));
  assert.equal(continued.filter(x => x.role === 'user' && x.content === 'Chat steering fixture').length, 1);
  assert.equal(continued.at(-1).content, 'Now focus on accessibility.');
  assert.equal(continued.some(message => message.content.includes('Recovered context from an interrupted turn.')), false,
    'unconfirmed recovered context must not be silently replayed into a new turn');
  const oldContext = page.locator('#followup-queue .followup-queue__item').filter({ hasText: 'Recovered context from an interrupted turn.' });
  await oldContext.waitFor();
  const pendingAfter = await page.evaluate(() => JSON.parse(localStorage.getItem('ds4web.chats.v2')).chats.find(chat => chat.id === 'chat-seed').pendingContext);
  assert.deepEqual(pendingAfter.map(message => message.id), ['old-unsent'], 'a successful new append must not erase unrelated recovered context');
  await page.locator('#btn-stop').waitFor({ state: 'hidden' });
  await oldContext.getByRole('button', { name: 'Dismiss' }).click();
  await oldContext.waitFor({ state: 'hidden' });

  await page.locator('#tab-agent').click();
  await page.waitForFunction(() => !document.querySelector('#agent-view')?.hidden);
  await waitFor(
    () => starts.some((s) => s.workdir === staleAgentWorkdir) &&
      starts.some((s) => s.mode === 'agent' && s.workdir === '/tmp/dstudio-ui-agent'),
    'stale Agent workdir should be rejected, cleared and replaced through the picker',
    () => JSON.stringify({ starts, pageErrors }, null, 2),
  );
  await page.waitForFunction(() => JSON.parse(localStorage.getItem('ds4web.settings.v2')).workdirs.agent === '/tmp/dstudio-ui-agent');
  // The Agent harness preference reaches every Agent launch, and only those.
  assert.ok(starts.filter((s) => s.mode === 'agent').every((s) => s.harness === 'opencode'),
    `Agent launches carry the selected harness: ${JSON.stringify(starts.map((s) => [s.mode, s.harness]))}`);
  const agentWorkdirSetting = await page.evaluate(() => JSON.parse(localStorage.getItem('ds4web.settings.v2')).workdirs.agent);
  assert.equal(agentWorkdirSetting, '/tmp/dstudio-ui-agent', 'Agent workdir setting should be repaired after a stale path');
  const startsBeforeSkillPick = starts.length;
  await page.locator('#cbar-gear').click();
  await page.locator('.skill-open').click();
  await page.getByRole('dialog', { name: /Your skills/i }).waitFor({ timeout: 5000 });
  await page.locator('.skills-cat').filter({ hasText: /Your skills/ }).click();
  await page.locator('.skill-card').filter({ hasText: 'ecc-security-review' }).click();
  assert.equal(starts.length, startsBeforeSkillPick, 'picking an Agent skill should not restart the runtime');

  await page.locator('#composer-input').fill([
    'Review this authentication endpoint before I merge it.',
    'It accepts user input, writes an audit event, and returns a session token through an API route.',
    'Check for concrete security problems only; avoid generic hardening advice unless the code path is exploitable.',
  ].join('\n\n'));
  await page.locator('#btn-send').click();
  const debugDetails = () => JSON.stringify({ starts, sends, pageErrors }, null, 2);
  await waitFor(
    () => sends.some((s) => s.mode === 'agent' &&
      /Review this authentication endpoint/.test(s.body?.displayPrompt || '') &&
      /\[DStudio selected skill: ecc-security-review\]/.test(s.body?.prompt || '')),
    'agent send did not reach /api/agent/send',
    debugDetails,
  );

  await page.locator('#cbar-gear').click();
  await page.locator('.skill-open').click();
  await page.locator('.skills-cat').filter({ hasText: /Your skills/ }).click();
  await page.locator('.skill-card').filter({ hasText: 'superpowers-systematic-debugging' }).click();
  await page.locator('#composer-input').fill([
    'A Playwright test fails only after the design gallery opens and closes twice.',
    'Do not patch randomly. Build a root-cause debugging plan, identify what evidence to collect, and explain which component boundary to instrument first.',
    'Assume the failing path touches cached catalog data, modal lifecycle, and runtime status polling.',
  ].join('\n\n'));
  await page.locator('#btn-send').click();
  await waitFor(
    () => sends.some((s) => s.mode === 'agent' &&
      /root-cause debugging plan/.test(s.body?.displayPrompt || '') &&
      /\[DStudio selected skill: superpowers-systematic-debugging\]/.test(s.body?.prompt || '')),
    'Superpowers skill send did not include the selected skill frame',
    debugDetails,
  );

  await page.locator('#cbar-gear').click();
  await page.locator('.skill-open').click();
  await page.locator('.skills-cat').filter({ hasText: /Your skills/ }).click();
  await page.locator('.skill-card').filter({ hasText: 'anthropic-claude-code-security-review' }).click();
  await page.locator('#composer-input').fill([
    'Run a branch security review for the current diff.',
    'Focus on new attack surface, auth and authorization changes, input validation, and data exposure.',
    'Return only high-confidence findings with severity, exploit scenario, and fix recommendation; say no findings if the diff is clean.',
  ].join('\n\n'));
  await page.locator('#btn-send').click();
  await waitFor(
    () => sends.some((s) => s.mode === 'agent' &&
      /branch security review/.test(s.body?.displayPrompt || '') &&
      /\[DStudio selected skill: anthropic-claude-code-security-review\]/.test(s.body?.prompt || '')),
    'Anthropic security-review skill send did not include the selected skill frame',
    debugDetails,
  );

  await page.locator('#composer-input').fill('Selection persistence fixture');
  await page.locator('#btn-send').click();
  const selectedDiff = page.locator('.diff-txt').filter({ hasText: 'selection-survives-refresh' }).first();
  await selectedDiff.waitFor({ timeout: 5000 });
  await selectedDiff.evaluate((node) => {
    const range = document.createRange();
    range.selectNodeContents(node);
    const selection = window.getSelection();
    selection.removeAllRanges();
    selection.addRange(range);
  });
  assert.match(
    await page.evaluate(() => window.getSelection()?.toString() || ''),
    /selection-survives-refresh/,
    'selection fixture should start selected',
  );
  const statusRefresh = '\x1e' + JSON.stringify({
    type: 'status',
    state: 'idle',
    prefillDone: 0,
    prefillTotal: 0,
    generated: 0,
    ctxUsed: 1,
    ctxSize: 65536,
  }) + '\n';
  agentPollCaughtUp = 0;
  agentPollText += statusRefresh;
  const expectedPollLen = Buffer.byteLength(agentPollText);
  await waitFor(
    () => agentPollDeliveredLen >= expectedPollLen,
    'Agent did not receive the late idle status refresh',
    debugDetails,
  );
  await delay(100);
  assert.match(
    await page.evaluate(() => window.getSelection()?.toString() || ''),
    /selection-survives-refresh/,
    'late idle Agent renders must not clear the user text selection',
  );
  await page.evaluate(() => window.getSelection()?.removeAllRanges());
  await waitFor(
    () => agentPollCaughtUp > 0,
    'Agent did not settle to idle after the selection refresh',
    debugDetails,
  );

  // Getting your own prompt back out must not depend on dragging a selection
  // across a transcript that is still streaming: every user turn carries a
  // copy button that yields the exact text the model was sent.
  // Keep the operating-system clipboard untouched in both real browsers.
  await page.evaluate(() => {
    let copied = '';
    Object.defineProperty(navigator, 'clipboard', { configurable: true, value: {
      writeText: async text => { copied = text; }, readText: async () => copied,
    } });
  });
  const lastUserTurn = page.locator('.agent-user-turn').last();
  const copyButton = lastUserTurn.locator('.agent-user-copy');
  assert.equal(await copyButton.count(), 1, 'each Agent user turn should expose a copy button');
  await copyButton.click();
  assert.equal(
    (await page.evaluate(() => navigator.clipboard.readText())).trim(),
    'Selection persistence fixture',
    'the user-turn copy button should put the prompt text on the clipboard',
  );
  assert.match(
    await copyButton.textContent(),
    /Copied/,
    'the copy button should confirm the copy',
  );

  await page.locator('#composer-input').fill('GSA parameter visibility fixture');
  await page.locator('#btn-send').click();
  const katanaToolLabel = page.locator('.tool-step-label').filter({ hasText: 'Executed Katana crawl' }).last();
  await katanaToolLabel.waitFor({ timeout: 5000 });
  const katanaSummary = await katanaToolLabel.textContent();
  assert.match(katanaSummary || '', /parameters: -u "https:\/\/example\.test\/start\?api_key=secret-query" -d 3 -jc -timeout 20 -H "Authorization: Bearer secret-header" -o "\/tmp\/gsa\/run-1\/katana\.jsonl"/,
    'completed GSA actions should retain every exact tool parameter in the collapsed timeline');
  assert.match(katanaSummary || '', /2 lines$/, 'GSA summaries should retain their compact output count after the parameters');
  assert.match(katanaSummary || '', /secret-query.*secret-header/,
    'GSA parameter summaries should not obscure credentials or authorization values');
  const trivyToolLabel = page.locator('.tool-step-label').filter({ hasText: 'Executed Trivy scan' }).last();
  await trivyToolLabel.waitFor({ timeout: 5000 });
  assert.match(await trivyToolLabel.textContent() || '', /parameters: fs --scanners vuln,secret --format json --output report\.json \.$/,
    'the same parameter presentation should apply beyond the original small scanner allow-list');
  assert.equal(await katanaToolLabel.evaluate((node) => getComputedStyle(node).whiteSpace), 'normal',
    'long GSA parameter summaries should wrap instead of being clipped');
  await katanaToolLabel.click();
  assert.match(await katanaToolLabel.locator('xpath=../..').locator('.tool-out').textContent() || '', /api_key=secret-query.*Authorization: Bearer secret-header/s,
    'the expanded GSA command should also preserve the exact parameter values');

  // Simulated native service feedback is visible but never model Markdown.
  async function serviceNoticeVisible() {
    // A newly displayed conversation does not own the engine until /new and
    // the frontend's offset binding complete. Inject only into that admitted
    // session, not into bytes deliberately discarded from the previous one.
    await waitFor(() => !agentPollWorking && !agentPollSessionWorking, 'notice fixture requires an idle engine');
    await page.waitForFunction(({ mode, end }) => {
      const active = JSON.parse(localStorage.getItem('ds4web.active.v2') || '{}');
      const chats = JSON.parse(localStorage.getItem('ds4web.chats.v2') || '{}');
      return (chats.chats || []).some(chat => chat.id === active.ids?.[mode] && chat.engineLen === end);
    }, { mode: currentMode, end: Buffer.byteLength(agentPollText) }, { timeout: 5000 });
    agentPollText += '\x1e' + JSON.stringify({ type: 'runtime_notice', text: 'Stopped by user' }) + '\n';
    await page.locator('.seg--sys').filter({ hasText: /^Stopped by user$/ }).waitFor({ timeout: 5000 });
    assert.equal(await page.locator('.seg--text').filter({ hasText: 'Stopped by user' }).count(), 0);
    assert.equal(await page.getByText(/runtime_notice/).count(), 0, 'Native JSON must not leak into the transcript');
    assert.equal(await page.locator('#composer-input').isEnabled(), true);
  }
  await serviceNoticeVisible();

  // A fresh pipe conversation must start at the current engine tail. It must
  // never adopt a previous run's circular buffer (which can begin halfway
  // through a status JSON frame) or render the internal /new acknowledgement.
  agentPollText = [
    'efill","prefillDone":3834,"prefillTotal":4256,"prefillTps":179.1,"generated":0,"ctxUsed":4256,"ctxSize":131072}\n',
    'deleted session 71d85b92\n',
  ].join('');
  agentPollWorking = false;
  agentPollSessionWorking = false;
  agentPollDeliveredLen = 0;
  agentPollCaughtUp = 0;
  const sessionsBeforeFreshAgent = sessions.length;
  await page.locator('#btn-new-chat').click();
  await waitFor(
    () => sessions.slice(sessionsBeforeFreshAgent).some((entry) => entry.action === 'new'),
    'fresh Agent conversation should use the serialized session endpoint',
    debugDetails,
  );
  await page.getByRole('heading', { name: /What should we build\?/ }).waitFor({ timeout: 5000 });
  const freshAgentSurface = await page.locator('#agent-view').innerText();
  assert.doesNotMatch(freshAgentSurface, /prefillDone|deleted session|new session started|Selection persistence fixture|\/new/,
    'fresh Agent UI must not inherit model output or engine-maintenance chatter');
  await serviceNoticeVisible(); // No answer or user turn exists in this new session.
  assert.equal(await page.locator('#btn-stop').isHidden(), true,
    'fresh Agent conversation must be idle after its internal /new settles');
  // A real browser must consume the same native reset receipt in Agent,
  // not only in Design. Merely exercising the event parser misses that route.
  failNextNativeNewSession = true;
  const beforeFailedAgentNew = sessions.length;
  await page.locator('#btn-new-chat').click();
  await waitFor(() => sessions.length > beforeFailedAgentNew, 'Agent reset request');
  await page.getByText('new session failed: interrupted; previous session retained', { exact: true })
    .first().waitFor({ timeout: 5000 });
  assert.equal(sessions.slice(beforeFailedAgentNew).filter(s => s.action === 'list').length, 0,
    'Native reset receipts must not trigger a Design-only session refresh');
  await page.locator('#btn-new-chat').click();
  await page.getByRole('heading', { name: /What should we build\?/ }).waitFor({ timeout: 5000 });
  const freshAgentPrompt = 'Fresh Agent prompt after the previous run was closed';
  await page.locator('#composer-input').fill(freshAgentPrompt);
  await page.locator('#btn-send').click();
  await waitFor(
    () => sends.some((entry) => entry.mode === 'agent' && entry.body?.displayPrompt === freshAgentPrompt),
    'first prompt in the fresh Agent conversation should start normally',
    debugDetails,
  );

  await page.waitForFunction(() => document.querySelector('#btn-stop')?.hidden === true);
  await page.locator('#composer-input').fill('Native steering fixture');
  await page.locator('#btn-send').click();
  await waitFor(() => agentPollWorking && steerTurn > 0, 'native fixture must be active');
  await page.locator('#btn-stop').waitFor({ state: 'visible' });
  const sendsBeforeSteer = sends.length, interruptsBeforeSteer = interrupts;
  assert.equal(await page.locator('#composer-input').isEnabled(), true);
  await page.locator('#composer-input').fill('Keep the existing files; add keyboard navigation.');
  await page.locator('#btn-send').click();
  await waitFor(() => steering.length === 1, 'additional input must use the steering API');
  await page.locator('#composer-input').fill('A new draft typed while admission is in flight.');
  assert.equal(sends.length, sendsBeforeSteer, 'steering must not create another native turn');
  assert.equal(interrupts, interruptsBeforeSteer, 'steering must not interrupt the tool or model');
  await page.getByText('Context received in the same turn.', { exact: true }).waitFor();
  await page.locator('#followup-queue').waitFor({ state: 'hidden' });
  assert.equal(await page.locator('#composer-input').inputValue(), 'A new draft typed while admission is in flight.');
  assert.equal(await page.getByText(/steering_applied/).count(), 0, 'receipt frames must not leak into the answer');

  await page.locator('#composer-input').fill('/goal Fix the parser and verify the output');
  await page.locator('#btn-send').click();
  await page.locator('#goal-status').getByText(/Goal: Fix the parser/).waitFor();
  assert.equal(sends.at(-1).body.orchestration, 'goal');
  assert.equal(sends.at(-1).body.goalObjective, 'Fix the parser and verify the output');
  const beforeGoalControl = sends.length;
  await page.locator('#goal-status').getByRole('button', { name: 'Pause', exact: true }).click();
  await page.locator('#goal-status').getByRole('button', { name: 'Resume', exact: true }).waitFor();
  await page.locator('#composer-input').fill('/goal resume');
  await page.locator('#btn-send').click();
  await page.locator('#goal-status').getByRole('button', { name: 'Pause', exact: true }).waitFor();
  await page.locator('#goal-status').getByRole('button', { name: 'Clear', exact: true }).click();
  await page.locator('#goal-status').waitFor({ state: 'hidden' });
  assert.deepEqual(goalControls, ['pause', 'resume', 'cancel']);
  assert.equal(sends.length, beforeGoalControl, 'Goal control commands must not become model prompts');

  // Cowork deliberately shares the Agent conversation surface, but keeps its
  // document-specific actions and workspace behavior.
  agentPollText = '';
  agentPollWorking = false;
  agentPollSessionWorking = false;
  agentPollDeliveredLen = 0;
  agentPollCaughtUp = 0;
  await page.locator('#tab-cowork').click();
  await page.waitForFunction(() => !document.querySelector('#agent-view')?.hidden && document.body.classList.contains('agent-cowork-mode'));
  await waitFor(
    () => starts.some((s) => s.mode === 'cowork' && s.workdir === '/tmp/dstudio-ui-cowork'),
    'Cowork tab should start its runtime in the selected workspace',
    debugDetails,
  );
  await page.waitForFunction(() => document.querySelector('#pipe-head-mode')?.textContent === 'Cowork');
  assert.equal(await page.locator('#pipe-head-mode').textContent(), 'Cowork', 'Cowork should identify itself in the shared session header');
  assert.match(await page.locator('#pipe-head-path').textContent(), /dstudio-ui-cowork/, 'Cowork should show its active working folder');
  await serviceNoticeVisible(); // Cowork shares the native stream consumer.
  // The session commands are in the menu that opens while typing.
  await page.locator('#composer-input').fill('/');
  for (const command of ['/help', '/list', '/save', '/new', '/compact'])
    await page.locator('#slash-menu .slash-name').getByText(command, { exact: true }).waitFor({ state: 'visible' });
  await page.locator('#composer-input').fill('');
  await page.locator('#slash-menu').waitFor({ state: 'hidden' });

  await page.locator('#cbar-gear').click();
  await page.locator('#cbar-pop').waitFor({ state: 'visible' });
  await page.locator('#cbar-attach').filter({ hasText: 'Attach files' }).waitFor({ state: 'visible' });
  await page.locator('#cbar-pop .cbar-menu-row').filter({ hasText: 'Add a folder' }).waitFor({ state: 'visible' });
  await page.getByRole('button', { name: /Working folder:/ }).waitFor({ state: 'visible' });
  await page.locator('#chat-file-input').setInputFiles({
    name: 'quarterly-report.pdf',
    mimeType: 'application/pdf',
    buffer: Buffer.from('%PDF-1.4\nCowork fixture\n'),
  });
  await page.getByText(/Saved to Cowork: quarterly-report\.pdf/).waitFor({ timeout: 5000 });
  assert.equal(coworkAttachments.length, 1, 'Cowork attachment should reach its workspace upload endpoint');
  assert.equal(coworkAttachments[0].dir, '/tmp/dstudio-ui-cowork', 'Cowork attachment should use the visible workspace');
  assert.equal(await page.locator('#composer-input').inputValue(), '',
    'Cowork should keep tool instructions out of the visible composer');
  await page.locator('.composer__file-name').filter({ hasText: 'quarterly-report.pdf' }).waitFor({ state: 'visible' });

  await page.locator('#cbar-gear').click();
  await page.locator('#cbar-pop').waitFor({ state: 'hidden' });
  const startsBeforeCoworkSkill = starts.length;
  await page.locator('#cbar-gear').click();
  await page.locator('#cbar-pop').waitFor({ state: 'visible' });
  await page.locator('.skill-open').click();
  await page.getByRole('dialog', { name: /Your skills/i }).waitFor({ timeout: 5000 });
  await page.locator('.skills-cat').filter({ hasText: /Your skills/ }).click();
  await page.locator('.skill-card').filter({ hasText: 'ecc-security-review' }).click();
  assert.equal(starts.length, startsBeforeCoworkSkill, 'picking a Cowork skill should not restart the runtime');

  await page.locator('#composer-input').fill('Cowork streaming fixture');
  await page.locator('#btn-send').click();
  await waitFor(
    () => sends.some((s) => s.mode === 'cowork' &&
      /Cowork streaming fixture/.test(s.body?.displayPrompt || '') &&
      /\[DStudio selected skill: ecc-security-review\]/.test(s.body?.prompt || '') &&
      /Call read_pdf/.test(s.body?.prompt || '') &&
      /DSTUDIO_COWORK_ATTACHMENT/.test(s.body?.displayPrompt || '')),
    'Cowork send should preserve the selected skill and document instruction',
    debugDetails,
  );
  assert.equal(pdfPlanRequests.length, 1, 'The attachment must receive a valid model planner response');
  assert.ok(pdfPlanRequests[0].messages.at(-1).content.includes('Cowork streaming fixture'), 'Planning preserves the original request');
  const coworkResponseNames = page.locator('.agent-response-name').filter({ hasText: 'Cowork' });
  await coworkResponseNames.last().waitFor({ timeout: 5000 });
  assert.equal(await coworkResponseNames.count(), 2, 'The service notice and actual reply have distinct Cowork headers');
  await page.locator('.agent-user-meta').filter({ hasText: 'YOU' }).last().waitFor({ timeout: 5000 });
  assert.equal(await page.locator('.agent-user-turn').last().textContent().then((value) => /DSTUDIO_COWORK_ATTACHMENT/.test(value)), false,
    'Cowork attachment metadata must render as a tile rather than raw prompt text');
  const coworkThought = page.locator('details.agent-thought').last();
  await coworkThought.waitFor({ timeout: 5000 });
  assert.equal(await coworkThought.getAttribute('open'), null, 'Cowork reasoning should stay collapsed like Agent reasoning');
  await page.locator('.agent-workstream').last().waitFor({ timeout: 5000 });
  await page.locator('.agent-workstream .toolfold[data-live="true"]').first().waitFor({ timeout: 5000 });
  assert.equal(
    await page.locator('.agent-workstream .toolfold[data-live="true"]').count(),
    2,
    'every announced read should be a formatted timeline action before execution completes',
  );
  assert.equal(
    await page.locator('.agent-inner > .seg--text').filter({ hasText: /inbox\/(quarterly-report\.pdf|totals\.csv).*1:500/ }).count(),
    0,
    'split terminal read paths must never leak above the Working timeline as prose',
  );
  assert.equal(await page.getByText('Work log', { exact: true }).count(), 0, 'Agent/Cowork should expose only the action timeline, not a second Work log');
  await page.locator('.agent-answer-streaming').filter({ hasText: /quarterly-summary\.xlsx/ }).waitFor({ timeout: 5000 });
  assert.match(await page.locator('.agent-response-status.is-live').last().textContent(), /^\d+[smh]/, 'Cowork response header should report the elapsed time of the running turn');
  await page.getByText(/verified its totals against the PDF/).waitFor({ timeout: 5000 });
  await page.waitForFunction(() => !document.querySelector('.agent-answer-streaming'), null, { timeout: 5000 });
  assert.match(await page.locator('.agent-response-status').last().textContent(), /done/, 'Cowork response should settle on the same completed state as Agent');
  await page.locator('#composer-input').fill('Cowork document-table fixture');
  await page.locator('#btn-send').click();
  const documentTable = page.locator('.document-table-preview').last();
  await documentTable.waitFor({ timeout: 5000 });
  assert.match(await documentTable.innerText(), /Course comparison/);
  await documentTable.locator('.document-table-cell summary').click();
  assert.equal(await documentTable.locator('.document-table-cell summary').evaluate(node => getComputedStyle(node).display), 'block',
    'nested evidence disclosures must not inherit the timeline 21px glyph grid');
  assert.match(await documentTable.innerText(), /course.pdf · page:2/);
  assert.match(await documentTable.innerText(), /Topic: Algebra/);
  await delay(700);
  assert.equal(await documentTable.locator('.document-table-cell[open]').count(), 1, 'idle transcript refresh preserves expanded evidence');
  fs.mkdirSync('tests/.artifacts/document-table', { recursive: true });
  await page.screenshot({ path: 'tests/.artifacts/document-table/cowork-full-app.png', fullPage: true });
  await page.locator('#composer-input').fill('/');
  await page.locator('#slash-menu .slash-item').filter({ hasText: '/list' }).click();
  await waitFor(
    () => sends.some((s) => s.mode === 'cowork' && s.body?.prompt === '/list'),
    'The session command menu should invoke the existing commands in Cowork',
    debugDetails,
  );

  failNextNativeNewSession = true;
  const beforeFailedCoworkNew = sessions.length;
  await page.locator('#btn-new-chat').click();
  await waitFor(() => sessions.length > beforeFailedCoworkNew, 'Cowork reset request');
  await page.getByText('new session failed: interrupted; previous session retained', { exact: true })
    .first().waitFor({ timeout: 5000 });
  assert.equal(sessions.slice(beforeFailedCoworkNew).filter(s => s.action === 'list').length, 0);

  holdDesignCatalog = true;
  await page.locator('#tab-design').click();
  const retirementNotice = page.getByText('The previous style was retired. Choose a DStudio original in the Design gallery.')
    .waitFor({timeout:10000}).then(() => true, () => false);
  await waitFor(() => releaseDesignCatalog !== null, 'first Design launch must request the catalog', debugDetails);
  assert.equal(starts.filter(entry => entry.mode === 'design').length, 0,
    'no Design launch may be sent while its catalog is unresolved');
  holdDesignCatalog = false;
  releaseDesignCatalog();
  await page.locator('#loading-overlay').waitFor({ state: 'visible', timeout: 5000 });
  await page.locator('#loading-stage').filter({ hasText: 'Prefilling the context' }).waitFor({ timeout: 5000 });
  await delay(700);
  const staticPrefillOverlay = await page.evaluate(() => ({
    log: document.querySelector('#loading-log')?.innerText || '',
    eta: document.querySelector('#loading-eta')?.textContent || '',
    ctx: document.querySelector('#loading-gauge-context')?.textContent || '',
  }));
  assert.equal((staticPrefillOverlay.log.match(/Prefilling the context/g) || []).length, 1,
    'repeated status polls must add the unchanged prefill stage only once');
  assert.equal((staticPrefillOverlay.log.match(/ds4-design: context buffers/g) || []).length, 1,
    'repeated status polls must add the unchanged engine line only once');
  assert.equal(staticPrefillOverlay.eta, 'prefilling…',
    'an indeterminate cold prefill must not display a fake linear ETA');
  assert.equal(staticPrefillOverlay.ctx, '66k',
    'the loading card should display the saved 65k Design context, not a hidden 393k override');
  await page.waitForFunction(() => /Prefilling \d+ \/ \d+ tokens/.test(document.querySelector('#loading-stage')?.textContent || ''), null, { timeout: 5000 });
  await page.waitForFunction(() => !document.querySelector('#agent-view')?.hidden);
  await page.locator('#loading-overlay').waitFor({ state: 'hidden', timeout: 5000 });
  const designStart = starts.findLast((entry) => entry.mode === 'design');
  assert.equal(starts.find(entry => entry.mode === 'design')?.designSystem, '',
    'the FIRST Design request must use the migrated style, before the gallery is opened');
  assert.equal(designStart?.ctx, 65536,
    'Design must pass the saved context to the launcher instead of forcing true Max context');
  await page.evaluate(() => {
    window.__designGeneratingMounts = 0;
    let visible = false;
    const sample = () => {
      const next = !!document.querySelector('#agent-view .gen');
      if (next && !visible) window.__designGeneratingMounts += 1;
      visible = next;
    };
    new MutationObserver(sample).observe(document.querySelector('#agent-view'), {
      childList: true,
      subtree: true,
    });
    sample();
  });
  await page.locator('#composer-input').fill('Design a landing page');
  await page.locator('#btn-send').click();
  await waitFor(
    () => sends.some((s) => s.mode === 'design' && /Design a landing page/.test(s.body?.displayPrompt || '')),
    'design send did not reach /api/agent/send',
    debugDetails,
  );
  // Design now renders the same instrumented transcript as Agent.
  await page.locator('#agent-view .agent-response-name', { hasText: /^Design$/ }).first().waitFor({ timeout: 5000 });
  assert.equal(await page.locator('#agent-view .design-brief-steps, #agent-view .flow-steps').count(), 0,
    'the phase steps belong to the brief, not to the conversation');
  await waitFor(
    () => sessions.some((s) => s.action === 'list'),
    'completed Design turn should refresh the session binding once',
    debugDetails,
  );
  const startsBeforeNewDesign = starts.length;
  const sessionsBeforeNewDesign = sessions.length;
  const designListIndex = sessions.findLastIndex((entry) => entry.action === 'list');
  holdNextNewSession = true;
  await page.locator('#btn-new-chat').click();
  await waitFor(
    () => sessions.slice(sessionsBeforeNewDesign).some((s) => s.action === 'new'),
    'new design session should wait behind the in-flight session refresh',
    debugDetails,
  );
  assert.ok(
    sessions.findIndex((entry, index) => index >= sessionsBeforeNewDesign && entry.action === 'new') > designListIndex,
    'session commands should preserve request order',
  );
  assert.equal(starts.length, startsBeforeNewDesign, 'new design in the active workspace should not restart the design runtime');
  await page.getByRole('heading', { name: /What should we design\?/ }).waitFor({ timeout: 5000 });
  await delay(1800);
  assert.equal(
    await page.evaluate(() => window.__designGeneratingMounts),
    0,
    'Design must not mount a separate generating screen (it renders the conversation)',
  );
  assert.equal(
    sessions.filter((s) => s.action === 'list').length,
    1,
    'the /list completion must not recursively schedule another session refresh',
  );
  assert.equal(await page.locator('#agent-view .gen').count(), 0,
    'Design should remain on the completed transcript while session metadata refreshes');
  const oldDesignSession = await page.evaluate(() => {
    const saved = JSON.parse(localStorage.getItem('ds4web.chats.v2') || '{}');
    return (saved.chats || []).find((chat) => chat.id === 'design-seed') || null;
  });
  assert.equal(oldDesignSession?.sessionSha, 'f1c7e2a9',
    'a split /list event must bind the session SHA to the conversation that requested it, not the newly active design');
  const designComposer = await page.locator('.composer').evaluate((node) => {
    const rect = node.getBoundingClientRect();
    const style = getComputedStyle(node);
    return {
      display: style.display,
      top: rect.top,
      bottom: rect.bottom,
      viewportHeight: innerHeight,
      agentScrollTop: document.querySelector('#agent-view')?.scrollTop || 0,
      agentTop: document.querySelector('#agent-view')?.getBoundingClientRect().top || 0,
      briefTop: document.querySelector('.design-brief')?.getBoundingClientRect().top || 0,
      bodyClass: document.body.className,
      placeholder: document.querySelector('#composer-input')?.getAttribute('placeholder') || '',
    };
  });
  assert.notEqual(designComposer.display, 'none', 'Design brief should keep the shared chat composer visible');
  assert.ok(designComposer.top >= 0 && designComposer.bottom <= designComposer.viewportHeight + 1,
    `Design composer must stay docked inside the viewport: ${JSON.stringify(designComposer)}`);
  assert.match(designComposer.placeholder, /Describe the screen, flow, audience and visual direction/,
    'Design composer should explain what can be sent');
  assert.equal(await page.locator('.design-brief-composer-slot > .composer').count(), 1,
    'Design should place the real shared chat directly below its intro');
  assert.equal(await page.getByRole('button', { name: /Open gallery/i }).count(), 0, 'Design brief should not require an Open gallery button');
  const cardName = (name) => page.locator('.dg-card .dg-name').filter({ hasText: new RegExp(`^${name}$`) });
  await cardName('Folio').waitFor({ timeout: 5000 });
  await cardName('Signal').waitFor({ timeout: 5000 });
  await page.waitForFunction(() => JSON.parse(localStorage.getItem('ds4web.settings.v2')).designSystem === '');
  assert.equal(await retirementNotice, true, 'retiring a saved style must show a visible notice');
  await page.locator('#dg-title', { hasText: 'Visual starting points' }).waitFor({ timeout: 5000 });
  const designOrder = await page.evaluate(() => ({
    composerBottom: document.querySelector('.design-brief-composer-slot > .composer')?.getBoundingClientRect().bottom || 0,
    galleryTop: document.querySelector('section.dg')?.getBoundingClientRect().top || 0,
  }));
  assert.ok(designOrder.composerBottom <= designOrder.galleryTop,
    `Design chat must precede Visual starting points: ${JSON.stringify(designOrder)}`);
  assert.equal(await page.locator('.design-brief-steps li[aria-current="step"]').textContent(), '1Brief',
    'the brief shows the design phases with Brief as the current step');

  // Families come from each pack's DESIGN.md category; counts follow the catalog.
  const familyCount = (family) => page.locator(`[data-dg-family="${family}"] span`).last().textContent();
  assert.equal(await familyCount('all'), String(designFixtureIds.length));
  await page.locator('[data-dg-family="landing"]').click();
  assert.deepEqual((await page.locator('.dg-card .dg-name').allTextContents()).sort(),
    ['Counter', 'Datasheet', 'Letter', 'Walkthrough'], 'the Landing pages family lists the landing systems');
  assert.equal(await familyCount('landing'), '4');
  await page.locator('[data-dg-family="all"]').click();
  await cardName('Folio').waitFor({ timeout: 5000 });

  // Specimens use the pack's own tokens.css, light and dark.
  const folioBackground = () => page.locator('.dg-card[data-design-system="folio"] .dg-spec').evaluate((node) => getComputedStyle(node).backgroundColor);
  await page.waitForFunction(() => getComputedStyle(document.querySelector('.dg-card[data-design-system="folio"] .dg-spec')).backgroundColor === 'rgb(243, 238, 228)',
    null, { timeout: 5000 });
  assert.equal(await page.locator('.dg-card[data-design-system="folio"] .dg-fonts').textContent(), 'Iowan Old Style · Charter');
  assert.match(await page.locator('.dg-card[data-design-system="folio"] .dg-for').textContent(), /^For Essays, research notes/);
  await page.locator('[data-dg-appearance="dark"]').click();
  await page.waitForFunction(() => getComputedStyle(document.querySelector('.dg-card[data-design-system="folio"] .dg-spec')).backgroundColor === 'rgb(27, 25, 21)',
    null, { timeout: 5000 });
  assert.equal(await page.locator('[data-dg-appearance="dark"]').getAttribute('aria-checked'), 'true');
  await page.locator('[data-dg-appearance="light"]').click();
  assert.equal(await folioBackground(), 'rgb(243, 238, 228)');

  const designSearch = page.getByLabel('Search design systems');
  await designSearch.fill('Signal');
  await cardName('Signal').first().waitFor({ timeout: 5000 });
  assert.equal(await cardName('Folio').count(), 0, 'Design gallery search should filter cards in place');
  await designSearch.fill('zzzz-no-system');
  await page.getByText('No systems match “zzzz-no-system”.').waitFor({ timeout: 5000 });
  await page.getByRole('button', { name: 'Clear search and filters' }).click();
  await cardName('Folio').first().waitFor({ timeout: 5000 });
  // Regression: every Agent poll with no visible turn used to put the caret
  // back in the composer, so a search typed across a poll landed in the prompt
  // instead. Barrier: two more polls are served while the caret is in the search.
  await designSearch.click();
  await page.keyboard.type('Fol');
  const pollsBefore = agentPollCount;
  for (const deadline = Date.now() + 10000; agentPollCount < pollsBefore + 3;) {
    assert.ok(Date.now() < deadline, 'the Agent view stopped polling');
    await new Promise((resolve) => setTimeout(resolve, 25));
  }
  const promptBeforeSearch = await page.locator('#composer-input').inputValue();
  await page.keyboard.type('io');
  assert.equal(await designSearch.evaluate((node) => document.activeElement === node), true, 'an idle poll keeps the caret in the search');
  assert.equal(await designSearch.inputValue(), 'Folio');
  assert.equal(await page.locator('#composer-input').inputValue(), promptBeforeSearch, 'search keystrokes never reach the prompt');
  await designSearch.fill('');
  let previousId = '';
  for(const id of additionalDesignIds) {
    const name=id[0].toUpperCase()+id.slice(1);
    await designSearch.fill(name);
    const card=page.locator(`.dg-card[data-design-system="${id}"]`);
    await card.getByRole('button',{name:'Use brief',exact:true}).click();
    await page.waitForFunction(id=>JSON.parse(localStorage.getItem('ds4web.settings.v2')).designSystem===id,id);
    const prompt = await page.locator('#composer-input').inputValue();
    assert.match(prompt,new RegExp('design_system\\("'+id+'"\\)'));
    if (previousId) assert.doesNotMatch(prompt, new RegExp('design_system\\("'+previousId+'"\\)'), 'a new brief replaces the previous one in place');
    assert.equal(await card.getByRole('button',{name:'Brief loaded',exact:true}).count(), 1);
    previousId = id;
  }
  await designSearch.fill('');

  // A card loads its brief into the shared composer, keeping what was typed,
  // shows the selection chip and offers to review the brief.
  await page.locator('#composer-input').fill('Keep my own words');
  await page.locator('.dg-card[data-design-system="folio"]').click();
  await page.waitForFunction(() => JSON.parse(localStorage.getItem('ds4web.settings.v2')).designSystem === 'folio');
  const withPreset = await page.locator('#composer-input').inputValue();
  assert.match(withPreset, /design_system\("folio"\)/);
  assert.ok(withPreset.endsWith('\n\nKeep my own words'), 'typed text is kept after the preset');
  await page.locator('.design-brief-chip', { hasText: 'Design system Folio' }).waitFor({ timeout: 5000 });
  assert.equal(await page.locator('.dg-card[data-design-system="folio"]').evaluate((node) => node.classList.contains('is-selected')), true);
  await page.locator('#dg-toast', { hasText: 'Folio brief loaded into the composer' }).waitFor({ timeout: 5000 });
  await page.locator('#agent-view').evaluate((node) => { node.scrollTop = node.scrollHeight; });
  await page.locator('#dg-toast').getByRole('button', { name: /Review brief/ }).click();
  await page.waitForFunction(() => document.querySelector('#agent-view').scrollTop === 0 &&
    document.activeElement === document.querySelector('#composer-input'), null, { timeout: 5000 });
  await page.locator('.design-brief-chip').getByRole('button', { name: 'Remove design system from the brief' }).click();
  assert.equal(await page.locator('#composer-input').inputValue(), 'Keep my own words', 'removing the system removes only its preset');
  await page.waitForFunction(() => JSON.parse(localStorage.getItem('ds4web.settings.v2')).designSystem === '');
  assert.equal(await page.locator('.design-brief-chip').count(), 0);
  assert.equal(await page.locator('#design-gallery-dialog').evaluate((dialog) => !!dialog.open), false,
    'Design gallery should render inline rather than opening a modal');
  assert.equal(await page.locator('#design-preview-dialog').evaluate((dialog) => !!dialog.open), false);

  assert.equal(typeof releaseHeldNewSession, 'function',
    'the held Design /new must still be unsettled when the first prompt is sent');
  const queuedPrompt = 'Design prompt queued behind fresh context';
  const queuedSent = () => sends.some((entry) => entry.body?.displayPrompt === queuedPrompt);
  await page.locator('#composer-input').fill(queuedPrompt);
  await page.locator('#btn-send').click();
  // Barrier: the page shows this notice only from the send that is waiting
  // behind the unsettled session command, so the decision has been taken.
  await page.locator('#toasts .toast', {
    hasText: 'Preparing the fresh Design context; your prompt will start automatically.',
  }).waitFor({ timeout: 5000 }).catch(() => assert.fail(
    `the first Design prompt was not queued behind the unsettled /new (sent: ${queuedSent()})`));
  assert.equal(queuedSent(), false, 'the first Design prompt must not race a fresh-session context prefill');
  releaseHeldNewSession();
  await waitFor(queuedSent, 'the queued Design prompt should start automatically after /new settles', debugDetails);
  assert.deepEqual(
    sends.filter((entry) => entry.body?.displayPrompt === queuedPrompt).map((entry) => [entry.mode, entry.newSessionHeld]),
    [['design', false]],
    'the queued Design prompt is sent once, and only after /new settled');
  await page.waitForFunction(() => document.querySelector('#btn-stop')?.hidden === true, null, { timeout: 5000 });
  failNextAgentSend = true;
  await page.locator('#composer-input').fill('Trigger send failure');
  await page.locator('#btn-send').click();
  await page.getByText(/Design send failed: agent\/design runtime is not active/).waitFor({ timeout: 5000 });

  // Full-screen artifact selection: keep the generated page interactive and
  // sandboxed, select one exact DOM target, place the comment beside it and
  // send bounded structured evidence without leaking it into the user bubble.
  designAnnotationFixture = true;
  // A /list refresh can be in flight here. Emit the proposal at a line
  // boundary: the check and the write run without yielding to its timers.
  await waitFor(() => !splitSessionFrameOpen, 'the split /list frame was never completed', debugDetails);
  agentPollText += '\x1e' + JSON.stringify({
    type: 'proposal',
    directions: [{
      entry: 'landing.html', tag: 'A', name: 'Annotation fixture',
      desc: 'A generated landing page ready for visual refinement.',
    }],
  }) + '\n';
  const fixtureCard = page.locator('.pd-card').filter({ hasText: 'Annotation fixture' });
  await fixtureCard.waitFor({ timeout: 5000 });
  await fixtureCard.locator('.pd-frame-wrap').click();
  await page.locator('#ws-fs').waitFor({ state: 'visible', timeout: 5000 });
  await page.waitForFunction(() => {
    const button = document.querySelector('[data-fs="select"]');
    return button && !button.disabled;
  }, null, { timeout: 5000 });
  const fullscreenFrame = page.locator('#ws-fs .fs-frame');
  assert.equal(await fullscreenFrame.getAttribute('sandbox'), 'allow-scripts',
    'annotated previews must remain opaque and must never gain allow-same-origin');
  const fixtureFrame = page.frameLocator('#ws-fs .fs-frame');
  const heroTarget = fixtureFrame.locator('#hero-copy');
  await heroTarget.waitFor({ timeout: 5000 });
  assert.equal(await fixtureFrame.locator('html').getAttribute('data-fixture-script'), 'ran',
    'annotation instrumentation must preserve the generated page scripts');
  assert.equal(await heroTarget.evaluate((node) => getComputedStyle(node).color), 'rgb(12, 74, 110)',
    'annotation instrumentation must preserve project-relative stylesheets');

  await page.getByRole('button', { name: /Select to edit/ }).click();
  assert.equal(await page.locator('[data-fs="select"]').getAttribute('aria-pressed'), 'true');
  await heroTarget.click({ position: { x: 8, y: 8 } });
  const annotationCard = page.getByRole('form', { name: 'Visual edit comment' });
  await annotationCard.waitFor({ state: 'visible', timeout: 5000 });
  await page.getByText('Selected <section>', { exact: true }).waitFor({ timeout: 5000 });
  assert.equal(await page.locator('.fs-annotation__selector').textContent(), '#hero-copy',
    'the comment card should identify the exact selected DOM target');
  const targetBox = await heroTarget.boundingBox();
  const commentBox = await annotationCard.boundingBox();
  assert.ok(targetBox && commentBox && commentBox.y >= targetBox.y + targetBox.height,
    `the visual-edit comment should appear below the selected area: ${JSON.stringify({ targetBox, commentBox })}`);
  assert.equal(await page.locator('.fs-annotation__type option').filter({ hasText: 'Video' }).count(), 1,
    'the visual edit should offer a video request type');
  await page.locator('.fs-annotation__type').selectOption('image');
  const visualInstruction = 'Replace this copy block with a product illustration and keep the same footprint.';
  await page.getByLabel('Describe the visual change').fill(visualInstruction);
  await page.getByRole('button', { name: 'Send to Design' }).click();
  await page.locator('#ws-fs').waitFor({ state: 'hidden', timeout: 5000 });
  await waitFor(
    () => sends.some((entry) =>
      entry.mode === 'design' &&
      entry.body?.displayPrompt === `Visual edit · landing.html · Image\n${visualInstruction}` &&
      /\[DESIGN_SELECTION_JSON\]/.test(entry.body?.prompt || '') &&
      /"entry":"landing\.html"/.test(entry.body?.prompt || '') &&
      /"changeType":"image"/.test(entry.body?.prompt || '') &&
      /"selector":"#hero-copy"/.test(entry.body?.prompt || '') &&
      /inspect_layout/.test(entry.body?.prompt || '') &&
      /see_page/.test(entry.body?.prompt || '')),
    'the visual annotation should reach Design as bounded target evidence',
    debugDetails,
  );
  const visibleVisualPrompt = sends.findLast((entry) => /Visual edit · landing\.html/.test(entry.body?.displayPrompt || ''));
  assert.doesNotMatch(visibleVisualPrompt?.body?.displayPrompt || '', /DESIGN_SELECTION_JSON|outerHTML|"rect"/,
    'internal selector metadata must stay out of the visible user message');

  // Reopening a completed Design conversation must reconstruct and reopen its
  // canvas from workspace files. This fixture intentionally omits the new
  // designArtifactEntry field to exercise migration of already-saved chats.
  await page.evaluate(() => {
    const now = Date.now();
    const settings = JSON.parse(localStorage.getItem('ds4web.settings.v2') || '{}');
    settings.workdirs = { ...(settings.workdirs || {}), design: '/tmp/dstudio-ui-design' };
    sessionStorage.setItem('dstudio-ui-preserve-storage', '1');
    localStorage.setItem('ds4web.settings.v2', JSON.stringify(settings));
    localStorage.setItem('ds4web.chats.v2', JSON.stringify({
      v: 2,
      deleted: [],
      chats: [{
        id: 'legacy-design-canvas', mode: 'design', title: 'Legacy completed design',
        createdAt: now - 1000, updatedAt: now, messages: [], sessionSha: 'f1c7e2a9',
        transcript: '\u0001USER\u0002Build the landing page\u0001ENDUSER\u0002\nRefined landing.html and verified every breakpoint.\n',
      }],
    }));
    localStorage.setItem('ds4web.active.v2', JSON.stringify({
      v: 2, ids: { chat: null, agent: null, cowork: null, design: 'legacy-design-canvas', roadmap: null },
    }));
  });
  await page.reload({ waitUntil: 'domcontentloaded' });
  await page.locator('#ws-canvas').waitFor({ state: 'visible', timeout: 5000 });
  await page.locator('.cv-board[data-name="landing.html"]').waitFor({ state: 'visible', timeout: 5000 });
  assert.equal(
    await page.locator('.cv-board[data-name="landing.html"]').evaluate((node) => node.classList.contains('sel')),
    true,
    'the restored canvas should select the artifact owned by the reopened chat',
  );
  await page.waitForFunction(() => {
    const saved = JSON.parse(localStorage.getItem('ds4web.chats.v2') || '{}');
    return saved.chats?.find((chat) => chat.id === 'legacy-design-canvas')?.designArtifactEntry === 'landing.html';
  }, null, { timeout: 5000 });

  // A saved notice is conversation-owned even when no KV session can be
  // reattached. Exercise actual reopen rendering, in both application themes,
  // without inventing a live binding for the earlier stale Design seed.
  designAnnotationFixture = false;
  fs.mkdirSync('tests/.artifacts/agent-notice-visibility', {recursive: true});
  const noticeArtifacts = fs.mkdtempSync(`tests/.artifacts/agent-notice-visibility/${browserKind}-`);
  for (const theme of ['light', 'dark']) {
    await page.evaluate(theme => {
      const settings = JSON.parse(localStorage.getItem('ds4web.settings.v2'));
      settings.theme = theme;
      localStorage.setItem('ds4web.settings.v2', JSON.stringify(settings));
      const now = Date.now();
      localStorage.setItem('ds4web.chats.v2', JSON.stringify({ v: 2, deleted: [], chats: [{
        id: 'notice-only-design', mode: 'design', title: 'Interrupted Design',
        createdAt: now, updatedAt: now, messages: [],
        transcript: '\x1e' + JSON.stringify({type: 'runtime_notice', text: 'Stopped by user'}) + '\n',
      }] }));
      localStorage.setItem('ds4web.active.v2', JSON.stringify({v: 2, ids: {design: 'notice-only-design'}}));
    }, theme);
    await page.reload({waitUntil: 'domcontentloaded'});
    await page.locator('#agent-view .seg--sys').filter({hasText: /^Stopped by user$/}).waitFor({timeout: 5000});
    assert.equal(await page.locator('.seg--text').filter({hasText: 'Stopped by user'}).count(), 0);
    assert.equal(await page.getByText(/runtime_notice/).count(), 0);
    assert.equal(await page.getByRole('heading', {name: /What should we design\?/}).count(), 0,
      'A notice-only conversation is not an empty Design gallery');
    assert.equal(await page.locator('#composer-input').isEnabled(), true);
    // Playwright's visibility check accepts zero opacity. Wait for the real
    // entrance animation to finish before treating a screenshot as evidence.
    await page.waitForFunction(() => {
      const nodes = [document.querySelector('#agent-view'), document.querySelector('#composer-form')];
      return nodes.every(node => node && Number(getComputedStyle(node).opacity) === 1 &&
        node.getAnimations().every(animation => animation.playState !== 'running' && animation.playState !== 'pending'));
    }, null, {timeout: 5000});
    const layout = await page.evaluate(() => {
      const box = selector => {
        const node = document.querySelector(selector), r = node?.getBoundingClientRect();
        return r ? {top: r.top, bottom: r.bottom, width: r.width, height: r.height,
          display: getComputedStyle(node).display, scrollTop: node.scrollTop,
          color: getComputedStyle(node).color, background: getComputedStyle(node).backgroundColor} : null;
      };
      return {viewport: {height: innerHeight, width: innerWidth}, bodyClass: document.body.className,
        notice: box('#agent-view .seg--sys'), view: box('#agent-view'), composer: box('.composer')};
    });
    fs.writeFileSync(`${noticeArtifacts}/${theme}.json`, JSON.stringify(layout, null, 2) + '\n');
    await page.screenshot({path: `${noticeArtifacts}/${theme}.png`, fullPage: true});
    assert(layout.notice.top >= Math.max(0, layout.view.top) &&
      layout.notice.bottom <= Math.min(layout.viewport.height, layout.view.bottom),
      `The ${theme} service notice is clipped or outside its visible pane: ${JSON.stringify(layout)}`);
    const luminance = color => {
      const channels = color.match(/[\d.]+/g)?.map(Number);
      assert(channels && channels.length >= 3 && (channels.length < 4 || channels[3] === 1), 'Use the actual opaque painted background');
      const linear = channels.slice(0, 3).map(value => value / 255).map(value =>
        value <= 0.04045 ? value / 12.92 : ((value + 0.055) / 1.055) ** 2.4);
      return linear[0] * 0.2126 + linear[1] * 0.7152 + linear[2] * 0.0722;
    };
    const fg = luminance(layout.notice.color), bg = luminance(layout.notice.background);
    const contrast = (Math.max(fg, bg) + 0.05) / (Math.min(fg, bg) + 0.05);
    assert(contrast >= 4.5, `Unreadable ${theme} service feedback: ${contrast.toFixed(2)}:1`);
  }
  fs.writeFileSync(`${noticeArtifacts}/result.json`, JSON.stringify({passed: true, browser: browserKind,
    scope: 'Simulated engine; real notice-only Design reopen, viewport visibility and settled screenshots',
    themes: ['light', 'dark']}, null, 2) + '\n');

  assert.ok(starts.some((s) => s.mode === 'agent'), 'agent tab should start the agent runtime');
  assert.ok(starts.some((s) => s.mode === 'cowork'), 'cowork tab should start the cowork runtime');
  assert.ok(starts.some((s) => s.mode === 'design'), 'design tab should start the design runtime');
  console.log('ui_agent_design_playwright_test: ok');
} catch (error) {
  fs.mkdirSync('tests/.artifacts/agent-design-browser', { recursive: true });
  const dir = fs.mkdtempSync(`tests/.artifacts/agent-design-browser/${browserKind}-`);
  const view = await page?.evaluate(() => ({
    bodyClass: document.body.className,
    activeElement: document.activeElement?.outerHTML.slice(0, 1000),
    search: [...document.querySelectorAll('[aria-label="Search design systems"]')]
      .map(node => ({ value: node.value, connected: node.isConnected })),
    cards: [...document.querySelectorAll('.dg-card .dg-name')].map(node => node.textContent),
  })).catch(() => null);
  fs.writeFileSync(path.join(dir, 'failure.json'), JSON.stringify({
    scope: 'Real browser, simulated runtimes', browserKind, error: String(error.stack),
    view, pageErrors: pageErrors.slice(-100), starts, sessions,
  }, null, 2) + '\n');
  await page?.screenshot({ path: path.join(dir, 'failure.png'), fullPage: true }).catch(() => {});
  console.log(`Agent/Design failure evidence: ${dir}`);
  throw error;
} finally {
  await browser.close().catch(() => {});
  server.close();
}
