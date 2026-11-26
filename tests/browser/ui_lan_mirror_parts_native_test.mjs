// Production browser sender + actual native mirror owner through a throttled
// local TCP proxy. Authored 340+ KiB transcript, lost ACK injection; no model,
// real VPN, user profile or native-app restart. The whole transfer intentionally
// exceeds the old 30s single-request lease while each bounded part advances.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import http from 'node:http';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {chromium, webkit} from 'playwright';
import {artifactRunDir, extractFunction, freePort, writeArtifact} from '../support/real_harness.mjs';
const kind = process.env.DSTUDIO_TEST_BROWSER || 'webkit', run = artifactRunDir('ui-lan-mirror-parts-native');
const nativePort = await freePort(), origin = `http://127.0.0.1:${nativePort}`;
const log = fs.openSync(path.join(run, 'host.log'), 'wx');
const host = spawn(path.resolve(process.argv[2] || 'tests/.build/dstudio-server-test'), [String(nativePort), path.join(run, 'empty-engine')], {
  stdio: ['ignore', log, log], env: {...process.env, DS4UI_TEST_MODE: '1', DS4UI_DEFER_ENGINE_START: '1', DS4UI_NO_WINDOW: '1',
    DS4UI_HOST: '127.0.0.1', DS4UI_DATA_DIR: path.join(run, 'profile')},
}); fs.closeSync(log); const exited = once(host, 'close');
const receipt = {browser: kind, scope: 'Production browser and real native TCP owner; throttled local network and lost ACKs, no inference', cases: [], requests: []};
const dropped = new Set(), firstParts = new Map();
const snapshot = {v: 2, clientId: 'slow-client', clientName: 'Authored fixture', chats: [{id: 'saved', mode: 'agent',
  transcript: 'COMMITTED effect é 🦊\n'.repeat(16000), turnElapsed: {'1': 12000}}]};
const bytes = Buffer.from(JSON.stringify(snapshot)); assert.ok(bytes.length > 340000);
const get = async endpoint => {const r = await fetch(origin + endpoint, {signal: AbortSignal.timeout(1500)}); return r.json();};
let proxyError;
const proxy = http.createServer(async (req, res) => {
  if (req.method === 'GET') {res.writeHead(200, {'content-type': 'text/html'}); res.end('<!doctype html><title>Bounded mirror fixture</title>'); return;}
  try {
    const chunks = []; for await (const chunk of req) chunks.push(chunk); const body = Buffer.concat(chunks);
    const url = new URL(req.url, 'http://fixture'), offset = Number(url.searchParams.get('offset'));
    const key = `${url.searchParams.get('part')}:${offset}`;
    assert(body.length <= 8192, 'Every produced request is a bounded part');
    assert.equal(Number(req.headers['content-length']), body.length);
    if (firstParts.has(key)) assert.deepEqual(body, firstParts.get(key), 'A retry preserves identical bytes and identity');
    else firstParts.set(key, body);
    receipt.requests.push({offset, bytes: body.length, duplicate: firstParts.has(key) && receipt.requests.some(r => r.offset === offset)});
    const upstream = http.request(origin + req.url, {method: 'POST', headers: {
      'Content-Length': body.length, 'Content-Type': 'application/json', 'X-Requested-With': 'ds4web', Connection: 'close'}, agent: false});
    upstream.on('error', error => {proxyError = error; res.destroy();});
    // Forward 2 KiB every 200 ms: the actual native worker must consume the
    // fragmented body. Control requests and the previous mirror are checked
    // while its first fragment is held, not just before admission.
    const response = new Promise(resolve => upstream.once('response', async reply => {
      const chunks = []; for await (const chunk of reply) chunks.push(chunk);
      resolve({status: reply.statusCode, body: Buffer.concat(chunks)});
    }));
    for (let pos = 0; pos < body.length; pos += 2048) {
      upstream.write(body.subarray(pos, pos + 2048));
      if (pos === 0) {
        assert.equal((await get('/api/status')).engineError || '', '');
        const visible = await get('/api/lan-client/chats');
        const repeatedFinal = dropped.has(key) && offset + body.length === bytes.length;
        assert.equal(visible.clients.length, repeatedFinal ? 1 : 0, 'Only a complete validated snapshot can become a mirrored chat');
      }
      await new Promise(resolve => setTimeout(resolve, 200));
    }
    upstream.end(); const reply = await response;
    assert.ok(reply.status === 202 || reply.status === 200, reply.body.toString());
    const ack = JSON.parse(reply.body);
    // Lose one intermediate acknowledgement and the final acknowledgement.
    // Their native effects committed first, so retry must be idempotent.
    if ((offset === 8192 || ack.complete) && !dropped.has(key)) {dropped.add(key); res.destroy(); return;}
    res.writeHead(reply.status, {'content-type': 'application/json'}); res.end(reply.body);
  } catch (error) {proxyError = error; res.destroy();}
});
proxy.listen(0, '127.0.0.1'); await once(proxy, 'listening');
let browser, page; const safety = setTimeout(() => {host.kill('SIGKILL'); proxy.closeAllConnections();}, 120000);
try {
  for (let attempt = 0; ; attempt++) {try {await get('/api/status'); break;} catch (error) {if (attempt > 100) throw error; await new Promise(r => setTimeout(r,25));}}
  browser = await ({chromium, webkit})[kind].launch(); page = await browser.newPage();
  await page.goto(`http://127.0.0.1:${proxy.address().port}`);
  await page.addScriptTag({content: extractFunction(fs.readFileSync('web/index.html', 'utf8'), 'lanClientChatsPut')});
  const began = performance.now();
  const result = await page.evaluate(async snapshot => {
    localStorage.setItem('saved-work', JSON.stringify(snapshot));
    return lanClientChatsPut(location.origin, snapshot, new AbortController().signal);
  }, snapshot);
  const duration = performance.now() - began; if (proxyError) throw proxyError;
  const visible = await get('/api/lan-client/chats');
  assert.ok(duration > 30000, `The slow complete transfer must exceed the old whole-upload lease (${duration} ms)`);
  assert.equal(result.complete, true); assert.equal(result.next, bytes.length);
  assert.equal(visible.rev, 1, 'The retried final ACK publishes only once');
  assert.deepEqual(visible.clients, [snapshot]);
  assert.equal(await page.evaluate(() => localStorage.getItem('saved-work')), JSON.stringify(snapshot));
  assert.equal(dropped.size, 2); assert.ok(receipt.requests.filter(r => r.duplicate).length >= 2);
  receipt.cases.push({name: '340+ KiB advances beyond 30 seconds; exact ACK-loss retries preserve complete UTF-8 and publish once', status: 'PASS', bytes: bytes.length, durationMs: Math.round(duration)});
  console.log('PASS',kind,receipt.cases.at(-1).name);
} catch (error) {receipt.error = error.stack; receipt.proxyError = proxyError?.stack; receipt.cases.push({name: 'slow native transfer', status: 'FAIL', error: error.stack}); process.exitCode=1; console.error(proxyError || error);}
finally {
  clearTimeout(safety); await browser?.close(); proxy.closeAllConnections(); await new Promise(resolve => proxy.close(resolve));
  if (host.exitCode === null) host.kill('SIGTERM'); await exited;
  writeArtifact(run, 'results.json', receipt); console.log('Evidence:',run);
}
