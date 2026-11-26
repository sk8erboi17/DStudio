// Actual Agent/Cowork/Design tool effects and saved conversations. Host replies
// are SIMULATED. No model weights, user's files or running app are touched.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';
const engines = process.argv.slice(2).map(p => fs.realpathSync(p));
assert(engines.length, 'Supply isolated engine build directories');
const run = artifactRunDir('remote-runtime-lan-recovery'), report = {scope: 'Actual native tools and transcripts; SIMULATED model frames, no inference', rows: []};
const frame = e => '\x1e' + JSON.stringify(e) + '\n';
const invoke = (name, args) => `<｜DSML｜invoke name="${name}">` + Object.entries(args).map(([k, v]) =>
  `<｜DSML｜parameter name="${k}" string="true">${v}</｜DSML｜parameter>`).join('') + '</｜DSML｜invoke>';
const batch = calls => '<｜DSML｜tool_calls>' + calls.join('') + '</｜DSML｜tool_calls>';
const CONTENT = 'PRESERVE_COMPLETED_WORK é 🦊';
for (const engine of engines) for (const mode of ['agent', 'cowork', 'design']) for (const protocol of ['dsml', 'openai']) for (const exhausted of [false, true]) {
  const row = {engine, mode, protocol, exhausted}; report.rows.push(row);
  const work = path.join(run, String(report.rows.length)); fs.mkdirSync(work);
  const binary = path.join(engine, mode === 'design' ? 'ds4-design' : 'ds4-agent-jsonl');
  const child = spawn(binary, ['--jsonl', '--remote-base-url', 'http://127.0.0.1:1', '--remote-model', 'fixture', '--nothink', '-c', '16384', '-n', '512',
    ...(mode === 'design' ? ['--workspace', work] : ['--non-interactive', '--chdir', work])], {
    cwd: work, stdio: ['pipe', 'pipe', 'pipe'], env: {...process.env, DS4UI_RUNTIME_NAME: mode, DS4UI_REMOTE_TOOL_PROTOCOL: protocol,
      DSTUDIO_STEER_PORT: '', DSTUDIO_STEER_KEY: '', DS4UI_SESSION_CACHE_DIR: path.join(work, 'sessions'), DSTUDIO_DESIGN_CACHE_DIR: path.join(work, 'cache')},
  });
  const closed = once(child, 'close');
  let stdout = '', stderr = '', tail = '', failure, started = false, resumed = false, requests = 0, capturedStat, recoveryBody;
  const timer = setTimeout(() => {failure = Error('Native recovery fixture timed out'); child.kill('SIGKILL');}, 15000);
  const text = (id, value) => frame({type: 'model_delta', id, kind: 'content', text: value}) + frame({type: 'model_done', id, text: 'stop'});
  child.stdout.setEncoding('utf8'); child.stderr.setEncoding('utf8');
  child.stdout.on('data', bytes => {
    stdout += bytes; tail += bytes; const lines = tail.split('\n'); tail = lines.pop();
    try {for (const line of lines) {
      const at = line.indexOf('\x1e'); if (at < 0) continue;
      const e = JSON.parse(line.slice(at + 1)); if (e.type !== 'model_request') continue;
      requests++; assert(requests <= (exhausted ? 6 : 4));
      if (requests === 1) {
        const calls = [];
        if (mode === 'design') calls.push(['todo_write', {todos: JSON.stringify([{text: 'Save stable.txt', status: 'completed'}])}]);
        calls.push(['write', {path: 'stable.txt', content: CONTENT}]);
        if (protocol === 'dsml') child.stdin.write(text(e.id, batch(calls.map(([name, args]) => invoke(name, args)))));
        else child.stdin.write(frame({type: 'model_tool_calls', id: e.id, text: JSON.stringify(calls.map(([name, args], i) =>
          ({id: `committed-${i}`, type: 'function', function: {name, arguments: JSON.stringify(args)}})))}) + frame({type: 'model_done', id: e.id, text: 'tool_calls'}));
      } else if (!resumed && (requests === 2 || exhausted)) {
        assert.equal(fs.readFileSync(path.join(work, 'stable.txt'), 'utf8'), CONTENT);
        const stat = fs.statSync(path.join(work, 'stable.txt'), {bigint: true});
        capturedStat ||= [String(stat.ino), String(stat.mtimeNs)];
        assert.deepEqual([String(stat.ino), String(stat.mtimeNs)], capturedStat);
        recoveryBody ||= e.body; assert.equal(e.body, recoveryBody, 'transport recovery cannot rewrite the committed transcript');
        child.stdin.write(frame({type: 'model_error', id: e.id, error: 'failed to send LAN model request'}));
      } else {
        if (!resumed) assert.equal(e.body, recoveryBody);
        const body = JSON.parse(e.body);
        assert(body.messages.some(m => m.role === 'tool' && /stable\.txt|Wrote|written/i.test(m.content)), 'the committed tool receipt remains in the next request');
        child.stdin.write(text(e.id, 'The saved work remains available.'));
      }
    }} catch (e) {failure = e; child.kill('SIGKILL');}
  });
  child.stderr.on('data', bytes => {
    stderr += bytes;
    const waiting = (stderr.match(/\+DWARFSTAR_WAITING/g) || []).length;
    if (waiting && !started) {started = true; child.stdin.write('Write stable.txt using the tool, then summarize.\n');}
    else if (waiting >= 2 && !resumed) {
      try {
        assert.equal(fs.readFileSync(path.join(work, 'stable.txt'), 'utf8'), CONTENT);
        const stat = fs.statSync(path.join(work, 'stable.txt'), {bigint: true});
        assert.deepEqual([String(stat.ino), String(stat.mtimeNs)], capturedStat, 'a committed file was not written twice');
        assert.equal((stderr.match(/\+DSTUDIO_TURN_ERROR/g) || []).length, exhausted ? 1 : 0);
        const sessionDir = path.join(work, mode === 'design' ? 'cache' : 'sessions', 'remote-sessions');
        const savedFiles = fs.readdirSync(sessionDir).filter(f => f.endsWith('.jsonl'));
        assert.equal(savedFiles.length, 1, 'one durable session remains after the turn');
        const records = fs.readFileSync(path.join(sessionDir, savedFiles[0]), 'utf8').trim().split('\n').map(line => JSON.parse(line));
        const savedMessages = mode === 'design'
          ? JSON.parse('[' + records[1].messages + ']')
          : records.slice(1).flatMap(record => record.raw ? JSON.parse('[' + record.raw + ']') : [record]);
        const expectedMessages = JSON.parse(recoveryBody).messages.slice(1);
        if (!exhausted) expectedMessages.push({role: 'assistant', content: 'The saved work remains available.'});
        assert.deepEqual(savedMessages, expectedMessages, 'the durable session retains every prior message and tool receipt exactly');
        resumed = true; child.stdin.write('Keep the existing file. Briefly acknowledge the preserved work.\n');
      } catch (e) {failure = e; child.kill('SIGKILL');}
    } else if (waiting >= 3) child.stdin.end();
  });
  try {
    const [code, signal] = await closed; if (failure) throw failure;
    assert.equal(code, 0, stderr); assert.equal(signal, null);
    assert.equal(requests, exhausted ? 6 : 4);
    assert.equal((stdout.match(/"state":"error"/g) || []).length, exhausted ? 1 : 0);
    assert.equal(fs.readFileSync(path.join(work, 'stable.txt'), 'utf8'), CONTENT);
    row.status = 'PASS';
  } catch (e) {row.status = 'FAIL'; row.error = e.stack; process.exitCode = 1;}
  finally {
    clearTimeout(timer); row.requests = requests;
    fs.writeFileSync(path.join(work, 'stdout.txt'), stdout); fs.writeFileSync(path.join(work, 'stderr.txt'), stderr);
    writeArtifact(run, 'results.json', report); console.log(row.status, path.basename(engine), mode, protocol, exhausted ? 'exhausted/resume' : 'recovered');
  }
}
console.log('Evidence:', run);
