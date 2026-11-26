// Actual browser upload/cancellation against a held HTTP acknowledgement.
// Production transport function; authored snapshots, no model or user profile.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import {execFileSync} from 'node:child_process';
import {once} from 'node:events';
import {chromium, webkit} from 'playwright';
import {extractFunction, artifactRunDir, writeArtifact} from '../support/real_harness.mjs';
const kind = process.env.DSTUDIO_TEST_BROWSER || 'webkit';
const run = artifactRunDir('ui-lan-mirror-transport');
const receipt = {browser: kind, scope: 'Real browser and HTTP; held mirror acknowledgements, no model', cases: []};
const pending = [], waiters = [];
const server = http.createServer(async (req, res) => {
  if (req.method === 'GET') {res.writeHead(200, {'content-type': 'text/html'}); res.end('<!doctype html><title>Mirror transport fixture</title>'); return;}
  const chunks = []; for await (const chunk of req) chunks.push(chunk);
  pending.push({body: Buffer.concat(chunks).toString('utf8'), res});
  for (const resolve of waiters.splice(0)) resolve();
});
server.listen(0, '127.0.0.1'); await once(server, 'listening');
const html = process.env.DSTUDIO_TRANSPORT_REFERENCE
  ? execFileSync('git', ['show', `${process.env.DSTUDIO_TRANSPORT_REFERENCE}:web/index.html`], {encoding: 'utf8', maxBuffer: 16 * 1024 * 1024})
  : fs.readFileSync('web/index.html', 'utf8');
let browser, page;
async function check(name, fn) {
  const row = {name}; receipt.cases.push(row);
  try {await fn(); row.status = 'PASS';} catch (error) {row.status = 'FAIL'; row.error = error.stack; throw error;}
  finally {writeArtifact(run, 'results.json', receipt); console.log(row.status, kind, name);}
}
async function send(index) {
  await page.evaluate(() => {
    window.uploadComplete = false;
    window.controller = new AbortController();
    window.outcome = {state: 'pending'};
    window.snapshot = {clientId: 'transport-client', chats: [{id: 'saved', transcript: 'SAVED WORK é 🦊\n'.repeat(2000)}]};
    lanClientChatsPut(location.origin, snapshot, controller.signal).then(value => {outcome = {state: 'done', value};},
      error => {outcome = {state: 'failed', name: error.name, error: error.message};});
  });
  while (pending.length <= index) await new Promise(resolve => waiters.push(resolve));
  // Observe a native upload event; never synthesize progress for the network
  // cases. The legacy fetch reference has no XHR event, so receipt of its body
  // is its barrier before testing the previous fixed timeout.
  if (!process.env.DSTUDIO_TRANSPORT_REFERENCE) await page.waitForFunction(() => uploadComplete);
}
const reply = (index, status = 200) => {pending[index].res.writeHead(status, {'content-type': 'application/json'}); pending[index].res.end(JSON.stringify({ok: status === 200}));};
try {
  browser = await ({chromium, webkit})[kind].launch(); page = await browser.newPage();
  page.setDefaultTimeout(10000);
  await page.goto(`http://127.0.0.1:${server.address().port}`); await page.clock.install();
  await page.addScriptTag({content: `
    ${extractFunction(html, 'lanClientChatsPut')}
    const NativeXHR = window.XMLHttpRequest;
    window.XMLHttpRequest = function() {
      const xhr = new NativeXHR();
      xhr.upload.addEventListener('load', () => {window.uploadComplete = true;});
      return xhr;
    };
    localStorage.setItem('saved-work', 'KEEP ORIGINAL');
  `});
  await check('a received upload remains active beyond eight seconds until its valid acknowledgement', async () => {
    await send(0);
    assert.equal(pending[0].body, await page.evaluate(() => JSON.stringify(snapshot)));
    await page.clock.fastForward(9000);
    assert.equal(await page.evaluate(() => outcome.state), 'pending');
    reply(0); await page.waitForFunction(() => outcome.state === 'done');
    assert.deepEqual(await page.evaluate(() => outcome.value), {ok: true});
  });
  await check('destination cancellation releases the request and rejects late acknowledgements', async () => {
    await send(1); await page.evaluate(() => controller.abort());
    await page.waitForFunction(() => outcome.state === 'failed');
    assert.equal(await page.evaluate(() => outcome.name), 'AbortError');
    reply(1); assert.equal(await page.evaluate(() => outcome.state), 'failed');
  });
  await check('explicit rejection and bounded missing acknowledgement preserve the saved work', async () => {
    await send(2); reply(2, 413); await page.waitForFunction(() => outcome.state === 'failed');
    assert.match(await page.evaluate(() => outcome.error), /413/);
    await send(3); await page.clock.fastForward(35001);
    await page.waitForFunction(() => outcome.state === 'failed');
    assert.match(await page.evaluate(() => outcome.error), /acknowledgement expired/);
    assert.equal(await page.evaluate(() => localStorage.getItem('saved-work')), 'KEEP ORIGINAL');
  });
  await check('SIMULATED progress keeps a slow upload alive; duplicate progress cannot renew its idle lease', async () => {
    await page.evaluate(() => {
      window.XMLHttpRequest = class {
        upload = {};
        open() {} setRequestHeader() {}
        send(body) {this.body = body; window.simulatedXHR = this;}
        abort() {this.aborted = true; this.onabort?.();}
      };
      window.outcome = {state: 'pending'};
      lanClientChatsPut(location.origin, snapshot).then(value => {outcome = {state: 'done', value};},
        error => {outcome = {state: 'failed', error: error.message};});
    });
    await page.clock.fastForward(4000);
    await page.evaluate(() => simulatedXHR.upload.onprogress({loaded: 1024}));
    await page.clock.fastForward(4000);
    await page.evaluate(() => simulatedXHR.upload.onprogress({loaded: 2048}));
    await page.clock.fastForward(4000);
    assert.equal(await page.evaluate(() => outcome.state), 'pending');
    await page.evaluate(() => simulatedXHR.upload.onprogress({loaded: 2048}));
    await page.clock.fastForward(1001);
    assert.equal(await page.evaluate(() => outcome.state), 'failed');
    assert.match(await page.evaluate(() => outcome.error), /no progress/);
    assert.equal(await page.evaluate(() => simulatedXHR.aborted), true);
  });
} catch (error) {receipt.error = error.stack; process.exitCode = 1; console.error(error);}
finally {for (const request of pending) request.res.destroy(); await browser?.close(); server.closeAllConnections(); await new Promise(resolve => server.close(resolve)); writeArtifact(run, 'results.json', receipt); console.log('Evidence:', run);}
