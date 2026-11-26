// Execute bare make into an isolated bundle, rather than assuming target order
// from source text. No application launch, model, user bundle or profile writes.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {spawnSync} from 'node:child_process';
import {artifactRunDir, writeArtifact} from '../support/real_harness.mjs';
assert.equal(process.platform, 'darwin', 'This gate verifies the macOS default app build');
const run = artifactRunDir('default-app-build'), app = path.join(run, 'DStudio.app');
const report = {scope: 'Actual bare make and signed bundle; no application/model launch', app};
const supplemental = path.join(run, 'inspect.mk');
fs.writeFileSync(supplemental, 'inspect-selected-goal:\n\t@echo $(.DEFAULT_GOAL)\n');
const env = {...process.env, MAKEFLAGS: '', MFLAGS: '', MAKELEVEL: '', MAKEOVERRIDES: ''};
try {
  const goal = spawnSync('make', ['-s', '--no-print-directory', '-f', 'Makefile', '-f', supplemental, 'inspect-selected-goal'], {env, encoding: 'utf8'});
  assert.equal(goal.status, 0, goal.stderr); assert.equal(goal.stdout.trim(), 'all');
  const built = spawnSync('make', [`APPDIR=${app}`], {env, encoding: 'utf8', timeout: 300000, maxBuffer: 4 * 1024 * 1024});
  fs.writeFileSync(path.join(run, 'make.log'), (built.stdout || '') + (built.stderr || ''));
  assert.equal(built.status, 0, built.error?.message || built.stderr);
  for (const file of ['Contents/MacOS/DStudio', 'Contents/Info.plist', 'Contents/Resources/DStudio/extension/remote/dstudio_remote_llm.c'])
    assert(fs.statSync(path.join(app, file)).size > 0, `Missing app output ${file}`);
  const signed = spawnSync('codesign', ['--verify', '--deep', '--strict', app], {encoding: 'utf8'});
  assert.equal(signed.status, 0, signed.stderr);
  report.status = 'PASS'; console.log('PASS bare make produces the signed .app with its support resources');
} catch (e) {report.status = 'FAIL'; report.error = e.stack; process.exitCode = 1; console.error(e);}
finally {writeArtifact(run, 'results.json', report); console.log('Evidence:', run);}
