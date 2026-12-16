import assert from 'node:assert/strict';
import fs from 'node:fs';
const runtime = fs.readFileSync('extension/search/runtime.js', 'utf8');
const html = fs.readFileSync('web/index.html', 'utf8');
// Inline module extraction is harness plumbing; assertions execute the actual
// reply lifecycle, committed message and rendered text, never source wording.
const start = html.indexOf('      async function runAssistantReply(');
const end = html.indexOf('      function renderChatIfActive(', start);
const replySource = html.slice(start, end);
const steeringStart = html.indexOf('      function withdraw(');
const steeringEnd = html.indexOf('      function attachmentContextForModel(', steeringStart);
const steeringSource = html.slice(steeringStart, steeringEnd);
const query = 'Compare the sources in at most 80 words';
const answer = 'The sources disagree on guest inclusion [F1][F2].';
let shown, chat, streaming, rendered, committed, inferenceCalls, engineStarts, announcements, request, persisted;
const turns = new Map();
const noop = () => {};
const view = { setContent: text => { rendered = text; }, finalize: noop, setActivity: noop, appendReasoning: noop };
const Store = {
  getChat: id => id === chat.id ? chat : null,
  isChatStreaming: () => Boolean(streaming), getActiveChat: () => chat,
  mkMessage: (role, content) => ({ id: 'answer', role, content }),
  appendMessage: (_id, message) => chat.messages.push(message),
  setChatStreaming: (_id, controller) => { streaming = controller; },
  setChatMeta: (_id, fields) => Object.assign(chat, fields),
  persistChatsNow: () => { persisted++; return true; },
  patchMessage: (_id, msgId, fields) => Object.assign(chat.messages.find(m => m.id === msgId), fields),
  commitMessage: (_id, msgId, fields) => { committed = fields; Object.assign(chat.messages.find(m => m.id === msgId), fields); },
  setConnection: noop,
};
const Messages = {
  renderChat: noop, beginAssistant: () => view, shouldAutoFollow: () => false, finishAutoFollow: noop,
  announce: text => announcements.push(text),
};
const Api = {
  invalidateHealth: noop,
  async *streamChat(req) { request = req; inferenceCalls++; yield { type: 'content', text: 'Ordinary streamed reply' }; yield { type: 'finish', reason: 'stop' }; },
};
const bindings = {
  Store, Messages, Api, turns, Steering: { render: () => { shown = (chat.pendingContext || []).map(m => [m.id, isWaiting('chat', m.id)]); } },
  Switcher: { ensureChatReady: async () => { engineStarts++; return {}; } },
  noopAssistantView: () => view, assistantInitialActivity: () => '',
  createContentHoldback: () => ({ push: content => ({ content }), flush: () => ({}) }),
  localNativeVisionSelected: () => false,
  testBuildHistory: chat => chat.messages.filter(m => m.role === 'user').map(m => ({ role: m.role, content: m.content })),
  extractVideoGenerationDirectiveFromAssistant: content => ({ content }),
  extractImageGenerationDirectiveFromAssistant: content => ({ content }),
  extractGeneratedFilesFromAssistant: content => ({ content, files: [] }),
  normalizeAssistantDiagramFences: text => text, runawayAsciiDiagramCutoff: () => -1,
  researchReportFilename: () => 'research.md', openGeneratedFilesCanvas: noop,
  webQueryForMessage: message => message.content,
};
const { runReply, withdraw, isWaiting } = new Function(...Object.keys(bindings), `${runtime}\nbuildHistory = testBuildHistory;\n${steeringSource}\n${replySource}\nreturn { runReply: runAssistantReply, withdraw, isWaiting };`)(...Object.values(bindings));
function reset(web) {
  streaming = null; rendered = null; committed = null; inferenceCalls = 0; engineStarts = 0; announcements = [];
  request = null; persisted = 0; turns.clear();
  chat = { id: 'chat', messages: [{ id: 'question', role: 'user', content: query, web }] };
}
const reviewed = {
  mode: 'research', report: answer, elapsedMs: 2000, sources: [{ url: 'https://example.test/' }],
  reportQuality: { deliveryVersion: 1, reviewedText: answer, request: query, ok: true, audit: { ok: true } },
};
reset(reviewed);
await runReply('chat', 'question', {});
assert.equal(rendered, answer);
assert.equal(committed.content, answer);
assert.equal(committed.researchReport.markdown, answer);
assert.equal(committed.finishReason, 'stop');
assert.equal(committed.error, null);
assert.ok(committed.elapsedMs >= 2000, 'Direct delivery must not hide time spent collecting and reviewing evidence');
assert.equal(streaming, null);
assert.equal(inferenceCalls, 0, 'A reviewed answer must not be rewritten after its checks');
assert.equal(engineStarts, 0, 'Delivering prepared evidence does not require another model start');

for (const web of [
  { ...reviewed, report: answer + ' unreviewed addition' },
  { ...reviewed, stopReason: 'Evidence budget ended' },
  { ...reviewed, reportQuality: { ...reviewed.reportQuality, ok: false } },
  { ...reviewed, reportQuality: { ...reviewed.reportQuality, audit: null } },
]) {
  reset(web); await runReply('chat', 'question', {});
  assert.equal(committed.finishReason, 'incomplete');
  assert.equal(committed.error.type, 'research-review');
  assert.equal(inferenceCalls, 0);
  assert.deepEqual(announcements, ['Response incomplete']);
}
for (const web of [undefined, { mode: 'search' }, { mode: 'research', report: 'Legacy report' }]) {
  reset(web); await runReply('chat', 'question', {});
  assert.equal(committed.content, 'Ordinary streamed reply');
  assert.equal(inferenceCalls, 1, 'Ordinary Chat/Search and legacy contexts keep their original streaming path');
  assert.equal(engineStarts, 1);
}
reset(reviewed);
const context = { id: 'context', role: 'user', content: 'Also compare the family plan.' };
chat.pendingContext = [context];
turns.set('chat', { id: 'live-turn', pending: [context], cancelled: false });
await runReply('chat', 'question', {});
assert.equal(inferenceCalls, 1, 'a new appended request must not receive the old reviewed answer unchanged');
assert.equal(request.messages.at(-1).content, context.content);
assert.equal(chat.messages.filter(m => m.id === context.id).length, 1, 'append pending context once');
assert.deepEqual(chat.pendingContext, []);
assert.equal(persisted, 1);
assert.equal(committed.content, 'Ordinary streamed reply');
assert.equal(committed.researchReport, undefined, 'old report provenance must not be attached to a new unchecked answer');
assert.equal(turns.size, 0);

reset(reviewed);
chat.pendingContext = [context];
turns.set('chat', { id: 'cancelled-turn', pending: [context], cancelled: true });
await runReply('chat', 'question', {});
assert.equal(committed.content, answer);
assert.equal(inferenceCalls, 0);
assert.equal(chat.messages.filter(m => m.id === context.id).length, 0);
assert.deepEqual(chat.pendingContext, [context], 'cancelled/unconfirmed context remains available for recovery');
// Two messages wait for this turn and one is withdrawn before it is read.
reset(undefined);
const kept = { id: 'kept', role: 'user', content: 'Keep the table short.' }, dropped = { id: 'dropped', role: 'user', content: 'Add ten more rows.' };
chat.pendingContext = [dropped, kept];
turns.set('chat', { id: 'live-turn', pending: [dropped, kept], cancelled: false });
assert.equal(withdraw('chat', 'dropped'), true);
assert.equal(withdraw('chat', 'dropped'), false, 'a second click changes nothing');
await runReply('chat', 'question', {});
assert.equal(request.messages.at(-1).content, kept.content);
assert.equal(request.messages.some(m => m.content === dropped.content), false, 'a withdrawn message never reaches the model');
assert.deepEqual(chat.messages.filter(m => m.role === 'user').map(m => m.id), ['question', 'kept']);
assert.deepEqual(chat.pendingContext, []);
assert.deepEqual(shown, [], 'nothing is listed as waiting once the answer is complete');
assert.equal(withdraw('chat', 'kept'), false, 'a message already in the conversation cannot be withdrawn');
// Only what the running answer will read is waiting; the list is drawn again
// when the turn closes without reading it.
reset(reviewed);
chat.pendingContext = [dropped, kept];
const stopped = { id: 'stopped-turn', pending: [kept], cancelled: false };
turns.set('chat', stopped);
assert.deepEqual([isWaiting('chat', 'dropped'), isWaiting('chat', 'kept')], [false, true]);
stopped.cancelled = true;
await runReply('chat', 'question', {});
assert.deepEqual(shown, [['dropped', false], ['kept', false]], 'a stopped turn leaves its messages saved, not waiting');
console.log('research_reply_delivery: exact reviewed bytes, incomplete status, no second inference, ordinary Chat/Search and real steering dequeue/provenance preserved (simulated model)');
