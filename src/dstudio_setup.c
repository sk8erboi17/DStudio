/* ============================================================================
 * On-demand preparation (bundled ds4 engine and GGUF paths).
 *
 * First-run/setup flows: verify and copy bundled engine sources, resolve the
 * GGUF cache dir, and build the engine. Long-running steps report progress through the task/log
 * observability API so the UI can show a live installer.
 *
 * Extracted from dstudio.c into a per-domain file (one translation unit, all
 * static; same pattern as the GSA/RSA .cfrag includes).
 * ==========================================================================*/

static void setup_capture_append(char *out, size_t *used, size_t outsz, const char *buf, size_t n) {
    if (!out || outsz <= 1 || !buf || !n) return;
    if (n >= outsz - 1) {
        memcpy(out, buf + n - (outsz - 1), outsz - 1);
        *used = outsz - 1;
        out[*used] = '\0';
        return;
    }
    if (*used + n >= outsz) {
        size_t drop = *used + n - (outsz - 1);
        if (drop < *used) {
            memmove(out, out + drop, *used - drop);
            *used -= drop;
        } else {
            *used = 0;
        }
    }
    memcpy(out + *used, buf, n);
    *used += n;
    out[*used] = '\0';
}

/* Owner of a background installation child (the host that forked it); 0 for
 * every other caller, which keeps the plain blocking read. While a captured
 * command runs for such a child, a vanished owner cancels the command: SIGTERM
 * within SETUP_OWNER_POLL_MS, SIGKILL SETUP_OWNER_KILL_MS later. The signals
 * go to the child's whole process group, as Stop sends them: SIGTERM to the
 * installer alone stops only its direct command, and a real `cmake --build`
 * leaves its make and compilers running. The child leads that group and
 * ignores its own SIGTERM; the final SIGKILL also ends it, which is all that
 * remains for an ownerless child to do. An engine installation started for a
 * model download therefore never outlives its host beyond that bound, as one
 * started for a launch never did. */
static pid_t g_setup_cmd_owner = 0;
#define SETUP_OWNER_POLL_MS 500
#define SETUP_OWNER_KILL_MS 5000

static int setup_run_cmd_capture(const char *cwd, char *const argv[], char *out, size_t outsz) {
    if (out && outsz) out[0] = '\0';
#ifdef _WIN32
    char cmd[32768] = "";
    for (int i = 0; argv && argv[i]; i++) win_arg_append(cmd, sizeof cmd, argv[i]);
    if (!cmd[0]) {
        snprintf(out, outsz, "empty command");
        return 127;
    }

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        snprintf(out, outsz, "CreatePipe failed (error %lu)", GetLastError());
        return 126;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (nul != INVALID_HANDLE_VALUE) ? nul : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = wr;
    si.hStdError = wr;

    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL,
                             (cwd && cwd[0]) ? cwd : NULL, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        DWORD e = GetLastError();
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        CloseHandle(rd);
        snprintf(out, outsz, "CreateProcess failed for %s (error %lu)", argv && argv[0] ? argv[0] : "(null)", e);
        return 127;
    }
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    CloseHandle(pi.hThread);

    size_t used = 0;
    char buf[2048];
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            DWORD got = 0;
            DWORD want = avail < sizeof buf ? avail : (DWORD)sizeof buf;
            if (ReadFile(rd, buf, want, &got, NULL) && got > 0) {
                setup_capture_append(out, &used, outsz, buf, (size_t)got);
                continue;
            }
        }
        DWORD wait = WaitForSingleObject(pi.hProcess, 30);
        if (wait == WAIT_OBJECT_0) {
            for (;;) {
                DWORD left = 0;
                if (!PeekNamedPipe(rd, NULL, 0, NULL, &left, NULL) || left == 0) break;
                DWORD got = 0;
                DWORD want = left < sizeof buf ? left : (DWORD)sizeof buf;
                if (!ReadFile(rd, buf, want, &got, NULL) || got == 0) break;
                setup_capture_append(out, &used, outsz, buf, (size_t)got);
            }
            break;
        }
        if (wait == WAIT_FAILED) break;
    }

    DWORD code = 126;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return (int)code;
#else
    int pp[2];
    if (pipe(pp) != 0) {
        snprintf(out, outsz, "pipe failed: %s", strerror(errno));
        return 126;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pp[0]);
        close(pp[1]);
        snprintf(out, outsz, "fork failed: %s", strerror(errno));
        return 126;
    }
    if (pid == 0) {
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        dup2(pp[1], STDOUT_FILENO);
        dup2(pp[1], STDERR_FILENO);
        close(pp[0]);
        close(pp[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pp[1]);
    size_t used = 0;
    char buf[2048];
    long long kill_at = 0;
    for (;;) {
        if (g_setup_cmd_owner > 0) {
            struct pollfd ready = {.fd = pp[0], .events = POLLIN};
            int waiting = poll(&ready, 1, SETUP_OWNER_POLL_MS);
            const int leader = getpgrp() == getpid();
            if (!kill_at && getppid() != g_setup_cmd_owner) {
                if (leader) { signal(SIGTERM, SIG_IGN); kill(0, SIGTERM); }
                else kill(pid, SIGTERM);
                kill_at = dstudio_now_ms() + SETUP_OWNER_KILL_MS;
            } else if (kill_at > 0 && dstudio_now_ms() >= kill_at) {
                if (leader) kill(0, SIGKILL);
                else kill(pid, SIGKILL);
                kill_at = -1;
            }
            if (waiting <= 0) continue;
        }
        ssize_t n = read(pp[0], buf, sizeof buf);
        if (n > 0) setup_capture_append(out, &used, outsz, buf, (size_t)n);
        else if (n == 0) break;
        else if (errno != EINTR) break;
    }
    close(pp[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) {
        setup_capture_append(out, &used, outsz, "waitpid failed\n", 15);
        return 126;
    }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 126;
#endif
}

static int setup_dir_empty(const char *path, int *empty) {
    DIR *d = opendir(path);
    if (!d) return 0;
    *empty = 1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        *empty = 0;
        break;
    }
    closedir(d);
    return 1;
}

/* Engine sources are shipped with the app/repository. The helper verifies a
 * bounded pinned inventory in a private candidate and publishes exclusively;
 * missing/corrupt bundle inputs fail without any upstream network fallback. */
static int setup_install_bundled_sources(const char *engine, const char *commit, const char *target,
                                         char *log_tail, size_t logsz,
                                         char *err, size_t errsz) {
    char script[DSTUDIO_PATH_MAX + 64];
    int n = snprintf(script, sizeof script, "%s/scripts/bundled_engine_sources.py", g_web_dir);
    if (!g_web_dir[0] || n < 0 || (size_t)n >= sizeof script || access(script, R_OK) != 0) {
        snprintf(err, errsz, "bundled engine installer is missing; rebuild or reinstall DStudio");
        return 0;
    }
    char *args[] = {"python3", script, "--engine", (char *)engine, "--revision", (char *)commit,
                    "--target", (char *)target, NULL};
    int rc = setup_run_cmd_capture(NULL, args, log_tail, logsz);
    if (rc != 0) {
        snprintf(err, errsz, "bundled engine installation failed (%d): %.7600s", rc,
                 log_tail && log_tail[0] ? log_tail : "Python 3 and complete bundled engine sources are required");
        return 0;
    }
    return 1;
}

/* Remote inference still runs Agent/Cowork/Design tools on this device. If
 * their local ds4 checkout is absent, install only the pinned bundled source
 * tree here; runtime compilation follows in the isolated launch worker. Model
 * weights are neither copied nor requested. */
static int setup_ds4_agent_sources_ready(const char *dir) {
    const char *required[] = {
        "Makefile", "ds4_agent.c", "ds4_web.c", "ds4.c", "ds4.h",
        "ds4_help.c", "ds4_kvstore.c", "linenoise.c", NULL
    };
    for (int i = 0; required[i]; i++) {
        char path[DSTUDIO_PATH_MAX + 64];
        struct stat st;
        int n = snprintf(path, sizeof path, "%s/%s", dir, required[i]);
        if (n < 0 || (size_t)n >= sizeof path || stat(path, &st) ||
            !S_ISREG(st.st_mode) || access(path, R_OK) != 0) return 0;
    }
    return 1;
}

static int setup_ensure_bundled_ds4_for_remote_launch(char *error, size_t cap, int *installed) {
    if (installed) *installed = 0;
    /* A checkout the rest of DStudio accepts is used as it is, including one
     * with built runtimes and no sources; its build reports what it lacks. */
    if (ds4_dir_valid_path(g_ds4_dir)) return 1;
    if (!g_ds4_dir[0] || !web_dir_valid()) {
        cstr_copy(error, cap, "The local ds4 tools runtime is missing and DStudio's bundled sources are unavailable");
        return 0;
    }

    struct stat st;
    if (stat(g_ds4_dir, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) {
            cstr_copy(error, cap, "The selected ds4 path is not a folder; DStudio left it unchanged");
            return 0;
        }
        int empty = 0;
        if (!setup_dir_empty(g_ds4_dir, &empty) || !empty) {
            cstr_copy(error, cap, "The selected ds4 folder is not a valid checkout and contains local data; DStudio left it unchanged");
            return 0;
        }
    } else if (errno != ENOENT) {
        snprintf(error, cap, "Cannot inspect the selected ds4 path: %s", strerror(errno));
        return 0;
    }

    char log_tail[8192] = "", install_error[8600] = "";
#ifndef _WIN32
    pid_t owner = getppid();
    if (owner <= 1) {
        cstr_copy(error, cap, "The DStudio host that started runtime preparation is no longer available");
        return 0;
    }
    pid_t previous_owner = g_setup_cmd_owner;
    g_setup_cmd_owner = owner;
#endif
    fprintf(stderr, "Local ds4 tools runtime missing; installing DStudio's bundled sources (no model weights).\n");
    fflush(stderr);
    int ok = setup_install_bundled_sources("main", DS4_UPSTREAM_COMMIT, g_ds4_dir,
                                            log_tail, sizeof log_tail,
                                            install_error, sizeof install_error);
#ifndef _WIN32
    g_setup_cmd_owner = previous_owner;
    if (getppid() != owner || g_launch_worker_cancel) ok = 0;
#endif
    if (!ok) {
        if (install_error[0]) fprintf(stderr, "%s\n", install_error);
        cstr_copy(error, cap, "Could not install the bundled ds4 tools runtime; see the launcher build log");
        return 0;
    }

    char abs[DSTUDIO_PATH_MAX];
    if (!realpath(g_ds4_dir, abs) || !setup_ds4_agent_sources_ready(abs)) {
        cstr_copy(error, cap, "Bundled ds4 sources were installed but the checkout did not validate");
        return 0;
    }
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
    if (installed) *installed = 1;
    return 1;
}

/* Compatibility endpoint: validate the bundle without fetching or overwriting. */
static void api_setup_content(int fd) {
    if (content_present()) {
        send_json(fd, "200 OK", "{\"ok\":true,\"already\":true,\"contentOk\":true,\"bundled\":true}");
    } else {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"contentOk\":false,\"bundled\":true,\"error\":\"Bundled DStudio originals are missing or incomplete. Rebuild or reinstall DStudio; no external catalog is downloaded.\"}");
    }
}

static int setup_gguf_dir_path(const char *ds4dir, char *out, size_t outsz) {
    if (!ds4dir || !ds4dir[0] || !out || !outsz) return 0;
#ifdef _WIN32
    int n = snprintf(out, outsz, "%s\\gguf", ds4dir);
#else
    int n = snprintf(out, outsz, "%s/gguf", ds4dir);
#endif
    return n >= 0 && (size_t)n < outsz;
}

static int setup_gguf_dir_ok_path(const char *ds4dir) {
    char path[DSTUDIO_PATH_MAX + 16];
    if (!setup_gguf_dir_path(ds4dir, path, sizeof path)) return 0;
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int setup_ensure_gguf_dir(char *err, size_t errsz) {
    char path[DSTUDIO_PATH_MAX + 16];
    if (!setup_gguf_dir_path(g_ds4_dir, path, sizeof path)) {
        snprintf(err, errsz, "gguf folder path is too long under %s", g_ds4_dir);
        return 0;
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return 1;
        snprintf(err, errsz, "%s exists but is not a folder", path);
        return 0;
    }
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        snprintf(err, errsz, "could not create model folder %s: %s", path, strerror(errno));
        return 0;
    }
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errsz, "model folder %s was not created", path);
        return 0;
    }
    return 1;
}

#ifdef _WIN32
static void setup_trim_line(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

static int setup_windows_engine_ready(void) {
    win_prepare_engine_runtime();
    char ver[DSTUDIO_PATH_MAX + 64];
    snprintf(ver, sizeof ver, "%s\\ds4-agent-jsonl.ver", g_ds4_dir);
    int patch_version = jsonl_patch_version();
    return file_present("ds4-server.exe") &&
           file_present("ds4-agent-jsonl.exe") &&
           file_present("ds4-design.exe") &&
           patch_version > 0 &&
           jsonl_sentinel_ok(ver, patch_version);
}

static int setup_find_windows_bash(char *out, size_t outsz) {
    win_prepare_engine_runtime();
    const char *candidates[] = {
        "C:\\msys64\\usr\\bin\\bash.exe",
        "C:\\cygwin64\\bin\\bash.exe",
        "bash.exe",
        "bash",
        NULL
    };
    for (int i = 0; candidates[i]; i++) {
        if (strchr(candidates[i], '\\') && access(candidates[i], X_OK) != 0) continue;
        snprintf(out, outsz, "%s", candidates[i]);
        return 1;
    }
    return 0;
}

static int setup_windows_posix_path(const char *bash, const char *win_path,
                                    char *out, size_t outsz, char *err, size_t errsz) {
    char log_tail[4096];
    char *argv[] = { (char *)bash, "-lc", "cygpath -u \"$1\"", "_", (char *)win_path, NULL };
    int rc = setup_run_cmd_capture(NULL, argv, log_tail, sizeof log_tail);
    if (rc != 0 || !log_tail[0]) {
        snprintf(err, errsz, "cygpath failed for %s (exit %d). Output: %.3000s",
                 win_path ? win_path : "(null)", rc, log_tail[0] ? log_tail : "(no output)");
        return 0;
    }
    setup_trim_line(log_tail);
    snprintf(out, outsz, "%s", log_tail);
    return 1;
}

static int setup_windows_build_ds4(char *log_tail, size_t logsz, char *err, size_t errsz) {
    if (!g_web_dir[0]) {
        snprintf(err, errsz,
                 "Windows ds4 build requires the DStudio source checkout with scripts/ and patch/. "
                 "The portable build can still use packaged engine binaries next to DStudio.exe.");
        return 0;
    }

    char script[DSTUDIO_PATH_MAX + 128];
    snprintf(script, sizeof script, "%s\\scripts\\build-ds4-windows-cygwin.sh", g_web_dir);
    if (access(script, R_OK) != 0) {
        snprintf(err, errsz, "Windows ds4 build script not found: %s", script);
        return 0;
    }

    char bash[DSTUDIO_PATH_MAX];
    if (!setup_find_windows_bash(bash, sizeof bash)) {
        snprintf(err, errsz,
                 "Windows ds4 setup copied the bundled source, but could not find MSYS2/Cygwin bash. "
                 "Install MSYS2 in C:\\msys64 or use the portable package with DS4 engine binaries.");
        return 0;
    }

    char root_unix[DSTUDIO_PATH_MAX], ds4_unix[DSTUDIO_PATH_MAX];
    if (!setup_windows_posix_path(bash, g_web_dir, root_unix, sizeof root_unix, err, errsz)) return 0;
    if (!setup_windows_posix_path(bash, g_ds4_dir, ds4_unix, sizeof ds4_unix, err, errsz)) return 0;

    char *argv[] = {
        bash,
        "-lc",
        "cd \"$1\" && ./scripts/build-ds4-windows-cygwin.sh \"$2\"",
        "_",
        root_unix,
        ds4_unix,
        NULL
    };
    int rc = setup_run_cmd_capture(NULL, argv, log_tail, logsz);
    if (rc != 0) {
        snprintf(err, errsz,
                 "Windows ds4 build failed (exit %d). Install MSYS2/Cygwin make+gcc+patch. Output: %.7600s",
                 rc, log_tail && log_tail[0] ? log_tail : "(no output)");
        return 0;
    }
    if (!setup_windows_engine_ready()) {
        snprintf(err, errsz, "Windows ds4 build finished but required engine binaries or JSONL marker are missing");
        return 0;
    }
    return 1;
}

static int setup_prepare_ds4_windows(char *log_tail, size_t logsz, char *err, size_t errsz) {
    if (setup_windows_engine_ready()) return 1;
    return setup_windows_build_ds4(log_tail, logsz, err, errsz);
}
#endif

static void setup_send_json(int fd, const char *status, int ok, const char *target,
                            int downloaded, int built, int jsonl_prepared, int design_prepared,
                            int was_running, int restarted, const char *mode,
                            const char *error) {
    json_dyn_buf b = {0};
    unsigned long long task_id = g_active_setup_task;
    if (task_id) {
        if (ok) task_mark_completed(task_id, "ds4 setup completed");
        else task_mark_failed(task_id, error && error[0] ? error : "ds4 setup failed", target ? target : g_ds4_dir);
        g_active_setup_task = 0;
    }
    int good = json_dyn_puts(&b, "{\"ok\":") &&
               json_dyn_puts(&b, ok ? "true" : "false") &&
               json_dyn_puts(&b, ",\"taskId\":") &&
               json_dyn_printf(&b, "%llu", task_id) &&
               json_dyn_puts(&b, ",\"repo\":") &&
               json_dyn_put_escaped(&b, DS4_REPO_URL) &&
               json_dyn_puts(&b, ",\"commit\":") &&
               json_dyn_put_escaped(&b, DS4_UPSTREAM_COMMIT) &&
               json_dyn_puts(&b, ",\"archiveUrl\":") &&
               json_dyn_put_escaped(&b, DS4_ARCHIVE_URL) &&
               json_dyn_puts(&b, ",\"ds4dir\":") &&
               json_dyn_put_escaped(&b, target ? target : g_ds4_dir) &&
               json_dyn_puts(&b, ",\"ds4dirOk\":") &&
               json_dyn_puts(&b, ds4_dir_valid() ? "true" : "false") &&
               json_dyn_puts(&b, ",\"ggufDirOk\":") &&
               json_dyn_puts(&b, setup_gguf_dir_ok_path(target ? target : g_ds4_dir) ? "true" : "false") &&
               json_dyn_puts(&b, ",\"downloaded\":false,\"bundled\":true,\"sourcesInstalled\":") &&
               json_dyn_puts(&b, downloaded ? "true" : "false") &&
               json_dyn_puts(&b, ",\"built\":") &&
               json_dyn_puts(&b, built ? "true" : "false") &&
               json_dyn_puts(&b, ",\"jsonlPrepared\":") &&
               json_dyn_puts(&b, jsonl_prepared ? "true" : "false") &&
               json_dyn_puts(&b, ",\"designPrepared\":") &&
               json_dyn_puts(&b, design_prepared ? "true" : "false") &&
               json_dyn_puts(&b, ",\"wasRunning\":") &&
               json_dyn_puts(&b, was_running ? "true" : "false") &&
               json_dyn_puts(&b, ",\"restarted\":") &&
               json_dyn_puts(&b, restarted ? "true" : "false") &&
               json_dyn_puts(&b, ",\"mode\":") &&
               json_dyn_put_escaped(&b, mode ? mode : mode_name(g_mode)) &&
               json_dyn_puts(&b, ",\"error\":") &&
               json_dyn_put_escaped(&b, error ? error : "") &&
               json_dyn_puts(&b, "}");
    if (!good) {
        free(b.ptr);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    send_json(fd, status, b.ptr);
    free(b.ptr);
}

/* The unified main has a native Qwen reset API; older non-Qwen engines do
 * not. Keep its core adaptation in the managed apply/restore transaction too,
 * so an update never mistakes it for an unrelated user edit. */
static int setup_qwen38_prepare_patch(const char *action) {
    char file[DSTUDIO_PATH_MAX + 16];
    snprintf(file, sizeof file, "%s/ds4.h", g_ds4_dir);
    size_t size = 0;
    char *header = unified_read(file, &size);
    if (!header) return 0;
    int native = strstr(header, "bool ds4_engine_is_qwen4(ds4_engine *e);") != NULL;
    free(header);
    return !native || run_ext_script("scripts/apply-ds4-qwen38-prepare.sh", action);
}

#ifndef _WIN32
/* After a successful build of the active checkout: write .dstudio-build.json
 * (compiler, make, expanded flags, executable SHA-256s). Best effort: a
 * receipt that cannot be written leaves the build usable and says so. */
static void setup_record_engine_build(void) {
    if (!run_ext_script("scripts/record-engine-build.sh", "record"))
        fprintf(stderr, "engine: the build receipt of %s could not be written\n", g_ds4_dir);
}
#endif

/* Apply the reversible runtime patches to the active managed checkout. Main
 * owns DeepSeek, GLM and Qwen Next; this is also reused by Laguna setup. */
static int setup_apply_ds4_runtime_patches(void) {
    return run_ext_script("scripts/apply-ds4-visible-downloads.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-media-memory.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-server-metrics.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-glm53-runtime.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-glm53-m2max.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-vision-streaming.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-v41-vision-pairing.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-laguna-prefill-chunk.sh", "apply") &&
           setup_qwen38_prepare_patch("apply");
}

#ifndef _WIN32
/* Search a binary as bytes: strstr() cannot cross the executable's embedded
 * NULs. The exact usage key is part of the patched server's live format
 * string, so this detects both a never-patched build and a later upstream
 * `make` that overwrote DStudio's managed binary. */
static int setup_binary_contains_ascii(const char *path, const char *needle) {
    if (!path || !needle || !needle[0]) return 0;
    const size_t needle_len = strlen(needle);
    if (needle_len > 255) return 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;

    unsigned char buf[8192 + 255];
    size_t kept = 0;
    int found = 0;
    while (!found) {
        const size_t got = fread(buf + kept, 1, 8192, fp);
        const size_t total = kept + got;
        if (total >= needle_len) {
            const size_t last = total - needle_len;
            for (size_t i = 0; i <= last; i++) {
                if (memcmp(buf + i, needle, needle_len) == 0) {
                    found = 1;
                    break;
                }
            }
        }
        if (found || got == 0) break;
        kept = total < needle_len - 1 ? total : needle_len - 1;
        if (kept) memmove(buf, buf + total - kept, kept);
    }
    fclose(fp);
    return found;
}

static int setup_server_metrics_binary_ready(void) {
    char server[DSTUDIO_PATH_MAX + 32];
    int n = snprintf(server, sizeof server, "%s/ds4-server", g_ds4_dir);
    {
        /* The V4.1 vision-pairing patch changes only ds4.c and adds no string
         * a binary scan could see, so a server built before it was applied is
         * detected by age: ds4.c newer than the executable forces a rebuild. */
        char core[DSTUDIO_PATH_MAX + 32];
        struct stat core_st, server_st;
        int cn = snprintf(core, sizeof core, "%s/ds4.c", g_ds4_dir);
        if (cn > 0 && (size_t)cn < sizeof core &&
            setup_binary_contains_ascii(core, "!ds4_str_eq(language, vision)") &&
            stat(core, &core_st) == 0 && stat(server, &server_st) == 0 &&
            server_st.st_mtime < core_st.st_mtime)
            return 0;
    }
#ifdef __APPLE__
    char source[DSTUDIO_PATH_MAX + 32];
    int sn = snprintf(source, sizeof source, "%s/ds4.c", g_ds4_dir);
    if (sn <= 0 || (size_t)sn >= sizeof source) return 0;
    /* A metrics-enabled server may still predate the managed GLM port. The
     * string is compiled on every Mac; device selection remains in ds4. */
    if (setup_binary_contains_ascii(source, "static bool ds4_model_is_glm53") &&
        !setup_binary_contains_ascii(server, "DS4_METAL_DISABLE_M2_GLM53_TOP8_STREAM_ADDR"))
        return 0;
    /* A Laguna server built before the prefill batch patch keeps the fixed
     * 16384-row batch that trips the macOS GPU watchdog on long prompts. The
     * patched engine's refusal message is compiled into the executable. */
    if (setup_binary_contains_ascii(source, "ds4_laguna_prefill_chunk(") &&
        !setup_binary_contains_ascii(server, "is not a Laguna prefill batch"))
        return 0;
    struct stat binary;
    if (stat(server, &binary) != 0 || engine_metal_source_newer_than(g_ds4_dir, &binary))
        return 0;
#endif
    return n > 0 && (size_t)n < sizeof server && access(server, X_OK) == 0 &&
           setup_binary_contains_ascii(server, "decode_tokens_per_second") &&
           setup_binary_contains_ascii(server, "decode_elapsed_seconds");
}
#endif

/* `ds4-server` is an upstream build output, so running `make` directly in the
 * managed checkout can replace the patched executable while leaving DStudio
 * itself completely current. Check the executable at every Chat launch and
 * rebuild when that capability is absent or the Metal source is newer. This keeps exact tok/s
 * reporting self-healing without adding work to normal launches. */
static int setup_ensure_server_metrics_runtime(char *err, size_t errsz) {
    if (checkout_engine_unsupported(g_ds4_dir)) return 1; /* never rebuilt */
#ifdef _WIN32
    (void)err;
    (void)errsz;
    return 1; /* The portable build prepares its patched server as one unit. */
#else
    /* An installed port may predate a Metal-only correction, even when its
     * server already has metrics. Upgrade before inspecting build freshness. */
    if (!run_ext_script("scripts/apply-ds4-glm53-m2max.sh", "apply")) {
        snprintf(err, errsz, "could not upgrade the managed Metal runtime patch");
        return 0;
    }
    if (!run_ext_script("scripts/apply-ds4-v41-vision-pairing.sh", "apply")) {
        snprintf(err, errsz, "could not apply the managed V4.1 vision pairing patch");
        return 0;
    }
    if (!run_ext_script("scripts/apply-ds4-laguna-prefill-chunk.sh", "apply")) {
        snprintf(err, errsz, "could not apply the managed Laguna prefill batch patch");
        return 0;
    }
    if (setup_server_metrics_binary_ready()) return 1;
    if (!ds4_dir_valid()) {
        snprintf(err, errsz, "ds4 checkout is invalid; cannot prepare Chat metrics");
        return 0;
    }

    printf("engine: ds4-server is stale or lacks managed metrics/GLM support; rebuilding runtime\n");
    set_stage("Repairing Chat runtime…", 2);
    if (!setup_apply_ds4_runtime_patches()) {
        snprintf(err, errsz,
                 "could not apply the managed ds4 runtime patches; upstream anchors may have changed");
        return 0;
    }

    /* The readiness check has already found this executable wrong. Its file
     * and objects can still be newer than their sources (a binary copied
     * back, or built before a patch was restored and re-applied), so a
     * timestamp-driven make would keep it: rebuild unconditionally. */
    char log_tail[8192] = "";
    char *make_argv[] = { "make", "-B", "-C", g_ds4_dir, "ds4-server", NULL };
    int rc = setup_run_cmd_capture(NULL, make_argv, log_tail, sizeof log_tail);
    if (rc != 0) {
        snprintf(err, errsz,
                 "managed ds4-server metrics rebuild failed (exit %d). Output: %.7000s",
                 rc, log_tail[0] ? log_tail : "(no output)");
        return 0;
    }
    if (!setup_server_metrics_binary_ready()) {
        snprintf(err, errsz,
                 "rebuilt ds4-server still lacks managed metrics or GLM support");
        return 0;
    }
    setup_record_engine_build();
    printf("engine: managed ds4-server throughput metrics restored\n");
    return 1;
#endif
}

/* Optional inference branches share one physical model store. Their `gguf`
 * entry is a directory symlink to the primary ./ds4/gguf folder, so switching
 * source/runtime checkouts never duplicates or relocates multi-gigabyte files. */
static int setup_link_shared_gguf(const char *target, char *err, size_t errsz) {
#ifdef _WIN32
    (void)target;
    snprintf(err, errsz, "shared optional-engine model folders are not supported on Windows yet");
    return 0;
#else
    char primary[DSTUDIO_PATH_MAX], shared[DSTUDIO_PATH_MAX + 16];
    char side[DSTUDIO_PATH_MAX + 16];
    if (!g_web_dir[0]) {
        snprintf(err, errsz, "DStudio checkout not found");
        return 0;
    }
    snprintf(primary, sizeof primary, "%s/ds4", g_web_dir);
    snprintf(shared, sizeof shared, "%s/gguf", primary);
    snprintf(side, sizeof side, "%s/gguf", target);
    struct stat st;
    if (stat(primary, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errsz, "primary ds4 checkout not found at %.700s", primary);
        return 0;
    }
    if (mkdir(shared, 0755) != 0 && errno != EEXIST) {
        snprintf(err, errsz, "could not create the shared model folder: %s", strerror(errno));
        return 0;
    }
    if (stat(shared, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errsz, "the shared model path is not a directory");
        return 0;
    }
    if (lstat(side, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            struct stat primary_st;
            if (stat(side, &st) == 0 && S_ISDIR(st.st_mode) &&
                stat(shared, &primary_st) == 0 &&
                st.st_dev == primary_st.st_dev && st.st_ino == primary_st.st_ino) return 1;
            snprintf(err, errsz, "the optional engine gguf link is broken or points outside the shared model store");
            return 0;
        }
        if (!S_ISDIR(st.st_mode)) {
            snprintf(err, errsz, "the optional engine gguf path is not a folder");
            return 0;
        }
        int empty = 0;
        if (!setup_dir_empty(side, &empty) || !empty) {
            snprintf(err, errsz,
                     "%.700s contains local files; move them into %.700s before retrying",
                     side, shared);
            return 0;
        }
        if (rmdir(side) != 0) {
            snprintf(err, errsz, "could not replace the empty optional model folder: %s", strerror(errno));
            return 0;
        }
    } else if (errno != ENOENT) {
        snprintf(err, errsz, "could not inspect the optional model folder: %s", strerror(errno));
        return 0;
    }
    /* Managed optional checkouts are siblings of ./ds4. */
    if (symlink("../ds4/gguf", side) != 0) {
        snprintf(err, errsz, "could not link the shared model folder: %s", strerror(errno));
        return 0;
    }
    return 1;
#endif
}

static int setup_build_branch_runtimes(const char *target, const char *label,
                                       char *log_tail, size_t logsz,
                                       char *err, size_t errsz) {
#ifdef _WIN32
    (void)target; (void)label; (void)log_tail; (void)logsz;
    snprintf(err, errsz, "optional branch runtimes are not supported on Windows yet");
    return 0;
#else
    char previous[DSTUDIO_PATH_MAX];
    cstr_copy(previous, sizeof previous, g_ds4_dir);
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, target);
    int ok = 0;

    if (!setup_apply_ds4_runtime_patches()) {
        snprintf(err, errsz, "%s runtime patches failed", label);
        goto done;
    }
    char *make_argv[] = { "make", "-C", g_ds4_dir, NULL };
    int rc = setup_run_cmd_capture(NULL, make_argv, log_tail, logsz);
    if (rc != 0) {
        snprintf(err, errsz, "%s engine make failed (exit %d). Output: %.7600s",
                 label, rc, log_tail && log_tail[0] ? log_tail : "(no output)");
        goto done;
    }
    setup_record_engine_build();
    if (!run_build_jsonl("build")) {
        snprintf(err, errsz, "%s Agent runtime build failed%s%s", label,
                 g_engine_err[0] ? ": " : "", g_engine_err[0] ? g_engine_err : "");
        goto done;
    }
    if (!run_ext_script("src/harness/design/build-design.sh", "build")) {
        snprintf(err, errsz, "%s Design runtime build failed", label);
        goto done;
    }
    ok = 1;

done:
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, previous);
    return ok;
#endif
}

/* POST /api/ds4/setup — managed first-run path. Copies bundled antirez/ds4 at the
 * pinned commit into this DStudio checkout as ./ds4, builds upstream, then applies the external patch
 * sets from patch/. Every step returns a concrete error instead of leaving the
 * onboarding path field in a silent-fail state. */
static void api_setup_ds4(int fd, const char *body) {
    resolve_web_dir();
    g_active_setup_task = task_begin("setup", "Install ds4", "ds4", g_mode, g_ds4_dir, 0, 0);
    task_mark_working(g_active_setup_task, "preparing ds4 setup");
#ifndef _WIN32
    if (!web_dir_valid()) {
        setup_send_json(fd, "409 Conflict", 0, g_ds4_dir, 0, 0, 0, 0, 0, 0, mode_name(g_mode),
                        "DStudio checkout not found; cannot locate patch/ and extension/ to prepare ds4");
        return;
    }
#endif

    char target[DSTUDIO_PATH_MAX];
    char chosen[DSTUDIO_PATH_MAX] = "";
    if (body && body[0]) json_get_string(body, "dir", chosen, sizeof chosen);
    if (chosen[0]) {
        cstr_copy(target, sizeof target, chosen);
        /* Normalize the trailing separator so folder-name checks behave. */
        size_t tl = strlen(target);
        while (tl > 3 && (target[tl - 1] == '\\' || target[tl - 1] == '/')) target[--tl] = '\0';
    } else if (!default_ds4_dir(target, sizeof target)) {
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, 0, 0, 0, 0, 0, 0, mode_name(g_mode),
                        "default ds4 path is too long");
        return;
    }

    struct stat st;
    int exists = stat(target, &st) == 0;
    if (exists && !S_ISDIR(st.st_mode)) {
        setup_send_json(fd, "409 Conflict", 0, target, 0, 0, 0, 0, 0, 0, mode_name(g_mode),
                        "DStudio/ds4 exists but is not a folder");
        return;
    }

    int downloaded = 0;
    char log_tail[8192] = "";
    if (!exists || !ds4_dir_valid_path(target)) {
        int can_download = !exists;
        if (exists) {
            int empty = 0;
            if (!setup_dir_empty(target, &empty)) {
                setup_send_json(fd, "409 Conflict", 0, target, 0, 0, 0, 0, 0, 0, mode_name(g_mode),
                                "DStudio/ds4 exists but could not be inspected");
                return;
            }
            can_download = empty;
        }
        if (!can_download) {
            setup_send_json(fd, "409 Conflict", 0, target, 0, 0, 0, 0, 0, 0, mode_name(g_mode),
                            "DStudio/ds4 exists but is not a ds4 checkout; remove it and run setup again");
            return;
        }
        char err[8600];
        if (!setup_install_bundled_sources("main", DS4_UPSTREAM_COMMIT, target,
                                        log_tail, sizeof log_tail, err, sizeof err)) {
            setup_send_json(fd, "500 Internal Server Error", 0, target, 0, 0, 0, 0, 0, 0, mode_name(g_mode), err);
            return;
        }
        downloaded = 1;
    }

    char abs[DSTUDIO_PATH_MAX];
    if (!realpath(target, abs)) {
        char err[1024];
        snprintf(err, sizeof err, "ds4 checkout path could not be resolved after source installation: %s", strerror(errno));
        setup_send_json(fd, "500 Internal Server Error", 0, target, downloaded, 0, 0, 0, 0, 0, mode_name(g_mode), err);
        return;
    }
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
    g_ds4_dir_explicit = chosen[0] ? 1 : 0;
    if (!ds4_dir_valid()) {
        setup_send_json(fd, "409 Conflict", 0, g_ds4_dir, downloaded, 0, 0, 0, 0, 0, mode_name(g_mode),
                        "bundled source folder does not look like a ds4 checkout");
        return;
    }
    char gguf_err[1024];
    if (!setup_ensure_gguf_dir(gguf_err, sizeof gguf_err)) {
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, downloaded, 0, 0, 0, 0, 0,
                        mode_name(g_mode), gguf_err);
        return;
    }

    reap_child();
    int        prev_mode = g_mode;
    engine_cfg prev_cfg  = g_cfg;
    char       prev_wd[1024];
    snprintf(prev_wd, sizeof prev_wd, "%s", g_workdir);
    /* Source installation does not need an inference port. Only restart an
     * engine owned by this launcher; never stop an unrelated listener (or an
     * externally shared engine) while preparing a fresh checkout. */
    int was_running = g_child > 0 && !g_external_server;
    if (was_running) stop_child();

#ifdef _WIN32
    char build_err[8600];
    if (!setup_prepare_ds4_windows(log_tail, sizeof log_tail, build_err, sizeof build_err)) {
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, downloaded, 0, 0, 0,
                        was_running, 0, mode_name(prev_mode), build_err);
        return;
    }
#else
    if (!setup_apply_ds4_runtime_patches()) {
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, downloaded, 0, 0, 0,
                        was_running, 0, mode_name(prev_mode),
                        "ds4 runtime patches failed; upstream anchors may have changed");
        return;
    }
    char *make_argv[] = { "make", "-C", g_ds4_dir, NULL };
    int rc = setup_run_cmd_capture(NULL, make_argv, log_tail, sizeof log_tail);
    if (rc != 0) {
        char err[8600];
        snprintf(err, sizeof err, "ds4 make failed (exit %d). Output: %.7800s",
                 rc, log_tail[0] ? log_tail : "(no output)");
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, downloaded, 0, 0, 0,
                        was_running, 0, mode_name(prev_mode), err);
        return;
    }
    setup_record_engine_build();
#endif

    if (!run_build_jsonl("build")) {
        char err[1024];
        snprintf(err, sizeof err, "%s", g_engine_err[0] ? g_engine_err : "JSONL patch/build failed");
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, downloaded, 1, 0, 0,
                        was_running, 0, mode_name(prev_mode), err);
        return;
    }

    int design_prepared = run_ext_script("src/harness/design/build-design.sh", "build");
    if (!design_prepared) {
        setup_send_json(fd, "500 Internal Server Error", 0, g_ds4_dir, downloaded, 1, 1, 0,
                        was_running, 0, mode_name(prev_mode),
                        "ds4 was installed and the agent patch built, but the design runtime build failed");
        return;
    }

    int restarted = 0;
    char restart_err[256] = "";
    if (was_running) {
        int ok = prev_mode == ENGINE_AGENT  ? spawn_agent(&prev_cfg, prev_wd, 0, restart_err, sizeof restart_err)
               : prev_mode == ENGINE_COWORK ? spawn_agent(&prev_cfg, prev_wd, 1, restart_err, sizeof restart_err)
               : prev_mode == ENGINE_DESIGN ? spawn_design(&prev_cfg, prev_wd, restart_err, sizeof restart_err)
                                            : spawn_server(&prev_cfg, restart_err, sizeof restart_err);
        restarted = ok ? 1 : 0;
    }

    setup_send_json(fd, "200 OK", 1, g_ds4_dir, downloaded, 1, 1, design_prepared,
                    was_running, restarted, mode_name(g_mode), restart_err);
}
