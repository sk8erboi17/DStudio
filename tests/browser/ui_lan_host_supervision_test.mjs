// What the person at the LAN host sees while clients work: three complete
// production pages (one host, an Agent client, a Chat client) with real mirror
// uploads and host polling. Engine replies and the mirror catalog are
// SIMULATED; no model runs.
import assert from 'node:assert/strict';
import path from 'node:path';
import {chromium, webkit} from 'playwright';
import {uiMockServer, jsonReply, requestBody, seedUi, sseDelta, sseDone} from '../support/ui_mock_server.mjs';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';

const browserName = process.env.DSTUDIO_TEST_BROWSER || 'webkit';
const run = artifactRunDir('ui-lan-host-supervision');
const report = {browser: browserName, scope: 'Production host and client UI; simulated engine and mirror catalog, no model', cases: []};
const ev = value => '\x1e' + JSON.stringify(value) + '\n';
const user = value => `\x01USER\x02${value}\x01ENDUSER\x02\n`;
const step = n => `Step ${n} looks at the next module.\n\n` + ev({type: 'reasoning_end'}) +
  ev({type: 'tool_call', name: 'bash', input: {command: `python3 check_${n}.py`}}) +
  ev({type: 'tool_result', name: 'bash', output: `module ${n} passed`, exit_code: 0}) +
  `### Module ${n}\n\n- The parser keeps its line endings.\n- The importer keeps its records.\n\n`;
const steps = (from, to) => Array.from({length: to - from + 1}, (_, i) => step(from + i)).join('');

const TITLE = 'Fix CRLF in the parser';
const initial = user('Fix the parser.') + steps(1, 6);
let raw = initial, working = false, applied = [], steered = [], lanOn = true, hold = null, chatStream = null, revision = 0;
const catalog = new Map(), assembling = new Map(), hostActions = [];

const host = await uiMockServer(async (req, res, url) => {
  res.setHeader('Access-Control-Allow-Origin', req.headers.origin || '*');
  res.setHeader('Access-Control-Allow-Headers', 'Content-Type, X-Requested-With, Authorization');
  if (req.method === 'OPTIONS') {res.writeHead(204); res.end(); return true;}
  if (url.pathname === '/api/status') {
    jsonReply(res, {mode: 'server', running: true, ready: true, loadPct: 100, lan: lanOn, agentWorking: false,
      stage: 'Ready (simulated)', ds4dirOk: true, webdirOk: true, workdir: '/host/unrelated',
      config: {ctx: 65536, power: 100}, variant: 'flash', variants: {flash: true}}); return true;
  }
  if (url.pathname === '/api/lan-health') {jsonReply(res, {ok: true, app: 'DStudio', ready: true, running: true, lan: true}); return true;}
  if (url.pathname === '/v1/chat/completions') {
    await requestBody(req);
    res.writeHead(200, {'content-type': 'text/event-stream'});
    sseDelta(res, 'A partial answer'); chatStream = res; return true;
  }
  if (url.pathname === '/api/lan-client/chats') {
    const publish = snapshot => {catalog.set(snapshot.clientId, snapshot); revision++;};
    if (req.method !== 'POST') jsonReply(res, {ok: true, rev: revision, clients: [...catalog.values()]});
    else if (url.searchParams.has('part')) {
      const id = url.searchParams.get('part'), total = Number(url.searchParams.get('total')), chunks = [];
      for await (const chunk of req) chunks.push(chunk);
      const bytes = Buffer.concat([assembling.get(id) || Buffer.alloc(0), ...chunks]);
      assembling.set(id, bytes);
      if (bytes.length === total) publish(JSON.parse(bytes.toString('utf8')));
      jsonReply(res, {ok: true, protocol: 1, next: bytes.length, complete: bytes.length === total, rev: revision});
    } else {publish(await requestBody(req)); jsonReply(res, {ok: true});}
    return true;
  }
  if (/^\/api\/(?:agent\/|design\/|start$|stop$)/.test(url.pathname)) hostActions.push(url.pathname);
  return false;
});
const agentClient = await uiMockServer(async (req, res, url) => {
  if (url.pathname === '/api/status') {
    jsonReply(res, {mode: 'agent', running: true, ready: true, loadPct: 100, agentWorking: working, agentSessionWorking: false,
      stage: 'Ready (simulated)', ds4dirOk: true, webdirOk: true, workdir: '/client/project', lan: false,
      config: {ctx: 65536, power: 100}, variant: 'flash', variants: {flash: true}}); return true;
  }
  if (url.pathname === '/api/agent/poll') {
    const bytes = Buffer.from(raw), since = Number(url.searchParams.get('since')) || 0;
    jsonReply(res, {base: 0, len: bytes.length, text: bytes.subarray(since).toString('utf8'), working,
      sessionWorking: false, ready: true, loadPct: 100}); return true;
  }
  if (url.pathname === '/api/agent/stream') {jsonReply(res, {error: 'Use fixture polling'}, 404); return true;}
  const receipt = () => ({ok: true, open: working, turnId: '7',
    inputs: steered.map(id => ({id, state: applied.includes(id) ? 'applied' : 'pending'}))});
  if (url.pathname === '/api/agent/steer') {steered.push((await requestBody(req)).inputId); jsonReply(res, receipt()); return true;}
  if (url.pathname === '/api/agent/steer/status') {jsonReply(res, receipt()); return true;}
  if (url.pathname === '/api/agent/send') {
    const body = await requestBody(req), at = Buffer.byteLength(raw);
    // A prompt waits here while the runtime is still loading.
    if (!body.prompt.startsWith('/')) await new Promise(resolve => {hold = resolve;});
    jsonReply(res, {ok: true, from: at, at}); return true;
  }
  return false;
});
const chatClient = await uiMockServer();

let browser, agent, chat, mirror;
async function check(name, fn) {
  const row = {name}; report.cases.push(row);
  try {await fn(); row.status = 'PASS';}
  catch (error) {row.status = 'FAIL'; row.error = error.stack; throw error;}
  finally {writeArtifact(run, 'results.json', report); console.log(row.status, browserName, name);}
}
async function until(read, accept, what) {
  let value;
  for (const end = Date.now() + 20000; Date.now() < end;) {
    value = await read();
    if (accept(value)) return value;
    await new Promise(resolve => setTimeout(resolve, 100));
  }
  assert.fail(`${what}; last value: ${JSON.stringify(value)}`);
}
const row = id => mirror.locator(`.chat-item[data-id="lan:${id}"]`);
const scroll = () => mirror.locator('#agent-view').evaluate(node => ({top: node.scrollTop, gap: node.scrollHeight - node.clientHeight - node.scrollTop, height: node.scrollHeight}));
const shot = name => mirror.screenshot({path: path.join(run, `${name}.png`)});
try {
  browser = await ({chromium, webkit})[browserName].launch({headless: true});
  const open = () => browser.newPage({viewport: {width: 1280, height: 832}});
  [agent, chat, mirror] = [await open(), await open(), await open()];
  for (const page of [agent, chat, mirror]) page.setDefaultTimeout(20000);
  await mirror.clock.install();
  const now = Date.now();
  const lan = (id, name) => ({lanClientHost: host.origin, lanClientId: id, lanClientName: name});
  const evidence = [
    await seedUi(agent, agentClient.origin, {settings: {...lan('agent-client', 'Colleague laptop in the lab'), workdirs: {agent: '/client/project'}, skillByMode: {agent: 'auto'}},
      chats: [{id: 'work', mode: 'agent', title: TITLE, createdAt: now, updatedAt: now, messages: [], transcript: initial,
        sessionSha: '1234abcd', engineLen: Buffer.byteLength(initial), bufRun: 0, turnElapsed: {'1': 12000}, workdir: '/client/project'}]}),
    await seedUi(chat, chatClient.origin, {settings: lan('chat-client', 'Front desk'),
      chats: [{id: 'question', mode: 'chat', title: 'Opening hours', createdAt: now - 1000, updatedAt: now - 1000,
        messages: [{id: 'q1', role: 'user', content: 'When do we open?'}, {id: 'a1', role: 'assistant', content: 'At nine.'}]}]}),
    await seedUi(mirror, host.origin, {settings: {lanEnabled: true},
      chats: [{id: 'own', mode: 'chat', title: 'My own chat', createdAt: now, updatedAt: now, messages: [{id: 'o1', role: 'user', content: 'Written on this computer'}]}]}),
  ];
  for (const page of [agent, chat]) await page.route(`${host.origin}/**`, route => route.continue());
  for (const [page, server] of [[agent, agentClient], [chat, chatClient], [mirror, host]]) await page.goto(server.origin);
  await row('agent-client:work').waitFor(); await row('chat-client:question').waitFor();
  await row('agent-client:work').click();
  await mirror.locator('.agent-response-head').first().waitFor();

  await check('every row shows its conversation title in full, with the client and mode below it', async () => {
    for (const [id, title, owner] of [['agent-client:work', TITLE, 'Agent · Colleague laptop in the lab'], ['chat-client:question', 'Opening hours', 'Chat · Front desk']]) {
      const heading = row(id).locator('.chat-item__title');
      assert.equal(await heading.textContent(), title);
      assert.ok(await heading.evaluate(node => node.scrollWidth <= node.clientWidth), `${title} is not cut off`);
      assert.equal(await row(id).locator('.chat-item__client').textContent(), owner);
      assert.equal(await row(id).locator('.chat-item__gen').count(), 0, 'an idle conversation is not marked as running');
    }
  });
  await check('the host says it is read-only and offers no control that cannot work there', async () => {
    const input = mirror.locator('#composer-input');
    assert.equal(await input.isDisabled(), true);
    assert.equal(await input.getAttribute('placeholder'), 'Read-only · write from Colleague laptop in the lab');
    assert.equal(await mirror.locator('#conn-indicator').textContent(), 'LAN host · read-only');
    for (const id of ['#btn-agent-ide', '#btn-blueprint', '#btn-workflow', '#pipe-command-hints'])
      assert.equal(await mirror.locator(id).isVisible(), false, `${id} is not offered`);
    const right = await mirror.locator('.chat__head').evaluate(head => Math.max(...[...head.children].map(child => child.getBoundingClientRect().right)));
    assert.ok(right <= 1280, `header ends at ${right}`);
    await row('chat-client:question').click();
    await mirror.locator('#messages').waitFor({state: 'visible'});
    assert.equal(await input.getAttribute('placeholder'), 'Read-only · write from Front desk');
    await row('agent-client:work').click();
    await mirror.locator('.agent-response-head').first().waitFor();
  });
  await check('a running client is marked in the list and its latest action stays in view', async () => {
    raw += user('Check the other modules too.') + steps(7, 12); working = true;
    await row('agent-client:work').locator('.chat-item__gen').waitFor();
    assert.equal(await row('agent-client:work').locator('.chat-item__status.is-live').textContent(), 'Working');
    assert.equal(await row('chat-client:question').locator('.chat-item__gen').count(), 0);
    const before = await until(scroll, s => s.height > 1600 && s.gap < 4, 'The host follows the running turn');
    raw += steps(13, 18);
    await until(scroll, s => s.height > before.height + 200 && s.gap < 4, 'The host keeps following new actions');
    await shot('working');
  });
  await check('scrolling up stops following, returning to the end resumes it', async () => {
    const box = await mirror.locator('#agent-view').boundingBox();
    await mirror.mouse.move(box.x + box.width / 2, box.y + 200);
    await mirror.mouse.wheel(0, -900);
    const reading = await until(scroll, s => s.gap > 500, 'The wheel moves the host view up');
    raw += steps(19, 24);
    const after = await until(scroll, s => s.height > reading.height + 200, 'New actions still arrive');
    assert.ok(Math.abs(after.top - reading.top) <= 2, `reading position kept: ${reading.top} then ${after.top}`);
    await mirror.mouse.wheel(0, 100000);
    const end = await until(scroll, s => s.gap < 4, 'The reader returns to the end');
    raw += steps(25, 30);
    await until(scroll, s => s.height > end.height + 200 && s.gap < 4, 'Following resumes');
  });
  const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
  const waiting = () => mirror.locator('#followup-queue .followup-queue__item').evaluateAll(rows => rows.map(node =>
    [node.querySelector('.followup-queue__text').textContent, node.querySelector('.followup-queue__state').textContent]));
  await check('a message written during the turn is visible as pending until the model takes it up', async () => {
    const text = 'Also check the importer before you finish.';
    await agent.locator('#composer-input').fill(text);
    await agent.locator('#composer-input').press('Enter');
    const item = mirror.locator('#followup-queue .followup-queue__item');
    await item.waitFor();
    assert.deepEqual(await waiting(), [[text, 'Pending']]);
    assert.equal(await item.getByRole('button').count(), 1);
    await item.getByRole('button', {name: 'Copy'}).waitFor();          // only the client can dismiss it
    const tray = await mirror.locator('#followup-queue').boundingBox(), composer = await mirror.locator('#composer-form').boundingBox();
    assert.ok(Math.abs(tray.y + tray.height - composer.y) <= 1.5 && tray.x > composer.x && tray.x + tray.width < composer.x + composer.width,
      `the waiting message sits on the composer's top edge: ${JSON.stringify({tray, composer})}`);
    assert.equal(await row('agent-client:work').locator('.chat-item__status.is-live').textContent(), 'Working · 1 pending');
    assert.equal(await mirror.getByRole('button', {name: /IDE/}).count(), 0, 'the files are on the client, so no IDE is offered here');
    await shot('pending');
    raw += ev({type: 'steering_applied', inputId: steered[0], turnId: '7'}) + user(text) + steps(31, 31); applied.push(steered[0]);
    await item.waitFor({state: 'detached'});
    await mirror.locator('.agent-user-turn', {hasText: text}).waitFor();
    assert.equal(await row('agent-client:work').locator('.chat-item__status.is-live').textContent(), 'Working');
  });
  await check('an undelivered message keeps its warning on the host and cannot be dismissed there', async () => {
    const text = 'Then write a short summary.';
    await agent.locator('#composer-input').fill(text);
    await agent.locator('#composer-input').press('Enter');
    await until(waiting, rows => same(rows, [[text, 'Pending']]), 'The message waits');
    working = false; steered = [];
    await until(waiting, rows => same(rows, [[text, 'Check delivery']]), 'The warning reaches the host');
    await mirror.locator('#followup-queue').getByText(/Check it on /).waitFor();
    assert.equal(await mirror.locator('#followup-queue').getByRole('button', {name: 'Dismiss'}).count(), 0);
    await row('agent-client:work').locator('.chat-item__gen').waitFor({state: 'detached'});
    assert.equal(await row('agent-client:work').locator('.chat-item__status:not(.chat-item__client)').textContent(), '1 pending');
    await agent.locator('#followup-queue').getByRole('button', {name: 'Dismiss'}).click();
    await mirror.locator('#followup-queue').waitFor({state: 'hidden'});
  });
  await check('Chat context and Learn notes that wait for a later step are visible too; malformed queues are ignored', async () => {
    const base = {v: 2, updatedAt: now, mode: 'chat'}, message = {id: 'm', role: 'user', content: 'Hello'};
    catalog.set('queued-client', {...base, clientId: 'queued-client', clientName: 'Reading room', chats: [
      {id: 'context', mode: 'chat', title: 'Saved context', updatedAt: now - 5000, messages: [message], pendingContext: [{id: 'c1', role: 'user', content: 'Use the new logo.'}]},
      {id: 'notes', mode: 'roadmap', title: 'Learning path', updatedAt: now - 6000, messages: [message],
        roadmapNotes: [{id: 'n1', text: 'More exercises.', state: 'pending'}, {id: 'n2', text: 'Already answered.', state: 'answered'}]},
      {id: 'odd', mode: 'chat', title: 'Odd data', updatedAt: now - 7000, messages: [message], steeringInputs: {length: 3}, pendingContext: [null, 'text'], roadmapNotes: 'x'},
    ]}); revision++;
    for (const [id, expected] of [['context', [['Use the new logo.', 'Saved']]], ['notes', [['More exercises.', 'Pending']]], ['odd', []]]) {
      await row(`queued-client:${id}`).click();
      await until(waiting, rows => same(rows, expected), `Waiting messages of ${id}`);
      assert.equal(await row(`queued-client:${id}`).getByText('1 pending').count(), expected.length);
    }
    await row('agent-client:work').click();
  });
  await check('the next request is visible while the client runtime has not started it yet', async () => {
    const text = 'Now document the new behavior.';
    await agent.locator('#composer-input').fill(text);
    await agent.locator('#composer-input').press('Enter');
    const turn = mirror.locator('.agent-user-turn.is-pending', {hasText: text});
    await turn.waitFor();
    assert.equal(await mirror.locator('.agent-user-turn', {hasText: text}).count(), 1);
    assert.match(await turn.innerText(), /^YOU · PENDING/);
    assert.match(await row('agent-client:work').innerText(), /1 pending/);
    await shot('not-started');
    await until(async () => !!hold, Boolean, 'The client asked its runtime to start');
    raw += user(text) + steps(32, 32); working = true; hold();
    await mirror.locator('.agent-user-turn:not(.is-pending)', {hasText: text}).waitFor();
    assert.equal(await turn.count(), 0);
    assert.doesNotMatch(await row('agent-client:work').innerText(), /pending/);
  });
  await check('a Chat client that is generating is marked as running too', async () => {
    await chat.locator('#composer-input').fill('And on Sundays?');
    await chat.locator('#composer-input').press('Enter');
    await row('chat-client:question').locator('.chat-item__gen').waitFor();
    await row('chat-client:question').click();
    await mirror.locator('#messages').getByText('And on Sundays?').waitFor();
    await shot('chat-running');
    await until(async () => !!chatStream, Boolean, 'The Chat client reached the host model');
    sseDelta(chatStream, ' that is now complete.'); sseDone(chatStream);
    await mirror.locator('#messages').getByText('A partial answer that is now complete.').waitFor();
    await row('chat-client:question').locator('.chat-item__gen').waitFor({state: 'detached'});
  });
  await check('a client that goes away is no longer called running and its last state stays readable', async () => {
    await row('agent-client:work').click();
    await row('agent-client:work').locator('.chat-item__gen').waitFor();
    await agent.close();
    await mirror.clock.fastForward(95000);
    await row('agent-client:work').locator('.chat-item__gen').waitFor({state: 'detached'});
    assert.equal(await row('agent-client:work').locator('.chat-item__status:not(.chat-item__client)').textContent(), 'No updates');
    const status = mirror.locator('.agent-response-status.is-live');
    await until(() => status.textContent(), text => text === 'no updates from Colleague laptop in the lab', 'The open conversation says so too');
    assert.match(await mirror.locator('.agent-inner').innerText(), /Module 32/);
    await mirror.clock.fastForward(5000);
    assert.equal(await status.textContent(), 'no updates from Colleague laptop in the lab', 'no working clock keeps running');
    await shot('client-gone');
  });
  await check('turning the LAN off returns the host to its own Chat with a usable composer', async () => {
    lanOn = false;
    await mirror.clock.fastForward(5000);
    await until(() => mirror.locator('#composer-input').isDisabled(), disabled => !disabled, 'The composer is usable again');
    assert.equal(await mirror.locator('#messages').isVisible(), true);
    assert.equal(await mirror.locator('#agent-view').isVisible(), false);
    assert.equal(await mirror.locator('#composer-input').getAttribute('placeholder'), '');
    assert.equal(await mirror.locator('#tab-agent').isDisabled(), false);
    await mirror.locator('#messages').getByText('Written on this computer').waitFor();
    await shot('lan-off');
  });
  await check('watching never drives an engine or saves a client conversation on the host', async () => {
    assert.deepEqual(hostActions, []);
    assert.deepEqual((host.storeSnapshot().data?.chats || []).map(saved => saved.id).filter(id => id !== 'own'), []);
    for (const {errors, external} of evidence) {assert.deepEqual(errors, []); assert.deepEqual(external, []);}
  });
} catch (error) {
  report.error = error.stack; process.exitCode = 1; console.error(error);
  for (const [page, name] of [[agent, 'agent'], [chat, 'chat'], [mirror, 'host']])
    if (page && !page.isClosed()) {
      await page.screenshot({path: path.join(run, `${name}-failure.png`)}).catch(() => {});
      writeArtifact(run, `${name}-dom.txt`, await page.content().catch(() => 'Unavailable'));
    }
} finally {
  hold?.(); await browser?.close(); for (const server of [host, agentClient, chatClient]) server.close();
  writeArtifact(run, 'results.json', report); console.log('Evidence:', run);
}
