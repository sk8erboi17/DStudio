// Production Store, real browser persistence and DOM, deterministic upload
// barriers and clock. Network replies are SIMULATED; no engine/model runs.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import {once} from 'node:events';
import {storeHarnessScript} from '../support/store_functions.mjs';
import {artifactRunDir, extractFunction, writeArtifact} from '../support/real_harness.mjs';
const browserName = process.env.DSTUDIO_TEST_BROWSER || 'webkit';
const {[browserName]: browserType} = await import('playwright');
const run = artifactRunDir('ui-lan-mirror-recovery'), report = {browser: browserName, scope: 'Production browser Store and DOM; SIMULATED upload replies, no model', cases: []};
const server = http.createServer((req, res) => {res.writeHead(200, {'content-type': 'text/html'}); res.end('<!doctype html><title>Isolated LAN fixture</title>');});
server.listen(0, '127.0.0.1'); await once(server, 'listening');
let browser;
async function check(name, fn) {
  const row = {name}; report.cases.push(row);
  try {await fn(); row.status = 'PASS';}
  catch (e) {row.status = 'FAIL'; row.error = e.stack; throw e;}
  finally {writeArtifact(run, 'results.json', report); console.log(row.status, browserName, name);}
}
try {
  browser = await browserType.launch({headless: process.env.DSTUDIO_TEST_HEADLESS !== '0'});
  const page = await browser.newPage();
  await page.goto(`http://127.0.0.1:${server.address().port}`);
  await page.addScriptTag({content: storeHarnessScript({lan: true})});
  await page.evaluate(() => window.storageReady);
  await page.clock.install();
  await page.evaluate(async () => {
    window.mirrorHost = 'http://fixture-a.invalid'; window.mirrorSends = []; window.mirrorActive = 0; window.mirrorMax = 0;
    storageEngine.lanClientChatsPut = (host, snapshot, signal) => {
      mirrorActive++; mirrorMax = Math.max(mirrorMax, mirrorActive);
      const send = {host, body: JSON.stringify(snapshot), aborted: false}; mirrorSends.push(send);
      return new Promise((resolve, reject) => {
        const abort = () => {send.aborted = true; reject(new DOMException('Canceled fixture upload', 'AbortError'));};
        signal.addEventListener('abort', abort, {once: true});
        send.release = (success = true) => {signal.removeEventListener('abort', abort); success ? resolve({ok: true}) : reject(Error('Fixture offline'));};
      }).finally(() => {mirrorActive--;});
    };
    const chat = storageStore.createChat('agent'); window.mirrorChatId = chat.id;
    storageStore.setChatMeta(chat.id, {transcript: 'ORIGINAL WORK é 🦊'});
    if (!await storageStore.persistChatsNow()) throw Error('Fixture local save failed');
  });
  await page.clock.fastForward(1300);
  await check('one admitted upload keeps its immutable body while repeated updates coalesce', async () => {
    assert.equal(await page.evaluate(() => mirrorSends.length), 1);
    await page.evaluate(async () => {
      for (let i = 0; i < 20; i++) storageStore.setChatMeta(mirrorChatId, {transcript: `LATEST WORK ${i} é 🦊`});
      await storageStore.persistChatsNow();
      for (let i = 0; i < 100; i++) storageStore.publishLanClientMirror();
    });
    await page.clock.fastForward(1300);
    assert.deepEqual(await page.evaluate(() => [mirrorSends.length, mirrorActive, mirrorMax]), [1, 1, 1]);
    assert.equal(await page.evaluate(() => JSON.parse(mirrorSends[0].body).chats[0].transcript), 'ORIGINAL WORK é 🦊');
    await page.evaluate(() => mirrorSends[0].release());
    await page.clock.fastForward(1300);
    assert.equal(await page.evaluate(() => mirrorSends.length), 2);
    assert.equal(await page.evaluate(() => JSON.parse(mirrorSends[1].body).chats[0].transcript), 'LATEST WORK 19 é 🦊');
    await page.evaluate(() => mirrorSends[1].release());
    await page.evaluate(() => storageStore.publishLanClientMirror());
    await page.clock.fastForward(1300);
    assert.equal(await page.evaluate(() => mirrorSends.length), 2, 'unchanged successful views do not resend all history');
  });
  await check('changing hosts cancels the old destination and retains all local work', async () => {
    await page.evaluate(async () => {storageStore.setChatMeta(mirrorChatId, {transcript: 'WORK BEFORE SWITCH'}); await storageStore.persistChatsNow();});
    await page.clock.fastForward(1300);
    await page.evaluate(() => {window.mirrorHost = 'http://fixture-b.invalid'; storageStore.publishLanClientMirror();});
    await page.clock.fastForward(1300);
    assert.deepEqual(await page.evaluate(() => [mirrorSends[2].aborted, mirrorSends[3].host, mirrorMax]), [true, 'http://fixture-b.invalid', 1]);
    assert.equal(await page.evaluate(() => storageStore.getChat(mirrorChatId).transcript), 'WORK BEFORE SWITCH');
    await page.evaluate(() => mirrorSends[3].release());
  });
  await check('failed mirror delivery never overwrites or prevents the local save', async () => {
    await page.evaluate(async () => {storageStore.setChatMeta(mirrorChatId, {transcript: 'SAVED THROUGH LAN FAILURE'}); if (!await storageStore.persistChatsNow()) throw Error('Local save failed');});
    await page.clock.fastForward(1300);
    await page.evaluate(() => mirrorSends[4].release(false));
    await page.evaluate(() => storageStore.publishLanClientMirror());
    await page.clock.fastForward(1300);
    assert.equal(await page.evaluate(() => JSON.parse(mirrorSends[5].body).chats[0].transcript), 'SAVED THROUGH LAN FAILURE');
    assert.equal(await page.evaluate(() => JSON.parse(localStorage.getItem('ds4web.chats.v2')).chats[0].transcript), 'SAVED THROUGH LAN FAILURE');
    await page.evaluate(() => mirrorSends[5].release());
  });
  await check('native error receipts render failed; ordinary model prose cannot forge that state', async () => {
    const html = fs.readFileSync('web/index.html', 'utf8');
    const code = ['el', 'formatElapsed', 'agentResponseFailed', 'buildAgentResponseHeader'].map(name => extractFunction(html, name)).join('\n');
    await page.addScriptTag({content: `const agentSessionModelLabel=()=> 'Fixture model',viewMode='agent';\n${code}`});
    const labels = await page.evaluate(() => {
      const failure = '\x1e' + JSON.stringify({type: 'status', state: 'error', error: 'LAN disconnected'}) + '\n';
      return [failure, 'Model says {"type":"status","state":"error"}', '\u241e{"type":"status","state":"error"}'].map(raw => {
        const header = buildAgentResponseHeader(false, 0, agentResponseFailed(raw)); document.body.append(header);
        return header.querySelector('.agent-response-status').textContent;
      });
    });
    assert.deepEqual(labels, ['failed', 'done', 'done']);
  });
  await check('a host restart at the same address is repaired by refreshing unchanged mirrors', async () => {
    const before = await page.evaluate(() => mirrorSends.length);
    await page.clock.fastForward(30001);
    await page.evaluate(() => storageStore.publishLanClientMirror());
    await page.clock.fastForward(1300);
    assert.equal(await page.evaluate(() => mirrorSends.length), before + 1);
    assert.equal(await page.evaluate(() => JSON.parse(mirrorSends.at(-1).body).chats[0].transcript), 'SAVED THROUGH LAN FAILURE');
    await page.evaluate(() => mirrorSends.at(-1).release());
  });
} catch (e) {report.error = e.stack; process.exitCode = 1; console.error(e);}
finally {await browser?.close(); await new Promise(r => server.close(r)); writeArtifact(run, 'results.json', report); console.log('Evidence:', run);}
