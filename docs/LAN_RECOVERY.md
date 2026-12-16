# LAN interruptions and retained work

Slow uploads of a client's conversation mirror must not block model requests,
status, logs or Stop. The mirror is a derived, in-memory view on the host. The
client's saved conversation and files remain the sources for recovering work;
a received mirror or a resident KV cache is not a durable-save receipt.

Accepted sockets first enter bounded nonblocking header staging: at most sixteen
connections and 1 MiB of header buffers. Idle browser preconnections and
fragmented tunnel headers cannot block the HTTP owner. Only complete headers
enter the existing authenticated route, at most one per owner pass; body bytes
already received are preserved. Header reception has a five-second idle and
thirty-second total network lease. Overload returns 503, oversized headers 431,
and expired headers 408. Shutdown closes all candidates. Forked workers retire
inherited header/mirror descriptors without taking locks or freeing shared
allocator state; they retain only their own routed request.

The HTTP owner now admits up to four mirror uploads, reserving at most 64 MiB
of candidate body storage. Detached workers receive and validate at most 16 MiB
per upload outside the control loop, plus at most 64 KiB of initial transport
staging per upload. There is no unbounded waiting queue:
overload returns 503. Uploads expire after five seconds without bytes or thirty
seconds of total upload time. These are mirror-network bounds, not model-work
deadlines. Owner-side publication follows admission order and rechecks
cancellation. Invalid, incomplete or canceled candidates leave the previous
mirror unchanged; shutdown cancels outstanding uploads. A slow earlier upload
can delay later mirror acknowledgements within these bounds, while unrelated
control and model traffic remain available.

The client keeps one upload in flight and one pending notification. It takes
the newest snapshot after the admitted upload settles, skips unchanged
successful revisions for up to thirty seconds, and cancels the old destination after a host/client
change. Saves within 1.2 seconds share one upload and never postpone it: the
earlier trailing delay was restarted by every save, so a client that checked a
waiting message every 750 ms stopped reaching the host until that message was
taken up. Checking a message that is still waiting no longer saves the
conversation either.
Failed mirroring does not change local persistence. Metadata is copied
shallowly immediately before serialization, avoiding an extra full JSON
encode/decode of every transcript.
The periodic refresh repairs a host restart at the same address: an unchanged
client revision is never treated as proof that a volatile host mirror survives.
The browser transport observes native upload progress. Positive byte progress
renews a five-second idle lease; duplicate progress cannot keep a stalled upload
alive. After upload completion, a bounded acknowledgement lease covers the
host's thirty-second receive bound plus five seconds for transport/dispatch.
The previous fixed eight-second request abort could repeatedly cut off a valid
tunnel upload before the complete snapshot arrived. HTTP rejection, destination
cancellation and missing acknowledgement remain explicit failures. Owner logs
record received/expected byte counts and HTTP outcome without transcript text.

For snapshots above 8 KiB, the current browser sender uses sequential 8 KiB
UTF-8 parts instead of a single large request. The query protocol carries a
random immutable snapshot ID, client ID, byte offset and total byte count.
The existing LAN POST allowlist/CSRF/CORS boundary still applies. Each part has
the same bounded network lease; a slow complete snapshot can span many leases
without losing confirmed bytes. At most three exact retries per part are
allowed after network/408/503 failures. Other rejection is terminal. A restarted
host can request one bounded restart from offset zero. There is no retry of a
model request or tool in this mirror-only protocol.

The host permits four receiving transfers and eight bounded active/completed
receipts. Receiving candidates share the upload pool's 64 MiB reservation and
16 MiB per-snapshot ceiling; a transfer has at most 2048 parts. Only one worker
owns a transfer candidate at a time. Workers allocate/copy/validate privately,
then the owner publishes its offset receipt. Duplicate bytes must match; gaps,
changed identities/totals or conflicting final bytes are rejected. Final JSON
and client identity are validated before atomic whole-snapshot publication.
Its original admission generation is checked against newer committed snapshots.
The host never displays partial JSON. A completed receipt stores only the last
part's SHA-256 and offset/length, so a lost final acknowledgement can be retried
without another publication or a second transcript copy. Entries expire after
90 seconds idle and are all retired at shutdown. Small snapshots and older
clients retain the legacy endpoint; both peers must be updated to use parts.

Host supervision uses the client's raw native transcript and the same
AgentView renderer and CSS as Agent, Cowork and Design. It no longer converts
tool events into a simplified Chat view. Thinking disclosures, tool timelines,
file diffs, results, Markdown, retry notices and failed receipts use the same
components. The combined host sidebar selects the original conversation mode.
New snapshots refresh the selected conversation without reopening it.

A small, volatile client presentation carries the model/workspace labels,
working flag, elapsed time, skill chip and the request the client has sent but
its runtime has not started. It is not persisted into the client's
conversation and never binds the host to a local engine session. The host's
composer, model/reasoning controls, question submission and workspace actions
remain read-only. The locked composer names the computer to write from. The IDE,
Blueprint and analysis buttons and the session commands, which work only on the
client, are not offered on the host.

The person at the host can tell, for every client conversation:

- **What it is.** The list shows the conversation title in full width, with the
  mode and client name below it.
- **Whether it is running.** An Agent, Cowork, Design, Chat or Learn turn marks
  its row as working. An open conversation stays on its latest action until the
  reader scrolls up, and resumes at the end.
- **What is waiting.** Messages written during a turn and not yet taken up by
  the model, saved Chat context, Learn notes and a request whose runtime is
  still starting are shown as pending, with their count in the list. Waiting
  messages sit in a tray on the composer's top edge, drawn as on the client. An
  unconfirmed delivery keeps its warning. The host can copy these messages; only
  the client can edit, cancel, dismiss or resend them.
- **Whether the client still answers.** A connected client republishes at least
  every thirty seconds. After ninety seconds without a snapshot the host keeps
  the last state readable but says there are no updates, instead of showing it
  as running with an advancing clock.

Turning the LAN off returns the host to its own latest Chat and unlocks its
composer. These views follow the mirror's upload and polling intervals, so a
message taken up within a few seconds can appear directly in the transcript.
Design preview files are not transferred by conversation mirroring; their local
canvas/iframe endpoints must not read unrelated host files. Transcript rendering
does not claim to mirror a remote workspace or IDE.

The shared Agent/Cowork/Design transport retries LAN connection, DNS and upload
failures before any response text, tool preview or completed tool candidate has
arrived. It resends the identical request under a fresh transport ID, with at
most three retries and 250/500/1000 ms interruptible delays. Previous tool
receipts remain in the transcript. This never replays a previously dispatched
tool, and never treats partial output as a fresh request. Authentication,
explicit HTTP errors, allocation failures and cloud failures are not classified
as LAN setup recovery. Exhaustion produces a native failed-turn receipt;
readiness and the UI's failed response label remain distinct from success.

The first-party fragment delta is recorded in
[remote-lan-recovery.patch](../patch/ds4-agent-jsonl/remote-lan-recovery.patch)
and [bases.json](../patch/ds4-agent-jsonl/bases.json), manifest version 107.
It is already included in the fragment, not an additional installation step.
Main and Laguna retain their exact pinned upstream implementations. No engine
KV format, tokenizer, model, quantization, weights or context is changed.

## Verification

Run the model-free network, deterministic worker-barrier and browser checks:

```sh
make test-lan-recovery
make test-lan-unit test-model-rpc-stream test-model-rpc-interrupt test-model-rpc-lifecycle test-remote-turn-error
make test-agent-patch-migration
```

The worker barrier test proves preparation overlap, no preparation-side catalog
mutation, single publication and cancellation revalidation. Real TCP tests cover
control responsiveness during partial uploads, admission-order publication,
retention of prior data, invalid identities/JSON, overload, expiry, deferred
CORS replies and shutdown. Browser tests execute the production Store and DOM
in WebKit and Chromium, with simulated upload replies and actual local browser
storage. Shared transport tests use produced/consumed native messages and cover
identical retries, stale IDs, bounded exhaustion, Stop, partial text/previews
and non-retryable failures.

The two-page presentation test runs the complete production client and host,
including actual mirror uploads and polling against a simulated catalog. In
both WebKit and Chromium it compares the produced transcript DOM, computed
fonts and element dimensions for completed, live and failed turns, and retains
paired screenshots. Elapsed text widths are clock-dependent and excluded from
the dimension comparison. It also checks mode selection, read-only controls and
absence of local engine/workspace actions. Initial fixture/oracle failures and
browser-launch failures are retained separately from passing receipts.

The host supervision test opens one production host page, one Agent client and
one Chat client, with a simulated engine and mirror catalog. In WebKit and
Chromium it checks readable titles, running state, following and releasing the
latest action, pending/unconfirmed/not-started messages, malformed queues, a
client that disappears and the return to the host's own Chat. `make
test-lan-unit` launches a fixture engine through the production start path and
reads back the address it was told to bind, with the DStudio listener on
loopback and on the network. No model runs in these checks.

The header regression also holds both an idle socket and incomplete headers
while an unrelated real control request completes, then finishes the same
fragmented request. A large UTF-8 mirror must survive byte for byte. The header
unit test checks capacity/overload and verifies that an unrelated fork cannot
retain canceled sockets. The browser transport test holds an actual HTTP
acknowledgement beyond eight virtual seconds, exercises cancellation, HTTP
rejection and the bounded missing acknowledgement, and separately labels its
simulated upload-progress/stall case. Both the original host and the original
browser transport fail their respective new regressions; failed receipts remain
under ignored artifacts. The live investigation found the owner waiting in its
old header recv loop and incomplete approximately 340 KiB client uploads over a
Hamachi relay. This is evidence for those paths, not a tunnel bandwidth limit
or a guarantee of end-to-end inference completion.

The resumable-transfer unit/HTTP checks cover duplicate parts, truncated
connections after an acknowledged prefix, final-ACK loss, final client-identity
revalidation, stale assembled candidates, shared memory/count limits and
deterministic expiry. ASan/UBSan also execute the production part worker/owner
(leak detection is unavailable on this macOS runtime). Catalog entries grow
from 328 to 336 bytes for the admission generation; current upload metadata is
744 bytes and a transfer receipt is 336 bytes on arm64 macOS. These catalog
entries are not per-token copied values.

The slow browser/native test sends an authored JSON snapshot above 340 KiB through a
local TCP proxy that forwards 2 KiB every 200 ms. The complete transfer exceeds
the old 30-second whole-request lease; every part advances within its bounded
lease. It loses one intermediate ACK and the final ACK, compares retry identity
and bytes, checks control responsiveness/absence of partial publication, then
requires the exact original UTF-8 snapshot and one catalog revision. WebKit and
Chromium exercise actual XMLHttpRequest and the real native owner. The proxy is
fault injection, not a real Hamachi bandwidth measurement or an inference test.
Initial fixture failures and the original live failed receipts remain retained.

Build the two pristine bundled engines in isolated directories, without weights:

```sh
DSTUDIO_AGENT_BUILD_BACKEND=cpu node tests/integration/agent_native_build_test.mjs src/engines/ds4 src/engines/ds4-laguna-s21
```

Use the resulting engine directories reported by that run for:

```sh
make test-lan-recovery-native LAN_RECOVERY_MAIN='/isolated/main engine' LAN_RECOVERY_LAGUNA='/isolated/laguna engine'
```

These native tests execute actual file writes, simulate connection failure after
the committed tool result, and check file identity/content, saved session JSON,
retry request equality, terminal failure receipts and subsequent continuation.
Their model responses are scripted. They establish transport and retained-work
behavior, not inference quality, numerical equivalence or CUDA/ROCm coverage.
Native build and fault-test evidence, including initial failures, stays under
ignored `tests/.artifacts/`.

The local macOS verification completed `make test-lan-recovery`,
`make test-frontend-unit`, the Agent/Design browser suite in both WebKit and
Chromium, bare `make`, and `scripts/smoke-macos-bundle.sh DStudio.app`.
The isolated main/Laguna native recovery matrix passed all 24 mode/protocol/failure
cases; the two native cache-index and endpoint-change restoration probes also
passed. These are scoped checks, not full `make check` or real-model quality
qualification. Windows, Linux and CUDA were not run.

After opening the initial signed LAN-upload update, the selected engine reached Ready and LAN was
enabled on the existing port without another engine restart. Live status,
LAN health and model-catalog reads remained available during a task-owned
incomplete mirror upload. That upload was closed without publication. All
eleven pre-existing host conversations and the exact host-store bytes were
unchanged. A previous-app copy and pre-activation store backups are retained
under ignored deployment artifacts. No client's Trash, chats or cache files
were modified by this work.

The later fragmented-header/slow-upload update passed the isolated native,
browser and signed-bundle gates as well. Local GUI activation then waited on
macOS renewing DStudio's Documents-folder permission after the ad-hoc signature
changed. Its pre-activation host store remains backed up and byte-identical.
An isolated packaging pass is not a Ready receipt for that user-profile launch;
the OS permission must be resolved and the live listener/model checked again.

### Reconnecting and KV cache ownership

The remote native runtime opens no local inference engine. It saves a transcript
under `remote-sessions`, including committed tool receipts and admitted call IDs;
it does not upload or restore a portable client KV snapshot. The restoration
tests now reconnect to a different endpoint and require the complete prior
conversation to be resent unchanged, with old tool calls still prohibited.
The `remote-sessions/*.jsonl` files under the runtime's configured cache
directory are saved conversations and committed tool receipts, not disposable
KV tensors. Do not remove that directory as a cache cleanup. If it was moved
to Trash, restore it to its original location before emptying Trash. Browser
history and runtime session files have separate recovery roles; one is not a
guarantee that the other has been durably preserved.

The ds4 server owns its own live sessions and optional disk KV store. DStudio
passes a model-specific disk directory to that server. A different LAN address
does not form part of the server's cache-prefix identity. Reaching the same
server can reuse an existing compatible prefix; another server can only reuse
its own available cache. Otherwise it prefills the restored transcript. A KV
miss is extra computation, not permission to drop saved messages or repeat tools.

The pinned main and Laguna cache-index probes execute their native longest-prefix,
changed-prefix, wrong-model and stale-payload-ABI tests on authored checkpoint
fixtures. Context and the configured quantization policy also participate in
native cache admission. These probes do not load tensors or prove numerical
restore of a user's checkpoint. No latest-checkpoint guarantee is inferred from
file presence, address changes or the UI: actual reuse requires the server's
cache result. Run them and the endpoint-change restoration tests with:

```sh
make test-lan-cache-reconnect LAN_RECOVERY_MAIN='/isolated/main engine' LAN_RECOVERY_LAGUNA='/isolated/laguna engine'
```

An existing broader native-tool test originally required main's exact ENOENT
wording and rejected pinned Laguna's `open missing.txt` diagnostic. Both the
unmodified Laguna binary and the new build reproduced the same failure. Its
oracle now accepts those two native ENOENT messages, still checks that the file
does not exist, and retains the remaining tool-result, failed-edit and successful
continuation checks. Original failed receipts are retained.

## Applying the update safely

Toggling LAN only rebinds the HTTP listener; it does not restart the inference
engine or erase its KV cache. It does not guarantee that an in-flight response
has already produced a reusable cache checkpoint.

Before restarting an active installation, verify that the client's Agent is
idle, its conversation is durably saved and its workspace files are preserved.
Retain an isolated copy of the current host store and any available mirror as
additional evidence, never as a substitute for the client's save. Do not reset
the conversation, delete cache/model files, or repeat uncertain tool effects.
An isolated tested bundle can be prepared while the existing session remains
open; deployment and restart are separate from implementation verification.

The server upload fix takes effect on the updated host. Native transport
retries and live presentation metadata also require the updated client app and
its rebuilt first-party runtime. A host update cannot replace a native Agent
binary on another computer. Browser clients served by the host receive the new
UI after reloading; do that after preserving their active work.
