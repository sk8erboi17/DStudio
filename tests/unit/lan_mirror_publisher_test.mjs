// Execute the production mirror publisher with deterministic timers and
// SIMULATED upload/persistence notifications. This is not a browser-storage test.
import fs from 'node:fs';
import assert from 'node:assert/strict';
import {extractFunction} from '../support/real_harness.mjs';
const html = fs.readFileSync('web/index.html', 'utf8');
const source = html.slice(html.indexOf('      function lanClientSnapshot()'), html.indexOf('      async function syncLanClientMirrors()'));
let now = 0, timerId = 0;
const timers = new Map(), sends = [];
const state = {mode: true, host: 'http://first.invalid', settings: {lanClientId: 'client-one', lanClientName: 'Fixture'}, chats: [{id: 'work', mode: 'agent', transcript: 'ORIGINAL'}]};
const view = {convId: 'work', mode: 'agent', working: false, modelLabel: 'Client model', workdir: '/client/project', workingLabel: '', skillChip: ''};
const AgentView = {lanPresentation(includeElapsed = true) {return {...view, elapsedMs: includeElapsed ? now : 0};}};
const Engine = {lanClientChatsPut(host, snapshot, signal) {
  const send = {host, body: JSON.stringify(snapshot), signal}; sends.push(send);
  return new Promise((resolve, reject) => {
    send.resolve = () => resolve({ok: true}); send.reject = () => reject(Error('fixture offline'));
    signal.addEventListener('abort', () => reject(Error('fixture canceled')), {once: true});
  });
}};
const create = new Function('state', 'Engine', 'AgentView', 'performance', 'setTimeout', 'clearTimeout', `
  const SCHEMA_VERSION=2, localChats=()=>state.chats, hasContent=c=>!!c.transcript;
  const chatMode=c=>c.mode||'chat';
  const isLanClientMode=()=>state.mode, currentLanClientHost=()=>state.host;
  let saveRequested=0,historyClearedAt=0;
  ${extractFunction(html, 'debounce')}
  ${source}
  return {publish:publishLanClientMirror,save(){saveRequested++;publishLanClientMirror();}};
`);
const publisher = create(state, Engine, AgentView, {now: () => now}, (fn, delay) => {const id = ++timerId; timers.set(id, {fn, at: now + delay}); return id;}, id => timers.delete(id));
async function settle() {for (let i = 0; i < 10; i++) await Promise.resolve();}
async function advance(ms) {
  const until = now + ms;
  for (;;) {
    const next = [...timers].filter(([, t]) => t.at <= until).sort((a, b) => a[1].at - b[1].at)[0];
    if (!next) break;
    now = next[1].at; timers.delete(next[0]); next[1].fn(); await settle();
  }
  now = until; await settle();
}
publisher.publish(); await advance(1200); assert.equal(sends.length, 1);
state.chats[0].transcript = 'LATEST COMPLETE WORK'; publisher.save();
for (let i = 0; i < 100; i++) publisher.publish();
await advance(1200); assert.equal(sends.length, 1);
assert.equal(JSON.parse(sends[0].body).chats[0].transcript, 'ORIGINAL');
sends[0].resolve(); await settle(); await advance(1200);
assert.equal(sends.length, 2); assert.equal(JSON.parse(sends[1].body).chats[0].transcript, 'LATEST COMPLETE WORK');
sends[1].resolve(); await settle(); publisher.publish(); await advance(1200); assert.equal(sends.length, 2);
console.log('PASS one in-flight immutable upload and one coalesced newest snapshot');
await advance(30001); publisher.publish(); await advance(1200); assert.equal(sends.length, 3);
assert.equal(JSON.parse(sends[2].body).chats[0].transcript, 'LATEST COMPLETE WORK');
console.log('PASS unchanged successful revisions refresh after expiry to repair a restarted host');
state.host = 'http://second.invalid'; publisher.publish(); await settle(); await advance(1200);
assert.equal(sends[2].signal.aborted, true); assert.equal(sends[3].host, state.host);
sends[3].reject(); await settle(); publisher.publish(); await advance(1200);
assert.equal(sends.length, 5); assert.equal(state.chats[0].transcript, 'LATEST COMPLETE WORK');
sends[4].resolve(); await settle();
console.log('PASS destination changes cancel obsolete uploads; failed mirroring preserves local work and remains retryable');
view.working = true; view.workingLabel = 'The agent is working'; publisher.publish(); await advance(1200);
assert.equal(sends.length, 6);
assert.equal(JSON.parse(sends[5].body).chats[0].clientView.working, true);
assert.equal(JSON.parse(sends[5].body).chats[0].clientView.workdir, '/client/project');
assert.equal(JSON.parse(sends[5].body).chats[0].clientView.modelLabel, 'Client model');
sends[5].resolve(); await settle(); await advance(2000); publisher.publish(); await advance(1200);
assert.equal(sends.length, 6, 'elapsed clock changes cannot invalidate an otherwise identical snapshot');
view.working = false; publisher.publish(); await advance(1200);
assert.equal(sends.length, 7); assert.equal(JSON.parse(sends[6].body).chats[0].clientView.working, false);
assert.equal(Object.hasOwn(state.chats[0], 'clientView'), false, 'the view projection never mutates the saved conversation');
sends[6].resolve(); await settle();
console.log('PASS live presentation transitions publish without a conversation write or a clock-dependent revision');
const beforeSaves = sends.length;
for (let i = 0; i < 8; i++) {
  state.chats[0].transcript = `SAVED ${i}`; publisher.save(); await advance(750);
  sends.at(-1).resolve(); await settle();
}
assert.ok(sends.length >= beforeSaves + 3, `a client that saves every 750 ms still reaches the host (${sends.length - beforeSaves} uploads)`);
await advance(1200);
assert.equal(JSON.parse(sends.at(-1).body).chats[0].transcript, 'SAVED 7');
sends.at(-1).resolve(); await settle();
console.log('PASS continuous saves share uploads but never postpone them');
