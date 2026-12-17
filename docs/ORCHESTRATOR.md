# Host workflow and subagent orchestrator

The orchestrator is a bounded host service for running independent GSA, RSA and
delegated agent/subagent jobs on the local DeepSeek/remote model connection. It
keeps the existing ownership rules: phase artifacts and subagent results are
owned by the host filesystem, while model text is never authority for a saved
phase or a mutation.

## API

All endpoints are host-local and use the normal `X-Requested-With: ds4web`
POST header.

- `POST /api/orchestrator/config` sets the shared remote endpoint:
  `remoteBaseUrl`, `remoteModel`, optional `remoteApiKey`, `maxConcurrency`
  (1–4, default 2) and `think` (`off`, `high` or `max`). The API key is
  returned only as `keySet` and never exposed in status.
- `POST /api/orchestrator/submit` queues one job. Configuration fields may be
  included to update the connection atomically before admission. `kind` is:
  - `gsa` or `rsa`: `workdir`, `mission`, `targetUrl`, `parentRunDir`,
    `disabledTools`, `profile`, `authorized`; the existing GSA/RSA host handlers
    prepare the run, and the orchestrator drives its phases through the same
    host phase validators.
  - `agent`: a delegated lead agent allowed to spawn child `subagent` jobs.
  - `subagent`: a leaf delegated task (`workdir`, `task`/`mission`, `role`).
- `GET /api/orchestrator/status` lists workers and bounded job history.
- `GET /api/orchestrator/job?id=<job>&since=<byte>` returns one job's
  transcript slice (the same `\x1e` JSONL event stream as the Agent),
  status/phase metadata and the final result text when available.
- `POST /api/orchestrator/cancel` cancels one queued or running job by `id`;
  a running GSA/RSA run is marked incomplete without deleting saved phases.

Each job persists `job.json`, append-only `events.jsonl` and, after completion
or failure, `transcript.log` under
`<workdir>/.dstudio/orchestrator/jobs/<jobId>/`. GSA/RSA phase files remain in
their existing `.dstudio/gsa|rsa/runs/<runId>/` directories and `run_state.json`
remains reconstructible/authoritative for saved phases. Subagent reports are
written to `result.md` in the job directory and returned as unverified evidence.

## Boundary and resource rules

- **Remote-only pool:** workers run `ds4-agent-jsonl` with the remote model
  backend. A local full-model runtime would duplicate weights and KV per worker,
  so the orchestrator refuses it instead of thrashing. The model transport uses
  the existing private `--model-rpc-worker` helper, with a separate relay slot
  per worker; the API key stays host-side.
- **Concurrency lease:** at most `maxConcurrency` workers hold an in-flight
  model request and at most four worker processes exist. Extra jobs wait in
  FIFO order without spawning a process. An idle parent agent waiting for its
  children does not consume a model-request slot, so `maxConcurrency=1` can
  still run one child at a time without deadlocking.
- **Worker ownership:** each worker has its own process, stdin/stdout/stderr,
  transcript ring (1 MiB) and event parser. Workers never share the browser's
  single live Agent transcript. Cleanup is per worker and cancels its relay.
- **Retry and failure:** a transient remote turn error (rate limit/5xx/transport)
  retries the same phase prompt with bounded backoff; a permanent error or
  invalid phase fails honestly and retains the invalid output. No elapsed-work
  cutoff is applied to a valid slow model request. Cloud requests carry no
  transport-side output token cap: a non-positive runtime budget omits
  `max_tokens` until EOS (the runtime uses an INT32_MAX uncapped sentinel), and a positive caller request is forwarded unchanged.
- **Current limits:** worker spawning is implemented on POSIX; Windows returns
  an explicit unsupported error. Local tool subprocesses started by workers
  still share the host's CPU/disk budget; the lease bounds worker processes and
  in-flight model requests, not every child process a tool may start. The
  RSA/GSA view continues to drive one live conversation run; the orchestrator
  is exposed through the host API and the main Agent's subagent delegation.

## Agent delegation

A parent `agent` job—or a cloud-configured main Agent in the browser—can spawn
up to four child subagents by calling the existing `question` tool with:

```json
{
  "id": "subagent",
  "title": "Delegate subagents",
  "questions": [
    { "role": "packet-reviewer", "task": "Inspect packet handling and cite file:line evidence." }
  ]
}
```

The structured `question` event stops the turn. The host orchestrator (or the
browser for the main Agent, using the configured DeepSeek cloud connection)
submits each task as a `subagent` job, waits for the bounded worker pool, and
returns the reports as the next user turn with an explicit "not automatically
verified" marker. Parent reports are never treated as authority for a phase
save or workspace mutation.

## Recovery and limits

Job records are bounded to 64 in memory; completed terminal records may be
reclaimed for new job IDs while their durable directories remain. On host
shutdown, running jobs are marked failed/incomplete and their transcripts are
retained. There is no automatic resume of an interrupted job on restart; saved
GSA/RSA phase files and `run_state.json` remain available for inspection or a
new run with `parentRunDir`. Worker restarts do not replay non-idempotent tool
actions.

## Verification

- `make test-orchestrator-host` runs the real host HTTP and worker subprocess
  pool with a fixture worker script: GSA/RSA phase authority, invalid phase
  retention, bounded two-worker overlap/queue, agent-to-subagent delegation at
  concurrency 1, transient retry and cancellation. Simulated fixture replies;
  no model or inference.
- `make test-ui-subagent` runs the production browser page in Chromium and
  WebKit with a simulated host and Agent runtime, checking delegation submit,
  report return and UI rendering.
- A live DeepSeek run may be driven by
  `make test-orchestrator-cloud-live ORCHESTRATOR_CLOUD_ARGS="--workspace DIR --mode all"`
  or directly by `tests/live/orchestrator_cloud_heavy_test.mjs` against an
  explicit workspace. It is opt-in, uses `DEEPSEEK_API_KEY` and does not run in
  model-free gates.
