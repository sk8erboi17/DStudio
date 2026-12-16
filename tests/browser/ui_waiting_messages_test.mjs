// Messages written while a turn runs: several can wait, and each can be edited
// or cancelled until the model reads it. Complete production page, real
// interaction; the engine and the admission endpoint are SIMULATED. The native
// admission itself is exercised by tests/integration/steering_transport_test.c.
import assert from 'node:assert/strict';
import path from 'node:path';
import {chromium, webkit} from 'playwright';
import {uiMockServer, jsonReply, requestBody, seedUi} from '../support/ui_mock_server.mjs';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';

const browserName = process.env.DSTUDIO_TEST_BROWSER || 'webkit';
const run = artifactRunDir('ui-waiting-messages');
const report = {browser: browserName, scope: 'Production UI; simulated engine and admission replies, no model', cases: []};
const ev = value => '\x1e' + JSON.stringify(value) + '\n';
const user = value => `\x01USER\x02${value}\x01ENDUSER\x02\n`;
const initial = user('Fix the parser.') + 'Looking for other readers.\n' + ev({type: 'reasoning_end'}) +
  ev({type: 'tool_call', name: 'edit', input: {path: 'src/parser.py', old: 'raw.split()', new: 'raw.splitlines()'}}) +
  ev({type: 'tool_result', name: 'edit', output: 'ok'}) +
  ev({type: 'tool_call', name: 'bash', input: {command: 'python3 -m unittest'}}) +
  ev({type: 'tool_result', name: 'bash', output: '8 tests passed', exit_code: 0}) +
  ev({type: 'todos', todos: [{text: 'Find the other readers', status: 'completed'}, {text: 'Run the whole suite', status: 'in_progress'}]}) +
  ev({type: 'runtime_notice', text: 'Simulated runtime notice'});

let raw = initial + 'The parser keeps its line endings.\n', working = false, closing = false, inputs = [], cancels = [], hold = null, sends = 0, interrupts = 0;
const receipt = () => ({ok: true, open: working && !closing, turnId: '7', inputs: inputs.map(({id, state}) => ({id, state}))});
const server = await uiMockServer(async (req, res, url) => {
  if (url.pathname === '/api/status') {
    jsonReply(res, {mode: 'agent', running: true, ready: true, loadPct: 100, agentWorking: working, agentSessionWorking: false,
      stage: 'Ready (simulated)', ds4dirOk: true, webdirOk: true, workdir: '/tmp/project', lan: false,
      config: {ctx: 65536, power: 100}, variant: 'flash', variants: {flash: true}}); return true;
  }
  if (url.pathname === '/api/agent/poll') {
    const bytes = Buffer.from(raw), since = Number(url.searchParams.get('since')) || 0;
    jsonReply(res, {base: 0, len: bytes.length, text: bytes.subarray(since).toString('utf8'), working,
      sessionWorking: false, ready: true, loadPct: 100}); return true;
  }
  if (url.pathname === '/api/agent/stream') {jsonReply(res, {error: 'Use fixture polling'}, 404); return true;}
  if (url.pathname === '/api/agent/steer/status') {jsonReply(res, receipt()); return true;}
  if (url.pathname === '/api/agent/steer/cancel') {
    const body = await requestBody(req); cancels.push(body);
    assert.equal(body.expectedTurnId, '7');
    const item = inputs.find(x => x.id === body.inputId);
    if (item.state !== 'pending') {jsonReply(res, {ok: false, error: 'The model has already received this message.'}, 409); return true;}
    item.state = 'cancelled'; jsonReply(res, receipt()); return true;
  }
  if (url.pathname === '/api/agent/steer') {
    const body = await requestBody(req);
    if (hold) await hold;
    inputs.push({id: body.inputId, text: body.text, state: 'pending'}); jsonReply(res, receipt()); return true;
  }
  if (url.pathname === '/api/agent/send') {sends++; await requestBody(req); jsonReply(res, {ok: true, from: 0, at: 0}); return true;}
  if (url.pathname === '/api/agent/interrupt') {interrupts++; jsonReply(res, {ok: true}); return true;}
  return false;
});

const chatServer = await uiMockServer();

let browser, page, chat;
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
const shot = name => page.screenshot({path: path.join(run, `${name}.png`)});
const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const queue = () => page.locator('#followup-queue .followup-queue__item').evaluateAll(rows =>
  rows.map(row => row.querySelector('.followup-queue__text').textContent));
const item = text => page.locator('#followup-queue .followup-queue__item', {hasText: text});
const prompt = () => page.locator('#composer-input');
const waits = texts => until(queue, value => same(value, texts), `Waiting: ${texts.join(' | ')}`);
const write = async text => {await prompt().fill(text); await prompt().press('Enter');};
// What the model would receive, in order.
const delivered = () => inputs.filter(x => x.state !== 'cancelled').map(x => x.text);

try {
  browser = await ({chromium, webkit})[browserName].launch({headless: true});
  page = await browser.newPage({viewport: {width: 1280, height: 900}});
  page.setDefaultTimeout(20000);
  const now = Date.now();
  const evidence = await seedUi(page, server.origin, {settings: {workdirs: {agent: '/tmp/project'}, skillByMode: {agent: 'auto'}},
    chats: [{id: 'work', mode: 'agent', title: 'Fix CRLF', createdAt: now, updatedAt: now, messages: [], transcript: raw,
      sessionSha: '1234abcd', engineLen: Buffer.byteLength(raw), bufRun: 0, turnElapsed: {'1': 12000}, workdir: '/tmp/project'}]});
  await page.goto(server.origin);
  await page.locator('#tab-agent').click();
  await page.locator('.agent-response-head').first().waitFor();

  // Every block of a response starts at the edge of its name and ends where the
  // composer ends; only the response mark sits in the gutter.
  const edges = () => page.evaluate(() => {
    const box = node => {const r = node.getBoundingClientRect(); return {left: r.left, right: r.right};};
    const flat = node => [...node.children].flatMap(child => child.matches('.agent-live-tail') ? flat(child) : [child]);
    const root = document.querySelector('.agent-inner');
    return {composer: box(document.querySelector('#composer-form')), column: box(root),
      mark: box(document.querySelector('.agent-response-mark')), name: box(document.querySelector('.agent-response-name')),
      blocks: flat(root).filter(node => !node.matches('.agent-user-turn, .agent-response-head') && node.getBoundingClientRect().height).map(node => ({name: node.className, ...box(node)})),
      inner: [...root.querySelectorAll('.diffcard, .toolfold, .todos-card li')].map(node => ({name: node.className || 'li', ...box(node)}))};
  });
  const aligned = async expected => {
    const value = await edges(), near = (a, b) => Math.abs(a - b) <= 1;
    for (const name of expected) assert.ok(value.blocks.some(block => block.name.includes(name)), `${name} is on the page: ${value.blocks.map(b => b.name)}`);
    for (const block of value.blocks) assert.ok(near(block.left, value.name.left), `${block.name} starts at ${block.left}, the response at ${value.name.left}`);
    for (const block of [...value.blocks, ...value.inner]) assert.ok(block.right <= value.column.right + 1, `${block.name} ends at ${block.right}, the column at ${value.column.right}`);
    assert.ok(near(value.column.left, value.composer.left) && near(value.column.right, value.composer.right), `column ${JSON.stringify(value.column)}, composer ${JSON.stringify(value.composer)}`);
    assert.ok(near(value.mark.left, value.composer.left), 'the mark stays in the gutter, inside the composer width');
  };
  await check('a finished response keeps one left edge and the width of the composer', () => aligned(['agent-thought', 'agent-workstream', 'todos-card', 'seg--notice', 'seg--text']));
  await check('a running response does too, with one status line that keeps counting', async () => {
    working = true;
    raw += user('Now the importer.') + initial.slice(user('Fix the parser.').length);
    const row = page.locator('.agent-working');
    await row.waitFor();
    await aligned(['agent-working', 'todos-card', 'agent-workstream']);
    const height = (await row.boundingBox()).height;
    assert.ok(height <= 30, `one line, not ${height}px`);
    assert.equal(await row.locator('.agent-working__label').textContent(), 'Working');
    const elapsed = () => row.locator('.agent-elapsed--live').textContent();
    const first = await until(elapsed, text => /\d+s/.test(text), 'Elapsed time is shown');
    await until(elapsed, text => text !== first, 'and it keeps counting');
    // The state is said once: the header has the time, the actions are running.
    assert.match(await page.locator('.agent-response-status.is-live').textContent(), /^\d+s$/);
    assert.equal(await page.locator('.agent-workstream.is-live .agent-workstream__title').textContent(), 'Running');
    assert.equal((await page.locator('.agent-inner').innerText()).match(/\bworking\b/gi)?.length, 1);
    await shot('running');
  });

  await check('several messages can wait, in the order they were written, without starting another turn', async () => {
    for (const text of ['Update the changelog.', 'Check the importer too.', 'Then run the slow tests.']) await write(text);
    await waits(['Update the changelog.', 'Check the importer too.', 'Then run the slow tests.']);
    await until(delivered, texts => texts.length === 3, 'All three are admitted');
    assert.deepEqual(delivered(), ['Update the changelog.', 'Check the importer too.', 'Then run the slow tests.']);
    assert.equal(await prompt().inputValue(), '');
    assert.deepEqual([sends, interrupts], [0, 0]);
    const top = async selector => (await page.locator(selector).boundingBox()).y;
    const status = await until(async () => ({row: await page.locator('.agent-working').boundingBox(), tray: await top('#followup-queue')}),
      ({row, tray}) => row.y + row.height <= tray, 'The queue never covers the end of the conversation being followed');
    assert.ok(status.row.y > 0);
    await shot('three-waiting');
    await page.evaluate(() => {document.documentElement.dataset.theme = 'light';});
    await page.waitForTimeout(400);             // colours fade between themes
    await shot('three-waiting-light');
    await page.evaluate(() => {document.documentElement.dataset.theme = 'dark';});
  });
  await check('copying a waiting message leaves its icons as they are', async () => {
    const actions = item('Check the importer too.').locator('.followup-queue__actions');
    const before = await actions.innerHTML(), width = (await actions.boundingBox()).width;
    await actions.getByRole('button', {name: 'Copy'}).click();
    await until(() => page.locator('#sr-status').textContent(), text => text === 'Copied', 'A screen reader is told');
    assert.equal(await actions.innerHTML(), before);
    assert.equal((await actions.boundingBox()).width, width);
  });
  await check('the next message can be typed while the previous one is still being accepted', async () => {
    let release; hold = new Promise(resolve => {release = resolve;});
    await write('Slow to be accepted.');
    await until(() => prompt().inputValue(), value => value === '', 'The prompt is free at once');
    await prompt().pressSequentially('Written meanwhile.');
    await prompt().press('Enter');
    await prompt().pressSequentially('A draft');
    assert.equal(await item('Slow to be accepted.').getByRole('button', {name: 'Cancel'}).count(), 0, 'not offered before the runtime has it');
    hold = null; release();
    await until(delivered, texts => texts.length === 5, 'Both are admitted');
    assert.deepEqual(delivered().slice(3), ['Slow to be accepted.', 'Written meanwhile.']);
    assert.equal(await prompt().inputValue(), 'A draft', 'what is being written is untouched');
    await prompt().fill('');
  });
  await check('Cancel removes one waiting message and leaves the others', async () => {
    for (const text of ['Slow to be accepted.', 'Written meanwhile.', 'Check the importer too.']) {
      await item(text).getByRole('button', {name: 'Cancel'}).click();
      await item(text).waitFor({state: 'detached'});
    }
    await waits(['Update the changelog.', 'Then run the slow tests.']);
    assert.deepEqual(delivered(), ['Update the changelog.', 'Then run the slow tests.']);
    assert.equal(await prompt().inputValue(), '');
  });
  await check('Edit takes a message back to the prompt; nothing is delivered until it is sent again', async () => {
    await item('Update the changelog.').getByRole('button', {name: 'Edit'}).click();
    await waits(['Then run the slow tests.']);
    assert.equal(await prompt().inputValue(), 'Update the changelog.');
    assert.equal(await prompt().evaluate(node => node === document.activeElement && node.selectionStart === node.value.length), true, 'the caret is at its end');
    assert.deepEqual(delivered(), ['Then run the slow tests.']);
    await page.keyboard.type(' Use plain words.');
    await prompt().press('Enter');
    await waits(['Then run the slow tests.', 'Update the changelog. Use plain words.']);
    await until(delivered, texts => same(texts, ['Then run the slow tests.', 'Update the changelog. Use plain words.']), 'The edited text is what waits');
  });
  await check('editing while another draft is being written keeps both', async () => {
    await prompt().fill('Half a thought');
    await item('Then run the slow tests.').getByRole('button', {name: 'Edit'}).click();
    await until(() => prompt().inputValue(), value => value === 'Then run the slow tests.\n\nHalf a thought', 'Both texts are in the prompt');
    await prompt().fill('');
    await waits(['Update the changelog. Use plain words.']);
  });
  await check('a message the model already has cannot be taken back, and the user is told', async () => {
    inputs.at(-1).state = 'delivered';          // handed over, not yet in the transcript
    const before = cancels.length;
    // The click may land before or after the page learns about the hand-over.
    await item('Use plain words.').getByRole('button', {name: 'Edit'}).click({timeout: 600}).catch(() => {});
    await until(() => item('Use plain words.').getByRole('button', {name: 'Cancel'}).count(), count => count === 0, 'No action is offered any more');
    if (cancels.length > before) await page.getByText('The model has already received this message.').first().waitFor();
    assert.equal(await prompt().inputValue(), '', 'a refused edit never duplicates the text');
    raw += ev({type: 'steering_applied', inputId: inputs.at(-1).id, turnId: '7'}) + user(inputs.at(-1).text); inputs.at(-1).state = 'applied';
    await page.locator('#followup-queue').waitFor({state: 'hidden'});
    await page.locator('.agent-user-turn', {hasText: 'Use plain words.'}).waitFor();
  });
  // WebKit reports a request of this page that its own reload interrupts as a
  // page error. Only that message, only for this server, only here.
  const reload = async () => {
    const before = evidence.errors.length;
    await page.reload();
    const interrupted = `Fetch API cannot load ${new URL(page.url()).origin}/`;
    evidence.errors.push(...evidence.errors.splice(before).filter(text => !(text.startsWith(interrupted) && text.includes('due to access control checks'))));
  };
  await check('a silent turn is still shown as running after a reload, and its clock goes on', async () => {
    const clock = page.locator('.agent-response-status').last();
    const seconds = async () => {const [, m, s] = /^(?:(\d+)m )?(\d+)s$/.exec(await clock.textContent()) || []; return s ? 60 * (m || 0) + Number(s) : -1;};
    const before = await until(seconds, value => value >= 5, 'The turn has been running for a while');
    await reload();
    const after = await until(seconds, value => value >= 0, 'The header has the time again');
    assert.ok(after >= before, `${after}s after the reload, ${before}s before it`);
    await page.locator('.agent-working').waitFor();
    await until(seconds, value => value > after, 'It keeps counting');
  });
  await check('after a reload a message that still waits can still be cancelled', async () => {
    await write('Survives a reload.');
    await until(delivered, texts => texts.at(-1) === 'Survives a reload.', 'It is admitted');
    await reload();
    // The prompt glides to its place while the conversation opens.
    await page.locator('.agent-working').waitFor();
    await until(() => page.evaluate(() => document.body.classList.contains('chat-drop-anim') || !!document.querySelector('#composer-form').style.transform),
      moving => !moving, 'The prompt is in place');
    await item('Survives a reload.').getByRole('button', {name: 'Cancel'}).click();
    await page.locator('#followup-queue').waitFor({state: 'hidden'});
    assert.equal((await page.locator('.sidebar').boundingBox()).x, 0, 'using a control never moves the whole window sideways');
    assert.equal(inputs.at(-1).state, 'cancelled', 'the runtime does not keep it either');
  });
  await check('a refused message returns to the prompt', async () => {
    closing = true;                             // the turn still runs but takes nothing more
    await write('Too late for this turn.');
    await page.getByText(/This turn is closing/).first().waitFor();
    assert.equal(await prompt().inputValue(), 'Too late for this turn.');
    assert.equal(inputs.some(x => x.text === 'Too late for this turn.'), false);
    await prompt().fill('');
    closing = false; working = false;
    await page.locator('.agent-working').waitFor({state: 'detached'});
  });
  await check('a saved Chat message can be edited or put away', async () => {
    chat = await browser.newPage({viewport: {width: 1280, height: 900}});
    chat.setDefaultTimeout(20000);
    const seeded = await seedUi(chat, chatServer.origin, {chats: [{id: 'note', mode: 'chat', title: 'Old chat', createdAt: now, updatedAt: now,
      messages: [{id: 'q', role: 'user', content: 'Hello'}, {id: 'a', role: 'assistant', content: 'Hi.'}],
      pendingContext: ['Saved and never sent.', 'Not needed any more.'].map((content, i) => ({id: `p${i}`, role: 'user', content}))}]});
    await chat.goto(chatServer.origin);
    const row = text => chat.locator('#followup-queue .followup-queue__item', {hasText: text});
    await row('Not needed any more.').getByRole('button', {name: 'Dismiss'}).click();
    await row('Not needed any more.').waitFor({state: 'detached'});
    await row('Saved and never sent.').getByRole('button', {name: 'Edit'}).click();
    await chat.locator('#followup-queue').waitFor({state: 'hidden'});
    assert.equal(await chat.locator('#composer-input').inputValue(), 'Saved and never sent.');
    await until(() => chat.evaluate(() => JSON.parse(localStorage.getItem('ds4web.chats.v2')).chats.find(c => c.id === 'note').pendingContext.length), n => n === 0, 'Neither comes back after a reload');
    assert.deepEqual(seeded.errors, []);
  });
  await check('no page error and no external request', async () => {assert.deepEqual(evidence.errors, []); assert.deepEqual(evidence.external, []);});
} catch (error) {
  report.error = error.stack; process.exitCode = 1; console.error(error);
  if (page) {await page.screenshot({path: path.join(run, 'failure.png')}).catch(() => {}); writeArtifact(run, 'dom.txt', await page.content().catch(() => ''));}
} finally {
  writeArtifact(run, 'results.json', report);
  await browser?.close(); server.close(); chatServer.close(); console.log('Evidence:', run);
}
