// Two complete production pages, actual client mirror uploads and host polling.
// The native engine replies and mirror catalog are SIMULATED; no inference.
import assert from 'node:assert/strict';
import path from 'node:path';
import {chromium, webkit} from 'playwright';
import {uiMockServer, jsonReply, requestBody, seedUi} from '../support/ui_mock_server.mjs';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';

const browserName = process.env.DSTUDIO_TEST_BROWSER || 'webkit';
const run = artifactRunDir('ui-lan-mirror-presentation');
const report = {browser: browserName, scope: 'Production client and host UI; simulated engine and mirror catalog, no model', cases: []};
const ev = value => '\x1e' + JSON.stringify(value) + '\n';
const user = value => `\x01USER\x02${value}\x01ENDUSER\x02\n`;
const initial = user('Keep my work and fix the parser.') + 'Check **line endings** before changing the file.\n' + ev({type: 'reasoning_end'}) +
  ev({type: 'tool_call', name: 'edit', input: {path: 'src/parser.py', old: 'raw.split("\\n\\n")', new: 'raw.splitlines()'}}) +
  ev({type: 'tool_result', name: 'edit', output: 'Updated src/parser.py; prior content retained.'}) +
  ev({type: 'tool_call', name: 'bash', input: {command: 'python3 -m unittest tests.test_parser'}}) +
  ev({type: 'tool_result', name: 'bash', output: 'Ran 3 tests\nOK', exit_code: 0}) +
  ev({type: 'runtime_notice', text: 'LAN connection recovered; continuing the same turn.'}) +
  ev({type: 'todos', todos: [{text: 'Keep earlier files', status: 'completed'}, {text: 'Verify recovery', status: 'completed'}]}) +
  '## Verified result\n\n- Preserved **earlier work**.\n- Checked `CRLF` and `LF`.\n\n| Input | Result |\n| --- | --- |\n| CRLF | pass |\n\n```python\nprint("é 🦊")\n```\n';
let raw = initial, working = false, revision = 0, snapshot = null;
const assembling = new Map();
const uploads = [], hostActions = [];
const status = (host = false) => ({mode: host ? 'server' : 'agent', running: true, ready: true, loadPct: 100,
  agentWorking: !host && working, agentSessionWorking: false, lan: host,
  stage: 'Ready (simulated)', ds4dirOk: true, webdirOk: true, workdir: host ? '/host/unrelated' : '/client/project',
  config: {ctx: 65536, power: 100}, variant: 'flash', variants: {flash: true}});
const host = await uiMockServer(async (req, res, url) => {
  res.setHeader('Access-Control-Allow-Origin', req.headers.origin || '*');
  res.setHeader('Access-Control-Allow-Headers', 'Content-Type, X-Requested-With');
  if (req.method === 'OPTIONS') {res.writeHead(204); res.end(); return true;}
  if (url.pathname === '/api/status') {jsonReply(res, status(true)); return true;}
  if (url.pathname === '/api/lan-health') {jsonReply(res, {ok: true, app: 'DStudio', ready: true, running: true, lan: true}); return true;}
  if (url.pathname === '/api/lan-client/chats') {
    if (req.method === 'POST') {
      if (url.searchParams.has('part')) {
        const id = url.searchParams.get('part'), offset = Number(url.searchParams.get('offset')), total = Number(url.searchParams.get('total'));
        const chunks = []; for await (const chunk of req) chunks.push(chunk); const bytes = Buffer.concat(chunks);
        let transfer = assembling.get(id);
        if (!transfer) {transfer = {bytes: Buffer.alloc(total), have: 0}; assembling.set(id, transfer);}
        assert.equal(offset, transfer.have); bytes.copy(transfer.bytes, offset); transfer.have += bytes.length;
        if (transfer.have === total) {snapshot = JSON.parse(transfer.bytes.toString('utf8')); uploads.push(structuredClone(snapshot)); revision++;}
        jsonReply(res, {ok: true, protocol: 1, next: transfer.have, complete: transfer.have === total, rev: revision});
      } else {snapshot = await requestBody(req); uploads.push(structuredClone(snapshot)); revision++; jsonReply(res, {ok: true});}
    }
    else jsonReply(res, {ok: true, rev: revision, clients: snapshot ? [snapshot] : []});
    return true;
  }
  if (/^\/api\/(?:agent\/|design\/|start$|stop$)/.test(url.pathname)) hostActions.push(url.pathname);
  return false;
});
const client = await uiMockServer(async (req, res, url) => {
  if (url.pathname === '/api/status') {jsonReply(res, status()); return true;}
  if (url.pathname === '/api/agent/poll') {
    const since = Number(url.searchParams.get('since')) || 0, bytes = Buffer.from(raw);
    jsonReply(res, {base: 0, len: bytes.length, text: bytes.subarray(since).toString('utf8'), working,
      sessionWorking: false, ready: true, loadPct: 100}); return true;
  }
  if (url.pathname === '/api/agent/stream') {jsonReply(res, {error: 'Use fixture polling'}, 404); return true;}
  if (url.pathname === '/api/agent/steer/status') {jsonReply(res, {ok: true, open: working, inputs: []}); return true;}
  if (url.pathname === '/api/agent/send') {jsonReply(res, {ok: true, from: Buffer.byteLength(raw), at: Buffer.byteLength(raw)}); return true;}
  return false;
});
let browser, source, mirror;
async function check(name, fn) {
  const row = {name}; report.cases.push(row);
  try {await fn(); row.status = 'PASS';}
  catch (error) {row.status = 'FAIL'; row.error = error.stack; throw error;}
  finally {writeArtifact(run, 'results.json', report); console.log(row.status, browserName, name);}
}
// Compare the actual produced DOM, computed typography and element geometry.
// Buttons remain visible on the host; controls that act on client files stay
// read-only. Elapsed badges are normalized because the two pages have clocks.
async function presentation(page) {
  return page.locator('#agent-view .agent-inner').evaluate(root => {
    // The client's live IDE button opens its own files; the host has none.
    const ide = root.querySelector('.agent-working__ide');
    const walk = node => {
      if (node.nodeType === 3) return node.textContent;
      if (node.nodeType !== 1 || node === ide) return null;
      const style = getComputedStyle(node), box = node.getBoundingClientRect();
      const elapsed = node.matches('.agent-elapsed--live, .agent-response-status.is-live');
      return {tag: node.tagName, cls: node.className, text: elapsed ? '<elapsed>' : undefined,
        children: elapsed ? [] : [...node.childNodes].map(walk).filter(x => x !== null),
        font: [style.fontFamily, style.fontSize, style.fontWeight, style.lineHeight],
        width: elapsed ? '<clock-dependent>' : Math.round(box.width * 10) / 10,
        height: Math.round(box.height * 10) / 10};
    };
    if (ide) ide.hidden = true;
    try { return walk(root); } finally { if (ide) ide.hidden = false; }
  });
}
async function sameView(name) {
  await source.locator('#agent-view').screenshot({path: path.join(run, `${name}-client.png`)});
  await mirror.locator('#agent-view').screenshot({path: path.join(run, `${name}-server.png`)});
  assert.deepEqual(await presentation(mirror), await presentation(source));
  assert.equal(await mirror.locator('#pipe-head-path').textContent(), await source.locator('#pipe-head-path').textContent());
}
try {
  browser = await ({chromium, webkit})[browserName].launch({headless: true});
  source = await browser.newPage({viewport: {width: 1280, height: 900}});
  mirror = await browser.newPage({viewport: {width: 1280, height: 900}});
  source.setDefaultTimeout(15000); mirror.setDefaultTimeout(15000);
  const now = Date.now();
  const clientEvidence = await seedUi(source, client.origin, {settings: {lanClientHost: host.origin,
    lanClientId: 'visual-client', lanClientName: 'Colleague', workdirs: {agent: '/client/project'}, skillByMode: {agent: 'auto'}},
    chats: [{id: 'retained-work', mode: 'agent', title: 'Retained work', createdAt: now, updatedAt: now,
      messages: [], transcript: initial, sessionSha: '1234abcd', engineLen: Buffer.byteLength(initial), bufRun: 0,
      turnElapsed: {'1': 12000}, workdir: '/client/project'},
      ...['cowork', 'design'].map(mode => ({id: `saved-${mode}`, mode, title: `Saved ${mode}`,
        createdAt: now - 100, updatedAt: now - 100, messages: [], transcript: initial, workdir: `/client/${mode}`})),
      {id: 'saved-chat', mode: 'chat', title: 'Saved chat', createdAt: now - 100, updatedAt: now - 100,
        messages: [{id: 'chat-answer', role: 'assistant', content: 'An ordinary **chat** message.'}]}]});
  // The client is explicitly configured to publish to this second fixture
  // origin. Child frames do not receive storage initialization.
  await source.route(`${host.origin}/**`, route => route.continue());
  const hostEvidence = await seedUi(mirror, host.origin, {settings: {lanEnabled: true}, chats: []});
  await source.goto(client.origin); await mirror.goto(host.origin);
  await check('the host renders the identical Agent transcript, typography and layout', async () => {
    await source.locator('.agent-response-head').waitFor();
    await mirror.locator('.agent-response-head').waitFor();
    await sameView('completed');
    for (const selector of ['.agent-thought', '.diffcard', '.agent-workstream', '.todos-card'])
      assert.ok(await mirror.locator(selector).count() > 0, `Rendered ${selector}`);
    assert.match(await mirror.locator('.agent-inner').innerText(), /Verified result/);
    assert.equal(await mirror.locator('#messages').isVisible(), false);
    assert.equal(await mirror.locator('#tab-server').getAttribute('aria-selected'), 'true');
    assert.equal(snapshot.chats[0].transcript, initial);
  });
  await check('live pending tools and working status update without reopening the mirrored conversation', async () => {
    raw += user('Continue with the saved files.') + 'Inspect the existing code.\n' + ev({type: 'reasoning_end'}) +
      ev({type: 'tool_call', name: 'write', input: {path: 'new.py', content: 'print("retained")\n'}});
    working = true;
    await source.locator('.agent-response-status.is-live').waitFor();
    await mirror.locator('.agent-response-status.is-live').waitFor();
    await sameView('working');
    await source.locator('.agent-working__ide').waitFor();
    assert.equal(await mirror.locator('.agent-working__ide').count(), 0, 'the host cannot open the files of its client');
    assert.equal(snapshot.chats[0].clientView.working, true);
    assert.equal(await mirror.locator('#composer-input').isDisabled(), true);
    assert.equal(await mirror.locator('#btn-send').isDisabled(), true);
    assert.equal(await mirror.locator('#btn-stop').isVisible(), false);
    for (const selector of ['#cbar-gear', '#think-level'])
      assert.equal(await mirror.locator(selector).isDisabled(), true);
    for (const selector of ['#cbar-model', '#cbar-think'])
      assert.equal(await mirror.locator(selector).evaluate(node => node.inert), true);
  });
  await check('selecting mirrored modes keeps the combined sidebar and uses their native renderer', async () => {
    for (const mode of ['cowork', 'design']) {
      await mirror.locator(`.chat-item[data-id="lan:visual-client:saved-${mode}"]`).click();
      assert.equal(await mirror.locator('.agent-response-name').first().textContent(), mode === 'cowork' ? 'Cowork' : 'Design');
      assert.equal(await mirror.locator('#pipe-head-path').getAttribute('title'), `/client/${mode}`);
      assert.equal(await mirror.locator('.chat-item').count(), 4);
      assert.equal(await mirror.locator('#composer-input').isDisabled(), true);
    }
    await mirror.locator('.chat-item[data-id="lan:visual-client:saved-chat"]').click();
    await mirror.locator('#messages').waitFor({state: 'visible'});
    assert.match(await mirror.locator('#messages').innerText(), /An ordinary chat message/);
    await mirror.locator('.chat-item[data-id="lan:visual-client:retained-work"]').click();
    await mirror.locator('.agent-response-status.is-live').waitFor();
    await sameView('reopened');
  });
  await check('terminal errors preserve the timeline and display the same failed receipt', async () => {
    raw += ev({type: 'tool_result', name: 'write', output: 'Wrote new.py; committed before disconnect.'}) +
      ev({type: 'status', state: 'error', error: 'LAN connection lost'}) + 'Remote model request failed: LAN connection lost\n';
    working = false;
    await source.getByText('failed', {exact: true}).waitFor();
    await mirror.getByText('failed', {exact: true}).waitFor();
    await sameView('failed');
    assert.ok(snapshot.chats[0].transcript.startsWith(initial));
    assert.ok(uploads.every(s => s.chats[0].transcript.startsWith(initial)));
  });
  await check('host supervision never drives a local engine or writes a client workspace', async () => {
    await mirror.locator('.thinking summary').first().click();
    assert.equal(await mirror.locator('.thinking').first().getAttribute('open'), '');
    assert.deepEqual(hostActions, []);
    assert.deepEqual(host.storeSnapshot().data?.chats || [], []);
    assert.deepEqual(clientEvidence.errors, []); assert.deepEqual(hostEvidence.errors, []);
    assert.deepEqual(clientEvidence.external, []); assert.deepEqual(hostEvidence.external, []);
    writeArtifact(run, 'requests.json', {client: client.requests, host: host.requests, uploads: uploads.length});
  });
} catch (error) {
  report.error = error.stack; process.exitCode = 1; console.error(error);
  for (const [page, name] of [[source, 'client'], [mirror, 'server']]) {
    await page?.screenshot({path: path.join(run, `${name}-failure.png`)}).catch(() => {});
    if (page && !page.isClosed()) writeArtifact(run, `${name}-dom.txt`, await page.content().catch(() => 'Unavailable'));
  }
} finally {
  await browser?.close(); host.close(); client.close();
  writeArtifact(run, 'results.json', report); console.log('Evidence:', run);
}
