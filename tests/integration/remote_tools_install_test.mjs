// A remote model's Agent still runs its tools on this computer. When no local
// ds4 checkout exists, a launch installs the pinned sources that ship with
// DStudio and builds the runtime from them. Real host, installer and build;
// the remote address is a loopback server that only counts requests, so there
// is no model, no weights and no inference.
//   node tests/integration/remote_tools_install_test.mjs <dstudio-server-test>
import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';
import { artifactRunDir, csrfHeaders, freePort, sleep, writeArtifact } from '../support/real_harness.mjs';

const root = path.resolve(import.meta.dirname, '../..'), binary = fs.realpathSync(process.argv[2]);
const run = artifactRunDir('remote-tools-install');
const pinned = JSON.parse(fs.readFileSync(path.join(root, 'src/engines/manifest.json'), 'utf8')).engines.main.commit;
const receipt = { scope: 'Real host, bundled source installer and Agent build; no model or inference', cases: [] };
const remote = http.createServer((req, res) => { req.resume(); res.writeHead(503).end(); }).listen(0, '127.0.0.1');
await once(remote, 'listening');
const hosts = [];

async function startHost(name, engine) {
  const port = await freePort(), base = `http://127.0.0.1:${port}`, home = path.join(run, name), workspace = path.join(home, 'workspace');
  fs.mkdirSync(workspace, { recursive: true });
  const log = fs.openSync(path.join(run, `${name}.log`), 'wx');
  const child = spawn(binary, [String(port), engine], { cwd: root, detached: true, stdio: ['ignore', log, log],
    env: { ...process.env, HOME: home, DS4UI_DATA_DIR: path.join(home, 'data'), DS4UI_TEST_MODE: '1', DS4UI_NO_WINDOW: '1',
      DS4UI_DEFER_ENGINE_START: '1', DS4UI_HOST: '127.0.0.1', DS4UI_ENGINE_PORT: '' } });
  fs.closeSync(log); hosts.push(child);
  const request = async (endpoint, body) => {
    const res = await fetch(base + endpoint, { method: body === undefined ? 'GET' : 'POST', headers: csrfHeaders,
      body: body === undefined ? undefined : JSON.stringify(body) });
    return { status: res.status, body: await res.json() };
  };
  const status = async () => (await request('/api/status')).body;
  await until(async () => { try { return !!(await status()); } catch { return false; } }, `${name} listens`, child);
  return { child, request, status, stop: () => request('/api/stop', {}),
    start: (id) => request('/api/start', { mode: 'agent', model: 'standard', variant: 'flash', ctx: 4096, power: 100, think: 'off',
      workdir: workspace, modelBackend: 'remote', remoteBaseUrl: `http://127.0.0.1:${remote.address().port}`, remoteModel: 'ds4', launchRequestId: id }) };
}
// Building has no time limit of its own; the host's exit ends every wait.
async function until(check, message, child) {
  for (;;) {
    const value = await check();
    if (value) return value;
    assert.equal(child.exitCode, null, `the host exited before: ${message}`);
    await sleep(60);
  }
}
const listing = (dir) => fs.readdirSync(dir, { recursive: true }).sort();
async function check(name, fn) {
  const row = { name, status: 'FAIL' }; receipt.cases.push(row);
  try { await fn(row); row.status = 'PASS'; console.log('PASS', name); }
  catch (error) { row.error = String(error.stack || error); console.log('FAIL', name, '\n', row.error); process.exitCode = 1; }
  writeArtifact(run, 'results.json', receipt);
}

try {
  const missing = path.join(run, 'engine with spaces', 'ds4');
  fs.mkdirSync(path.dirname(missing));
  const host = await startHost('missing', missing);
  const ready = () => until(async () => { const s = await host.status(); return s.running && s.ready && s.mode === 'agent' && !s.launchTaskId; }, 'the Agent is ready', host.child);

  await check('canceling while the sources are installed leaves no partial checkout', async (row) => {
    const started = host.start('canceled');
    await until(async () => (await host.status()).launchRequestId === 'canceled', 'the launch is prepared', host.child);
    row.cancel = await host.request('/api/stop', {});
    row.start = await started;
    assert.equal(row.start.status, 409, JSON.stringify(row.start.body));
    assert.equal((await host.status()).running, false);
    await until(() => spawnSync('pgrep', ['-P', String(host.child.pid)]).status === 1, 'the installer and its worker are gone', host.child);
    if (fs.existsSync(missing)) // published whole just before the stop arrived
      assert.equal(JSON.parse(fs.readFileSync(path.join(missing, '.dstudio-source.json'), 'utf8')).commit, pinned);
    else assert.deepEqual(listing(path.dirname(missing)).filter((file) => !file.startsWith('.')), [], 'nothing visible is left');
    fs.rmSync(missing, { recursive: true, force: true });
  });

  await check('a missing ds4 is installed from the bundled sources and the Agent starts', async (row) => {
    let responsive = 0;
    const started = host.start('install').then((value) => { row.start = value; });
    while (!row.start) { await host.status(); responsive++; await Promise.race([started, sleep(250)]); }
    assert.equal(row.start.status, 200, JSON.stringify(row.start.body));
    row.statusRepliesWhilePreparing = responsive;
    assert.ok(responsive > 1, 'the host answers while the runtime is prepared');
    await ready();
    const source = JSON.parse(fs.readFileSync(path.join(missing, '.dstudio-source.json'), 'utf8'));
    assert.deepEqual([source.engine, source.commit], ['main', pinned]);
    assert.ok(fs.statSync(path.join(missing, 'ds4-agent-jsonl')).mode & 0o100, 'the tools runtime was built');
    assert.deepEqual(listing(missing).filter((file) => file.endsWith('.gguf')), [], 'no model weights');
  });

  await check('the next launch uses that checkout and does not install it again', async () => {
    const file = path.join(missing, '.dstudio-source.json'), before = fs.statSync(file, { bigint: true });
    await host.stop();
    await until(async () => !(await host.status()).running, 'the Agent stops', host.child);
    const again = await host.start('again');
    assert.equal(again.status, 200, JSON.stringify(again.body));
    await ready();
    const after = fs.statSync(file, { bigint: true });
    assert.deepEqual([after.ino, after.mtimeNs], [before.ino, before.mtimeNs]);
    await host.stop();
  });

  await check('a folder that holds other data is refused and left as it is', async (row) => {
    const occupied = path.join(run, 'occupied');
    fs.mkdirSync(path.join(occupied, 'gguf'), { recursive: true });
    fs.writeFileSync(path.join(occupied, 'gguf/model.gguf'), 'fixture, not weights\n');
    const before = listing(occupied), other = await startHost('occupied-host', occupied);
    row.start = await other.start('occupied');
    assert.equal(row.start.status, 409, JSON.stringify(row.start.body));
    assert.match(JSON.stringify(row.start.body), /contains local data; DStudio left it unchanged/, 'the user is told why');
    assert.deepEqual(listing(occupied), before);
    assert.equal(fs.readFileSync(path.join(occupied, 'gguf/model.gguf'), 'utf8'), 'fixture, not weights\n');
    assert.equal((await other.status()).running, false);
  });
} finally {
  for (const child of hosts) if (child.exitCode === null) { const gone = once(child, 'exit'); child.kill('SIGTERM'); await Promise.race([gone, sleep(8000)]); if (child.exitCode === null && child.signalCode === null) child.kill('SIGKILL'); }
  remote.close();
  console.log('Evidence:', path.relative(root, run));
}
