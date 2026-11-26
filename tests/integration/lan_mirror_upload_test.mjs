// Real HTTP owner, concurrent TCP uploads and retained mirrors. No model,
// user profile, app restart, private documents or external network is involved.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import net from 'node:net';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {artifactRunDir, freePort, sleep, writeArtifact, csrfHeaders} from '../support/real_harness.mjs';
const run = artifactRunDir('lan-mirror-upload'), port = await freePort(), base = `http://127.0.0.1:${port}`;
const log = fs.openSync(path.join(run, 'host.log'), 'wx');
const host = spawn(path.resolve(process.argv[2] || 'tests/.build/dstudio-server-test'), [String(port), path.join(run, 'empty-engine')], {
  stdio: ['ignore', log, log], env: {...process.env, DS4UI_TEST_MODE: '1', DS4UI_HOST: '127.0.0.1', DS4UI_NO_WINDOW: '1',
    DS4UI_DEFER_ENGINE_START: '1', DS4UI_DATA_DIR: path.join(run, 'profile')},
});
fs.closeSync(log);
const exited = once(host, 'close'), clients = new Set();
const report = {scope: 'Real native HTTP and TCP; no inference', cases: []};
const timer = setTimeout(() => {for (const socket of clients) socket.destroy(); host.kill('SIGKILL');}, 30000);
async function request(endpoint, options = {}) {
  const res = await fetch(base + endpoint, {...options, signal: AbortSignal.timeout(1500)});
  return {status: res.status, body: await res.json()};
}
const snapshot = (text, id = 'client-safe') => JSON.stringify({clientId: id, clientName: 'Isolated fixture', chats: [{id: 'work', transcript: text}]});
const read = async () => (await request('/api/lan-client/chats')).body;
async function put(body) {return request('/api/lan-client/chats', {method: 'POST', headers: csrfHeaders, body});}
async function upload(body, {length = Buffer.byteLength(body), origin = 'http://192.168.1.20:5500'} = {}) {
  const socket = net.connect(port, '127.0.0.1'); clients.add(socket);
  let response = ''; socket.setEncoding('utf8'); socket.on('data', data => {response += data;}); socket.on('error', () => {});
  const closed = new Promise(resolve => socket.once('close', () => {clients.delete(socket); resolve(response);}));
  await once(socket, 'connect');
  socket.write(`POST /api/lan-client/chats HTTP/1.1\r\nHost: localhost\r\nOrigin: ${origin}\r\nX-Requested-With: ds4web\r\nContent-Length: ${length}\r\nConnection: close\r\n\r\n${body}`);
  return {socket, closed};
}
async function admitted(count) {
  // The owner emits admission only after creating the bounded worker lease.
  // This is the deterministic barrier: status probes cannot race ahead of it.
  for (let i = 0; i < 100; i++) {
    const logs = (await request('/api/logs?limit=512')).body.logs;
    if (logs.filter(e => e.component === 'lan-mirror' && e.message.startsWith('Admitted')).length >= count) return;
    await sleep(10);
  }
  throw Error('Upload did not reach its admission barrier');
}
async function check(name, fn) {
  const row = {name}; report.cases.push(row);
  try {await fn(); row.status = 'PASS';}
  catch (e) {row.status = 'FAIL'; row.error = e.stack; throw e;}
  finally {writeArtifact(run, 'results.json', report); console.log(row.status, name);}
}
try {
  let ready = false;
  for (let i = 0; i < 100 && !ready; i++) {try {ready = (await request('/api/status')).status === 200;} catch {} if (!ready) await sleep(25);}
  assert(ready);
  let admissions = 0;
  assert.equal((await put(snapshot('ORIGINAL WORK'))).status, 200); admissions++;
  const initial = await read();
  await check('idle connections and fragmented headers do not block an unrelated control request', async () => {
    const connect = async prefix => {
      const socket = net.connect(port, '127.0.0.1'); clients.add(socket);
      let response = ''; socket.setEncoding('utf8'); socket.on('data', chunk => {response += chunk;});
      socket.on('error', () => {});
      const closed = new Promise(resolve => socket.once('close', () => {clients.delete(socket); resolve(response);}));
      await once(socket, 'connect'); if (prefix) socket.write(prefix);
      return {socket, closed};
    };
    const idle = await connect('');
    const partial = await connect('GET /api/lan-health HTTP/1.1\r\nHost: localhost\r\n');
    assert.equal((await request('/api/status')).status, 200);
    assert.deepEqual(await read(), initial);
    partial.socket.end('Connection: close\r\n\r\n');
    assert.match(await partial.closed, /^HTTP\/1\.1 200 /);
    idle.socket.destroy(); await idle.closed;
    assert.deepEqual(await read(), initial);
  });
  await check('two blocked uploads overlap without blocking status, logs, Stop or the previous mirror', async () => {
    const a = await upload('{', {length: 65536}), b = await upload('{', {length: 65536}); admissions += 2;
    await admitted(admissions);
    assert.equal((await request('/api/status')).status, 200);
    assert.equal((await request('/api/logs')).status, 200);
    const stop = await request('/api/agent/interrupt', {method: 'POST', headers: csrfHeaders, body: '{}'});
    assert.equal(stop.status, 409); assert.equal(stop.body.error, 'agent not active', 'the control endpoint responds honestly with no engine launched');
    assert.deepEqual(await read(), initial, 'unprepared bytes cannot replace work');
    a.socket.destroy(); b.socket.destroy(); await Promise.all([a.closed, b.closed]);
    assert.deepEqual(await read(), initial, 'canceling uploads preserves the previous view');
  });
  await check('admission order prevents a late older snapshot from replacing the newer one', async () => {
    const older = snapshot('OLDER WORK'), newer = snapshot('NEWER WORK');
    const a = await upload(older.slice(0, -1), {length: Buffer.byteLength(older)}); admissions++;
    await admitted(admissions);
    const b = await upload(newer); admissions++;
    await admitted(admissions);
    assert.deepEqual(await read(), initial);
    a.socket.write('}');
    assert.match(await a.closed, /^HTTP\/1\.1 200 /);
    const response = await b.closed;
    assert.match(response, /^HTTP\/1\.1 200 /);
    assert.match(response, /Access-Control-Allow-Origin: http:\/\/192\.168\.1\.20:5500/i, 'deferred reply keeps its own Origin');
    assert.equal((await read()).clients[0].chats[0].transcript, 'NEWER WORK');
  });
  await check('invalid JSON and ambiguous client identity leave the prior revision intact', async () => {
    const before = await read();
    for (const body of ['{"clientId":"client-safe",bad}', '{"nested":{"clientId":"client-safe"},"chats":[]}',
      '{"clientId":"client-safe","clientId":"other","chats":[]}', '{"clientId":"client-safe\\u0000other"}']) {
      assert.equal((await put(body)).status, 400); admissions++;
      assert.deepEqual(await read(), before);
    }
  });
  await check('four leases bound count and bytes; overload does not block control or erase data', async () => {
    const before = await read(), held = [];
    for (let i = 0; i < 4; i++) held.push(await upload('{', {length: 16 * 1024 * 1024}));
    admissions += 4; await admitted(admissions);
    const extra = await upload(snapshot('MUST NOT COMMIT'));
    assert.match(await extra.closed, /^HTTP\/1\.1 503 /);
    assert.equal((await request('/api/status')).status, 200);
    const oversized = await upload('', {length: 16 * 1024 * 1024 + 1});
    assert.match(await oversized.closed, /^HTTP\/1\.1 413 /);
    held.forEach(c => c.socket.destroy()); await Promise.all(held.map(c => c.closed));
    assert.deepEqual(await read(), before);
    assert.equal((await put(snapshot('RECOVERED WORK'))).status, 200); admissions++;
    assert.equal((await read()).clients[0].chats[0].transcript, 'RECOVERED WORK');
  });
  await check('a stalled upload expires honestly and retains prior data', async () => {
    const before = await read(), held = await upload('{', {length: 100}); admissions++;
    await admitted(admissions);
    assert.equal((await request('/api/status')).status, 200);
    assert.match(await held.closed, /^HTTP\/1\.1 408 /);
    assert.deepEqual(await read(), before);
  });
  await check('a complete large UTF-8 snapshot survives fragmented transport byte for byte', async () => {
    const text = 'Saved work é 🦊\n'.repeat(25000), body = snapshot(text);
    const sent = await upload(body); admissions++;
    assert.match(await sent.closed, /^HTTP\/1\.1 200 /);
    assert.equal((await read()).clients[0].chats[0].transcript, text);
  });
  await check('acknowledged parts resume after truncation; duplicate final acknowledgements publish exactly once', async () => {
    const text = 'Retained tool receipt é 🦊\n'.repeat(1200), bytes = Buffer.from(snapshot(text, 'parts-client'));
    const initial = await read();
    const pathFor = offset => '/api/lan-client/chats?' + new URLSearchParams({part: 'parts-safe', client: 'parts-client', offset, total: bytes.length});
    const part = async (offset, body = bytes.subarray(offset, Math.min(offset + 8192, bytes.length))) => {
      admissions++; return request(pathFor(offset), {method: 'POST', headers: csrfHeaders, body});
    };
    let result = await part(0); assert.equal(result.status, 202); assert.equal(result.body.next, 8192);
    assert.deepEqual(await read(), initial);
    result = await part(0); assert.equal(result.status, 202); assert.equal(result.body.next, 8192);
    const broken = net.connect(port, '127.0.0.1'); clients.add(broken); broken.on('error', () => {});
    broken.resume(); // consume the error reply so FIN can complete this test socket
    await once(broken, 'connect');
    broken.write(`POST ${pathFor(8192)} HTTP/1.1\r\nHost: localhost\r\nX-Requested-With: ds4web\r\nContent-Length: 8192\r\n\r\n`);
    broken.end(bytes.subarray(8192, 8292)); admissions++;
    await once(broken, 'close'); clients.delete(broken);
    assert.deepEqual(await read(), initial);
    for (let offset = 8192; offset < bytes.length; offset += 8192) {
      result = await part(offset);
      assert.equal(result.status, offset + 8192 >= bytes.length ? 200 : 202);
      if (offset + 8192 < bytes.length) assert.deepEqual(await read(), initial);
    }
    const completed = await read();
    assert.equal(completed.clients.find(c => c.clientId === 'parts-client').chats[0].transcript, text);
    const last = Math.floor((bytes.length - 1) / 8192) * 8192;
    result = await part(last); assert.equal(result.status, 200); assert.equal(result.body.complete, true);
    assert.deepEqual(await read(), completed, 'lost final acknowledgement cannot double-publish');
    result = await request(pathFor(last).replace('total='+bytes.length, 'total='+(bytes.length+1)), {
      method: 'POST', headers: csrfHeaders, body: bytes.subarray(last)});
    assert.equal(result.status, 400); assert.deepEqual(await read(), completed);
  });
  await check('a late assembled snapshot cannot replace a newer admitted complete snapshot', async () => {
    const bytes = Buffer.from(snapshot('OLDER '.repeat(3000), 'ordering-client'));
    const pathFor = offset => '/api/lan-client/chats?' + new URLSearchParams({part: 'old-snapshot', client: 'ordering-client', offset, total: bytes.length});
    let result = await request(pathFor(0), {method: 'POST', headers: csrfHeaders, body: bytes.subarray(0,8192)}); admissions++;
    assert.equal(result.status, 202);
    assert.equal((await put(snapshot('NEWER COMMITTED', 'ordering-client'))).status, 200); admissions++;
    for (let offset = 8192; offset < bytes.length; offset += 8192) {
      result = await request(pathFor(offset), {method: 'POST', headers: csrfHeaders, body: bytes.subarray(offset, offset + 8192)}); admissions++;
    }
    assert.equal(result.status, 409);
    assert.equal((await read()).clients.find(c => c.clientId === 'ordering-client').chats[0].transcript, 'NEWER COMMITTED');
  });
  await check('shutdown cancels an owned upload without waiting for its network deadline', async () => {
    const held = await upload('{', {length: 100}); admissions++; await admitted(admissions);
    host.kill('SIGTERM'); await exited; await held.closed;
    assert.equal(host.exitCode, 0);
  });
} catch (e) {report.error = e.stack; process.exitCode = 1; console.error(e);}
finally {
  for (const socket of clients) socket.destroy();
  if (host.exitCode === null) {host.kill('SIGTERM'); await exited;}
  clearTimeout(timer); writeArtifact(run, 'results.json', report); console.log('Evidence:', run);
}
