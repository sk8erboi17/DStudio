// Exact isolated ds4 main/Laguna sources, production cache-index functions and
// actual saved remote-session restoration across a changed endpoint. No model
// weights, private cache files or existing engine checkouts are modified.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {spawnSync} from 'node:child_process';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';
const engines = process.argv.slice(2).map(p => fs.realpathSync(p));
assert.equal(engines.length, 2, 'Supply main and Laguna isolated CPU build directories');
const run = artifactRunDir('lan-cache-reconnect'), report = {scope: 'Native cache-index fixtures and saved transcripts; SIMULATED model replies, no tensor/inference claim', rows: []};
const objects = ['ds4_cpu.o', 'ds4_distributed.o', 'ds4_tp.o', 'ds4_ssd.o', 'ds4_layer_pack.o', 'ds4_kvstore.o', 'ds4_help.o', 'ds4_gpu_args_cpu.o'];
function command(label, cmd, args) {
  const result = spawnSync(cmd, args, {encoding: 'utf8', timeout: 120000, maxBuffer: 4 * 1024 * 1024});
  fs.writeFileSync(path.join(run, label + '.log'), (result.stdout || '') + (result.stderr || ''));
  assert.equal(result.status, 0, result.error?.message || result.stderr + result.stdout);
}
try {
  for (const [i, engine] of engines.entries()) {
    const name = i ? 'laguna' : 'main', probe = path.join(run, name + '-cache-probe');
    command(name + '-build', process.env.CC || 'cc', ['-O1', '-std=c11', '-DDS4_NO_GPU', '-I' + engine,
      'tests/support/ds4_lan_cache_probe.c', ...objects.map(f => path.join(engine, f)),
      ...(fs.existsSync(path.join(engine, 'ds4_image.c')) ? [path.join(engine, 'ds4_image.o')] : []), path.join(engine, 'rax.c'), '-framework', 'Accelerate', '-lm', '-lpthread', '-o', probe]);
    command(name + '-cache-index', probe, []);
    command(name + '-client-restore', process.execPath, ['tests/integration/remote_session_restore_test.mjs', path.join(engine, 'ds4-agent-jsonl')]);
    command(name + '-design-restore', process.execPath, ['tests/integration/design_remote_session_test.mjs', path.join(engine, 'ds4-design')]);
    report.rows.push({engine: name, status: 'PASS'}); writeArtifact(run, 'results.json', report);
    console.log('PASS', name, 'cache identity and restored conversations across changed endpoint');
  }
} catch (e) {report.error = e.stack; process.exitCode = 1; console.error(e);}
finally {writeArtifact(run, 'results.json', report); console.log('Evidence:', run);}
