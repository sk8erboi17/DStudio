# Project layout

- `src/`: native desktop host and domain-specific C modules.
- `src/ocr/`: `dstudio-ocr`, the macOS helper that reads scanned PDF pages with
  Apple's Vision framework (bundled next to the app binary).
- `web/`: interface and loading screen.
- `extension/`: feature implementations and their assets.
- `patch/`: versioned engine adaptations, separate from upstream checkouts.
- `scripts/`: installation, model downloads, packaging and runtime helpers.
- `tests/`: unit, browser, integration and live suites; [the test index](../tests/README.md) links the topic guides in `tests/docs/`.
- `docs/`: contributor documentation and verification reports. Superseded
  snapshots live in [docs/history/](history/README.md), clearly separated from current results.
  `PLAN.MD` owns detailed unfinished requirements; `docs/WORK_IN_PROGRESS.md`
  is the short navigation page, and README is the product entry point.
- `assets/`: shipped icons, images and bundle metadata.
- `extension/design-systems/`: original DStudio visual systems, included offline.
- `src/harness/`: agent loops. Native Cowork, Design, GSA, RSA and the host
  orchestrator (`orchestrator/`) sources; the
  pinned third-party pi, OpenCode and pi-ds4 snapshots with their manifest; the
  DStudio bridge that runs pi/OpenCode as the Agent runtime. See
  [HARNESSES.md](HARNESSES.md). Installed builds go to the ignored `harness/`.
- `build/`, `tests/.build/`, `tests/.artifacts/`, `dist/`: ignored generated outputs.

`ds4/`, `ds4-laguna-s21/` and `llama.cpp/` are ignored managed engines. Their
paths are intentionally stable for saved settings and existing workspaces. A
leftover `ds4-qwen35/` or `q36/` from the retired Qwen side engines is ignored
and left untouched.
`ds4/gguf/` remains the single physical model store; optional engines link to it.
Qwen Next uses `ds4/`; the retired `ds4-qwen38/` checkout is unnecessary for the
application and every test.
Generated Design workspaces, exports, the private Discord archive and existing
local app bundles are not relocated, since persisted user paths can refer to them.

Root entry points: `Makefile`, `download-model.sh`, `README.md`, `AGENTS.md` and
licensing. `dstudio` and `DStudio.app` remain the familiar built launch targets.
