# DStudio — native desktop app for ds4 (server + agent + design).
#
#   make            macOS: builds DStudio.app (double-click, no Terminal)
#                   Linux: builds ./dstudio (the same app, WebKitGTK window)
#   make run        compiles and starts (opens the window on the interface)
#   make check      full verification: fast tests + real model/web E2E tests
#   make check-fast local unit/UI/HTTP checks without starting a language model
#   make check-real starts the real model and runs live Search/DeepResearch/remote tests
#   make dist-macos builds, smoke-tests and zips the versioned Apple Silicon app
#   make windows    Windows portable zip (run from Windows with PowerShell + toolchains)
#   make install-desktop
#                   Linux: installs the launcher + icon in ~/.local/share
#   make clean      removes the binary and the generated artifacts
#
# Keep the documented bare `make` entry point stable when helper targets move.
.DEFAULT_GOAL := all

# Architecture: dstudio.c is the HTTP server (compiled with -DDS4_WITH_WEBVIEW, its
# main becomes ds4_serve_main); app.cc is the entry point that forks the server
# and opens the native webview window (WKWebView on macOS, WebKitGTK on Linux,
# via webview.h). index.html is embedded in the binary in base64 (page_data.h);
# the logo is embedded too (logo_data.h) for the Linux window icon.

CC      ?= cc
WARN_CFLAGS ?= -Wall -Wextra
WARN_CXXFLAGS ?= -Wall
ifeq ($(STRICT_WARNINGS),1)
  WARN_CFLAGS += -Wpedantic -Werror
  WARN_CXXFLAGS += -Wextra -Wpedantic -Werror
endif
CFLAGS  ?= -O2 $(WARN_CFLAGS) -std=c11
PORT    ?= 5500
DS4_DIR ?= ../ds4
VERSION ?= 1.1.0
BUILD_NUMBER ?= 110

BIN      := dstudio
SRC      := src/dstudio.c
# Per-domain sub-files #included into dstudio.c (one translation unit, all
# static — same pattern as the GSA/RSA .cfrag includes). Listed as build
# prerequisites so editing a domain file triggers a rebuild.
SUBSRC   := $(wildcard src/dstudio_*.c) src/harness/design/design_system_catalog.h extension/remote/dstudio_wire_string.h extension/remote/dstudio_json_tokens.h
EXT_SUBSRC := $(wildcard src/harness/gsa/*.cfrag src/harness/rsa/*.cfrag src/harness/orchestrator/*.cfrag)
APP      := src/app.cc
HDR      := src/webview.h
PAGE     := web/index.html
LOADING  := web/loading.html
ANNOTATOR := web/design-annotator.js
GEN      := src/page_data.h
LOADING_GEN := src/loading_data.h
ANNOTATOR_GEN := src/design_annotator_data.h
SEARCH_RUNTIME := extension/search/runtime.js
SEARCH_SYNC := scripts/sync-search-extension.mjs
LOGO     := assets/logo.png
LOGO_HDR := src/logo_data.h
ICNS     := build/ds4.icns
PLIST    := assets/Info.plist
TEST_BUILD := tests/.build
TEST_UNIT  := $(TEST_BUILD)/lan_unit
TEST_REMOTE_UTF8 := $(TEST_BUILD)/remote_utf8_unit
TEST_COWORK_BRIDGE := $(TEST_BUILD)/ds4_cowork_bridge
TEST_SERVER := $(TEST_BUILD)/dstudio-server-test
# Tests never read or write the user's document-table extraction cache
# (src/harness/cowork/document_table.py); they get their own, under artifacts.
test-%: export DSTUDIO_TABLE_CACHE_DIR = $(CURDIR)/tests/.artifacts/document-table-cache
check%: export DSTUDIO_TABLE_CACHE_DIR = $(CURDIR)/tests/.artifacts/document-table-cache
check: export DSTUDIO_TABLE_CACHE_DIR = $(CURDIR)/tests/.artifacts/document-table-cache
TEST_TASK_GRAPH := $(TEST_BUILD)/task_graph_unit
LINUX_APP_ID := dev.ds4.DStudio
DESKTOP  := $(LINUX_APP_ID).desktop
XDG_DATA_HOME ?= $(HOME)/.local/share
DESKTOP_INSTALL_DIR ?= $(XDG_DATA_HOME)/applications
ICON_INSTALL_DIR ?= $(XDG_DATA_HOME)/icons/hicolor/1024x1024/apps

# Webview backend per platform.
UNAME := $(shell uname)
ifeq ($(UNAME),Darwin)
  MACOSX_DEPLOYMENT_TARGET ?= 13.0
  CFLAGS       += -mmacosx-version-min=$(MACOSX_DEPLOYMENT_TARGET)
  APPCXX       := clang++
  APP_CXXFLAGS := -x objective-c++ -fno-objc-arc -std=c++11 -O2 $(WARN_CXXFLAGS) \
                  -mmacosx-version-min=$(MACOSX_DEPLOYMENT_TARGET)
  APP_LDFLAGS  := -framework Cocoa -framework WebKit \
                  -mmacosx-version-min=$(MACOSX_DEPLOYMENT_TARGET) \
                  -Wl,-sectcreate,__TEXT,__info_plist,$(PLIST)
  APP_DEPS     := $(HDR)                 # macOS icon comes from the .icns
  BIN_DEPS     := $(ICNS) $(PLIST)       # .icns built by sips/iconutil (macOS-only)
else
  APPCXX       := $(CXX)
  APP_CXXFLAGS := -x c++ -std=c++11 -O2 $(WARN_CXXFLAGS) $(shell pkg-config --cflags gtk+-3.0 webkit2gtk-4.1)
  APP_LDFLAGS  := $(shell pkg-config --libs gtk+-3.0 webkit2gtk-4.1)
  APP_DEPS     := $(HDR) $(LOGO_HDR)     # Linux icon comes from the embedded logo
  BIN_DEPS     :=                        # no .icns on Linux (logo is baked into app.o)
endif
ifeq ($(UNAME),Linux)
  CFLAGS += -pthread
  APP_LDFLAGS += -pthread
endif

.PHONY: all run check check-fast check-real test-task-graph-unit test-task-graph-http test-task-graph-bench-validate test-task-graph-real test-task-graph-reliability-real test-task-graph-cli-competitors-real test-lan-unit test-remote-utf8 test-cowork test-cowork-unit test-document-table-scale test-cowork-browser test-cowork-http test-cowork-bench-validate test-design-build-freshness test-design-self test-design-controls test-design-disclosure test-design-interrupt test-design-resume test-design-runtime test-design-bench-validate test-design-release test-image-pipeline test-image-runtime test-ideogram-vae-mps test-hunyuan-sdpa-mps test-frontend-unit test-ui-browser test-ui-live-vision test-ui-plan test-ui-gsa test-ui-rsa test-rsa-collectors test-orchestrator-host test-orchestrator-cloud-live test-table-ascii test-markdown-math test-video-open-weight test-http-lan test-gsa-bench-validate test-real-cowork test-real-cowork-resume test-real-cowork-long test-real-design test-real-design-long test-real-ascii-diagrams test-real-math-explanations test-real-pdf-rag test-real-search-research test-real-roadmap-quality test-real-remote test-macos-bundle dist-macos clean app windows install-desktop uninstall-desktop

# One `make` gives the right artifact per platform, both branded with the same
# logo: the double-clickable bundle on macOS, the windowed binary on Linux.
# The explicit .DEFAULT_GOAL above keeps bare make on `all`, even when a
# generated dependency rule appears before it.
ifeq ($(UNAME),Darwin)
all: app
else
all: $(BIN)
ifeq ($(UNAME),Linux)
all: $(DESKTOP)
endif
endif

# Local OCR for PDF pages without a text layer (macOS Vision; see
# src/ocr/dstudio_ocr.m). Other platforms build without it and report OCR as
# unavailable.
ifeq ($(UNAME),Darwin)
OCR_HELPER := build/dstudio-ocr
$(OCR_HELPER): src/ocr/dstudio_ocr.m
	@mkdir -p build
	clang -fobjc-arc -O2 -Wall -Wextra -mmacosx-version-min=$(MACOSX_DEPLOYMENT_TARGET) $< \
	  -framework Foundation -framework PDFKit -framework Vision -framework CoreGraphics -o $@
endif

# macOS bundle: DStudio.app launches with a double click from the Finder, WITHOUT a Terminal.
# The binary in the bundle is copied with -X (no resource fork: codesign rejects
# the "detritus"); the bundle icon comes from the .icns in Resources.
APPNAME := DStudio
APPDIR  := $(APPNAME).app
APP_SUPPORT := $(APPDIR)/Contents/Resources/DStudio
# Native harness sources are part of the materialized support payload. The
# pinned pi/opencode/pi-ds4 snapshots stay in the signed bundle only
# (Resources/HarnessSources): the support payload is copied at every launch,
# and these sources are read once, by the harness installer.
HARNESS_NATIVE := src/harness/design src/harness/cowork src/harness/bridge
HARNESS_SOURCES := src/harness/pi src/harness/opencode src/harness/pi-ds4 src/harness/manifest.json
MAC_ARCH := $(shell uname -m)
DIST_DIR := dist
MAC_ZIP := $(DIST_DIR)/$(APPNAME)-$(VERSION)-macOS-$(MAC_ARCH).zip
MAC_SHA := $(MAC_ZIP).sha256
app: $(BIN)
ifeq ($(UNAME),Darwin)
	@rm -rf $(APPDIR)
	@mkdir -p $(APPDIR)/Contents/MacOS $(APP_SUPPORT)/extension $(APP_SUPPORT)/src/harness/gsa/tools
	@cp -X $(BIN) $(APPDIR)/Contents/MacOS/$(APPNAME)
	@cp -X $(OCR_HELPER) $(APPDIR)/Contents/MacOS/dstudio-ocr
	@cp $(ICNS) $(APPDIR)/Contents/Resources/ds4.icns
	@cp $(PLIST) $(APPDIR)/Contents/Info.plist
	@cp -R extension/design-systems extension/remote extension/craft extension/search extension/task-graph $(APP_SUPPORT)/extension/
	@cp -R $(HARNESS_NATIVE) $(APP_SUPPORT)/src/harness/
	@mkdir -p $(APPDIR)/Contents/Resources/HarnessSources/src/harness
	@cp -R $(HARNESS_SOURCES) $(APPDIR)/Contents/Resources/HarnessSources/src/harness/
	@cp -R src/harness/gsa/templates $(APP_SUPPORT)/src/harness/gsa/
	@cp src/harness/gsa/tools/catalog.json src/harness/gsa/tools/README.md $(APP_SUPPORT)/src/harness/gsa/tools/
	@cp -R patch scripts $(APP_SUPPORT)/
	@mkdir -p $(APP_SUPPORT)/src
	@# Engine sources go to the support payload; the MLX wheels (read once by
	@# scripts/install-mlx.py) stay in the signed bundle, like the harness sources.
	@rsync -a --exclude /engines/mlx src/engines $(APP_SUPPORT)/src/
	@mkdir -p $(APPDIR)/Contents/Resources/MlxPackages/src/engines
	@cp -R src/engines/mlx $(APPDIR)/Contents/Resources/MlxPackages/src/engines/
	@cp LICENSE THIRD_PARTY_NOTICES.md $(APP_SUPPORT)/
	@find $(APP_SUPPORT) -type f \( -name .DS_Store -o -name '*.pyc' -o -name '*.pyo' \) -delete
	@find $(APP_SUPPORT) -type d -name __pycache__ -empty -delete
	@/usr/libexec/PlistBuddy -c 'Set :CFBundleExecutable $(APPNAME)' $(APPDIR)/Contents/Info.plist >/dev/null 2>&1 || /usr/libexec/PlistBuddy -c 'Add :CFBundleExecutable string $(APPNAME)' $(APPDIR)/Contents/Info.plist
	@/usr/libexec/PlistBuddy -c 'Set :CFBundleIconFile ds4' $(APPDIR)/Contents/Info.plist >/dev/null 2>&1 || /usr/libexec/PlistBuddy -c 'Add :CFBundleIconFile string ds4' $(APPDIR)/Contents/Info.plist
	@/usr/libexec/PlistBuddy -c 'Set :CFBundleShortVersionString $(VERSION)' $(APPDIR)/Contents/Info.plist >/dev/null 2>&1 || /usr/libexec/PlistBuddy -c 'Add :CFBundleShortVersionString string $(VERSION)' $(APPDIR)/Contents/Info.plist
	@/usr/libexec/PlistBuddy -c 'Set :CFBundleVersion $(BUILD_NUMBER)' $(APPDIR)/Contents/Info.plist >/dev/null 2>&1 || /usr/libexec/PlistBuddy -c 'Add :CFBundleVersion string $(BUILD_NUMBER)' $(APPDIR)/Contents/Info.plist
	@/usr/libexec/PlistBuddy -c 'Set :LSMinimumSystemVersion $(MACOSX_DEPLOYMENT_TARGET)' $(APPDIR)/Contents/Info.plist
	@xattr -cr $(APPDIR)
	@codesign --force --deep -s - $(APPDIR) >/dev/null 2>&1 && echo "$(APPDIR): ad-hoc signature ok" || echo "$(APPDIR): signature skipped"
	@echo "$(APPDIR) ready: double click to start (no Terminal)."
else
	@echo "make app is for macOS only"
endif

test-macos-bundle: app
ifeq ($(UNAME),Darwin)
	@./scripts/smoke-macos-bundle.sh $(APPDIR)
	@# The app binary re-executes itself as the llama.cpp/MLX server guard.
	@node tests/integration/resident_guard_test.mjs "$(abspath $(APPDIR))/Contents/MacOS/$(APPNAME)"
else
	@echo "test-macos-bundle is for macOS only"
endif

dist-macos: test-macos-bundle
ifeq ($(UNAME),Darwin)
	@$(MAKE) --no-print-directory check-engine-upstream ENGINE_UPSTREAM_APP="$(APPDIR)/Contents/MacOS/DStudio" ENGINE_UPSTREAM_PLATFORM=macos
	@mkdir -p $(DIST_DIR)
	@rm -f $(MAC_ZIP) $(MAC_SHA)
	@ditto -c -k --sequesterRsrc --keepParent $(APPDIR) $(MAC_ZIP)
	@cd $(DIST_DIR) && shasum -a 256 $$(basename $(MAC_ZIP)) > $$(basename $(MAC_SHA))
	@echo "$(MAC_ZIP)"
	@echo "$(MAC_SHA)"
else
	@echo "dist-macos is for macOS only"
endif

# Binary icon: logo.png resized into a multi-resolution .icns.
# Applied to the binary resource fork (xattr), NOT to the data fork → the linker
# ad-hoc signature stays valid and the binary runs on arm64.
$(ICNS): $(LOGO)
	@rm -rf build/ds4.iconset && mkdir -p build/ds4.iconset
	@for s in 16 32 128 256 512; do \
	  sips -z $$s $$s $(LOGO) --out build/ds4.iconset/icon_$${s}x$${s}.png >/dev/null 2>&1; \
	  d=$$((s*2)); sips -z $$d $$d $(LOGO) --out build/ds4.iconset/icon_$${s}x$${s}@2x.png >/dev/null 2>&1; \
	done
	@iconutil -c icns build/ds4.iconset -o $(ICNS) && rm -rf build/ds4.iconset
	@echo "$(ICNS): icon generated from $(LOGO) (resized)"

# Embeds index.html in the binary in base64 (generated header).
# tr -d '\n' → pure base64 stream; od/awk emits a numeric char array instead
# of one huge string literal, so strict GCC/Clang builds stay warning-free.
$(PAGE): $(SEARCH_RUNTIME) $(SEARCH_SYNC)
	@node $(SEARCH_SYNC)

$(GEN): $(PAGE)
	@{ \
	  echo '/* GENERATED by Makefile — do not edit. base64 of index.html */'; \
	  echo 'static const char PAGE_B64[] = {'; \
	  base64 < $(PAGE) | tr -d '\n' | od -An -v -tu1 | awk '{ for (i = 1; i <= NF; i++) printf "%s,", $$i }'; \
	  echo '0};'; \
	} > $(GEN)
	@echo "$(GEN): $$(wc -c < $(GEN) | tr -d ' ') bytes"

$(LOADING_GEN): $(LOADING)
	@{ \
	  echo '/* GENERATED by Makefile — do not edit. base64 of loading.html */'; \
	  echo 'static const char LOADING_B64[] = {'; \
	  base64 < $(LOADING) | tr -d '\n' | od -An -v -tu1 | awk '{ for (i = 1; i <= NF; i++) printf "%s,", $$i }'; \
	  echo '0};'; \
	} > $(LOADING_GEN)
	@echo "$(LOADING_GEN): $$(wc -c < $(LOADING_GEN) | tr -d ' ') bytes"

$(ANNOTATOR_GEN): $(ANNOTATOR)
	@{ \
	  echo '/* GENERATED by Makefile — do not edit. base64 of design-annotator.js */'; \
	  echo 'static const char DESIGN_ANNOTATOR_B64[] = {'; \
	  base64 < $(ANNOTATOR) | tr -d '\n' | od -An -v -tu1 | awk '{ for (i = 1; i <= NF; i++) printf "%s,", $$i }'; \
	  echo '0};'; \
	} > $(ANNOTATOR_GEN)
	@echo "$(ANNOTATOR_GEN): $$(wc -c < $(ANNOTATOR_GEN) | tr -d ' ') bytes"

# Embeds assets/logo.png in the binary as raw bytes (generated header), used as
# the GTK window icon on Linux — no asset file at runtime. macOS ignores it (it
# gets its icon from the .icns), so this is only a prerequisite of the Linux build.
$(LOGO_HDR): $(LOGO)
	@{ \
	  echo '/* GENERATED by Makefile — do not edit. bytes of assets/logo.png */'; \
	  echo 'static const unsigned char LOGO_PNG[] = {'; \
	  od -An -v -tu1 < $(LOGO) | awk '{ for (i = 1; i <= NF; i++) printf "%s,", $$i }'; \
	  echo ''; \
	  echo '};'; \
	  echo 'static const unsigned int LOGO_PNG_LEN = sizeof(LOGO_PNG);'; \
	} > $(LOGO_HDR)
	@echo "$(LOGO_HDR): embedded $$(wc -c < $(LOGO) | tr -d ' ') bytes of $(LOGO)"

# HTTP server (dstudio.c) as an object: its main becomes ds4_serve_main.
build/dstudio.o: $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p build
	$(CC) $(CFLAGS) -DDS4_WITH_WEBVIEW -c $(SRC) -o $@

# Entry point + native webview window. On Linux $(APP_DEPS) pulls in logo_data.h.
build/app.o: $(APP) $(APP_DEPS)
	@mkdir -p build
	$(APPCXX) $(APP_CXXFLAGS) -c $(APP) -o $@

$(BIN): build/dstudio.o build/app.o $(BIN_DEPS) $(OCR_HELPER)
	$(APPCXX) build/dstudio.o build/app.o $(APP_LDFLAGS) -o $@
ifeq ($(UNAME),Darwin)
	@# custom icon in the resource fork; does not touch data fork or signature (see above)
	@cp $(ICNS) .icontmp.icns 2>/dev/null && sips -i .icontmp.icns >/dev/null 2>&1 \
	  && DeRez -only icns .icontmp.icns > .icontmp.rsrc 2>/dev/null \
	  && Rez -append .icontmp.rsrc -o $@ 2>/dev/null \
	  && SetFile -a C $@ 2>/dev/null \
	  && echo "icon applied to $@" \
	  || echo "icon not applied (macOS tools missing?)"; \
	  rm -f .icontmp.icns .icontmp.rsrc
endif

$(DESKTOP): $(BIN) $(LOGO) Makefile
ifeq ($(UNAME),Linux)
	@abs_bin="$$(pwd)/$(BIN)"; \
	abs_icon="$$(pwd)/$(LOGO)"; \
	{ \
	  echo "[Desktop Entry]"; \
	  echo "Type=Application"; \
	  echo "Name=DStudio"; \
	  echo "Comment=Local DS4 desktop studio"; \
	  echo "Exec=$$abs_bin"; \
	  echo "Icon=$$abs_icon"; \
	  echo "Terminal=false"; \
	  echo "Categories=Development;"; \
	  echo "StartupNotify=true"; \
	  echo "StartupWMClass=$(LINUX_APP_ID)"; \
	} > $@
	@chmod 0755 $@
	@echo "$@: desktop launcher generated"
else
	@echo "desktop launcher generation is for Linux only"
endif

install-desktop: $(BIN)
ifeq ($(UNAME),Linux)
	@mkdir -p "$(DESKTOP_INSTALL_DIR)" "$(ICON_INSTALL_DIR)"
	@install -m 0644 "$(LOGO)" "$(ICON_INSTALL_DIR)/$(LINUX_APP_ID).png"
	@abs_bin="$$(pwd)/$(BIN)"; \
	{ \
	  echo "[Desktop Entry]"; \
	  echo "Type=Application"; \
	  echo "Name=DStudio"; \
	  echo "Comment=Local DS4 desktop studio"; \
	  echo "Exec=$$abs_bin"; \
	  echo "Icon=$(LINUX_APP_ID)"; \
	  echo "Terminal=false"; \
	  echo "Categories=Development;"; \
	  echo "StartupNotify=true"; \
	  echo "StartupWMClass=$(LINUX_APP_ID)"; \
	} > "$(DESKTOP_INSTALL_DIR)/$(DESKTOP)"
	@chmod 0644 "$(DESKTOP_INSTALL_DIR)/$(DESKTOP)"
	@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$(DESKTOP_INSTALL_DIR)" >/dev/null 2>&1 || true
	@command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -q "$(XDG_DATA_HOME)/icons/hicolor" >/dev/null 2>&1 || true
	@echo "Installed $(DESKTOP_INSTALL_DIR)/$(DESKTOP)"
else
	@echo "make install-desktop is for Linux only"
endif

uninstall-desktop:
ifeq ($(UNAME),Linux)
	@rm -f "$(DESKTOP_INSTALL_DIR)/$(DESKTOP)" "$(ICON_INSTALL_DIR)/$(LINUX_APP_ID).png"
	@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$(DESKTOP_INSTALL_DIR)" >/dev/null 2>&1 || true
	@command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -q "$(XDG_DATA_HOME)/icons/hicolor" >/dev/null 2>&1 || true
	@echo "Removed Linux desktop launcher/icon"
else
	@echo "make uninstall-desktop is for Linux only"
endif

run: $(BIN)
	./$(BIN) $(PORT) $(DS4_DIR)

# Local checks execute production functions, subprocesses, HTTP and browser flows.
$(TEST_UNIT): tests/unit/lan_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/lan_unit.c -o $@

$(TEST_SERVER): $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $(SRC) -o $@

test-lan-unit: $(TEST_UNIT)
	@$(TEST_UNIT)

.PHONY: test-design-start test-quality-baseline test-launch-preflight test-launch-control test-ui-launch test-agent-spawn
$(TEST_BUILD)/launch_preflight_unit: tests/unit/launch_preflight_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/launch_preflight_unit.c -o $@

test-launch-preflight: $(TEST_BUILD)/launch_preflight_unit
	@$(TEST_BUILD)/launch_preflight_unit

# Production launch-dependency capture on real fixture trees; no inference.
.PHONY: test-launch-dependencies
$(TEST_BUILD)/launch_dependencies_unit: tests/unit/launch_dependencies_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/launch_dependencies_unit.c -o $@
test-launch-dependencies: $(TEST_BUILD)/launch_dependencies_unit
	@$(TEST_BUILD)/launch_dependencies_unit
check-fast: test-launch-dependencies

.PHONY: test-v1-relay
$(TEST_BUILD)/v1_relay_unit: tests/unit/v1_relay_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/v1_relay_unit.c -pthread -o $@
test-v1-relay: $(TEST_BUILD)/v1_relay_unit
	@$(TEST_BUILD)/v1_relay_unit
check-fast: test-v1-relay

# Agent IDE workspace files: real handlers/dispatcher on a temporary workspace.
.PHONY: test-agent-workspace
$(TEST_BUILD)/agent_workspace_unit: tests/unit/agent_workspace_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/agent_workspace_unit.c -pthread -o $@
test-agent-workspace: $(TEST_BUILD)/agent_workspace_unit
	@$(TEST_BUILD)/agent_workspace_unit
check-fast: test-agent-workspace

.PHONY: test-v1-proxy-exchange
test-v1-proxy-exchange: $(TEST_SERVER)
	@node tests/integration/v1_proxy_exchange_test.mjs $(TEST_SERVER)
check-fast: test-v1-proxy-exchange

.PHONY: test-roadmap-request
test-roadmap-request:
	@node tests/unit/roadmap_request_test.mjs
	@node tests/unit/roadmap_generation_test.mjs
	@node tests/unit/roadmap_audit_test.mjs
	@node tests/unit/roadmap_evidence_test.mjs
	@node tests/unit/roadmap_edit_test.mjs
	@node tests/unit/roadmap_notes_test.mjs
	@node tests/unit/roadmap_view_test.mjs
check-fast: test-roadmap-request

.PHONY: test-ui-learn-audit test-real-roadmap-audit
test-ui-learn-audit:
	@DSTUDIO_TEST_LEARN_AUDIT_PARTIAL=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_AUDIT_PARTIAL=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_AUDIT_RECOVERY=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_AUDIT_RECOVERY=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_AUDIT_UNVERIFIED=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_AUDIT_UNVERIFIED=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs

.PHONY: test-ui-learn-notes
test-ui-learn-notes:
	@DSTUDIO_TEST_LEARN_NOTES=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_NOTES=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs

.PHONY: test-ui-learn-sources test-ui-learn-engine-error test-ui-learn-large
test-ui-learn-sources:
	@DSTUDIO_TEST_LEARN_SOURCES=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_SOURCES=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs

test-ui-learn-engine-error:
	@DSTUDIO_TEST_LEARN_ENGINE_ERROR=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_ENGINE_ERROR=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs

test-ui-learn-large:
	@DSTUDIO_TEST_LEARN_LARGE=1 DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_LARGE=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs

test-real-roadmap-audit: $(BIN)
	@DSTUDIO_LIVE_ROADMAP_AUDIT=1 node tests/live/real_roadmap_audit_test.mjs $(BIN)

# Real weights: Learn learner-message reply and targeted stage rewrite. Uses
# DSTUDIO_LIVE_HOST when set (an already running host whose engine must report
# effective SSD streaming); otherwise starts an isolated host with SSD streaming.
.PHONY: test-real-roadmap-notes
test-real-roadmap-notes: $(BIN)
	@DSTUDIO_LIVE_ROADMAP_NOTES=1 node tests/live/real_roadmap_notes_test.mjs $(BIN)

.PHONY: test-ui-learn-recovery
test-ui-learn-recovery:
	@DSTUDIO_TEST_LEARN_RECOVERY=1 DSTUDIO_TEST_LEARN_THINK_LEVEL=max DSTUDIO_TEST_LEARN_RESUME_THINK_LEVEL=high DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_LEARN_RECOVERY=1 DSTUDIO_TEST_LEARN_THINK_LEVEL=max DSTUDIO_TEST_LEARN_RESUME_THINK_LEVEL=high DSTUDIO_TEST_LEARN_LEGACY_DRAFT=1 DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_playwright_test.mjs

$(TEST_BUILD)/agent_spawn_unit: tests/unit/agent_spawn_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/agent_spawn_unit.c -o $@

test-agent-spawn: $(TEST_BUILD)/agent_spawn_unit
	@$(TEST_BUILD)/agent_spawn_unit

test-design-start: $(TEST_SERVER) test-launch-preflight
	@node tests/unit/design_catalog_test.mjs
	@node tests/unit/loading_launch_test.mjs
	@node tests/integration/design_start_http_test.mjs $(TEST_SERVER)

test-launch-control: $(TEST_SERVER)
	@node tests/integration/launch_control_http_test.mjs $(TEST_SERVER)

test-ui-launch:
	@node tests/browser/ui_launch_control_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_launch_control_playwright_test.mjs

# Settings Connection: DeepSeek key, Server URL, the provider's 401/402 errors,
# a missing key, and switching back to the local model (Chromium and WebKit).
# SIMULATED DeepSeek API, remote endpoint, host and engine; no network.
.PHONY: test-ui-cloud-backend
test-ui-cloud-backend:
	@node tests/browser/ui_cloud_backend_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_cloud_backend_playwright_test.mjs

check-fast: test-ui-cloud-backend

test-quality-baseline:
	@node tests/unit/quality_baseline_test.mjs
	@node tests/unit/artifact_run_test.mjs

.PHONY: test-common-quality-oracle
test-common-quality-oracle:
	@python3 -B tests/unit/common_model_quality_test.py
	@python3 -B tests/unit/common_quality_interval_oracle_test.py
	@node tests/integration/http_deadline_test.mjs
	@node tests/integration/common_quality_runner_test.mjs
	@node tests/integration/common_quality_regrade_test.mjs
	@node tests/unit/common_quality_summary_test.mjs

# Preflight used by sequential real-model runs: controlled process tables plus
# one real snapshot. It starts no model and signals no process.
.PHONY: test-heavy-preflight
test-heavy-preflight:
	@node tests/unit/heavy_preflight_test.mjs

check-fast: test-heavy-preflight

# Campaign coverage accounting on synthetic receipts and the shipped matrix.
.PHONY: test-quality-campaign
test-quality-campaign:
	@node tests/unit/quality_campaign_test.mjs

check-fast: test-quality-campaign

# Identities bound into campaign receipts: weight digests and their cache,
# pinned verification, engine receipts, repository ceiling, patch-set digest.
.PHONY: test-campaign-identity
test-campaign-identity:
	@node tests/unit/campaign_identity_test.mjs

check-fast: test-campaign-identity

# Suite census: which test files the Makefile targets and broad gates reach.
# `node tests/support/test_census.mjs` prints the census of this repository.
.PHONY: test-census
test-census:
	@node tests/unit/test_census_test.mjs

check-fast: test-census

# The gate runner: `node tests/support/gate_run.mjs check-fast` runs a gate one
# target at a time and keeps a receipt and a log per target.
.PHONY: test-gate-run
test-gate-run:
	@node tests/unit/gate_run_test.mjs

check-fast: test-gate-run

# The usage-case matrix (every way the app is used and the test that executes
# it): `node tests/support/usage_matrix.mjs` prints its coverage.
.PHONY: test-usage-matrix
test-usage-matrix:
	@node tests/unit/usage_matrix_test.mjs

check-fast: test-usage-matrix

# Real host HTTP and process groups with tiny fixture download scripts: a
# vision-capable model download continues with its own encoder. No weights.
.PHONY: test-model-vision-companion
test-model-vision-companion: $(TEST_SERVER)
	@node tests/integration/model_vision_companion_host_test.mjs $(TEST_SERVER)

ifeq ($(UNAME),Darwin)
check-fast: test-model-vision-companion
endif

# REAL inference, explicit: the frozen common-100 corpus through the production
# host for one installed model, started alone. HOST_QUALITY_ARGS selects it, for
# example "--model gguf/Qwen3.6-35B-A3B-UD-Q6_K_XL.gguf". Not part of check-real.
.PHONY: test-host-common-quality
test-host-common-quality: $(TEST_SERVER)
	@node tests/live/host_common_quality.mjs $(HOST_QUALITY_ARGS)

.PHONY: test-qwen-quality-chart
test-qwen-quality-chart:
	@python3 tests/unit/qwen_quality_chart_test.py

check-fast: test-qwen-quality-chart

ifeq ($(UNAME),Darwin)
check-fast: test-common-quality-oracle
endif

.PHONY: test-engine-startup
test-engine-startup: $(TEST_SERVER)
	@node tests/integration/engine_startup_test.mjs $(TEST_SERVER)

check-fast: test-design-start test-quality-baseline test-launch-control test-ui-launch
ifneq ($(OS),Windows_NT)
check-fast: test-engine-startup
endif
ifeq ($(UNAME),Darwin)
check-fast: test-agent-spawn
endif

.PHONY: test-steering test-goal test-steering-patch test-steering-runtime
.PHONY: test-unified-patch test-agent-build test-agent-patch-migration test-agent-native-build test-runtime-patch-migration
.PHONY: test-backend-link test-qwen38-agent test-metal-workspace test-qwen38-tool-oracle
test-backend-link:
	@node tests/integration/backend_link_test.mjs

$(TEST_BUILD)/unified-patch-unit: tests/unit/unified_patch_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/unified_patch_unit.c -o $@

test-unified-patch: $(TEST_BUILD)/unified-patch-unit
	@$(TEST_BUILD)/unified-patch-unit

$(TEST_BUILD)/agent-build-probe: tests/support/agent_build_probe.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/support/agent_build_probe.c -o $@

test-agent-build: $(TEST_BUILD)/agent-build-probe
	@node tests/integration/agent_build_test.mjs $(TEST_BUILD)/agent-build-probe

test-agent-patch-migration:
	@node tests/integration/agent_patch_migration_test.mjs

$(TEST_BUILD)/remote-turn-error-unit: tests/unit/remote_turn_error_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

.PHONY: test-remote-turn-error test-remote-structured-tools
test-remote-turn-error: $(TEST_BUILD)/remote-turn-error-unit
	@$<

# Supply already-built isolated binaries; no implicit user-engine rebuild.
test-remote-structured-tools: $(TEST_BUILD)/remote-turn-error-unit
	@test -n "$(REMOTE_TOOL_AGENT)" || (echo 'Set REMOTE_TOOL_AGENT to a built native Agent binary' && exit 1)
	@node tests/integration/remote_structured_tools_test.mjs "$(REMOTE_TOOL_AGENT)"

# A remote model's Agent on a computer without ds4: the real host installs the
# bundled sources, builds the tools runtime and starts it (no model, offline).
.PHONY: test-remote-tools-install
test-remote-tools-install: $(TEST_SERVER)
	@node tests/integration/remote_tools_install_test.mjs $(TEST_SERVER)

# The launcher must export the OpenAI structured tool protocol for EVERY remote
# model backend (cloud https and LAN http), not only an owned local endpoint.
# Real host spawn of ds4-agent-jsonl against a dead URL: no model, no network,
# no tokens; reads the spawned child's environment.
.PHONY: test-remote-agent-tool-protocol
test-remote-agent-tool-protocol: $(TEST_SERVER)
	@node tests/integration/remote_agent_tool_protocol_test.mjs $(TEST_SERVER)

# A remote ds4 model's DSML tool call through the real client host, a second
# host's /v1 proxy and a scripted ds4-server (simulated model, no weights).
# The supplied Agent's build directory is copied, never written.
.PHONY: test-remote-ds4-text-tools
test-remote-ds4-text-tools: $(TEST_SERVER)
	@test -n "$(REMOTE_TOOL_AGENT)" || (echo 'Set REMOTE_TOOL_AGENT to a built native Agent binary' && exit 1)
	@node tests/integration/remote_ds4_text_tools_test.mjs $(TEST_SERVER) "$(REMOTE_TOOL_AGENT)"

check-fast: test-remote-turn-error

test-runtime-patch-migration:
	@node tests/integration/runtime_patch_migration_test.mjs

# macOS: source-only snapshots and real compiler/tool execution, no weights.
AGENT_MAIN_TREE ?= ds4
AGENT_LAGUNA_TREE ?= ds4-laguna-s21

# Explicit, model-free: ten native prompt builders of the built main engine,
# compiled as private probe objects. Needs an already built AGENT_MAIN_TREE.
.PHONY: test-upstream-agent-prompt
test-upstream-agent-prompt:
	@node tests/integration/upstream_agent_prompt_test.mjs "$(AGENT_MAIN_TREE)"
test-agent-native-build: $(TEST_BUILD)/agent-build-probe $(TEST_BUILD)/remote-turn-error-unit
	@node tests/integration/agent_native_build_test.mjs "$(AGENT_MAIN_TREE)" "$(AGENT_LAGUNA_TREE)"

# Requires the already built ds4 main with the matching native Agent.
# No automatic download.
QWEN38_AGENT_TREE ?= ds4
QWEN38_AGENT_FLAGS ?= --sanitize

# Executes the patched native compaction function with controlled session
# failures/cancellation; no model loads or mutations of supplied checkouts.
.PHONY: test-agent-compaction
test-agent-compaction:
	@node tests/integration/agent_compaction_test.mjs "$(AGENT_LAGUNA_TREE)" --family laguna

# Reads the real GGUF vocabularies only; does not load weight tensors or run a
# language model. Missing model files are failures, not skipped green checks.
COMPACTION_LAGUNA_MODEL ?= ds4/gguf/laguna-s-2.1-Q4_K_M.gguf
.PHONY: test-agent-continuation test-agent-continuation-oracle test-agent-continuation-live
test-agent-continuation-oracle:
	@node --test tests/unit/agent_continuation_oracle_test.mjs
	@node --test tests/unit/agent_continuation_control_test.mjs

.PHONY: test-agent-idle test-agent-runtime-notice
test-agent-idle:
	@node tests/integration/agent_idle_test.mjs "$(AGENT_IDLE_ENGINE)" $(AGENT_IDLE_FLAGS)

test-agent-runtime-notice:
	@node tests/unit/agent_runtime_notice_test.mjs $(AGENT_NOTICE_RECEIPT)

test-agent-continuation: test-agent-continuation-oracle
	@node tests/integration/agent_compaction_test.mjs "$(AGENT_LAGUNA_TREE)" --family laguna --tokenizer-model "$(COMPACTION_LAGUNA_MODEL)"

# Explicit single-engine live invocation. No weight download or app restart;
# run each family sequentially with its own passing native build receipt.
test-agent-continuation-live: $(TEST_BUILD)/agent-build-probe test-agent-continuation-oracle
	@node tests/live/agent_continuation_live.mjs "$(CONTINUATION_BUILD_RECEIPT)" "$(CONTINUATION_FAMILY)" "$(CONTINUATION_MODEL)"

test-qwen38-agent:
	@node tests/integration/qwen38_agent_test.mjs "$(QWEN38_AGENT_TREE)" $(QWEN38_AGENT_FLAGS)

.PHONY: test-qwen-session-reset
test-qwen-session-reset:
	@node tests/integration/agent_reset_test.mjs "$(QWEN38_AGENT_TREE)" --qwen38 --sanitize

test-qwen38-tool-oracle:
	@node tests/unit/qwen38_tool_oracle_test.mjs

# Existing native objects only; no engine mutation, build or weights download.
METAL_WORKSPACE_TREES ?= ds4 ds4-laguna-s21
test-metal-workspace: $(TEST_BUILD)/agent-build-probe
	@node tests/integration/metal_workspace_test.mjs $(TEST_BUILD)/agent-build-probe $(METAL_WORKSPACE_TREES)

check-fast: test-unified-patch test-agent-build

$(TEST_BUILD)/steering-transport-test: tests/integration/steering_transport_test.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN) extension/remote/dstudio_remote_llm.c extension/remote/dstudio_remote_llm.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/integration/steering_transport_test.c extension/remote/dstudio_remote_llm.c -o $@

test-steering: $(TEST_BUILD)/steering-transport-test
	@$(TEST_BUILD)/steering-transport-test

.PHONY: test-ui-waiting-messages
test-ui-waiting-messages:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_waiting_messages_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_waiting_messages_test.mjs

check-fast: test-ui-waiting-messages

$(TEST_BUILD)/goal-unit: tests/unit/goal_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/goal_unit.c -o $@

test-goal: $(TEST_BUILD)/goal-unit
	@$(TEST_BUILD)/goal-unit

STEERING_TREES ?= ds4 ds4-laguna-s21
STEERING_BINARIES ?= ds4/ds4-agent-jsonl ds4/ds4-cowork ds4/ds4-design ds4-laguna-s21/ds4-agent-jsonl ds4-laguna-s21/ds4-cowork
$(TEST_BUILD)/steering-patch-test: tests/integration/steering_patch_test.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/integration/steering_patch_test.c -o $@

test-steering-patch: $(TEST_BUILD)/steering-patch-test
	@$(TEST_BUILD)/steering-patch-test $(STEERING_TREES)

# Requires already built/patched runtimes; no downloads, model load or app restart.
test-steering-runtime:
	node tests/integration/runtime_steering_test.mjs $(STEERING_BINARIES)

$(TEST_BUILD)/engine_setup_unit: tests/unit/engine_setup_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/engine_setup_unit.c -o $@

# llama.cpp model ownership: routing, preflight and /props readiness (no model).
$(TEST_BUILD)/resident_runtime_unit: tests/unit/resident_runtime_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/resident_runtime_unit.c -o $@

.PHONY: test-resident-unit
test-resident-unit: $(TEST_BUILD)/resident_runtime_unit
	@$(TEST_BUILD)/resident_runtime_unit

# The production llama-server guard with real processes and a stand-in server.
.PHONY: test-resident-guard
test-resident-guard: $(TEST_SERVER)
	@node tests/integration/resident_guard_test.mjs $(TEST_SERVER)

check-fast: test-resident-unit test-resident-guard

# Disk snapshots of the llama-server slot (src/dstudio_kv_snapshot.c; off by
# default, DSTUDIO_LLAMA_KV_SNAPSHOTS=1 opts in): its pure decisions, then the
# production host against a scripted llama-server and a simulated runtime.
# No model, no llama.cpp build, no inference.
$(TEST_BUILD)/llama_kv_snapshot_unit: tests/unit/llama_kv_snapshot_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/llama_kv_snapshot_unit.c -o $@

.PHONY: test-llama-kv-snapshot-unit test-llama-kv-snapshot test-llama-kv-snapshot-runtime
test-llama-kv-snapshot-unit: $(TEST_BUILD)/llama_kv_snapshot_unit
	@$(TEST_BUILD)/llama_kv_snapshot_unit
test-llama-kv-snapshot: test-llama-kv-snapshot-unit $(TEST_SERVER)
	@node tests/integration/llama_kv_snapshot_test.mjs $(TEST_SERVER)
check-fast: test-llama-kv-snapshot
# The announcements of the REAL runtimes (already built; simulated model
# frames), read by the production parser:
#   make test-llama-kv-snapshot-runtime REMOTE_TOOL_AGENT=ds4/ds4-agent-jsonl [DESIGN_BINARY=ds4/ds4-design]
test-llama-kv-snapshot-runtime: $(TEST_BUILD)/llama_kv_snapshot_unit
	@test -n "$(REMOTE_TOOL_AGENT)" || (echo 'Set REMOTE_TOOL_AGENT to a built native Agent binary' && exit 1)
	@node tests/integration/llama_kv_snapshot_runtime_test.mjs $(TEST_BUILD)/llama_kv_snapshot_unit $(REMOTE_TOOL_AGENT) $(DESIGN_BINARY)
# REAL weights (Qwen3.6 UD-Q6_K_XL and Qwen3.8-27B UD-Q6_K_XL, one engine at a
# time): the restored second turn must equal the live one; the re-prefilled one
# is recorded. DSTUDIO_KV_MODELS=qwen36|qwen27 selects one. Until it passes the
# store stays off by default.
.PHONY: test-llama-kv-snapshot-live
test-llama-kv-snapshot-live: $(TEST_SERVER)
	@node tests/live/llama_kv_snapshot_live_test.mjs $(TEST_SERVER)

# scripts/install-llama.py recipes (static macOS, dynamic Linux/Windows),
# receipts and leases; toolchains simulated, nothing compiled.
.PHONY: test-llama-install-profile
test-llama-install-profile:
	@python3 tests/unit/llama_install_profile_test.py

check-fast: test-llama-install-profile

# Harness bridge (pi/opencode as the Agent runtime): production classes with
# simulated harnesses, host RPC and models; then the harness patch lifecycle
# and bundled-source identity. Real models: make test-harness-live.
.PHONY: test-harness-bridge test-harness-patches
test-harness-bridge:
	@node tests/unit/harness_bridge_test.mjs
test-harness-patches:
	@python3 tests/integration/harness_patches_test.py

check-fast: test-harness-bridge test-harness-patches

# pi/OpenCode as the Agent runtime through the real host, launch preparation
# and bridge: a missing harness, a harness or runtime dying mid-turn, GSA/RSA
# refused on a harness. pi, OpenCode and their replies are SIMULATED; no model.
.PHONY: test-harness-host
test-harness-host: $(TEST_SERVER)
	@node tests/integration/harness_host_test.mjs $(TEST_SERVER)

check-fast: test-harness-host

# MLX runtime (bundled wheels in src/engines/mlx): installer helpers with
# simulated interpreters (check-fast), and a real offline installation with
# outbound network denied (explicit; macOS 26, Python 3.12-3.14, no model).
.PHONY: test-mlx-install-unit test-mlx-install
test-mlx-install-unit:
	@python3 tests/unit/mlx_install_test.py
	@python3 tests/unit/mlx_tool_stream_test.py
test-mlx-install:
	@python3 tests/integration/mlx_install_offline_test.py

# MLX weight download through the host (Apple Silicon): real HTTP, children
# and files with a simulated installer/downloader; no network or model.
.PHONY: test-mlx-download-host
test-mlx-download-host: $(TEST_SERVER)
	@node tests/integration/mlx_download_host_test.mjs "$(TEST_SERVER)"

.PHONY: test-mlx-model-ui
test-mlx-model-ui:
	@node tests/unit/mlx_model_ui_test.mjs

check-fast: test-mlx-install-unit test-mlx-download-host test-mlx-model-ui

# Model downloads and disk space, in the production page against the real host
# (Chromium and WebKit; macOS, task-owned HFS+ volumes made with hdiutil).
# test-download-disk-full: the production Qwen downloader and curl hit a real
# ENOSPC; the Hugging Face server is a SIMULATED loopback fixture. test-partial-
# download-delete: Delete partial frees a stopped download's measured bytes;
# the transfer and Laguna cache partials are SIMULATED. No network or model.
.PHONY: test-download-disk-full test-partial-download-delete
test-download-disk-full: $(TEST_SERVER)
	@node tests/browser/ui_download_disk_full_playwright_test.mjs "$(TEST_SERVER)"
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_download_disk_full_playwright_test.mjs "$(TEST_SERVER)"
test-partial-download-delete: $(TEST_SERVER)
	@node tests/browser/ui_partial_download_delete_playwright_test.mjs "$(TEST_SERVER)"
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_partial_download_delete_playwright_test.mjs "$(TEST_SERVER)"

check-fast: test-download-disk-full test-partial-download-delete

# Upgrade, interruption and recovery of the engine installations (PLAN.MD P5):
# the production installers, host CLI, launch worker, guard and HTTP host as
# real processes in task-owned profiles with spaces, network denied. Toolchains
# are SIMULATED (stand-in cmake, make and CPython); nothing is compiled, no
# model. About two minutes in all on an M2 Max; macOS 26 on Apple Silicon.
.PHONY: test-install-recovery
test-install-recovery: $(TEST_SERVER)
	@python3 tests/integration/engine_source_recovery_test.py "$(TEST_SERVER)"
	@python3 tests/integration/llama_install_recovery_test.py "$(TEST_SERVER)"
	@python3 tests/integration/mlx_install_recovery_test.py "$(TEST_SERVER)"
	@node tests/integration/install_recovery_host_test.mjs "$(TEST_SERVER)"

check-fast: test-install-recovery

# Engine installation on a full disk (task-owned HFS+ volumes via hdiutil): the
# production main source installer and the host's --install-engine llama hit a
# real ENOSPC while copying or building, then retry. SIMULATED cmake and
# llama.cpp fixture snapshot, network denied, no model; macOS, under a minute.
.PHONY: test-install-disk-full
test-install-disk-full: $(TEST_SERVER)
	@python3 tests/integration/install_disk_full_test.py "$(TEST_SERVER)"

# Force quit (SIGKILL to the host) while a SCRIPTED llama-server stands in for
# the loaded model and a Chat turn streams; then relaunch on the same profile.
.PHONY: test-force-quit-relaunch
test-force-quit-relaunch: $(TEST_SERVER)
	@node tests/integration/force_quit_relaunch_test.mjs "$(TEST_SERVER)"

check-fast: test-install-disk-full test-force-quit-relaunch

# REAL offline upgrades over an earlier installation, network denied, no model.
# Explicit, outside check-fast: llama.cpp compiles for a few minutes of CPU;
# MLX creates a real virtual environment and installs the bundled wheels.
.PHONY: test-llama-upgrade-real test-mlx-upgrade-real
test-llama-upgrade-real:
	@python3 tests/integration/llama_upgrade_real_build_test.py
test-mlx-upgrade-real:
	@python3 tests/integration/mlx_upgrade_real_test.py

# Real offline build of the dynamic (Linux/Windows) layout on macOS: every CPU
# variant and Metal as loadable modules. Explicit; a few minutes of CPU. Add
# LLAMA_DYNAMIC_INFER=gguf/MODEL.gguf to also load existing weights once.
.PHONY: test-llama-dynamic-build
test-llama-dynamic-build:
	@python3 tests/integration/llama_dynamic_build_test.py $(if $(LLAMA_DYNAMIC_INFER),--infer $(LLAMA_DYNAMIC_INFER))

# REAL inference: the bundled llama.cpp engine with the pinned Qwen weights,
# one model at a time (DSTUDIO_LLAMA_MODELS=qwen36|qwen27). Builds llama.cpp
# on first use; refuses to run while another engine holds port 28000.
.PHONY: test-llama-resident-live
test-llama-resident-live: $(TEST_SERVER)
	@node tests/live/llama_resident_live_test.mjs

# REAL inference through the harness bridge: pi and opencode as the Agent
# runtime with Qwen3.6/27B (llama.cpp) and DeepSeek (bridge-owned ds4-server).
# Needs scripts/install-harness.py first; DSTUDIO_HARNESSES / DSTUDIO_HARNESS_MODELS
# select one combination. Sequential; refuses to run beside an engine on 28000.
.PHONY: test-harness-live
test-harness-live: $(TEST_SERVER)
	@node tests/live/harness_live_test.mjs

.PHONY: test-engine-setup-unit
$(TEST_BUILD)/chat_store_unit: tests/unit/chat_store_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/chat_store_unit.c -pthread -o $@

.PHONY: test-chat-store-unit
test-chat-store-unit: $(TEST_BUILD)/chat_store_unit
	@$(TEST_BUILD)/chat_store_unit
check-fast: test-chat-store-unit

.PHONY: test-ui-persistence
test-ui-persistence: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_persistence_playwright_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_persistence_playwright_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium DSTUDIO_TEST_LEARN_STORAGE_FAILURE=1 node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit DSTUDIO_TEST_LEARN_STORAGE_FAILURE=1 node tests/browser/ui_roadmap_playwright_test.mjs
test-ui-browser: test-ui-persistence

# Real host /v1 relay; a scripted engine process is killed mid-answer (no model).
.PHONY: test-ui-chat-engine-death
test-ui-chat-engine-death: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_chat_engine_death_playwright_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_chat_engine_death_playwright_test.mjs $(TEST_SERVER)
check-fast: test-ui-chat-engine-death

test-engine-setup-unit: $(TEST_BUILD)/engine_setup_unit
	@$(TEST_BUILD)/engine_setup_unit
	@node tests/unit/agent_session_capability_test.mjs

check-fast: test-engine-setup-unit

# Release admission is read-only and checks explicit, independently prepared
# source checkouts. Ordinary app builds never fetch sources or run this gate.
.PHONY: check-engine-upstream test-engine-upstream test-engine-pins
ENGINE_UPSTREAM_FLAGS ?=
ENGINE_UPSTREAM_APP ?= ./dstudio
ENGINE_UPSTREAM_PLATFORM ?= all
check-engine-upstream:
	@node scripts/check-engine-upstream.mjs $(ENGINE_UPSTREAM_FLAGS) --application "$(ENGINE_UPSTREAM_APP)" --platform "$(ENGINE_UPSTREAM_PLATFORM)"

test-engine-upstream:
	@node tests/integration/engine_upstream_test.mjs

test-engine-pins: $(TEST_SERVER)
	@node tests/integration/engine_pins_test.mjs "$(TEST_SERVER)"

# The shipped admission manifest against the shipped patches and the built
# app's installer pins. No network or Git history: not the source review.
.PHONY: test-engine-upstream-manifest
test-engine-upstream-manifest: $(TEST_SERVER)
	@node tests/integration/engine_upstream_manifest_test.mjs "$(TEST_SERVER)"

check-fast: test-engine-upstream-manifest

# The main-track source-delta review (scripts/engine-delta-review.mjs): the
# shipped inventory and reviews against the shipped files, the compiled path
# rules against the macOS preprocessor, and the generator on a synthetic Git
# history whose output goes through the real admission checker. No network,
# no upstream history, no engine: a classification check, not a source review.
.PHONY: test-engine-delta-review
test-engine-delta-review:
	@node tests/integration/engine_delta_review_test.mjs

check-fast: test-engine-delta-review

check-fast: test-engine-upstream test-engine-pins

.PHONY: test-qwen27-download test-qwen27-download-host test-ui-qwen27-download test-qwen27-download-settings-live
test-qwen27-download:
	@python3 tests/integration/qwen27_download_test.py

$(TEST_BUILD)/model-download-unit: tests/unit/model_download_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/model_download_unit.c -o $@

test-qwen27-download-host: $(TEST_SERVER) $(TEST_BUILD)/model-download-unit
	@$(TEST_BUILD)/model-download-unit
	@node tests/integration/qwen27_download_host_test.mjs "$(TEST_SERVER)"

test-ui-qwen27-download: $(TEST_SERVER)
	@node tests/browser/ui_qwen27_download_playwright_test.mjs "$(TEST_SERVER)"

test-qwen27-download-settings-live: $(TEST_SERVER)
	@test -n "$(QWEN27_INSTALL_ROOT)" || { echo 'Set QWEN27_INSTALL_ROOT to an existing pinned installation with both real components'; exit 2; }
	@node tests/live/qwen27_download_settings_live_test.mjs "$(TEST_SERVER)" "$(QWEN27_INSTALL_ROOT)"

check-fast: test-qwen27-download test-qwen27-download-host

# Every pinned Qwen3.6/27B variant (scripts/qwen-variants.json): the generic
# downloader and download-model.sh against a loopback fixture, the host's
# catalog loader and its consumers on fixture files, downloads through the
# real host with simulated installers, and the UI catalog functions. Model
# files are tiny or sparse; no network, engine or weights. The original pins
# stay frozen.
.PHONY: test-qwen-variants
$(TEST_BUILD)/qwen_variants_unit: tests/unit/qwen_variants_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/qwen_variants_unit.c -o $@
test-qwen-variants: $(TEST_SERVER) $(TEST_BUILD)/qwen_variants_unit test-qwen27-model-ui
	@python3 tests/integration/qwen_variant_download_test.py
	@$(TEST_BUILD)/qwen_variants_unit
	@node tests/integration/qwen_variant_download_host_test.mjs "$(TEST_SERVER)"
	@node tests/unit/qwen_variants_ui_test.mjs

check-fast: test-qwen-variants

.PHONY: test-engine-sources
test-engine-sources:
	@python3 tests/integration/bundled_engine_sources_test.py

check-fast: test-engine-sources

.PHONY: test-engine-updates
test-engine-updates: $(TEST_SERVER)
	@node tests/integration/engine_updates_test.mjs "$(TEST_SERVER)"

check-fast: test-engine-updates

.PHONY: test-qwen38-prepare-patch test-qwen38-prepare-live
test-qwen38-prepare-patch:
	@node tests/integration/qwen38_prepare_patch_test.mjs "$(QWEN38_AGENT_TREE)"

# Explicit real Metal run; supply existing weights and an already-built,
# patched candidate. No downloads or changes to the user's installation.
test-qwen38-prepare-live:
	@node tests/live/qwen38_prepare_test.mjs "$(QWEN38_AGENT_TREE)" "$(QWEN38_MODEL)" $(if $(QWEN38_WEIGHT_RECEIPTS),--weight-receipts "$(QWEN38_WEIGHT_RECEIPTS)")

.PHONY: test-glm53-m2max-patch
test-glm53-m2max-patch:
	@node tests/integration/glm53_m2max_patch_test.mjs

.PHONY: test-main-decode-metrics
test-main-decode-metrics:
	@node tests/unit/main_decode_metrics_test.mjs
	@node tests/unit/ds41_benchmark_test.mjs

.PHONY: test-main-qwen-download
test-main-qwen-download:
	@node tests/integration/main_qwen_download_test.mjs "$(QWEN38_AGENT_TREE)"

.PHONY: test-server-metrics-patch test-native-patch-roundtrip
test-server-metrics-patch:
	@node tests/integration/server_metrics_patch_test.mjs "$(or $(METRICS_MAIN_DIR),ds4)" "$(or $(LAGUNA_DIR),ds4-laguna-s21)"

test-native-patch-roundtrip:
	@node tests/integration/native_patch_roundtrip_test.mjs "$(or $(NATIVE_PATCH_DIR),ds4)"

.PHONY: test-v41-vision-pairing test-v41-vision-pairing-live
test-v41-vision-pairing:
	@node tests/integration/v41_vision_pairing_patch_test.mjs

# Real ds4 --inspect on published V4.1 headers in sparse files: network for the
# headers (a few MB, cached), no weights downloaded or read. macOS only.
test-v41-vision-pairing-live:
	@node tests/live/v41_vision_pairing_live_test.mjs

# Laguna prefill batch patch: lifecycle on copies of the bundled Laguna engine,
# composition after the runtime stack, a CPU compile of ds4-server/ds4 and the
# engine resolver from a DS4_TEST_HOOKS object. No model, no GPU work.
.PHONY: test-laguna-prefill-chunk-patch test-laguna-prefill-chunk-upgrade test-laguna-prefill-chunk-live
test-laguna-prefill-chunk-patch:
	@node tests/integration/laguna_prefill_chunk_patch_test.mjs
check-fast: test-laguna-prefill-chunk-patch

# The Chat launch step (setup_ensure_server_metrics_runtime) on a copy of the
# bundled Laguna engine whose ds4-server predates the batch patch: the patch is
# applied and the server rebuilt (a real `make ds4-server`), a ready server is
# kept, and a pre-patch server newer than its sources is still rebuilt. No
# model, no GPU work. Build logs: tests/.artifacts/laguna-chat-upgrade/run-*.
$(TEST_BUILD)/laguna_chat_upgrade: tests/integration/laguna_chat_upgrade.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/integration/laguna_chat_upgrade.c -o $@

test-laguna-prefill-chunk-upgrade: $(TEST_BUILD)/laguna_chat_upgrade
	@mkdir -p tests/.artifacts/laguna-chat-upgrade
	@$(TEST_BUILD)/laguna_chat_upgrade "$$(mktemp -d "$$PWD/tests/.artifacts/laguna-chat-upgrade/run-XXXXXX")"

# Real Laguna Q4_K_M weights on Metal, one engine at a time: batch 16384 versus
# the patched default on a ~12k-token prompt (logits and greedy tokens), then a
# ~40k-token prompt with the default. Refuses beside another engine.
test-laguna-prefill-chunk-live:
	@node tests/live/laguna_prefill_chunk_equivalence.mjs $(if $(LAGUNA_MODEL),--model "$(LAGUNA_MODEL)") $(if $(LONG_TOKENS),--long-tokens $(LONG_TOKENS)) $(if $(LONG_CTX),--long-ctx $(LONG_CTX))

.PHONY: test-search-evidence
test-search-evidence:
	@node tests/unit/search_evidence_test.mjs
	@node tests/unit/research_evidence_windows_test.mjs
	@node tests/unit/research_budget_test.mjs
	@node tests/unit/research_answer_selection_test.mjs
	@node tests/unit/research_answer_review_test.mjs
	@node tests/unit/research_synthesis_runtime_test.mjs
	@node tests/unit/research_entrypoints_test.mjs
	@node tests/unit/research_reply_delivery_test.mjs
	@node tests/unit/research_http_cancel_test.mjs
	@node tests/unit/search_quality_grader_test.mjs

.PHONY: test-ui-research-progress
test-ui-research-progress:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_research_progress_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_research_progress_playwright_test.mjs

check-fast: test-ui-research-progress

# Real test host serving the page, real page reads of loopback pages and a
# network path that fails beyond loopback; simulated model and launcher.
.PHONY: test-web-research-host
test-web-research-host: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/integration/web_research_host_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=webkit node tests/integration/web_research_host_test.mjs $(TEST_SERVER)

check-fast: test-web-research-host

.PHONY: test-search-publication test-remote-agent-workspace
test-search-publication:
	@node tests/unit/search_publication_test.mjs
	@node tests/unit/research_pipeline_publication_test.mjs
	@python3 tests/unit/search_chart_test.py
	@python3 tests/unit/research_pipeline_chart_test.py
	@python3 tests/unit/research_answer_review_chart_test.py

.PHONY: test-product-comparison-publication
test-product-comparison-publication:
	@node tests/unit/product_design_grader_test.mjs
	@node tests/browser/product_radio_layout_test.mjs
	@node tests/browser/product_design_regenerated_test.mjs
	@node tests/unit/product_artifact_server_test.mjs
	@node tests/unit/product_publication_test.mjs
	@python3 tests/unit/product_chart_test.py

test-remote-agent-workspace: $(TEST_SERVER)
	@$(TEST_SERVER) --build-jsonl $(DS4_DIR)
	@node tests/integration/remote_agent_workspace_test.mjs $(DS4_DIR)/ds4-agent-jsonl

$(TEST_BUILD)/web_visual_patch_unit: tests/unit/web_visual_patch_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/web_visual_patch_unit.c -o $@

.PHONY: test-web-visual-unit test-web-visual-browser
test-web-visual-unit: $(TEST_BUILD)/web_visual_patch_unit
	@$(TEST_BUILD)/web_visual_patch_unit

# Real isolated Chrome + compiled browser helper; does not load weights.
test-web-visual-browser: $(TEST_BUILD)/web_visual_patch_unit
	@node tests/integration/web_visual_browser_test.mjs $(TEST_BUILD)/web_visual_patch_unit

check-fast: test-search-evidence
check-fast: test-web-visual-unit

check-fast: test-main-decode-metrics

check-fast: test-glm53-m2max-patch

.PHONY: test-agent-pld test-pld test-pld-build
test-pld: test-agent-pld test-pld-build
test-pld-build: $(TEST_SERVER)
	@node tests/integration/server_pld_build_test.mjs $(TEST_SERVER)
	@node tests/unit/pld_benchmark_test.mjs

.PHONY: test-pld-real
test-pld-real:
	RUN_HEAVY=1 node extension/prompt-lookup/bench/run-real.mjs
test-agent-pld:
	@mkdir -p $(TEST_BUILD)
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -pthread -Itests/fixtures/pld tests/unit/agent_pld_test.c -o $(TEST_BUILD)/agent_pld_test
	@$(TEST_BUILD)/agent_pld_test

check-fast: test-pld

$(TEST_TASK_GRAPH): tests/unit/task_graph_unit.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/task_graph_unit.c -o $@

test-task-graph-unit: $(TEST_TASK_GRAPH)
	@$(TEST_TASK_GRAPH)

test-task-graph-http: $(TEST_SERVER)
	@bash tests/integration/task_graph_http_test.sh $(TEST_SERVER)

# REAL local image model (Ideogram 4 under ~/.dstudio/ideogram4): one image
# through the host's /api/image/generate, decoded and drawn by a browser.
.PHONY: test-media-image-live
test-media-image-live: $(TEST_SERVER)
	@node tests/live/media_image_live.mjs $(TEST_SERVER)

# REAL weights: one Agent turn routed by the production automatic Task Graph;
# the graph must succeed and the written file hold the independently computed
# total. DSTUDIO_GRAPH_MODEL selects the model (default Qwen3.6 UD-Q6_K_XL).
.PHONY: test-task-graph-real-turn-live
test-task-graph-real-turn-live: $(TEST_SERVER)
	@node tests/live/task_graph_real_turn_live.mjs $(TEST_SERVER)

test-task-graph-bench-validate:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Task Graph benchmark validation requires node" && exit 1)
	@node extension/task-graph/bench/validate.mjs

# The twenty held-out and twelve long/recovery cases of the six-agent lane
# (PLAN.MD P9) graded without any agent or model: each oracle accepts its
# reference result and rejects the untouched workspace and every listed wrong
# result; default selections stay the fifty; the frozen case digests (fifty
# included) still match. Needs node, python3 and git.
.PHONY: test-agent-lane-cases
test-agent-lane-cases:
	@node tests/unit/agent_lane_cases_test.mjs

check-fast: test-agent-lane-cases

# The six-agent lane runner without a model. test-agent-lane-plan executes
# `run-agent-lane.mjs --plan` on a stated machine (stand-in engine files and
# pi/OpenCode/Codex shims that only record their calls): the printed and
# written attempt list, availability and BLOCKED reasons, and that nothing ran.
# test-agent-lane-publication publishes and plots (Matplotlib) the six agents
# and both lanes from SYNTHETIC receipts written by the test; its figures stay
# in tests/.artifacts. Need node, python3 and git; the second also Matplotlib.
.PHONY: test-agent-lane-plan test-agent-lane-publication test-agent-lane-mechanics
test-agent-lane-plan:
	@node tests/unit/agent_lane_plan_test.mjs
test-agent-lane-publication:
	@python3 -c 'import matplotlib, numpy' 2>/dev/null || (echo "matplotlib missing: NOT RUN agent lane publication test (python3 with matplotlib and numpy)" && exit 1)
	@node tests/unit/agent_lane_publication_test.mjs

check-fast: test-agent-lane-plan test-agent-lane-publication

# The installed pi, OpenCode and Codex CLIs through the six-agent lane runner
# (plan rows, fresh workspaces, isolated configuration and preflight, the
# one-prompt, two-sessions and Codex Stop/resume drivers, the cases' own
# oracles, result rows) against scripted model servers behind the lane's pin
# proxy. No model and nothing outside 127.0.0.1. A CLI that is not installed
# is BLOCKED and the test fails. Explicit, like test-codex-protocol: the broad
# gate does not depend on third-party CLIs that update on their own.
test-agent-lane-mechanics:
	@command -v node >/dev/null 2>&1 || (echo "node missing: NOT RUN agent lane mechanics test" && exit 1)
	@node tests/integration/agent_lane_mechanics_test.mjs

# REAL six-agent lane (real model, many hours, sequential): the runner's
# options in AGENT_LANE_ARGS, for example
#   make test-agent-lane-real AGENT_LANE_ARGS='--lane equivalent --set all'
# Build the clean upstream agent first (node extension/task-graph/bench/build-upstream-agent.mjs);
# without it, and for any CLI not installed, the rows stay BLOCKED. Check the
# attempt list with `node extension/task-graph/bench/run-agent-lane.mjs --plan ...`.
.PHONY: test-agent-lane-real
test-agent-lane-real: $(TEST_SERVER)
	@RUN_HEAVY=1 node extension/task-graph/bench/run-agent-lane.mjs $(AGENT_LANE_ARGS) $(TEST_SERVER)

test-task-graph-real: $(TEST_SERVER)
	@RUN_HEAVY=1 node extension/task-graph/bench/run-heavy.mjs $(TEST_SERVER)

test-task-graph-reliability-real: $(TEST_SERVER) $(TEST_TASK_GRAPH)
	@RUN_HEAVY=1 node extension/task-graph/bench/run-reliability.mjs $(TEST_SERVER)

test-task-graph-cli-competitors-real: $(TEST_SERVER)
	@command -v pi >/dev/null 2>&1 || (echo "pi missing: install @earendil-works/pi-coding-agent" && exit 1)
	@command -v opencode >/dev/null 2>&1 || (echo "opencode missing" && exit 1)
	@command -v codex >/dev/null 2>&1 || (echo "codex missing: install the Codex CLI (@openai/codex)" && exit 1)
	@RUN_HEAVY=1 node extension/task-graph/bench/run-cli-competitors.mjs $(TEST_SERVER)

# The installed Codex CLI against a scripted Responses server, through the
# competitor benchmark's own proxy, configuration, command line and parser.
# No model and nothing outside 127.0.0.1. NOT RUN, and failing, without the CLI.
# Explicit, like the pi and OpenCode runs: the broad gate does not depend on a
# third-party CLI that updates on its own.
.PHONY: test-codex-protocol
test-codex-protocol:
	@command -v node >/dev/null 2>&1 || (echo "node missing: NOT RUN Codex Responses protocol test" && exit 1)
	@command -v codex >/dev/null 2>&1 || (echo "codex missing: NOT RUN Codex Responses protocol test (install the Codex CLI, @openai/codex)" && exit 1)
	@node tests/integration/codex_responses_protocol_test.mjs

$(TEST_REMOTE_UTF8): tests/unit/remote_utf8_unit.c extension/remote/dstudio_remote_llm.c extension/remote/dstudio_remote_llm.h extension/remote/dstudio_wire_string.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/unit/remote_utf8_unit.c extension/remote/dstudio_remote_llm.c -o $@

test-remote-utf8: $(TEST_REMOTE_UTF8)
	@$(TEST_REMOTE_UTF8)

.PHONY: test-model-rpc-stream test-model-rpc-interrupt test-model-rpc-lifecycle
$(TEST_BUILD)/model-rpc-stream-probe: tests/support/model_rpc_stream_probe.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN) extension/remote/dstudio_remote_llm.c extension/remote/dstudio_remote_llm.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/support/model_rpc_stream_probe.c extension/remote/dstudio_remote_llm.c -o $@

test-model-rpc-stream: $(TEST_BUILD)/model-rpc-stream-probe
	@node tests/integration/model_rpc_stream_test.mjs $(TEST_BUILD)/model-rpc-stream-probe
	@node tests/integration/model_rpc_stream_test.mjs $(TEST_BUILD)/model-rpc-stream-probe --owner-relay
	@node tests/integration/model_rpc_stream_test.mjs $(TEST_BUILD)/model-rpc-stream-probe --owner-relay --https

$(TEST_BUILD)/model-rpc-interrupt-test: tests/integration/model_rpc_interrupt_test.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN) extension/remote/dstudio_remote_llm.c extension/remote/dstudio_remote_llm.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/integration/model_rpc_interrupt_test.c extension/remote/dstudio_remote_llm.c -o $@

test-model-rpc-interrupt: $(TEST_BUILD)/model-rpc-interrupt-test
	@$(TEST_BUILD)/model-rpc-interrupt-test

$(TEST_BUILD)/model-rpc-lifecycle-test: tests/integration/model_rpc_lifecycle_test.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

test-model-rpc-lifecycle: $(TEST_BUILD)/model-rpc-lifecycle-test
	@node tests/integration/model_rpc_lifecycle_test.mjs $(TEST_BUILD)/model-rpc-lifecycle-test

check-fast: test-model-rpc-stream test-model-rpc-interrupt test-model-rpc-lifecycle

# Live preview of structured tool calls (llama.cpp/MLX/pi/OpenCode): the
# transport's argument scanner on every split (check-fast), and the actual
# native Agent/Cowork runtimes with simulated model frames (needs built
# runtimes, like test-remote-structured-tools).
.PHONY: test-remote-tool-preview-unit test-remote-tool-preview
$(TEST_BUILD)/remote-tool-preview-unit: tests/unit/remote_tool_preview_unit.c extension/remote/dstudio_remote_llm.c extension/remote/dstudio_remote_llm.h extension/remote/dstudio_wire_string.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) -Iextension/remote tests/unit/remote_tool_preview_unit.c -o $@
test-remote-tool-preview-unit: $(TEST_BUILD)/remote-tool-preview-unit
	@$<
test-remote-tool-preview:
	@test -n "$(REMOTE_TOOL_AGENT)" || (echo 'Set REMOTE_TOOL_AGENT to one or more built native Agent binaries' && exit 1)
	@node tests/integration/remote_tool_preview_runtime_test.mjs $(REMOTE_TOOL_AGENT)

# Every write_document argument reaches the Office helper through the real
# Cowork runtime, with structured and DSML tool calls (simulated model frames).
COWORK_BINARY ?= ds4/ds4-cowork
.PHONY: test-cowork-runtime-args
test-cowork-runtime-args:
	@node tests/integration/cowork_write_document_args_test.mjs $(COWORK_BINARY)

# The tools each runtime declares: Cowork lists no shell tool it would refuse,
# Agent keeps them. The filter alone (check-fast), then the actual Cowork and
# Agent runtimes with simulated model frames (needs built runtimes).
AGENT_BINARY ?= ds4/ds4-agent-jsonl
.PHONY: test-cowork-tools-unit test-cowork-tool-prompt
$(TEST_BUILD)/cowork-tools-unit: tests/unit/cowork_tools_unit.c patch/ds4-agent-jsonl/cowork-tools.cfrag
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) -Ipatch/ds4-agent-jsonl tests/unit/cowork_tools_unit.c -o $@
test-cowork-tools-unit: $(TEST_BUILD)/cowork-tools-unit
	@$<
test-cowork-tool-prompt:
	@node tests/integration/cowork_tool_prompt_test.mjs $(COWORK_BINARY) $(AGENT_BINARY)
check-fast: test-cowork-tools-unit

# Saved remote-model sessions across a runtime restart (simulated model frames):
# Agent and Cowork (REMOTE_TOOL_AGENT), then Design (DESIGN_BINARY).
DESIGN_BINARY ?= ds4/ds4-design
.PHONY: test-remote-session
test-remote-session:
	@test -n "$(REMOTE_TOOL_AGENT)" || (echo 'Set REMOTE_TOOL_AGENT to one or more built native Agent binaries' && exit 1)
	@node tests/integration/remote_session_restore_test.mjs $(REMOTE_TOOL_AGENT)
	@node tests/integration/design_remote_session_test.mjs $(DESIGN_BINARY)

check-fast: test-remote-tool-preview-unit

# REAL weights: does output stream into the transcript the UI reads? Prose and
# a file write through Agent, pi, OpenCode, Cowork and Design (explicit, heavy).
#   DSTUDIO_STREAM_MODEL=qwen36|qwen27|qwen36mlx|deepseek  DSTUDIO_STREAM_SCENARIO=prose|write
.PHONY: test-streaming-live
test-streaming-live: $(TEST_SERVER)
	@node tests/live/streaming_live_test.mjs

.PHONY: test-model-rpc-input
.PHONY: test-slow-runtime
$(TEST_BUILD)/slow-runtime-unit: tests/unit/slow_runtime_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

test-slow-runtime: $(TEST_BUILD)/slow-runtime-unit
	@$(TEST_BUILD)/slow-runtime-unit
	@node tests/unit/pdf_planning_runtime_test.mjs

check-fast: test-slow-runtime

$(TEST_BUILD)/model-rpc-input-test: tests/integration/model_rpc_input_test.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN) extension/remote/dstudio_remote_llm.c extension/remote/dstudio_remote_llm.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< extension/remote/dstudio_remote_llm.c -o $@

test-model-rpc-input: $(TEST_BUILD)/model-rpc-input-test
	@node tests/integration/model_rpc_input_test.mjs $(TEST_BUILD)/model-rpc-input-test

check-fast: test-model-rpc-input

$(TEST_COWORK_BRIDGE): tests/integration/ds4_cowork_bridge_test.c src/harness/cowork/ds4_cowork.c src/harness/cowork/ds4_cowork.h
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) -Isrc/harness/cowork tests/integration/ds4_cowork_bridge_test.c src/harness/cowork/ds4_cowork.c -o $@

test-cowork-unit: $(TEST_COWORK_BRIDGE)
	@command -v python3 >/dev/null 2>&1 || (echo "python3 missing: Cowork Office runtime requires Python 3" && exit 1)
	@python3 -m unittest -v tests/unit/ds4_cowork_office_test.py
	@python3 -m unittest -v tests/unit/document_table_test.py
	@node tests/unit/cowork_spreadsheet_oracle_test.mjs
	@$(TEST_COWORK_BRIDGE) "$$(pwd)/src/harness/cowork/office_tool.py"

test-cowork-browser:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Cowork browser test requires node" && exit 1)
	@node tests/browser/document_table_ui_test.mjs

test-cowork-http: $(TEST_SERVER)
	@bash tests/integration/ds4_cowork_http_test.sh $(TEST_SERVER)

test-cowork: test-cowork-unit test-cowork-browser test-cowork-http test-document-table-scale

# Generated DOCX/PPTX/XLSX/PDF opened by readers that share no code with the
# helper: Quick Look, textutil, poppler and a strict OOXML package check.
# Word, Excel and PowerPoint are GUI-only here and NOT RUN. macOS; no model.
.PHONY: test-cowork-office-open
test-cowork-office-open:
	@python3 tests/integration/cowork_office_files_open_test.py

check-fast: test-cowork-office-open

# A table at its bounds (100,000 cells, 512 sources) through the real helper;
# synthetic data, no model. Records timings in tests/.artifacts.
test-document-table-scale:
	@python3 tests/integration/document_table_scale_test.py

test-cowork-bench-validate:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Cowork benchmark validation requires node" && exit 1)
	@node src/harness/cowork/bench/validate.mjs

test-design-build-freshness: $(TEST_BUILD)/agent-build-probe
	@node tests/integration/design_build_test.mjs $(TEST_BUILD)/agent-build-probe

.PHONY: test-design-archive-build test-design-tool-recovery test-design-comparison-report
test-design-comparison-report:
	node tests/unit/design_comparison_report_test.mjs

test-design-archive-build: $(TEST_SERVER)
	@DSTUDIO_BUILD_HOST="$(abspath $(TEST_SERVER))" bash tests/integration/design_archive_build_test.sh

test-design-tool-recovery: test-design-self
	@node tests/integration/design_tool_recovery_test.mjs

# question(), propose() and the artifact layout gate in the real runtime
# (remote mode, simulated model frames; the installed Chrome renders the page).
.PHONY: test-design-turn-gates
test-design-turn-gates: test-design-self
	@node tests/integration/design_turn_gates_test.mjs
test-design-runtime: test-design-turn-gates

# Live tool-stanza events (Open IDE preview): real runtime, simulated model.
.PHONY: test-design-tool-stream
test-design-tool-stream: test-design-self
	@node tests/integration/design_tool_stream_test.mjs
test-design-runtime: test-design-tool-stream

test-design-self: test-design-build-freshness $(TEST_SERVER)
	@DSTUDIO_BUILD_HOST="$(abspath $(TEST_SERVER))" src/harness/design/build-design.sh build
	@./ds4/ds4-design --self-test

test-design-controls:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Design control probe requires node" && exit 1)
	@node tests/unit/design_control_probe_test.mjs

# The graders used by tests/live/real_design_quality_test.mjs, on authored
# positive/negative pages: creativity analysis, and font diversity measured in
# a real headless Chrome (NOT RUN, and failing, when Chrome is missing).
.PHONY: test-design-quality-gates
test-design-quality-gates:
	@node tests/unit/design_creativity_gate_test.mjs
	@node tests/unit/design_font_diversity_gate_test.mjs

test-design-runtime: test-design-quality-gates

.PHONY: test-design-originals
test-design-originals: $(TEST_SERVER)
	@node tests/browser/design_originals_test.mjs $(TEST_SERVER)

.PHONY: test-design-project-cases test-design-project-auditor test-design-generation-process test-design-project-resources
test-design-project-cases:
	@node tests/unit/design_project_cases_test.mjs
	@node tests/integration/design_project_audit_admission_test.mjs

test-design-runtime: test-design-project-cases

test-design-project-auditor:
	@node tests/browser/design_project_audit_test.mjs

test-design-runtime: test-design-project-auditor

test-design-project-resources:
	@node tests/browser/design_project_resource_test.mjs

test-design-runtime: test-design-project-resources

test-design-generation-process:
	@node tests/integration/design_generation_process_test.mjs

test-design-runtime: test-design-generation-process


test-design-disclosure:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Lumen disclosure contract test requires node" && exit 1)
	@node tests/unit/lumen_disclosure_contract_test.mjs

test-design-interrupt: test-design-self
	@command -v node >/dev/null 2>&1 || (echo "node missing: Design interrupt test requires node" && exit 1)
	@node tests/integration/design_interrupt_test.mjs
	@node tests/integration/design_chrome_termination_test.mjs
	@node tests/integration/design_image_interrupt_test.mjs
	@node tests/integration/design_video_interrupt_test.mjs

test-design-resume:
	@node tests/unit/design_resume_checkpoint_test.mjs

test-design-runtime: test-design-self test-design-tool-recovery test-design-comparison-report test-design-originals test-design-controls test-design-disclosure test-design-interrupt test-design-resume
	@command -v node >/dev/null 2>&1 || (echo "node missing: Design runtime test requires node" && exit 1)

test-design-bench-validate:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Design benchmark validation requires node" && exit 1)
	@node src/harness/design/bench/validate.mjs

test-design-release:
	@command -v node >/dev/null 2>&1 || (echo "node missing: Design release gate requires node" && exit 1)
	@node tests/unit/design_pages_release_gate_test.mjs

test-image-pipeline:
	@python3 tests/integration/image_pipeline_interrupt_test.py
	@python3 tests/integration/image_presets_pipeline_test.py

.PHONY: test-image-preset-publication
test-image-preset-publication:
	@python3 tests/unit/image_preset_publication_test.py

test-image-runtime:
	@if [ -x "$(HOME)/.dstudio/ideogram4/venv/bin/python" ] && \
	    [ -f "$(HOME)/.dstudio/hunyuan-image/models/HunyuanImage-3-Instruct-NF4-v2/config.json" ]; then \
	  "$(HOME)/.dstudio/ideogram4/venv/bin/python" tests/integration/image_runtime_behavior_test.py && \
	  "$(HOME)/.dstudio/hunyuan-image/venv/bin/python" tests/integration/hunyuan_patch_reproducibility_test.py; \
	else \
	  echo "local Ideogram/Hunyuan runtimes missing: image runtime tests NOT RUN"; exit 1; \
	fi

test-ideogram-vae-mps:
	@if [ -x "$(HOME)/.dstudio/ideogram4/venv/bin/python" ]; then \
	  "$(HOME)/.dstudio/ideogram4/venv/bin/python" tests/live/ideogram_vae_mps_probe.py; \
	else \
	  echo "local Ideogram runtime missing: cannot run the real MPS VAE probe"; exit 1; \
	fi

test-hunyuan-sdpa-mps:
	@if [ -x "$(HOME)/.dstudio/hunyuan-image/venv/bin/python" ]; then \
	  "$(HOME)/.dstudio/hunyuan-image/venv/bin/python" tests/live/hunyuan_sdpa_mps_probe.py; \
	else \
	  echo "local Hunyuan runtime missing: cannot run the real MPS SDPA probe"; exit 1; \
	fi

.PHONY: test-chat-lifecycle test-follow-scroll test-ui-qwen-learn test-qwen27-model-ui
test-qwen27-model-ui:
	@node tests/unit/qwen27_model_test.mjs

.PHONY: test-ds41-1017-download
test-ds41-1017-download:
	@node tests/integration/ds41_1017_download_test.mjs

check-fast: test-ds41-1017-download

.PHONY: test-ds41-model-ui
test-ds41-model-ui:
	@node tests/unit/ds41_model_test.mjs

test-chat-lifecycle:
	@node tests/unit/chat_model_readiness_test.mjs
	@node tests/unit/chat_request_binding_test.mjs
	@node tests/unit/chat_checkout_readiness_test.mjs

test-follow-scroll:
	@node tests/unit/follow_scroll_test.mjs

test-frontend-unit: test-chat-lifecycle test-follow-scroll test-ds41-model-ui test-blueprint-core
	@node tests/unit/frontend_behavior_test.mjs

# Blueprint core (parse, validate, layout, verify) executed from web/index.html.
.PHONY: test-blueprint-core
test-blueprint-core:
	@node tests/unit/blueprint_core_test.mjs

# Production Learn/Tutor browser interactions; engine responses are simulated.
# Repeat with DSTUDIO_TEST_BROWSER=webkit for the macOS webview engine family.
test-ui-qwen-learn:
	@DSTUDIO_TEST_MODEL=qwen38 DSTUDIO_TEST_STALE_CHECKOUT=1 node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_MODEL=qwen35 DSTUDIO_TEST_STALE_CHECKOUT=1 node tests/browser/ui_roadmap_playwright_test.mjs
	@DSTUDIO_TEST_MODEL=qwen27 DSTUDIO_TEST_STALE_CHECKOUT=1 node tests/browser/ui_roadmap_playwright_test.mjs

# Explicit live gates. Setup really copies/builds bundled sources in an empty directory;
# inference really loads installed weights, one model at a time.
.PHONY: test-setup-live test-inference-live test-engine-acceptance test-qwen-chat-live benchmark-qwen-decode
test-setup-live: $(TEST_SERVER)
	@node tests/live/engine_acceptance.mjs --setup

.PHONY: test-first-launch-e2e
test-first-launch-e2e: app
	@node tests/live/first_launch_e2e.mjs

test-inference-live: $(TEST_SERVER)
	@node tests/live/engine_acceptance.mjs --infer --engines "$(or $(ENGINES),main,laguna)"

test-engine-acceptance: $(TEST_SERVER)
	@node tests/live/engine_acceptance.mjs --setup --infer --engines "$(or $(ENGINES),main,laguna)"

test-qwen-chat-live: $(TEST_SERVER)
	@node tests/live/engine_acceptance.mjs --infer --engines qwen --via-app

benchmark-qwen-decode:
	@node tests/live/qwen_decode_benchmark.mjs

# Explicit Metal regression: existing vision encoder only, no LLM/server launch.
VISION_DS4_DIR ?= ds4
.PHONY: test-vision-streaming-live
test-vision-streaming-live:
	@node tests/live/vision_stream_mapping_test.mjs "$(VISION_DS4_DIR)" $(if $(VISION_ENCODER),"$(VISION_ENCODER)")

# Explicit, sequential real-GPU regression; one transformer layer, not full LLM.
SSD_TEST_DS4_DIR ?= ds4
.PHONY: test-ssd-prefill-batch-live
test-ssd-prefill-batch-live:
	@node tests/live/ssd_prefill_batch_test.mjs "$(SSD_TEST_DS4_DIR)"

# Real PDF extraction/rendering and browser checks; no model or embeddings.
.PHONY: test-pdf-evidence
test-pdf-evidence: $(TEST_SERVER) $(OCR_HELPER)
	@node tests/integration/pdf_evidence_test.mjs $(TEST_SERVER)

.PHONY: test-pdf-complete
test-pdf-complete: $(TEST_SERVER) test-pdf-ocr
	@node tests/integration/pdf_complete_read_test.mjs $(TEST_SERVER)

# Real reader and Poppler on run-time generated password-protected and
# 2,500-page PDFs, then the page's attach flow; simulated model replies.
.PHONY: test-pdf-limits
test-pdf-limits: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=webkit node tests/integration/pdf_limits_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/integration/pdf_limits_test.mjs $(TEST_SERVER)

check-fast: test-pdf-limits

# PDF library benchmark tooling: the benchmark HTTP client, the report builder
# and the published Matplotlib charts, on controlled inputs. No model or network.
.PHONY: test-pdf-benchmark-tools
test-pdf-benchmark-tools:
	@node tests/unit/pdf_benchmark_http_test.mjs
	@python3 tests/unit/pdf_library_report_test.py
	@python3 tests/unit/published_benchmark_charts_test.py

check-fast: test-pdf-benchmark-tools

# Frozen public vision corpus (PLAN.MD P4 item 3): recorded bytes, page counts
# and the proof that pixel-only facts are absent from the text the PDF reader
# extracts (model-free host, OCR disabled, plus Poppler directly), then the
# grader of its expected-answer types on authored answers and on the whole
# manifest. Needs Poppler, like the reader. No model, browser or network; it
# qualifies no model.
.PHONY: test-vision-corpus
test-vision-corpus: $(TEST_SERVER)
	@node tests/integration/vision_corpus_test.mjs $(TEST_SERVER)
	@node tests/unit/vision_corpus_grader_test.mjs

check-fast: test-vision-corpus

# SIMULATED: the corpus run loop against the real test host and its page in
# headless Chromium with a scripted engine (OCR, page not sent, hallucination,
# engine error, Stop, text-only isolation), and a dry run of the real-model
# runner in which the host launches a fixture engine (launch, identities,
# vision -> text -> vision, resume, retention). Chat only; not in a broad gate.
# The OCR scenario needs the macOS OCR helper and fails as NOT RUN without it.
.PHONY: test-vision-corpus-runner
test-vision-corpus-runner: $(TEST_SERVER) $(OCR_HELPER)
	@node tests/integration/vision_corpus_runner_test.mjs $(TEST_SERVER) $(OCR_HELPER)

# REAL inference: the frozen vision corpus on one model through the production
# host and page (tests/live/vision_corpus_live.mjs; options in
# VISION_CORPUS_ARGS, e.g. "--ocr off --only p20,i21", "--expect text-only",
# "--switch-sequence", "--resume RUN_DIR"). Loads real weights, refuses beside
# another engine, no wall-clock cutoff; not in check-fast or check-real.
.PHONY: test-vision-corpus-live
test-vision-corpus-live: $(TEST_SERVER) $(OCR_HELPER)
	@node tests/live/vision_corpus_live.mjs --binary $(TEST_SERVER) $(VISION_CORPUS_ARGS)

# Real helper and Vision OCR on generated scans; no model. macOS only.
test-pdf-ocr: $(TEST_SERVER) $(OCR_HELPER)
	@node tests/integration/pdf_ocr_test.mjs $(TEST_SERVER) $(OCR_HELPER)

.PHONY: test-ui-loading
test-ui-loading:
	@node tests/unit/loading_launch_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_loading_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_loading_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_loading_startup_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_loading_startup_playwright_test.mjs

# The suites the test guides describe in both browsers also run in WebKit, the
# engine of the macOS app, in this target and in test-ui-plan/-gsa/-rsa. The
# other suites of this recipe run in WebKit through test-ui-simulated or with
# DSTUDIO_TEST_BROWSER=webkit.
test-ui-browser: test-ui-loading
	@if command -v node >/dev/null 2>&1; then node tests/browser/ui_model_picker_playwright_test.mjs && node tests/browser/ui_agent_design_playwright_test.mjs && node tests/browser/ui_gear_popover_test.mjs && node tests/browser/ui_think_max_context_test.mjs && node tests/browser/ui_attachment_preview_playwright_test.mjs && node tests/browser/ui_roadmap_playwright_test.mjs && node tests/browser/ui_settings_redesign_playwright_test.mjs && node tests/browser/ui_video_generation_playwright_test.mjs; else echo "node missing: NOT RUN UI browser tests"; exit 1; fi
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_model_picker_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_agent_design_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_think_max_context_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_settings_redesign_playwright_test.mjs

.PHONY: test-ui-sidebar test-macos-window-theme
test-ui-sidebar:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_sidebar_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_sidebar_playwright_test.mjs

test-ui-browser: test-ui-sidebar

# The saved theme must be on the static shell before the app has loaded its
# history: the asynchronous history load is held by a deterministic barrier.
.PHONY: test-ui-theme-first-paint
test-ui-theme-first-paint:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_theme_first_paint_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_theme_first_paint_playwright_test.mjs

test-ui-browser: test-ui-theme-first-paint

# The UI opened from another LAN device: plain http on a non-loopback name, an
# insecure context without crypto.randomUUID or navigator.clipboard. Real
# browsers through a proxy to the simulated host; generation is SIMULATED.
.PHONY: test-ui-insecure-origin
test-ui-insecure-origin:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_insecure_origin_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_insecure_origin_playwright_test.mjs

test-ui-browser: test-ui-insecure-origin

# All runtime/generation/download responses are fixtures; no engine is started.
.PHONY: test-ui-simulated test-ui-chat-images test-ui-chat-controls test-ui-selection test-ui-stability test-ui-stream-interaction test-ui-roadmap-hover test-ui-document-policy
test-ui-document-policy: $(TEST_SERVER)
	@node tests/integration/ui_document_policy_test.mjs $<
test-ui-browser: test-ui-document-policy
test-ui-simulated:
	@node tests/support/run_simulated_ui.mjs
test-ui-chat-images:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_chat_images_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_chat_images_playwright_test.mjs
test-ui-chat-controls:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_chat_controls_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_chat_controls_playwright_test.mjs
test-ui-selection:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_stream_selection_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_stream_selection_playwright_test.mjs
test-ui-stability:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_selection_stability_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_selection_stability_playwright_test.mjs
# Open IDE (Agent and Design): real browser + real host file handlers; simulated streams.
.PHONY: test-ui-agent-ide
$(TEST_BUILD)/agent_workspace_host: tests/support/agent_workspace_host.c $(SRC) $(SUBSRC) $(EXT_SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) tests/support/agent_workspace_host.c -o $@
test-ui-agent-ide: $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_agent_ide_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_agent_ide_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_design_ide_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_design_ide_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
test-ui-browser: test-ui-agent-ide
# Live Task Graph dialog and the Skills editor: real browser + real host
# (Task Graph scheduler/journal with its synthetic executor; skill files);
# the Agent session around them is simulated. No model.
.PHONY: test-ui-task-graph test-ui-skills-editor
test-ui-task-graph: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_task_graph_playwright_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_task_graph_playwright_test.mjs $(TEST_SERVER)
test-ui-skills-editor: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_skills_editor_playwright_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_skills_editor_playwright_test.mjs $(TEST_SERVER)
test-ui-browser: test-ui-task-graph test-ui-skills-editor
# Full-window screens under the native macOS title-bar strip (simulated inset).
.PHONY: test-ui-native-titlebar
test-ui-native-titlebar:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_native_titlebar_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_native_titlebar_playwright_test.mjs
test-ui-browser: test-ui-native-titlebar
# Blueprint (Agent): real browser + real host workspace handlers; simulated Agent stream.
.PHONY: test-ui-blueprint
test-ui-blueprint: $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_blueprint_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_blueprint_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
test-ui-browser: test-ui-blueprint
# Design after the brief (questions above the composer, proposals, zip export):
# real browser + real host project handlers; simulated Design stream.
.PHONY: test-ui-design-flow
test-ui-design-flow: $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_design_flow_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_design_flow_playwright_test.mjs $(TEST_BUILD)/agent_workspace_host
test-ui-browser: test-ui-design-flow
# REAL inference (DeepSeek weights, one instance): explicit and sequential.
.PHONY: test-blueprint-live
test-blueprint-live: $(BIN)
	@node tests/live/blueprint_live_test.mjs
test-ui-stream-interaction:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_stream_interaction_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_stream_interaction_playwright_test.mjs
test-ui-roadmap-hover:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_roadmap_hover_controls_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_roadmap_hover_controls_playwright_test.mjs

test-ui-browser: test-ui-chat-images test-ui-chat-controls test-ui-selection test-ui-stability test-ui-stream-interaction test-ui-roadmap-hover
ifeq ($(UNAME),Darwin)
$(TEST_BUILD)/macos-window-theme: tests/unit/macos_window_theme_test.mm $(HDR) | $(TEST_BUILD)
	$(APPCXX) $(APP_CXXFLAGS) $< -framework Cocoa -framework WebKit -o $@
test-macos-window-theme: $(TEST_BUILD)/macos-window-theme
	@$<
check-fast: test-macos-window-theme
else
test-macos-window-theme:
	@echo "macOS Cocoa/WebKit unavailable: NOT RUN"; exit 1
endif

.PHONY: test-ui-reasoning-spacing
test-ui-reasoning-spacing:
	@node tests/browser/ui_reasoning_spacing_test.mjs

check-fast: test-ui-reasoning-spacing

test-ui-live-vision:
	@if command -v node >/dev/null 2>&1; then node tests/live/ui_live_vision_playwright_test.mjs; else echo "node missing: NOT RUN live Vision UI test"; exit 1; fi

test-ui-plan:
	@if command -v node >/dev/null 2>&1; then node tests/browser/ui_plan_mode_playwright_test.mjs && node tests/browser/ui_plan_mode_matrix_test.mjs; else echo "node missing: NOT RUN Plan mode UI tests"; exit 1; fi
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_plan_mode_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_plan_mode_matrix_test.mjs

test-ui-gsa:
	@if command -v node >/dev/null 2>&1; then node tests/browser/ui_gsa_playwright_test.mjs; else echo "node missing: NOT RUN GSA UI tests"; exit 1; fi
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_gsa_playwright_test.mjs

test-ui-rsa:
	@if command -v node >/dev/null 2>&1; then node tests/browser/ui_rsa_playwright_test.mjs; else echo "node missing: NOT RUN RSA UI tests"; exit 1; fi
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_rsa_playwright_test.mjs

# Production workflow UI with simulated native replies; never launches a model.
.PHONY: test-ui-workflow
test-ui-workflow:
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_workflow_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_workflow_playwright_test.mjs
test-ui-subagent:
	@node tests/browser/ui_subagent_delegation_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_subagent_delegation_playwright_test.mjs
test-ui-browser: test-ui-workflow test-ui-subagent

test-orchestrator-host: $(TEST_SERVER)
	@node tests/integration/orchestrator_host_test.mjs $(TEST_SERVER)

# REAL cloud inference, explicit and billed: host orchestrator GSA/RSA/agent.
# Pass ORCHESTRATOR_CLOUD_ARGS, e.g. --workspace DIR --mode all.
.PHONY: test-orchestrator-cloud-live
test-orchestrator-cloud-live:
	@node tests/live/orchestrator_cloud_heavy_test.mjs $(ORCHESTRATOR_CLOUD_ARGS)

test-rsa-collectors:
	@if command -v node >/dev/null 2>&1; then node tests/integration/rsa_collectors_matrix_test.mjs; else echo "node missing: NOT RUN RSA collector tests"; exit 1; fi

test-table-ascii:
	@if command -v python3 >/dev/null 2>&1; then python3 tests/unit/table_ascii_art_test.py; else echo "python3 missing: NOT RUN table ASCII tests"; exit 1; fi

test-markdown-math:
	@if command -v node >/dev/null 2>&1; then node tests/unit/markdown_math_test.mjs; else echo "node missing: NOT RUN Markdown math tests"; exit 1; fi

test-video-checkout:
	@if command -v python3 >/dev/null 2>&1; then python3 tests/integration/h3_checkout_test.py; else echo "python3 missing: NOT RUN H3 checkout regression test"; exit 1; fi

.PHONY: test-video-checkout test-video-open-weight
test-video-open-weight: test-video-checkout
	@tests/live/h3_sdpa_query_chunk_equivalence_test.sh

# LAN_COWORK_ENGINE: a ds4 checkout with a built ds4-cowork (remote-model mode;
# the model is simulated, no weights are loaded).
LAN_COWORK_ENGINE ?= ds4
test-http-lan: $(TEST_SERVER)
	@tests/integration/http_lan_test.sh $(TEST_SERVER)
	@node tests/integration/http_lan_security_test.mjs $(TEST_SERVER)
	@node tests/integration/http_lan_cowork_test.mjs $(TEST_SERVER) $(LAN_COWORK_ENGINE)

# Production page beside a simulated host that runs Agent/Cowork/Design: the
# page's Chat recovery must not stop the session. No model.
.PHONY: test-ui-recovery-session
test-ui-recovery-session:
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_recovery_keeps_session_playwright_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_recovery_keeps_session_playwright_test.mjs
check-fast: test-ui-recovery-session

.PHONY: test-ui-lan-cowork
test-ui-lan-cowork: $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_lan_cowork_playwright_test.mjs $(TEST_SERVER) $(LAN_COWORK_ENGINE)
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_lan_cowork_playwright_test.mjs $(TEST_SERVER) $(LAN_COWORK_ENGINE)

test-gsa-bench-validate:
	@if command -v node >/dev/null 2>&1; then node src/harness/gsa/bench/validate.mjs; else echo "node missing: NOT RUN GSA benchmark validation"; exit 1; fi

# REAL cloud inference, explicit and billed: the complete GSA loop against the
# DeepSeek API through an already running DStudio launcher. Needs
# DEEPSEEK_API_KEY; not part of check-real. Pass options in GSA_CLOUD_ARGS.
.PHONY: test-gsa-cloud-live
test-gsa-cloud-live:
	@node tests/live/gsa_cloud_loop_test.mjs $(GSA_CLOUD_ARGS)

check-fast: $(BIN) test-task-graph-unit test-task-graph-http test-task-graph-bench-validate test-lan-unit test-remote-utf8 test-cowork test-cowork-bench-validate test-design-runtime test-design-bench-validate test-design-release test-image-pipeline test-frontend-unit test-ui-browser test-ui-plan test-ui-gsa test-ui-rsa test-rsa-collectors test-orchestrator-host test-table-ascii test-markdown-math test-video-checkout test-http-lan test-gsa-bench-validate

test-real-search-research: $(TEST_SERVER)
	@command -v node >/dev/null 2>&1 || (echo "node missing: real Search/DeepResearch tests require node" && exit 1)
	@node tests/live/real_search_research_test.mjs $(TEST_SERVER)

test-real-roadmap-quality: $(TEST_SERVER)
	@command -v node >/dev/null 2>&1 || (echo "node missing: real Roadmap quality tests require node" && exit 1)
	@node tests/live/real_roadmap_quality_test.mjs $(TEST_SERVER)

test-real-cowork: $(TEST_SERVER) test-cowork-bench-validate
	@command -v node >/dev/null 2>&1 || (echo "node missing: real Cowork quality tests require node" && exit 1)
	@DSTUDIO_COWORK_PROFILE=standard node tests/live/real_cowork_quality_test.mjs $(TEST_SERVER)

# REAL weights: Stop a turn after a tool returned and resume it; restart the
# runtime, restore the saved session and continue.
test-real-cowork-resume: $(TEST_SERVER) test-cowork-bench-validate
	@DSTUDIO_COWORK_PROFILE=resume node tests/live/real_cowork_quality_test.mjs $(TEST_SERVER)

test-real-cowork-long: $(TEST_SERVER) test-cowork-bench-validate
	@command -v node >/dev/null 2>&1 || (echo "node missing: long Cowork quality tests require node" && exit 1)
	@DSTUDIO_COWORK_PROFILE=long node tests/live/real_cowork_quality_test.mjs $(TEST_SERVER)

test-real-design: $(TEST_SERVER) test-design-runtime test-design-bench-validate
	@command -v node >/dev/null 2>&1 || (echo "node missing: real Design quality tests require node" && exit 1)
	@DSTUDIO_DESIGN_PROFILE=standard node tests/live/real_design_quality_test.mjs $(TEST_SERVER)

test-real-design-long: $(TEST_SERVER) test-design-runtime test-design-bench-validate
	@command -v node >/dev/null 2>&1 || (echo "node missing: long Design quality tests require node" && exit 1)
	@DSTUDIO_DESIGN_PROFILE=long node tests/live/real_design_quality_test.mjs $(TEST_SERVER)

test-real-ascii-diagrams: $(TEST_SERVER)
	@command -v node >/dev/null 2>&1 || (echo "node missing: real ASCII diagram tests require node" && exit 1)
	@node tests/live/real_ascii_diagram_test.mjs $(TEST_SERVER)

test-real-math-explanations: $(TEST_SERVER)
	@command -v node >/dev/null 2>&1 || (echo "node missing: real math explanation tests require node" && exit 1)
	@node tests/live/real_math_explanation_stress_test.mjs $(TEST_SERVER)

test-real-pdf-rag: $(TEST_SERVER)
	@command -v node >/dev/null 2>&1 || (echo "node missing: real PDF RAG tests require node" && exit 1)
	@node tests/live/real_pdf_rag_test.mjs $(TEST_SERVER)

test-real-remote: $(TEST_SERVER)
	@command -v node >/dev/null 2>&1 || (echo "node missing: real remote tests require node" && exit 1)
	@node tests/live/real_remote_test.mjs $(TEST_SERVER)

check-real: $(TEST_SERVER) test-real-ascii-diagrams test-real-search-research test-real-remote

check: check-fast check-real

windows:
	pwsh -NoProfile -ExecutionPolicy Bypass -File scripts/build-windows.ps1

clean:
	rm -f $(BIN) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN) $(LOGO_HDR) $(ICNS) $(DESKTOP) build/dstudio.o build/app.o build/dstudio-ocr
	rm -rf $(TEST_BUILD)
	@rm -rf ds4.iconset .icontmp.icns .icontmp.rsrc

# LAN mirror upload isolation and pre-response recovery. Model replies are
# simulated; native sockets, browser persistence and rendering are exercised.
.PHONY: test-lan-recovery test-lan-recovery-native
$(TEST_BUILD)/lan-mirror-unit: tests/unit/lan_mirror_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(TEST_BUILD)/http-headers-unit: tests/unit/http_headers_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(TEST_BUILD)/lan-mirror-parts-unit: tests/unit/lan_mirror_parts_unit.c $(SRC) $(SUBSRC) $(GEN) $(LOADING_GEN) $(ANNOTATOR_GEN)
	@mkdir -p $(TEST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

test-lan-recovery: $(TEST_SERVER) $(TEST_BUILD)/lan-mirror-unit $(TEST_BUILD)/http-headers-unit $(TEST_BUILD)/lan-mirror-parts-unit $(TEST_BUILD)/model-rpc-stream-probe
	@$(TEST_BUILD)/lan-mirror-unit
	@$(TEST_BUILD)/http-headers-unit
	@$(TEST_BUILD)/lan-mirror-parts-unit
	@node tests/unit/lan_mirror_publisher_test.mjs
	@node tests/integration/lan_mirror_upload_test.mjs $(TEST_SERVER)
	@node tests/integration/remote_lan_recovery_test.mjs $(TEST_BUILD)/model-rpc-stream-probe
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_lan_mirror_recovery_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_lan_mirror_recovery_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_lan_mirror_presentation_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_lan_mirror_presentation_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_lan_host_supervision_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_lan_host_supervision_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_lan_mirror_transport_test.mjs
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_lan_mirror_transport_test.mjs
	@DSTUDIO_TEST_BROWSER=webkit node tests/browser/ui_lan_mirror_parts_native_test.mjs $(TEST_SERVER)
	@DSTUDIO_TEST_BROWSER=chromium node tests/browser/ui_lan_mirror_parts_native_test.mjs $(TEST_SERVER)

# Explicit isolated build directories, never an implicit rebuild/restart of a
# user's engine. See docs/LAN_RECOVERY.md for the source-only native build gate.
test-lan-recovery-native:
	@test -n "$(LAN_RECOVERY_MAIN)" -a -n "$(LAN_RECOVERY_LAGUNA)" || (echo 'Set LAN_RECOVERY_MAIN and LAN_RECOVERY_LAGUNA to isolated native-build directories' && exit 1)
	@node tests/integration/remote_runtime_lan_recovery_test.mjs "$(LAN_RECOVERY_MAIN)" "$(LAN_RECOVERY_LAGUNA)"

check-fast: test-lan-recovery

.PHONY: test-default-app-build
test-default-app-build:
	@node tests/integration/default_app_build_test.mjs

.PHONY: test-lan-cache-reconnect
test-lan-cache-reconnect:
	@test -n "$(LAN_RECOVERY_MAIN)" -a -n "$(LAN_RECOVERY_LAGUNA)" || (echo 'Set LAN_RECOVERY_MAIN and LAN_RECOVERY_LAGUNA to isolated CPU native-build directories' && exit 1)
	@node tests/integration/lan_cache_reconnect_test.mjs "$(LAN_RECOVERY_MAIN)" "$(LAN_RECOVERY_LAGUNA)"
