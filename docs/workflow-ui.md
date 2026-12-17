# GSA and RSA workflow

In Agent mode, **Open RSA/GSA** replaces the conversation with the workflow.
The bar at the top goes back to the conversation, switches between GSA and RSA,
turns **Loop** on (GSA), moves through earlier iterations and opens **Tools**.

**Starting.** One card holds the mission, the target URL and the security profile,
with a line that says what the selected profile may do. **Start analysis** is inside
the card, so it is visible without scrolling. Only **Red authorized** asks you to
confirm that you are authorized to test the target: the native gate reads that
confirmation for no other profile, and without it, or without a target URL, the run
is limited to Passive. If a start is refused before it is prepared, for example
because no folder is chosen, the form stays open with its text.

**Following a run.** The mission is the title, with one status line under it. The
four phases are on the left, with a check on each saved phase; below them are the
run's files, results first, and its details. The selected phase is on the right, in
four tabs:

- **Activity** has one row for each tool call, with its input and result inside.
- **Findings** lists the results of that phase with their severity and references.
- **Evidence** collects the evidence of every saved phase.
- **Output** shows the file the phase saved. The final GSA report is formatted.

Selecting a file shows its original bytes in the same place, until it is closed. The
view shows only the actions that apply: **Pause after phase** and **Stop** while the
run works, **Resume** and **Run one phase** while it waits, **Open the report** (or
**Open STRUCTURE.MD**) and **New analysis** when it has ended.

The view uses the existing native GSA/RSA admission and phase-save endpoints and
Agent runtime. A phase gets its check only after the native phase-save reply accepts
it. The profile in the details is the one native admission made effective; when it
differs from the requested one, both are named.

**Pause after phase** lets the current phase finish and save, then holds the next
prepared prompt. **Resume** sends that prompt once. **Run one phase** runs one queued
phase and pauses again after its save. **Stop** interrupts the current runtime
and prevents deferred admission or save replies from advancing the pipeline.
Earlier saved artifacts remain available. A save already accepted by the host
can still appear after Stop; the run remains stopped and no next phase starts.
If a native phase save is still pending, starting another analysis stays disabled
until that save settles. With Loop enabled, pausing during the final report lets
the report save and then exposes **Resume loop**. The next iteration starts only
after that explicit resume.

Conversation metadata stores bounded run pointers. Reopening or reloading reads
the native `run_state.json` and lists the selected run's files; a complete run opens
on its final output. It does not replay a model request. File previews display bytes
read through the existing workspace file endpoint. Phase output is a derived view and
does not replace a saved file.

**Go to the live phase** (or **Go to the latest run**) returns from another phase or
an earlier iteration. The iteration selector fits its complete selected label, and the
target, workspace and profile wrap inside the details.

When the selected phase is running or awaiting native save acceptance and has no
activity rows, Activity shows a spinner with a rotating phrase. Its status identifies
the pending work; the decorative phrases are not tool events or completion evidence.
Actual activity replaces the indicator. Closing the view, leaving Activity or
inspecting another phase stops its timer. Reduced-motion preferences use a static
indicator and phrase.

For host-side parallel GSA/RSA/subagent orchestration and main-Agent subagent
delegation, see [ORCHESTRATOR.md](ORCHESTRATOR.md). The RSA/GSA view itself
continues to drive one live conversation run; orchestrated jobs are queued
through the host API and expose their own transcripts/results.

## UI verification

The browser test runs the production UI with explicitly simulated native HTTP
responses, phase persistence and file content. It never launches an engine,
loads weights or runs inference. The simulated fixtures do not establish model
quality or native inference correctness.

```sh
make test-ui-workflow
node tests/browser/ui_workflow_playwright_test.mjs
DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_workflow_playwright_test.mjs
node tests/browser/ui_gsa_playwright_test.mjs
node tests/browser/ui_rsa_playwright_test.mjs
DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_gsa_playwright_test.mjs
DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_rsa_playwright_test.mjs
```

The workflow test covers admission inputs and effective profile, native save
acceptance, pause/step/resume ordering, cancellation during preparation and
phase save, retained committed effects, reload without replay, native rejection,
host-byte artifact previews, missing state and retry, nullable artifact rows,
isolation from older phase events, loop/history/follow controls, dark/light
themes and narrow layouts. It also checks that the Start button is on screen when
the form opens, that actions which do not apply are absent, that a tool call and its
result share one row that keeps its open state and the keyboard focus, complete
iteration labels at 1360px and 600px, wrapped details without clipped text, editable
setup values, waiting-indicator lifecycle, real tool activity replacing the
indicator, and reduced motion. A virtual browser clock checks phrase rotation
and timer shutdown; HTTP barriers control phase-save ordering directly.
Screenshots and JSON receipts, including failures, are written under ignored
`tests/.artifacts/ui-workflow/`.

The scoped checks pass on macOS in Chromium and WebKit: 20 workflow cases in
each browser through `make test-ui-workflow`, plus the existing GSA and RSA UI
suites in both browsers. These include the pending-save admission guard and
pause/resume across a final report and subsequent loop iteration. Earlier
failed receipts are retained; the reload failure exposed an admitted run pointer
that had only been scheduled for persistence. Admission now saves that pointer
before dispatch. Later retained layout failures exposed native select border
space missing from its intrinsic size; matching the sizing box resolved the
clipping. The screenshots of the form, a running, paused, complete, stopped and
rejected run, findings and a file were reviewed in light and dark themes and from
390 to 1800 pixels wide. UI-only verification does not qualify
real-model execution, and these checks do not restart the app or models.
