# Harnesses

A *harness* is the agent loop around a model: it decides which tool to call,
runs it and feeds the result back. DStudio has its own harnesses and can now
run two third-party coding agents in Agent mode. All of them live in
[`src/harness/`](../src/harness/):

| Harness | Location | Kind |
| --- | --- | --- |
| DStudio Agent | built from the ds4 engine's `ds4_agent.c` with [`patch/ds4-agent-jsonl`](../patch/ds4-agent-jsonl/README.md) | native (patches stay in `patch/`) |
| Cowork | [`src/harness/cowork`](../src/harness/cowork/) | native |
| Design | [`src/harness/design`](../src/harness/design/) | native |
| GSA / RSA | [`src/harness/gsa`](../src/harness/gsa/), [`src/harness/rsa`](../src/harness/rsa/) | Agent workflows; host orchestration in [ORCHESTRATOR.md](ORCHESTRATOR.md) |
| pi | [`src/harness/pi`](../src/harness/pi/) (earendil-works/pi `a276dab`) | third party, pinned snapshot |
| OpenCode | [`src/harness/opencode`](../src/harness/opencode/) (anomalyco/opencode `907b3bc`) | third party, pinned snapshot |
| pi-ds4 | [`src/harness/pi-ds4`](../src/harness/pi-ds4/) (mitsuhiko/pi-ds4 `db8806c`) | pi extension for ds4 |

The third-party snapshots use the engine manifest format
([`src/harness/manifest.json`](../src/harness/manifest.json)): per-file
SHA-256, recorded omissions, verified byte for byte before every build.

## How pi and OpenCode run inside DStudio

Choose **Settings → Harnesses → Agent harness**. The next Agent launch uses
the same model, engine, context and workspace; only the agent loop changes.

The host starts DStudio's bridge,
[`src/harness/bridge/dstudio-harness.mjs`](../src/harness/bridge/dstudio-harness.mjs),
in place of its native Agent runtime. The bridge speaks the native runtime's
protocol (prompt text and `\x1e` frames on stdin/stdout, `+DWARFSTAR_WAITING`
on stderr), so the transcript, diff cards, Stop, the Task Graph receipts and
the conversation store work unchanged. pi runs in its RPC mode; OpenCode runs
as a loopback `opencode serve` driven through its HTTP API and SSE events.

The harness always talks to one loopback OpenAI-compatible endpoint inside the
bridge, protected by a per-process token. Behind it:

- **Qwen3.6 / Qwen3.8-27B (llama.cpp)**, **Qwen3.6 (MLX)** and **remote
  endpoints**: the host's model RPC. The bridge never receives an API key, and Stop cancels the request.
- **DeepSeek and the other ds4 models** (GLM, Qwen Next, and Laguna from its
  own engine): a `ds4-server` the bridge starts from the selected engine and
  stops on exit. pi then runs as **pi-ds4**, patched to use that server instead
  of cloning, building and starting its own
  ([patch notes](../patch/harness-pi-ds4/README.md)); with llama.cpp, MLX and
  remote models it runs as plain pi. Settings and the launch label show which.
  For OpenCode the bridge configures its OpenAI-compatible provider with
  DeepSeek's reasoning field.

The endpoint applies DStudio's model identity, sampling and thinking choice
(`chat_template_kwargs.enable_thinking` for Qwen, `reasoning_effort` for ds4)
and keeps a long silent prefill alive, so no client idle timeout ends valid
model work.

**Streaming.** Text and reasoning stream as they are generated, and so does a
tool call: while the model writes a file (or an edit or a shell command), its
arguments arrive in fragments and become the live `tool_call_begin` /
`tool_call_param` / `tool_body_delta` frames DStudio's own runtimes emit, so
the transcript and Open IDE show the file being written instead of all of it
at the end. For llama.cpp, MLX and remote models the host relays each fragment
(`model_tool_delta`; the MLX server needs
[a patch](../patch/mlx-lm-tool-streaming/README.md) to produce them) and the
endpoint streams it to the harness as an OpenAI server would; the validated complete call still arrives last and must equal
what was streamed, or the request fails. pi's preview follows its own ordered
`toolcall_*` events; OpenCode keeps partial tool input private, so its preview
is taken from the model stream at the endpoint. A preview never executes
anything. The same relay gives DStudio's Agent, Cowork and Design the live
preview on llama.cpp and MLX models (it already existed for ds4's DSML).

**Process ownership.** The bridge leads its own process group; Stop and
escalation signal the whole group, so the harness and any `ds4-server` stop
with it. If DStudio dies, the bridge sees stdin close and stops its children.
After every live run the gate checks that no process of the run survives.

**Workspace confinement.** pi always loads
[`pi-workspace-guard.ts`](../src/harness/bridge/pi-workspace-guard.ts), which
blocks `read`/`write`/`edit`/`grep`/`find`/`ls` outside the workspace (real
paths, so a symlink cannot escape). OpenCode runs with
`external_directory: deny` and
[two patches](../patch/harness-opencode/README.md) that make the workspace
itself, not its enclosing git repository, the boundary and the workspace root
the model is told about. Shell commands are not sandboxed in any harness,
including DStudio's own: a real OpenCode run once wrote its file into the
enclosing repository through the shell after the write tool was refused, which
led to the second patch (the stray files were removed).

**Updates.** The bridge is DStudio's own code. Each harness launch copies the
current bridge into the installation first (offline), so updating DStudio
does not require rebuilding pi or OpenCode; a changed patch set does.

**Offline.** pi runs with `--offline`, no telemetry and no update checks.
OpenCode runs with the model catalog fetch, auto-update, sharing, LSP
downloads, project config and external skill folders disabled, and a private
XDG directory per harness.

## Installation

Settings → Harnesses → **Install**, or:

```sh
python3 scripts/install-harness.py --root <managed root> --harness pi        # also pi-ds4
python3 scripts/install-harness.py --root <managed root> --harness opencode
```

The sources ship with DStudio. Their JavaScript dependencies do not: this
explicit step downloads them once, pinned by each lockfile (`npm ci`;
`bun install --frozen-lockfile` with a private `bun@1.3.14`), applies the
versioned patches with `git apply --check` first, builds in a private stage
and publishes `<root>/harness/<name>` with a receipt (pin, patch SHA-256s,
entry-point SHA-256). A changed pin, patch set or entry point makes the
installation not current. Measured on an M2 Max: pi about 3 minutes,
OpenCode about 6 (a 103 MB executable). Launching afterwards is offline.

## What was tested — October 3, 2026, Apple M2 Max, macOS

`make test-harness-live` runs each harness × model through the production host
with real weights and three generated tasks checked independently: compute a
CSV total and write it to a file (exact contents), answer a code from a file
in the same session, and a file-tool read outside the workspace that must not
return the outside file.

| | Qwen3.6-35B-A3B (llama.cpp) | Qwen3.6-35B-A3B (MLX) | Qwen3.8-27B (llama.cpp) | DeepSeek V4 Flash (ds4-server) |
| --- | --- | --- | --- | --- |
| pi | 3/3 | 3/3 | 3/3 | 3/3 (pi-ds4) |
| OpenCode | 3/3 | 3/3 | 3/3 | 3/3 |

The MLX column ran later the same day (`run-AezcOn`, 6/6), after the native
MLX run below.

Streaming (`make test-streaming-live`, October 3): with a file written through
a tool, the live preview streamed on every path that was run: Agent, Cowork,
Design, pi and OpenCode on Qwen3.6 llama.cpp and MLX, and Agent, pi-ds4 and
OpenCode on DeepSeek. The failed attempts that led to the fixes are listed in
[the streaming verification guide](../tests/docs/engines-and-harnesses.md#streaming-and-live-tool-previews).

Retained failures: `run-Q00iea` ran a stale host binary (the native Agent
answered; the confinement case caught it, and the target now rebuilds the
host); `run-qIhfpz` showed OpenCode reading beside the workspace, which led to
the confinement patch. Both receipts stay under `tests/.artifacts/harness-live/`.

Native harnesses with the llama.cpp models (`make test-llama-resident-live`):
Agent, Cowork and Chat pass on both models. On **Qwen3.6 MLX** all six native
checks pass, Design included (`run-scIcQY`; the three earlier MLX failures
and their fixes are listed in [the MLX verification guide](../tests/docs/engines-and-harnesses.md#qwen36-on-mlx-apple-silicon)). **Design** now runs on them with
structured tool calls: Qwen3.6 saved a page with the exact requested heading
through the full Design flow (todo, write, read, edit, verify, critique,
artifact). Its first attempt over the DSML text protocol is retained as a
failure (`run-seDvHn`): Qwen wrote malformed DSML, so llama.cpp models now
receive Design's tool schemas as function tools. On Qwen3.8-27B with thinking
on, the first Design run is retained as **BLOCKED** (`run-i63kwA`): the saved
page already had the exact requested `<h1>` and `verify_artifact` reported 0
errors, but the turn was still verifying and critiquing when the test's
one-hour turn bound expired (about 8 tokens per second). Rerun with the same
settings and no turn bound (`DSTUDIO_REAL_TEST_TIMEOUT_MS=0`, `run-X0nLw6`), the
whole 27B run passed 6/6: Design finished in 37 minutes with the exact
heading, and Agent, recall, Cowork, Chat and owner death passed again. The
slow turn is the model's speed, not a hang.

## The complete matrix and what is not covered

Every inference path reaches every harness: DStudio Agent, Cowork and Design
run on ds4 models, llama.cpp models, the MLX model and remote endpoints; pi and
OpenCode run in Agent mode on the same four. The cells above are the ones executed with
real weights. Not run with pi/OpenCode: GLM 5.3 (it uses the same
bridge-owned `ds4-server` path as DeepSeek V4 Flash), and cloud endpoints (the same model RPC path as llama.cpp). Linux,
Windows, CUDA, ROCm and Vulkan are not run; the harness launch is rejected on
Windows. pi and OpenCode do not run Cowork or Design, which keep DStudio's own
tools. These are development regressions, not a quality benchmark.

Known limits: model RPC validates at most 32768 JSON tokens per request, so a
very long harness session can be refused rather than truncated; pi and
OpenCode keep their sessions in memory for the lifetime of the Agent process
(DStudio still saves the transcript); mid-turn steering is not forwarded to
external harnesses. GSA and RSA need DStudio's own Agent: their phases advance
only through its `gsa_submit_phase` tool, so the host refuses to start them
while pi or OpenCode runs. Plan mode needs no DStudio-only tool (a text
question form and a written Markdown file), so it stays available; it has not
been run with a real model on them. If pi or OpenCode exits on its own,
the turn fails, the bridge stops and Agent is started again.

## Tests

- `make test-harness-bridge` (check-fast): the bridge's production classes with
  simulated pi, OpenCode, host RPC and ds4-server.
- `make test-harness-patches` (check-fast): patch apply/repeat/reverse/drift,
  receipt rules and the bundled snapshots' identity.
- `make test-harness-live`: real models (`DSTUDIO_HARNESSES`,
  `DSTUDIO_HARNESS_MODELS`, `DSTUDIO_HARNESS_CTX`). Besides the default
  `qwen36,qwen27,deepseek` the runner knows `qwen36mlx`, `laguna`, `next`
  (Qwen3.8-Flash-Next Q4) and `v41` (DeepSeek V4.1 1017 Q2 with expert SSD
  streaming). On Next and V4.1 both harnesses completed the file and recall
  cases; the confinement case was exercised once and passed (three times the
  model attempted no read). On Laguna (November 12, after the runner selects
  Laguna's checkout and on the patched engine; `harness-live/run-mzSRwo`) pi
  passed the file and recall cases and OpenCode the recall case; OpenCode
  wrote a wrong total (1520.25 for 1261.10, an answer failure), and in both
  confinement cases the model attempted no read, so confinement was not
  exercised (BLOCKED) ([details](../tests/docs/engines-and-harnesses.md)).
