// Execute the shared production runtime transport with SIMULATED host frames.
// No model inference or actual tool mutation; existing native runtime suites
// separately exercise tools and saved transcript restoration.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';
const binary = path.resolve(process.argv[2]), run = artifactRunDir('remote-lan-recovery');
const frame = e => '\x1e' + JSON.stringify(e) + '\n';
const cases = [
  {name: 'upload-reset', error: 'failed to send LAN model request (errno=54: Connection reset by peer)', recover: true},
  {name: 'old-host-upload-error', error: 'failed to send LAN model request', recover: true},
  {name: 'connection-refused', error: 'could not connect to LAN model host', recover: true},
  {name: 'dns-error', error: 'could not resolve LAN model host', recover: true},
  {name: 'exhausted', error: 'failed to send LAN model request', exhausted: true},
  {name: 'stop-during-backoff', error: 'failed to send LAN model request', stop: true},
  {name: 'received-text-is-never-replayed', error: 'failed to send LAN model request', partial: true},
  {name: 'received-preview-is-never-replayed', error: 'failed to send LAN model request', preview: true},
  {name: 'allocation-failure', error: 'could not prepare LAN model request headers/body'},
  {name: 'internal-pipe-failure', error: 'failed to send internal model request to DStudio'},
  {name: 'explicit-http-error', error: 'LAN model returned HTTP 403'},
  {name: 'cloud-is-not-retried-as-lan', error: 'failed to send LAN model request', cloud: true},
];
const report = {scope: 'Shared native runtime transport; SIMULATED host, no inference', cases: []};
for (const protocol of ['legacy', 'structured']) for (const test of cases) {
  const row = {name: test.name, protocol}; report.cases.push(row);
  const child = spawn(binary, [test.cloud ? 'https://fixture.invalid' : 'http://127.0.0.1:1', protocol], {stdio: ['pipe', 'pipe', 'pipe']});
  const closed = once(child, 'close');
  let stdout = '', stderr = '', tail = '', failure, result;
  const requests = [], notices = [];
  child.stdout.setEncoding('utf8'); child.stderr.setEncoding('utf8'); child.stderr.on('data', d => {stderr += d;});
  const timer = setTimeout(() => {failure = Error('Bounded transport fixture timed out'); child.kill('SIGKILL');}, 10000);
  child.stdout.on('data', bytes => {
    stdout += bytes; tail += bytes; const lines = tail.split('\n'); tail = lines.pop();
    try {for (const line of lines) {
      if (!line.startsWith('\x1e')) continue;
      const event = JSON.parse(line.slice(1));
      if (event.type === 'runtime_notice') {
        notices.push(event);
        if (test.stop) child.stdin.write(frame({type: 'control', name: 'interrupt'}));
      }
      if (event.type === 'probe_result') result = event;
      if (event.type !== 'model_request') continue;
      requests.push(event);
      assert(requests.length <= 4, 'bounded retry count');
      if (requests.length === 1 || test.exhausted) {
        let before = '';
        if (test.partial) before = frame({type: 'model_delta', id: event.id, kind: 'content', text: 'Already delivered.'});
        if (test.preview) before = frame({type: 'model_tool_delta', id: event.id, index: 0, name: 'write', text: '{"path":'});
        child.stdin.write(before + frame({type: 'model_error', id: event.id, error: test.error}));
      } else {
        assert(test.recover, 'only retryable setup failures can issue another request');
        assert.equal(event.body, requests[0].body, 'retry keeps every request byte, prior message, model and sampling setting');
        assert.notEqual(event.id, requests[0].id, 'new attempt has a distinct transport identity');
        // Late frames from the superseded request must never publish content.
        child.stdin.write(frame({type: 'model_delta', id: requests[0].id, kind: 'content', text: 'STALE'}) +
          frame({type: 'model_delta', id: event.id, kind: 'content', text: 'Recovered.'}) +
          frame({type: 'model_done', id: event.id, text: 'stop'}));
      }
    }} catch (e) {failure = e; child.kill('SIGKILL');}
  });
  try {
    const [code, signal] = await closed;
    if (failure) throw failure;
    assert.equal(code, 0, stderr); assert.equal(signal, null); assert(result);
    assert.equal(requests.length, test.recover ? 2 : test.exhausted ? 4 : 1);
    assert.equal(result.rc, test.recover ? 0 : test.stop ? 2 : 1);
    assert.equal(notices.length, test.recover || test.stop ? 1 : test.exhausted ? 3 : 0);
    const deltas = stdout.split('\n').filter(l => l.startsWith('\x1e')).map(l => JSON.parse(l.slice(1))).filter(e => e.type === 'probe_delta');
    assert(!deltas.some(e => e.text.includes('STALE')), 'late response never reaches the consumer');
    assert.equal(deltas.map(e => e.text).join(''), test.recover ? 'Recovered.' : test.partial ? 'Already delivered.' : '');
    if (test.recover) assert.equal(result.error, '', 'a recovered error cannot mark a successful turn failed');
    else if (!test.stop) assert.equal(result.error, test.error);
    row.status = 'PASS';
  } catch (e) {row.status = 'FAIL'; row.error = e.stack; process.exitCode = 1;}
  finally {
    clearTimeout(timer); row.requests = requests.length;
    fs.writeFileSync(path.join(run, `${protocol}-${test.name}.stdout`), stdout);
    fs.writeFileSync(path.join(run, `${protocol}-${test.name}.stderr`), stderr);
    writeArtifact(run, 'results.json', report); console.log(row.status, protocol, test.name);
  }
}
console.log('Evidence:', run);
