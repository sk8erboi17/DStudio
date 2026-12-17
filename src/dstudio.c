/*
 * dstudio.c — launcher and HTTP server for DStudio.
 *
 * Serves the single page index.html and supervises THE ds4 engine, which can
 * run in three mutually exclusive modes (the ds4 instance-lock forbids
 * two large processes together):
 *
 *   - server : ds4-server, the HTTP API for normal chat (port 28000)
 *   - agent  : ds4-agent-jsonl --non-interactive, the coding agent via pipe
 *   - design : ds4-design --jsonl, the design agent (HTML in a workspace)
 *
 * Makes start.sh obsolete: all of its parameters are here.
 *
 * Compile:  cc -O2 -Wall -Wextra -o dstudio dstudio.c
 * Run:      ./dstudio [web_port] [ds4_dir]      (default 5500, ./ds4)
 *
 * Local API (only from this page, see anti-CSRF):
 *   GET  /api/status                  engine state, progress, models
 *   POST /api/start {mode, ...cfg}    (re)starts in server or agent
 *   POST /api/stop                    stops the engine
 *   POST /api/agent/send {prompt}     sends a prompt to the agent (agent only)
 *   GET  /api/agent/poll?since=N      incremental stream of the agent output
 *   GET  /api/design/files            list of design project files (JSON)
 *   GET  /api/design/file?name=R      one project file (path R sandboxed)
 *
 * Security:
 *  - bind 127.0.0.1 by default. The explicit LAN toggle exposes the app shell,
 *    /remote, /v1, LAN mirror publishing and Chat web tools;
 *    host settings/store/download APIs stay local.
 *  - spawn with fork+execv and an argv ARRAY: no shell, no command
 *    injection. Model from a fixed ENUM, integers validated with explicit
 *    ranges, working dir passed as a single argv to --chdir (never concatenated in a shell).
 *  - anti-CSRF: POST /api requests require the custom header X-Requested-With:
 *    ds4web, which another site cannot add without a CORS preflight; workspace,
 *    agent/design and settings APIs remain host-local even when LAN is enabled.
 *  - bounded buffers (header REQ_BUF, normal API body BODY_MAX), logging with escaping of
 *    non-printable bytes, I/O timeout, SIGPIPE ignored, partial writes handled.
 *  - page CSP allows http/https fetches so LAN clients can call the host API.
 *  - SIGINT/SIGTERM also shut down the child engine.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include "../extension/remote/dstudio_wire_string.h"
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#if PATH_MAX < 4096
#define DSTUDIO_PATH_MAX 4096
#else
#define DSTUDIO_PATH_MAX PATH_MAX
#endif
#define IOGPU_WIRED_MIN_MB 86016LL
#define IOGPU_WIRED_TARGET_MB IOGPU_WIRED_MIN_MB
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
typedef intptr_t pid_t;
typedef SSIZE_T ssize_t;
typedef unsigned long nfds_t;
#ifndef R_OK
#define R_OK 4
#endif
#ifndef X_OK
#define X_OK 0
#endif
#ifndef F_OK
#define F_OK 0
#endif
#ifdef _MSC_VER /* ponytail: MSVC lacks these POSIX names; MinGW has them */
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#define fseeko _fseeki64
#define ftello _ftelli64
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (0)
#endif
#ifndef F_GETFL
#define F_GETFL 3
#endif
#ifndef F_SETFL
#define F_SETFL 4
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0x4000
#endif
#define access _access
#define chdir _chdir
#define getpid _getpid
#define lstat stat
#define mkdir(path, mode) _mkdir(path)
#define realpath(path, out) _fullpath((out), (path), DSTUDIO_PATH_MAX)
#define rmdir _rmdir
#define unlink _unlink
#define usleep(us) Sleep((DWORD)((us) / 1000))
#define setenv(k, v, overwrite) _putenv_s((k), (v))
#define unsetenv(k) _putenv_s((k), "")
#define WNOHANG 1
#define SIGKILL SIGTERM
#define SIGPIPE 13
#define WIFEXITED(st) (1)
#define WEXITSTATUS(st) ((st) & 0xff)
#define WIFSIGNALED(st) (0)
#define WTERMSIG(st) (0)
#ifndef POLLIN
#define POLLIN 0x0001
#endif
#ifndef POLLHUP
#define POLLHUP 0x0010
#endif
struct sigaction { void (*sa_handler)(int); };
static int sigaction(int sig, const struct sigaction *sa, struct sigaction *old) {
    void (*prev)(int) = signal(sig, sa ? sa->sa_handler : SIG_DFL);
    if (old) old->sa_handler = prev;
    return prev == SIG_ERR ? -1 : 0;
}
typedef struct {
    HANDLE h;
    WIN32_FIND_DATAA data;
    struct { char d_name[MAX_PATH]; } de;
    int first;
} DIR;
static DIR *opendir(const char *path) {
    char pat[4096];
    snprintf(pat, sizeof pat, "%s\\*", path);
    DIR *d = (DIR *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->h = FindFirstFileA(pat, &d->data);
    if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
    d->first = 1;
    return d;
}
static struct dirent { char d_name[MAX_PATH]; } *readdir(DIR *d) {
    if (!d) return NULL;
    if (!d->first && !FindNextFileA(d->h, &d->data)) return NULL;
    d->first = 0;
    snprintf(d->de.d_name, sizeof d->de.d_name, "%s", d->data.cFileName);
    return (struct dirent *)&d->de;
}
static int closedir(DIR *d) {
    if (!d) return -1;
    FindClose(d->h);
    free(d);
    return 0;
}
static void ds4_win_wsa_start(void) {
    static int started = 0;
    if (!started) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); started = 1; }
}
static int ds4_socket(int domain, int type, int protocol) {
    ds4_win_wsa_start();
    SOCKET s = socket(domain, type, protocol);
    return s == INVALID_SOCKET ? -1 : (int)(intptr_t)s;
}
static int ds4_accept(intptr_t s, void *addr, void *len) {
    SOCKET a = accept((SOCKET)s, (struct sockaddr *)addr, (int *)len);
    return a == INVALID_SOCKET ? -1 : (int)(intptr_t)a;
}
static int ds4_close(intptr_t fd) {
    if (fd < 0) return 0;
    if (closesocket((SOCKET)fd) == 0) return 0;
    return CloseHandle((HANDLE)fd) ? 0 : -1;
}
static ssize_t ds4_send(intptr_t fd, const char *buf, size_t len, int flags) {
    int n = send((SOCKET)fd, buf, (int)len, flags);
    if (n >= 0) return n;
    if (WSAGetLastError() != WSAENOTSOCK) return -1;
    DWORD wrote = 0;
    return WriteFile((HANDLE)fd, buf, (DWORD)len, &wrote, NULL) ? (ssize_t)wrote : -1;
}
static ssize_t ds4_recv(intptr_t fd, char *buf, size_t len, int flags) {
    DWORD avail = 0;
    if (PeekNamedPipe((HANDLE)fd, NULL, 0, NULL, &avail, NULL)) {
        if (avail == 0) { errno = EAGAIN; return -1; }
        DWORD got = 0;
        return ReadFile((HANDLE)fd, buf, (DWORD)len, &got, NULL) ? (ssize_t)got : -1;
    }
    int n = recv((SOCKET)fd, buf, (int)len, flags);
    return n >= 0 ? n : -1;
}
static ssize_t ds4_read(intptr_t fd, void *buf, size_t len) { return ds4_recv(fd, (char *)buf, len, 0); }
static ssize_t ds4_write(intptr_t fd, const void *buf, size_t len) { return ds4_send(fd, (const char *)buf, len, 0); }
static int ds4_pipe(int p[2]) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE r = NULL, w = NULL;
    if (!CreatePipe(&r, &w, &sa, 0)) return -1;
    p[0] = (int)(intptr_t)r;
    p[1] = (int)(intptr_t)w;
    return 0;
}
static int ds4_poll(struct pollfd *pfd, nfds_t nfds, int timeout_ms) {
    DWORD start = GetTickCount();
    for (;;) {
        int ready = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            pfd[i].revents = 0;
            if (!(pfd[i].events & POLLIN) || pfd[i].fd < 0) continue;
            DWORD avail = 0;
            if (PeekNamedPipe((HANDLE)pfd[i].fd, NULL, 0, NULL, &avail, NULL)) {
                if (avail > 0) { pfd[i].revents |= POLLIN; ready++; }
                continue;
            }
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET((SOCKET)pfd[i].fd, &rfds);
            struct timeval tv = {0, 0};
            int rc = select(0, &rfds, NULL, NULL, &tv);
            if (rc > 0 && FD_ISSET((SOCKET)pfd[i].fd, &rfds)) {
                pfd[i].revents |= POLLIN;
                ready++;
            }
        }
        if (ready || timeout_ms == 0) return ready;
        if (timeout_ms > 0 && (int)(GetTickCount() - start) >= timeout_ms) return 0;
        Sleep(10);
    }
}
static int ds4_fcntl(int fd, int cmd, ...) { (void)fd; (void)cmd; return 0; }
static pid_t ds4_waitpid(pid_t pid, int *status, int options) {
    if (pid <= 0) return -1;
    DWORD wait = WaitForSingleObject((HANDLE)pid, options == WNOHANG ? 0 : INFINITE);
    if (wait == WAIT_TIMEOUT) return 0;
    if (wait != WAIT_OBJECT_0) return -1;
    DWORD code = 0;
    GetExitCodeProcess((HANDLE)pid, &code);
    if (status) *status = (int)code;
    CloseHandle((HANDLE)pid);
    return pid;
}
static int ds4_kill(pid_t pid, int sig) {
    (void)sig;
    return (pid > 0 && TerminateProcess((HANDLE)pid, 1)) ? 0 : -1;
}
static DWORD g_last_spawn_win_pid = 0;
#define dup2 _dup2
#define execl(path, ...) (-1)
#define execlp(path, ...) (-1)
#define execv(path, argv) (-1)
#define open _open
#define _exit(code) ExitProcess((UINT)(code))
#define accept ds4_accept
#define close ds4_close
#define fcntl ds4_fcntl
#define pipe ds4_pipe
#define poll ds4_poll
#define read ds4_read
#define recv ds4_recv
#define send ds4_send
#define socket ds4_socket
#define waitpid ds4_waitpid
#define write ds4_write
#define kill ds4_kill
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>      /* getifaddrs: report the LAN IP for the network toggle */
#include <netdb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <pthread.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>   /* _NSGetExecutablePath: resolve ds4 dir from bundle */
#include <sys/sysctl.h>
#endif

static char *ds4_strdup_local(const char *s) {
    const char *src = s ? s : "";
    size_t n = strlen(src);
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, src, n);
    out[n] = '\0';
    return out;
}

static char *ds4_strndup_local(const char *s, size_t n) {
    const char *src = s ? s : "";
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, src, n);
    out[n] = '\0';
    return out;
}

/* The page is embedded into the binary in base64 at build time
 * (page_data.h, generated by the Makefile from index.html). This way the binary is
 * self-sufficient: no dependency on the file on disk. To iterate in
 * development you can serve from disk with DS4UI_PAGE_FROM_DISK=1. */
#if __has_include("page_data.h")
#  include "page_data.h"          /* defines: static const char PAGE_B64[] */
#  define HAVE_EMBEDDED_PAGE 1
#endif
#if __has_include("loading_data.h")
#  include "loading_data.h"       /* defines: static const char LOADING_B64[] */
#  define HAVE_EMBEDDED_LOADING 1
#endif
#if __has_include("design_annotator_data.h")
#  include "design_annotator_data.h" /* defines: static const char DESIGN_ANNOTATOR_B64[] */
#  define HAVE_EMBEDDED_DESIGN_ANNOTATOR 1
#endif

#define DEFAULT_PORT 5500
/* DS4UI_PAGE_FROM_DISK reads this, relative to the cwd (the repo root). */
#define PAGE_PATH    "web/index.html"
#define LOADING_PATH "web/loading.html"
#define DESIGN_ANNOTATOR_PATH "web/design-annotator.js"
#define MAX_PAGE     (8 * 1024 * 1024)
#define REQ_BUF      65536
#define BODY_MAX     (2 * 1024 * 1024)   /* normal /api JSON body cap; large stores use dedicated paths */
#define IO_TIMEOUT_S 5
#define WEB_HELPER_SEARCH_TIMEOUT_MS 25000
#define WEB_HELPER_VISIT_TIMEOUT_MS 45000
#define AGENT_BUF_CAP (4 * 1024 * 1024)   /* cap of the agent transcript in RAM */
#define TASK_RING_CAP 128
#define TASK_EVENT_RING_CAP 512
#define LOG_RING_CAP 768
#define DS4_REPO_URL "https://github.com/antirez/ds4"
/* The primary managed checkout always follows the pinned upstream main. GLM
 * 5.3 and DeepSeek Vision-Exp (including native image input) live there, so
 * neither model needs a side checkout. */
#define DS4_UPSTREAM_COMMIT "890898cfb437ed256be58ebcf7c58a6dfa8f2f53"
#define DS4_ARCHIVE_URL "https://codeload.github.com/antirez/ds4/tar.gz/" DS4_UPSTREAM_COMMIT

/* Optional Laguna S 2.1 engine checkout. Laguna lives on its own upstream
 * branch and currently requires Metal plus full model residency, so DStudio
 * keeps it side by side with main instead of mixing branch sources. */
#define DS4_LAGUNA_UPSTREAM_COMMIT "448d5695d1c86401a4e9447c440feb983b73e6de"
#define DS4_LAGUNA_ARCHIVE_URL "https://codeload.github.com/antirez/ds4/tar.gz/" DS4_LAGUNA_UPSTREAM_COMMIT
#define DS4_LAGUNA_DIR_NAME "ds4-laguna-s21"
/* Qwen Next is now upstream main. The old directory/files are migration
 * identities only: never reinstall the retired fork or delete its user data. */
#define MODEL_QWEN "gguf/Qwen3.8-Flash-Next-Q4.gguf"
#define MODEL_QWEN_BYTES 177280286720LL
#define MODEL_QWEN_Q2 "gguf/Qwen3.8-Flash-Next-Q2.gguf"
#define MODEL_QWEN_Q2_BYTES 147207127040LL
/* The local Qwen checkpoints run on the bundled llama.cpp engine. Keep the
 * tested quants explicit. */
#define MODEL_QWEN35 "gguf/Qwen3.6-35B-A3B-UD-Q6_K_XL.gguf"
#define MODEL_QWEN35_BYTES 31843777504LL
/* Bundled ggml-org/llama.cpp (tag b11836): DStudio builds llama-server from
 * src/engines/llama.cpp to serve the local Qwen checkpoints. */
#define LLAMA_UPSTREAM_COMMIT "f5027fb21307eb264aed483242603d68c87b0fe3"
#define LLAMA_ARCHIVE_URL "https://codeload.github.com/ggml-org/llama.cpp/tar.gz/" LLAMA_UPSTREAM_COMMIT
#define LLAMA_DIR_NAME "llama.cpp"
/* The bundled MLX runtime is installed from verified wheels in
 * src/engines/mlx, not built from an archive. These are the upstream
 * revisions those wheels were released from (mlx-lm 0.32.2, mlx 0.32.4),
 * as recorded in that manifest; they are exported for release admission. */
#define MLX_LM_UPSTREAM_COMMIT "93e6d4a6447b3080861985947f0820e76fcb957d"
#define MLX_LM_ARCHIVE_URL "https://codeload.github.com/ml-explore/mlx-lm/tar.gz/" MLX_LM_UPSTREAM_COMMIT
#define MLX_UPSTREAM_COMMIT "36969c094354086e15d2a327a9c50feb20b9cf11"
#define MODEL_QWEN27 "gguf/Qwen3.8-27B-UD-Q6_K_XL.gguf"
/* Qwen3.6 MoE for the bundled MLX runtime: a directory of safetensors
 * (mlx-community/Qwen3.6-35B-A3B-mxfp8), not a GGUF file. */
#define MODEL_QWEN36_MLX "mlx/Qwen3.6-35B-A3B-mxfp8"
/* The pinned revision's 20 files (scripts/qwen-variants.json). */
#define MODEL_QWEN36_MLX_BYTES 36665809057LL
#define MODEL_QWEN27_VISION "gguf/Qwen3.8-27B-mmproj-F16.gguf"
#define MODEL_QWEN27_BYTES 25299061664LL
#define MODEL_QWEN27_VISION_BYTES 927607488LL

#include "harness/design/design_system_catalog.h"

#define MODEL_STD "gguf/DeepSeek-V4-Flash-IQ2XXS-w2Q2K-AProjQ8-SExpQ8-OutQ8-chat-v2-imatrix-0731.gguf"
/* Model variants the UI can pick: flash = the official chat-tuned Flash IQ2XXS,
 * pro = the official V4-Pro IQ2XXS. */
#define MODEL_FLASH MODEL_STD
#define MODEL_DS41_Q2 "gguf/DeepSeek-V4.1-Flash-Q2.gguf"
#define MODEL_DS41_Q2_BYTES 365713686528LL
#define MODEL_DS41_Q4 "gguf/DeepSeek-V4.1-Flash-Q4.gguf"
#define MODEL_DS41_Q4_BYTES 518596067328LL
#define MODEL_DS41_VISION "gguf/DeepSeek-V4.1-Flash-Vision.gguf"
#define MODEL_DS41_VISION_BYTES 970555552LL
/* The 1017 checkpoint: antirez's official Q2 (what upstream ds4 5379c1c's
 * ds41f-q2 now downloads) and the community 1017 vision sidecar (antirez has
 * none). Both carry source revision 1bae0e10 and pair only with each other;
 * the original V4.1 files (MODEL_DS41_Q2/Q4) keep MODEL_DS41_VISION. Repository,
 * revision, size and SHA-256 are pinned in scripts/download-ds41-1017.sh. */
#define MODEL_DS41_1017_Q2 "gguf/DeepSeek-V4.1-Flash-1017-IQ2_XXS-Q2_K-imatrix.gguf"
#define MODEL_DS41_1017_Q2_BYTES 365713686528LL
#define MODEL_DS41_1017_VISION "gguf/DeepSeek-V4.1-Flash-1017-Vision.gguf"
#define MODEL_DS41_1017_VISION_BYTES 970555552LL
#define MODEL_PRO   "gguf/DeepSeek-V4-Pro-IQ2XXS-w2Q2K-AProjQ8-SExpQ8-OutQ8-Instruct-imatrix-0813.gguf"
#define MODEL_LAGUNA "gguf/laguna-s-2.1-Q4_K_M.gguf"
#define MODEL_GLM53_Q2 "gguf/GLM-5.3-Flash-Q2.gguf"
#define MODEL_GLM53_Q2_EXPECTED_BYTES 96505816384LL
#define MODEL_GLM53_VISION "gguf/GLM-5.3-Flash-Vision-Encoder.gguf"
#define MODEL_GLM53_VISION_EXPECTED_BYTES 1127280960LL
#define MODEL_GLM53_VISION_SHA256 "ae23e14c6979e889051b2e4a39351abcdafb161e18e606fae4d8c40095a4bf3a"
#define MODEL_DSVISION_Q2 "gguf/DeepSeek-V4-Flash-Vision-Exp-IQ2XXS-w2Q2K-AProjQ8-SExpQ8-OutQ8.gguf"
#define MODEL_DSVISION_Q2_EXPECTED_BYTES 86720111776LL
#define MODEL_DSVISION_Q2_Q4 "gguf/DeepSeek-V4-Flash-Vision-Exp-Layers37-42Q4KExperts-OtherExpertLayersIQ2XXSGateUp-Q2KDown-AProjQ8-SExpQ8-OutQ8.gguf"
#define MODEL_DSVISION_Q2_Q4_EXPECTED_BYTES 97591747744LL
#define MODEL_DSVISION_MXFP4 "gguf/DeepSeek-V4-Flash-Vision-Exp-MXFP4Experts-F16HC-F16Compressor-F16Indexer-Q8Attn-Q8Shared-Q8Out.gguf"
#define MODEL_DSVISION_MXFP4_EXPECTED_BYTES 155976459136LL
#define MODEL_DSVISION_ENCODER "gguf/DeepSeek-V4-Flash-Vision-Encoder.gguf"
#define MODEL_DSVISION_ENCODER_EXPECTED_BYTES 932857760LL
#define MODEL_DSVISION_ENCODER_SHA256 "00cd4d81a435364967400a95c42703343e11da6b6f18c5143fe76e1d94d5035f"
#define MODEL_DSVISION_DSPARK "gguf/DeepSeek-V4-Flash-Vision-Exp-DSpark-support.gguf"
#define MODEL_DSVISION_DSPARK_EXPECTED_BYTES 5989114528LL
#define MODEL_DSVISION_DSPARK_SHA256 "0807a67fd9ce5874bfc60d8d2461f50e11657e3dd94913d3473f85aa679bc877"
#define MODEL_DSPARK_UPSTREAM "gguf/DeepSeek-V4-Flash-DSpark-support-0731.gguf"
#define MODEL_DSPARK_EXPECTED_BYTES 5989114272LL
#define MODEL_PRO_EXPECTED_BYTES 430000000000LL  /* ~430 GB (pro-q2-imatrix), for the % */

enum { ENGINE_NONE = 0, ENGINE_SERVER, ENGINE_AGENT, ENGINE_COWORK, ENGINE_DESIGN };
enum { SSD_STREAMING_OFF = 0, SSD_STREAMING_ON = 1, SSD_STREAMING_AUTO = 2 };

/* The piped modes (agent, cowork and design) share transcript and protocol
 * (+DWARFSTAR_WAITING, \x1e events): same send/poll endpoints. */
#define MODE_IS_PIPED(m) ((m) == ENGINE_AGENT || (m) == ENGINE_COWORK || (m) == ENGINE_DESIGN)

typedef struct {
    int port;         /* server: HTTP port. default 28000 */
    int ctx;          /* default 262144 */
    int power;        /* 1..100, default 100 */
    int kv_space_mb;  /* server: default 24576 */
    int kv_min_tok;   /* server: default 128 */
    int think;        /* agent/design: 0 nothink, 1 think (high), 2 think-max. default 1 */
    int design_think_tokens; /* design reasoning cap per tool round; 0 = unlimited */
    int ssd_streaming;/* 0 off, 1 force on, 2 auto. */
    char image_preset[8]; /* cold launch config only; inherited by a Design session */
} engine_cfg;

typedef struct {
    char base_url[1024];
    char model[128];
    char api_key[256];
} remote_start_cfg;

/* A launch worker prepares this private payload. Only the HTTP owner may
 * consume it after validating the candidate and the executable's identity. */
typedef struct {
    int server_pld;
    char *skill_sys;
    const char *runtime_dir; /* borrowed from the owned llama.cpp launch candidate */
} launch_prepared;
static int launch_preparation_busy(void);
static void launch_preparation_tick(void);
static void launch_preparation_shutdown(void);
static int launch_prepare_cli(int argc, char **argv);
static int setup_install_engine(const char *engine, const char *root,
                                char *target, size_t targetsz, int *downloaded,
                                char *err, size_t errsz);
static int resident_running(void);
static int resident_ready(void);
static int resident_vision_ready(void);
static void resident_request_stop(const char *reason);
static void resident_tick(void);
static void resident_shutdown(void);
static int resident_endpoint(char *url, size_t cap);
static void resident_bind_frontend(pid_t pid);
static unsigned long long resident_rpc_owner(pid_t *pid, char *url, size_t cap, const char **model_id);
static int resident_rpc_current(pid_t pid, unsigned long long generation);
static const char *resident_served_model(void);
/* dstudio_kv_snapshot.c: disk snapshots of the owned llama-server slot. */
static int kvs_slot_dir_prepare(char *out, size_t cap);
static void kvs_args_identity(char **args, char out[65]);
static void kvs_runtime_line(const char *line, int is_err);
static void kvs_turn_end(int interrupted);
static void kvs_turn_failed(void);
static int kvs_hold_model_request(void);
static void kvs_completion_admitted(int relayed);
static void kvs_completion_final(const char *frame);
static void kvs_delete_session(int mode, const char *session);
static void kvs_wipe(void);
static int g_launch_adopt = 0;
static char g_launch_executable[DSTUDIO_PATH_MAX];
static volatile sig_atomic_t g_launch_worker_cancel = 0;

static const engine_cfg ENGINE_DEFAULTS = {
    28000, 65536, 90, 24576, 128, 1, 0, SSD_STREAMING_OFF, "max"
};

/* The engine port this host owns: DS4UI_ENGINE_PORT for an isolated host (a
 * test host beside another DStudio), otherwise the shared default. The /v1
 * relay, launches that name no port (the page never does), external-engine
 * detection, the port a forced launch frees and the doctor must all use it.
 * When only the relay honoured the override, an isolated host attached to,
 * was blocked by or (forced) stopped whatever engine listened on 28000, and an
 * engine its page started listened on 28000 while the relay sent requests to
 * the isolated port. */
static int engine_port_default(void) {
    const char *env = getenv("DS4UI_ENGINE_PORT");
    if (env && env[0]) {
        char *end = NULL;
        long port = strtol(env, &end, 10);
        if (end && !*end && port >= 1024 && port <= 65535) return (int)port;
    }
    return ENGINE_DEFAULTS.port;
}

/* ---- global engine state ---- */
static int       g_mode = ENGINE_NONE;
static pid_t     g_child = -1;
static int       g_child_stop_requested = 0;
static long long g_child_stop_deadline = 0;
/* An external harness (pi, opencode) runs as the Agent runtime through the
 * DStudio bridge. It leads its own process group so Stop/escalation also reach
 * the harness and any ds4-server it started; SIGINT (one turn) stays per-pid. */
static char      g_harness[16] = "";
static int       g_child_group = 0;
static int harness_root_dir(const char *engine_dir, char *out, size_t cap);    /* dstudio_harness.c */
static int harness_bridge_path(const char *engine_dir, char *out, size_t cap);
static int       g_external_server = 0; /* compatible or still-starting ds4-server reused, never owned/stopped by DStudio */
static engine_cfg g_cfg;
static char      g_ds4_dir[1024] = "ds4";
static int       g_ds4_dir_explicit = 0;  /* CLI path: do not override with ./ds4 discovery */
static char      g_web_dir[1024] = "";       /* this DStudio checkout (holds extension/) */
static char      g_workdir[1024] = "";       /* agent: --chdir; design: --workspace */
static char      g_remote_base_url[1024] = ""; /* LAN client: local agent/design, remote model */
static char      g_remote_api_key[256] = "";   /* cloud backend (e.g. DeepSeek API): Bearer key, held launcher-side only */
static char      g_remote_model[128] = "";
static char      g_design_dir[1024] = "";    /* last design workspace: the preview
                                                stays servable even after stop */
static int       g_ssd_streaming_effective = 0;
static char      g_ssd_streaming_reason[192] = "not launched";
static int       g_metal_hotlist_seed = 0; /* 1 = upstream Metal expert hotlist seed (experimental) */
static int       g_dspark_enabled = 0;     /* 1 = DSpark speculative decoding on local Flash models */

static int  g_in_fd  = -1;   /* agent stdin (write) */
static int  g_out_fd = -1;   /* child stdout (read)  */
static int  g_err_fd = -1;   /* child stderr (read)  */

/* Local client state (chat history). An opaque JSON blob the page reads/merges/
 * writes; persisted to disk. rev bumps on every write → browser tabs poll it
 * cheaply to spot changes. Non-loopback LAN clients are not allowed to reach
 * this store; only the explicit /remote share is public. */
static char  *g_store = NULL;
static size_t g_store_len = 0;
static long   g_store_rev = 0;

/* LAN client mirrors: clients keep their own local stores, but publish snapshots
 * here so the host can inspect their chats. GET is host-local; LAN clients only
 * get POST access to write their own snapshot. */
typedef struct lan_client_snapshot {
    char id[128];
    char name[160];
    char *json;
    size_t json_len;
    long updated_ms;
    long touched_rev;   /* g_lan_clients_rev at its last publish: eviction order */
    unsigned long long admission; /* whole snapshot generation, including resumed transfers */
    struct lan_client_snapshot *next;
} lan_client_snapshot;
static lan_client_snapshot *g_lan_clients = NULL;
static long g_lan_clients_rev = 0;

/* /remote share: one chat intentionally exposed to LAN clients. It is separate
 * from the local workspace, sidebar, settings and full conversation store. */
static int    g_remote_enabled = 0;
static char  *g_remote_chat = NULL;      /* raw JSON chat snapshot */
static size_t g_remote_chat_len = 0;
static long   g_remote_rev = 0;

/* loading progress */
static int  g_load_pct = 0;
static char g_stage[96] = "";
static int  g_ready = 0;
static int  g_agent_working = 0;   /* true between send and the next WAITING */
/* Session maintenance commands (/list, /save, /switch, /del, /new) use the
 * same pipe and WAITING marker as a model turn, but they are not user-visible
 * generation. Expose that distinction so the UI can keep the transcript and
 * composer stable while a background session refresh completes. */
static int  g_agent_session_working = 0;
static int  g_interrupt_pending = 0; /* SIGINT sent; wait for WAITING or child exit */
static int  g_active_turn_compacting = 0;

/* agent transcript (absolute offsets, with a base that advances if truncated) */
static char  *g_abuf = NULL;
static size_t g_alen = 0;          /* absolute offset = total bytes seen */
static size_t g_abase = 0;         /* absolute offset of the first byte in g_abuf */
static size_t g_acap = 0;

static char g_line_out[512];       /* line accumulator for milestone parsing (stdout) */
static size_t g_line_out_len = 0;
static char g_line_err[512];
static size_t g_line_err_len = 0;
static char g_last_engine_line[256] = ""; /* last substantive line the engine printed (any stream) */
static char g_engine_err[256] = "";       /* why the engine last died, surfaced to the UI; "" = none */

/* Task Graph's native Agent executor is defined later in this single
 * translation unit.  The stream hook lets its watchdog observe structured
 * tool events without changing the ds4-agent wire protocol. */
static void dtg_watchdog_observe_event_line(const char *line);
static void dtg_agent_owner_release_if_terminal(void);
static int display_prompt_is_guided_analysis(const char *display);
static const char *agent_turn_think_preflight(char *err, size_t errsz);
static int dtg_agent_submit_for_graph(const char *title, const char *prompt,
                                      const char *display_prompt,
                                      unsigned long long *task_id,
                                      size_t *transcript_from,
                                      char *err, size_t errsz);

/* connect-src widened to http/https: with bind on the LAN the page, loaded
 * from another host, must be able to contact ds4-server on the server IP (no
 * longer just loopback). img-src also allows remote favicons for cited web
 * sources and session-owned blob previews for image attachments. default-src
 * stays 'none'; blob scripts and foreign frames remain disallowed. */
static const char SEC_HEADERS[] =
    "Connection: close\r\n"
    "Cache-Control: no-store\r\n"
    "X-Content-Type-Options: nosniff\r\n"
    "Referrer-Policy: no-referrer\r\n"
    "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; "
    "script-src 'unsafe-inline'; img-src data: blob: http: https:; connect-src http: https:; "
    "frame-src 'self'\r\n";

/* Headers for design files served in preview iframes. The preview must behave
 * like the bundled template site, so relative assets and common HTTPS-hosted
 * fonts/CSS/script CDNs used by the original examples are allowed. */
static const char DESIGN_HEADERS[] =
    "Connection: close\r\n"
    "Cache-Control: no-store\r\n"
    "X-Content-Type-Options: nosniff\r\n"
    "Referrer-Policy: no-referrer\r\n"
    "Content-Security-Policy: default-src 'none'; style-src 'self' 'unsafe-inline' https:; "
    "script-src 'self' 'unsafe-inline' https:; img-src 'self' data: blob: https: http:; "
    "font-src 'self' data: https:; connect-src 'self' https: http:; media-src 'self' https: data: blob:\r\n";

/* Bind address of the HTTP listener. Default 127.0.0.1 (localhost only): LAN is
 * OFF by default. The user enables it from Settings (POST /api/lan {enable}),
 * which rebinds the listener to 0.0.0.0 live; DS4UI_HOST overrides the boot host. */
static char g_bind_host[64] = "127.0.0.1";
static int  g_srv_fd = -1;     /* HTTP listen socket (rebindable for the LAN toggle) */
static int  g_http_port = 5500;
static int  g_reply_cors = 0;
/* The caller's Origin when cors_origin_allowed() accepts it, else "": the only
 * value ever granted in Access-Control-Allow-Origin. Per request. */
static char g_cors_origin[256];
/* Set per request by handle_connection: a paired LAN device's token admitted
 * this request (dstudio_lan_cowork.c). */
static int g_request_lan_cowork = 0;
/* Set by the windowed launcher (app.cc) BEFORE forking the server: a pre-picked FREE port,
 * so if 5500 is squatted (e.g. a leftover dev server) DStudio opens on the next free
 * port instead of a blank window. 0 = not forced (CLI/headless uses the argv/default port). */
int ds4ui_forced_port = 0;

/* ==================== basic I/O ==================== */

static int send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* CORS response headers for the current request's accepted Origin, or "". */
static const char *cors_headers(void) {
    static char out[512];
    if (!g_cors_origin[0]) return "";
    snprintf(out, sizeof out,
             "Access-Control-Allow-Origin: %s\r\n"
             "Vary: Origin\r\n"
             "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
             "Access-Control-Allow-Headers: Content-Type, Accept, X-Requested-With\r\n", g_cors_origin);
    return out;
}

static void send_response_hdrs(int fd, const char *status, const char *ctype,
                               const char *body, size_t blen, int head_only,
                               const char *extra_headers) {
    char hdr[2048];
    int add_cors = g_reply_cors && !(extra_headers && strstr(extra_headers, "Access-Control-Allow-Origin:"));
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s%s\r\n",
                     status, ctype, blen, extra_headers ? extra_headers : "",
                     add_cors ? cors_headers() : "");
    if (n < 0 || (size_t)n >= sizeof hdr) return;
    if (send_all(fd, hdr, (size_t)n) < 0) return;
    if (!head_only && blen > 0) send_all(fd, body, blen);
}

static void send_response(int fd, const char *status, const char *ctype,
                          const char *body, size_t blen, int head_only) {
    send_response_hdrs(fd, status, ctype, body, blen, head_only, SEC_HEADERS);
}

static void send_text(int fd, const char *status, const char *body, int head_only) {
    send_response(fd, status, "text/plain; charset=utf-8", body, strlen(body), head_only);
}

static void send_redirect(int fd, const char *location, int head_only) {
    char extra[1024];
    int n = snprintf(extra, sizeof extra, "Location: %s\r\n%s", location, SEC_HEADERS);
    if (n < 0 || (size_t)n >= sizeof extra) {
        send_text(fd, "500 Internal Server Error", "redirect header too large\n", head_only);
        return;
    }
    send_response_hdrs(fd, "302 Found", "text/plain; charset=utf-8", "", 0, head_only, extra);
}

/* Host-internal JSON response capture. The orchestrator reuses the existing
 * HTTP validation/persistence handlers synchronously without a socket; only
 * the single HTTP owner thread sets this around a call. */
static char  *g_json_capture_buf = NULL;
static size_t g_json_capture_len = 0, g_json_capture_cap = 0;
static int    g_json_capture_on = 0, g_json_capture_status = 0;
static void json_capture_begin(void) {
    g_json_capture_on = 1;
    g_json_capture_len = 0;
    g_json_capture_status = 0;
    if (g_json_capture_buf) g_json_capture_buf[0] = '\0';
}
static const char *json_capture_end(int *status) {
    g_json_capture_on = 0;
    if (status) *status = g_json_capture_status;
    return g_json_capture_buf ? g_json_capture_buf : "";
}
static void send_json(int fd, const char *status, const char *body) {
    if (g_json_capture_on) {
        size_t n = strlen(body ? body : "");
        if (n + 1 > g_json_capture_cap) {
            size_t cap = g_json_capture_cap ? g_json_capture_cap * 2 : 8192;
            while (cap < n + 1) cap *= 2;
            char *grown = realloc(g_json_capture_buf, cap);
            if (!grown) { g_json_capture_status = 500; return; }
            g_json_capture_buf = grown; g_json_capture_cap = cap;
        }
        if (n) memcpy(g_json_capture_buf, body, n);
        g_json_capture_buf[n] = '\0';
        g_json_capture_len = n;
        sscanf(status ? status : "", "%d", &g_json_capture_status);
        return;
    }
    send_response(fd, status, "application/json; charset=utf-8", body, strlen(body), 0);
}

static void send_json_cors(int fd, const char *status, const char *body) {
    send_response_hdrs(fd, status, "application/json; charset=utf-8", body, strlen(body), 0,
                       cors_headers());
}

static int ascii_eq_ci(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
    if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
    return a == b;
}

static int ascii_str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *b && ascii_eq_ci(*a, *b)) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

static int mem_contains_ci(const char *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (!hay || !needle || nlen == 0 || hlen < nlen) return 0;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t j = 0;
        while (j < nlen && ascii_eq_ci(hay[i + j], needle[j])) j++;
        if (j == nlen) return 1;
    }
    return 0;
}

static const char *mem_find_ci(const char *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (!hay || !needle || nlen == 0 || hlen < nlen) return NULL;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t j = 0;
        while (j < nlen && ascii_eq_ci(hay[i + j], needle[j])) j++;
        if (j == nlen) return hay + i;
    }
    return NULL;
}

/* An abandoned model request needs an unambiguous TCP reset: a plain FIN is
 * also a legal SHUT_WR by a client still waiting for its response. Arm this
 * before upload so killing an owned relay/worker cancels silent native work;
 * disarm only after a complete response. No additional control job or retry. */
static int model_socket_abort_on_close(int fd, int enabled) {
    struct linger state = {enabled != 0, 0};
#ifdef _WIN32
    return setsockopt((SOCKET)(intptr_t)fd, SOL_SOCKET, SO_LINGER,
                      (const char *)&state, sizeof state) == 0;
#else
    return setsockopt(fd, SOL_SOCKET, SO_LINGER, &state, sizeof state) == 0;
#endif
}

/* A silent prefill is still a live request. Wait for engine bytes and watch
 * the requesting connection, rather than turning a socket idle timeout into
 * an inference deadline. This runs only in the existing relay process. */
static ssize_t relay_engine_read(int client_fd, int engine_fd, void *buf, size_t cap) {
    struct pollfd peers[2] = {{engine_fd, POLLIN, 0}, {client_fd, POLLIN, 0}};
    for (;;) {
        int ready = poll(peers, 2, 1000);
        if (ready < 0) { if (errno == EINTR) continue; return -1; }
        if (!ready) continue;
        if (peers[1].revents & (POLLHUP | POLLERR | POLLNVAL)) return -1;
        if (peers[1].revents & POLLIN) {
            char byte;
            ssize_t n = recv(client_fd, &byte, 1, MSG_PEEK);
            if (n == 0) return -1;
            if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
            /* A pipelined request is outside this Connection: close relay.
             * Do not consume its bytes or spin on a perpetually readable fd. */
            if (n > 0) peers[1].events = 0;
        }
        if (peers[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(engine_fd, buf, cap);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return n;
        }
        if (peers[0].revents & (POLLERR | POLLNVAL)) return -1;
    }
}

static void relay_engine_response(int client_fd, int engine_fd, int cors) {
    if (!model_socket_abort_on_close(engine_fd, 1)) return;
    char head[65536];
    size_t got = 0;
    int sent_head = 0;
    while (got < sizeof head - 1) {
        ssize_t n = relay_engine_read(client_fd, engine_fd, head + got, sizeof head - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
        head[got] = '\0';
        char *end = strstr(head, "\r\n\r\n");
        if (!end) continue;
        size_t hlen = (size_t)(end - head);
        if (send_all(client_fd, head, hlen) != 0) return;
        if (cors && g_cors_origin[0] && !mem_contains_ci(head, hlen, "\r\nAccess-Control-Allow-Origin:")) {
            /* cors_headers() lines end in CRLF; the engine head does not. */
            const char *h = cors_headers();
            size_t hl = strlen(h);
            if (send_all(client_fd, "\r\n", 2) != 0 || send_all(client_fd, h, hl - 2) != 0) return;
        }
        if (send_all(client_fd, "\r\n\r\n", 4) != 0) return;
        size_t body = hlen + 4;
        if (got > body && send_all(client_fd, head + body, got - body) != 0) return;
        sent_head = 1;
        break;
    }
    if (!sent_head && got > 0) {
        if (send_all(client_fd, head, got) != 0) return;
    }
    char buf[16384];
    ssize_t n;
    while ((n = relay_engine_read(client_fd, engine_fd, buf, sizeof buf)) > 0) {
        if (send_all(client_fd, buf, (size_t)n) != 0) return;
    }
    if (n == 0) (void)model_socket_abort_on_close(engine_fd, 0);
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static char *read_html_disk(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > MAX_PAGE) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static char *read_page_disk(size_t *out_len) {
    return read_html_disk(PAGE_PATH, out_len);
}

static char *read_loading_disk(size_t *out_len) {
    return read_html_disk(LOADING_PATH, out_len);
}

static char *read_design_annotator_disk(size_t *out_len) {
    return read_html_disk(DESIGN_ANNOTATOR_PATH, out_len);
}

#if defined(HAVE_EMBEDDED_PAGE) || defined(HAVE_EMBEDDED_LOADING) || defined(HAVE_EMBEDDED_DESIGN_ANNOTATOR) || !defined(_WIN32)
/* Decodes base64 → malloc'd buffer. Ignores spaces/newlines. Returns
 * NULL on malformed input. Table: value+1 for valid characters, 0 = not
 * valid (so 'A'→1 is distinguished from the default zeroed entries).
 * Used for the embedded page and by /api/agent/attach-image (non-Windows). */
static char *base64_decode(const char *in, size_t *out_len) {
    static const unsigned char T[256] = {
        ['A']=1,['B']=2,['C']=3,['D']=4,['E']=5,['F']=6,['G']=7,['H']=8,
        ['I']=9,['J']=10,['K']=11,['L']=12,['M']=13,['N']=14,['O']=15,['P']=16,
        ['Q']=17,['R']=18,['S']=19,['T']=20,['U']=21,['V']=22,['W']=23,['X']=24,
        ['Y']=25,['Z']=26,['a']=27,['b']=28,['c']=29,['d']=30,['e']=31,['f']=32,
        ['g']=33,['h']=34,['i']=35,['j']=36,['k']=37,['l']=38,['m']=39,['n']=40,
        ['o']=41,['p']=42,['q']=43,['r']=44,['s']=45,['t']=46,['u']=47,['v']=48,
        ['w']=49,['x']=50,['y']=51,['z']=52,['0']=53,['1']=54,['2']=55,['3']=56,
        ['4']=57,['5']=58,['6']=59,['7']=60,['8']=61,['9']=62,['+']=63,['/']=64,
    };
    size_t inlen = strlen(in);
    char *out = malloc(inlen / 4 * 3 + 4);
    if (!out) return NULL;
    size_t o = 0;
    unsigned int acc = 0; int nbits = 0;  /* unsigned: the <<6 accumulator must not overflow a signed int (UB) */
    for (size_t i = 0; i < inlen; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '=') break;
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        unsigned char t = T[c];
        if (t == 0) { free(out); return NULL; }   /* non base64 character */
        acc = (acc << 6) | (t - 1);
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            out[o++] = (char)((acc >> nbits) & 0xFF);
        }
    }
    *out_len = o;
    return out;
}
#endif

/* Serves the embedded page (default) or, with DS4UI_PAGE_FROM_DISK, the
 * index.html file on disk (handy in development). */
static char *read_page(size_t *out_len) {
#ifdef HAVE_EMBEDDED_PAGE
    if (!getenv("DS4UI_PAGE_FROM_DISK")) {
        return base64_decode(PAGE_B64, out_len);
    }
    char *disk = read_page_disk(out_len);
    if (disk) return disk;
    return base64_decode(PAGE_B64, out_len);
#else
    return read_page_disk(out_len);
#endif
}

static char *read_loading_page(size_t *out_len) {
#ifdef HAVE_EMBEDDED_LOADING
    if (!getenv("DS4UI_PAGE_FROM_DISK")) {
        return base64_decode(LOADING_B64, out_len);
    }
    char *disk = read_loading_disk(out_len);
    if (disk) return disk;
    return base64_decode(LOADING_B64, out_len);
#else
    return read_loading_disk(out_len);
#endif
}

static char *read_design_annotator(size_t *out_len) {
#ifdef HAVE_EMBEDDED_DESIGN_ANNOTATOR
    if (!getenv("DS4UI_PAGE_FROM_DISK")) {
        return base64_decode(DESIGN_ANNOTATOR_B64, out_len);
    }
    char *disk = read_design_annotator_disk(out_len);
    if (disk) return disk;
    return base64_decode(DESIGN_ANNOTATOR_B64, out_len);
#else
    return read_design_annotator_disk(out_len);
#endif
}

static void sanitize(char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 32 || c > 126) *s = '?';
    }
}

/* ==================== minimal JSON ==================== */

/* Extracts "key":"value" with basic escape decoding. 1 if found. */
static int json_get_string(const char *body, const char *key, char *out, size_t outsz) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            switch (e) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case '"': c = '"';  break;
                case '\\': c = '\\'; break;
                case '/': c = '/';  break;
                case 'u': {
                    /* \uXXXX: only basic BMP; not critical for prompts */
                    if (p[0] && p[1] && p[2] && p[3]) {
                        char hx[5] = { p[0], p[1], p[2], p[3], 0 };
                        long v = strtol(hx, NULL, 16);
                        p += 4;
                        if (v < 0x80) c = (char)v;
                        else { /* 2-byte UTF-8 encoding for U+0080..U+07FF, otherwise '?' */
                            if (v < 0x800 && o + 2 < outsz) {
                                out[o++] = (char)(0xC0 | (v >> 6));
                                c = (char)(0x80 | (v & 0x3F));
                            } else c = '?';
                        }
                    } else c = '?';
                    break;
                }
                default: c = e; break;
            }
        }
        if (o + 1 < outsz) out[o++] = c;
        else break;
    }
    out[o] = '\0';
    return 1;
}

/* Integer "key": N with range. 1 found+valid, 0 absent, -1 invalid. */
static int json_get_int(const char *body, const char *key, long lo, long hi, long *out) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p || v < lo || v > hi) return -1;
    *out = v;
    return 1;
}

/* "key":true → 1, "key":false / absent → 0. Tolerant (no validation). */
static int json_get_bool(const char *body, const char *key) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    return strncmp(p, "true", 4) == 0;
}

/* Legacy "model" field: absent or "standard" is valid. Modified-weight
 * variants such as "uncensored" are no longer offered and are rejected. */
static int json_model_valid(const char *body) {
    const char *p = strstr(body, "\"model\"");
    if (!p) return 1;
    p += 7;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    return !strncmp(p, "\"standard\"", 10);
}

/* Appends src to out as a JSON-escaped string. Returns bytes written. */
static size_t json_escape_into(char *out, size_t outsz, const char *src, size_t n) {
    size_t o = 0;
    for (size_t i = 0; i < n && o + 7 < outsz; i++) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
            case '"':  out[o++]='\\'; out[o++]='"';  break;
            case '\\': out[o++]='\\'; out[o++]='\\'; break;
            case '\n': out[o++]='\\'; out[o++]='n';  break;
            case '\r': out[o++]='\\'; out[o++]='r';  break;
            case '\t': out[o++]='\\'; out[o++]='t';  break;
            default:
                if (c < 0x20) o += (size_t)snprintf(out + o, outsz - o, "\\u%04x", c);
                else out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return o;
}

typedef struct {
    char *ptr;
    size_t len;
    size_t cap;
} json_dyn_buf;

static int json_dyn_reserve(json_dyn_buf *b, size_t add) {
    size_t need = b->len + add + 1;
    if (need <= b->cap) return 1;
    size_t nc = b->cap ? b->cap * 2 : 8192;
    while (nc < need) nc *= 2;
    char *np = realloc(b->ptr, nc);
    if (!np) return 0;
    b->ptr = np;
    b->cap = nc;
    return 1;
}

static int json_dyn_putn(json_dyn_buf *b, const char *s, size_t n) {
    if (!json_dyn_reserve(b, n)) return 0;
    memcpy(b->ptr + b->len, s, n);
    b->len += n;
    b->ptr[b->len] = '\0';
    return 1;
}

static int json_dyn_puts(json_dyn_buf *b, const char *s) {
    return json_dyn_putn(b, s, strlen(s));
}

static int json_dyn_printf(json_dyn_buf *b, const char *fmt, ...) {
    va_list ap, aq;
    va_start(ap, fmt);
    va_copy(aq, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || !json_dyn_reserve(b, (size_t)n)) {
        va_end(aq);
        return 0;
    }
    vsnprintf(b->ptr + b->len, b->cap - b->len, fmt, aq);
    va_end(aq);
    b->len += (size_t)n;
    return 1;
}

static int json_dyn_put_escaped(json_dyn_buf *b, const char *s) {
    if (!json_dyn_puts(b, "\"")) return 0;
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        char tmp[8];
        switch (c) {
            case '"':  if (!json_dyn_puts(b, "\\\"")) return 0; break;
            case '\\': if (!json_dyn_puts(b, "\\\\")) return 0; break;
            case '\n': if (!json_dyn_puts(b, "\\n")) return 0; break;
            case '\r': if (!json_dyn_puts(b, "\\r")) return 0; break;
            case '\t': if (!json_dyn_puts(b, "\\t")) return 0; break;
            default:
                if (c < 0x20) {
                    snprintf(tmp, sizeof tmp, "\\u%04x", c);
                    if (!json_dyn_puts(b, tmp)) return 0;
                } else if (!json_dyn_putn(b, (const char *)&c, 1)) {
                    return 0;
                }
        }
    }
    return json_dyn_puts(b, "\"");
}

/* ==================== observability: tasks + logs ==================== */

static void cstr_copy(char *dst, size_t dstsz, const char *src);
static void reap_child(void);
static int lan_status(char *addr, size_t addrsz);

typedef struct {
    unsigned long long seq;
    unsigned long long task_id;
    long long ts_ms;
    char type[32];
    char message[512];
} dstudio_task_event;

typedef struct {
    unsigned long long id;
    unsigned long long seq;
    long long created_ms;
    long long updated_ms;
    long long completed_ms;
    char kind[32];
    char target[32];
    char status[20];
    char title[160];
    int mode;
    char workdir[1024];
    int pid;
    int cancelable;
    char error[512];
    char detail[1024];
} dstudio_task;

typedef struct {
    unsigned long long seq;
    long long ts_ms;
    unsigned long long task_id;
    char level[12];
    char component[48];
    char message[768];
} dstudio_log_entry;

static dstudio_task g_tasks[TASK_RING_CAP];
static int g_task_next_slot = 0;
static int g_task_count = 0;
static unsigned long long g_task_next_id = 1;
static unsigned long long g_task_seq = 0;
static dstudio_task_event g_task_events[TASK_EVENT_RING_CAP];
static int g_task_event_next_slot = 0;
static int g_task_event_count = 0;

static dstudio_log_entry g_logs[LOG_RING_CAP];
static int g_log_next_slot = 0;
static int g_log_count = 0;
static unsigned long long g_log_seq = 0;

static unsigned long long g_active_launch_task = 0;
static int g_active_launch_mode = ENGINE_NONE;
static unsigned long long g_active_turn_task = 0;
static unsigned long long g_active_download_task = 0;
static unsigned long long g_active_setup_task = 0;


static long long dstudio_now_ms(void) {
#ifdef _WIN32
    FILETIME ft;
    ULARGE_INTEGER u;
    GetSystemTimeAsFileTime(&ft);
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)((u.QuadPart - 116444736000000000ULL) / 10000ULL);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + (long long)(tv.tv_usec / 1000);
#endif
}

static const char *task_mode_name(int m) {
    return m == ENGINE_SERVER ? "server" :
           m == ENGINE_AGENT ? "agent" :
           m == ENGINE_COWORK ? "cowork" :
           m == ENGINE_DESIGN ? "design" : "none";
}

static dstudio_task *task_find(unsigned long long id) {
    if (!id) return NULL;
    for (int i = 0; i < g_task_count; i++)
        if (g_tasks[i].id == id) return &g_tasks[i];
    return NULL;
}

static int task_status_terminal(const char *status) {
    return !strcmp(status, "completed") || !strcmp(status, "failed") ||
           !strcmp(status, "canceled") || !strcmp(status, "incomplete");
}

static void task_add_event(unsigned long long task_id, const char *type, const char *message) {
    if (!task_id) return;
    int slot = g_task_event_next_slot;
    g_task_event_next_slot = (g_task_event_next_slot + 1) % TASK_EVENT_RING_CAP;
    if (g_task_event_count < TASK_EVENT_RING_CAP) g_task_event_count++;
    dstudio_task_event *ev = &g_task_events[slot];
    memset(ev, 0, sizeof *ev);
    ev->seq = ++g_task_seq;
    ev->task_id = task_id;
    ev->ts_ms = dstudio_now_ms();
    cstr_copy(ev->type, sizeof ev->type, type ? type : "event");
    cstr_copy(ev->message, sizeof ev->message, message ? message : "");
    dstudio_task *t = task_find(task_id);
    if (t) {
        t->seq = ev->seq;
        t->updated_ms = ev->ts_ms;
    }
}

static void dstudio_log_event(const char *level, const char *component,
                              unsigned long long task_id, const char *fmt, ...) {
    int slot = g_log_next_slot;
    g_log_next_slot = (g_log_next_slot + 1) % LOG_RING_CAP;
    if (g_log_count < LOG_RING_CAP) g_log_count++;
    dstudio_log_entry *e = &g_logs[slot];
    memset(e, 0, sizeof *e);
    e->seq = ++g_log_seq;
    e->ts_ms = dstudio_now_ms();
    e->task_id = task_id;
    cstr_copy(e->level, sizeof e->level, level ? level : "info");
    cstr_copy(e->component, sizeof e->component, component ? component : "core");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->message, sizeof e->message, fmt ? fmt : "", ap);
    va_end(ap);
}

static unsigned long long task_begin(const char *kind, const char *title, const char *target,
                                     int mode, const char *workdir, int pid, int cancelable) {
    int slot = g_task_next_slot;
    g_task_next_slot = (g_task_next_slot + 1) % TASK_RING_CAP;
    if (g_task_count < TASK_RING_CAP) g_task_count++;
    dstudio_task *t = &g_tasks[slot];
    memset(t, 0, sizeof *t);
    t->id = g_task_next_id++;
    t->seq = ++g_task_seq;
    t->created_ms = t->updated_ms = dstudio_now_ms();
    cstr_copy(t->kind, sizeof t->kind, kind ? kind : "task");
    cstr_copy(t->target, sizeof t->target, target ? target : "");
    cstr_copy(t->status, sizeof t->status, "submitted");
    cstr_copy(t->title, sizeof t->title, title ? title : t->kind);
    t->mode = mode;
    cstr_copy(t->workdir, sizeof t->workdir, workdir ? workdir : "");
    t->pid = pid;
    t->cancelable = cancelable;
    task_add_event(t->id, "submitted", t->title);
    dstudio_log_event("info", t->kind, t->id, "%s submitted", t->title);
    return t->id;
}

static void task_set_status(unsigned long long id, const char *status,
                            const char *message, const char *detail) {
    dstudio_task *t = task_find(id);
    if (!t) return;
    cstr_copy(t->status, sizeof t->status, status ? status : "working");
    if (message && *message) {
        if (!strcmp(t->status, "failed") || !strcmp(t->status, "incomplete"))
            cstr_copy(t->error, sizeof t->error, message);
        else
            cstr_copy(t->detail, sizeof t->detail, message);
    }
    if (detail && *detail) cstr_copy(t->detail, sizeof t->detail, detail);
    t->updated_ms = dstudio_now_ms();
    t->seq = ++g_task_seq;
    if (task_status_terminal(t->status) && !t->completed_ms) {
        t->completed_ms = t->updated_ms;
        t->cancelable = 0;
    }
    task_add_event(id, t->status, message ? message : t->status);
    dstudio_log_event((!strcmp(t->status, "failed") || !strcmp(t->status, "incomplete")) ? "error" :
                      (!strcmp(t->status, "canceled") ? "warn" : "info"),
                      t->kind, id, "%s: %s", t->status, message ? message : t->title);
}

static void task_mark_working(unsigned long long id, const char *message) {
    task_set_status(id, "working", message ? message : "working", NULL);
}

static void task_mark_completed(unsigned long long id, const char *message) {
    task_set_status(id, "completed", message ? message : "completed", NULL);
}

static void task_mark_failed(unsigned long long id, const char *message, const char *detail) {
    task_set_status(id, "failed", message ? message : "failed", detail);
}

static void task_mark_incomplete(unsigned long long id, const char *message, const char *detail) {
    task_set_status(id, "incomplete", message ? message : "incomplete", detail);
}

static void task_mark_canceled(unsigned long long id, const char *message) {
    task_set_status(id, "canceled", message ? message : "canceled", NULL);
}

static void maybe_complete_launch_task(int mode) {
    if (!g_active_launch_task) return;
    if (mode != ENGINE_NONE && g_active_launch_mode != mode) return;
    task_mark_completed(g_active_launch_task, "engine ready");
    g_active_launch_task = 0;
    g_active_launch_mode = ENGINE_NONE;
}

static const char *task_kind_for_mode(int mode) {
    return mode == ENGINE_DESIGN ? "design-turn" :
           mode == ENGINE_COWORK ? "cowork-turn" :
           mode == ENGINE_AGENT ? "agent-turn" : "turn";
}

static int json_add_task_summary(json_dyn_buf *b, const dstudio_task *t) {
    long long duration = t->completed_ms && t->created_ms ? t->completed_ms - t->created_ms : 0;
    int ok = json_dyn_puts(b, "{\"id\":") &&
             json_dyn_printf(b, "%llu", t->id) &&
             json_dyn_puts(b, ",\"seq\":") &&
             json_dyn_printf(b, "%llu", t->seq) &&
             json_dyn_puts(b, ",\"kind\":") &&
             json_dyn_put_escaped(b, t->kind) &&
             json_dyn_puts(b, ",\"target\":") &&
             json_dyn_put_escaped(b, t->target) &&
             json_dyn_puts(b, ",\"status\":") &&
             json_dyn_put_escaped(b, t->status) &&
             json_dyn_puts(b, ",\"title\":") &&
             json_dyn_put_escaped(b, t->title) &&
             json_dyn_puts(b, ",\"mode\":") &&
             json_dyn_put_escaped(b, task_mode_name(t->mode)) &&
             json_dyn_puts(b, ",\"workdir\":") &&
             json_dyn_put_escaped(b, t->workdir) &&
             json_dyn_printf(b, ",\"pid\":%d,\"cancelable\":%s,\"createdAt\":%lld,\"updatedAt\":%lld,\"completedAt\":%lld,\"durationMs\":%lld",
                             t->pid, t->cancelable ? "true" : "false",
                             t->created_ms, t->updated_ms, t->completed_ms, duration) &&
             json_dyn_puts(b, ",\"error\":") &&
             json_dyn_put_escaped(b, t->error) &&
             json_dyn_puts(b, ",\"detail\":") &&
             json_dyn_put_escaped(b, t->detail) &&
             json_dyn_puts(b, "}");
    return ok;
}

static int json_add_log_entry(json_dyn_buf *b, const dstudio_log_entry *e) {
    return json_dyn_puts(b, "{\"seq\":") &&
           json_dyn_printf(b, "%llu", e->seq) &&
           json_dyn_printf(b, ",\"ts\":%lld,\"taskId\":%llu", e->ts_ms, e->task_id) &&
           json_dyn_puts(b, ",\"level\":") &&
           json_dyn_put_escaped(b, e->level) &&
           json_dyn_puts(b, ",\"component\":") &&
           json_dyn_put_escaped(b, e->component) &&
           json_dyn_puts(b, ",\"message\":") &&
           json_dyn_put_escaped(b, e->message) &&
           json_dyn_puts(b, "}");
}

static int json_add_task_event(json_dyn_buf *b, const dstudio_task_event *ev) {
    return json_dyn_puts(b, "{\"seq\":") &&
           json_dyn_printf(b, "%llu", ev->seq) &&
           json_dyn_printf(b, ",\"ts\":%lld,\"taskId\":%llu", ev->ts_ms, ev->task_id) &&
           json_dyn_puts(b, ",\"type\":") &&
           json_dyn_put_escaped(b, ev->type) &&
           json_dyn_puts(b, ",\"message\":") &&
           json_dyn_put_escaped(b, ev->message) &&
           json_dyn_puts(b, "}");
}

static int query_ull(const char *path, const char *key, unsigned long long *out) {
    char pat[64];
    snprintf(pat, sizeof pat, "%s=", key);
    const char *q = strchr(path, '?');
    if (!q) return 0;
    const char *p = strstr(q + 1, pat);
    if (!p) return 0;
    p += strlen(pat);
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p) return 0;
    *out = v;
    return 1;
}

static int query_int(const char *path, const char *key, int def, int lo, int hi) {
    unsigned long long v = 0;
    if (!query_ull(path, key, &v)) return def;
    if (v < (unsigned long long)lo) return lo;
    if (v > (unsigned long long)hi) return hi;
    return (int)v;
}

static void api_tasks(int fd, const char *path) {
    int limit = query_int(path, "limit", 50, 1, TASK_RING_CAP);
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"seq\":") &&
             json_dyn_printf(&b, "%llu", g_task_seq) &&
             json_dyn_puts(&b, ",\"tasks\":[");
    int emitted = 0;
    for (int n = 0; ok && n < g_task_count && emitted < limit; n++) {
        int idx = (g_task_next_slot - 1 - n + TASK_RING_CAP) % TASK_RING_CAP;
        if (!g_tasks[idx].id) continue;
        if (emitted++) ok = ok && json_dyn_puts(&b, ",");
        ok = ok && json_add_task_summary(&b, &g_tasks[idx]);
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) { free(b.ptr); send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}"); return; }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

static void api_task(int fd, const char *path) {
    unsigned long long id = 0;
    if (!query_ull(path, "id", &id)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"task id missing\"}");
        return;
    }
    dstudio_task *t = task_find(id);
    if (!t) {
        send_json(fd, "404 Not Found", "{\"ok\":false,\"error\":\"task not found\"}");
        return;
    }
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"task\":") &&
             json_add_task_summary(&b, t) &&
             json_dyn_puts(&b, ",\"events\":[");
    int emitted = 0;
    for (int n = g_task_event_count - 1; ok && n >= 0; n--) {
        int idx = (g_task_event_next_slot - 1 - n + TASK_EVENT_RING_CAP) % TASK_EVENT_RING_CAP;
        if (g_task_events[idx].task_id != id) continue;
        if (emitted++) ok = ok && json_dyn_puts(&b, ",");
        ok = ok && json_add_task_event(&b, &g_task_events[idx]);
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) { free(b.ptr); send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}"); return; }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

static void api_logs(int fd, const char *path) {
    int limit = query_int(path, "limit", 200, 1, LOG_RING_CAP);
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"seq\":") &&
             json_dyn_printf(&b, "%llu", g_log_seq) &&
             json_dyn_puts(&b, ",\"logs\":[");
    int emitted = 0;
    for (int n = 0; ok && n < g_log_count && emitted < limit; n++) {
        int idx = (g_log_next_slot - 1 - n + LOG_RING_CAP) % LOG_RING_CAP;
        if (!g_logs[idx].seq) continue;
        if (emitted++) ok = ok && json_dyn_puts(&b, ",");
        ok = ok && json_add_log_entry(&b, &g_logs[idx]);
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) { free(b.ptr); send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}"); return; }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

static unsigned long long dstudio_physical_memory_bytes(void);
static long long current_model_file_size(void);
static long long sysctl_iogpu_wired_limit_mb(void);
static int setup_run_cmd_capture(const char *cwd, char *const argv[], char *out, size_t outsz);
static pid_t g_setup_cmd_owner; /* dstudio_setup.c: owner of a background installation child */
static int setup_ensure_server_metrics_runtime(char *err, size_t errsz);
static int run_ext_script(const char *script, const char *action);
static int apply_ds4_build_patches(void);
static int run_build_server_pld(void);
static void git_branch_of(const char *dir, char *out, size_t outsz);
static int native_glm_vision_installed(void);
static int native_deepseek_vision_installed(void);
static const char *native_selected_vision_encoder(void);

static void api_diagnostics(int fd) {
    reap_child();
    char lan_addr[80];
    int lan_on = lan_status(lan_addr, sizeof lan_addr);
    int recent_errors = 0, recent_incomplete = 0, active_tasks = 0;
    for (int n = 0; n < g_task_count; n++) {
        if (!g_tasks[n].id) continue;
        if (!task_status_terminal(g_tasks[n].status)) active_tasks++;
        if (!strcmp(g_tasks[n].status, "incomplete")) recent_incomplete++;
    }
    for (int n = 0; n < g_log_count; n++)
        if (!strcmp(g_logs[n].level, "error")) recent_errors++;
    unsigned long long phys_mem = dstudio_physical_memory_bytes();
    long long iogpu_wired_mb = sysctl_iogpu_wired_limit_mb();
    long long model_bytes = current_model_file_size();
    char ssd_reason_esc[420];
    json_escape_into(ssd_reason_esc, sizeof ssd_reason_esc,
                     g_ssd_streaming_reason, strlen(g_ssd_streaming_reason));
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"generatedAt\":") &&
             json_dyn_printf(&b, "%lld", dstudio_now_ms()) &&
             json_dyn_printf(&b, ",\"summary\":{\"activeTasks\":%d,\"recentErrors\":%d,\"recentIncomplete\":%d},",
                             active_tasks, recent_errors, recent_incomplete) &&
             json_dyn_puts(&b, "\"runtime\":{") &&
             json_dyn_puts(&b, "\"mode\":") &&
             json_dyn_put_escaped(&b, task_mode_name(g_mode)) &&
             json_dyn_printf(&b, ",\"running\":%s,\"ready\":%s,\"pid\":%d,\"agentWorking\":%s,\"agentSessionWorking\":%s",
                             g_child > 0 ? "true" : "false", g_ready ? "true" : "false",
                             (int)g_child, g_agent_working ? "true" : "false",
                             g_agent_session_working ? "true" : "false") &&
             json_dyn_puts(&b, ",\"stage\":") &&
             json_dyn_put_escaped(&b, g_stage) &&
             json_dyn_puts(&b, ",\"engineError\":") &&
             json_dyn_put_escaped(&b, g_engine_err) &&
             json_dyn_puts(&b, ",\"engineLine\":") &&
             json_dyn_put_escaped(&b, g_last_engine_line) &&
             json_dyn_puts(&b, ",\"workdir\":") &&
             json_dyn_put_escaped(&b, g_workdir) &&
             json_dyn_puts(&b, "},\"lan\":{") &&
             json_dyn_printf(&b, "\"enabled\":%s,\"addr\":", lan_on ? "true" : "false") &&
             json_dyn_put_escaped(&b, lan_addr) &&
             json_dyn_puts(&b, "},\"memory\":{") &&
             json_dyn_printf(&b, "\"physicalBytes\":%llu,\"modelBytes\":%lld,\"iogpuWiredLimitMb\":%lld,\"iogpuWiredTargetMb\":%lld,\"iogpuWiredMinMb\":%lld",
                             phys_mem, model_bytes, iogpu_wired_mb, IOGPU_WIRED_TARGET_MB,
                             IOGPU_WIRED_MIN_MB) &&
             json_dyn_printf(&b, ",\"ctx\":%d,\"power\":%d,\"designThinkTokens\":%d",
                             g_cfg.ctx, g_cfg.power, g_cfg.design_think_tokens) &&
             json_dyn_puts(&b, ",\"ssdStreaming\":\"") &&
             json_dyn_puts(&b, g_cfg.ssd_streaming == SSD_STREAMING_ON ? "on" : g_cfg.ssd_streaming == SSD_STREAMING_OFF ? "off" : "auto") &&
             json_dyn_puts(&b, "\",\"ssdStreamingEffective\":") &&
             json_dyn_puts(&b, g_ssd_streaming_effective ? "true" : "false") &&
             json_dyn_puts(&b, ",\"metalHotlistSeed\":") &&
             json_dyn_puts(&b, g_metal_hotlist_seed ? "true" : "false") &&
             json_dyn_puts(&b, ",\"dspark\":") &&
             json_dyn_puts(&b, g_dspark_enabled ? "true" : "false") &&
             json_dyn_puts(&b, ",\"ssdStreamingReason\":\"") &&
             json_dyn_puts(&b, ssd_reason_esc) &&
             json_dyn_puts(&b, "\"},\"tasks\":{\"seq\":") &&
             json_dyn_printf(&b, "%llu", g_task_seq) &&
             json_dyn_puts(&b, ",\"recent\":[");
    int emitted = 0;
    for (int n = 0; ok && n < g_task_count && emitted < 12; n++) {
        int idx = (g_task_next_slot - 1 - n + TASK_RING_CAP) % TASK_RING_CAP;
        if (!g_tasks[idx].id) continue;
        if (emitted++) ok = ok && json_dyn_puts(&b, ",");
        ok = ok && json_add_task_summary(&b, &g_tasks[idx]);
    }
    ok = ok && json_dyn_puts(&b, "]},\"logs\":{\"seq\":") &&
         json_dyn_printf(&b, "%llu", g_log_seq) &&
         json_dyn_puts(&b, ",\"recentErrors\":[");
    emitted = 0;
    for (int n = 0; ok && n < g_log_count && emitted < 12; n++) {
        int idx = (g_log_next_slot - 1 - n + LOG_RING_CAP) % LOG_RING_CAP;
        if (!g_logs[idx].seq || strcmp(g_logs[idx].level, "error")) continue;
        if (emitted++) ok = ok && json_dyn_puts(&b, ",");
        ok = ok && json_add_log_entry(&b, &g_logs[idx]);
    }
    ok = ok && json_dyn_puts(&b, "]}}");
    if (!ok) { free(b.ptr); send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}"); return; }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

static void api_iogpu_wired_limit(int fd, const char *body) {
#ifdef __APPLE__
    long target = IOGPU_WIRED_TARGET_MB;
    int parsed = json_get_int(body, "mb", IOGPU_WIRED_MIN_MB, LONG_MAX, &target);
    if (parsed < 0) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"iogpu.wired_limit_mb must be an integer of at least 86016\"}");
        return;
    }
    char tmp[] = "/tmp/dstudio-iogpu-wired-limit-XXXXXX";
    int tfd = mkstemp(tmp);
    if (tfd < 0) {
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"could not create iogpu installer script\"}");
        return;
    }
    FILE *tf = fdopen(tfd, "w");
    if (!tf) {
        close(tfd);
        unlink(tmp);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"could not write iogpu installer script\"}");
        return;
    }
    fprintf(tf,
            "#!/bin/sh\n"
            "set -eu\n"
            "install_dir='/Library/Application Support/DStudio'\n"
            "plist='/Library/LaunchDaemons/com.dstudio.iogpu-wired-limit.plist'\n"
            "runner=\"$install_dir/iogpu-wired-limit.sh\"\n"
            "mkdir -p \"$install_dir\"\n"
            "cat > \"$runner\" <<'EOS'\n"
            "#!/bin/sh\n"
            "/usr/sbin/sysctl -w iogpu.wired_limit_mb=%ld\n"
            "EOS\n"
            "chown root:wheel \"$runner\"\n"
            "chmod 755 \"$runner\"\n"
            "cat > \"$plist\" <<'EOP'\n"
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n"
            "<dict>\n"
            "  <key>Label</key>\n"
            "  <string>com.dstudio.iogpu-wired-limit</string>\n"
            "  <key>ProgramArguments</key>\n"
            "  <array>\n"
            "    <string>/Library/Application Support/DStudio/iogpu-wired-limit.sh</string>\n"
            "  </array>\n"
            "  <key>RunAtLoad</key>\n"
            "  <true/>\n"
            "  <key>StandardOutPath</key>\n"
            "  <string>/var/log/dstudio-iogpu-wired-limit.log</string>\n"
            "  <key>StandardErrorPath</key>\n"
            "  <string>/var/log/dstudio-iogpu-wired-limit.err</string>\n"
            "</dict>\n"
            "</plist>\n"
            "EOP\n"
            "chown root:wheel \"$plist\"\n"
            "chmod 644 \"$plist\"\n"
            "/bin/launchctl bootout system \"$plist\" >/dev/null 2>&1 || true\n"
            "/bin/launchctl bootstrap system \"$plist\"\n"
            "/bin/launchctl kickstart -k system/com.dstudio.iogpu-wired-limit\n"
            "/usr/sbin/sysctl -w iogpu.wired_limit_mb=%ld\n",
            target, target);
    int write_failed = ferror(tf);
    if (fclose(tf) != 0) write_failed = 1;
    if (write_failed) {
        unlink(tmp);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"could not finish iogpu installer script\"}");
        return;
    }
    chmod(tmp, 0700);
    char script[640];
    snprintf(script, sizeof script, "do shell script \"/bin/sh %s\" with administrator privileges", tmp);
    char out[4096] = "";
    char *argv[] = { "osascript", "-e", script, NULL };
    int rc = setup_run_cmd_capture(NULL, argv, out, sizeof out);
    unlink(tmp);
    long long current = sysctl_iogpu_wired_limit_mb();
    if (rc != 0 || current != target) {
        json_dyn_buf b = {0};
        int ok = json_dyn_puts(&b, "{\"ok\":false,\"error\":") &&
                 json_dyn_put_escaped(&b, rc != 0 ? "admin prompt or sysctl failed" : "sysctl value did not match target") &&
                 json_dyn_printf(&b, ",\"currentMb\":%lld,\"targetMb\":%ld,\"output\":", current, target) &&
                 json_dyn_put_escaped(&b, out) &&
                 json_dyn_puts(&b, "}");
        if (!ok) {
            free(b.ptr);
            send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"iogpu response memory\"}");
            return;
        }
        send_json(fd, "500 Internal Server Error", b.ptr);
        free(b.ptr);
        return;
    }
    char res[160];
    snprintf(res, sizeof res, "{\"ok\":true,\"currentMb\":%lld,\"targetMb\":%ld,\"persistent\":true}", current, target);
    send_json(fd, "200 OK", res);
#else
    (void)body;
    send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"iogpu.wired_limit_mb is macOS-only\"}");
#endif
}

static json_dyn_buf g_child_event_line = {0};
static int g_child_event_active = 0;
enum { CHILD_EVENT_PREFIX = 1, CHILD_EVENT_DISPLAY, CHILD_EVENT_MODEL, CHILD_EVENT_DISCARD };
static char g_child_event_header[128];
static size_t g_child_event_header_len;
static unsigned long long g_child_event_epoch;
static unsigned long long g_child_event_slot_epoch;
static char g_child_stdout_pending[8192];
static size_t g_child_stdout_len, g_child_stdout_used;
#define CHILD_PIPE_PASS_BYTES (64u * 1024u)

static void cstr_copy(char *dst, size_t dstsz, const char *src) {
    if (!dstsz) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int path_join(char *dst, size_t dstsz, const char *dir, const char *name) {
    if (!dstsz) return 0;
    int n = snprintf(dst, dstsz, "%s/%s", dir ? dir : "", name ? name : "");
    if (n < 0 || (size_t)n >= dstsz) {
        dst[0] = '\0';
        return 0;
    }
    return 1;
}

static char *json_get_string_alloc_rpc(const char *body, const char *key) {
    char pat[96];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(body ? body : "", pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return NULL;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return NULL;
    const char *start = p++;
    while (*p) {
        if (*p == '"') return dstudio_wire_string(start, p + 1);
        if (*p++ == '\\') { if (!*p) return NULL; p++; }
    }
    return NULL;
}

/* One completion owns these private partial calls. Nothing executable is
 * published before terminal validation. Allocate only when tools occur. */
#define MODEL_RPC_CALLS_MAX 16
#define MODEL_RPC_ARGUMENT_MAX (1024u * 1024u)
#define MODEL_RPC_TOOL_BYTES_MAX (2u * 1024u * 1024u)
#define MODEL_RPC_SSE_LINE_MAX (2u * 1024u * 1024u)
typedef struct {
    char id[129];
    char name[129];
    json_dyn_buf arguments;
    int seen;
    int function_type;
    int announced; /* model_tool_delta already carried the name */
} model_rpc_call;

typedef struct {
    int id;
    int in_fd;
    int framed_output;
    char base_url[1024];
    char api_key[256];
    char *body;
    int done;
    char finish_reason[32];
    char error[256];
    model_rpc_call *calls;
    int call_count;
    size_t tool_bytes;
    /* llama-server's final timings: prompt tokens reused from its cache and
     * processed. -1: not reported (other servers, or no final chunk). */
    long long cache_tokens, prompt_tokens;
    /* The request offered no tool schemas: its runtime asked for text and
     * parses tool markup itself (DSML). Set before the response is read. */
    int text_request;
    int text_tool_calls; /* the response nevertheless reported tool calls */
    int content_relayed; /* at least one content delta reached the runtime */
} model_rpc_job;

static void model_rpc_sse_line(model_rpc_job *job, const char *line);
static int model_rpc_complete(model_rpc_job *job, char *err, size_t errsz);
static void model_rpc_release(model_rpc_job *job);
static int model_rpc_request_offers_tools(const char *body);

static int model_rpc_parse_base(const char *base, char *host, size_t hostsz, int *port) {
    if (!base || strncmp(base, "http://", 7) != 0) return 0;
    const char *p = base + 7;
    const char *end = p;
    while (*end && *end != ':' && *end != '/') end++;
    if (end == p || (size_t)(end - p) >= hostsz) return 0;
    memcpy(host, p, (size_t)(end - p));
    host[end - p] = '\0';
    *port = 80;
    if (*end == ':') {
        char *pe = NULL;
        long v = strtol(end + 1, &pe, 10);
        if (pe == end + 1 || v <= 0 || v > 65535) return 0;
        *port = (int)v;
    }
    return 1;
}

static int model_rpc_connect(const char *base, char *err, size_t errsz) {
    char host[256];
    int port = 80;
    if (!model_rpc_parse_base(base, host, sizeof host, &port)) {
        snprintf(err, errsz, "invalid LAN model host");
        return -1;
    }
#ifdef _WIN32
    ds4_win_wsa_start();
#endif
    char port_s[16];
    snprintf(port_s, sizeof port_s, "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_s, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(err, errsz, "could not resolve LAN model host");
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, (socklen_t)ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) snprintf(err, errsz, "could not connect to LAN model host");
    return fd;
}

static int fd_write_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

/* Private worker IPC is length-framed. Only the host owner can unwrap it into
 * the runtime pipe; the worker never inherits that descriptor. Frees out. */
static int model_rpc_write_line(model_rpc_job *job, json_dyn_buf *out, int terminal) {
    int rc = 1;
    if (job->framed_output) {
        char header[32];
        int n = snprintf(header, sizeof header, "%c %zu\n", terminal ? 'F' : 'D', out->len);
        rc = n > 0 && (size_t)n < sizeof header && fd_write_all(job->in_fd, header, (size_t)n);
    }
    rc = rc && fd_write_all(job->in_fd, out->ptr, out->len);
    free(out->ptr); out->ptr = NULL;
    return rc;
}

static int model_rpc_write_frame(model_rpc_job *job,
                                 const char *type,
                                 const char *kind,
                                 const char *text) {
    json_dyn_buf out = {0};
    int ok = json_dyn_puts(&out, "\x1e{\"type\":") &&
             json_dyn_put_escaped(&out, type) &&
             json_dyn_printf(&out, ",\"id\":%d", job->id);
    if (kind) ok = ok && json_dyn_puts(&out, ",\"kind\":") && json_dyn_put_escaped(&out, kind);
    if (text) {
        const char *key = !strcmp(type, "model_error") ? "error" : "text";
        ok = ok && json_dyn_printf(&out, ",\"%s\":", key) && json_dyn_put_escaped(&out, text);
    }
    /* Extra keys of the terminal receipt: the runtime reads type, id and text only. */
    if (!strcmp(type, "model_done") && job->cache_tokens >= 0 && job->prompt_tokens >= 0)
        ok = ok && json_dyn_printf(&out, ",\"cacheTokens\":%lld,\"promptTokens\":%lld", job->cache_tokens, job->prompt_tokens);
    ok = ok && json_dyn_puts(&out, "}\n");
    if (!ok) { free(out.ptr); return 0; }
    int terminal = !strcmp(type, "model_done") || !strcmp(type, "model_error");
    return model_rpc_write_line(job, &out, terminal);
}

/* Preview of a structured call while it is generated: the name once, then
 * each argument fragment as it arrived. Consumers may show it; only the
 * validated model_tool_calls batch is executable. */
static int model_rpc_write_tool_delta(model_rpc_job *job, int index, const char *name,
                                      const char *call_id, const char *fragment, size_t len) {
    json_dyn_buf out = {0};
    char *text = malloc(len + 1);
    if (!text) return 0;
    memcpy(text, fragment, len); text[len] = '\0';
    int ok = json_dyn_printf(&out, "\x1e{\"type\":\"model_tool_delta\",\"id\":%d,\"index\":%d", job->id, index);
    if (name) ok = ok && json_dyn_puts(&out, ",\"name\":") && json_dyn_put_escaped(&out, name);
    if (name && call_id && call_id[0]) ok = ok && json_dyn_puts(&out, ",\"call_id\":") && json_dyn_put_escaped(&out, call_id);
    ok = ok && json_dyn_puts(&out, ",\"text\":") && json_dyn_put_escaped(&out, text) && json_dyn_puts(&out, "}\n");
    free(text);
    if (!ok) { free(out.ptr); return 0; }
    return model_rpc_write_line(job, &out, 0);
}

static void model_rpc_sse_bytes(model_rpc_job *job, const char *buf, size_t len, json_dyn_buf *line) {
    for (size_t i = 0; i < len && !job->done; i++) {
        if (!buf[i] || line->len >= MODEL_RPC_SSE_LINE_MAX || !json_dyn_putn(line, buf + i, 1)) {
            cstr_copy(job->error, sizeof job->error, "invalid or oversized model SSE line");
            job->done = 1;
            return;
        }
        if (buf[i] == '\n') {
            model_rpc_sse_line(job, line->ptr ? line->ptr : "");
            line->len = 0;
            if (line->ptr) line->ptr[0] = '\0';
        }
    }
}

typedef struct {
    json_dyn_buf size_line;
    size_t left;
    int skip_crlf;
    int finished;
} model_rpc_chunked;

static int model_rpc_chunked_bytes(model_rpc_job *job,
                                   model_rpc_chunked *st,
                                   const char *buf,
                                   size_t len,
                                   json_dyn_buf *sse_line) {
    for (size_t i = 0; i < len && !job->done && !st->finished; i++) {
        char c = buf[i];
        if (st->skip_crlf > 0) {
            if (c == '\r' || c == '\n') { st->skip_crlf--; continue; }
            st->skip_crlf = 0;
        }
        if (st->left == 0) {
            if (!c || st->size_line.len >= 128 || !json_dyn_putn(&st->size_line, &c, 1)) return 0;
            if (c != '\n') continue;
            char *end = NULL;
            unsigned long sz = strtoul(st->size_line.ptr ? st->size_line.ptr : "0", &end, 16);
            st->size_line.len = 0;
            if (st->size_line.ptr) st->size_line.ptr[0] = '\0';
            if (end == st->size_line.ptr) return 0;
            if (sz == 0) { st->finished = 1; break; }
            st->left = (size_t)sz;
            continue;
        }
        model_rpc_sse_bytes(job, &c, 1, sse_line);
        st->left--;
        if (st->left == 0) st->skip_crlf = 2;
    }
    return 1;
}

/* TLS uses the installed curl, with no shell and no key/body in argv.
 * Staging descriptors are unlinked before use: cancellation or a crash cannot
 * leave named files containing credentials or the conversation. */
static int model_rpc_curl_stream(model_rpc_job *job, char *err, size_t errsz) {
#ifdef _WIN32
    snprintf(err, errsz, "https model endpoints are not supported on the Windows portable build yet");
    return 0;
#else
    char executable[DSTUDIO_PATH_MAX] = "", candidate[DSTUDIO_PATH_MAX];
    const char *search = getenv("PATH");
    if (!search) search = "/usr/bin:/bin";
    while (*search) {
        const char *end = strchr(search, ':');
        size_t n = end ? (size_t)(end - search) : strlen(search);
        if (n && n + 6 < sizeof candidate) {
            memcpy(candidate, search, n); memcpy(candidate + n, "/curl", 6);
            struct stat st;
            if (!stat(candidate, &st) && S_ISREG(st.st_mode) && !access(candidate, X_OK)) {
                cstr_copy(executable, sizeof executable, candidate); break;
            }
        }
        if (!end) break;
        search = end + 1;
    }
    if (!executable[0]) { snprintf(err, errsz, "curl is required for HTTPS model requests"); return 0; }
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char hpath[DSTUDIO_PATH_MAX], bpath[DSTUDIO_PATH_MAX];
    if (snprintf(hpath, sizeof hpath, "%s/ds4ui-remote-h.XXXXXX", tmp) >= (int)sizeof hpath ||
        snprintf(bpath, sizeof bpath, "%s/ds4ui-remote-b.XXXXXX", tmp) >= (int)sizeof bpath) {
        snprintf(err, errsz, "remote staging directory is too long"); return 0;
    }
    int hfd = mkstemp(hpath), bfd = -1, out[2] = {-1, -1}, null = -1;
    if (hfd >= 0) {
        if (unlink(hpath)) { close(hfd); snprintf(err, errsz, "could not unlink private request headers"); return 0; }
        bfd = mkstemp(bpath);
        if (bfd >= 0 && unlink(bpath)) { close(bfd); close(hfd); snprintf(err, errsz, "could not unlink private request body"); return 0; }
    }
    if (hfd < 0 || bfd < 0) goto stage_fail;
    json_dyn_buf headers = {0};
    int ok = json_dyn_puts(&headers, "Content-Type: application/json\nAccept: text/event-stream\n");
    if (job->api_key[0]) ok = ok && json_dyn_printf(&headers, "Authorization: Bearer %s\n", job->api_key);
    ok = ok && fd_write_all(hfd, headers.ptr ? headers.ptr : "", headers.len) &&
         fd_write_all(bfd, job->body ? job->body : "{}", strlen(job->body ? job->body : "{}"));
    if (headers.ptr) memset(headers.ptr, 0, headers.len);
    free(headers.ptr);
    if (!ok || lseek(hfd, 0, SEEK_SET) < 0 || lseek(bfd, 0, SEEK_SET) < 0) goto stage_fail;
    /* High source descriptors avoid dup2 collisions with stdout and 3/4. */
    int high = fcntl(hfd, F_DUPFD_CLOEXEC, 5);
    close(hfd); hfd = high;
    high = fcntl(bfd, F_DUPFD_CLOEXEC, 5);
    close(bfd); bfd = high;
    if (hfd < 0 || bfd < 0 || pipe(out) || (null = open("/dev/null", O_RDWR)) < 0) goto stage_fail;
    char url[1200];
    size_t base_len = strlen(job->base_url);
    while (base_len && job->base_url[base_len - 1] == '/') base_len--;
    snprintf(url, sizeof url, "%.*s/v1/chat/completions", (int)base_len, job->base_url);
    char *args[] = {executable, "-sN", "--http1.1", "--connect-timeout", "20",
                   "-H", "@/dev/fd/3", "--data-binary", "@/dev/fd/4", url, NULL};
    long maxfd = sysconf(_SC_OPEN_MAX); if (maxfd < 0) maxfd = 1024;
    pid_t child = fork();
    if (child < 0) goto stage_fail;
    if (!child) {
        if (dup2(out[1], STDOUT_FILENO) < 0 || dup2(null, STDIN_FILENO) < 0 ||
            dup2(null, STDERR_FILENO) < 0 || dup2(hfd, 3) < 0 || dup2(bfd, 4) < 0) _exit(127);
        for (int fd = 5; fd < maxfd; fd++) close(fd);
        execv(executable, args); _exit(127);
    }
    close(hfd); close(bfd); close(null); close(out[1]);
    json_dyn_buf sse_line = {0};
    char preview[400] = "", bytes[8192]; size_t preview_len = 0;
    while (!job->done) {
        ssize_t n = read(out[0], bytes, sizeof bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        size_t take = sizeof preview - 1 - preview_len;
        if (take > (size_t)n) take = (size_t)n;
        memcpy(preview + preview_len, bytes, take); preview_len += take; preview[preview_len] = '\0';
        model_rpc_sse_bytes(job, bytes, (size_t)n, &sse_line);
    }
    if (!job->done && sse_line.len) model_rpc_sse_line(job, sse_line.ptr);
    close(out[0]);
    int status = 0;
    if (waitpid(child, &status, WNOHANG) == 0) {
        /* DONE does not require waiting for an idle provider to close SSE. */
        kill(child, SIGTERM);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    free(sse_line.ptr);
    if (job->error[0]) { cstr_copy(err, errsz, job->error); return 0; }
    if (!job->done) {
        /* Retain the established plain-text finish-reason tolerance; an
         * unfinished tool batch is never promoted by this provider workaround. */
        if (job->finish_reason[0] && !job->call_count) return model_rpc_complete(job, err, errsz);
        if (preview_len && strncmp(preview, "data:", 5)) {
            for (size_t i = 0; i < preview_len; i++) if ((unsigned char)preview[i] < 0x20) preview[i] = ' ';
            snprintf(err, errsz, "remote API error: %.300s", preview); return 0;
        }
        snprintf(err, errsz, "remote model stream ended before completion (curl exit %d)",
                 WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 0;
    }
    return model_rpc_complete(job, err, errsz);
stage_fail:
    if (hfd >= 0) close(hfd);
    if (bfd >= 0) close(bfd);
    if (null >= 0) close(null);
    if (out[0] >= 0) close(out[0]);
    if (out[1] >= 0) close(out[1]);
    snprintf(err, errsz, "could not stage the remote model request"); return 0;
#endif
}
static int model_rpc_http_stream(model_rpc_job *job, char *err, size_t errsz) {
    job->text_request = !model_rpc_request_offers_tools(job->body);
    if (!strncmp(job->base_url, "https://", 8))
        return model_rpc_curl_stream(job, err, errsz);
    int fd = model_rpc_connect(job->base_url, err, errsz);
    if (fd < 0) return 0;
    if (!model_socket_abort_on_close(fd, 1)) {
        close(fd); snprintf(err, errsz, "Could not establish cancellable model transport"); return 0;
    }
    /* A silent prefill is valid on slow hardware. This private worker has no
     * inference/read deadline; its owner pipe and process group implement Stop
     * and host-death cleanup independently of blocked network I/O. */
    char host[256];
    int port = 80;
    model_rpc_parse_base(job->base_url, host, sizeof host, &port);
    size_t body_len = strlen(job->body ? job->body : "{}");
    json_dyn_buf req = {0};
    int ok = json_dyn_printf(&req,
        "POST /v1/chat/completions HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Accept: text/event-stream\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n",
        host, port, body_len);
    if (job->api_key[0]) ok = ok && !strchr(job->api_key, '\r') && !strchr(job->api_key, '\n') &&
        json_dyn_printf(&req, "Authorization: Bearer %s\r\n", job->api_key);
    ok = ok && json_dyn_puts(&req, "Connection: close\r\n\r\n") &&
         json_dyn_putn(&req, job->body ? job->body : "{}", body_len);
    if (!ok) {
        free(req.ptr); close(fd);
        snprintf(err, errsz, "could not prepare LAN model request headers/body");
        return 0;
    }
    if (send_all(fd, req.ptr, req.len) != 0) {
        int failure = errno;
        free(req.ptr); close(fd);
        snprintf(err, errsz, "failed to send LAN model request (errno=%d: %s)", failure, strerror(failure));
        return 0;
    }
    free(req.ptr);

    json_dyn_buf head = {0};
    json_dyn_buf sse_line = {0};
    model_rpc_chunked ch = {0};
    int have_head = 0;
    int chunked = 0;
    char buf[8192];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        const char *body = buf;
        size_t body_n = (size_t)n;
        if (!have_head) {
            json_dyn_putn(&head, buf, (size_t)n);
            char *end = head.ptr ? strstr(head.ptr, "\r\n\r\n") : NULL;
            if (!end) {
                if (head.len > 65536) {
                    snprintf(err, errsz, "LAN model response headers too large");
                    goto fail;
                }
                continue;
            }
            have_head = 1;
            size_t hlen = (size_t)(end - head.ptr) + 4;
            int status = 0;
            sscanf(head.ptr, "HTTP/%*s %d", &status);
            if (status < 200 || status >= 300) {
                snprintf(err, errsz, "LAN model returned HTTP %d", status ? status : 0);
                goto fail;
            }
            chunked = mem_contains_ci(head.ptr, hlen, "\r\nTransfer-Encoding: chunked") ||
                      mem_contains_ci(head.ptr, hlen, "\nTransfer-Encoding: chunked");
            body = head.ptr + hlen;
            body_n = head.len - hlen;
        }
        if (body_n > 0) {
            if (chunked) {
                if (!model_rpc_chunked_bytes(job, &ch, body, body_n, &sse_line)) {
                    snprintf(err, errsz, "invalid chunked LAN model stream");
                    goto fail;
                }
            } else {
                model_rpc_sse_bytes(job, body, body_n, &sse_line);
            }
        }
        if (job->done) break;
    }
    if (!job->done && sse_line.len) model_rpc_sse_line(job, sse_line.ptr);
    if (job->error[0]) { cstr_copy(err, errsz, job->error); goto fail; }
    if (!job->done) {
        snprintf(err, errsz, "LAN model stream ended before completion%s%s",
                 job->finish_reason[0] ? " (finish_reason=" : "",
                 job->finish_reason[0] ? job->finish_reason : "");
        if (job->finish_reason[0] && strlen(err) + 2 < errsz) strcat(err, ")");
        goto fail;
    }
    free(head.ptr);
    free(sse_line.ptr);
    free(ch.size_line.ptr);
    (void)model_socket_abort_on_close(fd, 0);
    close(fd);
    return model_rpc_complete(job, err, errsz);

fail:
    free(head.ptr);
    free(sse_line.ptr);
    free(ch.size_line.ptr);
    close(fd);
    return 0;
}

#include "dstudio_model_rpc.c"

/* ==================== model / kv / port ==================== */

/* Active model variant the UI picked ("flash" | "pro"). Flash is the standard
 * chat-tuned GGUF. */
static char g_variant[16] = "flash";
static pid_t g_dl_pid = -1;          /* background model download, if any */
static char  g_dl_variant[48] = "";  /* download_model.sh target */
static char  g_dl_rel[1024] = "";    /* expected final GGUF, relative to the active checkout */
static long long g_dl_expected_bytes = 0;
static int g_dl_result = 0;          /* 0 running/unknown, 1 completed, -1 failed */
/* Cold, single download-owner state. Progress is bound to the admitted store,
 * never to a later model selection. The pipe carries only bounded phase hints;
 * successful installer/downloader exit remains the completion authority. */
static char g_dl_directory[DSTUDIO_PATH_MAX] = "";
static int g_dl_progress_fd = -1, g_dl_phase = 0, g_dl_stop_requested = 0;
/* A vision-capable model's native encoder is a separate download target, and
 * one download runs at a time. g_dl_next names the encoder to fetch once the
 * running model download exits successfully; g_dl_companion_of names the model
 * whose encoder is the current download (status only). */
static char g_dl_next[48] = "";
static char g_dl_companion_of[48] = "";
/* The log the running download writes, and the last line it wrote when it
 * failed (for example "[Errno 28] No space left on device"): the reason the
 * user can act on, read once when the child exits; never a success signal. */
static char g_dl_log_path[128] = "";
static char g_dl_error[256] = "";
#ifndef _WIN32
typedef struct {
    const char *status;            /* HTTP status line */
    const char *error;             /* static reply text */
    unsigned long long task_id;    /* nonzero only when the reply names the task */
} model_download_refusal;
static int model_download_begin(const char *target, unsigned long long *task_out,
                                model_download_refusal *why);
#endif

static const char *model_download_phase(void) {
    if (g_dl_pid <= 0) return g_dl_result > 0 ? "complete" :
        g_dl_result < 0 ? (g_dl_stop_requested ? "stopped" : "failed") : "";
    return g_dl_phase == 'I' ? "installing" : g_dl_phase == 'V' ? "verifying" : "downloading";
}

/* Bounded: the last 2 KiB of the download's log, one line of at most 255
 * bytes, control characters blanked and a split UTF-8 sequence dropped. */
static void model_download_read_failure(void) {
    g_dl_error[0] = '\0';
#ifndef _WIN32
    if (!g_dl_log_path[0]) return;
    int fd = open(g_dl_log_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    char tail[2049];
    off_t end = lseek(fd, 0, SEEK_END);
    off_t from = end > 2048 ? end - 2048 : 0;
    ssize_t n = end > 0 ? pread(fd, tail, (size_t)(end - from), from) : 0;
    close(fd);
    if (n <= 0) return;
    tail[n] = '\0';
    while (n > 0 && (tail[n - 1] == '\n' || tail[n - 1] == '\r' || tail[n - 1] == ' ')) tail[--n] = '\0';
    const char *line = tail + n;   /* curl progress lines end in \r, not \n */
    while (line > tail && line[-1] != '\n' && line[-1] != '\r') line--;
    while (((unsigned char)*line & 0xC0) == 0x80) line++;   /* cut at the 2 KiB start */
    size_t j = 0;
    for (; line[j] && j < sizeof g_dl_error - 1; j++)
        g_dl_error[j] = (unsigned char)line[j] < 0x20 || line[j] == 0x7f ? ' ' : line[j];
    if (line[j]) while (j > 0 && ((unsigned char)g_dl_error[j - 1] & 0x80)) {
        unsigned char c = (unsigned char)g_dl_error[--j];
        if ((c & 0xC0) == 0xC0) break;   /* a lead byte whose sequence was cut */
    }
    g_dl_error[j] = '\0';
#endif
}

static void model_download_progress_tick(void) {
#ifndef _WIN32
    if (g_dl_progress_fd < 0) return;
    char phases[32];
    ssize_t n = read(g_dl_progress_fd, phases, sizeof phases);
    for (ssize_t i = 0; i < n; i++)
        if (phases[i] == 'D' || phases[i] == 'V') g_dl_phase = phases[i];
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        close(g_dl_progress_fd); g_dl_progress_fd = -1;
    }
#endif
}

#include "dstudio_qwen_variants.c"
/* The Qwen variant a running or last staged download admitted, copied so a
 * later catalog reload cannot change what its progress measures. */
static qwen_variant g_dl_qwen;
static int g_dl_qwen_valid = 0;
static char  g_model_override[1024] = ""; /* explicit GGUF the user picked (rel to ds4 dir); "" = use the variant */
static char  g_skill[64] = "";            /* active user-authored skill id; "" = none */
static char  g_design_system[64] = "";    /* active design-system id (design only); "" = none */
#ifdef _WIN32
static DWORD g_child_win_pid = 0;
#endif

static const char *variant_rel(const char *v) {
    return (v && !strcmp(v, "pro")) ? MODEL_PRO : MODEL_FLASH;
}

static void model_download_details(const char *target, char *rel, size_t relsz,
                                   long long *expected_bytes) {
    const char *file = "";
    long long bytes = 0;
    if (!strcmp(target, "ds41f-q2")) {
        file = MODEL_DS41_1017_Q2; bytes = MODEL_DS41_1017_Q2_BYTES;
    } else if (!strcmp(target, "ds41f-q2-original")) {
        file = MODEL_DS41_Q2; bytes = MODEL_DS41_Q2_BYTES;
    } else if (!strcmp(target, "ds41f-q4")) {
        file = MODEL_DS41_Q4; bytes = MODEL_DS41_Q4_BYTES;
    } else if (!strcmp(target, "ds41f-vision")) {
        file = MODEL_DS41_VISION; bytes = MODEL_DS41_VISION_BYTES;
    } else if (!strcmp(target, "ds41f-1017-vision")) {
        file = MODEL_DS41_1017_VISION; bytes = MODEL_DS41_1017_VISION_BYTES;
    } else if (!strcmp(target, "ds4f-q2")) {
        file = "gguf/DeepSeek-V4-Flash-IQ2XXS-w2Q2K-AProjQ8-SExpQ8-OutQ8-chat-v2-imatrix-0731.gguf";
        bytes = 87000000000LL;
    } else if (!strcmp(target, "ds4f-q2-q4")) {
        file = "gguf/DeepSeek-V4-Flash-Layers37-42Q4KExperts-OtherExpertLayersIQ2XXSGateUp-Q2KDown-AProjQ8-SExpQ8-OutQ8-chat-v2-imatrix-fixed-0731.gguf";
        bytes = 98000000000LL;
    } else if (!strcmp(target, "ds4f-q4")) {
        file = "gguf/DeepSeek-V4-Flash-Q4KExperts-F16HC-F16Compressor-F16Indexer-Q8Attn-Q8Shared-Q8Out-chat-v2-imatrix-0731.gguf";
        bytes = 153000000000LL;
    } else if (!strcmp(target, "ds4f-mxfp4")) {
        file = "gguf/DeepSeek-V4-Flash-MXFP4Experts-F16HC-F16Compressor-F16Indexer-Q8Attn-Q8Shared-Q8Out-chat-v2-mxfp4-0731.gguf";
        bytes = 156000000000LL;
    } else if (!strcmp(target, "ds4f-dspark")) {
        file = MODEL_DSPARK_UPSTREAM; bytes = MODEL_DSPARK_EXPECTED_BYTES;
    } else if (!strcmp(target, "pro-q2-imatrix")) {
        file = MODEL_PRO; bytes = MODEL_PRO_EXPECTED_BYTES;
    } else if (!strcmp(target, "glm53-q2")) {
        file = MODEL_GLM53_Q2; bytes = MODEL_GLM53_Q2_EXPECTED_BYTES;
    } else if (!strcmp(target, "glm53-vision")) {
        file = MODEL_GLM53_VISION; bytes = MODEL_GLM53_VISION_EXPECTED_BYTES;
    } else if (!strcmp(target, "ds4f-vision-q2")) {
        file = MODEL_DSVISION_Q2; bytes = MODEL_DSVISION_Q2_EXPECTED_BYTES;
    } else if (!strcmp(target, "ds4f-vision-q2-q4")) {
        file = MODEL_DSVISION_Q2_Q4; bytes = MODEL_DSVISION_Q2_Q4_EXPECTED_BYTES;
    } else if (!strcmp(target, "ds4f-vision-mxfp4")) {
        file = MODEL_DSVISION_MXFP4; bytes = MODEL_DSVISION_MXFP4_EXPECTED_BYTES;
    } else if (!strcmp(target, "ds4f-vision-encoder")) {
        file = MODEL_DSVISION_ENCODER; bytes = MODEL_DSVISION_ENCODER_EXPECTED_BYTES;
    } else if (!strcmp(target, "ds4f-vision-dspark")) {
        file = MODEL_DSVISION_DSPARK; bytes = MODEL_DSVISION_DSPARK_EXPECTED_BYTES;
    } else if (!strcmp(target, "laguna-q4")) {
        file = MODEL_LAGUNA; bytes = 68000000000LL;
    } else if (!strcmp(target, "qwen38-q4k")) {
        file = MODEL_QWEN; bytes = MODEL_QWEN_BYTES;
    } else if (!strcmp(target, "qwen38-q2")) {
        file = MODEL_QWEN_Q2; bytes = MODEL_QWEN_Q2_BYTES;
    } else if (qwen_variant_by_id(target)) {
        /* Pinned Qwen variants: the selectable path and every required byte
         * (all GGUF parts plus the 27B projector, or the whole MLX folder). */
        const qwen_variant *v = qwen_variant_by_id(target);
        file = v->path; bytes = v->bytes;
    }
    cstr_copy(rel, relsz, file);
    if (expected_bytes) *expected_bytes = bytes;
}

static int model_download_is_ds41(const char *target) {
    return target && (!strcmp(target, "ds41f-q2") || !strcmp(target, "ds41f-q2-original") ||
                      !strcmp(target, "ds41f-q4") || !strcmp(target, "ds41f-vision") ||
                      !strcmp(target, "ds41f-1017-vision"));
}
static int model_download_uses_hf_artifacts(const char *target) {
    return model_download_is_ds41(target) || (target &&
        (!strcmp(target, "qwen38-q2") || !strcmp(target, "qwen38-q4k")));
}

/* Byte progress is not verification. Bind HF's opaque temporaries to the
 * pinned artifact digest; another download's large partial must not advance
 * this model. The control loop scans at most 512 cache names, not file bytes.
 * Duplicate retries contribute their maximum, never their sum. */
static long long ds41_download_bytes(const char *checkout, const char *target,
                                      int *has_partial) {
    static const struct {
        const char *file, *sha;
        long long limit;
    } artifacts[] = {
        {MODEL_DS41_1017_Q2, "5296e85ff64b42ecb62c8d0c0c54e1caa07e3df8e93112f2365ebbaed62ce93a", MODEL_DS41_1017_Q2_BYTES},
        {MODEL_DS41_Q4 ".part1", "6442b1f9224079662c02003c0ef9ef6be6e2aff509510f681dab9e6cc41df246", 480000000000LL},
        {MODEL_DS41_Q4 ".part2", "7c3e10646c918eeaffbc39305a75ec96117450262c61454ff194cef00d7617f0", 38596067328LL},
        {MODEL_DS41_VISION, "cc283f032b3e8b8d78aeb5fccaa14e97b859b0c53aae3cd6bffa690ddf0e9e15", MODEL_DS41_VISION_BYTES},
        {MODEL_QWEN_Q2, "b1b93fa69aca5f187b0fb813aca8f3ec1beb5cf8cf0bd38cf041b93e0b6ccac9", MODEL_QWEN_Q2_BYTES},
        {MODEL_QWEN, "680944460a8cbe93ba8b6d7b6107213ffb7e22320bd913000e563ca0a0f25a8a", MODEL_QWEN_BYTES},
        {MODEL_DS41_1017_VISION, "861f1097e8686111fa23dc4a6bf139fd0c4cc114db2f1b4090a267f7683c0dbf", MODEL_DS41_1017_VISION_BYTES},
        /* The original Q2 keeps its own digest so a partial started before
         * ds41f-q2 became the 1017 file stays visible and resumable. */
        {MODEL_DS41_Q2, "1ce6a8f8806205c13330d7ca287bd198331dc5ca35ccc5d8a9a92a188a6f6f42", MODEL_DS41_Q2_BYTES},
    };
    if (has_partial) *has_partial = 0;
    if (!model_download_uses_hf_artifacts(target)) return 0;
    int first = !strcmp(target, "ds41f-q2") ? 0 : !strcmp(target, "ds41f-q4") ? 1 :
                !strcmp(target, "ds41f-vision") ? 3 : !strcmp(target, "qwen38-q2") ? 4 :
                !strcmp(target, "ds41f-1017-vision") ? 6 : !strcmp(target, "ds41f-q2-original") ? 7 : 5;
    int end = first == 1 ? 3 : first + 1;
    long long present[sizeof artifacts / sizeof artifacts[0]] = {0}, final_bytes = 0;
    char final_rel[1024], file[DSTUDIO_PATH_MAX + 1100];
    long long expected = 0;
    model_download_details(target, final_rel, sizeof final_rel, &expected);
    struct stat st;
    snprintf(file, sizeof file, "%s/%s", checkout, final_rel);
    if (lstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
        final_bytes = st.st_size < expected ? st.st_size : expected;
    if (first == 1) {
        snprintf(file, sizeof file, "%s/%s.assembling", checkout, final_rel);
        if (lstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            if (has_partial) *has_partial = 1;
            if (st.st_size > final_bytes) final_bytes = st.st_size < expected ? st.st_size : expected;
        }
    }
    for (int i = first; i < end; i++) {
        snprintf(file, sizeof file, "%s/%s", checkout, artifacts[i].file);
        if (lstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            present[i] = st.st_size < artifacts[i].limit ? st.st_size : artifacts[i].limit;
            if (first == 1 && has_partial) *has_partial = 1;
        }
    }
    char cache[DSTUDIO_PATH_MAX + 64];
    snprintf(cache, sizeof cache, "%s/gguf/.cache/huggingface/download", checkout);
    DIR *dir = opendir(cache);
    if (dir) {
        struct dirent *de;
        size_t visited = 0;
        while (visited++ < 512 && (de = readdir(dir)) != NULL) {
            size_t n = strlen(de->d_name);
            if (n < 11 || strcmp(de->d_name + n - 11, ".incomplete")) continue;
            for (int i = first; i < end; i++) {
                char identity[68];
                snprintf(identity, sizeof identity, ".%s.", artifacts[i].sha);
                if (!strstr(de->d_name, identity)) continue;
                snprintf(file, sizeof file, "%s/%s", cache, de->d_name);
                if (lstat(file, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) continue;
                if (has_partial) *has_partial = 1;
                long long bytes = st.st_size < artifacts[i].limit ? st.st_size : artifacts[i].limit;
                if (bytes > present[i]) present[i] = bytes;
            }
        }
        closedir(dir);
    }
    long long total = 0;
    for (int i = first; i < end; i++) total += present[i];
    return total > final_bytes ? total : final_bytes;
}

static long long model_download_bytes_present(void) {
    if (!g_dl_rel[0]) return 0;
    const char *checkout = g_dl_directory[0] ? g_dl_directory : g_ds4_dir;
    if (g_dl_qwen_valid && !strcmp(g_dl_variant, g_dl_qwen.id))
        return qwen_download_bytes(checkout, &g_dl_qwen, NULL);
    if (model_download_uses_hf_artifacts(g_dl_variant)) return ds41_download_bytes(checkout, g_dl_variant, NULL);
    char full[2048], part[2060];
    snprintf(full, sizeof full, "%s/%s", checkout, g_dl_rel);
    snprintf(part, sizeof part, "%s.part", full);
    struct stat st;
    if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) return (long long)st.st_size;
    if (stat(part, &st) == 0 && S_ISREG(st.st_mode)) return (long long)st.st_size;

    /* Older managed checkouts may still contain Hugging Face's opaque
     * .incomplete file. Use the largest resumable copy immediately. */
    char cache[2048];
    snprintf(cache, sizeof cache, "%s/gguf/.cache/huggingface/download", checkout);
    DIR *d = opendir(cache);
    if (!d) return 0;
    long long best = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n < 11 || strcmp(de->d_name + n - 11, ".incomplete")) continue;
        char path[2300];
        snprintf(path, sizeof path, "%s/%s", cache, de->d_name);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if ((long long)st.st_size > best) best = (long long)st.st_size;
    }
    closedir(d);
    return best;
}

static long long hf_partial_bytes_in_checkout(const char *checkout) {
    char cache[2048];
    snprintf(cache, sizeof cache, "%s/gguf/.cache/huggingface/download", checkout);
    DIR *d = opendir(cache);
    if (!d) return 0;
    long long best = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n < 11 || strcmp(de->d_name + n - 11, ".incomplete")) continue;
        char path[2300];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", cache, de->d_name);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
            (long long)st.st_size > best)
            best = (long long)st.st_size;
    }
    closedir(d);
    return best;
}

static int paused_model_download(char *target, size_t targetsz,
                                 long long *bytes, long long *expected) {
    if (g_dl_pid > 0) return 0;
    /* Qwen downloads stay bound to the store of the last download. */
    const char *checkout = qwen_variant_by_id(g_dl_variant) && g_dl_directory[0]
        ? g_dl_directory : g_ds4_dir;
    long long qwen_bytes = 0;
    const qwen_variant *qwen_paused = qwen_paused_download(checkout, g_dl_variant, &qwen_bytes);
    if (qwen_paused) {
        cstr_copy(target, targetsz, qwen_paused->id);
        if (bytes) *bytes = qwen_bytes;
        if (expected) *expected = qwen_paused->bytes;
        return 1;
    }

    static const char *ds41_targets[] = {"ds41f-q2", "ds41f-q4", "ds41f-vision", "qwen38-q2", "qwen38-q4k",
                                         "ds41f-1017-vision", "ds41f-q2-original"};
    for (size_t i = 0; i < sizeof ds41_targets / sizeof ds41_targets[0]; i++) {
        const char *store = !strcmp(g_dl_variant, ds41_targets[i]) && g_dl_directory[0]
            ? g_dl_directory : g_ds4_dir;
        int partial = 0;
        long long have = ds41_download_bytes(store, ds41_targets[i], &partial);
        if (!partial) continue;
        char rel[1024], final[DSTUDIO_PATH_MAX + 1100];
        long long want;
        struct stat st;
        model_download_details(ds41_targets[i], rel, sizeof rel, &want);
        snprintf(final, sizeof final, "%s/%s", store, rel);
        if (lstat(final, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == want) continue;
        cstr_copy(target, targetsz, ds41_targets[i]);
        if (bytes) *bytes = have;
        if (expected) *expected = want;
        return 1;
    }

    /* Every main downloader target uses a stable, visible .part beside its
     * final GGUF. Find it after an app restart so Resume/Delete still work. */
    static const char *stable_targets[] = {
        "ds4f-q2", "ds4f-q2-q4", "ds4f-q4", "ds4f-mxfp4",
        "ds4f-dspark",
        "pro-q2-imatrix", "glm53-q2", "glm53-vision",
        "ds4f-vision-q2", "ds4f-vision-q2-q4", "ds4f-vision-mxfp4",
        "ds4f-vision-encoder", "ds4f-vision-dspark",
    };
    for (size_t i = 0; i < sizeof stable_targets / sizeof stable_targets[0]; i++) {
        char rel[1100], final[DSTUDIO_PATH_MAX + 1100], part[DSTUDIO_PATH_MAX + 1110];
        long long want = 0;
        struct stat st;
        model_download_details(stable_targets[i], rel, sizeof rel, &want);
        if (!rel[0] || want <= 0) continue;
        snprintf(final, sizeof final, "%s/%s", g_ds4_dir, rel);
        if (stat(final, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) continue;
        snprintf(part, sizeof part, "%s.part", final);
        if (stat(part, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        cstr_copy(target, targetsz, stable_targets[i]);
        if (bytes) *bytes = (long long)st.st_size;
        if (expected) *expected = want;
        return 1;
    }

    struct {
        const char *dirname;
        const char *target;
        const char *final_rel;
        long long expected;
    } managed[] = {
        { DS4_LAGUNA_DIR_NAME, "laguna-q4", MODEL_LAGUNA, 68000000000LL },
    };
    for (size_t i = 0; i < sizeof managed / sizeof managed[0]; i++) {
        char checkout[DSTUDIO_PATH_MAX], final[DSTUDIO_PATH_MAX + 1100];
        snprintf(checkout, sizeof checkout, "%s/%s", g_web_dir, managed[i].dirname);
        if (managed[i].final_rel[0]) {
            snprintf(final, sizeof final, "%s/%s", checkout, managed[i].final_rel);
            struct stat st;
            if (stat(final, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) continue;
        }
        long long have = hf_partial_bytes_in_checkout(checkout);
        if (managed[i].final_rel[0]) {
            char part[DSTUDIO_PATH_MAX + 1110];
            struct stat st;
            snprintf(part, sizeof part, "%s.part", final);
            if (stat(part, &st) == 0 && S_ISREG(st.st_mode) &&
                (long long)st.st_size > have)
                have = (long long)st.st_size;
        }
        if (have <= 0) continue;
        cstr_copy(target, targetsz, managed[i].target);
        if (bytes) *bytes = have;
        if (expected) *expected = managed[i].expected;
        return 1;
    }
    return 0;
}

static int name_has_suffix(const char *name, const char *suffix) {
    size_t n = strlen(name), s = strlen(suffix);
    return n >= s && !strcmp(name + n - s, suffix);
}

/* Hugging Face Hub 1.19 creates a process-unique temporary file and opens it
 * with "wb", so invoking `hf download` again does not resume a stopped local-dir
 * transfer. Promote the largest legacy temporary to one stable curl .part file. */
static int prepare_laguna_resumable_partial(const char *checkout,
                                            char *part, size_t partsz,
                                            char *final, size_t finalsz) {
    snprintf(final, finalsz, "%s/%s", checkout, MODEL_LAGUNA);
    snprintf(part, partsz, "%s.part", final);
    char gguf[DSTUDIO_PATH_MAX + 16];
    snprintf(gguf, sizeof gguf, "%s/gguf", checkout);
    if (mkdir(gguf, 0755) != 0 && errno != EEXIST) return 0;

    struct stat st;
    long long stable_size = (stat(part, &st) == 0 && S_ISREG(st.st_mode))
                          ? (long long)st.st_size : 0;
    char cache[DSTUDIO_PATH_MAX + 64], best_path[DSTUDIO_PATH_MAX + 400] = "";
    snprintf(cache, sizeof cache, "%s/gguf/.cache/huggingface/download", checkout);
    DIR *d = opendir(cache);
    long long best_size = 0;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!name_has_suffix(de->d_name, ".incomplete")) continue;
            char path[DSTUDIO_PATH_MAX + 400];
            snprintf(path, sizeof path, "%s/%s", cache, de->d_name);
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if ((long long)st.st_size > best_size) {
                best_size = (long long)st.st_size;
                cstr_copy(best_path, sizeof best_path, path);
            }
        }
        closedir(d);
    }
    if (best_path[0] && best_size > stable_size) {
        if (stable_size > 0 && unlink(part) != 0) return 0;
        if (rename(best_path, part) != 0) return 0;
    }
    return 1;
}

#ifndef _WIN32
static int child_verify_sha256(const char *path, const char *expected) {
    if (!expected || !expected[0]) return 1;
    int fds[2];
    if (pipe(fds) != 0) return 0;
    pid_t hash_pid = fork();
    if (hash_pid < 0) {
        close(fds[0]); close(fds[1]);
        return 0;
    }
    if (hash_pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[1]);
        execlp("shasum", "shasum", "-a", "256", path, (char *)NULL);
        execlp("sha256sum", "sha256sum", path, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    char prefix[65] = {0}, chunk[512];
    size_t captured = 0;
    int read_failed = 0;
    for (;;) {
        ssize_t n = read(fds[0], chunk, sizeof chunk);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            read_failed = 1;
            break;
        }
        size_t take = (size_t)n;
        if (take > 64 - captured) take = 64 - captured;
        if (take > 0) {
            memcpy(prefix + captured, chunk, take);
            captured += take;
        }
    }
    close(fds[0]);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(hash_pid, &status, 0); } while (waited < 0 && errno == EINTR);
    return !read_failed && captured == 64 && waited == hash_pid &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
           !memcmp(prefix, expected, 64);
}

static int child_curl_resumable(const char *part, const char *final,
                                const char *url, long long expected_bytes,
                                const char *expected_sha256) {
    struct stat st;
    if (stat(final, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        if ((expected_bytes <= 0 || (long long)st.st_size == expected_bytes) &&
            child_verify_sha256(final, expected_sha256))
            return 0;
        return 1;
    }
    if (stat(part, &st) == 0 && S_ISREG(st.st_mode)) {
        if (expected_bytes > 0 && (long long)st.st_size > expected_bytes) return 1;
        if (expected_bytes > 0 && (long long)st.st_size == expected_bytes) {
            if (!child_verify_sha256(part, expected_sha256)) return 1;
            return rename(part, final) == 0 ? 0 : 1;
        }
    }
    pid_t curl_pid = fork();
    if (curl_pid < 0) return 1;
    if (curl_pid == 0) {
        const char *token = getenv("HF_TOKEN");
        if (token && token[0]) {
            char auth[2300];
            snprintf(auth, sizeof auth, "Authorization: Bearer %s", token);
            execlp("curl", "curl", "-L", "--fail", "--show-error", "--retry", "5",
                   "--retry-all-errors", "--continue-at", "-", "--output", part,
                   "-H", auth, url, (char *)NULL);
        } else {
            execlp("curl", "curl", "-L", "--fail", "--show-error", "--retry", "5",
                   "--retry-all-errors", "--continue-at", "-", "--output", part,
                   url, (char *)NULL);
        }
        _exit(127);
    }
    int status = 0;
    pid_t waited;
    do { waited = waitpid(curl_pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != curl_pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return 1;
    if (stat(part, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return 1;
    if (expected_bytes > 0 && (long long)st.st_size != expected_bytes) return 1;
    if (!child_verify_sha256(part, expected_sha256)) return 1;
    return rename(part, final) == 0 ? 0 : 1;
}

static int child_download_laguna_resumable(const char *checkout) {
    char part[DSTUDIO_PATH_MAX + 1100], final[DSTUDIO_PATH_MAX + 1100];
    if (!prepare_laguna_resumable_partial(checkout, part, sizeof part,
                                          final, sizeof final))
        return 1;
    const char *url =
        "https://huggingface.co/poolside/Laguna-S-2.1-GGUF/resolve/"
        "706fa69799926b6afde1af9e24ca2a4923f110a1/"
        "laguna-s-2.1-Q4_K_M.gguf?download=true";
    return child_curl_resumable(part, final, url, 0, NULL);
}
#else
/* Model download scripts are not available in the Windows portable build yet
 * (api_model_download returns 501 on _WIN32).  Keep tiny stubs so the rest of
 * the translation unit compiles on MinGW, where fork()/execlp() do not exist. */
static int child_verify_sha256(const char *path, const char *expected) {
    (void)path; (void)expected;
    return 0;
}
static int child_curl_resumable(const char *part, const char *final,
                                const char *url, long long expected_bytes,
                                const char *expected_sha256) {
    (void)part; (void)final; (void)url;
    (void)expected_bytes; (void)expected_sha256;
    return 1;
}
static int child_download_laguna_resumable(const char *checkout) {
    (void)checkout;
    return 1;
}
#endif

static long long delete_stable_model_partial(const char *checkout,
                                             const char *rel, int *failed) {
    char part[DSTUDIO_PATH_MAX + 1110];
    snprintf(part, sizeof part, "%s/%s.part", checkout, rel);
    struct stat st;
    if (stat(part, &st) != 0) {
        if (errno != ENOENT) *failed = 1;
        return 0;
    }
    if (!S_ISREG(st.st_mode)) {
        *failed = 1;
        return 0;
    }
    long long bytes = (long long)st.st_size;
    if (unlink(part) != 0) {
        *failed = 1;
        return 0;
    }
    return bytes;
}

static long long delete_laguna_partial_files(const char *checkout, int *failed) {
    long long removed_bytes = 0;
    char final[DSTUDIO_PATH_MAX + 1100], part[DSTUDIO_PATH_MAX + 1110];
    snprintf(final, sizeof final, "%s/%s", checkout, MODEL_LAGUNA);
    snprintf(part, sizeof part, "%s.part", final);
    struct stat st;
    if (stat(part, &st) == 0 && S_ISREG(st.st_mode)) {
        if (unlink(part) == 0) removed_bytes += (long long)st.st_size;
        else *failed = 1;
    }
    char cache[DSTUDIO_PATH_MAX + 64];
    snprintf(cache, sizeof cache, "%s/gguf/.cache/huggingface/download", checkout);
    DIR *d = opendir(cache);
    if (!d) return removed_bytes;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!name_has_suffix(de->d_name, ".incomplete") &&
            !name_has_suffix(de->d_name, ".lock")) continue;
        char path[DSTUDIO_PATH_MAX + 400];
        snprintf(path, sizeof path, "%s/%s", cache, de->d_name);
        long long size = 0;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) size = (long long)st.st_size;
        if (unlink(path) == 0) removed_bytes += size;
        else if (errno != ENOENT) *failed = 1;
    }
    closedir(d);
    return removed_bytes;
}
/* The GGUF the engine loads: the user's explicit pick, else the variant default. */
static const char *current_model_rel(void) {
    return g_model_override[0] ? g_model_override : variant_rel(g_variant);
}
static int model_file_is_glm(const char *rel) {
    const char *base = strrchr(rel, '/');
    return strstr(base ? base + 1 : rel, "GLM") != NULL;
}
static int model_is_glm(void) { return model_file_is_glm(current_model_rel()); }
static int model_file_is_deepseek41(const char *rel) {
    if (!rel) return 0;
    const char *base = strrchr(rel, '/');
    const char *name = base ? base + 1 : rel;
    return mem_contains_ci(name, strlen(name), "deepseek-v4.1-flash-");
}
static int model_file_is_deepseek_vision(const char *rel) {
    const char *base = strrchr(rel, '/');
    const char *name = base ? base + 1 : rel;
    return mem_contains_ci(name, strlen(name), "deepseek-v4-flash-vision-exp");
}
static int model_file_is_auxiliary(const char *name) {
    if (!name) return 0;
    size_t len = strlen(name);
    return mem_contains_ci(name, len, "dspark-support") ||
           mem_contains_ci(name, len, "qwen3.8-27b-mmproj-") ||
           (mem_contains_ci(name, len, "qwen3.8") &&
            (mem_contains_ci(name, len, "-ple-") || mem_contains_ci(name, len, "-mtp."))) ||
           mem_contains_ci(name, len, "glm-5.3-flash-vision-encoder") ||
           mem_contains_ci(name, len, "deepseek-v4.1-flash-vision") ||
           mem_contains_ci(name, len, "deepseek-v4.1-flash-1017-vision") ||
           mem_contains_ci(name, len, "deepseek-v4-flash-vision-encoder") ||
           qwen_gguf_component_name(name); /* another part of a split Qwen GGUF */
}
/* An MLX model is one of the pinned folders in scripts/qwen-variants.json. */
static int model_file_is_mlx(const char *rel) {
    const qwen_variant *v = qwen_variant_for_rel(rel);
    return v && v->engine == QWEN_ENGINE_MLX;
}
/* Only the publishers' own weights are offered. Abliterated or otherwise
 * safety-removed derivatives are refused even when a file is already on disk;
 * the file itself is left untouched. */
static int model_file_is_modified_weights(const char *name) {
    size_t len = strlen(name);
    return mem_contains_ci(name, len, "abliterat") || mem_contains_ci(name, len, "uncensor") ||
           mem_contains_ci(name, len, "jailbreak") || mem_contains_ci(name, len, "heretic");
}
static int model_file_is_supported(const char *name) {
    if (!name) return 0;
    if (model_file_is_modified_weights(name)) return 0;
    if (!strncmp(name, "mlx/", 4)) return model_file_is_mlx(name);
    size_t len = strlen(name);
    if (model_file_is_auxiliary(name)) return 0;
    if (model_file_is_deepseek41(name)) {
#ifndef __APPLE__
        return 0; /* Upstream V4.1 currently implements Metal only. */
#else
        const char *base = strrchr(name, '/');
        return !strcmp(base ? base + 1 : name, &MODEL_DS41_Q2[5]) ||
               !strcmp(base ? base + 1 : name, &MODEL_DS41_Q4[5]) ||
               !strcmp(base ? base + 1 : name, &MODEL_DS41_1017_Q2[5]);
#endif
    }
    /* The Qwen checkpoints run on DStudio's llama.cpp engine; only the
     * pinned files of scripts/qwen-variants.json are admitted. */
    if (mem_contains_ci(name, len, "qwen3.8-27b") || mem_contains_ci(name, len, "qwen3.6") ||
        mem_contains_ci(name, len, "qwen3.5")) {
        const qwen_variant *v = qwen_variant_for_rel(name);
        return v && v->engine == QWEN_ENGINE_LLAMA;
    }
    if (!mem_contains_ci(name, len, "glm")) return 1;
    return mem_contains_ci(name, len, "glm-5.3");
}
static int model_file_is_laguna(const char *rel) {
    const char *base = strrchr(rel, '/');
    const char *name = base ? base + 1 : rel;
    return mem_contains_ci(name, strlen(name), "laguna");
}
static int model_is_laguna(void) { return model_file_is_laguna(current_model_rel()); }
static int model_file_is_qwen35(const char *name) {
    return name && mem_contains_ci(name, strlen(name), "qwen3.6-35b-a3b");
}
static int model_file_is_qwen38(const char *rel) {
    return rel && mem_contains_ci(rel, strlen(rel), "qwen3.8-flash-next");
}
static int model_is_qwen38(void) {
    return model_file_is_qwen38(current_model_rel());
}
/* gguf/<projector> of a pinned 27B GGUF variant; MLX 27B is text only. */
static const char *qwen_projector_rel(const char *rel) {
    static char projector[112];
    const qwen_variant *v = qwen_variant_for_rel(rel);
    if (!v || v->engine != QWEN_ENGINE_LLAMA || !v->projector) return NULL;
    snprintf(projector, sizeof projector, "gguf/%s", v->files[v->parts].name);
    return projector;
}
/* DStudio's engines are ds4 main, Laguna, llama.cpp and MLX; only main and
 * Laguna are ds4-family checkouts. Every checkout DStudio installed carries
 * the .dstudio-source.json receipt naming its engine. A receipt naming any
 * other engine marks a checkout that is never offered, selected, patched or
 * rebuilt; its files are left untouched. A checkout without a receipt (for
 * example the user's own clone) is judged by its contents, as before. The
 * read is bounded and happens only for the active and fixed sibling folders. */
static int checkout_engine_unsupported(const char *dir) {
    char path[DSTUDIO_PATH_MAX + 32];
    int n = snprintf(path, sizeof path, "%s/.dstudio-source.json", dir);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char buf[16384];
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = '\0';
    char engine[64] = "";
    /* A receipt that names no engine is not one DStudio wrote: refuse it. */
    if (!json_get_string(buf, "engine", engine, sizeof engine) || !engine[0]) return 1;
    return strcmp(engine, "main") && strcmp(engine, "laguna");
}
/* Pinned local Qwen checkpoints served by the DStudio-owned llama-server
 * (bundled llama.cpp). The main ds4 installation supplies gguf/ and the
 * DStudio tools frontend; llama.cpp alone opens these weights. */
#ifdef __APPLE__
#define RESIDENT_MEMORY_NOTE "llama.cpp maps the weights into Metal memory; no expert SSD streaming or disk KV cache"
#else
#define RESIDENT_MEMORY_NOTE "llama.cpp fits layers to free GPU memory and runs the rest on CPU; no expert SSD streaming or disk KV cache (untested on this platform)"
#endif
#define RESIDENT_MLX_MEMORY_NOTE "MLX keeps the weights in unified memory; no expert SSD streaming or disk KV cache"
static int model_file_is_mlx(const char *rel);
static const char *resident_memory_note(const char *rel) {
    return model_file_is_mlx(rel) ? RESIDENT_MLX_MEMORY_NOTE : RESIDENT_MEMORY_NOTE;
}
static int model_file_is_resident(const char *rel) {
    return !model_file_is_modified_weights(rel ? rel : "") && qwen_variant_for_rel(rel) != NULL;
}
/* The alias a resident server reports names the family and engine: every
 * quantization of one family shares its chat template and tool format. The
 * admitted path, not the alias, identifies the quantization at readiness. */
static const char *resident_model_id(const char *rel) {
    const qwen_variant *v = qwen_variant_for_rel(rel);
    if (v && v->family == QWEN_FAMILY_27) return v->engine == QWEN_ENGINE_MLX ? "qwen3.8-27b-mlx" : "qwen3.8-27b";
    return v && v->engine == QWEN_ENGINE_MLX ? "qwen3.6-35b-a3b-mlx" : "qwen3.6-35b-a3b";
}
static const char *resident_model_label(const char *rel) {
    const qwen_variant *v = qwen_variant_for_rel(rel);
    return v ? qwen_variant_label(v) : "Qwen3.6-35B-A3B";
}
/* Qwen models the ds4 engine itself runs; the llama.cpp ones are separate. */
static int model_is_qwen(void) { return model_is_qwen38(); }
static int checkout_is_laguna(const char *dir) {
    const char *base = strrchr(dir, '/');
    if (!strcmp(base ? base + 1 : dir, DS4_LAGUNA_DIR_NAME)) return 1;
    char branch[128]; git_branch_of(dir, branch, sizeof branch);
    return !strcmp(branch, "laguna-s2.1");
}
/* The same capability decision is used on a private launch candidate and at
 * spawn. Reject before stopping a working runtime, admitting a task, or resetting
 * pending steering. Both Qwen MoE runtimes have explicit structured Agent/Cowork
 * patches; the independent Design runtime still needs its own adapter. */
static int native_launch_mode_supported(int mode, const char *model_rel,
                                       int remote, char *err, size_t errsz) {
    if (remote || mode == ENGINE_SERVER) return 1;
    /* llama.cpp models: Agent/Cowork use structured tool calls; Design uses
     * its remote adapter, whose DSML tool calls travel as plain text, exactly
     * as with a cloud model. */
    if (model_file_is_resident(model_rel)) return 1;
    if (model_file_is_qwen38(model_rel) && (mode == ENGINE_AGENT || mode == ENGINE_COWORK)) return 1;
    if (!model_file_is_qwen35(model_rel) && !model_file_is_qwen38(model_rel) &&
        !checkout_engine_unsupported(g_ds4_dir)) return 1;
    snprintf(err, errsz,
             "The selected Qwen model's structured %s adapter is not implemented",
             mode == ENGINE_DESIGN ? "Design" : "Agent/Cowork");
    return 0;
}
/* A llama.cpp model is reached over RPC: the tools frontend holds no engine
 * session that /save could checkpoint. Conversations remain saved separately. */
/* Saved sessions for the current piped runtime. Native ds4 keeps KV
 * checkpoints. The native Agent/Cowork/Design runtimes on a resident
 * llama.cpp/MLX model (or a LAN host) save their transcript instead
 * (remote-agent.cfrag, ds4_design.c) and the model server prefills it again
 * after a restore. The pi/OpenCode harnesses have no saved sessions there. */
static int agent_disk_checkpoints_supported(void) {
    if (!MODE_IS_PIPED(g_mode)) return 0;
    if (g_remote_base_url[0] || !model_file_is_resident(current_model_rel())) return 1;
    return g_mode == ENGINE_COWORK || g_mode == ENGINE_DESIGN || (g_mode == ENGINE_AGENT && !g_harness[0]);
}
static int model_is_flash(void) {
    const char *rel = current_model_rel();
    const char *base = strrchr(rel, '/');
    const char *name = base ? base + 1 : rel;
    return mem_contains_ci(name, strlen(name), "deepseek-v4-flash");
}
static int file_present_in_dir(const char *dir, const char *rel) {
    char full[2048];
    snprintf(full, sizeof full, "%s/%s", dir ? dir : "", rel ? rel : "");
    struct stat st;
    return stat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static int file_present(const char *rel) {
    return file_present_in_dir(g_ds4_dir, rel);
}

/* A selectable model: a GGUF file, or an MLX folder (a directory, possibly a
 * link to an existing copy, holding config.json). Presence is not readiness;
 * the resident launch revalidates the identities it depends on. */
static int model_rel_present(const char *rel) {
    if (!model_file_is_mlx(rel)) return file_present(rel);
    char full[2048]; struct stat st;
    snprintf(full, sizeof full, "%s/%s", g_ds4_dir, rel);
    if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    snprintf(full, sizeof full, "%s/%s/config.json", g_ds4_dir, rel);
    return stat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

/* Native GLM and DeepSeek Vision-Exp are upstream Metal/CUDA/ROCm paths.
 * DStudio's Windows portable runtime remains CPU-only, so do not advertise or
 * pass an encoder there even if a copied file happens to exist. */
static int native_glm_vision_installed(void) {
#ifdef _WIN32
    return 0;
#else
    return file_present(MODEL_GLM53_VISION);
#endif
}

static int native_deepseek_vision_installed(void) {
#ifdef _WIN32
    return 0;
#else
    return file_present(MODEL_DSVISION_ENCODER);
#endif
}

/* Identity even when missing: installing an encoder during preparation changes
 * the candidate's input capabilities and must be revalidated before publication. */
static const char *native_vision_encoder_rel_for_model(const char *model_rel) {
#ifdef _WIN32
    (void)model_rel;
#else
    if (qwen_projector_rel(model_rel)) return qwen_projector_rel(model_rel);
#ifdef __APPLE__
    if (model_file_is_deepseek41(model_rel)) {
        /* Each checkpoint only pairs with its own sidecar. */
        const char *base = strrchr(model_rel, '/');
        return mem_contains_ci(base ? base + 1 : model_rel, strlen(base ? base + 1 : model_rel),
                               "deepseek-v4.1-flash-1017-")
                   ? MODEL_DS41_1017_VISION : MODEL_DS41_VISION;
    }
#endif
    if (model_file_is_glm(model_rel)) return MODEL_GLM53_VISION;
    if (model_file_is_deepseek_vision(model_rel)) return MODEL_DSVISION_ENCODER;
#endif
    return NULL;
}
/* The download target of the native vision encoder a downloadable model needs,
 * or NULL. It is derived from the encoder the runtime requires for that model
 * file, so download pairing and runtime pairing cannot disagree (each DeepSeek
 * V4.1 checkpoint, for example, needs its own sidecar). Support files such as
 * DSpark are not models and get no encoder. */
static const char *model_download_vision_companion(const char *target) {
    static const char *const models[] = {
        "ds41f-q2", "ds41f-q2-original", "ds41f-q4",
        "ds4f-vision-q2", "ds4f-vision-q2-q4", "ds4f-vision-mxfp4", "glm53-q2",
    };
    static const char *const encoders[] = {
        "ds41f-1017-vision", "ds41f-vision", "ds4f-vision-encoder", "glm53-vision",
    };
    int model = 0;
    for (size_t i = 0; target && i < sizeof models / sizeof models[0]; i++)
        if (!strcmp(target, models[i])) model = 1;
    if (!model) return NULL;
    char rel[1024], encoder[1024];
    long long bytes = 0;
    model_download_details(target, rel, sizeof rel, &bytes);
    const char *needed = native_vision_encoder_rel_for_model(rel);
    for (size_t i = 0; needed && i < sizeof encoders / sizeof encoders[0]; i++) {
        model_download_details(encoders[i], encoder, sizeof encoder, &bytes);
        if (!strcmp(encoder, needed)) return encoders[i];
    }
    return NULL;
}
static const char *native_selected_vision_encoder(void) {
    const char *rel = native_vision_encoder_rel_for_model(current_model_rel());
    return rel && file_present(rel) ? rel : NULL;
}

static unsigned long long dstudio_physical_memory_bytes(void) {
#ifdef _WIN32
    MEMORYSTATUSEX st;
    memset(&st, 0, sizeof st);
    st.dwLength = sizeof st;
    if (GlobalMemoryStatusEx(&st)) return (unsigned long long)st.ullTotalPhys;
    return 0;
#elif defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &len, NULL, 0) == 0) return (unsigned long long)mem;
    return 0;
#else
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) return (unsigned long long)pages * (unsigned long long)page_size;
    return 0;
#endif
}

static long long model_rel_file_size(const char *rel) {
    char full[2048];
    snprintf(full, sizeof full, "%s/%s", g_ds4_dir, rel);
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    return (long long)st.st_size;
}

static long long current_model_file_size(void) {
    return model_rel_file_size(current_model_rel());
}

static const char *dspark_rel_for_model(const char *model_rel) {
    const char *base = strrchr(model_rel, '/');
    const char *name = base ? base + 1 : model_rel;
    if (mem_contains_ci(name, strlen(name), "deepseek-v4-flash-vision-exp")) return MODEL_DSVISION_DSPARK;
    return MODEL_DSPARK_UPSTREAM;
}
static const char *current_dspark_rel(void) { return dspark_rel_for_model(current_model_rel()); }

static long long current_dspark_file_size(void) {
    char full[2048];
    snprintf(full, sizeof full, "%s/%s", g_ds4_dir, current_dspark_rel());
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    return (long long)st.st_size;
}

static long long sysctl_iogpu_wired_limit_mb(void) {
#ifdef __APPLE__
    int64_t v = 0;
    size_t len = sizeof v;
    if (sysctlbyname("iogpu.wired_limit_mb", &v, &len, NULL, 0) == 0) {
        if (len == sizeof(int)) {
            int vi = 0;
            memcpy(&vi, &v, sizeof vi);
            return (long long)vi;
        }
        return (long long)v;
    }
    int vi = 0;
    len = sizeof vi;
    if (sysctlbyname("iogpu.wired_limit_mb", &vi, &len, NULL, 0) == 0) return (long long)vi;
#endif
    return -1;
}

/* Exact DwarfStar Metal graph allocation for DeepSeek V4 Flash with the
 * launcher's 1024-token prefill chunk. Keep this deliberately local and
 * shape-specific: it lets the launcher reject/adjust a configuration before
 * Metal falls back to page-faulting an oversized model on unified memory. */
static unsigned long long flash_context_memory_bytes(int ctx_size) {
    const unsigned long long ctx = ctx_size > 0 ? (unsigned long long)ctx_size : 1ull;
    const unsigned long long prefill_cap = ctx < 1024ull ? ctx : 1024ull;
    unsigned long long raw_cap = 128ull + prefill_cap;
    if (raw_cap > ctx) raw_cap = ctx;
    raw_cap = (raw_cap + 255ull) & ~255ull;
    if (raw_cap > 8192ull) raw_cap = 8192ull;
    if (raw_cap < 128ull) raw_cap = ctx < 128ull ? ctx : 128ull;

    const unsigned long long comp4 = ctx / 4ull + 2ull;
    const unsigned long long comp128 = ctx / 128ull + 2ull;
    const unsigned long long raw = 43ull * raw_cap * 512ull * 4ull;
    const unsigned long long compressed =
        21ull * comp4 * (512ull * 2ull + 128ull * 4ull) +
        20ull * comp128 * 512ull * 2ull;
    const unsigned long long scratch =
        2ull * comp4 * prefill_cap * 4ull +
        (prefill_cap / 4ull + 2ull) * 512ull * 4ull;
    return raw + compressed + scratch;
}

static unsigned long long local_metal_budget_bytes(void) {
#ifdef __APPLE__
    const unsigned long long mib = 1024ull * 1024ull;
    const unsigned long long gib = 1024ull * mib;
    const long long wired_mb = sysctl_iogpu_wired_limit_mb();
    unsigned long long budget = wired_mb > 0 ? (unsigned long long)wired_mb * mib : 0;
    const unsigned long long physical = dstudio_physical_memory_bytes();
    const unsigned long long physical_budget = physical > 8ull * gib ? physical - 8ull * gib : 0;
    if (budget == 0 || (physical_budget != 0 && physical_budget < budget)) budget = physical_budget;
    return budget;
#else
    return 0;
#endif
}

static unsigned long long flash_required_memory_bytes(int ctx_size,
                                                       unsigned long long model_bytes,
                                                       unsigned long long support_bytes) {
    const unsigned long long gib = 1024ull * 1024ull * 1024ull;
    return model_bytes + support_bytes + flash_context_memory_bytes(ctx_size) + 4ull * gib;
}

static int flash_largest_safe_context(int requested_ctx,
                                      unsigned long long model_bytes,
                                      unsigned long long support_bytes,
                                      unsigned long long budget) {
    static const int contexts[] = {
        1048576, 524288, 262144, 131072, 65536, 32768, 16384, 8192
    };
    for (size_t i = 0; i < sizeof contexts / sizeof contexts[0]; i++) {
        if (contexts[i] > requested_ctx) continue;
        if (flash_required_memory_bytes(contexts[i], model_bytes, support_bytes) <= budget)
            return contexts[i];
    }
    return 0;
}

static int flash_config_fits_metal(const engine_cfg *cfg, int with_dspark,
                                   unsigned long long *required_out,
                                   unsigned long long *budget_out) {
    const long long model_bytes = current_model_file_size();
    const long long support_bytes = with_dspark ? current_dspark_file_size() : 0;
    const unsigned long long budget = local_metal_budget_bytes();
    if (required_out) *required_out = 0;
    if (budget_out) *budget_out = budget;
    if (!cfg || !model_is_flash() || model_bytes <= 0 || budget == 0 ||
        (with_dspark && support_bytes <= 0)) return 0;
    const unsigned long long required = flash_required_memory_bytes(
        cfg->ctx, (unsigned long long)model_bytes,
        with_dspark ? (unsigned long long)support_bytes : 0ull);
    if (required_out) *required_out = required;
    return required <= budget;
}

/* Preflight a Flash/DSpark configuration before spawning. Plain DS4 must
 * preserve the requested context when explicit expert SSD streaming is off:
 * Metal uses full residency when it fits and its existing lazy mmap path
 * otherwise. Context reduction is a quality regression, so the largest fully
 * resident context is diagnostic information only. DSpark is never silently
 * removed for capacity: an oversized pair pauses for explicit confirmation. */
static int normalize_flash_memory_request(engine_cfg *cfg, int remote_model,
                                         const char *model_rel, int *dspark_enabled,
                                         int allow_over_budget_dspark,
                                         char *note, size_t notesz,
                                         unsigned long long *required_out,
                                         unsigned long long *budget_out) {
    if (note && notesz) note[0] = '\0';
    if (required_out) *required_out = 0;
    if (budget_out) *budget_out = 0;
    const char *base = strrchr(model_rel, '/');
    const char *name = base ? base + 1 : model_rel;
    const int is_flash = mem_contains_ci(name, strlen(name), "deepseek-v4-flash");
    /* Preflight rejects unsupported requests for these engines. Do not erase
     * an explicit unsupported request before native_launch_preflight sees it. */
    if (!remote_model && (model_file_is_resident(model_rel) ||
                          model_file_is_deepseek41(model_rel))) return 1;
    /* DSpark is an external DeepSeek Flash draft model. GLM 5.3 has its own
     * integrated MTP block, so a persisted DSpark toggle must never attach a
     * DeepSeek support GGUF to GLM (or to another model family). */
    if (cfg && !remote_model && !is_flash && *dspark_enabled) {
        *dspark_enabled = 0;
        if (note && notesz)
            snprintf(note, notesz,
                     "DSpark disabled because it is only compatible with DeepSeek V4 Flash");
    }
#ifndef __APPLE__
    (void)cfg; (void)remote_model; (void)allow_over_budget_dspark;
    return 1;
#else
    if (!cfg || remote_model || !is_flash) return 1;
    const long long model_bytes = model_rel_file_size(model_rel);
    const unsigned long long budget = local_metal_budget_bytes();
    if (model_bytes <= 0 || budget == 0) return 1;
    const int requested_ctx = cfg->ctx;
    unsigned long long required = 0;
    const char *support_rel = dspark_rel_for_model(model_rel);
    const long long support_bytes = *dspark_enabled ? model_rel_file_size(support_rel) : 0;
    if (*dspark_enabled && support_bytes > 0)
        required = flash_required_memory_bytes(cfg->ctx, (unsigned long long)model_bytes,
                                               (unsigned long long)support_bytes);

    if (*dspark_enabled && required > budget) {
        /* A missing support checkpoint is diagnosed precisely by spawn_*.
         * When both sizes and the Metal budget are known, exceeding the
         * estimate is a user choice: never silently rewrite the DSpark
         * preference. The first request is a non-destructive preflight; a
         * second request carrying the explicit confirmation launches the
         * exact requested configuration. */
        if (required > 0 && budget > 0) {
            if (required_out) *required_out = required;
            if (budget_out) *budget_out = budget;
            const double required_gib = (double)required / (1024.0 * 1024.0 * 1024.0);
            const double budget_gib = (double)budget / (1024.0 * 1024.0 * 1024.0);
            if (!allow_over_budget_dspark) {
                if (note && notesz)
                    snprintf(note, notesz,
                             "DSpark needs the main model, its support model and the requested context at the same time (estimated %.1f GiB), which exceeds this Mac's %.1f GiB Metal memory budget. macOS may page heavily or terminate the engine.",
                             required_gib, budget_gib);
                return 0;
            }
            if (note && notesz)
                snprintf(note, notesz,
                         "Starting DSpark by user confirmation despite an estimated %.1f GiB requirement exceeding the %.1f GiB Metal memory budget",
                         required_gib, budget_gib);
        }
    }

    const int mapped = !*dspark_enabled &&
        cfg->ssd_streaming != SSD_STREAMING_ON &&
        flash_required_memory_bytes(cfg->ctx, (unsigned long long)model_bytes, 0) > budget;
    if (note && notesz && mapped) {
        const int resident_ctx = flash_largest_safe_context(
            requested_ctx,
            model_bytes > 0 ? (unsigned long long)model_bytes : 0ull,
            0, budget);
        if (resident_ctx > 0) {
            snprintf(note, notesz,
                     "Preserving the requested %d-token context through DS4's lazy memory-mapped path with explicit SSD streaming off (%d tokens is the largest estimated fully resident context)",
                     requested_ctx, resident_ctx);
        } else {
            snprintf(note, notesz,
                     "Preserving the requested %d-token context through DS4's lazy memory-mapped path with explicit SSD streaming off",
                     requested_ctx);
        }
    }
    return 1;
#endif
}

static int model_ssd_streaming(const engine_cfg *cfg, int remote_model,
                               const char *model_rel, int dspark_enabled,
                               char *reason, size_t reasonsz,
                               char *err, size_t errsz) {
    if (reason && reasonsz) reason[0] = '\0';
    if (err && errsz) err[0] = '\0';
    if (!remote_model && model_file_is_resident(model_rel)) {
        if (cfg && cfg->ssd_streaming == SSD_STREAMING_ON) {
            snprintf(err, errsz, "%s runs on %s, which has no expert SSD streaming; set SSD streaming to Off",
                     resident_model_label(model_rel), model_file_is_mlx(model_rel) ? "MLX" : "llama.cpp");
            return -1;
        }
        snprintf(reason, reasonsz, "%s", resident_memory_note(model_rel));
        return 0;
    }
    if (!cfg || cfg->ssd_streaming == SSD_STREAMING_OFF) {
        snprintf(reason, reasonsz, "%s", !remote_model && model_file_is_deepseek41(model_rel)
                 ? "Expert SSD streaming is off; V4.1 Engram remains disk-backed"
                 : !remote_model && model_file_is_qwen38(model_rel)
                 ? "Qwen resident backbone; original BF16 n-grams stay on SSD inside the GGUF"
                 : "disabled: DS4-only mode uses normal Metal mapped residency");
        return 0;
    }
    if (remote_model) {
        if (cfg->ssd_streaming == SSD_STREAMING_ON) {
            snprintf(err, errsz, "--ssd-streaming is local-engine-only and cannot be used with a remote model");
            return -1;
        }
        snprintf(reason, reasonsz, "auto disabled for remote model");
        return 0;
    }
    if (dspark_enabled) {
        if (cfg->ssd_streaming == SSD_STREAMING_ON) {
            snprintf(err, errsz, "DSpark is not compatible with SSD streaming");
            return -1;
        }
        snprintf(reason, reasonsz, "auto disabled: DSpark requires the memory-mapped model path");
        return 0;
    }
    if (model_file_is_laguna(model_rel)) {
        if (cfg->ssd_streaming == SSD_STREAMING_ON) {
            snprintf(err, errsz, "Laguna S 2.1 currently requires full model residency; SSD streaming cannot be forced on");
            return -1;
        }
        snprintf(reason, reasonsz, "auto disabled: Laguna S 2.1 requires full residency");
        return 0;
    }
    if (model_file_is_qwen38(model_rel)) {
        if (cfg->ssd_streaming == SSD_STREAMING_ON) {
            snprintf(err, errsz, "Set SSD streaming to Off for Qwen: backbone weights stay in RAM and original BF16 n-grams stay on SSD inside the GGUF; expert streaming is not supported");
            return -1;
        }
        snprintf(reason, reasonsz, "Qwen resident backbone; original BF16 n-grams stay on SSD inside the GGUF");
        return 0;
    }
#ifdef _WIN32
    if (cfg->ssd_streaming == SSD_STREAMING_ON) {
        snprintf(err, errsz, "--ssd-streaming is Metal-only; this Windows runtime launches CPU binaries");
        return -1;
    }
    snprintf(reason, reasonsz, "auto disabled: DS4 is the sole active heavyweight model");
    return 0;
#else
    if (cfg->ssd_streaming == SSD_STREAMING_ON) {
        snprintf(reason, reasonsz, "%s", model_file_is_deepseek41(model_rel)
                 ? "Expert SSD streaming is on; V4.1 Engram remains separately disk-backed"
                 : "forced on by user");
        return 1;
    }
    snprintf(reason, reasonsz, "auto disabled: DS4 is the sole active heavyweight model");
    return 0;
#endif
}

static int engine_effective_ssd_streaming(const engine_cfg *cfg, int remote_model,
                                          char *reason, size_t reasonsz,
                                          char *err, size_t errsz) {
    return model_ssd_streaming(cfg, remote_model, current_model_rel(), g_dspark_enabled,
                               reason, reasonsz, err, errsz);
}

/* Requested thinking semantics that an engine would silently change are
 * rejected here, for launches and later Agent controls alike. llama.cpp's
 * Qwen templates have one thinking switch: Max is the same request as on. */
static const char *native_think_context_preflight(const engine_cfg *cfg, int mode,
                                                  const char *model_rel, int remote,
                                                  char *err, size_t errsz) {
    (void)cfg; (void)mode; (void)model_rel; (void)remote; (void)err; (void)errsz;
    return NULL;
}

/* Read-only admission checks shared with spawn. Do not publish an effective
 * memory mode, build a runtime, create a KV directory, or stop the old child
 * until these checks accept the incoming model/configuration. File presence
 * is only a prerequisite here; the engine must still validate the actual GGUF. */
static const char *native_launch_preflight(const engine_cfg *cfg, int mode,
                                           const char *model_rel, int remote,
                                           int dspark_enabled, char *err, size_t errsz) {
    if (!native_launch_mode_supported(mode, model_rel, remote, err, errsz))
        return "unsupported_model_mode";
    const char *think_error = native_think_context_preflight(cfg, mode, model_rel, remote, err, errsz);
    if (think_error) return think_error;
    if (!remote) {
        if (model_file_is_deepseek41(model_rel)) {
#ifndef __APPLE__
            snprintf(err, errsz, "DeepSeek V4.1 currently requires macOS Metal");
            return "unsupported_backend";
#endif
            if (cfg->power != 100) {
                snprintf(err, errsz, "DeepSeek V4.1 does not implement GPU throttling; set Engine power to 100%%");
                return "unsupported_power";
            }
            if (dspark_enabled) {
                snprintf(err, errsz, "DeepSeek V4.1 does not support DSpark; turn DSpark off");
                return "unsupported_speculation";
            }
            if (cfg->ctx > 1048576) {
                snprintf(err, errsz, "DeepSeek V4.1 supports context up to 1048576 tokens");
                return "unsupported_context";
            }
        }
        if (model_file_is_resident(model_rel)) {
            const char *label = resident_model_label(model_rel);
            /* gguf/ and the tools frontend come from the main installation. */
            if (checkout_engine_unsupported(g_ds4_dir) || checkout_is_laguna(g_ds4_dir)) {
                snprintf(err, errsz, "%s now runs on DStudio's llama.cpp engine from the main installation; choose it from the model menu", label);
                return "engine_model_mismatch";
            }
            if (dspark_enabled) {
                snprintf(err, errsz, "DSpark is a DeepSeek draft model; turn it off for %s", label);
                return "unsupported_speculation";
            }
            /* Linux/Windows run the dynamic llama.cpp build (CPU variants plus
             * whichever CUDA/ROCm/Vulkan module was built); that path compiles
             * but has not been executed on real hardware. MLX is Apple-only. */
#if !defined(__APPLE__) || !defined(__aarch64__)
            if (model_file_is_mlx(model_rel)) {
                snprintf(err, errsz, "%s needs macOS on Apple Silicon; use a llama.cpp (GGUF) variant of this model here", label);
                return "unsupported_backend";
            }
#endif
            if (cfg->ctx > 262144) {
                snprintf(err, errsz, "%s supports context up to 262144 tokens; choose a supported context", label);
                return "unsupported_context";
            }
            if (cfg->power != 100) {
                snprintf(err, errsz, "%s does not implement GPU throttling; set Engine power to 100%%",
                         model_file_is_mlx(model_rel) ? "MLX" : "llama.cpp");
                return "unsupported_power";
            }
            /* llama.cpp opens the first part and finds the others beside it;
             * 27B is served with its projector. Presence only: the engine
             * still validates the files. */
            const qwen_variant *variant = qwen_variant_for_rel(model_rel);
            for (int part = 1; variant && part < variant->parts; part++) {
                char rel[128];
                snprintf(rel, sizeof rel, "gguf/%s", variant->files[part].name);
                if (!file_present(rel)) {
                    snprintf(err, errsz, "%s is split into %d files and %s is missing; download it in Settings > Models or run download-model.sh %s",
                             label, variant->parts, variant->files[part].name, variant->id);
                    return "model_component_missing";
                }
            }
            if (variant && variant->projector && !file_present(qwen_projector_rel(model_rel))) {
                snprintf(err, errsz, "%s needs its F16 projector; download both files in Settings > Models or run download-model.sh %s",
                         label, variant->id);
                return "model_component_missing";
            }
        }
        const int qwen38 = model_file_is_qwen38(model_rel);
#ifndef __APPLE__
        if (qwen38) {
            snprintf(err, errsz, "This Qwen integration currently requires the macOS Metal backend");
            return "unsupported_backend";
        }
#endif
        if (checkout_engine_unsupported(g_ds4_dir)) {
            snprintf(err, errsz, "This engine checkout is not one of DStudio's engines; choose the model from the model menu to use the main installation.");
            return "engine_model_mismatch";
        }
        if (qwen38) {
            char branch[128]; git_branch_of(g_ds4_dir, branch, sizeof branch);
            const char *base = strrchr(g_ds4_dir, '/');
            if (!strcmp(base ? base + 1 : g_ds4_dir, DS4_LAGUNA_DIR_NAME) ||
                !strcmp(branch, "laguna-s2.1")) {
                snprintf(err, errsz, "Qwen Next requires ds4 main, not Laguna; choose it from the model menu.");
                return "engine_model_mismatch";
            }
            /* ds4_engine_open() rejects throttling for Qwen3.8; reject it
             * here, before a working model is stopped. */
            if (cfg->power != 100) {
                snprintf(err, errsz, "Qwen Next does not implement GPU throttling; set Engine power to 100%%");
                return "unsupported_power";
            }
        }
        if (!model_rel_present(model_rel)) {
            snprintf(err, errsz, "The selected model file is missing. Select an installed model.");
            return "model_unavailable";
        }
        if (dspark_enabled && !file_present(dspark_rel_for_model(model_rel))) {
            snprintf(err, errsz, "DSpark requires the support GGUF matching the selected model; download it from Settings first");
            return "model_component_missing";
        }
    }
    char reason[192];
    if (model_ssd_streaming(cfg, remote, model_rel, dspark_enabled,
                            reason, sizeof reason, err, errsz) < 0)
        return "unsupported_memory_mode";
    return NULL;
}

static int cfg_ssd_streaming(const engine_cfg *cfg, int remote_model,
                             char *err, size_t errsz) {
    char reason[192] = "";
    int use = engine_effective_ssd_streaming(cfg, remote_model, reason, sizeof reason, err, errsz);
    if (use < 0) return 0;
    g_ssd_streaming_effective = use;
    snprintf(g_ssd_streaming_reason, sizeof g_ssd_streaming_reason, "%s", reason);
    return 1;
}

static int model_present(void) {
    char full[2048];
    snprintf(full, sizeof full, "%s/%s", g_ds4_dir, MODEL_STD);
    return access(full, R_OK) == 0;
}

/* The ds4 dir is "valid" if it exists AND looks like a ds4 checkout/install:
 * one of the engine binaries, the Makefile, or the Metal sources is present.
 * When this is false the UI prompts the user for the correct path. */
static int ds4_dir_valid_path(const char *dir) {
    struct stat st;
    if (!dir || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    return file_present_in_dir(dir, "ds4-server") || file_present_in_dir(dir, "ds4-agent") ||
           file_present_in_dir(dir, "ds4-server.exe") || file_present_in_dir(dir, "ds4-agent.exe") ||
           file_present_in_dir(dir, "Makefile")   || file_present_in_dir(dir, "metal/ds4.metal") ||
           file_present_in_dir(dir, "ds4.c");
}

static int ds4_dir_valid(void) {
    return ds4_dir_valid_path(g_ds4_dir);
}

/* True if g_web_dir points at a DStudio checkout — i.e. the design extension
 * (and so the jsonl patch / build scripts) is reachable under it. */
static int web_dir_valid(void) {
    if (!g_web_dir[0]) return 0;
    struct stat st;
    char marker[2200];
    snprintf(marker, sizeof marker, "%s/src/harness/design/build-design.sh", g_web_dir);
    return stat(marker, &st) == 0 && S_ISREG(st.st_mode);
}

/* Originals ship with the app; incomplete assets never trigger a download. */
static int design_system_pack_available(const char *id) {
    if (!g_web_dir[0] || !dstudio_design_system_supported(id)) return 0;
    const char *files[] = { "DESIGN.md", "tokens.css", "components.html",
                           "assets/preview.js", "references/recipes.md", NULL };
    for (int j = 0; files[j]; j++) {
        char p[DSTUDIO_PATH_MAX];
        int n = snprintf(p, sizeof p, "%s/extension/design-systems/%s/%s",
                         g_web_dir, id, files[j]);
        struct stat st;
        if (n < 0 || (size_t)n >= sizeof p || stat(p, &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size <= 0 || access(p, R_OK) != 0) return 0;
    }
    return 1;
}
static int design_systems_installed_count(void) {
    int count = 0;
    for (int i = 0; dstudio_design_system_ids[i]; i++)
        count += design_system_pack_available(dstudio_design_system_ids[i]);
    return count;
}
static int content_present(void) {
    return design_systems_installed_count() ==
        (int)(sizeof dstudio_design_system_ids / sizeof dstudio_design_system_ids[0]) - 1;
}

static int rel_exists(const char *rel) {
    char full[2048];
    snprintf(full, sizeof full, "%s/%s", g_ds4_dir, rel);
    return access(full, R_OK) == 0;
}

static int any_gguf_present(void) {
    const char *subs[2] = { "gguf", "" };
    for (int di = 0; di < 2; di++) {
        char dir[2048];
        snprintf(dir, sizeof dir, "%s%s%s", g_ds4_dir, subs[di][0] ? "/" : "", subs[di]);
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            const char *dot = strrchr(e->d_name, '.');
            if (!dot || strcmp(dot, ".gguf")) continue;
            if (!model_file_is_supported(e->d_name)) continue;
            char full[2300];
            if (!path_join(full, sizeof full, dir, e->d_name)) continue;
            struct stat st;
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                closedir(d);
                return 1;
            }
        }
        closedir(d);
    }
    return 0;
}

static int executable_on_path(const char *name) {
    const char *path = getenv("PATH");
    if (!path || !path[0]) return 0;
    char buf[4096];
    cstr_copy(buf, sizeof buf, path);
    for (char *p = buf; p && *p; ) {
        char *sep =
#ifdef _WIN32
            strchr(p, ';');
#else
            strchr(p, ':');
#endif
        if (sep) *sep = '\0';
        if (p[0]) {
            char full[PATH_MAX];
            if (!path_join(full, sizeof full, p, name)) {
                p = sep ? sep + 1 : NULL;
                continue;
            }
            if (access(full, X_OK) == 0) return 1;
#ifdef _WIN32
            const char *exts[] = { ".exe", ".cmd", ".bat", NULL };
            for (int i = 0; exts[i]; i++) {
                char extfull[PATH_MAX];
                snprintf(extfull, sizeof extfull, "%s%s", full, exts[i]);
                if (access(extfull, X_OK) == 0 || access(extfull, R_OK) == 0) return 1;
            }
#endif
        }
        p = sep ? sep + 1 : NULL;
    }
    return 0;
}

/* Resolve a program to an absolute path, searching $PATH first and then a set
 * of well-known install directories. GUI-launched apps (Finder/Dock on macOS,
 * launchd) start with a minimal PATH that omits Homebrew/MacPorts, so a bare
 * execvp("node", ...) fails with exit 127 even when node is installed. Returns
 * 1 and fills `out` on success, 0 if the program cannot be located. */
static int resolve_program_path(const char *name, const char *const extra_dirs[],
                                char *out, size_t outsz) {
    const char *path = getenv("PATH");
    if (path && path[0]) {
        char buf[4096];
        cstr_copy(buf, sizeof buf, path);
        for (char *p = buf; p && *p; ) {
#ifdef _WIN32
            char *sep = strchr(p, ';');
#else
            char *sep = strchr(p, ':');
#endif
            if (sep) *sep = '\0';
            if (p[0]) {
                char full[PATH_MAX];
                if (path_join(full, sizeof full, p, name) && access(full, X_OK) == 0) {
                    cstr_copy(out, outsz, full);
                    return 1;
                }
            }
            p = sep ? sep + 1 : NULL;
        }
    }
    for (int i = 0; extra_dirs && extra_dirs[i]; i++) {
        if (!extra_dirs[i][0]) continue;
        char full[PATH_MAX];
        if (path_join(full, sizeof full, extra_dirs[i], name) && access(full, X_OK) == 0) {
            cstr_copy(out, outsz, full);
            return 1;
        }
    }
    return 0;
}

static int chrome_available(void) {
#ifdef _WIN32
    return 1; /* The Windows portable build does not use the ds4_web helper yet. */
#else
#ifdef __APPLE__
    if (access("/Applications/Google Chrome.app/Contents/MacOS/Google Chrome", X_OK) == 0) return 1;
    if (access("/Applications/Chromium.app/Contents/MacOS/Chromium", X_OK) == 0) return 1;
    if (access("/Applications/Google Chrome.app", F_OK) == 0) return 1;
    if (access("/Applications/Chromium.app", F_OK) == 0) return 1;
#endif
    const char *paths[] = {
        "/usr/bin/google-chrome", "/usr/bin/google-chrome-stable",
        "/usr/bin/chromium", "/usr/bin/chromium-browser",
        "/snap/bin/chromium", "/opt/google/chrome/chrome",
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++)
        if (access(paths[i], X_OK) == 0) return 1;
    return executable_on_path("google-chrome") ||
           executable_on_path("google-chrome-stable") ||
           executable_on_path("chromium") ||
           executable_on_path("chromium-browser");
#endif
}

/* The KV disk cache is prefix state computed from a SPECIFIC model's weights —
 * it is only valid for that exact GGUF. Keying it by anything coarser (e.g. a
 * model family flag) means switching models (Flash <-> Pro, or any other
 * GGUF) would reuse another model's cached KV tensors and corrupt generation.
 * So each model gets its OWN cache directory under ds4-kv/<model-key>, derived
 * from the GGUF file name. Switching back and forth keeps each model's cache. */
static void kv_root(char *out, size_t outsz) {
    const char *configured = getenv("DSTUDIO_KV_DIR");
    if (configured && configured[0]) {
        snprintf(out, outsz, "%s", configured);
        return;
    }
#ifdef _WIN32
    const char *base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) base = getenv("USERPROFILE");
    snprintf(out, outsz, "%s\\DStudio\\ds4-kv", base ? base : ".");
#else
    const char *home = getenv("HOME");
    snprintf(out, outsz, "%s/.local/share/flashcards/ds4-kv", home ? home : ".");
#endif
}
static void kv_dir_for_model(const char *rel, char *out, size_t outsz) {
    char root[1600];
    kv_root(root, sizeof root);
    const char *slash = strrchr(rel, '/');
#ifdef _WIN32
    const char *bslash = strrchr(rel, '\\');
    if (!slash || (bslash && bslash > slash)) slash = bslash;
#endif
    const char *base = slash ? slash + 1 : rel;   /* the GGUF file name */
    char key[200];
    size_t k = 0;
    for (const char *p = base; *p && k < sizeof key - 1; p++) {
        unsigned char c = (unsigned char)*p;
        key[k++] = (isalnum(c) || c == '.' || c == '-' || c == '_') ? (char)c : '-';
    }
    key[k] = '\0';
    if (!key[0]) snprintf(key, sizeof key, "default");
#ifdef _WIN32
    snprintf(out, outsz, "%s\\%s", root, key);
#else
    snprintf(out, outsz, "%s/%s", root, key);
#endif
}

static void mkpath(const char *path) {
    char tmp[2048];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') { char sep = *p; *p = '\0'; mkdir(tmp, 0755); *p = sep; }
    }
    mkdir(tmp, 0755);
}

/* The native launcher reads the same small file before creating its window, so
 * a port chosen in Settings survives app restarts. DS4UI_DATA_DIR keeps tests
 * and portable bundles isolated from the user's normal app data. */
static int dstudio_data_dir_path(char *out, size_t outsz) {
    const char *configured = getenv("DS4UI_DATA_DIR");
    int n = -1;
    if (configured && configured[0]) {
        n = snprintf(out, outsz, "%s", configured);
#ifdef _WIN32
    } else if (getenv("LOCALAPPDATA") && getenv("LOCALAPPDATA")[0]) {
        n = snprintf(out, outsz, "%s/DStudio", getenv("LOCALAPPDATA"));
#elif defined(__APPLE__)
    } else if (getenv("HOME") && getenv("HOME")[0]) {
        n = snprintf(out, outsz, "%s/Library/Application Support/DStudio", getenv("HOME"));
#else
    } else if (getenv("XDG_CONFIG_HOME") && getenv("XDG_CONFIG_HOME")[0]) {
        n = snprintf(out, outsz, "%s/dstudio", getenv("XDG_CONFIG_HOME"));
    } else if (getenv("HOME") && getenv("HOME")[0]) {
        n = snprintf(out, outsz, "%s/.config/dstudio", getenv("HOME"));
#endif
    }
    return n >= 0 && (size_t)n < outsz;
}

static int persist_http_port(int port) {
    char dir[DSTUDIO_PATH_MAX], path[DSTUDIO_PATH_MAX + 32];
    if (!dstudio_data_dir_path(dir, sizeof dir)) return 0;
    mkpath(dir);
    int n = snprintf(path, sizeof path, "%s/http-port", dir);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fprintf(f, "%d\n", port) > 0 && fflush(f) == 0;
#ifndef _WIN32
    if (ok) ok = fsync(fileno(f)) == 0;
    (void)chmod(path, 0600);
#endif
    if (fclose(f) != 0) ok = 0;
    return ok;
}

/* Keep an explicitly selected engine checkout outside browser storage. The
 * launcher needs this before the UI exists, otherwise every app restart falls
 * back to the managed ./ds4 directory and immediately shows the engine gate
 * again. */
static int persist_ds4_checkout(const char *checkout) {
    char dir[DSTUDIO_PATH_MAX], path[DSTUDIO_PATH_MAX + 32];
    if (!checkout || !checkout[0] || !dstudio_data_dir_path(dir, sizeof dir)) return 0;
    mkpath(dir);
    int n = snprintf(path, sizeof path, "%s/engine-checkout", dir);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fprintf(f, "%s\n", checkout) > 0 && fflush(f) == 0;
#ifndef _WIN32
    if (ok) ok = fsync(fileno(f)) == 0;
    (void)chmod(path, 0600);
#endif
    if (fclose(f) != 0) ok = 0;
    return ok;
}

static int load_persisted_ds4_checkout(char *out, size_t outsz) {
    char dir[DSTUDIO_PATH_MAX], path[DSTUDIO_PATH_MAX + 32];
    if (!out || outsz == 0 || !dstudio_data_dir_path(dir, sizeof dir)) return 0;
    int n = snprintf(path, sizeof path, "%s/engine-checkout", dir);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (!fgets(out, (int)outsz, f)) {
        fclose(f);
        out[0] = '\0';
        return 0;
    }
    fclose(f);
    out[strcspn(out, "\r\n")] = '\0';
    return out[0] != '\0';
}

static void close_pipes(void);

static int port_listening(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
#ifdef _WIN32
    int tv = 300;
    (void)setsockopt((SOCKET)(intptr_t)s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
    (void)setsockopt((SOCKET)(intptr_t)s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);
#else
    struct timeval tv = { 0, 300000 };
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0;
    close(s);
    return ok;
}

/* Return the PID written by the process currently holding DS4's global model
 * lock. Zero means the lock is free; -1 means it is held but the owner PID is
 * unavailable. This lets a restarted DStudio wait for and attach to an older
 * ds4-server that is still loading and has not opened its HTTP port yet. */
static pid_t ds4_instance_lock_owner(void) {
#ifdef _WIN32
    return 0;
#else
    const char *path = getenv("DS4_LOCK_FILE");
    if (!path || !path[0]) path = "/tmp/ds4.lock";
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
        return 0;
    }
    if (errno != EWOULDBLOCK) { close(fd); return 0; }
    char buf[64] = "";
    ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    char *end = NULL;
    long owner = strtol(buf, &end, 10);
    return owner > 0 ? (pid_t)owner : -1;
#endif
}

static void reuse_external_ds4(const engine_cfg *cfg, int ready, pid_t owner) {
    close_pipes();
    g_child = -1;
#ifdef _WIN32
    g_child_win_pid = 0;
#endif
    g_mode = ENGINE_SERVER;
    g_external_server = 1;
    g_cfg = *cfg;
    g_ready = ready;
    g_engine_err[0] = '\0';
    char ssd_err[128] = "";
    if (!cfg_ssd_streaming(cfg, 0, ssd_err, sizeof ssd_err)) {
        g_ssd_streaming_effective = 0;
        snprintf(g_ssd_streaming_reason, sizeof g_ssd_streaming_reason,
                 "shared engine; saved SSD setting could not be evaluated: %.96s", ssd_err);
    }
    if (ready) {
        g_load_pct = 100;
        snprintf(g_stage, sizeof g_stage, "Using the existing local DS4 engine");
    } else {
        g_load_pct = 5;
        if (owner > 0)
            snprintf(g_stage, sizeof g_stage, "Attaching to existing DS4 engine (pid %ld)…", (long)owner);
        else
            snprintf(g_stage, sizeof g_stage, "Attaching to existing DS4 engine…");
    }
}

/* A DS4-family server is reusable only when its live catalog matches the model
 * family selected in DStudio. This prevents a leftover DeepSeek process from
 * being adopted while the UI is loading GLM 5.3 (or Laguna), and vice versa. */
static int ds4_catalog_matches_selected_model(const char *response) {
    if (!response || strstr(response, " 200 OK") == NULL ||
        strstr(response, "\"owned_by\":\"ds4.c\"") == NULL) {
        return 0;
    }
    if (model_is_glm())
        return strstr(response, "\"id\":\"glm-5.3-flash\"") != NULL;
    if (model_is_laguna())
        return strstr(response, "\"id\":\"laguna-s-2.1\"") != NULL;
    if (model_is_qwen())
        return strstr(response, "\"id\":\"qwen3.8-flash-next\"") != NULL;
    return strstr(response, "\"id\":\"deepseek-v4-") != NULL;
}

/* A listener on the default port may belong to another DStudio-family app.
 * A bare TCP accept or generic ds4 owner marker is not enough. */
static int ds4_server_compatible(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
#ifdef _WIN32
    int tv = 1200;
    (void)setsockopt((SOCKET)(intptr_t)s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
    (void)setsockopt((SOCKET)(intptr_t)s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);
#else
    struct timeval tv = { 1, 200000 };
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) { close(s); return 0; }

    static const char req[] =
        "GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    size_t sent = 0;
    while (sent < sizeof req - 1) {
        ssize_t n = send(s, req + sent, sizeof req - 1 - sent, 0);
        if (n <= 0) { close(s); return 0; }
        sent += (size_t)n;
    }
    char response[4097];
    size_t used = 0;
    while (used < sizeof response - 1) {
        ssize_t n = recv(s, response + used, sizeof response - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(s);
    response[used] = '\0';
    return ds4_catalog_matches_selected_model(response);
}

/* Opens an HTTP listen socket bound to `host`:`port`. Returns the fd or -1. */
static int open_listener(const char *host, int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
#ifndef _WIN32
    int fdfl = fcntl(s, F_GETFD, 0);
    if (fdfl >= 0) (void)fcntl(s, F_SETFD, fdfl | FD_CLOEXEC);
#endif
    int yes = 1;
#ifdef _WIN32
    (void)setsockopt((SOCKET)(intptr_t)s, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
#else
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) { close(s); return -1; }
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) < 0) { close(s); return -1; }
    if (listen(s, 16) < 0) { close(s); return -1; }
    return s;
}

static int open_first_listener(const char *host, int *port_io) {
    int start = *port_io;
    int end = start + 40;
    if (end > 65535) end = 65535;
    for (int p = start; p <= end; p++) {
        int fd = open_listener(host, p);
        if (fd >= 0) {
            *port_io = p;
            return fd;
        }
    }
    return -1;
}

static int ipv4_usable_lan(uint32_t ip) {
    if ((ip >> 24) == 127) return 0;        /* loopback */
    if ((ip >> 16) == 0xA9FE) return 0;     /* 169.254 link-local */
    if (ip == 0) return 0;
    return 1;
}

static int ipv4_private_lan(uint32_t ip) {
    return (ip >> 24) == 10 ||
           ((ip >> 24) == 192 && ((ip >> 16) & 0xFF) == 168) ||
           ((ip >> 24) == 172 && ((ip >> 20) & 0xF) == 1);
}

static int lan_ip_text(const char *text, char *out, size_t outsz) {
    if (!text || !out || outsz == 0) return 0;
    while (*text && isspace((unsigned char)*text)) text++;
    char tmp[INET_ADDRSTRLEN];
    size_t n = strcspn(text, " \t\r\n");
    if (n == 0 || n >= sizeof tmp) return 0;
    memcpy(tmp, text, n);
    tmp[n] = '\0';
    struct in_addr a;
    if (inet_pton(AF_INET, tmp, &a) != 1) return 0;
    if (!ipv4_usable_lan(ntohl(a.s_addr))) return 0;
    snprintf(out, outsz, "%s", tmp);
    return 1;
}

static int lan_ip_route(char *out, size_t outsz) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 0;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons(80);
    if (inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr) != 1) { close(s); return 0; }
    if (connect(s, (struct sockaddr *)&dst, sizeof dst) != 0) { close(s); return 0; }
    struct sockaddr_in local;
    socklen_t len = sizeof local;
    if (getsockname(s, (struct sockaddr *)&local, &len) != 0) { close(s); return 0; }
    close(s);
    uint32_t ip = ntohl(local.sin_addr.s_addr);
    if (!ipv4_usable_lan(ip)) return 0;
    return inet_ntop(AF_INET, &local.sin_addr, out, (socklen_t)outsz) != NULL;
}

#ifdef __APPLE__
static int lan_ip_macos_command(const char *cmd, char *out, size_t outsz) {
    FILE *p = popen(cmd, "r");
    if (!p) return 0;
    char line[256] = "";
    if (!fgets(line, sizeof line, p)) line[0] = '\0';
    pclose(p);
    return lan_ip_text(line, out, outsz);
}

static int lan_ip_macos_service(char *out, size_t outsz) {
    FILE *p = popen("/usr/sbin/route -n get default 2>/dev/null", "r");
    char iface[64] = "";
    if (p) {
        char line[256];
        while (fgets(line, sizeof line, p)) {
            char *s = strstr(line, "interface:");
            if (!s) continue;
            s += strlen("interface:");
            while (*s && isspace((unsigned char)*s)) s++;
            size_t n = strcspn(s, " \t\r\n");
            if (n > 0 && n < sizeof iface) {
                memcpy(iface, s, n);
                iface[n] = '\0';
            }
            break;
        }
        pclose(p);
    }
    if (iface[0]) {
        int safe = 1;
        for (char *s = iface; *s; s++) {
            unsigned char c = (unsigned char)*s;
            if (!(isalnum(c) || c == '-' || c == '_' || c == '.')) { safe = 0; break; }
        }
        if (safe) {
            char cmd[160];
            snprintf(cmd, sizeof cmd, "/usr/sbin/ipconfig getifaddr %s 2>/dev/null", iface);
            if (lan_ip_macos_command(cmd, out, outsz)) return 1;
        }
    }

    const char *ifaces[] = { "en0", "en1", "en2", "en3", "en4", "en5", "en6", "en7", "en8", "en9", "en10", "en11", "en12" };
    for (size_t i = 0; i < sizeof ifaces / sizeof ifaces[0]; i++) {
        char cmd[160];
        snprintf(cmd, sizeof cmd, "/usr/sbin/ipconfig getifaddr %s 2>/dev/null", ifaces[i]);
        if (lan_ip_macos_command(cmd, out, outsz)) return 1;
    }
    return 0;
}
#endif

/* Best-effort primary LAN IPv4 of this machine (skips loopback / link-local /
 * down interfaces). Prefers a private range (192.168/10/172.16-31). Writes the
 * dotted IP into `out`; returns 1 if one was found, 0 otherwise. */
static int lan_ip(char *out, size_t outsz) {
#ifdef _WIN32
    return lan_ip_route(out, outsz);
#else
    char routed[INET_ADDRSTRLEN] = "";
    (void)lan_ip_route(routed, sizeof routed);

    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0) {
        if (routed[0]) { snprintf(out, outsz, "%s", routed); return 1; }
#ifdef __APPLE__
        return lan_ip_macos_service(out, outsz);
#else
        return 0;
#endif
    }
    char first[INET_ADDRSTRLEN] = "", priv[INET_ADDRSTRLEN] = "";
    for (struct ifaddrs * a = ifs; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if (!(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)a->ifa_addr;
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        if (!ipv4_usable_lan(ip)) continue;
        char buf[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf)) continue;
        if (!first[0]) snprintf(first, sizeof first, "%s", buf);
        if (ipv4_private_lan(ip) && !priv[0]) snprintf(priv, sizeof priv, "%s", buf);
    }
    freeifaddrs(ifs);
    const char *pick = priv[0] ? priv : first;
    if (!pick[0] && routed[0]) pick = routed;
    if (!pick[0]) {
#ifdef __APPLE__
        return lan_ip_macos_service(out, outsz);
#else
        return 0;
#endif
    }
    snprintf(out, outsz, "%s", pick);
    return 1;
#endif
}

/* LAN reachability: writes "IP:port" into `addr` (empty if no LAN IP) and
 * returns 1 if the listener is bound beyond localhost. */
static int lan_status(char *addr, size_t addrsz) {
    int on = strcmp(g_bind_host, "127.0.0.1") != 0;
    addr[0] = '\0';
    char ip[INET_ADDRSTRLEN];
    if (lan_ip(ip, sizeof ip)) snprintf(addr, addrsz, "%s:%d", ip, g_http_port);
    return on;
}

static int rebind_http_listener(const char *want) {
    if (!strcmp(g_bind_host, want)) return 1;
    char old[64];
    snprintf(old, sizeof old, "%s", g_bind_host);
    if (g_srv_fd >= 0) close(g_srv_fd);
    int nf = open_listener(want, g_http_port);
    if (nf < 0) {
        g_srv_fd = open_listener(old, g_http_port);
        if (g_srv_fd < 0) {
            g_srv_fd = open_listener("127.0.0.1", g_http_port);
            snprintf(g_bind_host, sizeof g_bind_host, "127.0.0.1");
        }
        return 0;
    }
    g_srv_fd = nf;
    snprintf(g_bind_host, sizeof g_bind_host, "%s", want);
    return 1;
}

/* ==================== loading progress ==================== */

static void set_stage(const char *stage, int pct) {
    snprintf(g_stage, sizeof g_stage, "%s", stage);
    if (pct > g_load_pct) g_load_pct = pct;   /* monotonic: no steps backward */
}

/* Maps an engine log line to a loading milestone. */
static void progress_from_line(const char *line) {
    /* Logs already in the pipe do not regain authority after cancellation. */
    if (g_child_stop_requested) return;
    if (g_ready) return;
    int prefill_done = 0, prefill_total = 0;
    long status_done = 0, status_total = 0;
    const int agent_prefill_status =
        strstr(line, "\"type\":\"status\"") &&
        strstr(line, "\"state\":\"prefill\"") &&
        json_get_int(line, "prefillDone", 0, INT_MAX, &status_done) > 0 &&
        json_get_int(line, "prefillTotal", 1, INT_MAX, &status_total) > 0;
    if (agent_prefill_status) {
        prefill_done = (int)status_done;
        prefill_total = (int)status_total;
        snprintf(g_last_engine_line, sizeof g_last_engine_line,
                 "ds4-agent: system prefill %d/%d tokens",
                 prefill_done, prefill_total);
    }
    if ((agent_prefill_status ||
         sscanf(line, "ds4-design: system prefill %d/%d tokens",
                &prefill_done, &prefill_total) == 2) && prefill_total > 0) {
        if (prefill_done < 0) prefill_done = 0;
        if (prefill_done > prefill_total) prefill_done = prefill_total;
        int pct = 85 + (int)(((long long)prefill_done * 14LL) /
                             (long long)prefill_total);
        if (pct > 99) pct = 99;
        char stage[96];
        if (prefill_done >= prefill_total)
            snprintf(stage, sizeof stage, "Finalizing the local runtime…");
        else
            snprintf(stage, sizeof stage, "Prefilling %d / %d tokens…",
                     prefill_done, prefill_total);
        set_stage(stage, pct);
    }
    else if (strstr(line, "restored system prompt cache"))
        set_stage("Restoring the system context…", 98);
    else if (strstr(line, "mapped") || strstr(line, "model views") || strstr(line, "mmap"))
        set_stage("Mapping the model…", 40);
    else if (strstr(line, "context buffers") || strstr(line, "KV disk cache")) {
        /* Allocating the KV/context buffers is not the ready boundary for a
         * piped runtime. Agent/Cowork/Design still have to prefill their system
         * prompt and emit +DWARFSTAR_WAITING. Marking them ready here let the UI
         * issue /new or a user prompt too early, leaving the composer disabled
         * (or returning a transient busy error) for the rest of the hand-off. */
        set_stage(MODE_IS_PIPED(g_mode)
                    ? "Prefilling the context…"
                    : "Allocating the context…",
                  MODE_IS_PIPED(g_mode) ? 85 : 75);
    }
    else if (strstr(line, "warming") || strstr(line, "expert"))
        set_stage("Warming up…", 85);
    else if (strstr(line, "listening on"))      /* server ready */
        { set_stage("Ready", 100); g_ready = 1; maybe_complete_launch_task(ENGINE_SERVER); }
}

/* Scans a stream line by line, applying milestones and agent markers. */
static void scan_lines(const char *data, size_t n, char *acc, size_t *acc_len, int is_err) {
    for (size_t i = 0; i < n; i++) {
        char c = data[i];
        if (c == '\n' || *acc_len + 1 >= 512) {
            acc[*acc_len] = '\0';
            if (*acc_len > 0) {
                progress_from_line(acc);
                kvs_runtime_line(acc, is_err);
                /* keep the last substantive line so that, if the engine dies,
                 * reap_child can report WHY instead of a bare "unreachable". */
                if (!strstr(acc, "+DWARFSTAR_") && strncmp(acc, "+DSTUDIO_SESSION_", 17) &&
                    !(strstr(acc, "\"type\":\"status\"") &&
                      strstr(acc, "\"state\":\"prefill\"")))
                    snprintf(g_last_engine_line, sizeof g_last_engine_line, "%s", acc);
                if (is_err && !strcmp(acc, "+DSTUDIO_TURN_ERROR")) {
                    kvs_turn_failed();
                    if (g_active_turn_task) {
                        task_mark_failed(g_active_turn_task, "native runtime reported a turn error", "see its transcript");
                        g_active_turn_task = 0;
                    }
                } else if (is_err && !g_child_stop_requested && strstr(acc, "+DWARFSTAR_WAITING")) {
                    model_rpc_cancel();
                    set_stage("Ready", 100);
                    g_ready = 1;
                    maybe_complete_launch_task(g_mode);
                    if (g_active_turn_task) {
                        task_mark_completed(g_active_turn_task, "agent/design turn completed");
                        g_active_turn_task = 0;
                    }
                    g_active_turn_compacting = 0;
                    g_agent_working = 0;
                    g_agent_session_working = 0;
                    const int interrupted = g_interrupt_pending;
                    g_interrupt_pending = 0;
                    /* Before a graph may write its next prompt: the engine is idle here. */
                    kvs_turn_end(interrupted);
                    dtg_agent_owner_release_if_terminal();
                } else if (g_active_turn_task && strstr(acc, "COMPACTING")) {
                    if (!g_active_turn_compacting) {
                        g_active_turn_compacting = 1;
                        task_mark_working(g_active_turn_task,
                                          "agent/design context compaction in progress; waiting for final output");
                        dstudio_log_event("warn", "engine", g_active_turn_task,
                                          "context compaction during active turn");
                    }
                }
            }
            *acc_len = 0;
            if (c != '\n') acc[(*acc_len)++] = c;
        } else {
            acc[(*acc_len)++] = c;
        }
    }
}

/* ==================== transcript agent ==================== */

static void agent_buf_append(const char *data, size_t n) {
    if (!n) return;
    if (g_alen - g_abase + n > g_acap) {
        size_t need = g_alen - g_abase + n;
        size_t cap = g_acap ? g_acap : 65536;
        while (cap < need && cap < AGENT_BUF_CAP) cap *= 2;
        if (cap > AGENT_BUF_CAP) cap = AGENT_BUF_CAP;
        char *nb = realloc(g_abuf, cap);
        if (nb) { g_abuf = nb; g_acap = cap; }
    }
    /* If it still does not fit (ceiling reached), drop the oldest head. */
    if (g_alen - g_abase + n > g_acap) {
        size_t keep = g_acap > n ? g_acap - n : 0;
        size_t cur = g_alen - g_abase;
        if (cur > keep) {
            size_t drop = cur - keep;
            memmove(g_abuf, g_abuf + drop, cur - drop);
            g_abase += drop;
        }
    }
    size_t off = g_alen - g_abase;
    if (off + n <= g_acap) {
        memcpy(g_abuf + off, data, n);
        g_alen += n;
    }
}

static void drain_child_stdout_plain(const char *data, size_t n) {
    if (!n) return;
    if (MODE_IS_PIPED(g_mode)) agent_buf_append(data, n);
    scan_lines(data, n, g_line_out, &g_line_out_len, 0);
}

/* The first-party runtime emits this exact header (rpc_send_request). Never
 * discover a command by searching arbitrary nested JSON/document contents.
 * 0 = need more, 1 = header complete, -1 = display event, -2 = broken command. */
static int child_model_header(int *id) {
    static const char type[] = "\x1e{\"type\":\"model_request\"";
    static const char before_id[] = ",\"id\":";
    static const char before_body[] = ",\"body\":";
    const char *p = g_child_event_header;
    size_t n = g_child_event_header_len, at = 0;
    for (size_t i = 0; i < sizeof type - 1; i++, at++) {
        if (at == n) return 0;
        if (p[at] != type[i]) return -1;
    }
    for (size_t i = 0; i < sizeof before_id - 1; i++, at++) {
        if (at == n) return 0;
        if (p[at] != before_id[i]) return -2;
    }
    size_t first = at;
    unsigned value = 0;
    while (at < n && p[at] >= '0' && p[at] <= '9') {
        unsigned digit = (unsigned)(p[at] - '0');
        if (value > ((unsigned)INT_MAX - digit) / 10 || (at > first && p[first] == '0')) return -2;
        value = value * 10 + digit; at++;
    }
    if (at == n) return 0;
    if (at == first) return -2;
    for (size_t i = 0; i < sizeof before_body - 1; i++, at++) {
        if (at == n) return 0;
        if (p[at] != before_body[i]) return -2;
    }
    *id = (int)value;
    return at == n ? 1 : -2;
}

static void child_event_fail(const char *reason) {
    if (g_active_turn_task) {
        task_mark_failed(g_active_turn_task, reason, reason); g_active_turn_task = 0;
    }
    request_child_stop();
    cstr_copy(g_engine_err, sizeof g_engine_err, reason);
    g_child_event_active = CHILD_EVENT_DISCARD;
}

static int child_display_append(const char *bytes, size_t count) {
    /* Display records cannot exceed the transcript's existing 4 MiB capacity.
     * Allocate its virtual capacity once; no growing-buffer copy on admission.
     * An oversized event is an explicit runtime failure, not silent truncation. */
    if (count > AGENT_BUF_CAP - g_child_event_line.len) {
        child_event_fail("Runtime display event exceeds the 4 MiB transcript limit"); return 0;
    }
    if (!g_child_event_line.ptr) {
        g_child_event_line.ptr = malloc(AGENT_BUF_CAP + 1);
        if (!g_child_event_line.ptr) { child_event_fail("Could not buffer the runtime display event"); return 0; }
        g_child_event_line.cap = AGENT_BUF_CAP + 1;
    }
    memcpy(g_child_event_line.ptr + g_child_event_line.len, bytes, count);
    g_child_event_line.len += count; g_child_event_line.ptr[g_child_event_line.len] = '\0';
    return 1;
}

static void drain_child_event_finish(void) {
    if (!g_child_event_active) return;
    if (g_child_event_active == CHILD_EVENT_MODEL) {
        model_rpc_relay *j = model_rpc_input_owner(g_child_event_epoch);
        if (j) model_rpc_relay_fail(j, "Runtime closed an incomplete model request envelope");
    } else if (g_child_event_active == CHILD_EVENT_PREFIX) {
        child_event_fail("Runtime closed an incomplete event header");
    } else if (g_child_event_active == CHILD_EVENT_DISPLAY && g_child_event_line.len) {
        dtg_watchdog_observe_event_line(g_child_event_line.ptr);
        drain_child_stdout_plain(g_child_event_line.ptr, g_child_event_line.len);
    }
    g_child_event_line.len = 0;
    if (g_child_event_line.ptr) g_child_event_line.ptr[0] = '\0';
    g_child_event_active = 0;
}

static size_t drain_child_stdout_data(const char *data, size_t n) {
    size_t used = 0;
    while (used < n) {
        if (!g_child_event_active) {
            const char *rs = memchr(data + used, 0x1e, n - used);
            size_t plain = rs ? (size_t)(rs - data) - used : n - used;
            drain_child_stdout_plain(data + used, plain); used += plain;
            if (!rs) break;
            g_child_event_active = CHILD_EVENT_PREFIX;
            g_child_event_header_len = 0; g_child_event_line.len = 0;
            g_child_event_slot_epoch = g_model_rpc_slots[0].epoch;
        }
        if (g_child_event_active == CHILD_EVENT_PREFIX) {
            if (g_child_event_header_len == sizeof g_child_event_header) {
                child_event_fail("Runtime model request header exceeds its limit"); continue;
            }
            g_child_event_header[g_child_event_header_len++] = data[used++];
            int id = 0, status = child_model_header(&id);
            if (status == -2) child_event_fail("Invalid runtime model request header");
            else if (status == -1) {
                g_child_event_active = CHILD_EVENT_DISPLAY;
                child_display_append(g_child_event_header, g_child_event_header_len);
            } else if (status == 1) {
                g_child_event_active = CHILD_EVENT_DISCARD;
                /* Also reject a header begun before Stop/WAITING: the request
                 * identity is captured at RS, not when its last byte arrives. */
                if (!g_interrupt_pending && !g_child_stop_requested &&
                    g_child_event_slot_epoch == g_model_rpc_slots[0].epoch) {
                    if (!model_rpc_start(id, NULL, 1)) model_rpc_send_start_error(id, "Could not admit the internal model request for the selected engine");
                    else {
                        g_child_event_active = CHILD_EVENT_MODEL;
                        g_child_event_epoch = model_rpc_slot_input_epoch(0);
                    }
                } else {
                    g_child_event_active = CHILD_EVENT_DISCARD;
                }
            }
            if (data[used - 1] == '\n') drain_child_event_finish();
            continue;
        }
        const char *end = memchr(data + used, '\n', n - used);
        size_t count = end ? (size_t)(end - data) + 1 - used : n - used;
        if (g_child_event_active == CHILD_EVENT_MODEL)
            count = model_rpc_input_append(g_child_event_epoch, data + used, count);
        else if (g_child_event_active == CHILD_EVENT_DISPLAY) child_display_append(data + used, count);
        if (!count) break; /* owned upload staging is full; retain all unread bytes */
        used += count;
        if (data[used - 1] == '\n') drain_child_event_finish();
    }
    return used;
}

static int child_stdout_can_drain(void) {
    return g_child_event_active != CHILD_EVENT_MODEL || model_rpc_input_room(g_child_event_epoch) != 0;
}

static void child_input_reset(void) {
    g_child_stdout_len = g_child_stdout_used = 0;
    g_child_event_active = 0; g_child_event_header_len = 0;
    g_child_event_line.len = 0;
    if (g_child_event_line.ptr) g_child_event_line.ptr[0] = '\0';
}

static void agent_buf_reset(void) {
    g_alen = g_abase = 0;
    g_interrupt_pending = 0;
    g_line_out_len = g_line_err_len = 0;
    child_input_reset();
}

static void sse_close_all(void);
static void close_pipes(void);

/* ==================== process management ==================== */

/* Async-signal-safe: also used from the termination handler. */
static void child_signal(int sig) {
    if (g_child <= 0) return;
#ifndef _WIN32
    if (g_child_group) { kill(-g_child, sig); return; }
#endif
    kill(g_child, sig);
}

static void reap_child(void) {
    model_download_progress_tick();
    if (g_dl_pid > 0) {
        int dst;
        if (waitpid(g_dl_pid, &dst, WNOHANG) == g_dl_pid) {
            int code = WIFEXITED(dst) ? WEXITSTATUS(dst) : -1;
            printf("model: download of %s finished (exit %d)\n", g_dl_variant, code);
            if (code != 0 && !g_dl_stop_requested) model_download_read_failure();
            if (g_active_download_task) {
                char failed[300];
                snprintf(failed, sizeof failed, "model download failed%s%s", g_dl_error[0] ? ": " : "", g_dl_error);
                if (code == 0) task_mark_completed(g_active_download_task, "model download completed");
                else task_mark_failed(g_active_download_task, failed, g_dl_variant);
                g_active_download_task = 0;
            }
            g_dl_result = code == 0 ? 1 : -1;
            if (g_dl_progress_fd >= 0) { close(g_dl_progress_fd); g_dl_progress_fd = -1; }
            g_dl_pid = -1;   /* keep g_dl_variant so status can report 100 / completion once */
#ifndef _WIN32
            /* Only a verified, unstopped model continues with its encoder, in
             * the same store it was admitted to. Revalidate absence now: the
             * file may have arrived another way while the model downloaded. */
            char next[48], finished[48], rel[1024], current[DSTUDIO_PATH_MAX];
            long long bytes = 0;
            cstr_copy(next, sizeof next, g_dl_next);
            cstr_copy(finished, sizeof finished, g_dl_variant);
            g_dl_next[0] = '\0';
            if (next[0] && code == 0 && !g_dl_stop_requested) {
                model_download_details(next, rel, sizeof rel, &bytes);
                if (!realpath(g_ds4_dir, current) || strcmp(current, g_dl_directory)) {
                    printf("model: %s finished; its vision encoder %s was not started because "
                           "another engine checkout is now selected\n", finished, next);
                } else if (!file_present_in_dir(g_dl_directory, rel)) {
                    unsigned long long task = 0;
                    model_download_refusal why = {0};
                    if (model_download_begin(next, &task, &why)) {
                        cstr_copy(g_dl_companion_of, sizeof g_dl_companion_of, finished);
                        printf("model: %s finished; downloading its vision encoder %s\n", finished, next);
                    } else {
                        printf("model: %s finished; its vision encoder %s could not start: %s\n",
                               finished, next, why.error ? why.error : "unknown error");
                    }
                }
            }
#endif
        }
    }
    if (g_child <= 0) return;
    if (g_child_stop_requested && g_child_stop_deadline && dstudio_now_ms() >= g_child_stop_deadline) {
        child_signal(SIGKILL);
        g_child_stop_deadline = 0;
    }
    int st;
    if (waitpid(g_child, &st, WNOHANG) == g_child) {
#ifndef _WIN32
        /* The bridge is gone: nothing it started may outlive it. */
        if (g_child_group) kill(-g_child, SIGKILL);
#endif
        g_child_group = 0;
        if (g_child_stop_requested) {
            g_child = -1;
            g_child_stop_requested = 0;
            g_child_stop_deadline = 0;
#ifdef _WIN32
            g_child_win_pid = 0;
#endif
            close_pipes();
            g_mode = ENGINE_NONE; g_external_server = 0; g_ready = 0;
            g_load_pct = 0; g_engine_err[0] = '\0';
            cstr_copy(g_stage, sizeof g_stage, "Engine stopped");
            return;
        }
        int interrupted_exit = g_interrupt_pending &&
            g_last_engine_line[0] &&
            (strstr(g_last_engine_line, "ds4-agent: interrupted") ||
             !strcmp(g_last_engine_line, "interrupted"));
        /* The child died on its own (a clean stop goes through stop_child, which
         * reaps it there). Record WHY — exit code/signal + its last line — so the
         * UI can show the reason instead of just "Server unreachable". */
        if (interrupted_exit)
            snprintf(g_engine_err, sizeof g_engine_err, "agent/design turn interrupted");
        else if (WIFSIGNALED(st))
            snprintf(g_engine_err, sizeof g_engine_err, "engine stopped (signal %d)%s%.200s",
                     WTERMSIG(st), g_last_engine_line[0] ? " — " : "", g_last_engine_line);
        else
            snprintf(g_engine_err, sizeof g_engine_err, "engine exited (code %d)%s%.200s",
                     WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                     g_last_engine_line[0] ? " — " : "", g_last_engine_line);
        printf("engine: pid %d terminated — %s\n", (int)g_child, g_engine_err);
        dstudio_log_event(interrupted_exit ? "info" : "error", "engine",
                          g_active_turn_task ? g_active_turn_task : g_active_launch_task,
                          "pid %d terminated: %s", (int)g_child, g_engine_err);
        if (g_active_turn_task) {
            if (interrupted_exit)
                task_mark_canceled(g_active_turn_task, "agent/design turn interrupted");
            else
                task_mark_incomplete(g_active_turn_task,
                                     "engine process stopped before completing the turn",
                                     g_engine_err[0] ? g_engine_err : "unknown process failure");
            g_active_turn_task = 0;
        }
        if (g_active_launch_task) {
            task_mark_failed(g_active_launch_task,
                             "engine process stopped before becoming ready",
                             g_engine_err[0] ? g_engine_err : "unknown process failure");
            g_active_launch_task = 0;
            g_active_launch_mode = ENGINE_NONE;
        }
        if (!interrupted_exit && MODE_IS_PIPED(g_mode) && g_agent_working) {
            char msg[640];
            int n = snprintf(msg, sizeof msg,
                "\nEngine process stopped before completing the turn: %s\n",
                g_engine_err[0] ? g_engine_err : "unknown process failure");
            if (n > 0) agent_buf_append(msg, (size_t)n);
        }
        g_agent_working = 0;
        g_agent_session_working = 0;
        g_interrupt_pending = 0;
        g_active_turn_compacting = 0;
        g_child = -1;
#ifdef _WIN32
        g_child_win_pid = 0;
#endif
        close_pipes();
        g_mode = ENGINE_NONE;
        g_ready = 0;
        g_load_pct = 0;
        snprintf(g_stage, sizeof g_stage, "%s", interrupted_exit ? "Turn interrupted" : "Engine stopped");
    }
}

static void close_pipes(void) {
    model_rpc_cancel();
    child_input_reset();
    if (g_in_fd  >= 0) { close(g_in_fd);  g_in_fd  = -1; }
    if (g_out_fd >= 0) { close(g_out_fd); g_out_fd = -1; }
    if (g_err_fd >= 0) { close(g_err_fd); g_err_fd = -1; }
}

static void request_child_stop(void) {
    model_rpc_cancel();
    sse_close_all();
    if (g_child <= 0) { g_mode = ENGINE_NONE; g_external_server = 0; return; }
    if (g_child_stop_requested) return;
    printf("engine: stopping pid %d…\n", (int)g_child);
    dstudio_log_event("info", "engine", g_active_turn_task ? g_active_turn_task : g_active_launch_task,
                      "stopping pid %d", (int)g_child);
    if (g_active_turn_task) {
        task_mark_canceled(g_active_turn_task, "engine stopped by DStudio");
        g_active_turn_task = 0;
    }
    if (g_active_launch_task) {
        task_mark_canceled(g_active_launch_task, "engine stopped by DStudio");
        g_active_launch_task = 0;
        g_active_launch_mode = ENGINE_NONE;
    }
    child_signal(SIGTERM);
    g_child_stop_requested = 1;
    g_child_stop_deadline = dstudio_now_ms() + 3000;
    g_ready = 0;
    g_agent_working = 0;
    g_agent_session_working = 0;
    g_interrupt_pending = 0;
    g_active_turn_compacting = 0;
    cstr_copy(g_stage, sizeof g_stage, "Stopping the engine…");
}

/* Only shutdown uses this bounded wait. Interactive callers request a stop
 * and let the owner reap/escalate it while continuing to serve control traffic. */
static void stop_child(void) {
    request_child_stop();
    resident_request_stop("DStudio shutdown");
    while (g_child > 0) { reap_child(); if (g_child > 0) usleep(10000); }
    resident_shutdown();
}

/* Kills the EXTERNAL process holding a port (a ds4-server started outside the
 * launcher, e.g. from a terminal): the ds4 instance-lock forbids two large
 * processes, so to switch to agent/design we must free port 28000. Finds the
 * listeners via lsof, SIGTERMs them (never ourselves / our own child), waits
 * for the port to free, escalates to SIGKILL. Best-effort: returns 1 if the
 * port is free afterwards. The launcher runs as the user, so this only ever
 * touches the user's own processes. */
static int kill_external_server(int port) {
#ifdef _WIN32
    /* Windows avoids taskkill heuristics: DStudio can supervise processes it
     * starts, but external listeners must be stopped explicitly by the user. */
    return !port_listening(port);
#else
    char cmd[96];
    snprintf(cmd, sizeof cmd, "lsof -nP -iTCP:%d -sTCP:LISTEN -t 2>/dev/null", port);
    pid_t pids[32];
    int np = 0;
    FILE *fp = popen(cmd, "r");
    if (fp) {
        char ln[32];
        while (np < 32 && fgets(ln, sizeof ln, fp)) {
            long v = strtol(ln, NULL, 10);
            if (v > 0 && (pid_t)v != getpid() && (pid_t)v != g_child) pids[np++] = (pid_t)v;
        }
        pclose(fp);
    }
    if (np == 0) return !port_listening(port); /* nothing found: maybe already gone */
    for (int i = 0; i < np; i++) { printf("engine: freeing port %d — SIGTERM %d\n", port, (int)pids[i]); kill(pids[i], SIGTERM); }
    for (int t = 0; t < 30 && port_listening(port); t++) usleep(100000); /* up to 3s */
    if (port_listening(port)) {
        for (int i = 0; i < np; i++) kill(pids[i], SIGKILL);
        for (int t = 0; t < 20 && port_listening(port); t++) usleep(100000); /* up to 2s */
    }
    return !port_listening(port);
#endif
}

/* Common to both spawns: prepares the Metal env in the child. Flash uses the
 * upstream residency path whenever the complete launch fits the measured Metal
 * budget; oversized models keep the lazy mapped path. */
static void child_setenv_metal(const engine_cfg *cfg) {
    if (!model_is_laguna() && !model_is_qwen() &&
        !model_file_is_deepseek41(current_model_rel())) {
        const int resident_flash = !g_ssd_streaming_effective &&
            model_is_flash() && flash_config_fits_metal(cfg, g_dspark_enabled, NULL, NULL);
        if (resident_flash) {
            unsetenv("DS4_METAL_NO_RESIDENCY");
            unsetenv("DS4_METAL_NO_MODEL_WARMUP");
        } else {
            setenv("DS4_METAL_NO_RESIDENCY", "1", 1);
            setenv("DS4_METAL_NO_MODEL_WARMUP", "1", 1);
        }
        setenv("DS4_METAL_PREFILL_CHUNK", "1024", 1);
        setenv("DS4_METAL_GRAPH_TOKEN_SPLIT_LAYERS", "0", 1);
        /* Upstream 4893e0c seeds the streamed-expert cache from mapped
         * prefill layers; with our no-residency map (model >> RAM) those
         * views are not present, so the second prefill fails with
         * "Metal model range ... is not covered by mapped model views".
         * Disabled by default (settings: Metal expert hotlist seed); the
         * upstream kill switch restores the stable pread-based seed. */
        if (g_metal_hotlist_seed)
            unsetenv("DS4_METAL_DISABLE_STREAMING_EXPERT_HOTLIST");
        else
            setenv("DS4_METAL_DISABLE_STREAMING_EXPERT_HOTLIST", "1", 1);
    } else {
        /* Laguna deliberately validates that it is running the untouched
         * full-residency Metal path. A GUI process can inherit these knobs
         * from an earlier launch, so remove them instead of merely omitting
         * new values. */
        unsetenv("DS4_METAL_NO_RESIDENCY");
        unsetenv("DS4_METAL_NO_MODEL_WARMUP");
        unsetenv("DS4_METAL_PREFILL_CHUNK");
        unsetenv("DS4_METAL_GRAPH_TOKEN_SPLIT_LAYERS");
        unsetenv("DS4_METAL_DISABLE_STREAMING_EXPERT_HOTLIST");
    }
    if (g_dspark_enabled) setenv("DS4_DSPARK_STATS", "1", 1);
    else unsetenv("DS4_DSPARK_STATS");
    /* GLM streaming: the batch-selected-addr prefill path fails on partial
     * model maps (model >> RAM); the full-layer prefill path is the one that
     * works with the on-demand exact-view fallback. */
    if (model_is_glm())
        setenv("DS4_METAL_GLM_STREAMING_PREFILL_FULL_LAYER", "1", 1);
}

/* Metal sources are loaded relative to the cwd (ds4_metal.m). With
 * the agent's --chdir the cwd becomes the project working dir, so they must
 * be forced to absolute via the env overrides, otherwise "metal backend
 * unavailable". Cover the union of the pinned forks' required sources; a
 * fork ignores entries outside its own library. This selects source paths,
 * not model capabilities (loading a vision shader does not enable vision). */
static const char *const METAL_SRC[][2] = {
    {"DS4_METAL_FLASH_ATTN_SOURCE", "flash_attn.metal"},
    {"DS4_METAL_DENSE_SOURCE",      "dense.metal"},
    {"DS4_METAL_GLM53_BF16_SOURCE", "glm53_bf16.metal"},
    {"DS4_METAL_GLM53_VISION_SOURCE", "glm53_vision.metal"},
    {"DS4_METAL_DEEPSEEK4_VISION_SOURCE", "deepseek4_vision.metal"},
    {"DS4_METAL_GLM53_KDA_SOURCE",  "glm53_kda.metal"},
    {"DS4_METAL_MOE_SOURCE",        "moe.metal"},
    {"DS4_METAL_DSV4_HC_SOURCE",    "dsv4_hc.metal"},
    {"DS4_METAL_UNARY_SOURCE",      "unary.metal"},
    {"DS4_METAL_DSV4_KV_SOURCE",    "dsv4_kv.metal"},
    {"DS4_METAL_DSV41_SOURCE",      "dsv41.metal"},
    {"DS4_METAL_DSV4_ROPE_SOURCE",  "dsv4_rope.metal"},
    {"DS4_METAL_DSV4_MISC_SOURCE",  "dsv4_misc.metal"},
    {"DS4_METAL_LAGUNA_SOURCE",     "laguna.metal"},
    {"DS4_METAL_DFLASH_SOURCE",     "dflash.metal"},
    {"DS4_METAL_QWEN4_SOURCE",      "qwen4.metal"},
    {"DS4_METAL_QWEN4_VISION_SOURCE", "qwen4_vision.metal"},
    {"DS4_METAL_ARGSORT_SOURCE",    "argsort.metal"},
    {"DS4_METAL_CPY_SOURCE",        "cpy.metal"},
    {"DS4_METAL_CONCAT_SOURCE",     "concat.metal"},
    {"DS4_METAL_GET_ROWS_SOURCE",   "get_rows.metal"},
    {"DS4_METAL_SUM_ROWS_SOURCE",   "sum_rows.metal"},
    {"DS4_METAL_SOFTMAX_SOURCE",    "softmax.metal"},
    {"DS4_METAL_REPEAT_SOURCE",     "repeat.metal"},
    {"DS4_METAL_GLU_SOURCE",        "glu.metal"},
    {"DS4_METAL_NORM_SOURCE",       "norm.metal"},
    {"DS4_METAL_BIN_SOURCE",        "bin.metal"},
    {"DS4_METAL_SET_ROWS_SOURCE",   "set_rows.metal"},
};

static void child_setenv_metal_sources(const char *ds4_abs) {
    char p[DSTUDIO_PATH_MAX + 64];
    for (size_t i = 0; i < sizeof METAL_SRC / sizeof METAL_SRC[0]; i++) {
        snprintf(p, sizeof p, "%s/metal/%s", ds4_abs, METAL_SRC[i][1]);
        setenv(METAL_SRC[i][0], p, 1);
    }
}

/* Writable directory for USER-authored skills (created via the web UI). Each skill is
 * <dir>/<id>/SKILL.md and is available to both Agent and Design. */
static void user_skills_dir(char *out, size_t outsz) {
#ifdef _WIN32
    const char *base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) base = getenv("USERPROFILE");
    snprintf(out, outsz, "%s\\DStudio\\ds4-skills", base ? base : ".");
#else
    const char *home = getenv("HOME");
    snprintf(out, outsz, "%s/.local/share/flashcards/ds4-skills", home ? home : ".");
#endif
}

/* Point the engine at user-authored skills and at the separate design-system /
 * craft libraries. There is intentionally no shipped or cybersecurity skill
 * source: skill() resolves only the writable user directory. */
static void steer_prepare(void);
static void steer_child_env(void);
#ifndef _WIN32
static int pdf_ocr_helper(char *out, size_t outsz);
#endif
static void child_setenv_skills(void) {
    steer_child_env();
    if (g_web_dir[0]) {
        char p[1100];
        snprintf(p, sizeof p, "%s/extension", g_web_dir);
        setenv("DS4UI_SKILLS_DIR", p, 1);
        snprintf(p, sizeof p, "%s/src/harness/cowork/office_tool.py", g_web_dir);
        setenv("DS4UI_COWORK_HELPER", p, 1);
    }
#ifndef _WIN32
    /* Cowork tables read text-less PDF pages with the same local OCR helper. */
    char ocr_helper[DSTUDIO_PATH_MAX];
    if (pdf_ocr_helper(ocr_helper, sizeof ocr_helper)) setenv("DSTUDIO_OCR_HELPER", ocr_helper, 1);
    else unsetenv("DSTUDIO_OCR_HELPER");
#endif
    /* Local GLM 5.3 and DeepSeek Vision-Exp receive their matching encoder and
     * inspect pixels natively. Laguna and every non-native/remote runtime are
     * deliberately text-only; the guard also fails closed for stale schemas. */
    char vurl[64];
    snprintf(vurl, sizeof vurl, "http://127.0.0.1:%d", g_http_port);
    setenv("DS4UI_DSTUDIO_URL", vurl, 1);
    if (model_is_laguna()) setenv("DS4UI_DISABLE_VISION", "1", 1);
    else unsetenv("DS4UI_DISABLE_VISION");
    char u[1100];
    user_skills_dir(u, sizeof u);
    setenv("DS4UI_USER_SKILLS_DIR", u, 1);
}

static void reset_progress(const char *stage0) {
    g_load_pct = 5;
    g_ready = 0;
    snprintf(g_stage, sizeof g_stage, "%s", stage0);
    g_line_out_len = g_line_err_len = 0;
    g_engine_err[0] = g_last_engine_line[0] = '\0';   /* fresh start: clear the last death reason */
}

#ifdef _WIN32
static void win_arg_append(char *cmd, size_t cap, const char *arg) {
    size_t o = strlen(cmd);
    if (o && o + 1 < cap) cmd[o++] = ' ';
    if (o + 1 >= cap) return;
    cmd[o++] = '"';
    int bs = 0;
    for (const char *p = arg ? arg : ""; *p && o + 4 < cap; p++) {
        if (*p == '\\') { bs++; continue; }
        if (*p == '"') {
            while (bs-- > 0 && o + 1 < cap) cmd[o++] = '\\';
            if (o + 1 < cap) cmd[o++] = '\\';
            if (o + 1 < cap) cmd[o++] = '"';
            bs = 0;
            continue;
        }
        while (bs-- > 0 && o + 1 < cap) cmd[o++] = '\\';
        cmd[o++] = *p;
        bs = 0;
    }
    while (bs-- > 0 && o + 2 < cap) { cmd[o++] = '\\'; cmd[o++] = '\\'; }
    if (o + 1 < cap) cmd[o++] = '"';
    cmd[o] = '\0';
}

static void win_join_path(char *out, size_t outsz, const char *a, const char *b) {
    snprintf(out, outsz, "%s\\%s", a ? a : ".", b ? b : "");
}

static int win_app_dir(char *out, size_t outsz) {
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)outsz);
    if (n == 0 || n >= outsz) return 0;
    char *s1 = strrchr(out, '\\');
    char *s2 = strrchr(out, '/');
    char *slash = s1 > s2 ? s1 : s2;
    if (!slash) return 0;
    *slash = '\0';
    return 1;
}

static void win_copy_packaged_file_to_ds4(const char *name) {
    char appdir[DSTUDIO_PATH_MAX];
    if (!win_app_dir(appdir, sizeof appdir)) return;
    char src[DSTUDIO_PATH_MAX + 128], dst[DSTUDIO_PATH_MAX + 128];
    win_join_path(src, sizeof src, appdir, name);
    win_join_path(dst, sizeof dst, g_ds4_dir, name);
    if (access(src, R_OK) != 0) return;
    if (!_stricmp(src, dst)) return;
    CopyFileA(src, dst, FALSE);
}

static void win_copy_packaged_engine_to_ds4(void) {
    static const char *files[] = {
        "ds4-server.exe",
        "ds4-agent-jsonl.exe",
        "ds4-cowork.exe",
        "ds4-agent-jsonl.ver",
        "ds4-design.exe",
        NULL
    };
    for (int i = 0; files[i]; i++) win_copy_packaged_file_to_ds4(files[i]);
}

static void win_remove_copied_posix_runtime_from_ds4(void) {
    static const char *dlls[] = {
        "msys-2.0.dll", "msys-gcc_s-seh-1.dll",
        "msys-z-1.dll", "msys-zstd-1.dll",
        "msys-iconv-2.dll", "msys-intl-8.dll",
        "msys-curl-4.dll", "msys-nghttp2-14.dll",
        "msys-ssl-3.dll", "msys-crypto-3.dll",
        "msys-brotlidec-1.dll", "msys-brotlicommon-1.dll",
        "msys-idn2-0.dll", "msys-psl-5.dll",
        "msys-unistring-5.dll", "msys-ssh2-1.dll",
        "cygwin1.dll", "cyggcc_s-seh-1.dll",
        NULL
    };
    for (int i = 0; dlls[i]; i++) {
        char path[DSTUDIO_PATH_MAX + 128];
        win_join_path(path, sizeof path, g_ds4_dir, dlls[i]);
        DeleteFileA(path);
    }
}

static void win_prepare_engine_runtime(void) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    win_remove_copied_posix_runtime_from_ds4();
    win_copy_packaged_engine_to_ds4();

    static char prepared_for[DSTUDIO_PATH_MAX] = "";
    if (!strcmp(prepared_for, g_ds4_dir)) return;

    char appdir[DSTUDIO_PATH_MAX];
    if (!win_app_dir(appdir, sizeof appdir)) appdir[0] = '\0';
    const char *old = getenv("PATH");
    const char *prefix_fmt = "C:\\msys64\\usr\\bin;C:\\msys64\\ucrt64\\bin;C:\\msys64\\mingw64\\bin;C:\\msys64\\clang64\\bin;C:\\cygwin64\\bin;%s;%s";
    size_t need = strlen(g_ds4_dir) + strlen(appdir) + (old ? strlen(old) : 0) + 220;
    char *path = malloc(need);
    if (!path) return;
    snprintf(path, need, prefix_fmt, g_ds4_dir, appdir);
    if (old && old[0]) {
        size_t len = strlen(path);
        snprintf(path + len, need - len, ";%s", old);
    }
    _putenv_s("PATH", path);
    free(path);
    cstr_copy(prepared_for, sizeof prepared_for, g_ds4_dir);
}

static int win_spawn(const char *cwd, char *const argv[], int want_stdin,
                     int new_console,
                     int *in_w, int *out_r, int *err_r, pid_t *pid_out,
                     char *err, size_t errsz) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_r = NULL, in_w_h = NULL, out_r_h = NULL, out_w = NULL, err_r_h = NULL, err_w = NULL;
    if (want_stdin && !CreatePipe(&in_r, &in_w_h, &sa, 0)) {
        snprintf(err, errsz, "CreatePipe(stdin) failed");
        return 0;
    }
    if (!CreatePipe(&out_r_h, &out_w, &sa, 0) || !CreatePipe(&err_r_h, &err_w, &sa, 0)) {
        snprintf(err, errsz, "CreatePipe(stdout/stderr) failed");
        if (in_r) CloseHandle(in_r); if (in_w_h) CloseHandle(in_w_h);
        if (out_r_h) CloseHandle(out_r_h); if (out_w) CloseHandle(out_w);
        if (err_r_h) CloseHandle(err_r_h); if (err_w) CloseHandle(err_w);
        return 0;
    }
    if (in_w_h) SetHandleInformation(in_w_h, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r_h, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r_h, HANDLE_FLAG_INHERIT, 0);

    char cmd[32768] = "";
    for (int i = 0; argv[i]; i++) win_arg_append(cmd, sizeof cmd, argv[i]);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = want_stdin ? in_r : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    DWORD create_flags = CREATE_NEW_PROCESS_GROUP;
    if (new_console) {
        /* Agent/Design are MSYS/Cygwin console processes. They need a real
         * console so api_agent_interrupt can AttachConsole() and deliver
         * CTRL_BREAK; the window is hidden. */
        create_flags |= CREATE_NEW_CONSOLE;
        si.dwFlags |= STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
    }
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                             create_flags, NULL, cwd, &si, &pi);
    if (in_r) CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        snprintf(err, errsz, "CreateProcess failed for %s (error %lu)", argv[0], GetLastError());
        if (in_w_h) CloseHandle(in_w_h);
        CloseHandle(out_r_h);
        CloseHandle(err_r_h);
        return 0;
    }
    CloseHandle(pi.hThread);
    g_last_spawn_win_pid = pi.dwProcessId;
    if (want_stdin) *in_w = (int)(intptr_t)in_w_h;
    else if (in_w) *in_w = -1;
    *out_r = (int)(intptr_t)out_r_h;
    *err_r = (int)(intptr_t)err_r_h;
    *pid_out = (pid_t)pi.hProcess;
    return 1;
}
#endif

/* Starts ds4-server. out/err piped to us for progress. */
/* Resolve only the DSpark support GGUF that matches the active main model.
 * Accepting an arbitrary fallback silently couples incompatible hidden states. */
static int resolve_dspark_file(char *out, size_t outsz) {
    out[0] = '\0';
    char full[DSTUDIO_PATH_MAX + 1100];
    snprintf(full, sizeof full, "%s/%s", g_ds4_dir, current_dspark_rel());
    if (access(full, R_OK) == 0) {
        cstr_copy(out, outsz, full);
        return 1;
    }
    return 0;
}

/* The engine server has no LAN authorization of its own. Its listener stays on
 * loopback whatever address the DStudio listener (g_bind_host) uses: LAN clients
 * reach it only through the /v1 proxy and that proxy's admission checks. */
#define ENGINE_BIND_HOST "127.0.0.1"

static int spawn_server_prepared(const engine_cfg *cfg, char *err, size_t errsz,
                                 launch_prepared *prepared) {
    if (model_file_is_resident(current_model_rel())) {
        snprintf(err, errsz, "This model runs on DStudio's llama.cpp engine and starts through its owned launch preparation"); return 0;
    }
    if (native_launch_preflight(cfg, ENGINE_SERVER, current_model_rel(), 0,
                                g_dspark_enabled, err, errsz)) return 0;
#ifndef _WIN32
    /* A plain upstream `make` can replace the managed server with a binary
     * that does not expose exact decode throughput. Repair that drift before
     * launching Chat instead of silently dropping tok/s from the transcript. */
    if (!prepared && !setup_ensure_server_metrics_runtime(err, errsz)) return 0;
#endif
    if (port_listening(cfg->port)) {
        snprintf(err, errsz, "port %d already in use: close the other process or change port", cfg->port);
        return 0;
    }
    char kvdir[2048] = "";
    kv_dir_for_model(current_model_rel(), kvdir, sizeof kvdir);  /* per-model cache */
    if (!prepared) mkpath(kvdir);
    if (!cfg_ssd_streaming(cfg, 0, err, errsz)) return 0;
    const char *vision_rel = native_selected_vision_encoder();

    char dspark_path[DSTUDIO_PATH_MAX];
    int dspark_on = 0;
    if (g_dspark_enabled) {
        if (!resolve_dspark_file(dspark_path, sizeof dspark_path)) {
            snprintf(err, errsz,
                     "DSpark is enabled but no DSpark support GGUF was found in %s/gguf "
                     "(download it from Settings first)", g_ds4_dir);
            return 0;
        }
        dspark_on = 1;
    }

    char ports[16], ctxs[16], pows[16], kvs[16], mins[16];
    snprintf(ports, sizeof ports, "%d", cfg->port);
    snprintf(ctxs,  sizeof ctxs,  "%d", cfg->ctx);
    snprintf(pows,  sizeof pows,  "%d", cfg->power);
    snprintf(kvs,   sizeof kvs,   "%d", cfg->kv_space_mb);
    snprintf(mins,  sizeof mins,  "%d", cfg->kv_min_tok);

#ifdef _WIN32
    if (!file_present("ds4-server.exe")) {
        snprintf(err, errsz, "ds4-server.exe not found in %s — use the Windows CPU artifact", g_ds4_dir);
        return 0;
    }
    win_prepare_engine_runtime();
    int op[2], ep[2];
    (void)op; (void)ep;
    char exe[2200];
    win_join_path(exe, sizeof exe, g_ds4_dir, "ds4-server.exe");
    char *argv[32]; int n = 0;
    argv[n++] = exe; argv[n++] = "-m"; argv[n++] = (char *)current_model_rel(); argv[n++] = "--cpu";
    argv[n++] = "--host"; argv[n++] = ENGINE_BIND_HOST; argv[n++] = "--port"; argv[n++] = ports;
    argv[n++] = "--ctx"; argv[n++] = ctxs;
    if (!model_is_glm() && !model_is_laguna()) { argv[n++] = "--power"; argv[n++] = pows; }
    if (vision_rel) { argv[n++] = "--vision"; argv[n++] = (char *)vision_rel; }
    argv[n++] = "--kv-disk-dir"; argv[n++] = kvdir; argv[n++] = "--kv-disk-space-mb"; argv[n++] = kvs;
    argv[n++] = "--kv-cache-min-tokens"; argv[n++] = mins; argv[n++] = "--cors";
    if (dspark_on) { argv[n++] = "--dspark"; argv[n++] = "--mtp-model"; argv[n++] = dspark_path; }
    argv[n] = NULL;
    pid_t pid = 0;
    if (!win_spawn(g_ds4_dir, argv, 0, 0, NULL, &g_out_fd, &g_err_fd, &pid, err, errsz))
        return 0;
    g_child_win_pid = g_last_spawn_win_pid;
    g_child = pid; g_mode = ENGINE_SERVER; g_external_server = 0; g_cfg = *cfg;
    reset_progress("Starting the server…");
    printf("engine: server pid %ld (port %d, windows cpu)\n", (long)pid, cfg->port);
    return 1;
#else
    int pld_runtime = prepared ? prepared->server_pld : run_build_server_pld();
    if (pld_runtime == 0) {
        snprintf(err, errsz, "could not build Chat prompt lookup patch; check upstream anchors/build output");
        return 0;
    }
    const char *server_exe = pld_runtime > 0 ? "./ds4-server-pld" : "./ds4-server";
    int op[2], ep[2];
    if (pipe(op) != 0 || pipe(ep) != 0) { snprintf(err, errsz, "pipe failed"); return 0; }

    pid_t pid = fork();
    if (pid < 0) { snprintf(err, errsz, "fork: %s", strerror(errno)); return 0; }
    if (pid == 0) {
        if (chdir(g_ds4_dir) != 0) _exit(127);
        child_setenv_metal(cfg);
        dup2(op[1], STDOUT_FILENO);
        dup2(ep[1], STDERR_FILENO);
        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        if (g_srv_fd >= 0) close(g_srv_fd);
        char *argv[32]; int n = 0;
        argv[n++] = (char *)server_exe; argv[n++] = "-m"; argv[n++] = (char *)current_model_rel();
        argv[n++] = "--host"; argv[n++] = ENGINE_BIND_HOST; argv[n++] = "--port"; argv[n++] = ports;
        argv[n++] = "--ctx"; argv[n++] = ctxs;
        if (!model_is_glm() && !model_is_laguna()) { argv[n++] = "--power"; argv[n++] = pows; }
        if (vision_rel) { argv[n++] = "--vision"; argv[n++] = (char *)vision_rel; }
        if (g_ssd_streaming_effective) argv[n++] = "--ssd-streaming";
        /* GLM: the auto expert-cache budget lands under the per-token working
         * set (heavy thrashing); a larger explicit budget decodes ~2x faster.
         * The engine still self-caps it after context/KV accounting. */
        if (g_ssd_streaming_effective && model_is_glm()) {
            argv[n++] = "--ssd-streaming-cache-experts"; argv[n++] = "32GB";
        }
        argv[n++] = "--kv-disk-dir"; argv[n++] = kvdir; argv[n++] = "--kv-disk-space-mb"; argv[n++] = kvs;
        argv[n++] = "--kv-cache-min-tokens"; argv[n++] = mins;
        argv[n++] = "--cors";
        if (dspark_on) { argv[n++] = "--dspark"; argv[n++] = "--mtp-model"; argv[n++] = dspark_path; }
        argv[n] = NULL;
        execv(server_exe, argv);
        _exit(127);
    }
    close(op[1]); close(ep[1]);
    g_out_fd = op[0]; g_err_fd = ep[0];
    set_nonblock(g_out_fd); set_nonblock(g_err_fd);
    g_child = pid; g_mode = ENGINE_SERVER; g_external_server = 0; g_cfg = *cfg;
    reset_progress("Starting the server…");
    printf("engine: server pid %d (port %d)\n", (int)pid, cfg->port);
    return 1;
#endif
}

static int spawn_server(const engine_cfg *cfg, char *err, size_t errsz) {
    return spawn_server_prepared(cfg, err, errsz, NULL);
}

#include "dstudio_patch.c"

/* Build the -sys text injected into the piped engines. Design already owns the
 * complete tool schemas and loads skill/design/craft packs on demand. Do not
 * copy a selected DESIGN.md (or the complete 150+ pack catalog) into its
 * bootstrap prompt: doing so makes every process prefill thousands of
 * avoidable tokens before it can accept the first message. Preserve the
 * selection as a small binding instruction instead; the first model turn then
 * loads the exact local pack through design_system()/skill(). */
static char *build_skill_sys(int mode, int structured_tools) {
    if (!g_web_dir[0]) return NULL;
    const int design_mode = mode == ENGINE_DESIGN;
    const int cowork_mode = mode == ENGINE_COWORK;
    /* The owned 27B Agent/Cowork adapter sends the complete signatures in
     * request.tools. Keep operational instructions here, but do not advertise
     * a second catalog inside system text. Never strip user-authored content;
     * other native/DSML runtimes still need the inline declarations below. */
    char path[2300];
    char *buf = NULL; size_t len = 0, cap = 0;

    if (design_mode) {
        const size_t ctxcap = 4096;
        char *ctx = malloc(ctxcap);
        if (!ctx) return NULL;
        size_t o = 0;
        o += (size_t)snprintf(ctx + o, ctxcap - o,
            "## DStudio runtime selection\n\n");
        if (g_design_system[0]) {
            o += (size_t)snprintf(ctx + o, ctxcap - o,
                "The active design-system id is `%s`. Its full pack is intentionally "
                "loaded on demand, not duplicated in this startup prompt. On the first "
                "user turn, call `design_system(\"%s\")` before choosing tokens or "
                "building, then follow the returned pack and inventory.\n",
                g_design_system, g_design_system);
        } else {
            o += (size_t)snprintf(ctx + o, ctxcap - o,
                "No design-system pack is selected. Use a built-in direction unless the "
                "user supplies an exact pack id; never guess a pack id.\n");
        }
        if (g_skill[0]) {
            o += (size_t)snprintf(ctx + o, ctxcap - o,
                "The active user skill id is `%s`. On the first user turn, call "
                "`skill(\"%s\")` before doing the work; the full skill stays out of the "
                "startup prompt and is returned by that local tool.\n",
                g_skill, g_skill);
        }
        o += (size_t)snprintf(ctx + o, ctxcap - o,
            "Available universal craft ids are `accessibility`, `anti-slop`, "
            "`carousel`, `color`, `layout-responsive`, `motion`, `state-coverage`, "
            "and `typography`. Load only those relevant to the request.\n");
        const int native_vision = !g_remote_base_url[0] &&
                                  native_selected_vision_encoder() != NULL;
        o += (size_t)snprintf(ctx + o, ctxcap - o,
            native_vision
                ? "The selected local runtime has native vision; inspect user pixels with "
                  "`see_image` before reasoning about them.\n"
                : "The selected runtime is text-only. Do not call `see_image` or claim to "
                  "have inspected pixels.\n");
        sys_append(&buf, &len, &cap, ctx, o);
        return buf;
    }

    size_t n = 0;
    if (cowork_mode) {
        snprintf(path, sizeof path, "%s/src/harness/cowork/COWORK.md", g_web_dir);
        n = 0;
        char *cowork_instructions = jsonl_read_file(path, &n);
        sys_append(&buf, &len, &cap, cowork_instructions, n);
    }
    if (g_skill[0]) {
        n = 0;
        char *selected_instructions = read_selected_skill(&n);
        sys_append(&buf, &len, &cap, selected_instructions, n);
    }

    /* On-demand tools. User skills stay out of the startup prompt and are found
     * through the local user catalog; design systems/craft remain separate packs. */
    const size_t catcap = design_mode ? 64 * 1024 : 16 * 1024;
    char *cat = malloc(catcap);
    if (cat) {
        size_t o = 0;
        char dir[2048];
        o += (size_t)snprintf(cat + o, catcap - o,
            "## On-demand packs\n\n"
            "Load a user-authored skill or design pack without restarting by calling these tools "
            "using the same native tool-call format as your other tools. You may call multiple `skill` tools "
            "in one turn when each pack covers a different concern, but default to one "
            "and cap each user request at three `skill` calls total; never load the same "
            "skill twice:\n\n");
        if (structured_tools)
            o += (size_t)snprintf(cat + o, catcap - o,
                "Use the provided function schemas for arguments. `skill` loads a user's "
                "recipe; follow its checklist. `design_system` loads a brand pack; bind "
                "its color, type, component and voice tokens. `pack_file` reads an "
                "allowlisted file only after the pack lists it as available, for example "
                "assets/template.html or references/checklist.md. `skills_search` returns "
                "matching user skill ids and descriptions, best first.\n");
        else
            o += (size_t)snprintf(cat + o, catcap - o,
            "{\"type\":\"function\",\"function\":{\"name\":\"skill\",\"description\":\"Load one of the user's own skill recipes by id, then follow its checklist.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}}}\n"
            "{\"type\":\"function\",\"function\":{\"name\":\"design_system\",\"description\":\"Load a brand pack (color tokens, type, components, voice) by id, then bind its tokens.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}}}\n"
            "{\"type\":\"function\",\"function\":{\"name\":\"pack_file\",\"description\":\"Read an allowlisted pack file such as assets/template.html, references/checklist.md, references/layouts.md, or example.html after a pack lists available files.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}},\"required\":[\"type\",\"name\",\"path\"]}}}\n"
            "{\"type\":\"function\",\"function\":{\"name\":\"skills_search\",\"description\":\"Search the user's skill catalog by topic and get matching ids with one-line descriptions, best first.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},\"required\":[\"query\"]}}}\n");
        const int native_vision = !g_remote_base_url[0] &&
                                  native_selected_vision_encoder() != NULL;
        if (native_vision) {
            /* Agent uses upstream view_image; Design exposes its own
             * see_image tool. Both feed pixels to the selected model itself. */
            o += (size_t)snprintf(cat + o, catcap - o,
                "\nVision: this runtime sees PNG and JPEG pixels natively. Use the "
                "%s tool before reasoning about a screenshot, photo, diagram, "
                "or scanned page. To zoom in, crop the region to a new PNG/JPEG and call "
                "%s on that file.\n",
                design_mode ? "built-in `see_image`" : "built-in `view_image`",
                design_mode ? "see_image" : "view_image");
        } else {
            o += (size_t)snprintf(cat + o, catcap - o,
                "\nVision: this engine is text-only in DStudio. Image attachments, "
                "`view_image`, `see_image`, screenshot inspection and visual fallbacks are "
                "unavailable. Do not claim to have inspected pixels. Ask the user for a text "
                "description or switch to DeepSeek Vision-Exp / GLM 5.3 with its native encoder.\n");
        }
        /* read_pdf and question are Agent-only tools. */
        if (!design_mode) {
            o += (size_t)snprintf(cat + o, catcap - o,
                "\nPDF: to read a PDF file in the workspace call the `read_pdf` tool — pages with a "
                "text layer come back verbatim; scanned/image-only pages are reported and skipped. "
                "Results are cached, so re-reading the same file is "
                "instant. A long document comes back truncated (the text notes where it stops): "
                "call the tool again with pages (e.g. \"11-25\") to continue from there.\n");
            if (structured_tools)
                o += (size_t)snprintf(cat + o, catcap - o,
                    "Use a workspace path; pages accepts \"N\", \"N-M\" or \"N-\".\n");
            else
                o += (size_t)snprintf(cat + o, catcap - o,
                "{\"type\":\"function\",\"function\":{\"name\":\"read_pdf\",\"description\":\"Read the text layer of a local PDF. Scanned/image-only pages are reported and skipped. Long PDFs are truncated at a page cap; pass pages to read a specific range.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to the PDF file in the workspace.\"},\"pages\":{\"type\":\"string\",\"description\":\"Optional page range: \\\"N\\\" (one page), \\\"N-M\\\", or \\\"N-\\\" (from N to the end).\"}},\"required\":[\"path\"]}}}\n");
        }
        if (!design_mode && structured_tools)
            o += (size_t)snprintf(cat + o, catcap - o,
                "Use `question` when the user needs to choose or clarify, then stop the "
                "turn. Its questions argument is a JSON array string of question objects "
                "such as {id,label,type,options}.\n");
        if (!design_mode && !structured_tools)
            o += (size_t)snprintf(cat + o, catcap - o,
                "{\"type\":\"function\",\"function\":{\"name\":\"question\",\"description\":\"Emit a structured question event for the UI. Use when you need the user to choose or clarify, then stop the turn.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"questions\":{\"type\":\"string\",\"description\":\"JSON array of question objects, e.g. [{id,label,type,options}].\"}},\"required\":[\"id\",\"title\",\"questions\"]}}}\n");
        if (mode == ENGINE_AGENT && structured_tools)
            o += (size_t)snprintf(cat + o, catcap - o,
                "Call `gsa_submit_phase` only when a DStudio GSA/RSA phase prompt explicitly "
                "requests it. Submit the complete JSON phase payload through that tool, "
                "then stop the turn; never print the payload as assistant prose.\n");
        if (mode == ENGINE_AGENT && !structured_tools)
            o += (size_t)snprintf(cat + o, catcap - o,
                "{\"type\":\"function\",\"function\":{\"name\":\"gsa_submit_phase\",\"description\":\"Submit one complete GSA or RSA phase as an authoritative structured event. Call only when a DStudio GSA/RSA phase prompt explicitly requests it, then stop the turn. Never print the payload as assistant prose.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"phase\":{\"type\":\"string\",\"enum\":[\"selection\",\"preflight\",\"validation\",\"inventory\",\"capture\",\"structure\",\"review\"]},\"payload\":{\"type\":\"string\",\"description\":\"One complete JSON object matching the requested phase contract.\"}},\"required\":[\"phase\",\"payload\"]}}}\n");
        if (design_mode)
            o += (size_t)snprintf(cat + o, catcap - o,
                "{\"type\":\"function\",\"function\":{\"name\":\"craft\",\"description\":\"Load a universal craft rules pack by id (accessibility before shipping; layout-responsive before any resize).\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}}}\n");
        o += (size_t)snprintf(cat + o, catcap - o, "\n");
        if (design_mode) {
            o += (size_t)snprintf(cat + o, catcap - o,
                "Use `skill(\"id\")`, `design_system(\"id\")` and `craft(\"id\")` when the user "
                "selects or names an exact id. Only skills created by this user are available; "
                "DStudio does not install a skill catalog.\n\n");
            snprintf(dir, sizeof dir, "%s/extension/design-systems", g_web_dir);
            catalog_append(cat, catcap, &o, dir, "DESIGN.md", "Available design systems");
            snprintf(dir, sizeof dir, "%s/extension/craft", g_web_dir);
            catalog_append(cat, catcap, &o, dir, "CRAFT.md", "Craft rules (universal)");
        } else {
            o += (size_t)snprintf(cat + o, catcap - o,
                "Use `skill(\"id\")` when the user selected/named an exact id or a "
                "DStudio workflow provides one. To DISCOVER ids by topic, call "
                "`skills_search(\"...\")` describing in your own words (any language is fine) "
                "what you need — the search is SEMANTIC, so a short natural description works "
                "better than bare keywords — then pick from its results. Search covers only "
                "skills authored by the user; if none match, proceed without a skill. "
                "You may load multiple skills when they cover different concerns, but keep it "
                "bounded: default to one skill, cap each user request at three `skill` calls "
                "total, and never load the same skill twice. Never guess ids that neither the "
                "user nor skills_search gave you.\n\n");
        }
        if (g_skill[0] || (design_mode && g_design_system[0]))
            o += (size_t)snprintf(cat + o, catcap - o,
                "The pack(s) the user selected are already loaded above; use the tools to pull others.\n");
        sys_append(&buf, &len, &cap, cat, o);  /* frees cat */
    }
    return buf;  /* NULL if nothing was appended */
}

/* Metal-only managed upgrades need not change ds4.c. Missing Metal sources
 * are normal for other backends and narrow build fixtures. */
static int engine_metal_source_newer_than(const char *root, const struct stat *binary) {
#ifdef __APPLE__
    char metal[DSTUDIO_PATH_MAX + 32];
    struct stat st;
    int n = snprintf(metal, sizeof metal, "%s/ds4_metal.m", root);
    return n > 0 && (size_t)n < sizeof metal && stat(metal, &st) == 0 &&
           (st.st_mtimespec.tv_sec > binary->st_mtimespec.tv_sec ||
            (st.st_mtimespec.tv_sec == binary->st_mtimespec.tv_sec &&
             st.st_mtimespec.tv_nsec > binary->st_mtimespec.tv_nsec));
#else
    (void)root; (void)binary;
    return 0;
#endif
}


#include "dstudio_unified_patch.c"

/* Materialize a complete patch only in a caller-owned derived source. */
static int jsonl_apply(const char *src_path) {
    size_t n;
    char *buf = unified_read(src_path, &n);
    if (!buf) return patch_fail("cannot read source for patching: %s", src_path);
    jsonl_normalize_newlines(buf, &n);
    if (strstr(buf, JSONL_MARK)) {
        free(buf);
        return patch_fail("source already contains %s: %s", JSONL_MARK, src_path);
    }
    ds4ui_patch_set patch;
    if (!patch_load_set(JSONL_PATCH_DIR, &patch)) { free(buf); return 0; }
    int ok = patch.unified_count && patch_apply_unified(&patch, &buf, &n, "ds4_agent.c");
    patch_free_set(&patch);
    if (!ok) { free(buf); return 0; }
    ok = jsonl_write_file(src_path, buf, n);
    if (!ok) patch_fail("cannot write patched source: %s", src_path);
    free(buf);
    return ok;
}

/* Web adaptations form one complete delta. Never accept a marker as proof of
 * a full patch or silently combine a partial legacy edit with a new variant. */
static int web_cdp_write_temp(const char *src_path, const char *tmp_path) {
    size_t n;
    char *buf = unified_read(src_path, &n);
    if (!buf) return patch_fail("cannot read source for web patching: %s", src_path);
    jsonl_normalize_newlines(buf, &n);
    ds4ui_patch_set patch;
    if (!patch_load_set(WEB_RUNTIME_PATCH_DIR, &patch)) { free(buf); return 0; }
    int ok = patch_apply_unified(&patch, &buf, &n, "ds4_web.c");
    patch_free_set(&patch);
    if (ok && !jsonl_write_file(tmp_path, buf, n))
        ok = patch_fail("cannot write patched web helper: %s", tmp_path);
    free(buf);
    return ok;
}

static void jsonl_unlink_if_exists(const char *path) {
    if (path && path[0]) unlink(path);
}

static int web_cdp_check_anchors(const char *src_path) {
    size_t n;
    char *buf = unified_read(src_path, &n);
    if (!buf) { printf("check-anchors: cannot read %s\n", src_path); return -1; }
    jsonl_normalize_newlines(buf, &n);
    ds4ui_patch_set patch;
    if (!patch_load_set(WEB_RUNTIME_PATCH_DIR, &patch)) { free(buf); return -1; }
    int ok = patch_apply_unified(&patch, &buf, &n, "ds4_web.c");
    patch_free_set(&patch);
    free(buf);
    printf("check-anchors: complete unified web patch %s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}

/* Read-only compatibility gate; retain the CLI spelling for existing callers. */
static int jsonl_check_anchors(const char *src_path) {
    size_t n;
    char *buf = unified_read(src_path, &n);
    if (!buf) { printf("check-anchors: cannot read %s\n", src_path); return -1; }
    jsonl_normalize_newlines(buf, &n);
    if (strstr(buf, JSONL_MARK))
        printf("check-anchors: NOTE source already contains %s (already patched?)\n", JSONL_MARK);
    ds4ui_patch_set patch;
    if (!patch_load_set(JSONL_PATCH_DIR, &patch)) { free(buf); return -1; }
    int ok = patch_apply_unified(&patch, &buf, &n, "ds4_agent.c");
    patch_free_set(&patch); free(buf);
    printf("check-anchors: complete unified Agent patch %s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}

/* `make -f - <target>` in the ds4 dir, with the external build.mk on stdin. */
static int jsonl_make(const char *ds4_abs, const char *target, const char *stage) {
#ifdef _WIN32
    (void)ds4_abs; (void)target; (void)stage;
    return 0;
#else
    size_t makefile_len = 0;
    char *makefile = jsonl_read_patch_makefile(&makefile_len);
    if (!makefile) return 0;
    int pp[2];
    if (pipe(pp) != 0) { free(makefile); return patch_fail("pipe failed for jsonl make: %s", strerror(errno)); }
    pid_t pid = fork();
    if (pid < 0) { close(pp[0]); close(pp[1]); free(makefile); return patch_fail("fork failed for jsonl make: %s", strerror(errno)); }
    if (pid == 0) {
        if (chdir(ds4_abs) != 0) _exit(127);
        dup2(pp[0], STDIN_FILENO);
        close(pp[0]); close(pp[1]);
        char core_arg[4096], libs_arg[4096], cflags_arg[4096], cc_arg[4096], remote_arg[4096], cowork_arg[4096];
        char out_arg[256], agent_arg[256], web_arg[256], server_arg[256];
        char *argv[16];
        int ai = 0;
        argv[ai++] = "make";
        argv[ai++] = "-f";
        argv[ai++] = "-";
        argv[ai++] = (char *)target;
        if (stage) {
            snprintf(out_arg, sizeof out_arg, "JSONL_OUT=%s", stage);
            snprintf(agent_arg, sizeof agent_arg, "JSONL_AGENT_SRC=%s/ds4_agent.c", stage);
            snprintf(web_arg, sizeof web_arg, "JSONL_WEB_SRC=%s/ds4_web.c", stage);
            snprintf(server_arg, sizeof server_arg, "JSONL_SERVER_SRC=%s/ds4_server.c", stage);
            argv[ai++] = out_arg; argv[ai++] = agent_arg; argv[ai++] = web_arg; argv[ai++] = server_arg;
        }
        const char *cc = getenv("DS4UI_JSONL_CC");
        const char *cf = getenv("DS4UI_JSONL_CFLAGS");
        const char *co = getenv("DS4UI_JSONL_CORE_OBJS");
        const char *ll = getenv("DS4UI_JSONL_LDLIBS");
        if (cc && cc[0]) { snprintf(cc_arg, sizeof cc_arg, "CC=%s", cc); argv[ai++] = cc_arg; }
        if (cf && cf[0]) { snprintf(cflags_arg, sizeof cflags_arg, "JSONL_CFLAGS=%s", cf); argv[ai++] = cflags_arg; }
        if (co && co[0]) { snprintf(core_arg, sizeof core_arg, "JSONL_CORE_OBJS=%s", co); argv[ai++] = core_arg; }
        if (ll && ll[0]) { snprintf(libs_arg, sizeof libs_arg, "JSONL_LDLIBS=%s", ll); argv[ai++] = libs_arg; }
        if (g_web_dir[0]) {
            snprintf(remote_arg, sizeof remote_arg, "DSTUDIO_REMOTE_DIR=%s/extension/remote", g_web_dir);
            argv[ai++] = remote_arg;
            snprintf(cowork_arg, sizeof cowork_arg, "DSTUDIO_COWORK_DIR=%s/src/harness/cowork", g_web_dir);
            argv[ai++] = cowork_arg;
        }
        argv[ai] = NULL;
        execvp("make", argv);
        _exit(127);
    }
    close(pp[0]);
    size_t off = 0;
    while (off < makefile_len) {
        ssize_t w = write(pp[1], makefile + off, makefile_len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    free(makefile);
    close(pp[1]);
    int st;
    pid_t waited;
    do { waited = waitpid(pid, &st, 0); } while (waited < 0 && errno == EINTR);
    if (waited != pid) return patch_fail("waitpid failed for jsonl make: %s", strerror(errno));
    if (!(WIFEXITED(st) && WEXITSTATUS(st) == 0))
        return patch_fail("jsonl make target failed: %s", target);
    return 1;
#endif
}

static int jsonl_sentinel_ok(const char *path, int want_version) {
    if (want_version <= 0) return 0;
    size_t n;
    char *b = jsonl_read_file(path, &n);
    if (!b) return 0;
    int v = atoi(b);
    free(b);
    return v == want_version;
}

static int default_ds4_dir(char *out, size_t outsz) {
    if (!outsz) return 0;
    if (g_web_dir[0]) {
        int n = snprintf(out, outsz, "%s/ds4", g_web_dir);
        return n >= 0 && (size_t)n < outsz;
    }
#ifdef _WIN32
    char appdir[DSTUDIO_PATH_MAX];
    if (win_app_dir(appdir, sizeof appdir)) {
        int n = snprintf(out, outsz, "%s\\ds4", appdir);
        return n >= 0 && (size_t)n < outsz;
    }
#endif
    char abs[DSTUDIO_PATH_MAX];
    if (realpath("ds4", abs)) {
        cstr_copy(out, outsz, abs);
        return 1;
    }
    cstr_copy(out, outsz, "ds4");
    return 1;
}

/* Resolves g_ds4_dir when it is RELATIVE and the cwd does not contain it (launch
 * from Finder/bundle: cwd = "/"). Default installs live in this DStudio checkout
 * as ./ds4, so a missing checkout still resolves to that concrete target path. */
static void resolve_ds4_dir(void) {
    char abs[DSTUDIO_PATH_MAX];
    if (realpath(g_ds4_dir, abs) && access(abs, R_OK) == 0) {
        cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
        return;
    }
    if (g_ds4_dir_explicit) {
        fprintf(stderr, "DStudio: explicit ds4 directory not found (%s)\n", g_ds4_dir);
        return;
    }
    if (!g_ds4_dir_explicit && g_web_dir[0]) {
        char cand[DSTUDIO_PATH_MAX];
        if (default_ds4_dir(cand, sizeof cand)) {
            if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
                return;
            }
            cstr_copy(g_ds4_dir, sizeof g_ds4_dir, cand);
            return;
        }
    }
#ifdef __APPLE__
    char exe[DSTUDIO_PATH_MAX];
    uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n) == 0) {
        char exabs[DSTUDIO_PATH_MAX];
        if (realpath(exe, exabs)) {
            char *slash = strrchr(exabs, '/');
            if (slash) {
                *slash = '\0';
                char cand[DSTUDIO_PATH_MAX + 2048];
                snprintf(cand, sizeof cand, "%s/%s", exabs, g_ds4_dir);
                if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
                    return;
                }
                snprintf(cand, sizeof cand, "%s/../../../%s", exabs, g_ds4_dir);
                if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
                    return;
                }
            }
        }
    }
#endif
#ifdef _WIN32
    char exe[DSTUDIO_PATH_MAX];
    DWORD en = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (en > 0 && en < sizeof exe) {
        char *slash = strrchr(exe, '\\');
        if (slash) {
            *slash = '\0';
            char cand[DSTUDIO_PATH_MAX + 2048];
            snprintf(cand, sizeof cand, "%s\\%s", exe, g_ds4_dir);
            if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
                return;
            }
            snprintf(cand, sizeof cand, "%s\\ds4", exe);
            if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
                return;
            }
        }
    }
#endif
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
    if (home && home[0]) {
        char cand[DSTUDIO_PATH_MAX];
#ifdef _WIN32
        snprintf(cand, sizeof cand, "%s\\Documents\\dev\\ds4", home);
#else
        snprintf(cand, sizeof cand, "%s/Documents/dev/ds4", home);
#endif
        if (access(cand, R_OK) == 0) {
            cstr_copy(g_ds4_dir, sizeof g_ds4_dir, cand);
            return;
        }
    }
    fprintf(stderr, "DStudio: ds4 directory not found (%s)\n", g_ds4_dir);
}

/* A build lock is scoped to one checkout, outside the HTTP owner. Inheritance
 * is deliberate: killing the builder cannot unlock an executing make/compiler.
 * Never unlink the lock file: all contenders must lock the same inode. */
#ifndef _WIN32
static int jsonl_build_lock(const char *root) {
    char file[DSTUDIO_PATH_MAX + 64];
    if ((size_t)snprintf(file, sizeof file, "%s/.ds4ui-native-build.lock", root) >= sizeof file) return -1;
    int fd = open(file, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        flock(fd, LOCK_EX | LOCK_NB)) {
        if (fd >= 0) close(fd);
        patch_fail("native build is busy or its lock is invalid; existing runtime preserved");
        return -1;
    }
    return fd;
}

/* Keep the directory identity from creation until publication/cleanup. A
 * compiler can rename paths; its replacement path never becomes our owner. */
static int jsonl_open_stage(const char *dir) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) patch_fail("cannot retain private build directory identity");
    return fd;
}

static int jsonl_stage_matches(const char *dir, int fd) {
    struct stat owned, current;
    return fd >= 0 && !fstat(fd, &owned) && !lstat(dir, &current) &&
           S_ISDIR(current.st_mode) && owned.st_dev == current.st_dev &&
           owned.st_ino == current.st_ino;
}

/* Design compiles a private source snapshot, including nested GPU headers.
 * Cleanup stays anchored to retained directory descriptors. A compiler's
 * replacement path or symlink must never redirect deletion into user data. */
static void design_clean_entries(int fd, unsigned depth, unsigned *remaining) {
    if (depth > 16 || !*remaining) return;
    int copy = dup(fd);
    DIR *dir = copy >= 0 ? fdopendir(copy) : NULL;
    if (!dir) { if (copy >= 0) close(copy); return; }
    struct dirent *entry;
    while (*remaining && (entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        --*remaining;
        struct stat before, after;
        if (fstatat(fd, entry->d_name, &before, AT_SYMLINK_NOFOLLOW)) continue;
        if (!S_ISDIR(before.st_mode)) { unlinkat(fd, entry->d_name, 0); continue; }
        int child = openat(fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child < 0) continue;
        if (!fstat(child, &after) && before.st_dev == after.st_dev && before.st_ino == after.st_ino) {
            design_clean_entries(child, depth + 1, remaining);
            if (!fstatat(fd, entry->d_name, &after, AT_SYMLINK_NOFOLLOW) &&
                before.st_dev == after.st_dev && before.st_ino == after.st_ino)
                unlinkat(fd, entry->d_name, AT_REMOVEDIR);
        }
        close(child);
    }
    closedir(dir);
}

static void design_clean_stage(const char *stage, int fd) {
    if (fd < 0) return;
    unsigned remaining = 8192;
    design_clean_entries(fd, 0, &remaining);
    if (jsonl_stage_matches(stage, fd)) rmdir(stage);
    close(fd);
}

/* Abandoned compiler snapshots are evidence, not permission to remove an
 * arbitrary directory by prefix. Bound their count and ask for inspection
 * after repeated hard kills, rather than accumulating source trees forever. */
static int design_stage_capacity(const char *root) {
    DIR *dir = opendir(root);
    if (!dir) return 0;
    struct dirent *entry;
    unsigned count = 0, visits = 0;
    while ((entry = readdir(dir))) {
        if (++visits > 16384) { count = 8; break; }
        if (!strncmp(entry->d_name, ".ds4ui-design-build-", 20)) count++;
    }
    closedir(dir);
    return count < 8 || patch_fail("too many interrupted Design builds; inspect the retained private snapshots before retrying");
}

static int design_publish_stage(const char *root, int root_fd, const char *stage, int stage_fd) {
    if (g_launch_worker_cancel || !jsonl_stage_matches(root, root_fd) ||
        !jsonl_stage_matches(stage, stage_fd))
        return patch_fail("Design build owner, checkout or private directory changed; candidate discarded");
    struct stat receipt;
    if (fstatat(stage_fd, "prepared.ver", &receipt, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT; /* status / already fresh, no candidate */
    int engine = openat(stage_fd, "engine", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (engine < 0) return patch_fail("private Design engine directory changed");
    int binary = openat(engine, "ds4-design", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int stamp = openat(stage_fd, "prepared.ver", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat executable, ver, target;
    int ok = binary >= 0 && stamp >= 0 && !fstat(binary, &executable) && !fstat(stamp, &ver) &&
             S_ISREG(executable.st_mode) && executable.st_nlink == 1 &&
             executable.st_size > 0 && executable.st_size <= 256 * 1024 * 1024 &&
             (executable.st_mode & 0111) && S_ISREG(ver.st_mode) && ver.st_nlink == 1 &&
             ver.st_size > 0 && ver.st_size < 1024;
    const char *targets[] = {"ds4-design", "ds4-design.ver"};
    for (unsigned i = 0; ok && i < 2; i++) {
        int found = fstatat(root_fd, targets[i], &target, AT_SYMLINK_NOFOLLOW);
        ok = found ? errno == ENOENT : S_ISREG(target.st_mode);
    }
    if (ok) ok = !fsync(binary) && !fsync(stamp);
    if (binary >= 0) close(binary);
    if (stamp >= 0) close(stamp);
    /* One atomic executable replacement. A crash before the derived stamp
     * lands leaves a valid executable, but its digest cannot pass freshness. */
    if (ok) ok = !renameat(engine, "ds4-design", root_fd, "ds4-design") &&
                 !renameat(stage_fd, "prepared.ver", root_fd, "ds4-design.ver") && !fsync(root_fd);
    close(engine);
    return ok || patch_fail("cannot publish completed Design build; success not recorded");
}

/* Consumes the retained descriptor. Never follow a replacement path or recurse;
 * unexpected extra outputs remain for diagnosis instead of unbounded cleanup. */
static void jsonl_clean_stage(const char *dir, int fd) {
    if (fd < 0) return;
    DIR *d = fdopendir(fd);
    if (!d) { close(fd); return; }
    struct dirent *de;
    for (unsigned visited = 0; visited < 128 && (de = readdir(d)); visited++) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        unlinkat(fd, de->d_name, 0); /* directory entries only; symlinks are not followed */
    }
    if (jsonl_stage_matches(dir, fd)) rmdir(dir); /* fails for nonempty/unexpected directories */
    closedir(d);
}
#endif

/* "restore" is now a read-only compatibility check. Do not copy a historical
 * backup over possible contributor edits just because a marker occurs. New
 * builds produce private sources and no longer need source restoration. */
static int run_build_jsonl_locked(const char *action) {
#ifdef _WIN32
    (void)action;
    win_prepare_engine_runtime();
    char ver[DSTUDIO_PATH_MAX + 64];
    snprintf(ver, sizeof ver, "%s/ds4-agent-jsonl.ver", g_ds4_dir);
    int patch_version = jsonl_patch_version();
    return patch_version > 0 && file_present("ds4-agent-jsonl.exe") &&
           file_present("ds4-cowork.exe") && jsonl_sentinel_ok(ver, patch_version);
#else
    char ds4_abs[DSTUDIO_PATH_MAX];
    if (!realpath(g_ds4_dir, ds4_abs)) return 0;
    char src[DSTUDIO_PATH_MAX + 64];
    char web_src[DSTUDIO_PATH_MAX + 64];
    char bin[DSTUDIO_PATH_MAX + 64], cowork_bin[DSTUDIO_PATH_MAX + 64], ver[DSTUDIO_PATH_MAX + 64];
    char core_src[DSTUDIO_PATH_MAX + 64], core_hdr[DSTUDIO_PATH_MAX + 64];
    snprintf(src, sizeof src, "%s/ds4_agent.c", ds4_abs);
    snprintf(web_src, sizeof web_src, "%s/ds4_web.c", ds4_abs);
    snprintf(bin, sizeof bin, "%s/ds4-agent-jsonl", ds4_abs);
    snprintf(cowork_bin, sizeof cowork_bin, "%s/ds4-cowork", ds4_abs);
    snprintf(ver, sizeof ver, "%s/ds4-agent-jsonl.ver", ds4_abs);
    snprintf(core_src, sizeof core_src, "%s/ds4.c", ds4_abs);
    snprintf(core_hdr, sizeof core_hdr, "%s/ds4.h", ds4_abs);

    size_t original_size = 0;
    char *cur = unified_read(src, &original_size);
    if (!cur) return 0;
    int patched = strstr(cur, JSONL_MARK) != NULL;
    int qwen38_native = strstr(cur, "ds4_engine_is_qwen4(") != NULL;
    free(cur);

    if (patched)
        return patch_fail("legacy Agent source is already modified; source and backup preserved for verified recovery");
    if (strcmp(action, "restore") == 0) return 1;

    /* Apply before checking core mtimes: Agent may be the first runtime built
     * after upgrading DStudio, without a preceding Chat launch. */
    if (!apply_ds4_build_patches()) return 0;
    if (qwen38_native &&
        !run_ext_script("scripts/apply-ds4-qwen38-prepare.sh", "apply")) return 0;

    int patch_version = jsonl_patch_version();
    if (patch_version <= 0) return 0;

    /* idempotence: skip if the binary is newer than the source and the external patch
     * version matches. */
    struct stat sb, wb, bb, cb, core_sb, core_hb;
    if (access(bin, X_OK) == 0 && access(cowork_bin, X_OK) == 0 &&
        stat(src, &sb) == 0 && stat(web_src, &wb) == 0 && stat(bin, &bb) == 0 &&
        stat(cowork_bin, &cb) == 0 &&
        stat(core_src, &core_sb) == 0 && stat(core_hdr, &core_hb) == 0 &&
        bb.st_mtime >= core_sb.st_mtime && bb.st_mtime >= core_hb.st_mtime &&
        cb.st_mtime >= core_sb.st_mtime && cb.st_mtime >= core_hb.st_mtime &&
        bb.st_mtime >= sb.st_mtime && bb.st_mtime >= wb.st_mtime &&
        cb.st_mtime >= sb.st_mtime && cb.st_mtime >= wb.st_mtime &&
        !engine_metal_source_newer_than(ds4_abs, &bb) &&
        !engine_metal_source_newer_than(ds4_abs, &cb) &&
        !patch_dir_newer_than(JSONL_PATCH_DIR, bb.st_mtime) &&
        !patch_dir_newer_than(WEB_RUNTIME_PATCH_DIR, bb.st_mtime) &&
        !patch_dir_newer_than("extension/remote", bb.st_mtime) &&
        jsonl_sentinel_ok(ver, patch_version)) {
        return 1;
    }

    /* Invalidating success precedes all fallible build work. A partial linker
     * output remains private, never replacing a previously working executable. */
    jsonl_unlink_if_exists(ver);
    char stage[DSTUDIO_PATH_MAX + 64];
    snprintf(stage, sizeof stage, "%s/.ds4ui-agent-build-XXXXXX", ds4_abs);
    if (!mkdtemp(stage)) return patch_fail("cannot create private Agent build directory");
    int stage_fd = jsonl_open_stage(stage);
    if (stage_fd < 0) return 0;
    const char *leaf = strrchr(stage, '/') + 1;
    char agent_tmp[DSTUDIO_PATH_MAX + 96], web_tmp[DSTUDIO_PATH_MAX + 96];
    char agent_bin[DSTUDIO_PATH_MAX + 96], staged_cowork[DSTUDIO_PATH_MAX + 96], target[128];
    snprintf(agent_tmp, sizeof agent_tmp, "%s/ds4_agent.c", stage);
    snprintf(web_tmp, sizeof web_tmp, "%s/ds4_web.c", stage);
    snprintf(agent_bin, sizeof agent_bin, "%s/ds4-agent-jsonl", stage);
    snprintf(staged_cowork, sizeof staged_cowork, "%s/ds4-cowork", stage);
    snprintf(target, sizeof target, "%s/ds4-cowork", leaf);
    size_t agent_size = 0, web_size = 0;
    char *agent_input = unified_read(src, &agent_size);
    char *web_input = unified_read(web_src, &web_size);
    int ok = agent_input && web_input &&
             jsonl_write_file(agent_tmp, agent_input, agent_size) && jsonl_apply(agent_tmp) &&
             jsonl_write_file(web_tmp, web_input, web_size) && web_cdp_write_temp(web_tmp, web_tmp) &&
             jsonl_make(ds4_abs, target, leaf);
    if (ok && (!unified_source_unchanged(src, agent_input, agent_size) ||
               !unified_source_unchanged(web_src, web_input, web_size)))
        ok = patch_fail("Agent/web source changed during build; prepared runtimes discarded");
    free(agent_input); free(web_input);
    if (ok && !jsonl_stage_matches(stage, stage_fd))
        ok = patch_fail("private Agent build directory changed; prepared runtimes discarded");
    struct stat built_agent, built_cowork;
    if (ok && (lstat(agent_bin, &built_agent) || lstat(staged_cowork, &built_cowork) ||
               !S_ISREG(built_agent.st_mode) || !S_ISREG(built_cowork.st_mode) ||
               !built_agent.st_size || !built_cowork.st_size ||
               access(agent_bin, X_OK) || access(staged_cowork, X_OK)))
        ok = patch_fail("Agent build did not produce two executable runtime files");
    if (ok && (rename(agent_bin, bin) || rename(staged_cowork, cowork_bin)))
        ok = patch_fail("cannot publish completed Agent/Cowork build");
    jsonl_clean_stage(stage, stage_fd);
    if (ok) {
        char vs[16];
        int vn = snprintf(vs, sizeof vs, "%d\n", patch_version);
        ok = jsonl_write_file(ver, vs, (size_t)vn);
        if (!ok) patch_fail("cannot record successful Agent/Cowork build");
    }
    return ok;
#endif
}

static int run_build_jsonl(const char *action) {
#ifdef _WIN32
    return run_build_jsonl_locked(action);
#else
    if (!strcmp(action, "restore")) return run_build_jsonl_locked(action);
    char root[DSTUDIO_PATH_MAX];
    if (!realpath(g_ds4_dir, root)) return 0;
    int lock = jsonl_build_lock(root);
    if (lock < 0) return 0;
    int ok = run_build_jsonl_locked(action);
    close(lock);
    return ok;
#endif
}

#include "dstudio_pld.c"

/* Runs an extension script (build/restore of the derived binaries).
 * Our own scripts, fixed args → no shell-injection. Blocks until the end;
 * 1 if ok. */
/* A release bundle carries a small, signed support tree under Resources/DStudio.
 * Materialize that tree into the user's writable Application Support folder:
 * ds4 source checkouts, GGUF downloads, design systems and optional GSA tools
 * must never mutate the .app (which would invalidate its signature). `ditto`
 * merges only the bundled support files, preserving downloaded data already in
 * the destination. DS4UI_DATA_DIR keeps isolated bundle tests deterministic. */
#ifdef __APPLE__
static int mac_mkdir_p(const char *path) {
    if (!path || !path[0]) return 0;
    char tmp[DSTUDIO_PATH_MAX];
    int n = snprintf(tmp, sizeof tmp, "%s", path);
    if (n < 0 || (size_t)n >= sizeof tmp) return 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
        *p = '/';
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static int mac_materialize_bundle_support(const char *bundle_root,
                                          char *out, size_t outsz) {
    const char *configured = getenv("DS4UI_DATA_DIR");
    char target[DSTUDIO_PATH_MAX];
    int n;
    if (configured && configured[0]) {
        n = snprintf(target, sizeof target, "%s", configured);
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0]) return 0;
        n = snprintf(target, sizeof target, "%s/Library/Application Support/DStudio", home);
    }
    if (n < 0 || (size_t)n >= sizeof target || !mac_mkdir_p(target)) return 0;

    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        execl("/usr/bin/ditto", "ditto", bundle_root, target, (char *)NULL);
        _exit(127);
    }
    int st = 0;
    pid_t waited;
    do { waited = waitpid(pid, &st, 0); } while (waited < 0 && errno == EINTR);
    if (waited != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 0;

    char marker[DSTUDIO_PATH_MAX + 80], abs[DSTUDIO_PATH_MAX];
    n = snprintf(marker, sizeof marker, "%s/src/harness/design/build-design.sh", target);
    if (n < 0 || (size_t)n >= sizeof marker || access(marker, R_OK) != 0) return 0;
    if (!realpath(target, abs)) return 0;
    cstr_copy(out, outsz, abs);
    return 1;
}
#endif

/* Locate the DStudio support root (the one holding extension/). Finder launches
 * with cwd="/", so relative paths are insufficient. Source builds use the
 * checkout directly; release bundles copy their signed support payload into a
 * writable per-user directory before any setup or update action runs. */
static void resolve_web_dir(void) {
    if (web_dir_valid()) return;
    char cand[DSTUDIO_PATH_MAX + 2048], abs[DSTUDIO_PATH_MAX];
    snprintf(cand, sizeof cand, "extension");
    if (realpath(cand, abs) && access(abs, R_OK) == 0) {
        char *slash = strrchr(abs, '/');
#ifdef _WIN32
        char *bs = strrchr(abs, '\\');
        if (bs && (!slash || bs > slash)) slash = bs;
#endif
        if (slash) *slash = '\0';
        cstr_copy(g_web_dir, sizeof g_web_dir, abs);
        return;
    }
#ifdef __APPLE__
    char exe[DSTUDIO_PATH_MAX]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n) == 0) {
        char exabs[DSTUDIO_PATH_MAX];
        if (realpath(exe, exabs)) {
            char *slash = strrchr(exabs, '/');
            if (slash) {
                *slash = '\0';
                const char *rels[] = {
                    "%s/../Resources/DStudio/extension",
                    "%s/extension",
                    "%s/../../../extension"
                };
                for (int i = 0; i < 3; i++) {
                    snprintf(cand, sizeof cand, rels[i], exabs);
                    if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                        char *s2 = strrchr(abs, '/'); if (s2) *s2 = '\0';
                        if (i == 0) {
                            char writable[DSTUDIO_PATH_MAX];
                            if (mac_materialize_bundle_support(abs, writable, sizeof writable)) {
                                cstr_copy(g_web_dir, sizeof g_web_dir, writable);
                                return;
                            }
                            fprintf(stderr, "DStudio: could not prepare writable Application Support; setup is unavailable\n");
                            g_web_dir[0] = '\0';
                            return;
                        }
                        cstr_copy(g_web_dir, sizeof g_web_dir, abs);
                        return;
                    }
                }
            }
        }
    }
#endif
#ifdef _WIN32
    char exe[DSTUDIO_PATH_MAX];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (n > 0 && n < sizeof exe) {
        char *slash = strrchr(exe, '\\');
        if (slash) {
            *slash = '\0';
            const char *rels[] = { "%s\\extension", "%s\\..\\extension" };
            for (int i = 0; i < 2; i++) {
                snprintf(cand, sizeof cand, rels[i], exe);
                if (realpath(cand, abs) && access(abs, R_OK) == 0) {
                    char *s2 = strrchr(abs, '\\'); if (s2) *s2 = '\0';
                    cstr_copy(g_web_dir, sizeof g_web_dir, abs);
                    return;
                }
            }
        }
    }
#endif
    g_web_dir[0] = '\0'; /* fall back to a relative path in run_ext_script */
}

static int run_ext_script_for_dir(const char *script, const char *action,
                                  const char *checkout_dir) {
    if (g_launch_worker_cancel) return 0;
#ifdef _WIN32
    (void)script; (void)action; (void)checkout_dir;
    return file_present("ds4-design.exe");
#else
    char ds4_abs[DSTUDIO_PATH_MAX];
    if (!checkout_dir || !realpath(checkout_dir, ds4_abs)) return 0;
    /* Absolute script path so it resolves regardless of cwd (bundle = "/"). */
    char abs_script[DSTUDIO_PATH_MAX + 1024];
    if (g_web_dir[0]) snprintf(abs_script, sizeof abs_script, "%s/%s", g_web_dir, script);
    else snprintf(abs_script, sizeof abs_script, "%s", script);
    int design = !strcmp(script, "src/harness/design/build-design.sh");
    int build_lock = -1, stage_fd = -1, root_fd = -1;
    char stage[DSTUDIO_PATH_MAX + 64] = "";
    if (design) {
        build_lock = jsonl_build_lock(ds4_abs);
        if (build_lock < 0) return 0;
        root_fd = jsonl_open_stage(ds4_abs);
        snprintf(stage, sizeof stage, "%s/.ds4ui-design-build-XXXXXX", ds4_abs);
        if (root_fd < 0 || !design_stage_capacity(ds4_abs) || !mkdtemp(stage) ||
            (stage_fd = jsonl_open_stage(stage)) < 0) {
            if (root_fd >= 0) close(root_fd);
            close(build_lock);
            return 0;
        }
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (design) { design_clean_stage(stage, stage_fd); close(root_fd); close(build_lock); }
        return 0;
    }
    if (pid == 0) {
        setenv("DS4_DIR", ds4_abs, 1);
        if (design) {
            char descriptor[32];
            snprintf(descriptor, sizeof descriptor, "%d", build_lock);
            setenv("DSTUDIO_DESIGN_LOCK_FD", descriptor, 1);
            setenv("DSTUDIO_DESIGN_STAGE", stage, 1);
            /* cwd is a retained directory identity on POSIX, unlike a
             * /dev/fd/N/child pathname (not traversable on macOS devfs). */
            if (fchdir(stage_fd)) _exit(127);
        }
        if (design) execl("/bin/bash", "bash", abs_script, action, (char *)NULL);
        else execl("/bin/sh", "sh", abs_script, action, (char *)NULL);
        _exit(127);
    }
    int st;
    pid_t waited;
    do { waited = waitpid(pid, &st, 0); } while (waited < 0 && errno == EINTR);
    int ok = waited == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (design) {
        if (ok) ok = design_publish_stage(ds4_abs, root_fd, stage, stage_fd);
        design_clean_stage(stage, stage_fd);
        close(root_fd); close(build_lock);
    }
    return ok;
#endif
}

static int run_ext_script(const char *script, const char *action) {
    return run_ext_script_for_dir(script, action, g_ds4_dir);
}

/* Evaluation only: DSTUDIO_AGENT_GREEDY=1 makes the Agent, Cowork and Design
 * runtimes sample greedily (temperature 0, top-p 1) on a model DStudio serves
 * itself, so that two sessions given the same prompts can be compared token
 * for token (tests/live/llama_kv_snapshot_live_test.mjs). Unset, the
 * published Qwen sampling applies; the page never sets it. */
static int agent_greedy_requested(void) {
    const char *value = getenv("DSTUDIO_AGENT_GREEDY");
    return value && !strcmp(value, "1");
}

/* Engine-source patches that every ds4 build (Chat PLD, Agent/Cowork, Design)
 * applies to the active checkout before compiling, in this order. Each script
 * is idempotent and skips a checkout it does not adapt: the Laguna prefill
 * batch patch, for example, reports "not needed" on ds4 main. */
static int apply_ds4_build_patches(void) {
    return run_ext_script("scripts/apply-ds4-glm53-m2max.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-vision-streaming.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-v41-vision-pairing.sh", "apply") &&
           run_ext_script("scripts/apply-ds4-laguna-prefill-chunk.sh", "apply");
}

static char *build_piped_skill_sys(int runtime_mode, int structured_tools) {
    const int cowork_mode = runtime_mode == ENGINE_COWORK;
    if (runtime_mode == ENGINE_DESIGN) return build_skill_sys(runtime_mode, structured_tools);
    char *skill_sys = build_skill_sys(runtime_mode, structured_tools);
    if (!cowork_mode) {
        /* Keep Claude-like discovery for direction-sensitive work without
         * slowing down straightforward code edits. This is injected via -sys;
         * antirez's ds4_agent.c stays untouched. */
        static const char *normal_agent_discovery =
            "\n\n## NORMAL AGENT DISCOVERY\n"
            "Default to action, but ask before committing to a direction when the missing "
            "choice would materially change the result.\n"
            "Ask a compact clarification first, then stop, when the user asks for a NEW "
            "app/site/UI/product flow/brand-facing page and two or more of these are missing "
            "from the prompt and repository context: target user, primary workflow, required "
            "technical stack, page/screen list, visual direction/brand/reference, must-have "
            "data or integrations, non-goals/constraints.\n"
            "For UI/design work, ask especially when the visual direction is absent: audience, "
            "vibe, reference/brand, and scope are direction-setting. When you ask, use the "
            "question(id,title,questions) tool and STOP. Do not ask in plain prose. The "
            "questions argument is a JSON array string with 1-4 objects: {id,label,type,options}; "
            "type is radio, checkbox, select, text, or textarea. Prefer choices over free text.\n"
            "When the next user message starts with §QUESTION_ANSWER, treat it as the user's "
            "answer to that UI question form and continue with a brief plan plus implementation.\n"
            "Do NOT ask first for bug fixes, tests, reviews, refactors with clear files, shell "
            "commands, dependency updates, or small requested changes. Inspect the repo first "
            "when files can answer the question. If only one minor ambiguity remains, state a "
            "reasonable assumption and proceed.\n"
            "Never ask the same clarification twice; once the user answers, proceed with a "
            "brief plan and implementation.\n";
        static const char *normal_agent_web_research =
            "\n\n## AGENT WEB RESEARCH\n"
            "You have read-only browser-backed web tools named `google_search` and `visit_page`; "
            "they use the same local DStudio Search/Deep Research browser helper.\n"
            "Use `google_search` when the user explicitly asks you to search, look up, verify, "
            "check the latest/current information, or when you are uncertain and the answer "
            "depends on current external facts, public docs, package/API behavior, prices, "
            "versions, advisories, news, or public web evidence.\n"
            "After searching, use `visit_page` on the most relevant primary sources before "
            "relying on them. Prefer official docs, upstream repositories, standards, release "
            "notes, advisories, and vendor pages over search snippets.\n"
            "Do not use web tools for facts already available in the workspace or for private "
            "local files. Keep searches bounded and cite URLs when web evidence materially "
            "supports or changes the answer.\n"
            "If web tools fail, say that clearly; do not invent current facts.\n";
        static const char *normal_agent_git_checks =
            "\n\n## GIT AND GITHUB CHECKS\n"
            "When the user asks whether git/GitHub is configured or which GitHub user is "
            "connected on this machine, VERIFY with real commands before answering; never "
            "conclude it is missing just because ~/.gitconfig or ~/.ssh is absent.\n"
            "- Run `git config --list --show-origin` to see global and repo-local settings.\n"
            "- Run `ssh -T -o BatchMode=yes git@github.com` (a reply like `Hi <user>! You've "
            "successfully authenticated` names the connected account).\n"
            "- Run `git remote -v` in the current repository to see the remote.\n"
            "- On Windows, HTTPS credentials may be stored by Git Credential Manager "
            "(`git:https://github.com`), so pushes work even without SSH keys or a global "
            ".gitconfig.\n"
            "Report the actual connected GitHub user and remote; do not claim nothing is "
            "configured without running these checks.\n";
        static const char *normal_agent_cloud_subagents =
            "\n\n## SUBAGENT DELEGATION\n"
            "When the user asks for parallel or independent research, reviews, or checks, you may delegate up to 4 bounded "
            "tasks to child subagents by calling the `question` tool once with `id` set to `subagent`, `title` set to "
            "`Delegate subagents`, and `questions` set to a JSON array of objects such as "
            "[{\"role\":\"reviewer\",\"task\":\"concrete independent task\"}]. The call stops this turn; DStudio runs "
            "the subagents and returns their reports in the next user message. Do not delegate when a direct answer is "
            "faster, and treat returned reports as unverified until you verify their claims.\n";
        const char *normal_agent_rules[] = {
            normal_agent_discovery,
            normal_agent_web_research,
            normal_agent_git_checks,
            (runtime_mode == ENGINE_AGENT && g_remote_base_url[0] && !strncmp(g_remote_base_url, "https://", 8))
                ? normal_agent_cloud_subagents : ""
        };
        for (size_t i = 0; i < sizeof normal_agent_rules / sizeof normal_agent_rules[0]; i++) {
            size_t cur = skill_sys ? strlen(skill_sys) : 0, dl = strlen(normal_agent_rules[i]);
            char *nb = realloc(skill_sys, cur + dl + 1);
            if (!nb) break;
            skill_sys = nb;
            memcpy(skill_sys + cur, normal_agent_rules[i], dl + 1);
        }
    }

    return skill_sys;
}


/* Starts the shared structured ds4-agent runtime. Cowork uses the same native
 * tool parser and KV machinery with its own binary name, charter and cache. */
static int spawn_agent_prepared(const engine_cfg *cfg, const char *workdir,
                                int cowork_mode, char *err, size_t errsz,
                                launch_prepared *prepared) {
    const int runtime_mode = cowork_mode ? ENGINE_COWORK : ENGINE_AGENT;
    if (native_launch_preflight(cfg, runtime_mode, current_model_rel(),
                                g_remote_base_url[0] != '\0', g_dspark_enabled, err, errsz)) return 0;
    const int owned_model = !g_remote_base_url[0] && model_file_is_resident(current_model_rel());
    const int owned_vision = owned_model && resident_vision_ready();
    const char *runtime_dir = prepared && prepared->runtime_dir ? prepared->runtime_dir : g_ds4_dir;
    char owned_url[96] = "";
    if (owned_model && (!prepared || !prepared->runtime_dir || !resident_endpoint(owned_url, sizeof owned_url))) {
        snprintf(err, errsz, "This model needs its ready llama.cpp server and the prepared DStudio tool runtime"); return 0;
    }
    const char *model_url = owned_model ? owned_url : g_remote_base_url;
    const char *model_name = owned_model ? resident_served_model() : g_remote_model[0] ? g_remote_model : "ds4";
    /* pi/opencode through the bridge (Agent mode only, admitted by api_start). */
    const int harness = g_harness[0] && !cowork_mode;
    char bridge[DSTUDIO_PATH_MAX + 64] = "", harness_root[1024] = "";
    if (harness) {
#ifdef _WIN32
        snprintf(err, errsz, "The pi and opencode harnesses are not available on Windows yet"); return 0;
#endif
        if (!harness_bridge_path(g_ds4_dir, bridge, sizeof bridge) || !harness_root_dir(g_ds4_dir, harness_root, sizeof harness_root) ||
            access(bridge, X_OK) != 0) {
            snprintf(err, errsz, "The %s harness bridge is not installed; install the harness in Settings > Harnesses", g_harness); return 0;
        }
    }
    steer_prepare();
    const char *runtime_label = cowork_mode ? "cowork" : "agent";
    int remote_model = owned_model || g_remote_base_url[0] != '\0';
    /* At this point any engine started by us has already been stopped
     * (api_start calls stop_child first). If the server port still responds,
     * there is an EXTERNAL ds4-server: ds4's instance-lock forbids two large
     * processes together, so we refuse with a clear message. */
    if (!remote_model && port_listening(engine_port_default())) {
        snprintf(err, errsz,
                 "a ds4-server is running outside the launcher (port %d): close it before "
                 "switching to %s — the instance-lock forbids two large processes",
                 engine_port_default(),
                 runtime_label);
        return 0;
    }
    /* The current UI consumes structured events exclusively. Building the
     * derived agent is therefore a launch requirement, not an optional mode. */
    if (!harness && !prepared && !run_build_jsonl("build")) {
#ifdef _WIN32
        if (cowork_mode)
            snprintf(err, errsz,
                     "cowork requires the current DStudio Windows runtime "
                     "(ds4-cowork.exe + ds4-agent-jsonl.ver)");
        else
            snprintf(err, errsz,
                     "agent requires the current DStudio Windows runtime "
                     "(ds4-agent-jsonl.exe + ds4-agent-jsonl.ver)");
#else
        if (cowork_mode)
            snprintf(err, errsz, "cowork requires the structured ds4-cowork build%s%s",
                     g_engine_err[0] ? ": " : "", g_engine_err[0] ? g_engine_err : "");
        else
            snprintf(err, errsz, "agent requires the structured ds4-agent-jsonl build%s%s",
                     g_engine_err[0] ? ": " : "", g_engine_err[0] ? g_engine_err : "");
#endif
        return 0;
    }
#ifdef _WIN32
    const char *agent_bin = cowork_mode ? "ds4-cowork.exe" : "ds4-agent-jsonl.exe";
#else
    const char *agent_bin = cowork_mode ? "ds4-cowork" : "ds4-agent-jsonl";
#endif
    if (!harness && !file_present_in_dir(runtime_dir, agent_bin)) {
        snprintf(err, errsz, "%.32s not found in %.150s — build ds4 first (make)", agent_bin, runtime_dir);
        return 0;
    }
    char harness_state[1100] = "", harness_kv[DSTUDIO_PATH_MAX] = "";
    if (harness) {
        snprintf(harness_state, sizeof harness_state, "%s/state/%s", harness_root, g_harness);
        if (!remote_model) kv_dir_for_model(current_model_rel(), harness_kv, sizeof harness_kv);
    }
    char ctxs[16], pows[16];
    snprintf(ctxs, sizeof ctxs, "%d", cfg->ctx);
    snprintf(pows, sizeof pows, "%d", cfg->power);
    if (!cfg_ssd_streaming(cfg, remote_model && !owned_model, err, errsz)) return 0;
    char wd[1024];
    snprintf(wd, sizeof wd, "%s", (workdir && workdir[0]) ? workdir : (getenv("HOME") ? getenv("HOME") : "."));

    /* The agent's --chdir changes cwd BEFORE loading the assets, so both the
     * model and the Metal sources must be passed as ABSOLUTE paths. */
    char cand[DSTUDIO_PATH_MAX + 256], model_abs[DSTUDIO_PATH_MAX] = "", ds4_abs[DSTUDIO_PATH_MAX];
    char vision_abs[DSTUDIO_PATH_MAX] = "";
    if (!remote_model) {
        snprintf(cand, sizeof cand, "%s/%s", g_ds4_dir, current_model_rel());
        if (!realpath(cand, model_abs)) {
            snprintf(err, errsz, "model not resolvable: %.200s", cand);
            return 0;
        }
        const char *vision_rel = native_selected_vision_encoder();
        if (vision_rel) {
            snprintf(cand, sizeof cand, "%s/%s", g_ds4_dir, vision_rel);
            if (!realpath(cand, vision_abs)) {
                snprintf(err, errsz, "native vision encoder not resolvable: %.200s", cand);
                return 0;
            }
        }
    }
    if (!realpath(runtime_dir, ds4_abs)) {
        snprintf(err, errsz, "tool runtime dir not resolvable: %.200s", runtime_dir);
        return 0;
    }

    char *skill_sys = prepared ? prepared->skill_sys : build_piped_skill_sys(runtime_mode, owned_model);
    if (prepared) prepared->skill_sys = NULL;
    char dspark_path[DSTUDIO_PATH_MAX];
    int dspark_on = 0;
    if (g_dspark_enabled && !remote_model) {
        if (!resolve_dspark_file(dspark_path, sizeof dspark_path)) {
            snprintf(err, errsz,
                     "DSpark is enabled but no DSpark support GGUF was found in %s/gguf "
                     "(download it from Settings first)", g_ds4_dir);
            free(skill_sys);
            return 0;
        }
        dspark_on = 1;
    }

#ifdef _WIN32
    char exe[2200];
    win_join_path(exe, sizeof exe, g_ds4_dir, agent_bin);
    win_prepare_engine_runtime();
    child_setenv_skills();
    setenv("DS4UI_RUNTIME_NAME", runtime_label, 1);
    setenv("DS4UI_SSD_STREAMING_EFFECTIVE", g_ssd_streaming_effective ? "1" : "0", 1);
    /* Remote models use the OpenAI-compatible structured tool path (set in the
     * parent env here, since Windows has no fork; cleared when not remote so a
     * later local child does not inherit it). */
    if (remote_model) setenv("DS4UI_REMOTE_TOOL_PROTOCOL", "openai", 1);
    else unsetenv("DS4UI_REMOTE_TOOL_PROTOCOL");
    char *think_flag = cfg->think == 0 ? "--nothink"
                     : cfg->think == 2 ? "--think-max"
                     : "--think";
    char *argv[36]; int n = 0;
    argv[n++] = exe;
    argv[n++] = "--non-interactive";
    argv[n++] = "--jsonl";
    if (remote_model) {
        argv[n++] = "--remote-base-url"; argv[n++] = g_remote_base_url;
        argv[n++] = "--remote-model"; argv[n++] = g_remote_model[0] ? g_remote_model : "ds4";
    } else {
        argv[n++] = "--cpu";
        if (g_ssd_streaming_effective) argv[n++] = "--ssd-streaming";
        argv[n++] = "-m"; argv[n++] = model_abs;
        if (dspark_on) {
            argv[n++] = "--dspark";
            argv[n++] = "--mtp-model";
            argv[n++] = dspark_path;
            argv[n++] = "--temp";
            argv[n++] = "0";
        }
    }
    argv[n++] = "-c"; argv[n++] = ctxs;
    if (remote_model) { argv[n++] = "-n"; argv[n++] = "2147483647"; } /* uncapped remote sentinel */
    if (!model_is_glm() && !model_is_laguna()) {
        argv[n++] = "--power"; argv[n++] = pows;
    }
    if (vision_abs[0]) { argv[n++] = "--vision"; argv[n++] = vision_abs; }
    argv[n++] = think_flag;
    argv[n++] = "--chdir"; argv[n++] = wd;
    if (skill_sys && skill_sys[0]) { argv[n++] = "-sys"; argv[n++] = skill_sys; }
    argv[n] = NULL;
    pid_t pid = 0;
#ifdef _WIN32
    /* The agent's browser tool needs a real Chrome/Edge executable. Upstream
     * web_chrome_executable() only knows POSIX names, so point it at the
     * installed Windows browser via DS4_CHROME (web_chrome_executable reads
     * this variable first). */
    {
        char la_chrome[1200] = "", la_edge[1200] = "";
        const char *lap = getenv("LOCALAPPDATA");
        if (lap && lap[0]) {
            snprintf(la_chrome, sizeof la_chrome, "%s\\Google\\Chrome\\Application\\chrome.exe", lap);
            snprintf(la_edge, sizeof la_edge, "%s\\Microsoft\\Edge\\Application\\msedge.exe", lap);
        }
        const char *chrome_candidates[] = {
            la_chrome,
            "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
            "C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
            la_edge,
            "C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
            "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
            NULL
        };
        for (int i = 0; chrome_candidates[i] && chrome_candidates[i][0]; i++) {
            if (access(chrome_candidates[i], X_OK) == 0) {
                setenv("DS4_CHROME", chrome_candidates[i], 1);
                break;
            }
        }
    }
#endif
    if (!win_spawn(g_ds4_dir, argv, 1, 1, &g_in_fd, &g_out_fd, &g_err_fd, &pid, err, errsz)) {
        free(skill_sys);
        return 0;
    }
    g_child_win_pid = g_last_spawn_win_pid;
    free(skill_sys);
#else
    /* Allocate transport only after fallible path/prompt preparation. Partial
     * pipe creation and fork failure must not leak descriptors on repeated starts. */
    int ip[2] = {-1, -1}, op[2] = {-1, -1}, ep[2] = {-1, -1};
    if (pipe(ip) != 0 || pipe(op) != 0 || pipe(ep) != 0) {
        snprintf(err, errsz, "pipe: %s", strerror(errno));
        for (int i = 0; i < 2; i++) {
            if (ip[i] >= 0) close(ip[i]);
            if (op[i] >= 0) close(op[i]);
            if (ep[i] >= 0) close(ep[i]);
        }
        free(skill_sys);
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        snprintf(err, errsz, "fork: %s", strerror(errno));
        close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        free(skill_sys);
        return 0;
    }
    if (pid == 0) {
        if (chdir(runtime_dir) != 0) _exit(127); /* tool binary, not the inference checkout */
        if (!remote_model) {
            child_setenv_metal(cfg);
            child_setenv_metal_sources(ds4_abs); /* absolute: survive --chdir */
        }
        child_setenv_skills();                   /* on-demand skill()/design_system() packs */
        setenv("DS4UI_RUNTIME_NAME", runtime_label, 1);
        setenv("DS4UI_SSD_STREAMING_EFFECTIVE", g_ssd_streaming_effective ? "1" : "0", 1);
        /* Every remote endpoint DStudio drives (owned llama.cpp served over a
         * local OpenAI port, cloud API, LAN ds4 host) speaks OpenAI-compatible
         * structured tool calls: the launcher relays the `tools` body and parses
         * tool_calls back, so all remote models use that path instead of the
         * client-side DSML text parser that foreign models reproduce poorly. */
        if (remote_model) setenv("DS4UI_REMOTE_TOOL_PROTOCOL", "openai", 1);
        else unsetenv("DS4UI_REMOTE_TOOL_PROTOCOL");
        /* Capability belongs to the admitted, ready model/projector, not to
         * inherited environment or a familiar model name in generated text. */
        if (owned_vision)
            setenv("DS4UI_REMOTE_VISION", "qwen27-openai", 1);
        else unsetenv("DS4UI_REMOTE_VISION");
        if (harness) {
            /* A new group: Stop/escalation reach the harness and its
             * ds4-server; DStudio itself is never in it. */
            setpgid(0, 0);
            setenv("DSTUDIO_HARNESS", g_harness, 1);
            setenv("DSTUDIO_HARNESS_ROOT", harness_root, 1);
            setenv("DSTUDIO_HARNESS_STATE", harness_state, 1);
            if (harness_kv[0]) setenv("DSTUDIO_KV_DIR", harness_kv, 1); else unsetenv("DSTUDIO_KV_DIR");
        }
        dup2(ip[0], STDIN_FILENO);
        dup2(op[1], STDOUT_FILENO);
        dup2(ep[1], STDERR_FILENO);
        close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        if (g_srv_fd >= 0) close(g_srv_fd);
        char binpath[DSTUDIO_PATH_MAX + 64];
        if (harness) cstr_copy(binpath, sizeof binpath, bridge);
        else snprintf(binpath, sizeof binpath, "./%s", agent_bin);
        char *think_flag = cfg->think == 0 ? "--nothink"
                         : cfg->think == 2 ? "--think-max"
                         : "--think";
        char *argv[36]; int n = 0;
        argv[n++] = binpath;
        argv[n++] = "--non-interactive";
        argv[n++] = "--jsonl";
        if (remote_model) {
            argv[n++] = "--remote-base-url"; argv[n++] = (char *)model_url;
            argv[n++] = "--remote-model"; argv[n++] = (char *)model_name;
            if (owned_model) {
                /* Qwen's published sampling for its thinking and non-thinking
                 * modes; the DeepSeek defaults (1.0 / 1.0 / 0.05) are not Qwen's. */
                const int greedy = agent_greedy_requested();
                argv[n++] = "--temp"; argv[n++] = greedy ? "0" : cfg->think ? "0.6" : "0.7";
                argv[n++] = "--top-p"; argv[n++] = greedy ? "1" : cfg->think ? "0.95" : "0.8";
                argv[n++] = "--min-p"; argv[n++] = "0";
            }
        } else {
            argv[n++] = "--metal";
            if (g_ssd_streaming_effective) argv[n++] = "--ssd-streaming";
            argv[n++] = "-m"; argv[n++] = model_abs;
            if (dspark_on) {
                argv[n++] = "--dspark";
                argv[n++] = "--mtp-model";
                argv[n++] = dspark_path;
                argv[n++] = "--temp";
                argv[n++] = "0";
            }
        }
        argv[n++] = "-c"; argv[n++] = ctxs;
        if (remote_model) { argv[n++] = "-n"; argv[n++] = "2147483647"; } /* uncapped remote sentinel */
        if (!model_is_glm() && !model_is_laguna()) {
            argv[n++] = "--power"; argv[n++] = pows;
        }
        if (vision_abs[0]) { argv[n++] = "--vision"; argv[n++] = vision_abs; }
        argv[n++] = think_flag;
        argv[n++] = "--chdir"; argv[n++] = wd;
        if (skill_sys && skill_sys[0]) { argv[n++] = "-sys"; argv[n++] = skill_sys; }
        argv[n] = NULL;
        execv(binpath, argv);
        _exit(127);
    }
    free(skill_sys);
    if (harness) setpgid(pid, pid); /* also here: no window before kill(-pid) works */
    close(ip[0]); close(op[1]); close(ep[1]);
    g_in_fd = ip[1]; g_out_fd = op[0]; g_err_fd = ep[0];
    set_nonblock(g_out_fd); set_nonblock(g_err_fd);
#endif
    g_child = pid; g_mode = runtime_mode; g_cfg = *cfg;
    g_child_group = harness;
    if (owned_model) resident_bind_frontend(pid);
    snprintf(g_workdir, sizeof g_workdir, "%s", wd);
    agent_buf_reset();
    reset_progress(cowork_mode ? "Starting Cowork…" : "Starting the agent…");
    /* Keep send/session APIs busy until the initial system-prompt prefill has
     * completed and the child emits its first WAITING marker. */
    g_agent_working = 1;
    g_agent_session_working = 0;
    printf("engine: %s pid %d (chdir %s, %s)\n", runtime_label, (int)pid, wd,
           harness ? g_harness : owned_model ? "jsonl/owned-local-model" : remote_model ? "jsonl/remote-model" : "jsonl");
    return 1;
}

/* Starts ds4-design --jsonl. Like the agent but without --chdir: the cwd stays
 * the ds4 dir (binary, model and relative Metal sources work), and the design
 * only exits into the workspace passed with --workspace. The source lives in
 * THIS repo (src/harness/design/ds4_design.c, native \x1e events): the script
 * compiles it in the ds4 repo as an untracked output, without patch or .bak. */
static void design_snapshot_preexisting(const char *dir); /* see api_design_clean */
static int spawn_design_prepared(const engine_cfg *cfg, const char *workdir,
                                 char *err, size_t errsz, launch_prepared *prepared) {
    if (native_launch_preflight(cfg, ENGINE_DESIGN, current_model_rel(),
                                g_remote_base_url[0] != '\0', g_dspark_enabled, err, errsz)) return 0;
    steer_prepare();
    /* A llama.cpp model is served by the host-owned server and reached over
     * model RPC, like a remote endpoint (no weights in ds4-design). */
    const int owned_model = !g_remote_base_url[0] && model_file_is_resident(current_model_rel());
    char owned_url[96] = "";
    if (owned_model && !resident_endpoint(owned_url, sizeof owned_url)) {
        snprintf(err, errsz, "This model needs its ready llama.cpp server"); return 0;
    }
    const char *design_url = owned_model ? owned_url : g_remote_base_url;
    const char *design_model = owned_model ? resident_served_model() : g_remote_model[0] ? g_remote_model : "ds4";
    int remote_model = g_remote_base_url[0] != '\0' || owned_model;
    if (!remote_model && port_listening(engine_port_default())) {
        snprintf(err, errsz,
                 "a ds4-server is running outside the launcher (port %d): close it before "
                 "switching to the design — the instance-lock forbids two large processes",
                 engine_port_default());
        return 0;
    }
#ifdef _WIN32
    if (!file_present("ds4-design.exe")) {
        snprintf(err, errsz, "ds4-design.exe not found in %s — use the Windows CPU artifact", g_ds4_dir);
        return 0;
    }
    win_prepare_engine_runtime();
#else
    if (!prepared && (!apply_ds4_build_patches() ||
        !run_ext_script("src/harness/design/build-design.sh", "build"))) {
        snprintf(err, errsz, "build of ds4-design failed (see the serve terminal)");
        return 0;
    }
#endif
#ifdef _WIN32
    int ip[2] = {-1, -1}, op[2] = {-1, -1}, ep[2] = {-1, -1};
    (void)ip; (void)op; (void)ep;
#else
    int ip[2], op[2], ep[2];
    if (pipe(ip) != 0 || pipe(op) != 0 || pipe(ep) != 0) { snprintf(err, errsz, "pipe failed"); return 0; }
#endif

    char ctxs[16], pows[16], thinktokens[16];
    snprintf(ctxs, sizeof ctxs, "%d", cfg->ctx);
    snprintf(pows, sizeof pows, "%d", cfg->power);
    snprintf(thinktokens, sizeof thinktokens, "%d", cfg->design_think_tokens);
    if (!cfg_ssd_streaming(cfg, remote_model, err, errsz)) return 0;
    const char *vision_rel = remote_model ? NULL : native_selected_vision_encoder();
    char wd[1024];
    if (workdir && workdir[0]) {
        snprintf(wd, sizeof wd, "%s", workdir);
    } else {
        const char *home = getenv("HOME");
        snprintf(wd, sizeof wd, "%s/Documents/ds4-designs", home ? home : ".");
    }

    /* Design receives only compact active-pack bindings here. The complete
     * DESIGN.md/SKILL.md bodies are loaded by native tools on the first turn,
     * so startup does not prefill the whole catalog or selected pack. */
    char *skill_sys = prepared ? prepared->skill_sys : build_piped_skill_sys(ENGINE_DESIGN, 0);
    if (prepared) prepared->skill_sys = NULL;

    char dspark_path[DSTUDIO_PATH_MAX];
    int dspark_on = 0;
    if (g_dspark_enabled && !remote_model) {
        if (!resolve_dspark_file(dspark_path, sizeof dspark_path)) {
            snprintf(err, errsz,
                     "DSpark is enabled but no DSpark support GGUF was found in %s/gguf "
                     "(download it from Settings first)", g_ds4_dir);
            free(skill_sys);
            return 0;
        }
        dspark_on = 1;
    }

#ifdef _WIN32
    char exe[2200];
    win_join_path(exe, sizeof exe, g_ds4_dir, "ds4-design.exe");
    child_setenv_skills();
    setenv("DS4UI_RUNTIME_NAME", "design", 1);
    setenv("DS4UI_IMAGE_PRESET", cfg->image_preset[0] ? cfg->image_preset : "max", 1);
    setenv("DS4UI_SSD_STREAMING_EFFECTIVE", g_ssd_streaming_effective ? "1" : "0", 1);
    /* Remote models use the OpenAI-compatible structured tool path (parent env;
     * Windows has no fork, so clear it when not remote). */
    if (remote_model) setenv("DS4UI_REMOTE_TOOL_PROTOCOL", "openai", 1);
    else unsetenv("DS4UI_REMOTE_TOOL_PROTOCOL");
    char *think_flag = cfg->think == 0 ? "--nothink"
                     : cfg->think == 2 ? "--think-max"
                     : "--think";
    char *argv[32]; int n = 0;
    argv[n++] = exe;
    argv[n++] = "--jsonl";
    if (remote_model) {
        argv[n++] = "--remote-base-url"; argv[n++] = (char *)design_url;
        argv[n++] = "--remote-model"; argv[n++] = (char *)design_model;
    } else {
        argv[n++] = "--cpu";
        if (g_ssd_streaming_effective) argv[n++] = "--ssd-streaming";
        argv[n++] = "-m"; argv[n++] = (char *)current_model_rel();
        if (vision_rel) { argv[n++] = "--vision"; argv[n++] = (char *)vision_rel; }
        if (dspark_on) {
            argv[n++] = "--dspark";
            argv[n++] = "--mtp-model";
            argv[n++] = dspark_path;
            argv[n++] = "--temp";
            argv[n++] = "0";
        }
    }
    argv[n++] = "-c"; argv[n++] = ctxs;
    if (!model_is_glm() && !model_is_laguna()) { argv[n++] = "--power"; argv[n++] = pows; }
    argv[n++] = think_flag;
    argv[n++] = "--think-tokens"; argv[n++] = thinktokens;
    argv[n++] = "--workspace"; argv[n++] = wd;
    if (skill_sys && skill_sys[0]) { argv[n++] = "-sys"; argv[n++] = skill_sys; }
    argv[n] = NULL;
    pid_t pid = 0;
#ifdef _WIN32
    /* Same as spawn_agent: the design runtime also uses the browser tools. */
    {
        char la_chrome[1200] = "", la_edge[1200] = "";
        const char *lap = getenv("LOCALAPPDATA");
        if (lap && lap[0]) {
            snprintf(la_chrome, sizeof la_chrome, "%s\\Google\\Chrome\\Application\\chrome.exe", lap);
            snprintf(la_edge, sizeof la_edge, "%s\\Microsoft\\Edge\\Application\\msedge.exe", lap);
        }
        const char *chrome_candidates[] = {
            la_chrome,
            "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
            "C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
            la_edge,
            "C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
            "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
            NULL
        };
        for (int i = 0; chrome_candidates[i] && chrome_candidates[i][0]; i++) {
            if (access(chrome_candidates[i], X_OK) == 0) {
                setenv("DS4_CHROME", chrome_candidates[i], 1);
                break;
            }
        }
    }
#endif
    if (!win_spawn(g_ds4_dir, argv, 1, 1, &g_in_fd, &g_out_fd, &g_err_fd, &pid, err, errsz)) {
        free(skill_sys);
        return 0;
    }
    g_child_win_pid = g_last_spawn_win_pid;
    free(skill_sys);
#else
    pid_t pid = fork();
    if (pid < 0) { snprintf(err, errsz, "fork: %s", strerror(errno)); free(skill_sys); return 0; }
    if (pid == 0) {
        if (chdir(g_ds4_dir) != 0) _exit(127);   /* to find ./ds4-design */
        if (!remote_model) child_setenv_metal(cfg);
        child_setenv_skills();                   /* on-demand skill()/design_system() packs */
        setenv("DS4UI_RUNTIME_NAME", "design", 1);
        setenv("DS4UI_IMAGE_PRESET", cfg->image_preset[0] ? cfg->image_preset : "max", 1);
        setenv("DS4UI_SSD_STREAMING_EFFECTIVE", g_ssd_streaming_effective ? "1" : "0", 1);
        /* All remote endpoints (owned llama.cpp, cloud API, LAN ds4 host) speak
         * OpenAI-compatible structured tool calls through the launcher relay. */
        if (remote_model) setenv("DS4UI_REMOTE_TOOL_PROTOCOL", "openai", 1);
        else unsetenv("DS4UI_REMOTE_TOOL_PROTOCOL");
        dup2(ip[0], STDIN_FILENO);
        dup2(op[1], STDOUT_FILENO);
        dup2(ep[1], STDERR_FILENO);
        close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        if (g_srv_fd >= 0) close(g_srv_fd);
        char *think_flag = cfg->think == 0 ? "--nothink"
                         : cfg->think == 2 ? "--think-max"
                         : "--think";
        char *argv[32]; int n = 0;
        argv[n++] = "./ds4-design";
        argv[n++] = "--jsonl";
        if (remote_model) {
            argv[n++] = "--remote-base-url"; argv[n++] = (char *)design_url;
            argv[n++] = "--remote-model"; argv[n++] = (char *)design_model;
            if (owned_model) {
                /* Qwen's published sampling, as for the Agent frontend. */
                const int greedy = agent_greedy_requested();
                argv[n++] = "--temp"; argv[n++] = greedy ? "0" : cfg->think ? "0.6" : "0.7";
                argv[n++] = "--top-p"; argv[n++] = greedy ? "1" : cfg->think ? "0.95" : "0.8";
                argv[n++] = "--min-p"; argv[n++] = "0";
            }
        } else {
            argv[n++] = "--metal";
            if (g_ssd_streaming_effective) argv[n++] = "--ssd-streaming";
            argv[n++] = "-m"; argv[n++] = (char *)current_model_rel();
            if (vision_rel) { argv[n++] = "--vision"; argv[n++] = (char *)vision_rel; }
            if (dspark_on) {
                argv[n++] = "--dspark";
                argv[n++] = "--mtp-model";
                argv[n++] = dspark_path;
                argv[n++] = "--temp";
                argv[n++] = "0";
            }
        }
        argv[n++] = "-c"; argv[n++] = ctxs;
        if (!model_is_glm() && !model_is_laguna()) { argv[n++] = "--power"; argv[n++] = pows; }
        argv[n++] = think_flag;
        argv[n++] = "--think-tokens"; argv[n++] = thinktokens;
        argv[n++] = "--workspace"; argv[n++] = wd;
        if (skill_sys && skill_sys[0]) { argv[n++] = "-sys"; argv[n++] = skill_sys; }
        argv[n] = NULL;
        execv("./ds4-design", argv);
        _exit(127);
    }
    free(skill_sys);
    close(ip[0]); close(op[1]); close(ep[1]);
    g_in_fd = ip[1]; g_out_fd = op[0]; g_err_fd = ep[0];
    set_nonblock(g_out_fd); set_nonblock(g_err_fd);
#endif
    g_child = pid; g_mode = ENGINE_DESIGN; g_cfg = *cfg;
    g_child_group = 0;
    if (owned_model) resident_bind_frontend(pid);
    snprintf(g_workdir, sizeof g_workdir, "%s", wd);
    snprintf(g_design_dir, sizeof g_design_dir, "%s", wd);
    design_snapshot_preexisting(wd);
    agent_buf_reset();
    reset_progress("Starting the design agent…");
    /* Model allocation can finish before Design has prefetched its system
     * prompt. The first +DWARFSTAR_WAITING marker is the authoritative point
     * at which prompts/session commands are safe to accept. */
    g_agent_working = 1;
    g_agent_session_working = 0;
    printf("engine: design pid %d (workspace %s%s)\n", (int)pid, wd,
           remote_model ? ", remote-model" : "");
    return 1;
}

/* A continuously ready child must not monopolize control/SSE. Both pipes have
 * independent per-pass budgets; an upload blocked on its helper also retains
 * the exact unread stdout suffix and continues to drain stderr/control. */
static void drain_child(void) {
    model_rpc_tick();
    if (g_out_fd < 0 && g_err_fd < 0) return;
    char buf[8192];
    if (g_out_fd >= 0) {
        size_t budget = CHILD_PIPE_PASS_BYTES;
        while (budget && child_stdout_can_drain()) {
            if (g_child_stdout_used < g_child_stdout_len) {
                size_t count = g_child_stdout_len - g_child_stdout_used;
                if (count > budget) count = budget;
                size_t consumed = drain_child_stdout_data(g_child_stdout_pending + g_child_stdout_used, count);
                g_child_stdout_used += consumed; budget -= consumed;
                if (g_child_stdout_used < g_child_stdout_len) break;
                g_child_stdout_used = g_child_stdout_len = 0;
                continue;
            }
            size_t count = sizeof g_child_stdout_pending;
            if (count > budget) count = budget;
            ssize_t n = read(g_out_fd, g_child_stdout_pending, count);
            if (n > 0) {
                g_child_stdout_len = (size_t)n;
            } else if (n == 0) { drain_child_event_finish(); break; }
            else { break; } /* EAGAIN or error: retry on the next pass */
        }
    }
    if (g_err_fd >= 0) {
        size_t budget = CHILD_PIPE_PASS_BYTES;
        while (budget) {
            size_t count = sizeof buf;
            if (count > budget) count = budget;
            ssize_t n = read(g_err_fd, buf, count);
            if (n > 0) {
                scan_lines(buf, (size_t)n, g_line_err, &g_line_err_len, 1);
                budget -= (size_t)n;
            } else break;
        }
    }
    /* Server readiness: besides the log, confirm via the listening port. */
    if (g_mode == ENGINE_SERVER && !g_ready && port_listening(g_cfg.port)) {
        set_stage("Ready", 100);
        g_ready = 1;
        maybe_complete_launch_task(ENGINE_SERVER);
    }
}

/* ==================== API handlers ==================== */

static const char *mode_name(int m) {
    return m == ENGINE_SERVER ? "server" :
           m == ENGINE_AGENT ? "agent" :
           m == ENGINE_COWORK ? "cowork" :
           m == ENGINE_DESIGN ? "design" : "none";
}

/* POST /api/model/download {target} — fetch a GGUF in the background by
 * running the matching ds4 download script. The percentage is read from the
 * growing file in /api/status. */
#ifndef _WIN32
/* Admit and spawn one model download. Shared by the API and by the reaper,
 * which continues a verified model with its vision encoder. Refusals carry
 * the exact reply the API sends; nothing is started on refusal. */
static int model_download_begin(const char *target, unsigned long long *task_out,
                                model_download_refusal *why) {
#define DL_REFUSE(status_, error_, task_) do { why->status = (status_); why->error = (error_); \
        why->task_id = (task_); return 0; } while (0)
    /* Whitelist of download_model.sh targets (the different quantizations). */
    static const char *TARGETS[] = {
        "ds41f-q2", "ds41f-q2-original", "ds41f-q4", "ds41f-vision", "ds41f-1017-vision",
        "ds4f-q2", "ds4f-q2-q4", "ds4f-q4", "ds4f-mxfp4",
        "ds4f-dspark",
        "ds4f-vision-q2", "ds4f-vision-q2-q4", "ds4f-vision-mxfp4",
        "ds4f-vision-encoder", "ds4f-vision-dspark",
        "pro-q2-imatrix", "pro-q4-layers00-30", "pro-q4-layers31-output", "pro-q4-split",
        "glm53-q2", "glm53-vision",
        "laguna-q4", "qwen38-q2", "qwen38-q4k",
    };
    /* Pinned Qwen variants (scripts/qwen-variants.json), copied for this
     * download: a later catalog reload cannot change what it fetches. */
    const qwen_variant *catalog_variant = qwen_variant_by_id(target);
    qwen_variant variant = {0};
    if (catalog_variant) variant = *catalog_variant;
    int valid = catalog_variant != NULL;
    for (size_t i = 0; i < sizeof TARGETS / sizeof TARGETS[0]; i++)
        if (!strcmp(target, TARGETS[i])) valid = 1;
    if (!valid) DL_REFUSE("400 Bad Request", "unknown model/target", 0);
    unsigned long long task_id = task_begin("model-download", "Download model",
                                            target, ENGINE_NONE,
                                            g_ds4_dir, 0, 0);
    if (g_dl_pid > 0) {
        task_mark_failed(task_id, "a download is already running", g_dl_variant);
        DL_REFUSE("409 Conflict", "a download is already running", task_id);
    }
    char ds4_abs[DSTUDIO_PATH_MAX];
    if (!realpath(g_ds4_dir, ds4_abs)) {
        task_mark_failed(task_id, "ds4 dir not found", g_ds4_dir);
        DL_REFUSE("500 Internal Server Error", "ds4 dir not found", task_id);
    }
    const int mlx = catalog_variant && variant.engine == QWEN_ENGINE_MLX;
#if !(defined(__APPLE__) && defined(__aarch64__))
    if (mlx) {
        task_mark_failed(task_id, "MLX needs Apple Silicon", target);
        DL_REFUSE("400 Bad Request", "The MLX model runs only on Apple Silicon Macs", 0);
    }
#endif
    /* Every Qwen download shares one isolated path: managed root, admitted
     * store identity, private log, phase pipe and engine install. */
    const int q27 = catalog_variant != NULL;
    char install_root[DSTUDIO_PATH_MAX] = "";
    char store_identity[64] = "", log_path[128] = "/tmp/ds4-model-dl.log";
    int owned_log = -1;
    int progress[2] = {-1, -1};
    if (q27) {
        /* Capture the managed root once. Downloading a different model must
         * not select its checkout, stop the current engine or overwrite the
         * user's model preference. All expensive install/hash work is below,
         * in the isolated child, never on this HTTP control path. */
        cstr_copy(install_root, sizeof install_root, ds4_abs);
        char *slash = strrchr(install_root, '/');
        if (slash) *slash = '\0';
        int n = snprintf(ds4_abs, sizeof ds4_abs, "%s/ds4", install_root);
        if (!install_root[0] || n < 0 || (size_t)n >= sizeof ds4_abs || !ds4_dir_valid_path(ds4_abs)) {
            task_mark_failed(task_id, "managed model store unavailable", "this model needs the managed ds4 installation root");
            DL_REFUSE("409 Conflict", "This model needs the managed ds4 model store; finish first-run setup", 0);
        }
        char store[DSTUDIO_PATH_MAX + 64]; struct stat st;
        snprintf(store, sizeof store, "%s/gguf", ds4_abs);
        if (mlx) {
            /* Two bounded mkdirs; the folder may be the user's link to an
             * existing copy, admitted by the identity of its target. */
            snprintf(store, sizeof store, "%s/mlx", ds4_abs);
            if (mkdir(store, 0755) != 0 && errno != EEXIST) store[0] = '\0';
            snprintf(store, sizeof store, "%s/%s", ds4_abs, variant.path);
            if (mkdir(store, 0755) != 0 && errno != EEXIST) store[0] = '\0';
        }
        if (stat(store, &st) != 0 || !S_ISDIR(st.st_mode)) {
            task_mark_failed(task_id, "managed model store unavailable", "Finish first-run setup before downloading this model");
            DL_REFUSE("409 Conflict", "The managed model folder is missing; finish first-run setup", 0);
        }
        snprintf(store_identity, sizeof store_identity, "%llu:%llu", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
        if (pipe(progress) != 0 || fcntl(progress[0], F_SETFL, O_NONBLOCK) != 0 ||
            fcntl(progress[0], F_SETFD, FD_CLOEXEC) != 0) {
            if (progress[0] >= 0) close(progress[0]);
            if (progress[1] >= 0) close(progress[1]);
            task_mark_failed(task_id, "could not create download progress pipe", strerror(errno));
            DL_REFUSE("500 Internal Server Error", "Could not prepare the model download", 0);
        }
        cstr_copy(log_path, sizeof log_path, mlx ? "/tmp/dstudio-mlx-download.XXXXXX" : "/tmp/dstudio-qwen27-download.XXXXXX");
        owned_log = mkstemp(log_path);
        if (owned_log < 0) {
            close(progress[0]); close(progress[1]);
            task_mark_failed(task_id, "could not create private download log", strerror(errno));
            DL_REFUSE("500 Internal Server Error", "Could not prepare a private download log", 0);
        }
        fcntl(owned_log, F_SETFD, FD_CLOEXEC);
    }
    /* This child performs installer work before exec. Block termination across
     * fork so it cannot run the inherited host handler and signal the active
     * chat model. Stop belongs to this download process group only. */
    sigset_t previous_signals, download_signals;
    if (q27) {
        sigemptyset(&download_signals); sigaddset(&download_signals, SIGTERM); sigaddset(&download_signals, SIGINT);
        if (sigprocmask(SIG_BLOCK, &download_signals, &previous_signals) != 0) {
            close(progress[0]); close(progress[1]); close(owned_log);
            task_mark_failed(task_id, "could not isolate download signals", strerror(errno));
            DL_REFUSE("500 Internal Server Error", "Could not isolate the model download", 0);
        }
    }
    pid_t pid = fork();
    if (q27 && pid != 0) sigprocmask(SIG_SETMASK, &previous_signals, NULL);
    if (pid < 0) {
        if (progress[0] >= 0) close(progress[0]);
        if (progress[1] >= 0) close(progress[1]);
        if (owned_log >= 0) close(owned_log);
        task_mark_failed(task_id, "fork failed", strerror(errno));
        DL_REFUSE("500 Internal Server Error", "fork failed", task_id);
    }
    if (pid == 0) {
        if (q27) {
            if (signal(SIGTERM, SIG_DFL) == SIG_ERR || signal(SIGINT, SIG_DFL) == SIG_ERR) _exit(127);
            sigprocmask(SIG_SETMASK, &previous_signals, NULL);
        }
        setpgid(0, 0);
        if (chdir(ds4_abs) != 0) _exit(127);
        int log = q27 ? owned_log : open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log >= 0) { dup2(log, STDOUT_FILENO); dup2(log, STDERR_FILENO); close(log); }
        int dn = open("/dev/null", O_RDONLY); if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        if (q27) {
            if (dup2(progress[1], 3) < 0) _exit(127);
            /* Retain no host sockets, model leases, SSE clients or unrelated
             * files across this worker/installer. Keep only its phase pipe. */
            DIR *open_fds = opendir("/dev/fd");
            if (!open_fds) _exit(127);
            struct dirent *entry;
            while ((entry = readdir(open_fds))) {
                char *end; long child_fd = strtol(entry->d_name, &end, 10);
                if (!*end && child_fd >= 4 && child_fd != dirfd(open_fds) && child_fd <= INT_MAX) close((int)child_fd);
            }
            closedir(open_fds);
            fcntl(3, F_SETFD, FD_CLOEXEC);
            char installed[DSTUDIO_PATH_MAX], error[8600] = ""; int downloaded = 0;
            /* The engine that serves these weights is installed now (llama.cpp
             * build, or the bundled offline MLX wheels) so the first launch does
             * not wait for it. The installation is canceled if this host dies,
             * and an ownerless child never goes on to transfer weights. */
            g_setup_cmd_owner = getppid();
            if (g_setup_cmd_owner <= 1 ||
                !setup_install_engine(mlx ? "mlx" : "llama", install_root, installed, sizeof installed,
                                      &downloaded, error, sizeof error) || getppid() != g_setup_cmd_owner) {
                fprintf(stderr, "%s\n", error[0] ? error : "the DStudio host that started this download is gone"); _exit(1);
            }
            char helper[DSTUDIO_PATH_MAX + 64], store[DSTUDIO_PATH_MAX + 160];
            snprintf(helper, sizeof helper, "%s/scripts/download-qwen-variant.py", g_web_dir);
            snprintf(store, sizeof store, "%s/%s", ds4_abs, mlx ? variant.path : "gguf");
            fcntl(3, F_SETFD, 0); /* explicitly passed to this one downloader */
            execlp("python3", "python3", helper, "--variant", variant.id, "--directory", store,
                   "--directory-identity", store_identity, "--progress-fd", "3", (char *)NULL);
            _exit(127);
        }
        if (!strcmp(target, "laguna-q4")) _exit(child_download_laguna_resumable(ds4_abs));
        if (!strcmp(target, "ds41f-q2") || !strcmp(target, "ds41f-q2-original") ||
            !strcmp(target, "ds41f-1017-vision")) {
            /* DStudio-owned pinned downloader. The vendored download_model.sh
             * (890898c) names the 1017 Q2 with its published SHA-256, but it
             * follows the repository head and has no 1017 vision sidecar.
             * Here every file is pinned to a repository revision, and the
             * original Q2 remains available independent of the vendored script. */
            char helper[DSTUDIO_PATH_MAX + 64];
            snprintf(helper, sizeof helper, "%s/scripts/download-ds41-1017.sh", g_web_dir);
            execl("/bin/sh", "sh", helper, target, (char *)NULL);
            _exit(127);
        }
                  execl("/bin/sh", "sh", "download_model.sh", target, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    if (owned_log >= 0) close(owned_log);
    if (progress[1] >= 0) close(progress[1]);
    g_dl_pid = pid;
    g_dl_progress_fd = progress[0]; g_dl_phase = q27 ? 'I' : 'D'; g_dl_stop_requested = 0;
    cstr_copy(g_dl_log_path, sizeof g_dl_log_path, log_path); g_dl_error[0] = '\0';
    cstr_copy(g_dl_directory, sizeof g_dl_directory, ds4_abs);
    g_dl_result = 0;
    g_active_download_task = task_id;
    dstudio_task *t = task_find(task_id);
    if (t) t->pid = (int)pid;
    task_mark_working(task_id, "model download started");
    cstr_copy(g_dl_variant, sizeof g_dl_variant, target);
    g_dl_qwen = variant; g_dl_qwen_valid = catalog_variant != NULL;
    model_download_details(target, g_dl_rel, sizeof g_dl_rel, &g_dl_expected_bytes);
    printf("model: downloading %s (pid %d) — log %s\n", target, (int)pid, log_path);
    /* Plan the encoder only when it is absent from this store; the reaper
     * revalidates absence, success and the selected store before starting it. */
    g_dl_companion_of[0] = '\0';
    g_dl_next[0] = '\0';
    const char *companion = model_download_vision_companion(target);
    if (companion) {
        char companion_rel[1024];
        long long companion_bytes = 0;
        model_download_details(companion, companion_rel, sizeof companion_rel, &companion_bytes);
        if (!file_present_in_dir(ds4_abs, companion_rel))
            cstr_copy(g_dl_next, sizeof g_dl_next, companion);
    }
    *task_out = task_id;
    return 1;
#undef DL_REFUSE
}
#endif

static void api_model_download(int fd, const char *body) {
#ifdef _WIN32
    (void)body;
    send_json(fd, "501 Not Implemented",
              "{\"ok\":false,\"error\":\"model download scripts are not available in the Windows portable build yet\"}");
#else
    char target[48] = {0};
    json_get_string(body, "target", target, sizeof target);
    unsigned long long task_id = 0;
    model_download_refusal why = {0};
    char out[256];
    if (!model_download_begin(target, &task_id, &why)) {
        if (why.task_id)
            snprintf(out, sizeof out, "{\"ok\":false,\"taskId\":%llu,\"error\":\"%s\"}", why.task_id, why.error);
        else
            snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\"}", why.error);
        send_json(fd, why.status, out);
        return;
    }
    snprintf(out, sizeof out, "{\"ok\":true,\"taskId\":%llu,\"target\":\"%s\"}", task_id, target);
    send_json(fd, "200 OK", out);
#endif
}

static void api_model_download_stop(int fd) {
#ifdef _WIN32
    send_json(fd, "501 Not Implemented",
              "{\"ok\":false,\"error\":\"model download stop is not available on Windows yet\"}");
#else
    if (g_dl_pid <= 0) {
        send_json(fd, "200 OK", "{\"ok\":true,\"stopped\":false,\"alreadyStopped\":true}");
        return;
    }
    pid_t pid = g_dl_pid;
    int sent = kill(-pid, SIGTERM);
    if (sent != 0) sent = kill(pid, SIGTERM);
    if (sent != 0 && errno != ESRCH) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not stop the model download\"}");
        return;
    }
    g_dl_stop_requested = 1;
    g_dl_next[0] = '\0';   /* Stop ends the whole request, including its encoder */
    send_json(fd, "200 OK", "{\"ok\":true,\"stopped\":true}");
#endif
}

static void api_model_folder_open(int fd, const char *body) {
#ifdef _WIN32
    (void)body;
    send_json(fd, "501 Not Implemented",
              "{\"ok\":false,\"error\":\"opening the model folder is not available on Windows yet\"}");
#else
    char engine[24] = "";
    json_get_string(body, "engine", engine, sizeof engine);
    char checkout[DSTUDIO_PATH_MAX];
    if (!engine[0] || !strcmp(engine, "main") || !strcmp(engine, "laguna") || !strcmp(engine, "qwen")) {
        /* The native app's web directory is Application Support, while the
         * selected engine checkout can live anywhere. Every managed engine's
         * gguf entry points at the shared physical store, so resolve it from
         * the active checkout instead of assuming <webdir>/ds4 exists. */
        cstr_copy(checkout, sizeof checkout, g_ds4_dir);
    } else {
        send_json(fd, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"unknown model engine folder\"}");
        return;
    }
    char download_target[48] = "";
    json_get_string(body, "downloadTarget", download_target, sizeof download_target);
    if (download_target[0]) {
        if (!strcmp(download_target, g_dl_variant) && g_dl_directory[0]) {
            cstr_copy(checkout, sizeof checkout, g_dl_directory);
        } else {
            char paused[48] = "";
            if (!paused_model_download(paused, sizeof paused, NULL, NULL) || strcmp(paused, download_target)) {
                send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"That download is no longer current; refresh its status\"}");
                return;
            }
        }
    }
    struct stat st;
    if (stat(checkout, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_json(fd, "404 Not Found",
                  "{\"ok\":false,\"error\":\"model engine folder not found\"}");
        return;
    }
    char folder[DSTUDIO_PATH_MAX + 64];
    const qwen_variant *download_variant = qwen_variant_by_id(download_target);
    const int mlx_folder = download_variant && download_variant->engine == QWEN_ENGINE_MLX;
    snprintf(folder, sizeof folder, "%s/%s", checkout, mlx_folder ? download_variant->path : "gguf");
    /* The MLX folder exists from its download admission; it is not created here. */
    if (mlx_folder ? stat(folder, &st) != 0 || !S_ISDIR(st.st_mode) : mkdir(folder, 0755) != 0 && errno != EEXIST) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not create the model folder\"}");
        return;
    }
    pid_t child = fork();
    if (child < 0) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not open the model folder\"}");
        return;
    }
    if (child == 0) {
        pid_t opener = fork();
        if (opener < 0) _exit(1);
        if (opener > 0) _exit(0);
        setsid();
#ifdef __APPLE__
        execlp("open", "open", folder, (char *)NULL);
#else
        execlp("xdg-open", "xdg-open", folder, (char *)NULL);
#endif
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    send_json(fd, "200 OK", "{\"ok\":true}");
#endif
}

/* POST /api/model/partials/delete {target} — permanently remove only resumable
 * temporary model data. Completed GGUF files are never touched. */
static void api_model_partials_delete(int fd, const char *body) {
#ifdef _WIN32
    (void)body;
    send_json(fd, "501 Not Implemented",
              "{\"ok\":false,\"error\":\"partial model cleanup is not available on Windows yet\"}");
#else
    char target[48] = "";
    json_get_string(body, "target", target, sizeof target);
    if (!json_get_bool(body, "confirm")) {
        send_json(fd, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"explicit partial deletion confirmation is required\"}");
        return;
    }
    if (qwen_variant_by_id(target) || model_download_uses_hf_artifacts(target)) {
        /* A private, flock-owned staging tree, not a visible .part file.
         * Keep it resumable; never delete around its active leader. */
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"Partial files are preserved; this cleanup does not support this model's locked download cache\"}");
        return;
    }
    char target_rel[1100];
    long long target_expected = 0;
    model_download_details(target, target_rel, sizeof target_rel, &target_expected);
    if (strcmp(target, "laguna-q4") && (!target_rel[0] || target_expected <= 0)) {
        send_json(fd, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"unknown partial model target\"}");
        return;
    }
    if (g_dl_pid > 0) {
        send_json(fd, "409 Conflict",
                  "{\"ok\":false,\"error\":\"stop the active model download before deleting its partial files\"}");
        return;
    }
    char checkout[DSTUDIO_PATH_MAX];
    int failed = 0;
    long long removed = 0;
    if (strcmp(target, "laguna-q4")) {
        cstr_copy(checkout, sizeof checkout, g_ds4_dir);
        removed = delete_stable_model_partial(checkout, target_rel, &failed);
    } else {
        snprintf(checkout, sizeof checkout, "%s/%s", g_web_dir, DS4_LAGUNA_DIR_NAME);
        removed = delete_laguna_partial_files(checkout, &failed);
    }
    if (failed) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"some partial files could not be deleted\"}");
        return;
    }
    if (!strcmp(g_dl_variant, target)) {
        g_dl_variant[0] = '\0';
        g_dl_rel[0] = '\0';
        g_dl_expected_bytes = 0;
        g_dl_result = 0;
    }
    char out[180];
    snprintf(out, sizeof out,
             "{\"ok\":true,\"target\":\"%s\",\"removedBytes\":%lld}", target, removed);
    send_json(fd, "200 OK", out);
#endif
}

/* Legacy installer restart entry points. Interactive /api/start consumes a
 * prepared candidate instead; setup's own lifecycle is managed separately. */
static int spawn_agent(const engine_cfg *cfg, const char *workdir, int cowork,
                       char *err, size_t errsz) {
    return spawn_agent_prepared(cfg, workdir, cowork, err, errsz, NULL);
}
static int spawn_design(const engine_cfg *cfg, const char *workdir, char *err, size_t errsz) {
    return spawn_design_prepared(cfg, workdir, err, errsz, NULL);
}

#include "dstudio_resident.c"
#include "dstudio_harness.c"
#include "dstudio_launch.c"

static void kvs_status_json(json_dyn_buf *out); /* dstudio_kv_snapshot.c */
static void api_status(int fd) {
    reap_child();
    resident_tick();
    int engine_running = g_child > 0 || resident_running();
    if (!engine_running && g_mode == ENGINE_SERVER && g_external_server) {
        int port_open = port_listening(g_cfg.port);
        engine_running = port_open;
        if (port_open && !g_ready) {
            if (ds4_server_compatible(g_cfg.port)) {
                engine_running = 1;
                g_ready = 1;
                g_load_pct = 100;
                snprintf(g_stage, sizeof g_stage, "Using the existing local DS4 engine");
                g_engine_err[0] = '\0';
                maybe_complete_launch_task(ENGINE_SERVER);
            } else {
                engine_running = 0;
                g_external_server = 0;
                snprintf(g_engine_err, sizeof g_engine_err,
                         "port %d opened but is not a compatible DS4 server", g_cfg.port);
                snprintf(g_stage, sizeof g_stage, "Existing engine is incompatible");
                if (g_active_launch_task) {
                    task_mark_failed(g_active_launch_task, g_engine_err, "incompatible listener");
                    g_active_launch_task = 0;
                    g_active_launch_mode = ENGINE_NONE;
                }
            }
        } else if (!port_open && !g_ready) {
            pid_t owner = ds4_instance_lock_owner();
            if (owner != 0) {
                engine_running = 1; /* loading but alive: keep the startup UI waiting */
                g_load_pct = g_load_pct < 5 ? 5 : g_load_pct;
                if (owner > 0)
                    snprintf(g_stage, sizeof g_stage, "Attaching to existing DS4 engine (pid %ld)…", (long)owner);
            } else if (owner == 0) {
                /* The previous process died before opening the port. Its lock is now
                 * free, so transparently take over with the saved configuration. */
                g_external_server = 0;
                if (launch_resume_saved_server()) {
                    engine_running = 0; /* Preparing is not a running inference process. */
                    if (g_active_launch_task) task_mark_working(g_active_launch_task, "previous DS4 exited; starting replacement engine");
                } else {
                    snprintf(g_engine_err, sizeof g_engine_err, "could not prepare replacement DS4 engine");
                    snprintf(g_stage, sizeof g_stage, "Could not start the engine");
                    if (g_active_launch_task) {
                        task_mark_failed(g_active_launch_task, g_engine_err, "replacement spawn failed");
                        g_active_launch_task = 0;
                        g_active_launch_mode = ENGINE_NONE;
                    }
                }
            }
        } else if (!port_open && g_ready) {
            g_ready = 0;
            snprintf(g_engine_err, sizeof g_engine_err, "the shared local DS4 engine disconnected");
            snprintf(g_stage, sizeof g_stage, "Engine disconnected");
        }
    }
    int native_vision_active = engine_running && !g_external_server &&
        (resident_running() ? resident_vision_ready() &&
         (g_mode == ENGINE_SERVER || resident_rpc_current(g_resident.pid, g_resident.launch_task)) :
         native_selected_vision_encoder() != NULL &&
         (g_mode == ENGINE_SERVER || g_mode == ENGINE_AGENT || g_mode == ENGINE_COWORK));
    const engine_cfg *effective = resident_running() && !MODE_IS_PIPED(g_mode) ? &g_resident.spec.cfg : &g_cfg;
    char stage_esc[192];
    json_escape_into(stage_esc, sizeof stage_esc, g_stage, strlen(g_stage));
    char wd_esc[1100];
    json_escape_into(wd_esc, sizeof wd_esc, g_workdir, strlen(g_workdir));

    char ssd_reason_esc[420];
    json_escape_into(ssd_reason_esc, sizeof ssd_reason_esc,
                     g_ssd_streaming_reason, strlen(g_ssd_streaming_reason));
    char cfg[640];
    if (engine_running)
        snprintf(cfg, sizeof cfg,
                 "{\"port\":%d,\"ctx\":%d,\"power\":%d,\"think\":\"%s\",\"designThinkTokens\":%d,"
                 "\"ssdStreaming\":\"%s\",\"ssdStreamingEffective\":%s,\"ssdStreamingReason\":\"%s\","
                 "\"metalHotlistSeed\":%s,\"dspark\":%s}",
                 effective->port, effective->ctx, effective->power,
                 effective->think == 0 ? "off" : effective->think == 2 ? "max" : "high",
                 effective->design_think_tokens,
                 effective->ssd_streaming == SSD_STREAMING_ON ? "on" : effective->ssd_streaming == SSD_STREAMING_OFF ? "off" : "auto",
                 !resident_running() && g_ssd_streaming_effective ? "true" : "false",
                 resident_running() ? resident_memory_note(g_resident.spec.model) : ssd_reason_esc,
                 !resident_running() && g_metal_hotlist_seed ? "true" : "false",
                 !resident_running() && g_dspark_enabled ? "true" : "false");
    else
        snprintf(cfg, sizeof cfg, "null");

    /* Download progress. Some Hugging Face downloads only expose the final file
     * near completion, so an active job reports at least 0% and completion comes
     * from the child exit status instead of the legacy flash/pro variant map. */
    long long dl_pct = -1, dl_bytes = 0;
    if (g_dl_variant[0]) {
        if (g_dl_pid > 0) {
            dl_pct = 0;
            if (g_dl_rel[0] && g_dl_expected_bytes > 0) {
                dl_bytes = model_download_bytes_present();
                dl_pct = dl_bytes * 100 / g_dl_expected_bytes;
                if (dl_pct > 99) dl_pct = 99;
            }
        } else if (g_dl_result > 0) {
            dl_pct = 100;
        }
    }
    char paused_variant[48] = "";
    long long paused_bytes = 0, paused_expected = 0, paused_pct = -1;
    int paused = g_dl_pid <= 0 &&
                 paused_model_download(paused_variant, sizeof paused_variant,
                                       &paused_bytes, &paused_expected);
    if (paused && paused_expected > 0) {
        paused_pct = paused_bytes * 100 / paused_expected;
        if (paused_pct > 99) paused_pct = 99;
    }

    char d4_esc[2100], web_esc[2100], err_esc[600], line_esc[600], mf_esc[1100], dl_error_esc[1600];
    /* The failed download's own reason, only while "failed" is the phase. */
    const char *dl_error = !strcmp(model_download_phase(), "failed") ? g_dl_error : "";
    json_escape_into(dl_error_esc, sizeof dl_error_esc, dl_error, strlen(dl_error));
    const char *effective_dir = resident_running() ? g_resident.spec.directory : g_ds4_dir;
    const char *effective_model = resident_running() ? g_resident.spec.model : current_model_rel();
    json_escape_into(d4_esc, sizeof d4_esc, effective_dir, strlen(effective_dir));
    json_escape_into(web_esc, sizeof web_esc, g_web_dir, strlen(g_web_dir));
    json_escape_into(err_esc, sizeof err_esc, g_engine_err, strlen(g_engine_err));
    json_escape_into(line_esc, sizeof line_esc, g_last_engine_line, strlen(g_last_engine_line));
    json_escape_into(mf_esc, sizeof mf_esc, effective_model, strlen(effective_model));

    char lan_addr[80];
    int lan_on = lan_status(lan_addr, sizeof lan_addr);

    json_dyn_buf snapshots = {0};
    kvs_status_json(&snapshots);
    char body[16384];
    snprintf(body, sizeof body,
        "{\"mode\":\"%s\",\"running\":%s,\"ready\":%s,\"loadPct\":%d,\"stage\":\"%s\","
        "\"agentWorking\":%s,\"agentSessionWorking\":%s,\"agentDiskCheckpointsSupported\":%s,\"workdir\":\"%s\",\"config\":%s,"
        "\"ds4dir\":\"%s\",\"ds4dirOk\":%s,\"webdir\":\"%s\",\"webdirOk\":%s,"
        "\"lan\":%s,\"lanAddr\":\"%s\",\"httpPort\":%d,"
        "\"models\":{\"standard\":%s},"
        "\"variants\":{\"flash\":%s,\"pro\":%s},\"variant\":\"%s\","
        "\"download\":%s,\"downloadVariant\":\"%s\",\"downloadPct\":%lld,"
        "\"downloadBytes\":%lld,\"downloadExpectedBytes\":%lld,\"downloadPhase\":\"%s\","
        "\"downloadCompanionOf\":\"%s\",\"downloadError\":\"%s\","
        "\"pausedDownload\":%s,\"pausedDownloadVariant\":\"%s\","
        "\"pausedDownloadBytes\":%lld,\"pausedDownloadExpectedBytes\":%lld,\"pausedDownloadPct\":%lld,"
        "\"engineError\":\"%s\",\"engineLine\":\"%s\",\"modelFile\":\"%s\",\"skill\":\"%s\",\"designSystem\":\"%s\","
        "\"glmVisionInstalled\":%s,\"deepseekVisionInstalled\":%s,"
        "\"nativeVisionActive\":%s,\"glmVisionActive\":%s,\"deepseekVisionActive\":%s,"
        "\"launchTaskId\":%llu,\"launchPhase\":\"%s\",\"launchRequestId\":\"%s\","
        "\"contentOk\":%s,\"contentDownloading\":%s,\"residentPid\":%d,\"residentStopping\":%s,"
        "\"llamaKvSnapshot\":%s}",
        mode_name(resident_running() && !MODE_IS_PIPED(g_mode) ? ENGINE_SERVER : g_mode), engine_running ? "true" : "false", g_ready ? "true" : "false",
        g_load_pct, stage_esc, g_agent_working ? "true" : "false",
        g_agent_session_working ? "true" : "false", agent_disk_checkpoints_supported() ? "true" : "false", wd_esc, cfg,
        d4_esc, ds4_dir_valid() ? "true" : "false", web_esc, web_dir_valid() ? "true" : "false",
        lan_on ? "true" : "false", lan_addr, g_http_port,
        model_present() ? "true" : "false",
        file_present(MODEL_FLASH) ? "true" : "false", file_present(MODEL_PRO) ? "true" : "false",
        g_variant, g_dl_variant[0] ? "true" : "false", g_dl_variant, dl_pct,
        dl_bytes, g_dl_expected_bytes, model_download_phase(),
        g_dl_variant[0] ? g_dl_companion_of : "", dl_error_esc,
        paused ? "true" : "false", paused_variant, paused_bytes, paused_expected, paused_pct,
        err_esc, line_esc, mf_esc, g_skill, g_design_system,
        native_glm_vision_installed() ? "true" : "false",
        native_deepseek_vision_installed() ? "true" : "false",
        native_vision_active ? "true" : "false",
        (native_vision_active && model_file_is_glm(effective_model)) ? "true" : "false",
        (native_vision_active && model_file_is_deepseek_vision(effective_model)) ? "true" : "false",
        g_launch ? g_launch->task_id : 0,
        !g_launch ? "" : g_launch->canceled ? "canceling" : g_launch->resident_started ? "loading" : g_launch->stopping ? "stopping" : "preparing",
        g_launch ? g_launch->request.request_id : "",
        content_present() ? "true" : "false", "false", resident_running() ? (int)g_resident.pid : 0,
        resident_running() && g_resident.stopping ? "true" : "false",
        snapshots.ptr && snapshots.len < 3072 ? snapshots.ptr : "null");
    free(snapshots.ptr);
    send_json(fd, "200 OK", body);
}

static void api_lan_health(int fd) {
    char lan_addr[80];
    int lan_on = lan_status(lan_addr, sizeof lan_addr);
    char body[180];
    snprintf(body, sizeof body,
             "{\"ok\":true,\"app\":\"DStudio\",\"lan\":%s,\"lanAddr\":\"%s\",\"httpPort\":%d}",
             lan_on ? "true" : "false", lan_addr, g_http_port);
    send_json_cors(fd, "200 OK", body);
}

static int laguna_dir_path(char *out, size_t outsz);
static int laguna_checkout_ready(const char *dir);
static int pdf_find_tool(const char *name, char *out, size_t outsz);
static const char *pdf_poppler_hint(void);
static char *web_curl_capture(char *const argv[], int timeout_ms, int *exit_status);
static long long web_now_ms(void);
static void web_json_error(int fd, const char *status, const char *msg);
/* Embedding sidecar doctor row + setup (defined with the embedding provider). */
static int embed_doctor_row(char *msg, size_t msgsz);

static int doctor_add_check(json_dyn_buf *b, int *first, const char *id, const char *label,
                            const char *state, const char *message, const char *action) {
    int ok = json_dyn_puts(b, *first ? "" : ",") &&
             json_dyn_puts(b, "{\"id\":") &&
             json_dyn_put_escaped(b, id) &&
             json_dyn_puts(b, ",\"label\":") &&
             json_dyn_put_escaped(b, label) &&
             json_dyn_puts(b, ",\"state\":") &&
             json_dyn_put_escaped(b, state) &&
             json_dyn_puts(b, ",\"message\":") &&
             json_dyn_put_escaped(b, message ? message : "") &&
             json_dyn_puts(b, ",\"action\":");
    ok = ok && (action ? json_dyn_put_escaped(b, action) : json_dyn_puts(b, "null"));
    ok = ok && json_dyn_puts(b, "}");
    if (ok) *first = 0;
    return ok;
}

/* GET /api/doctor — cheap first-run/preflight checks. It reports what is ready
 * and gives the UI action codes; the managed download/build happens only when the
 * user clicks the explicit setup action. */
static void api_doctor(int fd) {
    reap_child();
    int ds4_ok = ds4_dir_valid();
    int model_ok = ds4_ok && (model_rel_present(current_model_rel()) || any_gguf_present());
    int current_model_ok = ds4_ok && model_rel_present(current_model_rel());
    int agent_src_ok = ds4_ok && rel_exists("ds4_agent.c");
    int agent_ok = ds4_ok && (agent_src_ok || rel_exists("ds4-agent-jsonl") ||
                              rel_exists("ds4-agent-jsonl.exe"));
    char cowork_helper[DSTUDIO_PATH_MAX];
    snprintf(cowork_helper, sizeof cowork_helper, "%s/src/harness/cowork/office_tool.py",
             g_web_dir[0] ? g_web_dir : ".");
    int cowork_ok = agent_ok && access(cowork_helper, R_OK) == 0;
    int design_ok = ds4_ok && (rel_exists("ds4-design") || rel_exists("ds4-design.exe") ||
                               rel_exists("ds4_design.c"));
    int web_ok = ds4_ok && agent_src_ok && chrome_available();
    int engine_port_owned = g_child > 0;
    int engine_port_busy = port_listening(engine_port_default()) && !engine_port_owned;
    int server_ok = (g_mode == ENGINE_SERVER && g_child > 0 && g_ready) || port_listening(engine_port_default());

    char ds4_msg[1400];
    if (ds4_ok) snprintf(ds4_msg, sizeof ds4_msg, "Using %s", g_ds4_dir);
    else snprintf(ds4_msg, sizeof ds4_msg, "Install ds4 into %s.", g_ds4_dir);

    json_dyn_buf b = {0};
    int first = 1, fatal = 0, warn = 0, ok = 1;
    ok = ok && json_dyn_puts(&b, "{\"ok\":true,\"checks\":[");

    if (!ds4_ok) fatal++;
    ok = ok && doctor_add_check(&b, &first, "ds4", "Engine folder",
        ds4_ok ? "ok" : "error", ds4_msg, ds4_ok ? NULL : "setup-ds4");

    int content_ok = content_present();
    if (!content_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "content", "DStudio original systems",
        content_ok ? "ok" : "warn",
        content_ok ? "Original design systems included offline. No catalog download."
                   : "The bundled design catalog is incomplete. Rebuild or reinstall DStudio; no external catalog will be downloaded.",
        content_ok ? NULL : "setup-content");

    if (!model_ok) fatal++;
    else if (!current_model_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "model", "Model",
        model_ok ? (current_model_ok ? "ok" : "warn") : "error",
        model_ok ? (current_model_ok ? "Selected GGUF is present." : "A GGUF is present; pick it from the model menu if needed.")
                 : "Download or copy a DeepSeek V4 GGUF into the ds4 folder.",
        model_ok ? NULL : "download-model");

    if (!server_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "chat", "Chat",
        server_ok ? "ok" : (model_ok ? "warn" : "error"),
        server_ok ? "Engine is reachable." : (model_ok ? "Start the local engine." : "Needs a model first."),
        server_ok ? NULL : (model_ok ? "start-engine" : "download-model"));

    if (!agent_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "agent", "Agent",
        agent_ok ? "ok" : "warn",
        agent_ok ? "Structured Agent runtime is available." : "Install the current Agent runtime before opening a workspace.",
        agent_ok ? NULL : "open-settings");

    if (!cowork_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "cowork", "Cowork",
        cowork_ok ? "ok" : "warn",
        cowork_ok ? "Cowork runtime and local Office tools are available."
                  : "Cowork needs the structured runtime and src/harness/cowork Office helper.",
        cowork_ok ? NULL : "open-settings");

    if (!design_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "design", "Design",
        design_ok ? "ok" : "warn",
        design_ok ? "Design runtime is available." : "Open Design once after ds4 is set; DStudio will prepare the runtime.",
        design_ok ? NULL : "open-settings");

    if (!web_ok) warn++;
    ok = ok && doctor_add_check(&b, &first, "web", "Web",
        web_ok ? "ok" : "warn",
        web_ok ? "Local browser search is ready." :
                 (chrome_available() ? "Web Search will build the DS4 helper on first use." : "Install Chrome or Chromium for Web Search."),
        web_ok ? NULL : "open-settings");

#ifndef _WIN32
    char laguna_dir[DSTUDIO_PATH_MAX];
    int laguna_have_path = laguna_dir_path(laguna_dir, sizeof laguna_dir);
    int laguna_present = laguna_have_path && ds4_dir_valid_path(laguna_dir);
    int laguna_ready = laguna_present && laguna_checkout_ready(laguna_dir);
    if (laguna_present && !laguna_ready) warn++;
    ok = ok && doctor_add_check(&b, &first, "laguna", "Laguna S 2.1 engine (optional)",
        laguna_present && !laguna_ready ? "warn" : "ok",
        laguna_ready ? "Laguna S 2.1 installed — pick laguna-s2.1 from the model menu." :
        laguna_present ? "Laguna checkout found but not built — reinstall it." :
                         "Not installed. Optional: adds Laguna S 2.1 on Apple Metal.",
        laguna_ready ? NULL : "setup-laguna");

    /* Embedding sidecar (optional): semantic skill routing for the Agent. */
    {
        char emsg[420];
        int einst = embed_doctor_row(emsg, sizeof emsg);
        ok = ok && doctor_add_check(&b, &first, "embed", "Semantic skill search (optional)", "ok", emsg,
                                    einst ? NULL : "open-settings");
    }
    /* PDF reading (optional): Poppler extracts text and renders thumbnails. */
    {
        char ptool[256];
        int phave = pdf_find_tool("pdftoppm", ptool, sizeof ptool) &&
                    pdf_find_tool("pdftotext", ptool, sizeof ptool);
        ok = ok && doctor_add_check(&b, &first, "pdf", "PDF reading (optional)",
            phave ? "ok" : "warn",
            phave ? "poppler found — PDF attachments and the agent's read_pdf tool are available; "
                    "scanned pages without a text layer are reported and skipped."
                  : pdf_poppler_hint(),
            NULL);
        if (!phave) warn++;
    }
#endif

    if (engine_port_busy) warn++;
    ok = ok && doctor_add_check(&b, &first, "port", "Port",
        engine_port_busy ? "warn" : "ok",
        engine_port_busy ? "Another ds4-server is already listening on the engine port." :
        (engine_port_owned ? "DStudio is managing the engine port." : "Engine port is available."),
        engine_port_busy ? "open-settings" : NULL);

    char lan_addr[80];
    int lan_on = lan_status(lan_addr, sizeof lan_addr);
    if (lan_on) warn++;
    ok = ok && doctor_add_check(&b, &first, "network", "Network",
        lan_on ? "warn" : "ok",
        lan_on ? "LAN access is enabled; use only on trusted networks." : "Localhost only.",
        lan_on ? "open-settings" : NULL);

    ok = ok && json_dyn_puts(&b, "],\"ready\":") &&
         json_dyn_puts(&b, fatal ? "false" : "true") &&
         json_dyn_puts(&b, ",\"fatal\":");
    char nums[80];
    snprintf(nums, sizeof nums, "%d,\"warnings\":%d", fatal, warn);
    ok = ok && json_dyn_puts(&b, nums) &&
         json_dyn_puts(&b, ",\"summary\":") &&
         json_dyn_put_escaped(&b, fatal ? "Setup needed" : (warn ? "Ready with notes" : "Ready")) &&
         json_dyn_puts(&b, "}");

    if (!ok) {
        free(b.ptr);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

/* All managed ds4 checkouts are model sources, not just the active checkout.
 * Keep the active one first so menus remain predictable after a switch. */
#define ENGINE_CHECKOUT_CAP 16
static int collect_engine_checkouts(
        char dirs[][DSTUDIO_PATH_MAX], int cap,
        char *active_out, size_t active_outsz) {
    char active[DSTUDIO_PATH_MAX];
    if (!realpath(g_ds4_dir, active)) cstr_copy(active, sizeof active, g_ds4_dir);
    if (active_out && active_outsz) cstr_copy(active_out, active_outsz, active);

    int ndirs = 0;
    if (cap > 0 && ds4_dir_valid_path(active))
        cstr_copy(dirs[ndirs++], DSTUDIO_PATH_MAX, active);

    char parent[DSTUDIO_PATH_MAX];
    cstr_copy(parent, sizeof parent, active);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) *slash = '\0';
    else cstr_copy(parent, sizeof parent, "/");

    /* Do not enumerate the workspace directory here. On macOS Documents may
     * be backed by a file provider, where opendir() can block the single local
     * HTTP loop indefinitely. Managed runtimes have fixed sibling names; an
     * arbitrary user-selected checkout is already included as `active`. */
    const char *managed_names[] = { "ds4", DS4_LAGUNA_DIR_NAME };
    for (size_t ni = 0; ni < sizeof managed_names / sizeof managed_names[0] && ndirs < cap; ni++) {
        char full[DSTUDIO_PATH_MAX + 64], abs[DSTUDIO_PATH_MAX];
        int n = snprintf(full, sizeof full, "%s/%s", parent, managed_names[ni]);
        if (n < 0 || (size_t)n >= sizeof full || !ds4_dir_valid_path(full) || !realpath(full, abs))
            continue;
        int dup = 0;
        for (int i = 0; i < ndirs && !dup; i++) dup = !strcmp(dirs[i], abs);
        if (!dup) cstr_copy(dirs[ndirs++], DSTUDIO_PATH_MAX, abs);
    }
    return ndirs;
}

static void git_branch_of(const char *dir, char *out, size_t outsz);

static void checkout_branch_label(const char *dir, char *out, size_t outsz) {
    git_branch_of(dir, out, outsz);
    if (out[0]) return;
    const char *name = strrchr(dir, '/');
    name = name ? name + 1 : dir;
    if (!strcmp(name, DS4_LAGUNA_DIR_NAME))
        cstr_copy(out, outsz, "laguna-s2.1");
}

#ifndef _WIN32
static DIR *opendir_bounded(const char *path) {
    /* macOS File Provider can suspend opendir() in open$NOCANCEL even when the
     * directory is otherwise healthy. An explicitly non-blocking directory fd
     * either materializes immediately or fails cleanly; fdopendir then owns it. */
    int dfd = open(path, O_RDONLY | O_NONBLOCK | O_DIRECTORY);
    if (dfd < 0) return NULL;
    DIR *dir = fdopendir(dfd);
    if (!dir) close(dfd);
    return dir;
}
#else
static DIR *opendir_bounded(const char *path) { return opendir(path); }
#endif

/* GET /api/ggufs — list .gguf files across every managed engine checkout.
 * GLM 5.3 and Qwen Next are owned by primary main; Laguna uses its own. */
static char *gguf_catalog_build(void) {
    char dirs[ENGINE_CHECKOUT_CAP][DSTUDIO_PATH_MAX];
    char active[DSTUDIO_PATH_MAX];
    int ndirs = collect_engine_checkouts(dirs, ENGINE_CHECKOUT_CAP,
                                         active, sizeof active);
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"activeEngine\":") &&
             json_dyn_put_escaped(&b, active) &&
             json_dyn_puts(&b, ",\"ggufs\":[");
    int n = 0;
    const char *subs[2] = { "gguf", "" };
    for (int ci = 0; ci < ndirs && ok; ci++) {
        const char *engine_name = strrchr(dirs[ci], '/');
        engine_name = engine_name ? engine_name + 1 : dirs[ci];
        char branch[128];
        checkout_branch_label(dirs[ci], branch, sizeof branch);
        int laguna_engine = !strcmp(engine_name, DS4_LAGUNA_DIR_NAME) ||
                            !strcmp(branch, "laguna-s2.1");
        if (checkout_engine_unsupported(dirs[ci])) continue;
        for (int di = 0; di < 2 && ok; di++) {
            char dir[DSTUDIO_PATH_MAX + 16];
            snprintf(dir, sizeof dir, "%s%s%s", dirs[ci],
                     subs[di][0] ? "/" : "", subs[di]);
            DIR *d = opendir_bounded(dir);
            if (!d) continue;
            struct dirent *de;
            while ((de = readdir(d)) != NULL && ok) {
                const char *nm = de->d_name;
                size_t len = strlen(nm);
                if (len < 6 || strcmp(nm + len - 5, ".gguf")) continue;
                if (!model_file_is_supported(nm) && !model_file_is_auxiliary(nm)) continue;
                int laguna_model = mem_contains_ci(nm, len, "laguna");
                if (laguna_model != laguna_engine) continue;
                if (laguna_engine && !laguna_model) continue;
                char full[DSTUDIO_PATH_MAX + 400];
                struct stat st;
                snprintf(full, sizeof full, "%s/%s", dir, nm);
                if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                char rel[512];
                snprintf(rel, sizeof rel, "%s%s", subs[di][0] ? "gguf/" : "", nm);
                ok = json_dyn_puts(&b, n++ ? ",{\"file\":" : "{\"file\":") &&
                     json_dyn_put_escaped(&b, nm) &&
                     json_dyn_puts(&b, ",\"path\":") && json_dyn_put_escaped(&b, rel) &&
                     json_dyn_printf(&b, ",\"size\":%lld", (long long)st.st_size) &&
                     json_dyn_puts(&b, ",\"engineDir\":") && json_dyn_put_escaped(&b, dirs[ci]) &&
                     json_dyn_puts(&b, ",\"engineName\":") && json_dyn_put_escaped(&b, engine_name) &&
                     json_dyn_puts(&b, ",\"branch\":") && json_dyn_put_escaped(&b, branch) &&
                     json_dyn_printf(&b, ",\"activeEngine\":%s}",
                                     !strcmp(dirs[ci], active) ? "true" : "false");
            }
            closedir(d);
        }
        /* MLX models are directories under mlx/ (a link to an existing folder
         * is fine: weights are never copied). Main installation only. */
        if (laguna_engine || !ok) continue;
        char mlx_dir[DSTUDIO_PATH_MAX + 16];
        snprintf(mlx_dir, sizeof mlx_dir, "%s/mlx", dirs[ci]);
        DIR *md = opendir_bounded(mlx_dir);
        if (!md) continue;
        struct dirent *me;
        while ((me = readdir(md)) != NULL && ok) {
            char rel[512], full[DSTUDIO_PATH_MAX + 600], config[DSTUDIO_PATH_MAX + 700];
            snprintf(rel, sizeof rel, "mlx/%s", me->d_name);
            if (me->d_name[0] == '.' || !model_file_is_mlx(rel)) continue;
            snprintf(full, sizeof full, "%s/%s", mlx_dir, me->d_name);
            snprintf(config, sizeof config, "%s/config.json", full);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode) || stat(config, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            long long bytes = 0; int files = 0;
            DIR *wd = opendir_bounded(full);
            struct dirent *we;
            while (wd && (we = readdir(wd)) != NULL && files < 4096) {
                size_t wl = strlen(we->d_name);
                if (wl < 12 || strcmp(we->d_name + wl - 12, ".safetensors")) continue;
                char weight[DSTUDIO_PATH_MAX + 1200];
                snprintf(weight, sizeof weight, "%s/%s", full, we->d_name);
                if (stat(weight, &st) == 0 && S_ISREG(st.st_mode)) { bytes += st.st_size; files++; }
            }
            if (wd) closedir(wd);
            if (!files) continue;
            ok = json_dyn_puts(&b, n++ ? ",{\"file\":" : "{\"file\":") &&
                 json_dyn_put_escaped(&b, me->d_name) &&
                 json_dyn_puts(&b, ",\"path\":") && json_dyn_put_escaped(&b, rel) &&
                 json_dyn_printf(&b, ",\"size\":%lld,\"format\":\"mlx\"", bytes) &&
                 json_dyn_puts(&b, ",\"engineDir\":") && json_dyn_put_escaped(&b, dirs[ci]) &&
                 json_dyn_puts(&b, ",\"engineName\":") && json_dyn_put_escaped(&b, engine_name) &&
                 json_dyn_puts(&b, ",\"branch\":") && json_dyn_put_escaped(&b, branch) &&
                 json_dyn_printf(&b, ",\"activeEngine\":%s}", !strcmp(dirs[ci], active) ? "true" : "false");
        }
        closedir(md);
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) {
        free(b.ptr);
        return NULL;
    }
    return b.ptr;
}

/* Exact-path fallback for macOS privacy/File Provider configurations that
 * allow the selected model files to be opened but do not allow directory
 * enumeration from the app process. These are all model/component filenames
 * DStudio itself can install, plus the currently selected model. */
static char *gguf_catalog_build_known(void) {
    static const char *known[] = {
        MODEL_STD,
        MODEL_DS41_Q2, MODEL_DS41_Q4, MODEL_DS41_VISION,
        MODEL_DS41_1017_Q2, MODEL_DS41_1017_VISION,
        "gguf/DeepSeek-V4-Flash-Layers37-42Q4KExperts-OtherExpertLayersIQ2XXSGateUp-Q2KDown-AProjQ8-SExpQ8-OutQ8-chat-v2-imatrix-fixed-0731.gguf",
        "gguf/DeepSeek-V4-Flash-MXFP4Experts-F16HC-F16Compressor-F16Indexer-Q8Attn-Q8Shared-Q8Out-chat-v2-mxfp4-0731.gguf",
        MODEL_PRO,
        "gguf/GLM-5.2-UD-Q2_K_RoutedQ2K.gguf",
        MODEL_GLM53_Q2,
        MODEL_GLM53_VISION,
        MODEL_DSVISION_Q2,
        MODEL_DSVISION_Q2_Q4,
        MODEL_DSVISION_MXFP4,
        MODEL_DSVISION_ENCODER,
        MODEL_DSPARK_UPSTREAM,
        MODEL_DSVISION_DSPARK,
        MODEL_LAGUNA,
        MODEL_QWEN, MODEL_QWEN_Q2,
        MODEL_QWEN35,
        MODEL_QWEN27, MODEL_QWEN27_VISION,
    };
    char dirs[ENGINE_CHECKOUT_CAP][DSTUDIO_PATH_MAX];
    char active[DSTUDIO_PATH_MAX];
    int ndirs = collect_engine_checkouts(dirs, ENGINE_CHECKOUT_CAP,
                                         active, sizeof active);
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"partial\":true,\"warning\":") &&
             json_dyn_put_escaped(&b, "Directory enumeration is unavailable; showing installed DStudio models by exact path.") &&
             json_dyn_puts(&b, ",\"activeEngine\":") &&
             json_dyn_put_escaped(&b, active) &&
             json_dyn_puts(&b, ",\"ggufs\":[");
    int rows = 0;
    const char *current = current_model_rel();
    size_t known_n = sizeof known / sizeof known[0];
    /* Plus every GGUF of the pinned Qwen variants: parts and projectors. */
    const qwen_catalog *qwen = qwen_catalog_current();
    size_t qwen_n = (size_t)qwen->count * (QWEN_GGUF_PARTS_MAX + 1);
    for (int ci = 0; ci < ndirs && ok; ci++) {
        const char *engine_name = strrchr(dirs[ci], '/');
        engine_name = engine_name ? engine_name + 1 : dirs[ci];
        char branch[128];
        checkout_branch_label(dirs[ci], branch, sizeof branch);
        int laguna_engine = !strcmp(engine_name, DS4_LAGUNA_DIR_NAME) ||
                            !strcmp(branch, "laguna-s2.1");
        for (size_t ki = 0; ki <= known_n + qwen_n && ok; ki++) {
            char qwen_rel[128] = "";
            if (ki > known_n) {
                const qwen_variant *v = &qwen->variants[(ki - known_n - 1) / (QWEN_GGUF_PARTS_MAX + 1)];
                int f = (int)((ki - known_n - 1) % (QWEN_GGUF_PARTS_MAX + 1));
                if (v->engine != QWEN_ENGINE_LLAMA || f >= v->parts + v->projector) continue;
                snprintf(qwen_rel, sizeof qwen_rel, "gguf/%s", v->files[f].name);
            }
            const char *rel = ki < known_n ? known[ki] : ki == known_n ? current : qwen_rel;
            if (!rel || !rel[0] || rel[0] == '/') continue;
            int duplicate = 0;
            for (size_t pi = 0; pi < known_n; pi++)
                if ((pi < ki || ki > known_n) && !strcmp(rel, known[pi])) { duplicate = 1; break; }
            if (!duplicate && ki > known_n && !strcmp(rel, current)) duplicate = 1;
            /* A projector is shared by the 27B variants: list it once. */
            for (size_t qi = known_n + 1; !duplicate && qi < ki; qi++) {
                const qwen_variant *v = &qwen->variants[(qi - known_n - 1) / (QWEN_GGUF_PARTS_MAX + 1)];
                int f = (int)((qi - known_n - 1) % (QWEN_GGUF_PARTS_MAX + 1));
                if (v->engine == QWEN_ENGINE_LLAMA && f < v->parts + v->projector && !strcmp(rel + 5, v->files[f].name)) duplicate = 1;
            }
            if (duplicate) continue;
            int laguna_model = !strcmp(rel, MODEL_LAGUNA) ||
                               mem_contains_ci(rel, strlen(rel), "laguna");
            if (checkout_engine_unsupported(dirs[ci])) continue;
            if (laguna_model != laguna_engine) continue;
            char full[DSTUDIO_PATH_MAX + 512];
            struct stat st;
            int fn = snprintf(full, sizeof full, "%s/%s", dirs[ci], rel);
            if (fn < 0 || (size_t)fn >= sizeof full ||
                stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            const char *file = strrchr(rel, '/');
            file = file ? file + 1 : rel;
            ok = json_dyn_puts(&b, rows++ ? ",{\"file\":" : "{\"file\":") &&
                 json_dyn_put_escaped(&b, file) &&
                 json_dyn_puts(&b, ",\"path\":") && json_dyn_put_escaped(&b, rel) &&
                 json_dyn_printf(&b, ",\"size\":%lld", (long long)st.st_size) &&
                 json_dyn_puts(&b, ",\"engineDir\":") && json_dyn_put_escaped(&b, dirs[ci]) &&
                 json_dyn_puts(&b, ",\"engineName\":") && json_dyn_put_escaped(&b, engine_name) &&
                 json_dyn_puts(&b, ",\"branch\":") && json_dyn_put_escaped(&b, branch) &&
                 json_dyn_printf(&b, ",\"activeEngine\":%s}",
                                 !strcmp(dirs[ci], active) ? "true" : "false");
        }
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) { free(b.ptr); return NULL; }
    return b.ptr;
}

static void api_ggufs_run(int fd) {
    char *body = gguf_catalog_build();
    if (!body) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    send_json(fd, "200 OK", body);
    free(body);
}

#ifndef _WIN32
/* A selected checkout can live in Documents, iCloud, a File Provider or a
 * disconnected volume. opendir() on those paths is allowed to block in the
 * kernel. Never perform that scan in serve's single HTTP loop: an isolated
 * worker builds the catalog while this short-lived responder enforces a hard
 * deadline. The parent remains able to serve /api/status and the rest of the
 * app even if Finder itself cannot enumerate the model directory. */
#define GGUF_SCAN_TIMEOUT_MS 1500
#define GGUF_RESPONDER_CAP 8
typedef struct gguf_responder {
    pid_t pid;
    int guard_fd;
    long long deadline_ms;
    int timed_out;
} gguf_responder;
static gguf_responder g_gguf_responders[GGUF_RESPONDER_CAP];
static int g_gguf_responder_n = 0;
static int g_gguf_directory_scan_blocked = 0;

static void gguf_responders_reap(void) {
    for (int i = 0; i < g_gguf_responder_n;) {
        gguf_responder *r = &g_gguf_responders[i];
        int status = 0;
        pid_t done = waitpid(r->pid, &status, WNOHANG);
        if (done == r->pid || (done < 0 && errno == ECHILD)) {
            if (r->guard_fd >= 0) {
                if (done == r->pid && (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
                    send_json(r->guard_fd, "500 Internal Server Error",
                              "{\"ok\":false,\"error\":\"model folder scan failed\"}");
                close(r->guard_fd);
            }
            g_gguf_responders[i] = g_gguf_responders[--g_gguf_responder_n];
            continue;
        }
        if (!r->timed_out && dstudio_now_ms() >= r->deadline_ms) {
            kill(r->pid, SIGKILL);
            if (r->guard_fd >= 0) {
                char *fallback = gguf_catalog_build_known();
                if (fallback) {
                    send_json(r->guard_fd, "200 OK", fallback);
                    free(fallback);
                } else {
                    send_json(r->guard_fd, "500 Internal Server Error",
                              "{\"ok\":false,\"error\":\"model folder scan failed\"}");
                }
                close(r->guard_fd);
                r->guard_fd = -1;
            }
            g_gguf_directory_scan_blocked = 1;
            r->timed_out = 1;
        }
        i++;
    }
}

static void gguf_responders_shutdown(void) {
    for (int i = 0; i < g_gguf_responder_n; i++)
        if (g_gguf_responders[i].pid > 0) kill(g_gguf_responders[i].pid, SIGKILL);
    for (int i = 0; i < g_gguf_responder_n; i++) {
        if (g_gguf_responders[i].guard_fd >= 0) close(g_gguf_responders[i].guard_fd);
        if (g_gguf_responders[i].pid > 0) (void)waitpid(g_gguf_responders[i].pid, NULL, WNOHANG);
    }
    g_gguf_responder_n = 0;
}
#endif

static void api_ggufs(int fd) {
#ifdef _WIN32
    api_ggufs_run(fd);
#else
    /* Keep the responder as a direct child and reap it from the main loop.
     * Double-forking made the responder an orphan; on macOS that loses the
     * native app's privacy-responsibility chain, so its scanner could block in
     * opendir() forever on a perfectly local Documents checkout. */
    gguf_responders_reap();
    if (g_gguf_directory_scan_blocked) {
        char *fallback = gguf_catalog_build_known();
        if (!fallback) {
            send_json(fd, "500 Internal Server Error",
                      "{\"ok\":false,\"error\":\"model folder scan failed\"}");
        } else {
            send_json(fd, "200 OK", fallback);
            free(fallback);
        }
        return;
    }
    if (g_gguf_responder_n >= GGUF_RESPONDER_CAP) {
        send_json(fd, "503 Service Unavailable",
                  "{\"ok\":false,\"error\":\"too many model folder scans are already running\"}");
        return;
    }
    int guard_fd = dup(fd);
    if (guard_fd < 0) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not guard the model folder scan\"}");
        return;
    }
    pid_t responder = fork();
    if (responder < 0) {
        close(guard_fd);
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not isolate the model folder scan\"}");
        return;
    }
    if (responder == 0) {
        close(guard_fd);
        if (g_srv_fd >= 0) close(g_srv_fd);
        if (g_out_fd >= 0) close(g_out_fd);
        if (g_err_fd >= 0) close(g_err_fd);
        if (g_in_fd  >= 0) close(g_in_fd);
        struct timeval tv = { 15, 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        api_ggufs_run(fd);
        close(fd);
        _exit(0);
    }
    g_gguf_responders[g_gguf_responder_n++] = (gguf_responder){
        .pid = responder,
        .guard_fd = guard_fd,
        .deadline_ms = dstudio_now_ms() + GGUF_SCAN_TIMEOUT_MS,
        .timed_out = 0,
    };
#endif
}

/* ---- Engine checkout (ds4 git branch) picker ----
 * DStudio can sit next to several managed ds4 checkouts (main and optional
 * model-specific branches). These endpoints let the UI list them and swap the
 * active one at runtime; the selected checkout is persisted for the next
 * native-app launch. */

/* Best-effort current git branch of a checkout. Handles both a regular clone
 * (.git is a directory) and a linked worktree (.git is a "gitdir: ..." pointer
 * file). Leaves out empty when it cannot be determined. */
static void git_branch_of(const char *dir, char *out, size_t outsz) {
    if (!outsz) return;
    out[0] = '\0';
    char gitpath[DSTUDIO_PATH_MAX + 8];
    snprintf(gitpath, sizeof gitpath, "%s/.git", dir);
    struct stat st;
    if (stat(gitpath, &st) != 0) return;
    char headpath[DSTUDIO_PATH_MAX * 2 + 16];
    if (S_ISREG(st.st_mode)) {                 /* worktree: .git is a pointer file */
        size_t n = 0;
        char *ptr = jsonl_read_file(gitpath, &n);
        if (!ptr) return;
        char target[DSTUDIO_PATH_MAX] = "";
        if (!strncmp(ptr, "gitdir:", 7)) {
            const char *p = ptr + 7;
            while (*p == ' ') p++;
            size_t l = strcspn(p, "\r\n");
            if (l > 0 && l < sizeof target) { memcpy(target, p, l); target[l] = '\0'; }
        }
        free(ptr);
        if (!target[0]) return;
        if (target[0] == '/')
            snprintf(headpath, sizeof headpath, "%s/HEAD", target);
        else
            snprintf(headpath, sizeof headpath, "%s/%s/HEAD", dir, target);
    } else {
        snprintf(headpath, sizeof headpath, "%s/.git/HEAD", dir);
    }
    size_t n = 0;
    char *head = jsonl_read_file(headpath, &n);
    if (!head) return;
    const char *p = head;
    if (!strncmp(p, "ref: refs/heads/", 16)) p += 16;
    size_t l = strcspn(p, "\r\n");
    if (p == head && l > 12) l = 12;           /* detached HEAD: short hash */
    if (l >= outsz) l = outsz - 1;
    memcpy(out, p, l);
    out[l] = '\0';
    free(head);
}

/* GET /api/engine/checkouts — the active ds4 dir plus every ds4* sibling under
 * the DStudio dir and next to the active one, with git branch and whether the
 * server binary is built. */
static void api_engine_checkouts(int fd) {
    char active[DSTUDIO_PATH_MAX];
    char dirs[ENGINE_CHECKOUT_CAP][DSTUDIO_PATH_MAX];
    int ndirs = collect_engine_checkouts(dirs, ENGINE_CHECKOUT_CAP,
                                         active, sizeof active);

    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"active\":") &&
             json_dyn_put_escaped(&b, active) &&
             json_dyn_puts(&b, ",\"checkouts\":[");
    for (int i = 0; i < ndirs && ok; i++) {
        const char *name = strrchr(dirs[i], '/');
        name = name ? name + 1 : dirs[i];
        char branch[128];
        checkout_branch_label(dirs[i], branch, sizeof branch);
        int has_server = file_present_in_dir(dirs[i], "ds4-server") ||
                         file_present_in_dir(dirs[i], "ds4-server.exe");
        ok = ok && json_dyn_puts(&b, i ? ",{\"dir\":" : "{\"dir\":") &&
             json_dyn_put_escaped(&b, dirs[i]) &&
             json_dyn_puts(&b, ",\"name\":") && json_dyn_put_escaped(&b, name) &&
             json_dyn_puts(&b, ",\"branch\":") && json_dyn_put_escaped(&b, branch) &&
             json_dyn_printf(&b, ",\"hasServer\":%s,\"active\":%s}",
                             has_server ? "true" : "false",
                             !strcmp(dirs[i], active) ? "true" : "false");
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) {
        free(b.ptr);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

/* POST /api/engine/checkout {dir} — swap the active ds4 checkout. The dir must
 * exist and look like a ds4 checkout; the engine (if running) keeps serving
 * from the previous one until the UI restarts it via /api/start. */
static void api_engine_checkout_set(int fd, const char *body) {
    char dir[DSTUDIO_PATH_MAX];
    if (!json_get_string(body, "dir", dir, sizeof dir) || !dir[0]) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"missing dir\"}");
        return;
    }
    char abs[DSTUDIO_PATH_MAX];
    if (!realpath(dir, abs) || !ds4_dir_valid_path(abs)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"not a ds4 checkout\"}");
        return;
    }
    if (checkout_engine_unsupported(abs)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"code\":\"unsupported_engine\",\"error\":\"This checkout belongs to an engine DStudio does not run. DStudio's engines are ds4 main, Laguna, llama.cpp and MLX; the folder is left untouched.\"}");
        return;
    }
#ifndef _WIN32
    /* Keep upstream pristine in Git: DStudio owns this behavior as a reversible
     * patch and applies it as soon as a checkout is selected. */
    if (!run_ext_script_for_dir("scripts/apply-ds4-visible-downloads.sh", "apply", abs)) {
        send_json(fd, "409 Conflict",
                  "{\"ok\":false,\"error\":\"could not apply the DStudio download patch; the checkout may not match supported upstream sources\"}");
        return;
    }
#endif
    if (!persist_ds4_checkout(abs)) {
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not save the selected ds4 checkout\"}");
        return;
    }
    char branch[128];
    git_branch_of(abs, branch, sizeof branch);
    int changed = strcmp(abs, g_ds4_dir) != 0;
    if (changed) {
        cstr_copy(g_ds4_dir, sizeof g_ds4_dir, abs);
        g_ds4_dir_explicit = 1;      /* survives resolve_ds4_dir() re-runs */
        g_model_override[0] = '\0';  /* the old checkout's explicit GGUF may not exist here */
        printf("engine: checkout switched to %s (branch %s)\n", abs, branch[0] ? branch : "?");
    }
    json_dyn_buf b = {0};
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"dir\":") &&
             json_dyn_put_escaped(&b, abs) &&
             json_dyn_puts(&b, ",\"branch\":") && json_dyn_put_escaped(&b, branch) &&
             json_dyn_printf(&b, ",\"changed\":%s,\"persisted\":true}", changed ? "true" : "false");
    if (!ok) {
        free(b.ptr);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

/* Extract a top-of-file YAML frontmatter scalar (a `key: value` line) into out.
 * Only matches at a line start and within the first ~800 bytes (the frontmatter),
 * so body prose can't masquerade as a field. Surrounding [] / quotes are kept raw. */
static void fm_field(const char *content, const char *key, char *out, size_t outsz) {
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = content;
    int at_line_start = 1;
    int fm_delims = 0;
    size_t scanned = 0;
    while (*p && scanned < 8192) {
        if (at_line_start && p[0] == '-' && p[1] == '-' && p[2] == '-') {
            fm_delims++;
            if (fm_delims >= 2) return;
        }
        if (at_line_start && !strncmp(p, key, klen) && p[klen] == ':') {
            p += klen + 1;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '|' || *p == '>') {
                const char *nl = strchr(p, '\n');
                if (!nl) return;
                p = nl + 1;
                int indent = -1;
                size_t o = 0;
                while (*p && scanned < 8192) {
                    const char *line = p;
                    const char *end = strchr(line, '\n');
                    size_t len = end ? (size_t)(end - line) : strlen(line);
                    if (len >= 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') break;
                    int ind = 0;
                    while (line[ind] == ' ' || line[ind] == '\t') ind++;
                    if (line[ind] && indent < 0) indent = ind;
                    if (line[ind] && indent >= 0 && ind < indent) break;
                    if (line[ind] && indent >= 0) {
                        const char *s = line + indent;
                        const char *e = line + len;
                        while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
                        if (e > s) {
                            if (o && o < outsz - 1) out[o++] = ' ';
                            while (s < e && o < outsz - 1) out[o++] = *s++;
                        }
                    }
                    if (!end) break;
                    scanned += len + 1;
                    p = end + 1;
                }
                out[o] = '\0';
                return;
            }
            size_t o = 0;
            while (*p && *p != '\n' && *p != '\r' && o < outsz - 1) out[o++] = *p++;
            while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t')) o--;
            out[o] = '\0';
            return;
        }
        at_line_start = (*p == '\n');
        p++; scanned++;
    }
}

/* First body line that starts with `prefix` (e.g. "Best fit:"), trimmed.
 * Bounded scan; the pack file itself is never modified. */
static void md_line_value(const char *content, const char *prefix, char *out, size_t outsz) {
    out[0] = '\0';
    size_t plen = strlen(prefix);
    const char *p = content;
    for (size_t scanned = 0; *p && scanned < 65536;) {
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > plen && !strncmp(p, prefix, plen)) {
            const char *s = p + plen;
            const char *e = p + len;
            while (s < e && (*s == ' ' || *s == '\t')) s++;
            while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
            size_t n = (size_t)(e - s) < outsz - 1 ? (size_t)(e - s) : outsz - 1;
            memcpy(out, s, n);
            out[n] = '\0';
            return;
        }
        if (!end) return;
        scanned += len + 1;
        p = end + 1;
    }
}

/* Emit a JSON catalog of Markdown packs under extension/<subdir>/<id>/<file>,
 * reading each pack's frontmatter name/description/modes. */
static void md_catalog(int fd, const char *subdir, const char *file, const char *key) {
    json_dyn_buf body = {0};
    if (!json_dyn_printf(&body, "{\"ok\":true,\"%s\":[", key)) {
        send_json(fd, "500 Internal Server Error", "{\"ok\":false}");
        return;
    }
    int n = 0;
    if (g_web_dir[0]) {
        char dir[12288];
        snprintf(dir, sizeof dir, "%s/extension/%s", g_web_dir, subdir);
        DIR *d = opendir(dir);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                const char *id = de->d_name;
                if (id[0] == '.' || !skill_id_ok(id)) continue;
                if (!strcmp(subdir, "design-systems") && !dstudio_design_system_supported(id)) continue;
                size_t mdlen = strlen(dir) + 1 + strlen(id) + 1 + strlen(file) + 1;
                char *md = malloc(mdlen);
                if (!md) continue;
                snprintf(md, mdlen, "%s/%s/%s", dir, id, file);
                size_t len = 0;
                char *content = jsonl_read_file(md, &len);
                free(md);
                if (!content) continue;
                char nm[300], desc[900], modes[200], cat[160], local_mode[120];
                char output[240], provider[180], upstream[400];
                fm_field(content, "name", nm, sizeof nm);
                fm_field(content, "description", desc, sizeof desc);
                fm_field(content, "modes", modes, sizeof modes);
                fm_field(content, "ds4_category", cat, sizeof cat);
                fm_field(content, "ds4_local_mode", local_mode, sizeof local_mode);
                fm_field(content, "ds4_output_kinds", output, sizeof output);
                fm_field(content, "ds4_provider", provider, sizeof provider);
                fm_field(content, "ds4_upstream", upstream, sizeof upstream);
                char best_fit[600] = "";
                if (!strcmp(subdir, "design-systems")) md_line_value(content, "Best fit:", best_fit, sizeof best_fit);
                free(content);
                if (!nm[0]) cstr_copy(nm, sizeof nm, id);
                char assets[2300], refs[2300], example[2300], components[2300];
                snprintf(assets, sizeof assets, "%s/%s/assets", dir, id);
                snprintf(refs, sizeof refs, "%s/%s/references", dir, id);
                snprintf(example, sizeof example, "%s/%s/example.html", dir, id);
                snprintf(components, sizeof components, "%s/%s/components.html", dir, id);
                int has_assets = access(assets, R_OK) == 0;
                int has_refs = access(refs, R_OK) == 0;
                int has_example = access(example, R_OK) == 0;
                int has_components = access(components, R_OK) == 0;

                if (!json_dyn_puts(&body, n++ ? ",{" : "{")) goto oom;
                if (!json_dyn_puts(&body, "\"id\":") || !json_dyn_put_escaped(&body, id)) goto oom;
                if (!json_dyn_puts(&body, ",\"name\":") || !json_dyn_put_escaped(&body, nm)) goto oom;
                if (!json_dyn_puts(&body, ",\"description\":") || !json_dyn_put_escaped(&body, desc)) goto oom;
                if (!json_dyn_puts(&body, ",\"modes\":") || !json_dyn_put_escaped(&body, modes)) goto oom;
                if (!json_dyn_puts(&body, ",\"category\":") || !json_dyn_put_escaped(&body, cat)) goto oom;
                if (!json_dyn_puts(&body, ",\"localMode\":") || !json_dyn_put_escaped(&body, local_mode)) goto oom;
                if (!json_dyn_puts(&body, ",\"outputKinds\":") || !json_dyn_put_escaped(&body, output)) goto oom;
                if (!json_dyn_puts(&body, ",\"provider\":") || !json_dyn_put_escaped(&body, provider)) goto oom;
                if (!json_dyn_puts(&body, ",\"upstream\":") || !json_dyn_put_escaped(&body, upstream)) goto oom;
                if (!strcmp(subdir, "design-systems") &&
                    !json_dyn_printf(&body, ",\"available\":%s", design_system_pack_available(id) ? "true" : "false")) goto oom;
                if (!strcmp(subdir, "design-systems") &&
                    (!json_dyn_puts(&body, ",\"bestFit\":") || !json_dyn_put_escaped(&body, best_fit))) goto oom;
                if (!json_dyn_printf(&body,
                                      ",\"hasAssets\":%s,\"hasReferences\":%s,\"hasExample\":%s,\"hasComponents\":%s}",
                                      has_assets ? "true" : "false",
                                      has_refs ? "true" : "false",
                                      has_example ? "true" : "false",
                                      has_components ? "true" : "false"))
                    goto oom;
            }
            closedir(d);
        }
    }
    if (!json_dyn_puts(&body, "]")) goto oom;
    if (!strcmp(subdir, "design-systems")) {
        /* Supported identity is independent from installed assets. A missing
         * pack must not be mistaken for a retired user preference. */
        if (!json_dyn_puts(&body, ",\"catalogIds\":[")) goto oom;
        for (int i = 0; dstudio_design_system_ids[i]; i++) {
            if ((i && !json_dyn_puts(&body, ",")) ||
                !json_dyn_put_escaped(&body, dstudio_design_system_ids[i])) goto oom;
        }
        if (!json_dyn_puts(&body, "]")) goto oom;
    }
    if (!json_dyn_puts(&body, "}")) goto oom;
    send_json(fd, "200 OK", body.ptr ? body.ptr : "{\"ok\":true}");
    free(body.ptr);
    return;
oom:
    free(body.ptr);
    send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"catalog memory\"}");
}

#include "dstudio_embed.c"
#include "dstudio_user_skills.c"
/* Task Graph is a common host service, not a UI mode.  The core is included
 * before GSA/RSA so all structured pipelines share its strict JSON grammar. */
#include "dstudio_task_graph.c"
#include "dstudio_model_stream.c"
#include "dstudio_task_store.c"
#include "dstudio_task_policy.c"
#include "dstudio_task_executor.c"
#include "dstudio_task_scheduler.c"
#include "dstudio_task_api.c"
#include "dstudio_steering.c"
#include "dstudio_goal.c"
/* GSA implementation lives with the extension assets. It is included here so
 * DStudio still builds as one C translation unit while keeping GSA ownership
 * under src/harness/gsa/. */
#include "harness/gsa/dstudio_gsa.cfrag"

/* RSA reuses the same optional tool pool as GSA but keeps separate run
 * artifacts and prompts under src/harness/rsa/. */
#include "harness/rsa/dstudio_rsa.cfrag"

/* Host-owned general orchestrator: bounded remote worker pool for GSA, RSA
 * and delegated subagent jobs. It reuses the existing GSA/RSA authorities and
 * the one model transport worker protocol; never a second inference path. */
#include "harness/orchestrator/dstudio_orchestrator.cfrag"

static void parse_cfg(const char *body, engine_cfg *cfg, int *bad) {
    long v;
    if (!json_model_valid(body)) *bad = 1;
    int r;
    r = json_get_int(body, "port", 1024, 65535, &v);     if (r < 0) *bad = 1; else if (r) cfg->port = (int)v;
    r = json_get_int(body, "ctx", 1024, 1048576, &v);    if (r < 0) *bad = 1; else if (r) cfg->ctx = (int)v;
    r = json_get_int(body, "power", 1, 100, &v);         if (r < 0) *bad = 1; else if (r) cfg->power = (int)v;
    r = json_get_int(body, "kvSpaceMb", 256, 262144, &v);if (r < 0) *bad = 1; else if (r) cfg->kv_space_mb = (int)v;
    r = json_get_int(body, "kvMinTokens", 1, 100000, &v);if (r < 0) *bad = 1; else if (r) cfg->kv_min_tok = (int)v;
    r = json_get_int(body, "designThinkTokens", 0, 262144, &v);
    if (r < 0) *bad = 1; else if (r) cfg->design_think_tokens = (int)v;
    if (json_get_string(body, "imagePreset", cfg->image_preset, sizeof cfg->image_preset) &&
        strcmp(cfg->image_preset, "low") && strcmp(cfg->image_preset, "medium") &&
        strcmp(cfg->image_preset, "high") && strcmp(cfg->image_preset, "max")) *bad = 1;
    char ssd[16];
    if (json_get_string(body, "ssdStreaming", ssd, sizeof ssd) && ssd[0]) {
        if (!strcmp(ssd, "off")) cfg->ssd_streaming = SSD_STREAMING_OFF;
        else if (!strcmp(ssd, "on")) cfg->ssd_streaming = SSD_STREAMING_ON;
        else if (!strcmp(ssd, "auto")) cfg->ssd_streaming = SSD_STREAMING_AUTO;
        else *bad = 1;
    }
    /* think level: chat-style selector in the agent/design composer.
     * "off"/"none"/"nothink" -> 0, "high"/"think"/"on" -> 1, "max"/"think-max" -> 2. */
    char think[16];
    if (json_get_string(body, "think", think, sizeof think) && think[0]) {
        if (!strcmp(think, "off") || !strcmp(think, "none") || !strcmp(think, "nothink"))
            cfg->think = 0;
        else if (!strcmp(think, "max") || !strcmp(think, "think-max"))
            cfg->think = 2;
        else
            cfg->think = 1; /* high / think / on */
    }
}

static int remote_value_safe(const char *s) {
    if (!s || !s[0]) return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c == '"' || c == '\'' || c == '\\') return 0;
    }
    return 1;
}

static int parse_remote_start(const char *body, int allow, remote_start_cfg *out,
                              char *err, size_t errsz) {
    char backend[32] = "";
    char base[1024] = "";
    char model[128] = "ds4";
    json_get_string(body, "modelBackend", backend, sizeof backend);
    json_get_string(body, "remoteBaseUrl", base, sizeof base);
    json_get_string(body, "remoteModel", model, sizeof model);
    int lan_client = json_get_bool(body, "lanClient");
    int enabled = !strcmp(backend, "remote") || base[0];
    if (!enabled) {
        if (allow && lan_client) {
            snprintf(err, errsz, "LAN client Agent/Design requires a remote model host");
            return 0;
        }
        memset(out, 0, sizeof *out);
        return 1;
    }
    if (!allow) {
        snprintf(err, errsz, "remote model backend is only valid for agent/design");
        return 0;
    }
    if (strcmp(backend, "remote") && backend[0]) {
        snprintf(err, errsz, "modelBackend must be remote or local");
        return 0;
    }
    if (!base[0]) {
        snprintf(err, errsz, "remoteBaseUrl is required");
        return 0;
    }
    if ((strncmp(base, "http://", 7) != 0 && strncmp(base, "https://", 8) != 0) ||
        !remote_value_safe(base)) {
        snprintf(err, errsz, "remoteBaseUrl must be a safe http:// LAN URL or an https:// API endpoint");
        return 0;
    }
    if (!model[0]) snprintf(model, sizeof model, "ds4");
    if (!remote_value_safe(model) || strlen(model) >= sizeof g_remote_model) {
        snprintf(err, errsz, "remoteModel is invalid");
        return 0;
    }
    /* Optional Bearer key for https cloud endpoints: held by the launcher
     * only — the agent/design child never sees it. */
    char key[256] = "";
    json_get_string(body, "remoteApiKey", key, sizeof key);
    if (key[0] && !remote_value_safe(key)) {
        snprintf(err, errsz, "remoteApiKey contains invalid characters");
        return 0;
    }
    snprintf(out->api_key, sizeof out->api_key, "%s", key);
    snprintf(out->base_url, sizeof out->base_url, "%s", base);
    snprintf(out->model, sizeof out->model, "%s", model);
    return 1;
}

static int launch_workdir_missing(int requested_mode, const char *workdir) {
    if (requested_mode != ENGINE_AGENT && requested_mode != ENGINE_COWORK &&
        requested_mode != ENGINE_DESIGN) return 0;
    if (!workdir || !workdir[0]) return 0;
    struct stat st;
    return stat(workdir, &st) != 0 || !S_ISDIR(st.st_mode);
}

static void api_start(int fd, const char *body) {
    if (launch_preparation_busy() || g_child_stop_requested) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"launch_busy\",\"error\":\"An engine transition is already in progress. Wait or cancel it first.\"}");
        return;
    }
    char mode[16] = "server";
    json_get_string(body, "mode", mode, sizeof mode);
    int want_agent = !strcmp(mode, "agent");
    int want_cowork = !strcmp(mode, "cowork");
    int want_design = !strcmp(mode, "design");
    if (!want_agent && !want_cowork && !want_design && strcmp(mode, "server")) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"mode must be server, agent, cowork or design\"}");
        return;
    }

    engine_cfg cfg = ENGINE_DEFAULTS;
    cfg.port = engine_port_default();   /* the page never names a port */
    int bad = 0;
    parse_cfg(body, &cfg, &bad);
    if (bad) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"parameters out of range\"}");
        return;
    }

    remote_start_cfg remote = {0};
    char remote_err[256] = "";
    if (!parse_remote_start(body, want_agent || want_cowork || want_design, &remote, remote_err, sizeof remote_err)) {
        char out[512], esc[384];
        json_escape_into(esc, sizeof esc, remote_err, strlen(remote_err));
        snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\"}", esc);
        send_json(fd, "400 Bad Request", out);
        return;
    }

    char workdir[1024] = "";
    json_get_string(body, "workdir", workdir, sizeof workdir);
    int force = json_get_bool(body, "force");
    int requested_mode = want_agent ? ENGINE_AGENT :
                         want_cowork ? ENGINE_COWORK :
                         want_design ? ENGINE_DESIGN : ENGINE_SERVER;
    if (launch_workdir_missing(requested_mode, workdir)) {
        char wd_esc[2200], mode_esc[32], out[2600];
        json_escape_into(wd_esc, sizeof wd_esc, workdir, strlen(workdir));
        json_escape_into(mode_esc, sizeof mode_esc, mode, strlen(mode));
        snprintf(out, sizeof out,
                 "{\"ok\":false,\"code\":\"workdir_missing\",\"mode\":\"%s\","
                 "\"workdir\":\"%s\",\"error\":\"workdir not found: %s\"}",
                 mode_esc, wd_esc, wd_esc);
        send_json(fd, "400 Bad Request", out);
        return;
    }
    /* Preflight owns private values. A rejected request must not change the
     * running model, credentials, style, or task list. This owner is serial;
     * publication below is bounded and happens only after validation. */
    char ds[64], skill[64], variant[16], model_override[1024];
    cstr_copy(ds, sizeof ds, g_design_system);
    cstr_copy(skill, sizeof skill, g_skill);
    cstr_copy(variant, sizeof variant, g_variant);
    cstr_copy(model_override, sizeof model_override, g_model_override);
    if (json_get_string(body, "designSystem", ds, sizeof ds) && !strcmp(ds, "none")) ds[0] = '\0';
    if (ds[0] && !dstudio_design_system_supported(ds)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"code\":\"invalid_design_system\",\"error\":\"That design system is no longer available. Choose a style in the Design gallery.\"}");
        return;
    }
    if (want_design && ds[0] && !design_system_pack_available(ds)) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"design_system_incomplete\",\"error\":\"The selected style has missing or unreadable files. Reinstall DStudio's bundled design systems or choose another style.\"}");
        return;
    }
    /* pi and opencode replace the native Agent runtime only; their model is
     * the same selection (llama.cpp, ds4 or a remote endpoint). */
    char harness[16] = "";
    if (json_get_string(body, "harness", harness, sizeof harness) && !strcmp(harness, "native")) harness[0] = '\0';
    if (harness[0] && !harness_name_valid(harness)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"code\":\"invalid_harness\",\"error\":\"harness must be native, pi or opencode\"}");
        return;
    }
    if (harness[0] && !want_agent) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"code\":\"unsupported_harness_mode\",\"error\":\"pi and opencode run in Agent mode; Cowork and Design use DStudio's own runtimes\"}");
        return;
    }
    char requested_skill[64] = {0};
    if (json_get_string(body, "skill", requested_skill, sizeof requested_skill)) {
        if (!requested_skill[0] || !strcmp(requested_skill, "none")) skill[0] = '\0';
        else if (skill_id_ok(requested_skill)) cstr_copy(skill, sizeof skill, requested_skill);
    }
    /* A variant selection clears the explicit GGUF, but only at publication. */
    const int has_variant = json_get_string(body, "variant", variant, sizeof variant);
    if (!strcmp(variant, "flash") || !strcmp(variant, "pro")) {
        if (has_variant) model_override[0] = '\0';
    } else {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"variant must be flash or pro\"}");
        return;
    }
    /* Explicit GGUF pick (path relative to the ds4 dir) wins over the variant. */
    char gguf[1024] = {0};
    const int has_explicit_gguf = json_get_string(body, "gguf", gguf, sizeof gguf) && gguf[0];
    if (has_explicit_gguf && !model_file_is_supported(gguf)) {
        send_json(fd, "400 Bad Request",
                  "{\"ok\":false,\"code\":\"unsupported_model\",\"error\":\"Choose a supported chat model GGUF; engine support files cannot be loaded directly\"}");
        return;
    }
    const int explicit_gguf = has_explicit_gguf &&
        !strstr(gguf, "..") && model_rel_present(gguf);
    if (has_explicit_gguf && !explicit_gguf) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"code\":\"model_unavailable\",\"error\":\"The selected model file is missing or its path is invalid. Select an installed model.\"}");
        return;
    }
    if (explicit_gguf) snprintf(model_override, sizeof model_override, "%s", gguf);

    const int requested_ctx = cfg.ctx;
    const int requested_dspark = json_get_bool(body, "dspark");
    int dspark_enabled = requested_dspark;
    const int allow_over_budget_dspark = json_get_bool(body, "allowOverBudgetDspark");
    char config_note[384] = "";
    unsigned long long dspark_required = 0, metal_budget = 0;
    const int remote_engine = remote.base_url[0] && (want_agent || want_cowork || want_design);
    const char *selected_model = model_override[0] ? model_override : variant_rel(variant);
    if (!remote_engine && resident_ready() && !strcmp(g_resident.spec.directory, g_ds4_dir) &&
        !strcmp(g_resident.spec.model, selected_model)) {
        /* Mode changes reuse an owned server. The UI does not specify its
         * private endpoint/cache settings; omission must not reset those to
         * defaults and unload valid weights. Explicit values still win, and
         * the normal preparation identity checks still decide actual reuse. */
        long value;
        if (!json_get_int(body, "port", 1024, 65535, &value)) cfg.port = g_resident.spec.cfg.port;
        if (!json_get_int(body, "kvSpaceMb", 256, 262144, &value)) cfg.kv_space_mb = g_resident.spec.cfg.kv_space_mb;
        if (!json_get_int(body, "kvMinTokens", 1, 100000, &value)) cfg.kv_min_tok = g_resident.spec.cfg.kv_min_tok;
    }
    if (!remote_engine && model_file_is_resident(selected_model) && json_get_bool(body, "metalHotlistSeed")) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"unsupported_hotlist\",\"error\":\"The expert hotlist is a DS4 engine feature; llama.cpp models do not use it\"}");
        return;
    }
    if (!normalize_flash_memory_request(&cfg, remote_engine, selected_model, &dspark_enabled, allow_over_budget_dspark,
                                       config_note, sizeof config_note,
                                       &dspark_required, &metal_budget)) {
        char note_esc[768], out[1280];
        json_escape_into(note_esc, sizeof note_esc, config_note, strlen(config_note));
        snprintf(out, sizeof out,
                 "{\"ok\":false,\"code\":\"dspark_memory_confirmation\","
                 "\"confirmationRequired\":true,\"requiredBytes\":%llu,\"budgetBytes\":%llu,"
                 "\"error\":\"%s\"}",
                 dspark_required, metal_budget, note_esc);
        send_json(fd, "409 Conflict", out);
        return;
    }
    const int config_adjusted = cfg.ctx != requested_ctx || dspark_enabled != requested_dspark;

    char capability_err[256] = "";
    const char *capability_code = native_launch_preflight(&cfg, requested_mode, selected_model,
        remote_engine, dspark_enabled, capability_err, sizeof capability_err);
    if (capability_code) {
        char esc[520], out[720];
        json_escape_into(esc, sizeof esc, capability_err, strlen(capability_err));
        snprintf(out, sizeof out,
                 "{\"ok\":false,\"code\":\"%s\",\"error\":\"%s\"}", capability_code, esc);
        send_json(fd, "409 Conflict", out);
        return;
    }

    launch_request candidate = {0};
    char request_id[128] = "";
    json_get_string(body, "launchRequestId", request_id, sizeof request_id);
    if (strlen(request_id) >= sizeof candidate.request_id ||
        strspn(request_id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != strlen(request_id)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"Invalid launch request identity\"}"); return;
    }
    cstr_copy(candidate.request_id, sizeof candidate.request_id, request_id);
    candidate.cfg = cfg; candidate.remote = remote; candidate.mode = requested_mode;
    candidate.force = force; candidate.dspark = dspark_enabled; candidate.adjusted = config_adjusted;
    candidate.hotlist = json_get_bool(body, "metalHotlistSeed");
    cstr_copy(candidate.variant, sizeof candidate.variant, variant);
    cstr_copy(candidate.model, sizeof candidate.model, selected_model);
    cstr_copy(candidate.skill, sizeof candidate.skill, skill);
    cstr_copy(candidate.harness, sizeof candidate.harness, harness);
    cstr_copy(candidate.design_system, sizeof candidate.design_system, ds);
    cstr_copy(candidate.workdir, sizeof candidate.workdir, workdir);
    cstr_copy(candidate.engine_dir, sizeof candidate.engine_dir, g_ds4_dir);
    cstr_copy(candidate.assets_dir, sizeof candidate.assets_dir, g_web_dir);
    cstr_copy(candidate.note, sizeof candidate.note, config_note);
    launch_begin(fd, &candidate, 0);
}

static void launch_commit(launch_job *j) {
    const launch_request *r = &j->request;
    if (j->resident && !resident_same_launch(j->resident)) {
        task_mark_failed(j->task_id, "llama.cpp readiness changed before publication", "owned runtime mismatch");
        launch_result_error(j, "launch_stale", "The llama.cpp model server is no longer ready"); return;
    }
    const int fd = j->client, requested_mode = r->mode, force = r->force;
    const int want_agent = r->mode == ENGINE_AGENT, want_cowork = r->mode == ENGINE_COWORK;
    const int want_design = r->mode == ENGINE_DESIGN, remote_engine = r->remote.base_url[0] != 0;
    const int dspark_enabled = r->dspark, config_adjusted = r->adjusted;
    const char *workdir = r->workdir, *variant = r->variant;
    const char *model_override = r->model, *skill = r->skill, *ds = r->design_system, *config_note = r->note;
    const remote_start_cfg remote = r->remote;
    engine_cfg cfg = r->cfg;
    cstr_copy(g_variant, sizeof g_variant, variant);
    cstr_copy(g_model_override, sizeof g_model_override, model_override);
    cstr_copy(g_skill, sizeof g_skill, skill);
    cstr_copy(g_harness, sizeof g_harness, r->harness);
    cstr_copy(g_design_system, sizeof g_design_system, ds);
    cstr_copy(g_remote_base_url, sizeof g_remote_base_url, remote.base_url);
    cstr_copy(g_remote_model, sizeof g_remote_model, remote.model);
    cstr_copy(g_remote_api_key, sizeof g_remote_api_key, remote.api_key);
    g_dspark_enabled = dspark_enabled;
    g_metal_hotlist_seed = r->hotlist;
    unsigned long long task_id = j->task_id;

    if (j->resident) {
        /* The guard-owned server reported exactly the admitted model, build
         * and configuration before this publication. Never use DS4's
         * foreign-port or instance-lock attach path for the llama.cpp server. */
        g_cfg = cfg; g_resident.spec.cfg = cfg; g_mode = ENGINE_SERVER;
        g_external_server = 0;
        g_workdir[0] = '\0'; g_engine_err[0] = '\0'; g_last_engine_line[0] = '\0';
        g_ssd_streaming_effective = 0;
        cstr_copy(g_ssd_streaming_reason, sizeof g_ssd_streaming_reason, resident_memory_note(g_resident.spec.model));
        char ready[96]; snprintf(ready, sizeof ready, "%s ready (%s)", resident_model_label(g_resident.spec.model),
                                 model_file_is_mlx(g_resident.spec.model) ? "MLX" : "llama.cpp");
        g_ready = 1; set_stage(ready, 100);
        resident_bind_frontend(0);
        if (requested_mode == ENGINE_SERVER) {
            dstudio_task *task = task_find(task_id);
            if (task) task->pid = (int)g_resident.pid;
            task_mark_completed(task_id, j->resident_started ? "llama.cpp model server is ready" : "Reusing the same llama.cpp model server");
            char out[256];
            snprintf(out, sizeof out, "{\"ok\":true,\"taskId\":%llu,\"mode\":\"server\",\"ctx\":%d,\"residentPid\":%d,\"reused\":%s}",
                task_id, cfg.ctx, (int)g_resident.pid, j->resident_started ? "false" : "true");
            send_json(fd, "200 OK", out);
            return;
        }
    }

    /* After stopping our own child, anything still on the engine port is an
     * EXTERNAL ds4-server (started outside the launcher). The instance-lock
     * forbids two large processes, so we cannot start agent/design (and a
     * server start would collide too). Without `force` we report a structured
     * error so the UI can offer "kill it & restart"; with `force` we free the
     * port first. REMOTE agent/design never touch the local engine or its
     * lock (spawn_agent/spawn_design already skip their own port checks when
     * remote) — blocking them on an unrelated local server was a bug. */
    if (!remote_engine && !j->resident && port_listening(engine_port_default())) {
        if (requested_mode == ENGINE_SERVER && ds4_server_compatible(engine_port_default())) {
            reuse_external_ds4(&cfg, 1, 0);
            dstudio_task *t = task_find(task_id);
            if (t) t->pid = 0;
            task_mark_completed(task_id, "attached to existing compatible DS4 engine");
            char out[192];
            snprintf(out, sizeof out,
                     "{\"ok\":true,\"taskId\":%llu,\"mode\":\"server\",\"shared\":true}", task_id);
            send_json(fd, "200 OK", out);
            return;
        }
        if (!force) {
            task_mark_failed(task_id, "external ds4-server is holding the engine port", "port busy");
            char out[384];
            snprintf(out, sizeof out,
                "{\"ok\":false,\"taskId\":%llu,\"code\":\"external_server\",\"port\":%d,"
                "\"error\":\"a ds4-server is running outside the launcher (port %d). "
                "Stop it to free the instance-lock, or let the launcher restart it.\"}",
                task_id, engine_port_default(), engine_port_default());
            send_json(fd, "409 Conflict", out);
            return;
        }
        if (port_listening(engine_port_default())) {
            task_mark_failed(task_id, "could not free the engine port", "external ds4-server still listening");
            char out[180];
            snprintf(out, sizeof out,
                "{\"ok\":false,\"taskId\":%llu,\"error\":\"could not free the engine port — stop the external ds4-server manually\"}",
                task_id);
            send_json(fd, "409 Conflict", out);
            return;
        }
        g_external_server = 0;
    }

    if (!j->resident && requested_mode == ENGINE_SERVER && !port_listening(cfg.port)) {
        pid_t owner = ds4_instance_lock_owner();
        if (owner != 0) {
            reuse_external_ds4(&cfg, 0, owner);
            dstudio_task *t = task_find(task_id);
            if (t) t->pid = owner > 0 ? (int)owner : 0;
            g_active_launch_task = task_id;
            g_active_launch_mode = ENGINE_SERVER;
            task_mark_working(task_id, "waiting to attach to existing DS4 engine");
            char out[224];
            snprintf(out, sizeof out,
                     "{\"ok\":true,\"taskId\":%llu,\"mode\":\"server\",\"shared\":true,\"waiting\":true}", task_id);
            send_json(fd, "200 OK", out);
            return;
        }
    }

    char err[256] = "";
    int ok = want_agent ? spawn_agent_prepared(&cfg, workdir, 0, err, sizeof err, &j->prepared)
           : want_cowork ? spawn_agent_prepared(&cfg, workdir, 1, err, sizeof err, &j->prepared)
           : want_design ? spawn_design_prepared(&cfg, workdir, err, sizeof err, &j->prepared)
                         : spawn_server_prepared(&cfg, err, sizeof err, &j->prepared);
    if (!ok) {
        task_mark_failed(task_id, err[0] ? err : "engine spawn failed", err);
        char out[640], esc[520];
        json_escape_into(esc, sizeof esc, err, strlen(err));
        snprintf(out, sizeof out, "{\"ok\":false,\"taskId\":%llu,\"error\":\"%s\"}", task_id, esc);
        send_json(fd, "409 Conflict", out);
        return;
    }
    dstudio_task *t = task_find(task_id);
    if (t) t->pid = (int)g_child;
    g_active_launch_task = task_id;
    g_active_launch_mode = g_mode;
    task_mark_working(task_id, "engine process started; waiting for ready");
    if (g_ready) maybe_complete_launch_task(g_mode);
    char note_esc[768], out[1200];
    json_escape_into(note_esc, sizeof note_esc, config_note, strlen(config_note));
    snprintf(out, sizeof out,
             "{\"ok\":true,\"taskId\":%llu,\"mode\":\"%s\",\"ctx\":%d,\"dspark\":%s,"
             "\"adjusted\":%s,\"warning\":\"%s\",\"residentPid\":%d,\"reused\":%s}",
             task_id, mode_name(g_mode), cfg.ctx, g_dspark_enabled ? "true" : "false",
             config_adjusted ? "true" : "false", note_esc,
             j->resident ? (int)g_resident.pid : 0, j->resident && !j->resident_started ? "true" : "false");
    send_json(fd, "200 OK", out);
}

static int cancel_external_launch(unsigned long long id) {
    dstudio_task *task = task_find(id);
    if (!id || g_active_launch_task != id || !g_external_server ||
        g_mode != ENGINE_SERVER || g_ready || g_child > 0 || resident_running() || g_launch ||
        !task || strcmp(task->kind, "launch") || task_status_terminal(task->status)) return 0;
    /* Only the launcher wait is ours. Retire that exact task before detaching;
     * never signal the shared engine, including a replaced/unavailable owner. */
    task_mark_canceled(id, "Waiting for the shared engine canceled by the user");
    g_active_launch_task = 0; g_active_launch_mode = ENGINE_NONE;
    g_external_server = 0; g_mode = ENGINE_NONE; g_ready = 0;
    set_stage("Launch canceled", 0);
    return 1;
}

static void api_stop(int fd) {
    reap_child();
    resident_tick();
    int pending = launch_preparation_busy();
    if (pending) launch_cancel("Engine launch stopped by the user");
    if (cancel_external_launch(g_active_launch_task)) {
        send_json(fd, "200 OK", "{\"ok\":true,\"canceled\":true}"); return;
    }
    if (g_child <= 0 && !resident_running() && !pending) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"no engine started by DStudio\"}");
        return;
    }
    request_child_stop();
    resident_request_stop("Stopped by the user");
    send_json(fd, "200 OK", "{\"ok\":true,\"stopping\":true}");
}

static void api_launch_cancel(int fd, const char *body) {
    long id = 0;
    if (json_get_int(body, "taskId", 1, LONG_MAX, &id) <= 0) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"A launch taskId is required\"}"); return;
    }
    if (!g_launch || g_launch->task_id != (unsigned long long)id) {
        dstudio_task *task = task_find((unsigned long long)id);
        if (cancel_external_launch((unsigned long long)id)) {
            send_json(fd, "200 OK", "{\"ok\":true,\"canceled\":true}"); return;
        }
        if (g_active_launch_task == (unsigned long long)id && g_child > 0 && task &&
            !strcmp(task->kind, "launch") && task->pid == (int)g_child && !task_status_terminal(task->status)) {
            request_child_stop();
            send_json(fd, "200 OK", "{\"ok\":true,\"canceled\":true}"); return;
        }
        if (task && !strcmp(task->kind, "launch") && !strcmp(task->status, "canceled")) {
            send_json(fd, "200 OK", "{\"ok\":true,\"canceled\":true}"); return;
        }
        send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"launch_changed\",\"error\":\"That launch is no longer pending\"}"); return;
    }
    launch_cancel("Launch preparation canceled by the user");
    send_json(fd, "200 OK", "{\"ok\":true,\"canceled\":true}");
}

static void api_agent_send_state_error(int fd, const char *status, const char *msg,
                                       unsigned long long task_id) {
    char msg_esc[512], err_esc[512], line_esc[512], out[1600];
    json_escape_into(msg_esc, sizeof msg_esc, msg ? msg : "agent/design send failed", strlen(msg ? msg : "agent/design send failed"));
    json_escape_into(err_esc, sizeof err_esc, g_engine_err, strlen(g_engine_err));
    json_escape_into(line_esc, sizeof line_esc, g_last_engine_line, strlen(g_last_engine_line));
    snprintf(out, sizeof out,
        "{\"ok\":false,\"taskId\":%llu,\"error\":\"%s\",\"mode\":\"%s\",\"running\":%s,\"ready\":%s,"
        "\"agentWorking\":%s,\"agentSessionWorking\":%s,\"engineError\":\"%s\",\"engineLine\":\"%s\"}",
        task_id, msg_esc, mode_name(g_mode), g_child > 0 ? "true" : "false", g_ready ? "true" : "false",
        g_agent_working ? "true" : "false", g_agent_session_working ? "true" : "false",
        err_esc, line_esc);
    send_json(fd, status, out);
}

static int display_prompt_is_guided_analysis(const char *display) {
    const unsigned char *p = (const unsigned char *)(display ? display : "");
    while (*p && isspace(*p)) p++;
    if (p[0] != '/') return 0;
    if (tolower(p[1]) == 'g' && tolower(p[2]) == 's' && tolower(p[3]) == 'a')
        return p[4] == '\0' || isspace(p[4]);
    if (tolower(p[1]) == 'r' && tolower(p[2]) == 's' && tolower(p[3]) == 'a')
        return p[4] == '\0' || isspace(p[4]);
    return 0;
}

static const char *agent_turn_think_preflight(char *err, size_t errsz) {
    engine_cfg candidate = g_cfg;
    return native_think_context_preflight(&candidate, g_mode, current_model_rel(),
                                          g_remote_base_url[0] != '\0', err, errsz);
}

/* Native and graph turns preserve user-selected control frames in the prompt.
 * Never promote guided analysis to Max; callers revalidate before admission. */
static int agent_write_turn(const char *prompt) {
    return fd_write_all(g_in_fd, prompt, strlen(prompt)) && fd_write_all(g_in_fd, "\n", 1);
}

static int dtg_agent_submit_for_graph(const char *title, const char *prompt,
                                      const char *display_prompt,
                                      unsigned long long *task_id,
                                      size_t *transcript_from,
                                      char *err, size_t errsz) {
    if (task_id) *task_id = 0;
    if (transcript_from) *transcript_from = g_alen;
    if (!prompt || !prompt[0]) { snprintf(err, errsz, "agent.prompt text is empty"); return 0; }
    if (g_mode != ENGINE_AGENT || g_in_fd < 0 || g_child <= 0 || !g_ready) {
        snprintf(err, errsz, "Agent runtime must be running and ready before graph start"); return 0;
    }
    if (g_interrupt_pending || g_agent_working || g_agent_session_working) {
        snprintf(err, errsz, "Agent runtime is busy"); return 0;
    }
    /* A queued/recovered graph may now target a different runtime context.
     * Revalidate its original request on every attempt, not just HTTP create. */
    if (agent_turn_think_preflight(err, errsz)) return 0;
    unsigned long long operation = task_begin("task-graph-agent",
        title && title[0] ? title : "Task Graph Agent turn", "task-graph",
        ENGINE_AGENT, g_workdir, (int)g_child, 1);
    if (!agent_write_turn(prompt)) {
        snprintf(err, errsz, "write to Agent failed: %s", strerror(errno));
        task_mark_failed(operation, "write to Agent failed", err);
        return 0;
    }
    if (display_prompt) {
        size_t display_len = strlen(display_prompt);
        agent_buf_append("\x01" "USER\x02", 6);
        agent_buf_append(display_prompt, display_len);
        agent_buf_append("\x01" "ENDUSER\x02\n", 10);
    }
    g_active_turn_task = operation;
    g_active_turn_compacting = 0;
    task_mark_working(operation, "Task Graph prompt written; waiting for Agent completion marker");
    g_agent_working = 1;
    g_agent_session_working = 0;
    if (task_id) *task_id = operation;
    return 1;
}

static void api_agent_send(int fd, const char *body) {
    reap_child();
    static char prompt[BODY_MAX];
    if (!json_get_string(body, "prompt", prompt, sizeof prompt) || !prompt[0]) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"prompt missing\"}");
        return;
    }
    static char display[BODY_MAX];
    if (!json_get_string(body, "displayPrompt", display, sizeof display) || !display[0]) {
        snprintf(display, sizeof display, "%s", prompt);
    }
    char orchestration[32] = "auto";
    (void)json_get_string(body, "orchestration", orchestration, sizeof orchestration);
    if (g_request_lan_cowork) {
        /* A paired LAN device sends prompts only: the runtime would treat a
         * leading "/" as a session command (list/switch/delete the host's saved
         * sessions) and \x1e as a control frame; goals stay on the host too. */
        const char *first = prompt;
        while (*first == ' ' || *first == '\t' || *first == '\r' || *first == '\n') first++;
        if (*first == '/' || strchr(prompt, '\x1e') || strchr(display, '\x1e') || strcmp(orchestration, "auto")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"code\":\"host_only\",\"error\":\"A shared device sends prompts only; commands and goals stay on the host.\"}");
            return;
        }
    }
    size_t display_len = strlen(display);
    const char *kind = task_kind_for_mode(g_mode);
    const char *target = mode_name(g_mode);
    const char *turn_title = g_mode == ENGINE_DESIGN ? "Design turn" :
                             g_mode == ENGINE_COWORK ? "Cowork turn" : "Agent turn";
    if (!MODE_IS_PIPED(g_mode) || g_in_fd < 0 || g_child <= 0) {
        /* A genuinely inactive runtime is a terminal, diagnosable failure, so
         * retain it in the task log.  Loading/interrupt hand-offs below are
         * transient and deliberately do not create failed phantom turns. */
        unsigned long long task_id = task_begin(kind, turn_title,
                                                target, g_mode, g_workdir,
                                                g_child > 0 ? (int)g_child : 0, 1);
        task_mark_failed(task_id, "agent/design runtime is not active",
                         g_engine_err[0] ? g_engine_err : "runtime is not active");
        api_agent_send_state_error(fd, "409 Conflict", "agent/design runtime is not active", task_id);
        return;
    }
    if (g_interrupt_pending) {
        /* This is a transient hand-off, not a model turn.  Do not create a
         * zero-duration failed task; the UI waits for WAITING and retries the
         * exact prompt once the previous SIGINT has settled. */
        api_agent_send_state_error(fd, "409 Conflict", "agent/design interrupt is still settling", 0);
        return;
    }
    if (!g_ready) {
        api_agent_send_state_error(fd, "409 Conflict", "agent/design runtime is still loading", 0);
        return;
    }
    if (g_agent_working) {
        /* A background session command can briefly own the pipe after a turn.
         * Reject the prompt as a retryable hand-off instead of queueing it
         * behind /list and letting the first WAITING marker end the wrong turn. */
        const char *msg = g_agent_session_working
            ? "agent/design session command is still settling"
            : "agent/design turn is still running";
        api_agent_send_state_error(fd, "409 Conflict", msg, 0);
        return;
    }
    if (dtg_agent_turn_owned()) {
        api_agent_send_state_error(fd, "409 Conflict", "a Task Graph owns the Agent turn lease", 0);
        return;
    }
    char think_error[256] = "";
    const char *think_code = agent_turn_think_preflight(think_error, sizeof think_error);
    if (think_code) {
        char escaped[768], out[1024];
        json_escape_into(escaped, sizeof escaped, think_error, strlen(think_error));
        snprintf(out, sizeof out, "{\"ok\":false,\"taskId\":0,\"code\":\"%s\",\"error\":\"%s\"}", think_code, escaped);
        send_json(fd, "409 Conflict", out); return;
    }
    if (!strcmp(orchestration, "goal")) {
        if (g_mode != ENGINE_AGENT) { dtg_api_error(fd,"409 Conflict","Goals require Agent mode"); return; }
        api_goal_send(fd, body, prompt, display); return;
    }
    if (g_mode == ENGINE_AGENT && strcmp(orchestration, "native") &&
        !dtg_text_contains_ci(prompt, "PLAN MODE")) {
        const char *route_reason = NULL;
        int route = dtg_agent_auto_route(display, &route_reason);
        if (!strcmp(orchestration, "task-graph") && route == DTG_AUTO_DIRECT) {
            route = DTG_AUTO_READ_ONLY;
            route_reason = "explicit automatic graph request";
        }
        if (route != DTG_AUTO_DIRECT) {
            if (strlen(prompt) > DTG_ACTION_TEXT_MAX - 1024 ||
                strlen(display) > DTG_ACTION_TEXT_MAX) {
                dtg_api_error(fd, "413 Content Too Large",
                              "automatic Agent request exceeds the bounded graph action size");
                return;
            }
            api_dtg_agent_auto_send(fd, prompt, display, route, route_reason);
            return;
        }
    }
    unsigned long long task_id = task_begin(kind, turn_title,
                                            target, g_mode, g_workdir, (int)g_child, 1);
    size_t from = g_alen;
    /* send on the agent's stdin + newline as turn terminator */
    if (!agent_write_turn(prompt)) {
        snprintf(g_engine_err, sizeof g_engine_err, "write to agent/design failed: %s", strerror(errno));
        task_mark_failed(task_id, "write to agent/design failed", g_engine_err);
        api_agent_send_state_error(fd, "500 Internal Server Error", "write to agent/design failed", task_id);
        return;
    }
    /* Echo of the prompt into the transcript, marked, so the UI shows it right
     * away. The literals are SPLIT because \x is greedy on hex: "\x01E" would be
     * read as 0x1E. "\x01" "USER" keeps 0x01 separate from 'U'/'E'. */
    agent_buf_append("\x01" "USER\x02", 6);
    agent_buf_append(display, display_len);
    agent_buf_append("\x01" "ENDUSER\x02\n", 10);
    g_active_turn_task = task_id;
    g_active_turn_compacting = 0;
    task_mark_working(task_id, "prompt written; waiting for agent/design completion marker");
    g_agent_working = 1;
    g_agent_session_working = 0;
    g_ready = 1;
    char out[128];
    snprintf(out, sizeof out, "{\"ok\":true,\"taskId\":%llu,\"from\":%zu,\"at\":%zu}", task_id, from, g_alen);
    send_json(fd, "200 OK", out);
}

/* POST /api/agent/interrupt — abort the current agent/design turn (the UI
 * deleted the conversation that owns the live generation). Sends SIGINT to the
 * piped child; the non-interactive loop catches it (jsonl patch) and returns the
 * worker to idle WITHOUT killing the engine, so the next prompt still works. */
static void api_agent_interrupt(int fd, const char *body) {
    if (!MODE_IS_PIPED(g_mode) || g_child <= 0) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"agent not active\"}");
        return;
    }
    /* A SIGINT is only safe when a turn is actually running: during model
     * load the jsonl SIGINT handler is not installed yet, and ds4-design
     * never installs one while idle — the signal would kill the freshly
     * spawned engine outright ("engine stopped (signal 2)" right after a
     * mode switch). With no active turn there is nothing to interrupt:
     * acknowledge and clear any stale turn task without signaling. */
    if (!g_ready || !g_agent_working) {
        if (g_active_turn_task) {
            task_mark_canceled(g_active_turn_task, "turn already idle at interrupt");
            g_active_turn_task = 0;
        }
        send_json(fd, "200 OK", "{\"ok\":true,\"taskId\":0,\"status\":\"idle\"}");
        return;
    }
    char reason[256] = {0};
    char status[32] = {0};
    if (body && *body) {
        json_get_string(body, "reason", reason, sizeof reason);
        json_get_string(body, "status", status, sizeof status);
    }
    const char *msg = reason[0] ? reason : "agent/design turn interrupted by user";
    if (dtg_agent_turn_owned() && g_dtg_agent_owner_rt) {
        unsigned long long task_id = g_dtg_agent_owner_node
            ? g_dtg_agent_owner_node->operation_task_id : g_active_turn_task;
        char graph_err[512] = "";
        if (!dtg_scheduler_cancel(g_dtg_agent_owner_rt, graph_err, sizeof graph_err)) {
            dtg_api_error(fd, "422 Unprocessable Entity", graph_err);
            return;
        }
        g_active_turn_task = 0;
        g_active_turn_compacting = 0;
        char out[192];
        snprintf(out, sizeof out,
                 "{\"ok\":true,\"taskId\":%llu,\"status\":\"canceled\"}", task_id);
        send_json(fd, "200 OK", out);
        return;
    }
    interrupt_piped_runtime();
    g_interrupt_pending = 1;
    unsigned long long task_id = g_active_turn_task;
    const char *applied_status = "canceled";
    if (g_active_turn_task) {
        if (!strcmp(status, "completed")) {
            applied_status = "completed";
            task_mark_completed(g_active_turn_task, msg);
        } else if (!strcmp(status, "incomplete")) {
            applied_status = "incomplete";
            task_mark_incomplete(g_active_turn_task, msg, msg);
        } else {
            task_mark_canceled(g_active_turn_task, msg);
        }
        g_active_turn_task = 0;
    }
    g_active_turn_compacting = 0;
    g_agent_working = 1; /* WAITING or child exit will clear this; do not accept another prompt mid-SIGINT */
    char status_esc[96];
    json_escape_into(status_esc, sizeof status_esc, applied_status, strlen(applied_status));
    char out[192];
    snprintf(out, sizeof out, "{\"ok\":true,\"taskId\":%llu,\"status\":\"%s\"}", task_id, status_esc);
    send_json(fd, "200 OK", out);
}

/* Engine session commands (agent AND design): routes {action, sha?} as a
 * slash command ("/save", "/list", "/switch <sha>", "/del <sha>", "/new")
 * onto the child's stdin, like api_agent_send. Both pipe children dispatch
 * slash commands (jsonl patch v3); the response (design: sessions event,
 * agent: plain status line) comes back on the /api/agent/poll stream. Used
 * e.g. to delete the KV session when its conversation is deleted in the UI. */
static void api_design_session(int fd, const char *body) {
    if (!MODE_IS_PIPED(g_mode) || g_in_fd < 0) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"agent/cowork/design not active\"}");
        return;
    }
    if (!g_ready) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"engine still loading\"}");
        return;
    }
    if (g_agent_working) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"agent is busy\"}");
        return;
    }
    char action[24] = {0};
    if (!json_get_string(body, "action", action, sizeof action) || !action[0]) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"action missing\"}");
        return;
    }
    /* optional sha: sanitized to hex only (max 40) so it cannot inject
     * newlines/spaces and therefore a second command on the pipe. */
    char sha_raw[96] = {0}, sha[41] = {0};
    json_get_string(body, "sha", sha_raw, sizeof sha_raw);
    size_t sn = 0;
    for (size_t i = 0; sha_raw[i] && sn < sizeof(sha) - 1; i++) {
        char c = sha_raw[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
            sha[sn++] = c;
    }
    sha[sn] = '\0';

    char cmd[80];
    if (!strcmp(action, "save"))        snprintf(cmd, sizeof cmd, "/save");
    else if (!strcmp(action, "list"))   snprintf(cmd, sizeof cmd, "/list");
    else if (!strcmp(action, "new"))    snprintf(cmd, sizeof cmd, "/new");
    else if (!strcmp(action, "switch")) {
        if (!sha[0]) { send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"sha missing\"}"); return; }
        snprintf(cmd, sizeof cmd, "/switch %s", sha);
    } else if (!strcmp(action, "del")) {
        if (!sha[0]) { send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"sha missing\"}"); return; }
        snprintf(cmd, sizeof cmd, "/del %s", sha);
    } else {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"unknown action\"}");
        return;
    }

    if (strcmp(action, "new") && !agent_disk_checkpoints_supported()) {
        send_json(fd, "409 Conflict",
            "{\"ok\":false,\"code\":\"unsupported_session_checkpoint\",\"error\":\"This runtime cannot save or restore sessions on a llama.cpp/MLX model yet. Your conversation is saved separately; live context is retained while the engine runs.\"}");
        return;
    }

    /* One atomic write (cmd + newline): two concurrent session requests must
     * not interleave their bytes on the pipe — "/list/list\n\n" is garbage. */
    char out[96];
    int olen = snprintf(out, sizeof out, "%s\n", cmd);
    if (olen < 0 || olen >= (int)sizeof out || write(g_in_fd, out, (size_t)olen) < 0) {
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"write to engine failed\"}");
        return;
    }
    /* The user deleted this conversation: its llama-server slot snapshot goes
     * with it, whether or not the runtime still finds a transcript to delete. */
    if (!strcmp(action, "del")) kvs_delete_session(g_mode, sha);
    /* Session commands may rebuild/prefill a large KV state. Keep send/session
     * callers serialized until the child announces its next WAITING marker. */
    g_agent_session_working = 1;
    g_agent_working = 1;
    send_json(fd, "200 OK", "{\"ok\":true}");
}

/* ==================== agent SSE stream ====================
 * Same payload as the poll, PUSHED: GET /api/agent/poll?since=N&stream=1
 * answers text/event-stream and the fd is adopted by this registry; the main
 * loop flushes new buffer data / working flips as they happen (the pipe wakes
 * poll() immediately → chat-like latency instead of the 500ms poll cadence).
 * A client that stalls or errors is dropped: the UI falls back to polling,
 * and the absolute offsets keep continuity either way. */
#define SSE_MAX 8
static int    g_sse_fd[SSE_MAX];
static size_t g_sse_since[SSE_MAX];
static int    g_sse_working[SSE_MAX];
static int    g_sse_n = 0;
static int    g_sse_tick = 0;
static int    g_sse_adopt = 0;   /* set when the current request fd moves here */

static void sse_drop(int i) {
    close(g_sse_fd[i]);
    g_sse_fd[i] = g_sse_fd[g_sse_n - 1];
    g_sse_since[i] = g_sse_since[g_sse_n - 1];
    g_sse_working[i] = g_sse_working[g_sse_n - 1];
    g_sse_n--;
}

static void sse_close_all(void) { while (g_sse_n) sse_drop(0); }

/* One event with the SAME JSON shape as the poll response. */
static int sse_send_chunk(int fd, size_t *since, int *last_working) {
    size_t from = *since;
    if (from < g_abase) from = g_abase;
    if (from > g_alen) from = g_alen;
    size_t avail = g_alen - from;
    size_t cap = avail * 6 + 512;
    char *out = malloc(cap + 16);
    if (!out) return -1;
    int hn = snprintf(out, cap,
        "data: {\"base\":%zu,\"len\":%zu,\"working\":%s,\"sessionWorking\":%s,\"ready\":%s,\"loadPct\":%d,\"text\":\"",
        g_abase, g_alen, g_agent_working ? "true" : "false",
        g_agent_session_working ? "true" : "false",
        g_ready ? "true" : "false", g_load_pct);
    size_t o = (size_t)hn;
    if (avail) o += json_escape_into(out + o, cap - o, g_abuf + (from - g_abase), avail);
    o += (size_t)snprintf(out + o, cap + 16 - o, "\"}\n\n");
    ssize_t w = write(fd, out, o);
    free(out);
    if (w != (ssize_t)o) return -1;  /* partial/EAGAIN/EPIPE: drop, the UI re-syncs */
    *since = g_alen;
    *last_working = g_agent_working;
    return 0;
}

/* Push pending data / state changes; periodic heartbeat detects dead peers. */
static void sse_flush(void) {
    int beat = (++g_sse_tick % 75) == 0;   /* ~15s with the 200ms loop tick */
    for (int i = 0; i < g_sse_n; ) {
        int dirty = g_sse_since[i] != g_alen ||
                    g_sse_working[i] != g_agent_working;
        if (dirty) {
            if (sse_send_chunk(g_sse_fd[i], &g_sse_since[i], &g_sse_working[i]) != 0) {
                sse_drop(i);
                continue;
            }
        } else if (beat) {
            if (write(g_sse_fd[i], ": ping\n\n", 8) != 8) { sse_drop(i); continue; }
        }
        i++;
    }
}

static void api_agent_poll(int fd, const char *path) {
    /* since= absolute offset requested by the client */
    size_t since = 0;
    const char *q = strstr(path, "since=");
    if (q) since = (size_t)strtoul(q + 6, NULL, 10);
    if (since < g_abase) since = g_abase;            /* the client was behind: realign */
    if (since > g_alen) since = g_alen;

    /* stream=1 → SSE: adopt the fd, the main loop will push from now on. */
    if (strstr(path, "stream=1")) {
        if (g_sse_n >= SSE_MAX) {
            send_json(fd, "503 Service Unavailable", "{\"ok\":false,\"error\":\"too many streams\"}");
            return;
        }
        const char *hdr = "HTTP/1.1 200 OK\r\n"
                          "Content-Type: text/event-stream\r\n"
                          "Cache-Control: no-cache\r\n"
                          "Connection: keep-alive\r\n\r\n";
        if (write(fd, hdr, strlen(hdr)) != (ssize_t)strlen(hdr)) return; /* closed by caller */
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        g_sse_fd[g_sse_n] = fd;
        g_sse_since[g_sse_n] = since;
        g_sse_working[g_sse_n] = -1;   /* force the initial snapshot event */
        g_sse_n++;
        sse_flush();
        g_sse_adopt = 1;
        return;
    }

    size_t avail = g_alen - since;
    /* JSON-escape the requested segment into a response buffer */
    size_t cap = avail * 6 + 512;
    char *out = malloc(cap);
    if (!out) { send_json(fd, "500 Internal Server Error", "{\"ok\":false}"); return; }
    int hn = snprintf(out, cap,
        "{\"base\":%zu,\"len\":%zu,\"working\":%s,\"sessionWorking\":%s,\"ready\":%s,\"loadPct\":%d,\"text\":\"",
        g_abase, g_alen, g_agent_working ? "true" : "false",
        g_agent_session_working ? "true" : "false",
        g_ready ? "true" : "false", g_load_pct);
    size_t o = (size_t)hn;
    if (avail) o += json_escape_into(out + o, cap - o, g_abuf + (since - g_abase), avail);
    o += (size_t)snprintf(out + o, cap - o, "\"}");
    send_response(fd, "200 OK", "application/json; charset=utf-8", out, o, 0);
    free(out);
}

/* ==================== design: project and workspace ==================== */

/* Top-level regular files already in the Design folder when the runtime
 * started (see api_design_clean). Owner: the HTTP loop; replaced on every
 * Design start; bounded to DESIGN_PREEXISTING_MAX names. */
#define DESIGN_PREEXISTING_MAX 4096
static char **g_design_preexisting = NULL;
static int g_design_preexisting_n = 0;
static int g_design_preexisting_overflow = 0;

static void design_snapshot_preexisting(const char *dir) {
    for (int i = 0; i < g_design_preexisting_n; i++) free(g_design_preexisting[i]);
    free(g_design_preexisting);
    g_design_preexisting = NULL;
    g_design_preexisting_n = 0;
    g_design_preexisting_overflow = 0;
    DIR *d = dir && dir[0] ? opendir(dir) : NULL;
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char p[2200];
        snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
        struct stat st;
        if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (g_design_preexisting_n >= DESIGN_PREEXISTING_MAX) { g_design_preexisting_overflow = 1; break; }
        char **grown = realloc(g_design_preexisting, (size_t)(g_design_preexisting_n + 1) * sizeof *grown);
        char *name = grown ? strdup(de->d_name) : NULL;
        if (!grown || !name) { if (grown) g_design_preexisting = grown; g_design_preexisting_overflow = 1; break; }
        g_design_preexisting = grown;
        g_design_preexisting[g_design_preexisting_n++] = name;
    }
    closedir(d);
}

static int design_preexisting(const char *name) {
    for (int i = 0; i < g_design_preexisting_n; i++)
        if (!strcmp(g_design_preexisting[i], name)) return 1;
    return 0;
}
/* The design workspace is a PROJECT DIR of free files:
 * the UI shows the list as tabs and renders the files in an iframe. serve acts
 * only as a sandboxed reader: relative paths validated, never free paths. */

/* Minimal dynamic buffer for responses whose length is not known in advance. */
typedef struct { char *ptr; size_t len; size_t cap; } design_buf_t;

static void dbuf_puts(design_buf_t *b, const char *s) {
    size_t n = strlen(s);
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char *np = realloc(b->ptr, cap);
        if (!np) return; /* truncated but valid response: better than a crash */
        b->ptr = np;
        b->cap = cap;
    }
    memcpy(b->ptr + b->len, s, n);
    b->len += n;
    b->ptr[b->len] = '\0';
}

/* Same validation as the ds4-design tool-layer: relative, no "..",
 * no absolutes, no control bytes or backslashes. */
static int design_rel_path_ok(const char *rel) {
    if (!rel || !rel[0] || rel[0] == '/' || rel[0] == '~') return 0;
    size_t len = strlen(rel);
    if (len > 512) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)rel[i];
        if (c < 0x20 || c == '\\') return 0;
    }
    const char *p = rel;
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t seglen = (size_t)(p - seg);
        if (seglen == 0 || (seglen == 1 && seg[0] == '.') ||
            (seglen == 2 && seg[0] == '.' && seg[1] == '.'))
            return 0;
        if (*p == '/') p++;
    }
    return 1;
}

/* Decode %XX of a query string value (the rest stays as is). */
static void url_decode_into(const char *src, size_t n, char *out, size_t outsz) {
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < outsz; i++) {
        if (src[i] == '%' && i + 2 < n && isxdigit((unsigned char)src[i+1]) &&
            isxdigit((unsigned char)src[i+2])) {
            char hx[3] = { src[i+1], src[i+2], 0 };
            out[o++] = (char)strtol(hx, NULL, 16);
            i += 2;
        } else {
            out[o++] = src[i];
        }
    }
    out[o] = '\0';
}

/* Recursive listing of the project files as JSON (depth and count
 * bounded: a design project dir holds dozens of files, not thousands). */
static void design_files_json(design_buf_t *b, const char *base, const char *rel,
                              int depth, int *count) {
    if (depth > 3 || *count > 200) return;
    char full[2048];
    snprintf(full, sizeof full, "%s%s%s", base, rel[0] ? "/" : "", rel);
    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && *count <= 200) {
        if (de->d_name[0] == '.') continue;
        char child_rel[1024];
        snprintf(child_rel, sizeof child_rel, "%s%s%s",
                 rel, rel[0] ? "/" : "", de->d_name);
        char child_full[2048];
        snprintf(child_full, sizeof child_full, "%s/%s", base, child_rel);
        struct stat st;
        if (lstat(child_full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            design_files_json(b, base, child_rel, depth + 1, count);
        } else if (S_ISREG(st.st_mode)) {
            char esc[2100];
            json_escape_into(esc, sizeof esc, child_rel, strlen(child_rel));
            char item[2400];
            snprintf(item, sizeof item, "%s{\"name\":\"%s\",\"size\":%lld,\"mtime\":%lld}",
                     *count ? "," : "", esc, (long long)st.st_size,
                     (long long)st.st_mtime);
            dbuf_puts(b, item);
            (*count)++;
        }
    }
    closedir(d);
}

static void api_design_files(int fd) {
    design_buf_t b = {0};
    char wd_esc[1100];
    json_escape_into(wd_esc, sizeof wd_esc, g_design_dir, strlen(g_design_dir));
    char head[1300];
    snprintf(head, sizeof head, "{\"ok\":true,\"workdir\":\"%s\",\"running\":%s,\"files\":[",
             wd_esc, g_mode == ENGINE_DESIGN && g_child > 0 ? "true" : "false");
    dbuf_puts(&b, head);
    int count = 0;
    if (g_design_dir[0]) design_files_json(&b, g_design_dir, "", 0, &count);
    dbuf_puts(&b, "]}");
    send_response(fd, "200 OK", "application/json; charset=utf-8",
                  b.ptr ? b.ptr : "{}", b.len, 0);
    free(b.ptr);
}

static long design_line_seq(const char *line) {
    const char *p = strstr(line, "\"seq\"");
    if (!p) return -1;
    p += 5;
    while (*p && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    if (!isdigit((unsigned char)*p)) return -1;
    return strtol(p, NULL, 10);
}

static char *read_small_file(const char *path, size_t max, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || (size_t)sz > max) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(buf); return NULL; }
    buf[got] = '\0';
    if (len_out) *len_out = got;
    return buf;
}

static void api_design_events(int fd, const char *path) {
    long since = 0;
    const char *q = strstr(path, "since=");
    if (q) since = strtol(q + 6, NULL, 10);
    design_buf_t b = {0};
    dbuf_puts(&b, "{\"ok\":true,\"events\":[");
    int count = 0;
    if (g_design_dir[0]) {
        char hist[2048];
        snprintf(hist, sizeof hist, "%s/.ds4-design/history.jsonl", g_design_dir);
        FILE *f = fopen(hist, "rb");
        if (f) {
            char line[65536];
            while (fgets(line, sizeof line, f)) {
                size_t n = strlen(line);
                if (!n || line[n - 1] != '\n') continue; /* ignore partial tail */
                long seq = design_line_seq(line);
                if (seq <= since) continue;
                line[n - 1] = '\0';
                if (count) dbuf_puts(&b, ",");
                dbuf_puts(&b, line);
                count++;
                if (count >= 500) break;
            }
            fclose(f);
        }
    }
    dbuf_puts(&b, "]}");
    send_response(fd, "200 OK", "application/json; charset=utf-8",
                  b.ptr ? b.ptr : "{\"ok\":true,\"events\":[]}", b.len, 0);
    free(b.ptr);
}

static void api_design_state(int fd) {
    if (!g_design_dir[0]) {
        send_json(fd, "200 OK", "{\"ok\":true,\"state\":{\"schema\":\"ds4.design.state.v1\",\"seq\":0,\"phase\":\"idle\",\"todos\":[],\"todosHaveInProgress\":false}}");
        return;
    }
    char path[2048];
    snprintf(path, sizeof path, "%s/.ds4-design/state.json", g_design_dir);
    size_t len = 0;
    char *state = read_small_file(path, 1024 * 1024, &len);
    if (!state) {
        send_json(fd, "200 OK", "{\"ok\":true,\"state\":{\"schema\":\"ds4.design.state.v1\",\"seq\":0,\"phase\":\"idle\",\"todos\":[],\"todosHaveInProgress\":false}}");
        return;
    }
    design_buf_t b = {0};
    dbuf_puts(&b, "{\"ok\":true,\"state\":");
    dbuf_puts(&b, state);
    dbuf_puts(&b, "}");
    send_response(fd, "200 OK", "application/json; charset=utf-8", b.ptr, b.len, 0);
    free(state);
    free(b.ptr);
}

static void api_design_artifacts(int fd) {
    design_buf_t b = {0};
    dbuf_puts(&b, "{\"ok\":true,\"artifacts\":[");
    int count = 0;
    if (g_design_dir[0]) {
        char dir[2048];
        snprintf(dir, sizeof dir, "%s/.ds4-design/artifacts", g_design_dir);
        DIR *d = opendir(dir);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL && count < 500) {
                if (de->d_name[0] == '.') continue;
                size_t nl = strlen(de->d_name);
                if (nl < 6 || strcmp(de->d_name + nl - 5, ".json")) continue;
                char file[12288];
                snprintf(file, sizeof file, "%s/%s", dir, de->d_name);
                size_t len = 0;
                char *m = read_small_file(file, 1024 * 1024, &len);
                if (!m) continue;
                if (count) dbuf_puts(&b, ",");
                dbuf_puts(&b, m);
                free(m);
                count++;
            }
            closedir(d);
        }
    }
    dbuf_puts(&b, "]}");
    send_response(fd, "200 OK", "application/json; charset=utf-8",
                  b.ptr ? b.ptr : "{\"ok\":true,\"artifacts\":[]}", b.len, 0);
    free(b.ptr);
}

static const char *design_content_type(const char *name);   /* defined below */

/* POST /api/fs/list {path} — directory browser for the working-dir picker:
 * lists the SUBDIRECTORIES of a path (no files, no dotdirs, no .app bundles
 * — on macOS they are directories, but never a working dir). Also returns
 * "entries" = visible content count (files + dirs), so the UI can require
 * an EMPTY folder for the design workspace. Path defaults to $HOME. Same
 * trust model as /api/start (which accepts any workdir). */
/* POST /api/fs/mkdir {path} — create a folder (for the picker's "New folder").
 * The parent must exist and be a readable dir; same trust model as fs/list. */
static void api_fs_mkdir(int fd, const char *body) {
    char path[1024] = {0};
    json_get_string(body, "path", path, sizeof path);
    if (!path[0] || strstr(path, "..")) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid path\"}");
        return;
    }
    /* parent must already exist (we only create the leaf) */
    char parent[1024];
    snprintf(parent, sizeof parent, "%s", path);
    char *sl = strrchr(parent, '/');
    if (sl && sl != parent) {
        *sl = '\0';
        struct stat ps;
        if (stat(parent, &ps) != 0 || !S_ISDIR(ps.st_mode)) {
            send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"parent folder not found\"}");
            return;
        }
    }
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        char out[160];
        snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"mkdir failed: %s\"}", strerror(errno));
        send_json(fd, "500 Internal Server Error", out);
        return;
    }
    char abs[DSTUDIO_PATH_MAX], esc[DSTUDIO_PATH_MAX * 2 + 1];
    if (!realpath(path, abs)) snprintf(abs, sizeof abs, "%s", path);
    json_escape_into(esc, sizeof esc, abs, strlen(abs));
    char out[DSTUDIO_PATH_MAX * 2 + 64];
    snprintf(out, sizeof out, "{\"ok\":true,\"path\":\"%s\"}", esc);
    send_json(fd, "200 OK", out);
}

#include "dstudio_agent_workspace.c"
#include "dstudio_setup.c"
#include "dstudio_laguna.c"
#include "dstudio_engine_install.c"
#include "dstudio_updates.c"

/* Point the launcher at a different DStudio checkout (where extension/ lives:
 * the design build + the jsonl patch). Verified: it must be a real folder that
 * contains src/harness/design/build-design.sh, else the change is refused. */
static void api_set_webdir(int fd, const char *body) {
    char path[1024] = {0};
    json_get_string(body, "path", path, sizeof path);
    if (!path[0] || strstr(path, "..")) { send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid path\"}"); return; }
    char abs[DSTUDIO_PATH_MAX];
    struct stat st;
    if (!realpath(path, abs) || stat(abs, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"not a folder\"}");
        return;
    }
    char marker[DSTUDIO_PATH_MAX + 1024];
    snprintf(marker, sizeof marker, "%s/src/harness/design/build-design.sh", abs);
    if (stat(marker, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"not a DStudio folder (src/harness/design missing)\"}");
        return;
    }
    cstr_copy(g_web_dir, sizeof g_web_dir, abs);
    /* Its pinned Qwen variants come with this support directory. Launch
     * preparation is not running (route_post_api refuses this meanwhile). */
    qwen_catalog_reload();
    char out[80];
    snprintf(out, sizeof out, "{\"ok\":true,\"webdirOk\":%s}", web_dir_valid() ? "true" : "false");
    send_json(fd, "200 OK", out);
}

/* Network toggle: enable=true rebinds the HTTP listener to 0.0.0.0 (reachable on
 * the LAN), enable=false back to 127.0.0.1 (localhost only). Non-loopback clients
 * reach only what lan_public_path_allowed admits (app shell, /remote, the /v1
 * model proxy, Chat web/image/PDF tools, mirror uploads) and paired Cowork.
 * Engine control, host settings, store, workspace and model-download APIs stay
 * local-only. This POST is behind the anti-CSRF header like other mutating
 * routes. */
static void api_lan(int fd, const char *body) {
    int enable = json_get_bool(body, "enable");
    const char *want = enable ? "0.0.0.0" : "127.0.0.1";
    char addr[80], out[200];
    if (strcmp(g_bind_host, want)) {
        if (!rebind_http_listener(want)) {
            send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"could not rebind the listener\"}");
            return;
        }
        if (enable) {
            char ip[INET_ADDRSTRLEN] = "";
            lan_ip(ip, sizeof ip);
        printf("\n  !  LAN ENABLED from Settings (%s:%d): non-local clients can open the app shell, /remote, /v1 and Chat web tools. Workspace APIs stay host-local.\n",
                   ip[0] ? ip : "0.0.0.0", g_http_port);
            printf("     Host settings, store and model-download APIs remain loopback-only.\n\n");
        } else {
            if (g_remote_enabled) { g_remote_enabled = 0; g_remote_rev++; }
            printf("DStudio: LAN disabled — localhost only again.\n");
        }
        /* The engine STAYS on 127.0.0.1: serve reverse-proxies /v1 to it, so LAN
         * clients reach the model through serve without the engine being exposed
         * on the network, and there is nothing for the user to configure. */
    }
    int on = lan_status(addr, sizeof addr);
    if (enable && on && !addr[0]) {
        (void)rebind_http_listener("127.0.0.1");
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"LAN enabled but no LAN IPv4 address was detected\"}");
        return;
    }
    snprintf(out, sizeof out, "{\"ok\":true,\"lan\":%s,\"lanAddr\":\"%s\",\"httpPort\":%d,\"engineRestart\":false}",
             on ? "true" : "false", addr, g_http_port);
    send_json(fd, "200 OK", out);
}

/* Change the DStudio web/LAN listener without restarting the model. The new
 * socket is opened before the old one is released, so a busy/invalid port leaves
 * the current app reachable. The accepted request socket remains valid long
 * enough to return the new address to the UI. */
static void api_http_port(int fd, const char *body) {
    long requested = 0;
    if (json_get_int(body, "port", 1024, 65535, &requested) <= 0) {
        send_json(fd, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"port must be between 1024 and 65535\"}");
        return;
    }
    int port = (int)requested;
    if (port == g_http_port) {
        if (!persist_http_port(port)) {
            send_json(fd, "500 Internal Server Error",
                      "{\"ok\":false,\"error\":\"could not save the port\"}");
            return;
        }
        char out[96];
        snprintf(out, sizeof out, "{\"ok\":true,\"httpPort\":%d,\"changed\":false}", port);
        send_json(fd, "200 OK", out);
        return;
    }

    int nf = open_listener(g_bind_host, port);
    if (nf < 0) {
        send_json(fd, "409 Conflict",
                  "{\"ok\":false,\"error\":\"that port is already in use\"}");
        return;
    }
    if (!persist_http_port(port)) {
        close(nf);
        send_json(fd, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"could not save the port\"}");
        return;
    }

    int old = g_srv_fd;
    g_srv_fd = nf;
    g_http_port = port;
    if (old >= 0) close(old);
    char out[96];
    snprintf(out, sizeof out, "{\"ok\":true,\"httpPort\":%d,\"changed\":true}", port);
    send_json(fd, "200 OK", out);
    printf("DStudio: web listener moved to %s:%d\n", g_bind_host, port);
}

static void api_fs_list(int fd, const char *body) {
    char path[1024] = {0};
    json_get_string(body, "path", path, sizeof path);
    const char *home = getenv("HOME");
    if (!path[0] && home) snprintf(path, sizeof path, "%s", home);
    char abs[DSTUDIO_PATH_MAX];
    if (!realpath(path, abs)) {
        send_json(fd, "404 Not Found", "{\"ok\":false,\"error\":\"path not found\"}");
        return;
    }
    struct stat st;
    if (stat(abs, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"not a directory\"}");
        return;
    }
    design_buf_t b = {0};
    char esc[2100];
    json_escape_into(esc, sizeof esc, abs, strlen(abs));
    dbuf_puts(&b, "{\"ok\":true,\"path\":\"");
    dbuf_puts(&b, esc);
    dbuf_puts(&b, "\",\"dirs\":[");
    DIR *d = opendir(abs);
    int n = 0, entries = 0;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < 400) {
            if (de->d_name[0] == '.') continue;
            char p[3200];
            snprintf(p, sizeof p, "%s/%s", abs, de->d_name);
            struct stat ds;
            if (stat(p, &ds) != 0) continue;
            entries++; /* visible content: files AND dirs (bundles included) */
            if (!S_ISDIR(ds.st_mode)) continue;
            size_t nl = strlen(de->d_name);
            if (nl > 4 && strcmp(de->d_name + nl - 4, ".app") == 0) continue;
            json_escape_into(esc, sizeof esc, de->d_name, strlen(de->d_name));
            if (n++) dbuf_puts(&b, ",");
            dbuf_puts(&b, "\"");
            dbuf_puts(&b, esc);
            dbuf_puts(&b, "\"");
        }
        closedir(d);
    }
    char tail[48];
    snprintf(tail, sizeof tail, "],\"entries\":%d}", entries);
    dbuf_puts(&b, tail);
    send_response(fd, "200 OK", "application/json; charset=utf-8",
                  b.ptr ? b.ptr : "{}", b.len, 0);
    free(b.ptr);
}

/* POST /api/design/clean — deleting the LAST design conversation in the UI
 * also clears the project files the design run produced (regular files only,
 * top level, no dotfiles — never recursive, never outside the dir). Design may
 * start in a folder that already holds the user's files: those are recorded
 * when the runtime starts (design_snapshot_preexisting) and never removed. If
 * the folder had more files than the record holds, nothing is removed. */
static void api_design_clean(int fd) {
    if (!g_design_dir[0]) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"no design workspace\"}");
        return;
    }
    if (g_design_preexisting_overflow) {
        send_json(fd, "409 Conflict",
                  "{\"ok\":false,\"code\":\"preexisting_untracked\",\"error\":\"The folder held too many files to tell yours from the design's; nothing was removed\"}");
        return;
    }
    int removed = 0;
    DIR *d = opendir(g_design_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;          /* no dotfiles, no traversal */
            if (strchr(de->d_name, '/')) continue;
            if (design_preexisting(de->d_name)) continue; /* the user's own file */
            char p[2200];
            snprintf(p, sizeof p, "%s/%s", g_design_dir, de->d_name);
            struct stat st;
            if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue; /* files only */
            if (unlink(p) == 0) removed++;
        }
        closedir(d);
    }
    char out[64];
    snprintf(out, sizeof out, "{\"ok\":true,\"removed\":%d}", removed);
    send_json(fd, "200 OK", out);
}

/* POST /api/design/import {path} — copy a folder's files INTO the design
 * workspace so the designer can read an existing app and build on it. Regular
 * text-like files only, bounded depth/count/size, skips dotfiles and heavy
 * build dirs. Source = any readable dir the user picked (same trust model as
 * the workdir picker); dest names come from the source's relative paths, so
 * nothing is ever written outside the workspace. */
#define IMPORT_MAX_FILES       400
#define IMPORT_MAX_FILE_BYTES  (512 * 1024)
#define IMPORT_MAX_TOTAL_BYTES (16 * 1024 * 1024)
#define IMPORT_MAX_DEPTH       6

static void import_mkdir_p(const char *path) {
    char tmp[12288];
    cstr_copy(tmp, sizeof tmp, path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}

static int import_copy_file(const char *src, const char *dst) {
    char dir[12288];
    cstr_copy(dir, sizeof dir, dst);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = '\0'; import_mkdir_p(dir); }
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return -1; }
    char buf[8192]; size_t n; int rc = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { rc = -1; break; }
    }
    fclose(in);
    if (fclose(out) != 0) rc = -1;
    return rc;
}

static int import_skip_dir(const char *name) {
    const char *skip[] = { "node_modules", "dist", "build", "vendor", "target",
        ".next", ".git", "out", "__pycache__", ".cache", "coverage", NULL };
    for (int i = 0; skip[i]; i++) if (!strcmp(name, skip[i])) return 1;
    return 0;
}

/* Only DESIGN-relevant files are imported (the user attaches a folder so the
 * designer can study an existing app): markup/style/script sources, plus
 * reference images. Everything else (binaries, archives, data dumps…) is
 * skipped, so the workspace stays focused on what informs the design. */
static int import_allow_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return 0;
    char ext[16];
    size_t i = 0;
    for (const char *p = dot; *p && i < sizeof ext - 1; p++)
        ext[i++] = (char)tolower((unsigned char)*p);
    ext[i] = '\0';
    static const char *ok[] = {
        ".html", ".htm", ".css", ".scss", ".sass", ".less",
        ".js", ".jsx", ".mjs", ".cjs", ".ts", ".tsx", ".vue", ".svelte", ".astro",
        ".json", ".md", ".markdown", ".txt", ".svg", ".xml",
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".avif", ".ico",
        NULL };
    for (int j = 0; ok[j]; j++) if (!strcmp(ext, ok[j])) return 1;
    return 0;
}

static void import_walk(const char *src_root, const char *rel, const char *dst_root,
                        int depth, int *files, long *total) {
    if (depth > IMPORT_MAX_DEPTH || *files >= IMPORT_MAX_FILES ||
        *total >= IMPORT_MAX_TOTAL_BYTES) return;
    char dir[12288];
    if (rel[0]) snprintf(dir, sizeof dir, "%s/%s", src_root, rel);
    else        snprintf(dir, sizeof dir, "%s", src_root);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;            /* dotfiles/dotdirs */
        if (import_skip_dir(de->d_name)) continue;     /* heavy build dirs */
        char child_rel[8192];
        if (rel[0]) snprintf(child_rel, sizeof child_rel, "%s/%s", rel, de->d_name);
        else        snprintf(child_rel, sizeof child_rel, "%s", de->d_name);
        char src_path[12288];
        snprintf(src_path, sizeof src_path, "%s/%s", src_root, child_rel);
        struct stat st;
        if (lstat(src_path, &st) != 0 || S_ISLNK(st.st_mode)) continue; /* no symlinks */
        if (S_ISDIR(st.st_mode)) {
            import_walk(src_root, child_rel, dst_root, depth + 1, files, total);
            if (*files >= IMPORT_MAX_FILES || *total >= IMPORT_MAX_TOTAL_BYTES) break;
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size > IMPORT_MAX_FILE_BYTES) continue;
        if (!import_allow_ext(de->d_name)) continue; /* design-relevant files only */
        if (*files >= IMPORT_MAX_FILES ||
            *total + (long)st.st_size > IMPORT_MAX_TOTAL_BYTES) break;
        char dst_path[12288];
        snprintf(dst_path, sizeof dst_path, "%s/%s", dst_root, child_rel);
        if (import_copy_file(src_path, dst_path) == 0) { (*files)++; *total += (long)st.st_size; }
    }
    closedir(d);
}

static void api_design_import(int fd, const char *body) {
    if (g_mode != ENGINE_DESIGN || !g_design_dir[0]) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"design is not active\"}");
        return;
    }
    char path[1024] = {0};
    json_get_string(body, "path", path, sizeof path);
    if (!path[0]) { send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"path required\"}"); return; }
    char abs[DSTUDIO_PATH_MAX];
    if (!realpath(path, abs)) { send_json(fd, "404 Not Found", "{\"ok\":false,\"error\":\"folder not found\"}"); return; }
    struct stat st;
    if (stat(abs, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"not a folder\"}");
        return;
    }
    char dst_abs[DSTUDIO_PATH_MAX];
    if (realpath(g_design_dir, dst_abs) &&
        (strcmp(abs, dst_abs) == 0 ||
         (strncmp(dst_abs, abs, strlen(abs)) == 0 && dst_abs[strlen(abs)] == '/'))) {
        /* refuse importing the workspace into itself (or an ancestor). The
         * trailing-'/' check is a path boundary: a sibling like /a/proj vs the
         * workspace /a/proj-x is NOT an ancestor and must be allowed. */
        send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"choose a folder outside the project\"}");
        return;
    }
    int files = 0; long total = 0;
    import_walk(abs, "", g_design_dir, 0, &files, &total);
    char out[96];
    snprintf(out, sizeof out, "{\"ok\":true,\"files\":%d,\"bytes\":%ld}", files, total);
    send_json(fd, "200 OK", out);
}

static const char *design_content_type(const char *name) {
    const char *dot = strrchr(name, '.');
    const char *ext = dot ? dot + 1 : "";
    if (ascii_str_eq_ci(ext, "html") || ascii_str_eq_ci(ext, "htm")) return "text/html; charset=utf-8";
    if (ascii_str_eq_ci(ext, "css"))  return "text/css; charset=utf-8";
    if (ascii_str_eq_ci(ext, "js") || ascii_str_eq_ci(ext, "mjs")) return "text/javascript; charset=utf-8";
    if (ascii_str_eq_ci(ext, "svg"))  return "image/svg+xml";
    if (ascii_str_eq_ci(ext, "json")) return "application/json; charset=utf-8";
    if (ascii_str_eq_ci(ext, "png"))  return "image/png";
    if (ascii_str_eq_ci(ext, "jpg") || ascii_str_eq_ci(ext, "jpeg")) return "image/jpeg";
    if (ascii_str_eq_ci(ext, "webp")) return "image/webp";
    if (ascii_str_eq_ci(ext, "gif"))  return "image/gif";
    if (ascii_str_eq_ci(ext, "avif")) return "image/avif";
    if (ascii_str_eq_ci(ext, "mp4") || ascii_str_eq_ci(ext, "m4v")) return "video/mp4";
    if (ascii_str_eq_ci(ext, "webm")) return "video/webm";
    if (ascii_str_eq_ci(ext, "mov"))  return "video/quicktime";
    if (ascii_str_eq_ci(ext, "mp3"))  return "audio/mpeg";
    if (ascii_str_eq_ci(ext, "wav"))  return "audio/wav";
    if (ascii_str_eq_ci(ext, "woff2")) return "font/woff2";
    if (ascii_str_eq_ci(ext, "woff")) return "font/woff";
    if (ascii_str_eq_ci(ext, "ttf"))  return "font/ttf";
    if (ascii_str_eq_ci(ext, "md") || ascii_str_eq_ci(ext, "txt")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

static void serve_design_project_file(int fd, const char *name, int head_only, int annotate) {
    if (!g_design_dir[0]) {
        send_text(fd, "404 Not Found", "no design workspace\n", head_only);
        return;
    }
    if (!design_rel_path_ok(name)) {
        send_text(fd, "400 Bad Request", "invalid path\n", head_only);
        return;
    }
    char file[2048];
    snprintf(file, sizeof file, "%s/%s", g_design_dir, name);

    FILE *f = fopen(file, "rb");
    if (!f) { send_text(fd, "404 Not Found", "file not found\n", head_only); return; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); send_text(fd, "500 Internal Server Error", "seek\n", head_only); return; }
    long sz = ftell(f);
    if (sz < 0 || sz > MAX_PAGE) { fclose(f); send_text(fd, "500 Internal Server Error", "file too large\n", head_only); return; }
    rewind(f);
    char *buf = malloc((size_t)sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); send_text(fd, "500 Internal Server Error", "memory\n", head_only); return; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(buf); send_text(fd, "500 Internal Server Error", "read\n", head_only); return; }
    size_t out_len = got;
    const char *ctype = design_content_type(name);
    if (annotate && !strncmp(ctype, "text/html", 9)) {
        static const char bridge_tag[] =
            "\n<script src=\"/api/design/annotator.js\" data-dstudio-preview-bridge=\"1\"></script>\n";
        const size_t extra = sizeof bridge_tag - 1;
        if (out_len > MAX_PAGE - extra) {
            free(buf);
            send_text(fd, "500 Internal Server Error", "annotated preview too large\n", head_only);
            return;
        }
        char *grown = realloc(buf, out_len + extra);
        if (!grown) {
            free(buf);
            send_text(fd, "500 Internal Server Error", "memory\n", head_only);
            return;
        }
        buf = grown;
        /* Insert first in <head>, before any artifact-authored CSP meta tag.
         * Appending after </html> makes a stricter meta policy block the bridge;
         * prepending before <!doctype> would instead force quirks mode. */
        size_t insert_at = 0;
        const char *head = mem_find_ci(buf, out_len, "<head");
        while (head && (size_t)(head - buf) + 5 < out_len &&
               head[5] != '>' && head[5] != ' ' && head[5] != '\t' &&
               head[5] != '\r' && head[5] != '\n') {
            size_t used = (size_t)(head - buf) + 5;
            const char *next = mem_find_ci(buf + used, out_len - used, "<head");
            head = next;
        }
        if (head) {
            const char *end = memchr(head, '>', out_len - (size_t)(head - buf));
            if (end) insert_at = (size_t)(end - buf) + 1;
        } else {
            const char *doctype = mem_find_ci(buf, out_len, "<!doctype");
            if (doctype) {
                const char *end = memchr(doctype, '>', out_len - (size_t)(doctype - buf));
                if (end) insert_at = (size_t)(end - buf) + 1;
            }
        }
        memmove(buf + insert_at + extra, buf + insert_at, out_len - insert_at);
        memcpy(buf + insert_at, bridge_tag, extra);
        out_len += extra;
    }
    send_response_hdrs(fd, "200 OK", ctype, buf, out_len, head_only, DESIGN_HEADERS);
    free(buf);
}

/* Serve a project file: /api/design/file?name=<relative-path>. The path
 * passes the SAME validation as the agent's tool-layer; the filesystem outside
 * the workspace stays unreachable. */
static void api_design_file(int fd, const char *path, int head_only) {
    const char *q = strstr(path, "name=");
    if (!q) { send_text(fd, "400 Bad Request", "name missing\n", head_only); return; }
    q += 5;
    size_t qlen = strcspn(q, "&");
    char name[1024];
    url_decode_into(q, qlen, name, sizeof name);
    serve_design_project_file(fd, name, head_only, 0);
}

static void api_design_annotator_script(int fd, int head_only) {
    size_t len = 0;
    char *script = read_design_annotator(&len);
    if (!script) {
        send_text(fd, "500 Internal Server Error", "design annotator unavailable\n", head_only);
        return;
    }
    send_response_hdrs(fd, "200 OK", "text/javascript; charset=utf-8",
                       script, len, head_only, DESIGN_HEADERS);
    free(script);
}

/* Preview route with a real path: /api/design/preview/<relative-path>.
 * Iframes loaded through /file?name=... cannot resolve relative assets like
 * css/blog.css; this route preserves the directory base while keeping the same
 * workspace sandbox. */
static int design_preview_annotation_requested(const char *query) {
    if (!query || *query != '?') return 0;
    const char *flag = strstr(query + 1, "annotate=1");
    return flag != NULL &&
        (flag == query + 1 || flag[-1] == '&') &&
        (flag[10] == '\0' || flag[10] == '&');
}

static void api_design_preview_file(int fd, const char *path, int head_only) {
    static const char prefix[] = "/api/design/preview/";
    const char *raw = path + strlen(prefix);
    size_t n = strcspn(raw, "?");
    char name[1024];
    url_decode_into(raw, n, name, sizeof name);
    const char *query = raw + n;
    serve_design_project_file(fd, name, head_only,
                              design_preview_annotation_requested(query));
}

/* ==================== header helpers ==================== */

static int header_has(const char *req, size_t hlen, const char *needle_lower) {
    char low[REQ_BUF + 1];
    size_t n = hlen < REQ_BUF ? hlen : REQ_BUF;
    for (size_t i = 0; i < n; i++) {
        char c = req[i];
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[n] = '\0';
    /* The needle ("x-requested-with: ds4web") must START a header LINE: binding
     * it to the header NAME stops it matching as the VALUE of an unrelated
     * header (e.g. a cross-origin "Accept-Language: x-requested-with: ds4web"). */
    for (const char *p = low; (p = strstr(p, needle_lower)) != NULL; p++) {
        if (p == low || p[-1] == '\n') return 1;
    }
    return 0;
}

static long content_length(const char *req, size_t hlen) {
    char low[REQ_BUF + 1];
    size_t n = hlen < REQ_BUF ? hlen : REQ_BUF;
    for (size_t i = 0; i < n; i++) {
        char c = req[i];
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[n] = '\0';
    const char *p = strstr(low, "content-length:");
    if (!p) return 0;
    long v = strtol(p + 15, NULL, 10);
    return v < 0 ? -1 : v;
}

/* ==================== signals ==================== */

static volatile sig_atomic_t g_stop = 0;
/* Set the flag and nudge the child: the main loop exits on its own and runs
 * the real cleanup (sse_close_all + stop_child) instead of dying via _exit. */
static void on_term(int sig) { (void)sig; g_stop = 1; if (g_child > 0 && !g_external_server) child_signal(SIGTERM); }

#ifdef _WIN32
/* Called by the windowed launcher's parent-death watcher (app.cc): the GUI
 * parent was killed or crashed, so stop the engine child and end the server
 * loop. Without this the server child would keep running as an orphan, holding
 * :5500 and the WebView2 profile lock (blank window on the next launch). */
void ds4ui_parent_died(void) {
    stop_child();
    g_stop = 1;
}
#endif

/* ==================== shared chat store ==================== */

static void store_file_path(char *out, size_t n) {
    /* Explicit profiles (including isolated setup tests) must not import or
     * overwrite the host's legacy chat store. Keep its default path unchanged. */
    const char *configured = getenv("DS4UI_DATA_DIR");
    if (configured && configured[0]) {
        snprintf(out, n, "%s/ds4web-store.json", configured);
        return;
    }
#ifdef _WIN32
    const char *base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) base = getenv("USERPROFILE");
    snprintf(out, n, "%s\\DStudio\\ds4web-store.json", base ? base : ".");
#else
    const char *home = getenv("HOME");
    snprintf(out, n, "%s/.local/share/flashcards/ds4web-store.json", home ? home : ".");
#endif
}
#include "dstudio_chat_store.c"

static void store_load(void) {
    char p[2048];
    store_file_path(p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz > 0 && sz <= 64L * 1024 * 1024) {
        char *b = malloc((size_t)sz + 1);
        if (b && fread(b, 1, (size_t)sz, f) == (size_t)sz) {
            b[sz] = '\0';
            free(g_store);
            g_store = b; g_store_len = (size_t)sz; g_store_rev = 1;
        } else free(b);
    }
    fclose(f);
}
/* GET → {"rev":N,"data":<the stored blob, raw JSON | null>} */
static void api_store_get(int fd) {
    size_t cap = g_store_len + 64;
    char *out = malloc(cap);
    if (!out) { send_json(fd, "200 OK", "{\"rev\":0,\"data\":null}"); return; }
    int n = snprintf(out, cap, "{\"rev\":%ld,\"data\":", g_store_rev);
    if (g_store && g_store_len) { memcpy(out + n, g_store, g_store_len); n += (int)g_store_len; }
    else { memcpy(out + n, "null", 4); n += 4; }
    out[n++] = '}'; out[n] = '\0';
    send_json(fd, "200 OK", out);
    free(out);
}
/* POST: replaces the store with `body` (ownership transferred here), persists it. */
static int api_store_set(int fd, char *body, size_t len, long revision) {
    return chat_store_begin(fd, body, len, revision, 0, 0);
}

static int lan_client_id_ok(const char *id) {
    size_t n = strlen(id);
    if (n < 3 || n >= 120) return 0;
    for (const char *p = id; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.')) return 0;
    }
    return 1;
}

static lan_client_snapshot *lan_client_find(const char *id) {
    for (lan_client_snapshot *c = g_lan_clients; c; c = c->next)
        if (!strcmp(c->id, id)) return c;
    return NULL;
}

/* Mirrors are an in-memory view (lost on restart), bounded in count and bytes:
 * before keeping a new snapshot of `len` bytes, drop the least recently
 * updated OTHER clients until it fits. A device that was dropped reappears at
 * its next publish. */
#define LAN_CLIENTS_MAX 32
#define LAN_CLIENTS_BYTES_MAX (256L * 1024 * 1024)
static void lan_clients_make_room(const lan_client_snapshot *keep, size_t len) {
    for (;;) {
        size_t count = 0, bytes = len;
        lan_client_snapshot **oldest = NULL;
        for (lan_client_snapshot **pp = &g_lan_clients; *pp; pp = &(*pp)->next) {
            if (*pp == keep) continue;
            count++; bytes += (*pp)->json_len;
            if (!oldest || (*pp)->touched_rev < (*oldest)->touched_rev) oldest = pp;
        }
        if ((count + 1 <= LAN_CLIENTS_MAX && bytes <= (size_t)LAN_CLIENTS_BYTES_MAX) || !oldest) return;
        lan_client_snapshot *gone = *oldest;
        *oldest = gone->next;
        free(gone->json);
        free(gone);
        g_lan_clients_rev++;
    }
}

#include "dstudio_lan_mirror.c"

static void api_lan_client_chats_get(int fd) {
    json_dyn_buf b = {0};
    int first = 1;
    int ok = json_dyn_puts(&b, "{\"ok\":true,\"rev\":") &&
             json_dyn_printf(&b, "%ld", g_lan_clients_rev) &&
             json_dyn_puts(&b, ",\"clients\":[");
    for (lan_client_snapshot *c = g_lan_clients; ok && c; c = c->next) {
        ok = json_dyn_puts(&b, first ? "" : ",") &&
             json_dyn_putn(&b, c->json, c->json_len);
        first = 0;
    }
    ok = ok && json_dyn_puts(&b, "]}");
    if (!ok) {
        free(b.ptr);
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
}

/* Recursive remove (no shell). Used by the "clear all" wipe for the KV dirs. */
static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[4096];
                snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}
/* Delete the contents, keep the dir (and the one child named keep). */
static void clear_dir_except(const char *path, const char *keep) {
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, keep)) continue;
        char child[4096];
        snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        rm_rf(child);
    }
    closedir(d);
}

/* "Clear all conversations": empties the shared chat store, and (when no engine
 * is running, so it's not in use) the on-disk KV cache. Behind the anti-CSRF
 * header. The page wipes its own localStorage separately. */
static int api_wipe(int fd) {
    struct timespec stamp; timespec_get(&stamp, TIME_UTC);
    long long epoch = (long long)stamp.tv_sec * 1000 + stamp.tv_nsec / 1000000;
    char json[160];
    snprintf(json, sizeof json, "{\"v\":2,\"chats\":[],\"deleted\":[],\"clearedAt\":%lld}", epoch);
    char *empty = strdup(json);
    if (!empty) { send_json(fd, "503 Service Unavailable", "{\"ok\":false,\"error\":\"Conversation wipe could not be prepared\"}"); return 0; }
    return chat_store_begin(fd, empty, strlen(empty), g_store_rev, 1, epoch);
}
static void chat_store_wipe_committed(int fd, long long clear_epoch) {
    int kv_cleared = 0;
    /* llama-server slot snapshots belong to the wiped conversations whatever
     * runs now; their own worker removes them, not this loop. */
    kvs_wipe();
    if (g_child <= 0) {        /* the engine isn't running → the KV files are free */
        /* A crashed Agent leaves its completed output in the launcher's
         * in-memory pipe buffer. If that survives the wipe, the fresh empty
         * conversation created by the UI can adopt the old buffer and
         * immediately resurrect the deleted transcript. */
        agent_buf_reset();
        char kvroot[2048];
        kv_root(kvroot, sizeof kvroot);        /* all per-model caches live under here */
        clear_dir_except(kvroot, "llama-slots"); /* KVS_DIR_NAME: a running llama-server keeps its slot directory */
        kv_cleared = 1;
    }
    char out[144];
    snprintf(out, sizeof out, "{\"ok\":true,\"durable\":true,\"rev\":%ld,\"clearedAt\":%lld,\"kvCleared\":%s}", g_store_rev, clear_epoch, kv_cleared ? "true" : "false");
    send_json(fd, "200 OK", out);
}

typedef struct {
    char title[256];
    char url[1024];
    char *content;
} web_source;

typedef struct {
    web_source *items;
    int len;
    int cap;
} web_source_list;

#include "dstudio_remote.c"
#include "dstudio_lan_cowork.c"
#include "dstudio_kv_snapshot.c"
#include "dstudio_websearch.c"

#include "dstudio_media_memory.c"
#include "dstudio_image.c"
#include "dstudio_video.c"

/* ---- Embedding sidecar endpoints (semantic skill search) ---- */
#ifndef _WIN32
/* Read the row count stored in the skill index header (0 if absent). */
static int embed_index_count(void) {
    char path[DSTUDIO_PATH_MAX + 32]; skill_index_path(path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    skill_index_hdr h;
    int n = (fread(&h, sizeof h, 1, f) == 1 && h.magic == SKILL_INDEX_MAGIC) ? h.count : 0;
    fclose(f);
    return n;
}

/* POST /api/embed/setup — install the dedicated llama.cpp runtime on demand,
 * warm the embedding model, and BUILD the skill index so the first
 * search is instant. Optional body {hf} switches the embedding model. */
static void api_embed_setup_run(int fd, const char *body) {
    resolve_web_dir();
    if (!web_dir_valid()) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"DStudio checkout not found\"}");
        return;
    }
    char setup_script[DSTUDIO_PATH_MAX + 64];
    snprintf(setup_script, sizeof setup_script, "%s/scripts/embed-setup.sh", g_web_dir);
    struct stat stt;
    if (stat(setup_script, &stt) != 0) {
        send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"scripts/embed-setup.sh missing\"}");
        return;
    }
    char embed_dir[DSTUDIO_PATH_MAX]; embed_dir_path(embed_dir, sizeof embed_dir);
    const char *home = getenv("HOME");
    char parent[DSTUDIO_PATH_MAX];
    snprintf(parent, sizeof parent, "%s/.dstudio", home ? home : ".");
    (void)mkdir(parent, 0755); (void)mkdir(embed_dir, 0755);

    char hf[200] = "";
    if (body && json_get_string(body, "hf", hf, sizeof hf) && hf[0]) {
        int sane = strchr(hf, '/') != NULL && strlen(hf) > 3;
        for (const char *p = hf; sane && *p; p++)
            if (!isalnum((unsigned char)*p) && !strchr("._/:-", *p)) sane = 0;
        if (!sane) { send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid hf repo\"}"); return; }
        char cur[200]; embed_hf_pref(cur, sizeof cur);
        if (strcmp(cur, hf) != 0) {
            char pref[DSTUDIO_PATH_MAX + 8];
            snprintf(pref, sizeof pref, "%s/.hf", embed_dir);
            if (!jsonl_write_file(pref, hf, strlen(hf))) {
                send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"cannot write model pref\"}");
                return;
            }
            (void)embed_kill_server();   /* reload with the new model */
        }
    }

    /* Ensure the dedicated embedding runtime contains llama-server. */
    char probe[DSTUDIO_PATH_MAX] = "";
    int have_bin = embed_scan_for_bin(embed_dir, 0, probe, sizeof probe);
    int rc = 0;
    char log_tail[8192] = "";
    if (!have_bin) {
        setenv("DSTUDIO_EMBED_DIR", embed_dir, 1);
        char *argv[] = { "/bin/sh", setup_script, NULL };
        rc = setup_run_cmd_capture(g_web_dir, argv, log_tail, sizeof log_tail);
        unsetenv("DSTUDIO_EMBED_DIR");
    }

    embed_touch_last_use();
    int server_up = (rc == 0) ? embed_ensure_server(1000000) : 0;
    int indexed = 0, index_ready = 0;
    if (server_up) {
        embed_touch_last_use();
        skill_hit_list L = {0};
        if (skill_enum_all(&L)) {
            /* The embedding sidecar also powers PDF RAG. A fresh profile with
             * zero user-authored skills is therefore fully ready: there is no
             * skill index to build, but document embeddings must still work. */
            if (L.n == 0) {
                index_ready = 1;
            } else {
                char **texts = calloc((size_t)L.n, sizeof *texts);
                if (texts) {
                    for (int i = 0; i < L.n; i++) texts[i] = skill_embed_text(&L.v[i]);
                    int dim = 0;
                    float *v = skill_index_ensure(&L, texts, &dim);
                    if (v) { indexed = L.n; index_ready = 1; free(v); }
                    for (int i = 0; i < L.n; i++) free(texts[i]);
                    free(texts);
                }
            }
        }
        skill_hits_free(&L);
    }
    int ok = rc == 0 && server_up && index_ready;
    const char *err = rc != 0 ? "embedding runtime install failed (see log)"
                    : !server_up ? "embedding model did not come up in time; retry"
                    : !index_ready ? "index build failed"
                    : "";
    char hf_now[200]; embed_hf_pref(hf_now, sizeof hf_now);
    json_dyn_buf b = {0};
    char *cap = web_strndup_cap(log_tail, strlen(log_tail), 6000);
    int good = json_dyn_puts(&b, "{\"ok\":") && json_dyn_puts(&b, ok ? "true" : "false") &&
               json_dyn_printf(&b, ",\"serverUp\":%s,\"indexed\":%d,\"hf\":", server_up ? "true" : "false", indexed) &&
               json_dyn_put_escaped(&b, hf_now) &&
               json_dyn_puts(&b, ",\"error\":") && json_dyn_put_escaped(&b, err) &&
               json_dyn_puts(&b, ",\"log\":") && json_dyn_put_escaped(&b, cap ? cap : "") &&
               json_dyn_puts(&b, "}");
    free(cap);
    if (!good) { free(b.ptr); send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}"); return; }
    send_json(fd, ok ? "200 OK" : "500 Internal Server Error", b.ptr);
    free(b.ptr);
}

/* Detached worker for the slow embed setup (download + index build). */
static void api_embed_fork(int fd, const char *body) {
    pid_t pid = fork();
    if (pid < 0) { api_embed_setup_run(fd, body); return; }
    if (pid == 0) {
        if (fork() > 0) _exit(0);
        if (g_srv_fd >= 0) close(g_srv_fd);
        if (g_out_fd >= 0) close(g_out_fd);
        if (g_err_fd >= 0) close(g_err_fd);
        if (g_in_fd  >= 0) close(g_in_fd);
        struct timeval tv = { 1220, 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        api_embed_setup_run(fd, body);
        close(fd);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}
#endif /* !_WIN32 */

static void api_embed_setup(int fd, const char *body) {
#ifdef _WIN32
    (void)body;
    send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"semantic skill search is not supported on the Windows build yet\"}");
#else
    api_embed_fork(fd, body);
#endif
}

static void api_embed_stop(int fd) {
#ifdef _WIN32
    send_json(fd, "409 Conflict", "{\"ok\":false,\"error\":\"not supported on the Windows build yet\"}");
#else
    int stopped = embed_kill_server();
    send_json(fd, "200 OK", stopped ? "{\"ok\":true,\"stopped\":true}"
                                    : "{\"ok\":true,\"stopped\":false,\"error\":\"not running\"}");
#endif
}

/* GET /api/embed/status — install/server/index state for Settings + doctor. */
static void api_embed_status(int fd) {
#ifdef _WIN32
    send_json(fd, "200 OK",
              "{\"ok\":true,\"supported\":false,\"installed\":false,\"state\":\"unsupported\","
              "\"pid\":0,\"indexed\":0,\"diskBytes\":0,\"lastUse\":0,\"hf\":\"\",\"logTail\":\"\"}");
#else
    char dir[DSTUDIO_PATH_MAX]; embed_dir_path(dir, sizeof dir);
    char bin[DSTUDIO_PATH_MAX] = "";
    int installed = embed_scan_for_bin(dir, 0, bin, sizeof bin);
    pid_t pid = embed_lock_pid();
    int pid_live = embed_pid_is_llama(pid);
    const char *state = "stopped";
    if (embed_server_ready()) state = "ready";
    else if (embed_port_open() || pid_live) state = "starting";
    long long run_bytes = embed_tree_bytes(dir, 0);
    char cache[DSTUDIO_PATH_MAX]; embed_model_cache_path(cache, sizeof cache);
    char hf[200]; embed_hf_pref(hf, sizeof hf);
    long long cache_bytes = embed_hf_hub_bytes(hf);
    char stamp[DSTUDIO_PATH_MAX + 16]; snprintf(stamp, sizeof stamp, "%s/.last-use", dir);
    struct stat st;
    long long last_use = stat(stamp, &st) == 0 ? (long long)st.st_mtime : 0;
    int indexed = embed_index_count();
    char tail[1600] = "";
    FILE *lf = fopen("/tmp/dstudio-embed.log", "r");
    if (lf) {
        if (fseek(lf, 0, SEEK_END) == 0) {
            long sz = ftell(lf), want = (long)sizeof tail - 1, from = sz > want ? sz - want : 0;
            if (fseek(lf, from, SEEK_SET) == 0) { size_t got = fread(tail, 1, sizeof tail - 1, lf); tail[got] = '\0'; }
        }
        fclose(lf);
    }
    json_dyn_buf b = {0};
    int okb = json_dyn_printf(&b, "{\"ok\":true,\"supported\":true,\"installed\":%s,\"state\":", installed ? "true" : "false") &&
              json_dyn_put_escaped(&b, state) &&
              json_dyn_printf(&b, ",\"pid\":%d,\"port\":%d,\"indexed\":%d,\"diskBytes\":%lld,\"cacheBytes\":%lld,\"lastUse\":%lld,\"hf\":",
                              pid_live ? (int)pid : 0, EMBED_PORT, indexed, run_bytes, cache_bytes, last_use) &&
              json_dyn_put_escaped(&b, hf) &&
              json_dyn_puts(&b, ",\"logTail\":") && json_dyn_put_escaped(&b, tail) &&
              json_dyn_puts(&b, "}");
    if (!okb) { free(b.ptr); web_json_error(fd, "500 Internal Server Error", "out of memory"); return; }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
#endif
}

/* Doctor row: semantic skill search availability. */
static int embed_doctor_row(char *msg, size_t msgsz) {
#ifdef _WIN32
    cstr_copy(msg, msgsz, "Not supported on the Windows build yet.");
    return 0;
#else
    char dir[DSTUDIO_PATH_MAX]; embed_dir_path(dir, sizeof dir);
    char bin[DSTUDIO_PATH_MAX] = "";
    int installed = embed_scan_for_bin(dir, 0, bin, sizeof bin);
    int indexed = embed_index_count();
    if (!installed || indexed == 0) {
        cstr_copy(msg, msgsz,
                  "Not installed. Semantic skill routing for the Agent (handles any language) — install it once from Settings.");
        return 0;
    }
    char hf[200]; embed_hf_pref(hf, sizeof hf);
    if (embed_server_ready())
        snprintf(msg, msgsz, "Serving %s — %d skills indexed for semantic Agent routing.", hf, indexed);
    else
        snprintf(msg, msgsz, "Installed (%s), %d skills indexed. Starts on demand and stops when idle.", hf, indexed);
    return 1;
#endif
}

/* POST /api/agent/attach-image {dir, name?, data_uri} — write a dropped/pasted
 * image into the agent workspace so a native-vision Agent receives the same
 * pixel payload as Chat.
 * Host-local only (not in the LAN allowlist) + CSRF header; the UI sends its
 * selected agent workdir — the same trust boundary as /api/start's workdir. */
#ifndef _WIN32
static void agent_attach_image_name(const char *in, const char *mime, char *out, size_t outsz) {
    const char *base = in ? in : "";
    const char *s1 = strrchr(base, '/');
    const char *s2 = strrchr(base, '\\');
    if (s1) base = s1 + 1;
    if (s2 && s2 + 1 > base) base = s2 + 1;
    char clean[96];
    size_t o = 0;
    for (const char *p = base; *p && o < sizeof clean - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') clean[o++] = (char)c;
        else if (c == ' ') clean[o++] = '-';
    }
    clean[o] = '\0';
    while (clean[0] == '.') memmove(clean, clean + 1, strlen(clean));   /* no hidden files */
    if (!clean[0]) cstr_copy(clean, sizeof clean, "image");
    /* Ensure an image extension consistent with the payload so native vision
     * can infer and validate the mime type. */
    const char *ext = ".png";
    if (mime) {
        if (strstr(mime, "jpeg") || strstr(mime, "jpg")) ext = ".jpg";
        else if (strstr(mime, "webp")) ext = ".webp";
        else if (strstr(mime, "gif")) ext = ".gif";
        else if (strstr(mime, "bmp")) ext = ".bmp";
    }
    char *dot = strrchr(clean, '.');
    int has_img_ext = 0;
    if (dot && dot != clean) {
        char e[8] = {0};
        size_t j = 0;
        for (const char *p = dot + 1; *p && j < sizeof e - 1; p++) e[j++] = (char)tolower((unsigned char)*p);
        has_img_ext = !strcmp(e, "png") || !strcmp(e, "jpg") || !strcmp(e, "jpeg") ||
                      !strcmp(e, "webp") || !strcmp(e, "gif") || !strcmp(e, "bmp");
    }
    if (has_img_ext) cstr_copy(out, outsz, clean);
    else snprintf(out, outsz, "%s%s", clean, ext);
}
#endif

#include "dstudio_pdf.c"

static void api_agent_attach_image(int fd, const char *body) {
#ifdef _WIN32
    (void)body;
    web_json_error(fd, "501 Not Implemented", "not available in the Windows build yet");
#else
    char dir[DSTUDIO_PATH_MAX] = "";
    if (!json_get_string(body, "dir", dir, sizeof dir) || dir[0] != '/') {
        web_json_error(fd, "400 Bad Request", "dir (absolute workspace path) is required");
        return;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        web_json_error(fd, "400 Bad Request", "workspace dir does not exist");
        return;
    }
    char *data = json_get_string_alloc_rpc(body, "data_uri");
    if (!data || !data[0]) {
        free(data);
        web_json_error(fd, "400 Bad Request", "data_uri is required");
        return;
    }
    const char *b64 = data;
    char mime[64] = "image/png";
    if (!strncmp(data, "data:", 5)) {
        const char *comma = strchr(data, ',');
        if (!comma) { free(data); web_json_error(fd, "400 Bad Request", "malformed data URI"); return; }
        const char *semi = strchr(data, ';');
        const char *mend = (semi && semi < comma) ? semi : comma;
        size_t ml = (size_t)(mend - (data + 5));
        if (ml > 0 && ml < sizeof mime) { memcpy(mime, data + 5, ml); mime[ml] = '\0'; }
        b64 = comma + 1;
    }
    if (strncmp(mime, "image/", 6) != 0) {
        free(data);
        web_json_error(fd, "415 Unsupported Media Type", "only images are accepted");
        return;
    }
    size_t blen = 0;
    char *bytes = base64_decode(b64, &blen);
    free(data);
    if (!bytes || blen == 0 || blen > 16u * 1024 * 1024) {
        free(bytes);
        web_json_error(fd, "400 Bad Request", "invalid or oversized image payload (16MB max)");
        return;
    }

    char reqname[300] = "";
    (void)json_get_string(body, "name", reqname, sizeof reqname);
    char name[128];
    agent_attach_image_name(reqname, mime, name, sizeof name);

    /* O_EXCL collision loop: never overwrite something already in the workspace. */
    char final[160], full[DSTUDIO_PATH_MAX + 176];
    int wfd = -1;
    for (int i = 0; i < 100; i++) {
        if (i == 0) cstr_copy(final, sizeof final, name);
        else {
            char stem[128];
            cstr_copy(stem, sizeof stem, name);
            char *dot = strrchr(stem, '.');
            const char *ext = "";
            if (dot) { *dot = '\0'; ext = dot + 1; }
            if (ext[0]) snprintf(final, sizeof final, "%s-%d.%s", stem, i + 1, ext);
            else snprintf(final, sizeof final, "%s-%d", stem, i + 1);
        }
        snprintf(full, sizeof full, "%s/%s", dir, final);
        wfd = open(full, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (wfd >= 0 || errno != EEXIST) break;
    }
    if (wfd < 0) {
        free(bytes);
        web_json_error(fd, "500 Internal Server Error", "cannot create the image file");
        return;
    }
    size_t off = 0;
    while (off < blen) {
        ssize_t w = write(wfd, bytes + off, blen - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(wfd);
    free(bytes);
    if (off < blen) {
        unlink(full);
        web_json_error(fd, "500 Internal Server Error", "short write");
        return;
    }

    json_dyn_buf b = {0};
    int okb = json_dyn_printf(&b, "{\"ok\":true,\"bytes\":%lld,\"name\":", (long long)blen) &&
              json_dyn_put_escaped(&b, final) &&
              json_dyn_puts(&b, ",\"rel\":") &&
              json_dyn_printf(&b, "\"./%s\"", final) &&   /* sanitized: no quotes/backslashes */
              json_dyn_puts(&b, ",\"path\":") &&
              json_dyn_put_escaped(&b, full) &&
              json_dyn_puts(&b, "}");
    if (!okb) { free(b.ptr); web_json_error(fd, "500 Internal Server Error", "out of memory"); return; }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
#endif
}

/* POST /api/cowork/attach-file {dir, name, data_uri} — save a supported
 * knowledge-work input into the selected Cowork workspace.  This deliberately
 * rejects executable and macro-enabled Office formats: Cowork reads document
 * data, it never imports executable content. */
#ifndef _WIN32
static int cowork_attachment_name(const char *in, char *out, size_t outsz) {
    const char *base = in ? in : "";
    const char *s1 = strrchr(base, '/');
    const char *s2 = strrchr(base, '\\');
    if (s1) base = s1 + 1;
    if (s2 && s2 + 1 > base) base = s2 + 1;
    char clean[160];
    size_t o = 0;
    for (const char *p = base; *p && o < sizeof clean - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') clean[o++] = (char)c;
        else if (c == ' ') clean[o++] = '-';
    }
    clean[o] = '\0';
    while (clean[0] == '.') memmove(clean, clean + 1, strlen(clean));
    char *dot = strrchr(clean, '.');
    if (!clean[0] || !dot || dot == clean || !dot[1]) return 0;
    char ext[16] = {0};
    size_t j = 0;
    for (const char *p = dot + 1; *p && j < sizeof ext - 1; p++)
        ext[j++] = (char)tolower((unsigned char)*p);
    static const char *const allowed[] = {
        "pdf", "xlsx", "csv", "tsv", "docx", "pptx", "odt", "rtf",
        "txt", "md", "markdown", "html", "htm", "json", "jsonl",
        "yaml", "yml", "xml", "toml", "png", "jpg", "jpeg", "webp",
        "gif", "bmp", "svg", NULL
    };
    int ok = 0;
    for (size_t i = 0; allowed[i]; i++) {
        if (!strcmp(ext, allowed[i])) { ok = 1; break; }
    }
    if (!ok) return 0;
    cstr_copy(out, outsz, clean);
    return out[0] != '\0';
}
#endif

/* forced_dir: a paired LAN device can only write into the shared folder,
 * whatever "dir" it sends. */
static void api_cowork_attach_file(int fd, const char *body, const char *forced_dir) {
#ifdef _WIN32
    (void)body; (void)forced_dir;
    web_json_error(fd, "501 Not Implemented", "not available in the Windows build yet");
#else
    char dir[DSTUDIO_PATH_MAX] = "";
    if (forced_dir) cstr_copy(dir, sizeof dir, forced_dir);
    else if (!json_get_string(body, "dir", dir, sizeof dir)) dir[0] = '\0';
    if (dir[0] != '/') {
        web_json_error(fd, "400 Bad Request", "dir (absolute workspace path) is required");
        return;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        web_json_error(fd, "400 Bad Request", "workspace dir does not exist");
        return;
    }
    char reqname[300] = "", name[192] = "";
    (void)json_get_string(body, "name", reqname, sizeof reqname);
    if (!cowork_attachment_name(reqname, name, sizeof name)) {
        web_json_error(fd, "415 Unsupported Media Type",
                       "unsupported file type; use PDF, XLSX/CSV/TSV, DOCX, PPTX, ODT, text/data or an image");
        return;
    }
    char *data = json_get_string_alloc_rpc(body, "data_uri");
    if (!data || !data[0]) {
        free(data);
        web_json_error(fd, "400 Bad Request", "data_uri is required");
        return;
    }
    const char *b64 = data;
    if (!strncmp(data, "data:", 5)) {
        const char *comma = strchr(data, ',');
        if (!comma) {
            free(data);
            web_json_error(fd, "400 Bad Request", "malformed data URI");
            return;
        }
        b64 = comma + 1;
    }
    size_t blen = 0;
    char *bytes = base64_decode(b64, &blen);
    free(data);
    if (!bytes || blen == 0 || blen > 64u * 1024 * 1024) {
        free(bytes);
        web_json_error(fd, "400 Bad Request", "invalid or oversized file payload (64MB max)");
        return;
    }

    char final[224], full[DSTUDIO_PATH_MAX + 240];
    int wfd = -1;
    for (int i = 0; i < 100; i++) {
        if (i == 0) cstr_copy(final, sizeof final, name);
        else {
            char stem[192];
            cstr_copy(stem, sizeof stem, name);
            char *dot = strrchr(stem, '.');
            const char *ext = "";
            if (dot) { *dot = '\0'; ext = dot + 1; }
            if (ext[0]) snprintf(final, sizeof final, "%s-%d.%s", stem, i + 1, ext);
            else snprintf(final, sizeof final, "%s-%d", stem, i + 1);
        }
        snprintf(full, sizeof full, "%s/%s", dir, final);
        wfd = open(full, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (wfd >= 0 || errno != EEXIST) break;
    }
    if (wfd < 0) {
        free(bytes);
        web_json_error(fd, "500 Internal Server Error", "cannot create the workspace file");
        return;
    }
    size_t off = 0;
    while (off < blen) {
        ssize_t wrote = write(wfd, bytes + off, blen - off);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) break;
        off += (size_t)wrote;
    }
    close(wfd);
    free(bytes);
    if (off < blen) {
        unlink(full);
        web_json_error(fd, "500 Internal Server Error", "short write");
        return;
    }

    json_dyn_buf b = {0};
    int okb = json_dyn_printf(&b, "{\"ok\":true,\"bytes\":%lld,\"name\":", (long long)blen) &&
              json_dyn_put_escaped(&b, final) &&
              json_dyn_puts(&b, ",\"rel\":") &&
              json_dyn_printf(&b, "\"./%s\"", final) &&
              json_dyn_puts(&b, ",\"path\":") &&
              json_dyn_put_escaped(&b, full) &&
              json_dyn_puts(&b, "}");
    if (!okb) {
        free(b.ptr);
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }
    send_json(fd, "200 OK", b.ptr);
    free(b.ptr);
#endif
}

static void api_http_probe_run(int fd, const char *body) {
    char url[2048], method[16];
    method[0] = '\0';
    if (!json_get_string(body, "url", url, sizeof url) || !url[0]) {
        web_json_error(fd, "400 Bad Request", "url is required");
        return;
    }
    if (!web_url_ok(url)) {
        web_json_error(fd, "400 Bad Request", "url must be http or https");
        return;
    }
    if (!json_get_string(body, "method", method, sizeof method) || !method[0]) cstr_copy(method, sizeof method, "HEAD");
    for (char *p = method; *p; p++) *p = (char)toupper((unsigned char)*p);
    if (strcmp(method, "HEAD") && strcmp(method, "GET")) {
        web_json_error(fd, "400 Bad Request", "method must be HEAD or GET");
        return;
    }
#ifdef _WIN32
    web_json_error(fd, "501 Not Implemented", "http probe is not available in the Windows build yet");
    return;
#else
    /* A LAN device gets the checked, pinned address and no blind redirects:
     * a 3xx is returned with its Location, which it may probe in turn. */
    int lan = g_request_from_lan;
    web_pin pin;
    char pin_err[256];
    if (lan && !web_target_pin(url, &pin, pin_err, sizeof pin_err)) {
        web_json_error(fd, "403 Forbidden", pin_err);
        return;
    }
    char *argv[24];
    int n = 0;
    argv[n++] = "curl";
    argv[n++] = "-sS";
    if (!lan) argv[n++] = "-L";
    argv[n++] = !strcmp(method, "HEAD") ? "-I" : "-i";
    argv[n++] = "--max-redirs"; argv[n++] = lan ? "0" : "6";
    if (lan) { argv[n++] = "--proto"; argv[n++] = "=http,https"; argv[n++] = "--resolve"; argv[n++] = pin.resolve; }
    argv[n++] = "--connect-timeout"; argv[n++] = "8";
    argv[n++] = "--max-time"; argv[n++] = "24";
    argv[n++] = "-A"; argv[n++] = "DStudio/1.0";
    argv[n++] = "-w"; argv[n++] = lan ? WEB_PIN_META : "\n__DSTUDIO_CURL_META__%{http_code} %{url_effective}\n";
    argv[n++] = url;
    argv[n] = NULL;

    int st = 0;
    char *raw = web_curl_capture(argv, 30000, &st);
    if (!raw) {
        web_json_error(fd, "500 Internal Server Error", "curl failed to start");
        return;
    }
    int status = 0;
    char final_url[2048] = "";
    if (lan) {
        char ip[64] = "";
        if (!web_pin_meta(raw, &status, ip, sizeof ip) || strcmp(ip, pin.addr)) {
            free(raw);
            web_json_error(fd, "502 Bad Gateway", "the response did not come from the checked address; nothing returned");
            return;
        }
        cstr_copy(final_url, sizeof final_url, url);
    }
    char *marker = lan ? NULL : strstr(raw, "\n__DSTUDIO_CURL_META__");
    if (marker) {
        *marker = '\0';
        const char *meta = marker + strlen("\n__DSTUDIO_CURL_META__");
        char *end = NULL;
        long code = strtol(meta, &end, 10);
        if (code >= 0 && code <= 999) status = (int)code;
        while (end && (*end == ' ' || *end == '\t')) end++;
        if (end) {
            size_t fl = strcspn(end, "\r\n");
            if (fl >= sizeof final_url) fl = sizeof final_url - 1;
            memcpy(final_url, end, fl); final_url[fl] = '\0';
        }
    }

    size_t raw_len = strlen(raw);
    const char *body_start = !strcmp(method, "GET") ? web_last_header_split(raw) : NULL;
    if (!body_start) body_start = raw + raw_len;
    size_t header_len = (size_t)(body_start - raw);
    char *headers = web_strndup_cap(raw, header_len, 160 * 1024);
    char *excerpt = web_strndup_cap(body_start, strlen(body_start), 24000);

    json_dyn_buf out = {0};
    int ok = json_dyn_puts(&out, "{\"ok\":true,\"method\":") &&
             json_dyn_put_escaped(&out, method) &&
             json_dyn_puts(&out, ",\"url\":") &&
             json_dyn_put_escaped(&out, url) &&
             json_dyn_puts(&out, ",\"finalUrl\":") &&
             json_dyn_put_escaped(&out, final_url[0] ? final_url : url) &&
             json_dyn_printf(&out, ",\"status\":%d,\"exitStatus\":%d,\"rawBytes\":%zu,\"headers\":", status, st, raw_len) &&
             json_dyn_put_escaped(&out, headers ? headers : "") &&
             json_dyn_puts(&out, ",\"bodyExcerpt\":") &&
             json_dyn_put_escaped(&out, excerpt ? excerpt : "") &&
             json_dyn_puts(&out, "}");
    free(headers);
    free(excerpt);
    free(raw);
    if (!ok) { free(out.ptr); web_json_error(fd, "500 Internal Server Error", "out of memory"); return; }
    send_json(fd, "200 OK", out.ptr);
    free(out.ptr);
#endif
}

static void api_http_probe(int fd, const char *body) {
#ifdef _WIN32
    api_http_probe_run(fd, body);
    return;
#else
    pid_t pid = fork();
    if (pid < 0) {
        api_http_probe_run(fd, body);
        return;
    }
    if (pid == 0) {
        if (fork() > 0) _exit(0);
        if (g_srv_fd >= 0) close(g_srv_fd);
        if (g_out_fd >= 0) close(g_out_fd);
        if (g_err_fd >= 0) close(g_err_fd);
        if (g_in_fd  >= 0) close(g_in_fd);
        struct timeval tv = { 45, 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        api_http_probe_run(fd, body);
        close(fd);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
#endif
}

#ifndef _WIN32
typedef struct {
    const char *engine;
    char status[16];
    char reason[256];
    int results;
} web_cdp_search_attempt;

static int web_cdp_search_blocked(const char *engine, const char *markdown,
                                  char *reason, size_t reason_cap) {
    if (!markdown || !markdown[0]) {
        snprintf(reason, reason_cap, "no rendered search page");
        return 1;
    }
    int google = engine && !strcmp(engine, "Google");
    if ((google && (web_find_ci(markdown, "google.com/sorry/") ||
                    web_find_ci(markdown, "unusual traffic") ||
                    web_find_ci(markdown, "detected unusual traffic"))) ||
        web_find_ci(markdown, "verify you are human") ||
        web_find_ci(markdown, "captcha challenge")) {
        snprintf(reason, reason_cap, "anti-bot page returned by %s", engine ? engine : "search engine");
        return 1;
    }
    return 0;
}

static void api_web_search_cdp_run(int fd, const char *query) {
    static const char *engines[] = { "Google", "Brave", "Bing", "DuckDuckGo" };
    web_cdp_search_attempt attempts[4] = {0};
    web_source_list per_engine[4] = {0};
    web_source_list merged = {0};
    char *encoded = web_url_encode_query(query);
    if (!encoded) {
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }

    int attempt_count = 0;
    int google_failed = 1;
    int oom = 0;
    for (int i = 0; i < 4; i++) {
        if (i > 0 && !google_failed) break;
        attempts[i].engine = engines[i];
        snprintf(attempts[i].status, sizeof attempts[i].status, "failed");
        attempt_count = i + 1;

        int st = 0;
        char search_url[8192];
        char *search_json = NULL;
        if (i == 0) {
            search_json = web_helper_capture("google_search", "--query", query,
                                             WEB_HELPER_SEARCH_TIMEOUT_MS, &st);
        } else {
            if (i == 1) snprintf(search_url, sizeof search_url,
                                 "https://search.brave.com/search?q=%s&source=web", encoded);
            else if (i == 2) snprintf(search_url, sizeof search_url,
                                      "https://www.bing.com/search?q=%s", encoded);
            else snprintf(search_url, sizeof search_url,
                          "https://duckduckgo.com/?q=%s&ia=web", encoded);
            search_json = web_helper_capture("visit_page", "--url", search_url,
                                             WEB_HELPER_SEARCH_TIMEOUT_MS, &st);
        }
        char *search_err = search_json ? json_get_string_alloc(search_json, "error") : NULL;
        char *search_md = search_json ? json_get_string_alloc(search_json, "markdown") : NULL;
        int blocked = web_cdp_search_blocked(engines[i], search_md,
                                             attempts[i].reason, sizeof attempts[i].reason);
        if (!blocked) {
            if (!web_sources_parse_links(search_md, &per_engine[i])) {
                oom = 1;
            } else {
                if (i == 2) web_sources_normalize_bing_redirects(&per_engine[i]);
                else web_sources_keep_external_search_results(&per_engine[i]);
                attempts[i].results = per_engine[i].len;
                if (per_engine[i].len > 0) {
                    snprintf(attempts[i].status, sizeof attempts[i].status, "ok");
                    snprintf(attempts[i].reason, sizeof attempts[i].reason,
                             "%d external result links rendered via CDP", per_engine[i].len);
                } else {
                    snprintf(attempts[i].reason, sizeof attempts[i].reason,
                             "rendered page contained no external result links");
                }
            }
        } else if (search_err && search_err[0]) {
            snprintf(attempts[i].reason, sizeof attempts[i].reason, "%s", search_err);
        } else if (st == 124) {
            snprintf(attempts[i].reason, sizeof attempts[i].reason, "CDP search timed out");
        }
        if (i == 0) google_failed = strcmp(attempts[i].status, "ok") != 0;
        free(search_json); free(search_err); free(search_md);
        if (oom) break;
    }
    free(encoded);

    int first_engine = google_failed ? 1 : 0;
    int last_engine = google_failed ? attempt_count : 1;
    for (int rank = 0; !oom && rank < 16 && merged.len < 24; rank++) {
        for (int i = first_engine; i < last_engine && merged.len < 24; i++) {
            if (rank < per_engine[i].len &&
                !web_sources_append_unique(&merged, &per_engine[i].items[rank])) oom = 1;
        }
    }

    if (oom) {
        for (int i = 0; i < 4; i++) web_sources_free(&per_engine[i]);
        web_sources_free(&merged);
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }
    if (merged.len == 0) {
        char msg[768] = "CDP search failed";
        size_t used = strlen(msg);
        for (int i = 0; i < attempt_count && used + 8 < sizeof msg; i++) {
            int n = snprintf(msg + used, sizeof msg - used, "%s%s: %s",
                             i ? "; " : " — ", attempts[i].engine,
                             attempts[i].reason[0] ? attempts[i].reason : "no results");
            if (n < 0 || (size_t)n >= sizeof msg - used) break;
            used += (size_t)n;
        }
        for (int i = 0; i < 4; i++) web_sources_free(&per_engine[i]);
        web_sources_free(&merged);
        web_json_error(fd, "502 Bad Gateway", msg);
        return;
    }

    const char *provider = google_failed
        ? "Brave + Bing + DuckDuckGo via CDP"
        : "Google Search via CDP";
    char *result_md = web_sources_markdown(query, &merged, provider);
    if (!result_md) {
        for (int i = 0; i < 4; i++) web_sources_free(&per_engine[i]);
        web_sources_free(&merged);
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }

    json_dyn_buf out = {0};
    int ok = json_dyn_puts(&out, "{\"ok\":true,\"query\":") &&
             json_dyn_put_escaped(&out, query) &&
             json_dyn_puts(&out, ",\"provider\":") &&
             json_dyn_put_escaped(&out, provider) &&
             json_dyn_puts(&out, ",\"fallback\":") &&
             json_dyn_puts(&out, google_failed ? "true" : "false") &&
             json_dyn_puts(&out, ",\"cdpOnly\":true,\"attempts\":[");
    for (int i = 0; ok && i < attempt_count; i++) {
        ok = json_dyn_puts(&out, i ? ",{" : "{") &&
             json_dyn_puts(&out, "\"engine\":") &&
             json_dyn_put_escaped(&out, attempts[i].engine) &&
             json_dyn_puts(&out, ",\"status\":") &&
             json_dyn_put_escaped(&out, attempts[i].status) &&
             json_dyn_puts(&out, ",\"reason\":") &&
             json_dyn_put_escaped(&out, attempts[i].reason) &&
             json_dyn_puts(&out, ",\"results\":") &&
             json_dyn_printf(&out, "%d", attempts[i].results) &&
             json_dyn_puts(&out, "}");
    }
    if (ok) ok = json_dyn_puts(&out, "],\"markdown\":") &&
                 json_dyn_put_escaped(&out, result_md) &&
                 json_dyn_puts(&out, ",\"sources\":[");
    for (int i = 0; ok && i < merged.len; i++) {
        ok = json_dyn_puts(&out, i ? ",{" : "{") &&
             json_dyn_puts(&out, "\"title\":") &&
             json_dyn_put_escaped(&out, merged.items[i].title) &&
             json_dyn_puts(&out, ",\"url\":") &&
             json_dyn_put_escaped(&out, merged.items[i].url) &&
             json_dyn_puts(&out, ",\"content\":") &&
             json_dyn_put_escaped(&out, merged.items[i].title) &&
             json_dyn_puts(&out, "}");
    }
    if (ok) ok = json_dyn_puts(&out, "]}");
    free(result_md);
    for (int i = 0; i < 4; i++) web_sources_free(&per_engine[i]);
    web_sources_free(&merged);
    if (!ok) {
        free(out.ptr);
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }
    send_json(fd, "200 OK", out.ptr);
    free(out.ptr);
}
#endif

static void api_web_search_run(int fd, const char *body) {
    char query[2048];
    if (!json_get_string(body, "query", query, sizeof query) || !query[0]) {
        web_json_error(fd, "400 Bad Request", "query is required");
        return;
    }
#ifdef _WIN32
    web_json_error(fd, "501 Not Implemented", "web search helper is not available in the Windows build yet");
    return;
#else
    int cdp_only = json_get_bool(body, "cdpOnly");
    if (cdp_only) {
        api_web_search_cdp_run(fd, query);
        return;
    }
    int prefer_fallback = json_get_bool(body, "preferFallback");
    int st = 0;
    char *search_json = prefer_fallback ? NULL :
        web_helper_capture("google_search", "--query", query, WEB_HELPER_SEARCH_TIMEOUT_MS, &st);
    char *search_err = search_json ? json_get_string_alloc(search_json, "error") : NULL;
    char *search_md = search_json ? json_get_string_alloc(search_json, "markdown") : NULL;
    web_source_list sources = {0};
    if (search_md && !web_sources_parse_links(search_md, &sources)) {
        free(search_json); free(search_err); free(search_md);
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }
    /* Google occasionally serves an anti-bot page to the browser helper. A
     * successful helper response with zero links is not a successful search:
     * transparently use DuckDuckGo HTML and merge its result links. */
    int google_blocked = search_md && (
        web_find_ci(search_md, "google.com/sorry/") ||
        web_find_ci(search_md, "unusual traffic") ||
        web_find_ci(search_md, "detected unusual traffic"));
    int fallback_used = prefer_fallback || !search_md || google_blocked || sources.len < 3;
    char primary_err[256] = "";
    char fallback_err[256] = "";
    char secondary_err[256] = "";
    int brave_down = 0, duck_down = 0, bing_down = 0;
    const char *fallback_provider = "Brave fallback";
    if (fallback_used) {
        int brave_ok = web_brave_search(query, &sources, primary_err, sizeof primary_err, &brave_down);
        if (!brave_ok || sources.len < 3) {
            int duck_ok = web_duckduckgo_search(query, &sources, fallback_err, sizeof fallback_err, &duck_down);
            if (duck_ok) fallback_provider = brave_ok ? "Brave + DuckDuckGo fallback" : "DuckDuckGo fallback";
        }
        if (sources.len < 3) {
            if (web_bing_rss_search(query, &sources, secondary_err, sizeof secondary_err, &bing_down)) {
                fallback_provider = sources.len > 10 ? "Multi-provider fallback" : "Bing RSS fallback";
            }
        }
    }
    if (sources.len == 0) {
        /* Every provider failed at the transfer itself (offline, DNS, proxy,
         * refused): say so first instead of reporting an empty result list. */
        int offline = brave_down && duck_down && bing_down;
        char msg[1024];
        snprintf(msg, sizeof msg, "%s%s%s%s%s%s%s%s%s%s",
                 offline ? "No web search provider could be reached; check the internet connection. Details: " : "",
                 search_err && search_err[0] ? search_err :
                 (!search_json || !search_json[0] ? "web search helper failed to start" : "browser search returned no links"),
                 primary_err[0] ? "; primary fallback failed: " : "",
                 primary_err,
                 fallback_err[0] ? "; fallback failed: " : "",
                 fallback_err,
                 secondary_err[0] ? "; secondary fallback failed: " : "",
                 secondary_err,
                 st == 124 ? "; browser search timed out" : "",
                 google_blocked ? "; browser search was blocked" : "");
        free(search_json); free(search_err); free(search_md); web_sources_free(&sources);
        web_json_error(fd, "502 Bad Gateway", msg);
        return;
    }
    const char *provider = prefer_fallback ? fallback_provider :
        fallback_used ? (fallback_provider[0] == 'B' && fallback_provider[1] == 'r'
          ? "browser + Brave fallback" : fallback_provider) : "browser";
    char *result_md = fallback_used ? web_sources_markdown(query, &sources, provider) : search_md;
    if (!result_md) {
        free(search_json); free(search_err); free(search_md); web_sources_free(&sources);
        web_json_error(fd, "500 Internal Server Error", "out of memory");
        return;
    }
    json_dyn_buf out = {0};
    int ok = json_dyn_puts(&out, "{\"ok\":true,\"query\":") &&
             json_dyn_put_escaped(&out, query) &&
             json_dyn_puts(&out, ",\"provider\":") &&
             json_dyn_put_escaped(&out, provider) &&
             json_dyn_puts(&out, ",\"fallback\":") &&
             json_dyn_puts(&out, fallback_used ? "true" : "false") &&
             json_dyn_puts(&out, ",\"cdpOnly\":") &&
             json_dyn_puts(&out, "false") &&
             json_dyn_puts(&out, ",\"markdown\":") &&
             json_dyn_put_escaped(&out, result_md) &&
             json_dyn_puts(&out, ",\"sources\":[");
    for (int i = 0; ok && i < sources.len; i++) {
        ok = json_dyn_puts(&out, i ? ",{" : "{") &&
             json_dyn_puts(&out, "\"title\":") &&
             json_dyn_put_escaped(&out, sources.items[i].title) &&
             json_dyn_puts(&out, ",\"url\":") &&
             json_dyn_put_escaped(&out, sources.items[i].url) &&
             json_dyn_puts(&out, ",\"content\":") &&
             json_dyn_put_escaped(&out, sources.items[i].content ? sources.items[i].content : sources.items[i].title);
        if (ok) ok = json_dyn_puts(&out, "}");
    }
    if (ok) ok = json_dyn_puts(&out, "]}");
    if (result_md != search_md) free(result_md);
    free(search_json); free(search_err); free(search_md); web_sources_free(&sources);
    if (!ok) { free(out.ptr); web_json_error(fd, "500 Internal Server Error", "out of memory"); return; }
    send_json(fd, "200 OK", out.ptr);
    free(out.ptr);
#endif
}

static void api_web_read_run(int fd, const char *body) {
    char url[2048];
    if (!json_get_string(body, "url", url, sizeof url) || !url[0]) {
        web_json_error(fd, "400 Bad Request", "url is required");
        return;
    }
    if (!web_url_ok(url)) {
        web_json_error(fd, "400 Bad Request", "url must be http or https");
        return;
    }
#ifdef _WIN32
    web_json_error(fd, "501 Not Implemented", "web read helper is not available in the Windows build yet");
    return;
#else
    int cdp_only = json_get_bool(body, "cdpOnly");
    int include_image = json_get_bool(body, "includeImage");
    int st = 0;
    int fallback_used = 0;
    if (g_request_from_lan) {
        /* A LAN device: pinned curl only (see web_lan_visit_page). */
        char lan_err[512] = "";
        int forbidden = 0;
        char *md = web_lan_visit_page(url, &forbidden, lan_err, sizeof lan_err);
        if (!md) { web_json_error(fd, forbidden ? "403 Forbidden" : "502 Bad Gateway", lan_err); return; }
        char *excerpt = web_markdown_excerpt(md, 24000);
        char *title = web_markdown_title(md);
        json_dyn_buf out = {0};
        int ok = json_dyn_puts(&out, "{\"ok\":true,\"url\":") && json_dyn_put_escaped(&out, url) &&
                 json_dyn_puts(&out, ",\"canonicalUrl\":") && json_dyn_put_escaped(&out, url) &&
                 json_dyn_puts(&out, ",\"title\":") && json_dyn_put_escaped(&out, title ? title : "Page") &&
                 json_dyn_puts(&out, ",\"sourceKind\":") &&
                 json_dyn_put_escaped(&out, web_guess_source_kind(url, title ? title : "", excerpt ? excerpt : "")) &&
                 json_dyn_puts(&out, ",\"reader\":\"curl\",\"cdpOnly\":false,\"markdown\":") && json_dyn_put_escaped(&out, md) &&
                 json_dyn_puts(&out, ",\"excerpt\":") && json_dyn_put_escaped(&out, excerpt ? excerpt : "") &&
                 json_dyn_printf(&out, ",\"metadata\":{\"markdownChars\":%zu,\"fallback\":true},\"warnings\":[", strlen(md)) &&
                 json_dyn_put_escaped(&out, "read for a LAN device without the browser (no JavaScript rendering)") &&
                 json_dyn_puts(&out, "]}");
        free(md); free(excerpt); free(title);
        if (!ok) { free(out.ptr); web_json_error(fd, "500 Internal Server Error", "out of memory"); return; }
        send_json(fd, "200 OK", out.ptr);
        free(out.ptr);
        return;
    }
    char *visit_json = web_helper_capture(include_image ? "visit_page_visual" : "visit_page", "--url", url, WEB_HELPER_VISIT_TIMEOUT_MS, &st);
    char *visit_err = visit_json ? json_get_string_alloc(visit_json, "error") : NULL;
    char *visit_md = visit_json ? json_get_string_alloc(visit_json, "markdown") : NULL;
    if (!visit_md && !cdp_only) {
        char curl_err[256] = "";
        visit_md = web_curl_visit_page(url, curl_err, sizeof curl_err);
        if (visit_md) {
            fallback_used = 1;
        } else {
            /* The page's own failure (unreachable, HTTP 403/404/5xx) leads;
             * the browser reader's reason follows as context. */
            char msg[768];
            snprintf(msg, sizeof msg, "%s%s%s",
                     curl_err[0] ? curl_err : "the page could not be read",
                     "; browser reader: ",
                     visit_err && visit_err[0] ? visit_err :
                     (visit_json && visit_json[0] ? "visit_page returned no markdown" : "web read helper failed to start"));
            free(visit_json); free(visit_err);
            web_json_error(fd, st == 0 ? "502 Bad Gateway" : "500 Internal Server Error", msg);
            return;
        }
    }
    if (!visit_md) {
        char msg[768];
        snprintf(msg, sizeof msg, "%s%s",
                 visit_err && visit_err[0] ? visit_err :
                 (visit_json && visit_json[0]
                    ? "CDP visit_page returned no markdown"
                    : "CDP web read helper failed to start"),
                 st == 124 ? "; CDP page read timed out" : "");
        free(visit_json); free(visit_err);
        web_json_error(fd, st == 0 ? "502 Bad Gateway" : "500 Internal Server Error", msg);
        return;
    }
    char *excerpt = web_markdown_excerpt(visit_md, 24000);
    char *title = web_markdown_title(visit_md);
    char *canonical = web_markdown_canonical_url(visit_md, url);
    const char *source_kind = web_guess_source_kind(canonical ? canonical : url, title ? title : "", excerpt ? excerpt : "");

    json_dyn_buf out = {0};
    int ok = json_dyn_puts(&out, "{\"ok\":true,\"url\":") &&
             json_dyn_put_escaped(&out, url) &&
             json_dyn_puts(&out, ",\"canonicalUrl\":") &&
             json_dyn_put_escaped(&out, canonical ? canonical : url) &&
             json_dyn_puts(&out, ",\"title\":") &&
             json_dyn_put_escaped(&out, title ? title : "Page") &&
             json_dyn_puts(&out, ",\"sourceKind\":") &&
             json_dyn_put_escaped(&out, source_kind) &&
             json_dyn_puts(&out, ",\"reader\":") &&
             json_dyn_put_escaped(&out, fallback_used ? "curl" : "browser") &&
             json_dyn_puts(&out, ",\"cdpOnly\":") &&
             json_dyn_puts(&out, cdp_only ? "true" : "false") &&
             json_dyn_puts(&out, ",\"markdown\":") &&
             json_dyn_put_escaped(&out, visit_md) &&
             json_dyn_puts(&out, ",\"excerpt\":") &&
             json_dyn_put_escaped(&out, excerpt ? excerpt : "") &&
             web_append_visual_result(&out, visit_json, include_image, fallback_used, canonical ? canonical : url) &&
             json_dyn_puts(&out, ",\"metadata\":{") &&
             json_dyn_puts(&out, "\"markdownChars\":") &&
             json_dyn_printf(&out, "%zu", strlen(visit_md)) &&
             json_dyn_puts(&out, ",\"excerptChars\":") &&
             json_dyn_printf(&out, "%zu", excerpt ? strlen(excerpt) : 0) &&
             json_dyn_puts(&out, ",\"fallback\":") &&
             json_dyn_puts(&out, fallback_used ? "true" : "false") &&
             json_dyn_puts(&out, "},\"warnings\":[") &&
             (fallback_used
                ? (json_dyn_put_escaped(&out, "browser helper failed; used curl fallback"))
                : 1) &&
             json_dyn_puts(&out, "]") &&
             json_dyn_puts(&out, "}");
    free(visit_json); free(visit_err); free(visit_md); free(excerpt); free(title); free(canonical);
    if (!ok) { free(out.ptr); web_json_error(fd, "500 Internal Server Error", "out of memory"); return; }
    send_json(fd, "200 OK", out.ptr);
    free(out.ptr);
#endif
}

static void api_web_read(int fd, const char *body) {
#ifdef _WIN32
    api_web_read_run(fd, body);
    return;
#else
    pid_t pid = fork();
    if (pid < 0) {
        api_web_read_run(fd, body);
        return;
    }
    if (pid == 0) {
        if (fork() > 0) _exit(0);
        if (g_srv_fd >= 0) close(g_srv_fd);
        if (g_out_fd >= 0) close(g_out_fd);
        if (g_err_fd >= 0) close(g_err_fd);
        if (g_in_fd  >= 0) close(g_in_fd);
        struct timeval tv = { 120, 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        api_web_read_run(fd, body);
        close(fd);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
#endif
}

/* POST /api/web-search {query} — zero-dependency web search for Chat. It reuses
 * ds4-agent's built-in Chrome/CDP web subsystem through a helper mode that does
 * not load the model. */
static void api_web_search(int fd, const char *body) {
#ifdef _WIN32
    api_web_search_run(fd, body);
    return;
#else
    pid_t pid = fork();
    if (pid < 0) {
        api_web_search_run(fd, body);
        return;
    }
    if (pid == 0) {
        if (fork() > 0) _exit(0);
        if (g_srv_fd >= 0) close(g_srv_fd);
        if (g_out_fd >= 0) close(g_out_fd);
        if (g_err_fd >= 0) close(g_err_fd);
        if (g_in_fd  >= 0) close(g_in_fd);
        struct timeval tv = { 300, 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        api_web_search_run(fd, body);
        close(fd);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
#endif
}

/* Reverse-proxy for the engine's OpenAI API under /v1. The app normally talks to
 * serve same-origin; a LAN client app can also point baseUrl at another DStudio
 * host and use this proxy with CORS. The engine itself stays loopback-only. A
 * long chat completion would block serve's single-threaded loop, so the relay
 * runs in a double-forked (zombie-free) child that streams the response; it reads
 * the full request body itself, bypassing the small BODY_MAX used by /api. `req`
 * holds the request line + headers + the body bytes already buffered. */
static int connect_loopback_with_retry(int port, int attempts, int delay_ms) {
    for (int attempt = 0; attempt < attempts; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
#ifdef _WIN32
            int tv = 1000;
            (void)setsockopt((SOCKET)(intptr_t)fd, SOL_SOCKET, SO_RCVTIMEO,
                             (const char *)&tv, sizeof tv);
            (void)setsockopt((SOCKET)(intptr_t)fd, SOL_SOCKET, SO_SNDTIMEO,
                             (const char *)&tv, sizeof tv);
#else
            struct timeval tv = { 1, 0 };
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof addr);
            addr.sin_family = AF_INET;
            addr.sin_port = htons((uint16_t)port);
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
            /* ponytail: Windows retries SYN on a refused loopback port for ~2 s,
             * which froze the single-threaded server for ~50 s when no engine ran.
             * Non-blocking connect with a 250 ms cap instead. */
            u_long nb = 1;
            ioctlsocket((SOCKET)(intptr_t)fd, FIONBIO, &nb);
            int okc = connect((SOCKET)(intptr_t)fd, (struct sockaddr *)&addr, sizeof addr) == 0;
            if (!okc && WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set wr, ex; FD_ZERO(&wr); FD_ZERO(&ex);
                FD_SET((SOCKET)(intptr_t)fd, &wr); FD_SET((SOCKET)(intptr_t)fd, &ex);
                struct timeval ctv = { 0, 250000 };
                okc = select(0, NULL, &wr, &ex, &ctv) > 0 && FD_ISSET((SOCKET)(intptr_t)fd, &wr);
            }
            nb = 0;
            ioctlsocket((SOCKET)(intptr_t)fd, FIONBIO, &nb);
            if (okc) return fd;
#else
            if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0) return fd;
#endif
            close(fd);
        }
        if (attempt + 1 < attempts) usleep((unsigned int)delay_ms * 1000u);
    }
    return -1;
}

/* The platform owns the relay's lifetime. The wire exchange is shared: arm
 * cancellation before sending work, upload the buffered body and its remainder,
 * then preserve the engine's response bytes through the existing relay. */
static void relay_engine_exchange(int client_fd, int engine_fd, int engine_port,
                                  const char *method, const char *path,
                                  const char *body, size_t buffered, size_t clen, int cors) {
    /* The HTTP parser accepts a 1023-byte path and a 7-byte method. Leave room
     * for every forwarded header, and never send snprintf's truncated length. */
    char head[1280];
    int hn = (clen > 0)
        ? snprintf(head, sizeof head,
            "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAccept: text/event-stream\r\n"
            "Content-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
            method, path, engine_port, clen)
        : snprintf(head, sizeof head,
            "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
            method, path, engine_port);
    if (hn <= 0 || (size_t)hn >= sizeof head) return;
    if (!model_socket_abort_on_close(engine_fd, 1) || send_all(engine_fd, head, (size_t)hn) != 0) return;
    if (buffered && send_all(engine_fd, body, buffered) != 0) return;
    char buf[16384];
    size_t left = clen > buffered ? clen - buffered : 0;
    while (left > 0) {
        ssize_t n = recv(client_fd, buf, left < sizeof buf ? left : sizeof buf, 0);
        if (n <= 0 || send_all(engine_fd, buf, (size_t)n) != 0) return;
        left -= (size_t)n;
    }
    relay_engine_response(client_fd, engine_fd, cors);
}

static void api_v1_proxy(int client_fd, const char *method, const char *path,
                         const char *req, size_t got, size_t header_len, size_t clen) {
    int cors = !client_is_loopback(client_fd) && g_cors_origin[0];
    const int owned_qwen = resident_running() || model_file_is_resident(current_model_rel());
    if (owned_qwen) {
        resident_tick();
        if (!resident_ready() || !g_ready) {
            send_json(client_fd, "503 Service Unavailable", "{\"error\":{\"message\":\"The llama.cpp model is not ready\",\"code\":\"model_not_ready\"}}");
            return;
        }
    }
    int eport = (g_mode == ENGINE_SERVER) ? g_cfg.port : engine_port_default();
    if (owned_qwen) eport = g_resident.spec.cfg.port;
    /* A completion outside the model relay rewrites the slot unseen. */
    if (owned_qwen && !strcmp(method, "POST")) kvs_completion_admitted(0);
    const char *eport_env = getenv("DS4UI_ENGINE_PORT");  /* override the engine port */
    if (!owned_qwen && eport_env && eport_env[0]) { int p = atoi(eport_env); if (p > 0 && p < 65536) eport = p; }
    /* ds4 is a single local inference engine. Immediately after a long response
     * its accept loop can be momentarily unavailable; one failed connect must
     * not turn that normal handoff into a false "engine is not running" error.
     * Only one attempt runs here, on the interactive owner: retrying with
     * sleeps (up to 2.4 s) blocked /api/status and every other control request
     * whenever no Chat engine listened, e.g. beside an Agent/Cowork/Design
     * session. The remaining attempts run in the relay below. */
    /* llama-server has its own responsive HTTP acceptor; connect in the relay, never
     * sleep/retry on the interactive owner. Its endpoint cannot be redirected
     * by the legacy DS4 port override. */
    const char *not_running = "{\"error\":{\"message\":\"the local ds4 engine is not running\"}}";
#ifdef _WIN32
    int efd = owned_qwen ? -1 : connect_loopback_with_retry(eport, 3, 100);
    if (efd < 0 && !owned_qwen) {
        dstudio_log_event("error", "proxy", 0, "/v1 proxy could not connect to local engine port %d", eport);
        if (cors) send_response_hdrs(client_fd, "503 Service Unavailable", "application/json; charset=utf-8",
                                     not_running, strlen(not_running), 0, cors_headers());
        else send_json(client_fd, "503 Service Unavailable", not_running);
        return;
    }
#else
    int efd = owned_qwen ? -1 : connect_loopback_with_retry(eport, 1, 0);
    const int retry_in_relay = !owned_qwen && efd < 0;
    if (retry_in_relay)
        dstudio_log_event("warn", "proxy", 0, "/v1 proxy: local engine port %d refused the first connection; the relay retries", eport);
#endif
#ifdef _WIN32
    relay_engine_exchange(client_fd, efd, eport, method, path,
                          req + header_len, got - header_len, clen, cors);
    close(efd);
    return;
#else
    pid_t pid = fork();
    if (pid < 0) { close(efd); send_json(client_fd, "500 Internal Server Error", "{\"error\":\"proxy fork\"}"); return; }
    if (pid == 0) {
        if (fork() > 0) _exit(0);   /* double-fork: the relay is reparented + auto-reaped */
        /* the relay only needs efd + client_fd; drop the inherited serve fds */
        if (g_srv_fd >= 0) close(g_srv_fd);
        if (g_out_fd >= 0) close(g_out_fd);
        if (g_err_fd >= 0) close(g_err_fd);
        if (g_in_fd  >= 0) close(g_in_fd);
        if (owned_qwen) {
            efd = connect_loopback_with_retry(eport, 1, 0);
            if (efd < 0) {
                send_json(client_fd, "503 Service Unavailable", "{\"error\":{\"message\":\"The llama.cpp endpoint disconnected\",\"code\":\"model_disconnected\"}}");
                close(client_fd); _exit(1);
            }
        } else if (retry_in_relay) {
            efd = connect_loopback_with_retry(eport, 24, 100);
            if (efd < 0) {
                fprintf(stderr, "proxy: /v1 could not connect to local engine port %d\n", eport);
                if (cors) send_response_hdrs(client_fd, "503 Service Unavailable", "application/json; charset=utf-8",
                                             not_running, strlen(not_running), 0, cors_headers());
                else send_json(client_fd, "503 Service Unavailable", not_running);
                close(client_fd); _exit(1);
            }
        }
        struct timeval tv = { 600, 0 };
        (void)setsockopt(efd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        (void)setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        relay_engine_exchange(client_fd, efd, eport, method, path,
                              req + header_len, got - header_len, clen, cors);
        close(efd);
        close(client_fd);
        _exit(0);
    }
    waitpid(pid, NULL, 0);   /* reap the immediately-exiting first child */
    if (efd >= 0) close(efd); /* parent's copy; the relay grandchild has its own */
#endif
}

static int read_request_body_alloc(int fd, const char *req, size_t got, size_t header_len,
                                   long clen, long max_len, const char *too_large_msg,
                                   char **out, size_t *out_len) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (clen < 0 || clen > max_len) {
        send_text(fd, "413 Payload Too Large", too_large_msg, 0);
        return 0;
    }
    char *buf = malloc((size_t)clen + 1);
    if (!buf) {
        send_json(fd, "500 Internal Server Error", "{\"ok\":false}");
        return 0;
    }
    size_t have = got > header_len ? got - header_len : 0;
    if (have > (size_t)clen) have = (size_t)clen;
    if (have) memcpy(buf, req + header_len, have);
    size_t off = have, left = (size_t)clen - have;
    while (left > 0) {
        ssize_t n = recv(fd, buf + off, left, 0);
        if (n <= 0) break;
        off += (size_t)n;
        left -= (size_t)n;
    }
    if (left > 0) {
        free(buf);
        send_text(fd, "400 Bad Request", "body read incomplete\n", 0);
        return 0;
    }
    buf[off] = '\0';
    if (out) *out = buf;
    else free(buf);
    if (out_len) *out_len = off;
    return 1;
}

/* GSA and RSA advance only on the native runtime's structured gsa_phase event
 * (its gsa_submit_phase tool). pi and OpenCode have no such tool, so a run
 * started on them could never save a phase: refuse it before any preparation. */
static int workflow_needs_dstudio_agent(int fd) {
    if (g_mode != ENGINE_AGENT || g_child <= 0 || !g_harness[0]) return 0;
    char out[400];
    snprintf(out, sizeof out, "{\"ok\":false,\"code\":\"workflow_needs_dstudio_agent\",\"error\":"
             "\"GSA and RSA need DStudio's own Agent: %s cannot submit their structured phase results. "
             "Choose DStudio in Settings > Harnesses and start Agent again.\"}", g_harness);
    send_json(fd, "409 Conflict", out);
    return 1;
}

static int route_post_api(int fd, const char *path, const char *body) {
    /* Launch preparation reads these exact assets/checkouts. Other engine
     * mutations wait for that attempt; status and the current model keep working. */
    if (launch_preparation_busy() && (!strcmp(path, "/api/engine/checkout") ||
        !strcmp(path, "/api/webdir") || !strcmp(path, "/api/updates/run") ||
        !strcmp(path, "/api/ds4/setup") || !strcmp(path, "/api/laguna/setup") ||
        !strcmp(path, "/api/setup/content") || !strcmp(path, "/api/user-skills") ||
        !strcmp(path, "/api/user-skills/delete"))) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"launch_busy\",\"error\":\"Wait for the pending launch or cancel it before changing engine files\"}"); return 409;
    }
    if (g_child_stop_requested && (!strcmp(path, "/api/agent/send") ||
        !strcmp(path, "/api/agent/steer") || !strcmp(path, "/api/design/session"))) {
        send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"engine_stopping\",\"error\":\"The engine is stopping\"}"); return 409;
    }
    if (!strcmp(path, "/api/start/cancel")) { api_launch_cancel(fd, body); return 200; }
    if (!strcmp(path, "/api/agent/steer")) { api_steer(fd, body); return 200; }
    if (!strcmp(path, "/api/agent/steer/cancel")) { api_steer_cancel(fd, body); return 200; }
    if (!strcmp(path, "/api/agent/steer/status")) { api_steer_status(fd); return 200; }
    if (!strcmp(path, "/api/agent/steer/pull")) { api_steer_pull(fd, body); return 200; }
    if (path_eq_clean(path, "/api/pdf/evidence")) { api_pdf_evidence(fd, body); return 200; }
    if (!strcmp(path, "/api/task-graph/create")) return api_dtg_create(fd, body);
    if (!strcmp(path, "/api/task-graph/validate")) return api_dtg_validate(fd, body);
    if (!strcmp(path, "/api/task-graph/approve")) return api_dtg_graph_mutation(fd, body, dtg_scheduler_approve_graph);
    if (!strcmp(path, "/api/task-graph/start")) return api_dtg_graph_mutation(fd, body, dtg_scheduler_start);
    if (!strcmp(path, "/api/task-graph/pause")) return api_dtg_graph_mutation(fd, body, dtg_scheduler_pause);
    if (!strcmp(path, "/api/task-graph/resume")) return api_dtg_graph_mutation(fd, body, dtg_scheduler_resume);
    if (!strcmp(path, "/api/task-graph/cancel")) return api_dtg_graph_mutation(fd, body, dtg_scheduler_cancel);
    if (!strcmp(path, "/api/task-graph/node/retry")) return api_dtg_node_mutation(fd, body, dtg_scheduler_retry_node);
    if (!strcmp(path, "/api/task-graph/node/skip")) return api_dtg_node_mutation(fd, body, dtg_scheduler_skip_node);
    if (!strcmp(path, "/api/task-graph/node/approve")) return api_dtg_node_mutation(fd, body, dtg_scheduler_approve_node);
    if (!strcmp(path, "/api/task-graph/node/cancel")) return api_dtg_node_mutation(fd, body, dtg_node_cancel);
    if (!strcmp(path, "/api/task-graph/node/undo")) return api_dtg_node_mutation(fd, body, dtg_node_undo);
    if (!strcmp(path, "/api/start"))       { api_start(fd, body); return 200; }
    if (!strcmp(path, "/api/lan/cowork"))  { api_lan_cowork(fd, "POST", body); return 200; }
    if (!strcmp(path, "/api/lan/cowork/revoke")) { api_lan_cowork_revoke(fd, body); return 200; }
    if (!strcmp(path, "/api/lan/cowork/pair")) { api_lan_cowork_pair(fd, body); return 200; }
    if (!strcmp(path, "/api/user-skills/delete")) { api_user_skill_delete(fd, body); return 200; }
    if (!strcmp(path, "/api/user-skills")) { api_user_skill_save(fd, body); return 200; }
    if (!strcmp(path, "/api/gsa/tools/install")) { api_gsa_tools_install(fd); return 200; }
    if (!strcmp(path, "/api/updates/run")) { api_updates_run(fd, body); return 200; }
    if (!strcmp(path, "/api/iogpu-wired-limit")) { api_iogpu_wired_limit(fd, body); return 200; }
    if (!strcmp(path, "/api/gsa/start"))   { if (workflow_needs_dstudio_agent(fd)) return 409; api_gsa_start(fd, body); return 200; }
    if (!strcmp(path, "/api/gsa/phase"))   { api_gsa_phase(fd, body); return 200; }
    if (!strcmp(path, "/api/rsa/start"))   { if (workflow_needs_dstudio_agent(fd)) return 409; api_rsa_start(fd, body); return 200; }
    if (!strcmp(path, "/api/rsa/phase"))   { api_rsa_phase(fd, body); return 200; }
    if (!strcmp(path, "/api/orchestrator/config")) { api_orch_config(fd, body); return 200; }
    if (!strcmp(path, "/api/orchestrator/submit")) { api_orch_submit(fd, body); return 200; }
    if (!strcmp(path, "/api/orchestrator/cancel")) { api_orch_cancel(fd, body); return 200; }
    if (!strcmp(path, "/api/stop"))        { api_stop(fd); return 200; }
    if (!strcmp(path, "/api/agent/send"))  { api_agent_send(fd, body); return 200; }
    if (!strcmp(path, "/api/agent/interrupt")) { api_agent_interrupt(fd, body); return 200; }
    if (!strcmp(path, "/api/design/session")) { api_design_session(fd, body); return 200; }
    if (!strcmp(path, "/api/design/clean")) { api_design_clean(fd); return 200; }
    if (!strcmp(path, "/api/design/import")) { api_design_import(fd, body); return 200; }
    if (!strcmp(path, "/api/model/download")) { api_model_download(fd, body); return 200; }
    if (!strcmp(path, "/api/harness/install")) { api_harness_install(fd, body); return 200; }
    if (!strcmp(path, "/api/harness/install/cancel")) { api_harness_install_cancel(fd); return 200; }
    if (!strcmp(path, "/api/model/download/stop")) { api_model_download_stop(fd); return 200; }
    if (!strcmp(path, "/api/model/folder/open")) { api_model_folder_open(fd, body); return 200; }
    if (!strcmp(path, "/api/model/partials/delete")) { api_model_partials_delete(fd, body); return 200; }
    if (!strcmp(path, "/api/agent/fs/list")) { api_agent_fs_list(fd, body); return 200; }
    if (!strcmp(path, "/api/agent/fs/read")) { api_agent_fs_read(fd, body); return 200; }
    /* Normally reached through the dedicated large-body branch in handle_connection. */
    if (!strcmp(path, "/api/agent/fs/write")) { api_agent_fs_write(fd, body); return 200; }
    if (!strcmp(path, "/api/fs/list")) { api_fs_list(fd, body); return 200; }
    if (!strcmp(path, "/api/fs/mkdir")) { api_fs_mkdir(fd, body); return 200; }
    if (!strcmp(path, "/api/ds4/setup")) { api_setup_ds4(fd, body); return 200; }
    if (!strcmp(path, "/api/laguna/setup")) { api_setup_laguna(fd); return 200; }
    if (!strcmp(path, "/api/image/generate")) { api_image_generate(fd, body); return 200; }
    if (!strcmp(path, "/api/image/stop")) { api_image_stop(fd, body); return 200; }
    if (!strcmp(path, "/api/video/setup")) { api_video_setup(fd, body); return 200; }
    if (!strcmp(path, "/api/video/generate")) { api_video_generate(fd, body); return 200; }
    if (!strcmp(path, "/api/video/stop")) { api_video_stop(fd, body); return 200; }
    if (!strcmp(path, "/api/embed/setup")) { api_embed_setup(fd, body); return 200; }
    if (!strcmp(path, "/api/embed/stop")) { api_embed_stop(fd); return 200; }
    if (!strcmp(path, "/api/engine/checkout")) { api_engine_checkout_set(fd, body); return 200; }
    if (!strcmp(path, "/api/setup/content")) { api_setup_content(fd); return 200; }
    if (!strcmp(path, "/api/webdir")) { api_set_webdir(fd, body); return 200; }
    if (!strcmp(path, "/api/web-search")) { api_web_search(fd, body); return 200; }
    if (!strcmp(path, "/api/web-read")) { api_web_read(fd, body); return 200; }
    if (!strcmp(path, "/api/http-probe")) { api_http_probe(fd, body); return 200; }
    if (!strcmp(path, "/api/lan")) { api_lan(fd, body); return 200; }
    if (!strcmp(path, "/api/http-port")) { api_http_port(fd, body); return 200; }
    if (!strcmp(path, "/api/remote")) { api_remote_control(fd, body); return 200; }
    send_json(fd, "404 Not Found", "{\"ok\":false,\"error\":\"unknown endpoint\"}");
    return 404;
}

/* The server is single-threaded; expose the active GET headers only while the
 * static router runs so large media can honor byte ranges without widening the
 * long-standing router interface used by platform builds and contract tests. */
static const char *g_route_request_headers = NULL;
static size_t g_route_request_header_len = 0;

static int route_get_or_static(int fd, const char *method, const char *path, int head_only) {
    const int is_get = !strcmp(method, "GET") || head_only;
    if (is_get && path_eq_clean(path, "/api/task-graphs")) return api_dtg_list(fd, path);
    if (is_get && path_eq_clean(path, "/api/task-graph/events")) return api_dtg_events(fd, path);
    if (is_get && path_eq_clean(path, "/api/task-graph")) return api_dtg_get(fd, path);
    if (is_get && !strcmp(path, "/api/store")) {
        api_store_get(fd);
        return 200;
    }
    if (is_get && !strcmp(path, "/api/storerev")) {
        char out[48]; snprintf(out, sizeof out, "{\"rev\":%ld}", g_store_rev);
        send_json(fd, "200 OK", out);
        return 200;
    }
    if (is_get && path_eq_clean(path, "/api/image/progress")) { api_image_progress(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/image/file")) { api_image_file(fd, path, head_only); return 200; }
    if (is_get && path_eq_clean(path, "/api/video/status")) { api_video_status(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/video/progress")) { api_video_progress(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/video/file")) {
        api_video_file(fd, path, head_only, g_route_request_headers, g_route_request_header_len); return 200;
    }
    if (is_get && path_eq_clean(path, "/api/pdf/progress")) { api_pdf_progress(fd, path); return 200; }
    if (is_get && !strcmp(path, "/api/embed/status")) { api_embed_status(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/remote/status")) { api_remote_status(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/remote/chat")) { api_remote_chat_get(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/lan-client/chats")) { api_lan_client_chats_get(fd); return 200; }
    if (is_get && !strcmp(path, "/api/status")) { api_status(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/lan-health")) { api_lan_health(fd); return 200; }
    if (is_get && !strcmp(path, "/api/doctor")) { api_doctor(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/diagnostics")) { api_diagnostics(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/updates/check")) { api_updates_check(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/logs")) { api_logs(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/tasks")) { api_tasks(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/task")) { api_task(fd, path); return 200; }
    if (is_get && !strcmp(path, "/api/ggufs")) { api_ggufs(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/model/qwen-variants")) { api_qwen_variants(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/engine/checkouts")) { api_engine_checkouts(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/harness/status")) { api_harness_status(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/skills/search")) { api_skills_search(fd, path); return 200; }
    if (is_get && !strncmp(path, "/api/design-system-preview/", 27)) {
        api_design_system_preview(fd, path, head_only, g_route_request_headers, g_route_request_header_len); return 200;
    }
    if (is_get && path_eq_clean(path, "/api/gsa/tools")) { api_gsa_tools(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/rsa/tools")) { api_rsa_tools(fd); return 200; }
    if (is_get && !strcmp(path, "/api/design-systems")) { api_design_systems(fd); return 200; }
    if (is_get && !strncmp(path, "/api/user-skills/get", 20)) { api_user_skill_get(fd, path); return 200; }
    if (is_get && !strcmp(path, "/api/user-skills")) { api_user_skills(fd); return 200; }
    if (is_get && !strncmp(path, "/api/agent/poll", 15)) { api_agent_poll(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/orchestrator/status")) { api_orch_status(fd, path); return 200; }
    if (is_get && !strncmp(path, "/api/orchestrator/job", 21)) { api_orch_job(fd, path); return 200; }
    if (is_get && path_eq_clean(path, "/api/lan/cowork")) { api_lan_cowork(fd, "GET", NULL); return 200; }
    if (is_get && path_eq_clean(path, "/api/lan/cowork/status")) { api_lan_cowork_status(fd); return 200; }
    if (is_get && !strncmp(path, "/api/design/events", 18)) { api_design_events(fd, path); return 200; }
    if (is_get && !strcmp(path, "/api/design/state")) { api_design_state(fd); return 200; }
    if (is_get && !strcmp(path, "/api/design/artifacts")) { api_design_artifacts(fd); return 200; }
    if (is_get && !strcmp(path, "/api/design/files")) { api_design_files(fd); return 200; }
    if (is_get && path_eq_clean(path, "/api/design/annotator.js")) { api_design_annotator_script(fd, head_only); return 200; }
    if (is_get && !strncmp(path, "/api/design/preview/", 20)) { api_design_preview_file(fd, path, head_only); return 200; }
    if (is_get && !strncmp(path, "/api/design/live-frame", 22) && (path[22] == '\0' || path[22] == '?')) {
        api_design_live_frame(fd, path, head_only); return 200;
    }
    if (is_get && !strncmp(path, "/api/design/file?", 17)) { api_design_file(fd, path, head_only); return 200; }
    if (!head_only && strcmp(method, "GET") != 0) {
        send_text(fd, "405 Method Not Allowed", "method not allowed\n", 0);
        return 405;
    }
    if (remote_page_path(path)) {
        serve_remote_page(fd, head_only);
        return 200;
    }
    if (loading_page_path(path)) {
        size_t len = 0;
        char *page = read_loading_page(&len);
        if (!page) { send_text(fd, "500 Internal Server Error", "loading.html not readable\n", head_only); return 500; }
        send_response(fd, "200 OK", "text/html; charset=utf-8", page, len, head_only);
        free(page);
        return 200;
    }
    if (lan_root_path(path)) {
        size_t len = 0;
        char *page = read_page(&len);
        if (!page) { send_text(fd, "500 Internal Server Error", "index.html not readable\n", head_only); return 500; }
        send_response(fd, "200 OK", "text/html; charset=utf-8", page, len, head_only);
        free(page);
        return 200;
    }
    send_text(fd, "404 Not Found", "not found\n", head_only);
    return 404;
}

/* ==================== handling a connection ==================== */

#include "dstudio_http_headers.c"

static void handle_connection_headers(int fd, char *req, size_t got, size_t header_len) {
    g_reply_cors = 0;
    g_cors_origin[0] = '\0';
#ifdef _WIN32
    int tv = IO_TIMEOUT_S * 1000;
    (void)setsockopt((SOCKET)(intptr_t)fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
    (void)setsockopt((SOCKET)(intptr_t)fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);
#else
    struct timeval tv = { IO_TIMEOUT_S, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif

    long clen = content_length(req, header_len);

    char method[8] = {0}, path[1024] = {0};
    if (sscanf(req, "%7s %1023s", method, path) != 2) { send_text(fd, "400 Bad Request", "bad request\n", 0); close(fd); return; }
    sanitize(method); sanitize(path);
    int head_only_req = !strcmp(method, "HEAD");
    int local_client = client_is_loopback(fd);
    g_request_from_lan = !local_client;
    if (!host_header_allowed(req, header_len)) {
        send_json(fd, "421 Misdirected Request",
                  "{\"ok\":false,\"error\":\"DStudio does not answer to this host name; add it to DS4UI_ALLOWED_HOSTS to allow it\"}");
        close(fd);
        return;
    }
    char origin[256];
    if (request_header_value(req, header_len, "origin", origin, sizeof origin) == 1 && cors_origin_allowed(origin))
        snprintf(g_cors_origin, sizeof g_cors_origin, "%s", origin);
    g_reply_cors = !local_client && lan_public_path_allowed(method, path);

    if (!local_client && (!strcmp(method, "GET") || head_only_req) && loading_page_path(path)) {
        send_redirect(fd, "/", head_only_req);
        close(fd);
        return;
    }

    if (!strcmp(method, "OPTIONS") && lan_public_path_allowed(method, path)) {
        /* No grant for an Origin outside cors_origin_allowed(): the browser
         * then refuses the actual request. */
        char pre[640];
        snprintf(pre, sizeof pre, "%s%s", cors_headers(), g_cors_origin[0] ? "Access-Control-Max-Age: 600\r\n" : "Vary: Origin\r\n");
        send_response_hdrs(fd, "204 No Content", "text/plain; charset=utf-8", "", 0, 0, pre);
        close(fd);
        return;
    }

    /* A paired LAN device (dstudio_lan_cowork.c): its token admits the few
     * Cowork paths, and only while the host shares Cowork in that folder. */
    g_request_lan_cowork = 0;
    if (!local_client && lan_cowork_device_path(path)) {
        int device = lan_cowork_device_for(req, header_len);
        if (device >= 0 && (path_eq_clean(path, "/api/lan/cowork/status") || lan_cowork_sharing())) {
            g_request_lan_cowork = 1;
            g_lan_cowork.devices[device].last_used = (long long)time(NULL);
        } else if (device >= 0) {
            send_json(fd, "409 Conflict", "{\"ok\":false,\"code\":\"not_shared\",\"error\":\"The host is not sharing Cowork in this folder right now.\"}");
            close(fd);
            return;
        }
    }

    if (!local_client && !lan_public_path_allowed(method, path) && !g_request_lan_cowork) {
        send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"endpoint is host-local only\"}");
        close(fd);
        return;
    }

    if ((!strcmp(method, "GET") || head_only_req) && remote_page_path(path)) {
        serve_remote_page(fd, head_only_req);
        close(fd);
        return;
    }

    /* POST /api/remote/chat carries the exposed remote conversation and can be
     * larger than BODY_MAX, like the local store. It is separate from /api/store. */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/remote/chat")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 8L * 1024 * 1024,
                                     "remote chat too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        api_remote_chat_set(fd, buf, off, local_client);
        close(fd);
        return;
    }

    /* LAN clients keep their own local stores and publish snapshots here so the
     * host can inspect their chat/agent/design conversations. This endpoint is
     * intentionally separate from /api/store: non-loopback clients can POST
     * their snapshot, but only the host-local UI can GET the aggregate. */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/lan-client/chats")) {
        /* The header forces a CORS preflight, so a web page on a LAN device
         * cannot post a snapshot with a "simple" cross-site request. */
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json_cors(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        int adopted = strchr(path, '?')
            ? lan_mirror_part_begin(fd, path, req + header_len, got - header_len, clen)
            : lan_mirror_begin(fd, req + header_len, got - header_len, clen);
        if (!adopted) close(fd);
        return;
    }

    /* /v1 paths → reverse-proxy to the LOCAL engine (the page talks to serve
     * same-origin for the OpenAI API). The relay child streams the response and
     * reads the full request body itself, so it runs BEFORE the small BODY_MAX
     * cap used by /api (a long conversation would otherwise be rejected). The
     * parent closes its fd copy here; the forked relay keeps its own. */
    if (!strncmp(path, "/v1/", 4)) {
        api_v1_proxy(fd, method, path, req, got, header_len, (size_t)(clen < 0 ? 0 : clen));
        close(fd);
        return;
    }

    if (!strcmp(method, "POST") && !strcmp(path, "/api/wipe")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        if (!api_wipe(fd)) close(fd);
        return;
    }

    /* POST /api/store carries the whole chat history → can be large, so it also
     * runs before the small BODY_MAX cap, reading the full body into a buffer. */
    if (!strcmp(method, "POST") && !strcmp(path, "/api/store")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 64L * 1024 * 1024,
                                     "store too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        long revision = -1;
        char expected[40];
        int revision_header = request_header_value(req, header_len, "x-dstudio-store-revision", expected, sizeof expected);
        if (revision_header < 0) {
            free(buf); send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"Invalid conversation revision header\"}"); close(fd); return;
        }
        if (revision_header == 1) {
            char *end = NULL; errno = 0;
            revision = strtol(expected, &end, 10);
            if (errno || revision < 0 || end == expected || !end || *end) {
                free(buf); send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"Invalid conversation revision\"}"); close(fd); return;
            }
        }
        if (!api_store_set(fd, buf, off, revision)) close(fd);
        return;
    }

    /* POST /api/agent/attach-image carries a full-resolution image (base64) —
     * larger than BODY_MAX, so it reads its own body like /api/store. It is not
     * in the LAN allowlist, so non-loopback clients were already rejected above. */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/agent/attach-image")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 24L * 1024 * 1024,
                                     "image too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        api_agent_attach_image(fd, buf);
        free(buf);
        close(fd);
        return;
    }

    /* IDE saves carry a whole text file (JSON-escaped, so up to several times
     * the 2 MiB file cap). Host-local + CSRF protected; the handler admits the
     * save only while the Agent is idle (src/dstudio_agent_workspace.c). */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/agent/fs/write")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, AGENT_IDE_WRITE_BODY_MAX,
                                     "file too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        api_agent_fs_write(fd, buf);
        free(buf);
        close(fd);
        return;
    }

    /* Cowork attachments are larger than the normal JSON API cap because the
     * file is base64 encoded.  Host-local + CSRF protected, like agent images. */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/cowork/attach-file")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 88L * 1024 * 1024,
                                     "file too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        api_cowork_attach_file(fd, buf, g_request_lan_cowork ? g_lan_cowork.workdir : NULL);
        free(buf);
        close(fd);
        return;
    }

    /* Image editing carries the source pixels as a data URI. Generation without
     * a source also uses this path so both modes share one authorization and
     * body-handling contract. */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/image/generate")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 24L * 1024 * 1024,
                                     "source image too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        api_image_generate(fd, buf);
        free(buf);
        close(fd);
        return;
    }

    /* Optional first-frame pixels make local H3 requests as large as image
     * edit requests. Keep the same bounded, CSRF-protected body path. */
    if (!strcmp(method, "POST") && path_eq_clean(path, "/api/video/generate")) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 24L * 1024 * 1024,
                                     "first-frame image too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        api_video_generate(fd, buf);
        free(buf);
        close(fd);
        return;
    }

    /* POST /api/pdf/{thumb,describe} carry a full PDF (base64) — larger than
     * BODY_MAX, so they read their own body like /api/store. Cap 1.5GB: the UI
     * allows PDFs up to 1GB binary, which is ~1.37GB once base64'd (x4/3) plus
     * JSON overhead. Local-first trade-off: the worker briefly holds body +
     * decoded copies in RAM, so a 1GB PDF peaks at a few GB in the forked
     * child. CSRF-guarded; LAN clients reach these only via the allowlist
     * (data_uri-only enforced inside). */
    if (!strcmp(method, "POST") &&
        (path_eq_clean(path, "/api/pdf/thumb") || path_eq_clean(path, "/api/pdf/describe"))) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}"); close(fd); return;
        }
        char *buf = NULL;
        size_t off = 0;
        if (!read_request_body_alloc(fd, req, got, header_len, clen, 1536L * 1024 * 1024,
                                     "pdf too large\n", &buf, &off))
        {
            close(fd);
            return;
        }
        if (path_eq_clean(path, "/api/pdf/thumb")) api_pdf_thumb(fd, buf);
        else                                       api_pdf_describe(fd, buf);
        free(buf);
        close(fd);
        return;
    }

    if (clen < 0 || clen > BODY_MAX) { send_text(fd, "413 Payload Too Large", "body too large\n", 0); close(fd); return; }
    char *body_buf = NULL;
    const char *body = "";
    if (clen > 0) {
        if (!read_request_body_alloc(fd, req, got, header_len, clen, BODY_MAX,
                                     "body too large\n", &body_buf, NULL))
        {
            close(fd);
            return;
        }
        body = body_buf;
    }

    int head_only = !strcmp(method, "HEAD");
    int status = 200;

    if (!strcmp(method, "POST") && !strncmp(path, "/api/", 5)) {
        if (!header_has(req, header_len, "x-requested-with: ds4web")) {
            send_json(fd, "403 Forbidden", "{\"ok\":false,\"error\":\"unauthorized\"}");
            status = 403;
        } else {
            status = route_post_api(fd, path, body);
        }
    } else {
        g_route_request_headers = req;
        g_route_request_header_len = header_len;
        status = route_get_or_static(fd, method, path, head_only);
        g_route_request_headers = NULL;
        g_route_request_header_len = 0;
    }

    /* fd adopted by the SSE registry: the main loop owns it now */
    if (g_sse_adopt) { g_sse_adopt = 0; free(body_buf); return; }
    if (g_launch_adopt) { g_launch_adopt = 0; free(body_buf); return; }

    /* compact log, I exclude polling so as not to flood the terminal */
    if (strncmp(path, "/api/agent/poll", 15) != 0 && strcmp(path, "/api/status") != 0 &&
        strcmp(path, "/api/design/files") != 0 &&
        strncmp(path, "/api/design/preview/", 20) != 0 &&
        strncmp(path, "/api/design/events", 18) != 0 &&
        strcmp(path, "/api/design/state") != 0 && strcmp(path, "/api/design/artifacts") != 0 &&
        strcmp(path, "/api/store") != 0 && strcmp(path, "/api/storerev") != 0 &&
        strcmp(path, "/api/lan-client/chats") != 0 &&
        strcmp(path, "/api/lan-health") != 0 &&
        strcmp(path, "/api/doctor") != 0)
        printf("%d %s %s\n", status, method, path);
    free(body_buf);
    close(fd);
}

/* GUI-launched DStudio inherits a minimal launchd PATH without Homebrew, so
 * tools invoked via `#!/usr/bin/env node` (e.g. the GSA playwright validation
 * adapter) fail with exit 127 "node: No such file or directory". Resolve node
 * once at startup and prepend its directory to PATH, so both the GSA validation
 * executor (which runs in this process) and the spawned agent's bash tools
 * (which inherit this environment) can find it. */
static void ensure_node_on_path(void) {
    static const char *node_dirs[] = {
        "/opt/homebrew/bin", "/usr/local/bin", "/usr/bin",
        "/opt/local/bin", "/snap/bin", NULL
    };
    char node_bin[PATH_MAX];
    if (!resolve_program_path("node", node_dirs, node_bin, sizeof node_bin)) return;
    char *slash = strrchr(node_bin, '/');
    if (!slash || slash == node_bin) return;
    *slash = '\0';                       /* node_bin is now node's directory */
    const char *cur = getenv("PATH");
    if (cur && cur[0]) {
        size_t dlen = strlen(node_bin);
        for (const char *p = cur; p; ) {
            const char *sep = strchr(p, ':');
            size_t seglen = sep ? (size_t)(sep - p) : strlen(p);
            if (seglen == dlen && strncmp(p, node_bin, dlen) == 0) return; /* already present */
            p = sep ? sep + 1 : NULL;
        }
    }
    char buf[PATH_MAX + 4096];
    snprintf(buf, sizeof buf, "%s%s%s", node_bin, (cur && cur[0]) ? ":" : "", cur ? cur : "");
    setenv("PATH", buf, 1);
}

/* ==================== main ==================== */

/* When the binary embeds the webview window (app.mm), main() lives there
 * and this function runs in the child process (HTTP server only). Compiling
 * dstudio.c on its own (without -DDS4_WITH_WEBVIEW) leaves a standalone main(). */
#ifdef DS4_WITH_WEBVIEW
int ds4_serve_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
#ifdef _WIN32
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 0);   /* launcher log visible line by line */
#endif
    /* Resolve once before serving requests; exec'd preparation helpers must
     * use this exact host build, not PATH or a separately installed bundle. */
#ifdef __APPLE__
    { uint32_t cap = sizeof g_launch_executable;
      if (_NSGetExecutablePath(g_launch_executable, &cap)) g_launch_executable[0] = '\0'; }
#elif defined(_WIN32)
    if (!GetModuleFileNameA(NULL, g_launch_executable, sizeof g_launch_executable)) g_launch_executable[0] = '\0';
#else
    { ssize_t n = readlink("/proc/self/exe", g_launch_executable, sizeof g_launch_executable - 1);
      if (n > 0) g_launch_executable[n] = '\0'; else g_launch_executable[0] = '\0'; }
#endif
    if (argc > 1 && !strcmp(argv[1], "--engine-pins")) return setup_engine_pins_cli(argc);
    if (argc > 1 && !strcmp(argv[1], "--model-rpc-worker")) return model_rpc_worker_cli(argc);
    if (argc > 1 && !strcmp(argv[1], "--prepare-launch")) return launch_prepare_cli(argc, argv);
#ifndef _WIN32
    if (argc > 1 && !strcmp(argv[1], "--resident-guard")) return resident_guard_cli(argc, argv);
#endif
    /* Batch mode: apply the jsonl patch and build ds4-agent-jsonl, then
     * exit. To test the patch without starting engine/HTTP: ./dstudio --build-jsonl [ds4-dir] */
    if (argc > 1 && strcmp(argv[1], "--build-jsonl") == 0) {
        resolve_web_dir();
        if (argc > 2) { snprintf(g_ds4_dir, sizeof g_ds4_dir, "%s", argv[2]); g_ds4_dir_explicit = 1; }
        resolve_ds4_dir();
        int ok = run_build_jsonl("build");
        printf("build-jsonl: %s\n", ok ? "ok" : "FAILED");
        return ok ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "--install-engine") == 0)
        return setup_engine_cli(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--build-design")) {
        resolve_web_dir();
        if (argc > 2) { cstr_copy(g_ds4_dir, sizeof g_ds4_dir, argv[2]); g_ds4_dir_explicit = 1; }
        resolve_ds4_dir();
        const char *action = argc > 3 ? argv[3] : "build";
        if (argc > 4 || (strcmp(action, "build") && strcmp(action, "status"))) return 2;
        return run_ext_script("src/harness/design/build-design.sh", action) ? 0 : 1;
    }
    /* Compile only: no model loading, listeners or engine launch. */
    if (argc > 1 && strcmp(argv[1], "--build-server-pld") == 0) {
        resolve_web_dir();
        if (argc > 2) { snprintf(g_ds4_dir, sizeof g_ds4_dir, "%s", argv[2]); g_ds4_dir_explicit = 1; }
        resolve_ds4_dir();
        int rc = run_build_server_pld();
        printf("build-server-pld: %s\n", rc > 0 ? "ok" : rc < 0 ? "unsupported ABI; native server retained" : "FAILED");
        return rc == 0 ? 1 : 0;
    }
    /* CI/dev: check the patch anchors against a ds4 checkout WITHOUT building
     * anything (no model, no .o). Exit 0 if the patch would apply, 1 otherwise. */
    if (argc > 1 && strcmp(argv[1], "--check-anchors") == 0) {
        resolve_web_dir();
        if (argc > 2) { snprintf(g_ds4_dir, sizeof g_ds4_dir, "%s", argv[2]); g_ds4_dir_explicit = 1; }
        resolve_ds4_dir();
        char src[2200], web_src[2200];
        snprintf(src, sizeof src, "%s/ds4_agent.c", g_ds4_dir);
        snprintf(web_src, sizeof web_src, "%s/ds4_web.c", g_ds4_dir);
        printf("check-anchors: ds4_agent.c = %s\n", src);
        int fails = jsonl_check_anchors(src);
        printf("check-anchors: ds4_web.c = %s\n", web_src);
        int web_fails = web_cdp_check_anchors(web_src);
        return fails == 0 && web_fails == 0 ? 0 : 1;
    }
    ensure_node_on_path();   /* so GSA node-based tools (playwright) resolve under a GUI launch */
    int port = DEFAULT_PORT;
    if (argc > 1) {
        char *end = NULL;
        long p = strtol(argv[1], &end, 10);
        if (end == argv[1] || *end != '\0' || p < 1 || p > 65535) {
            fprintf(stderr, "invalid port: %s\n", argv[1]); return 1;
        }
        port = (int)p;
    }
    resolve_web_dir();   /* same for extension/ scripts (build-design.sh) */
    qwen_catalog_reload(); /* scripts/qwen-variants.json; the original pins otherwise */
    if (argc > 2) {
        snprintf(g_ds4_dir, sizeof g_ds4_dir, "%s", argv[2]);
        g_ds4_dir_explicit = 1;
    } else if (load_persisted_ds4_checkout(g_ds4_dir, sizeof g_ds4_dir)) {
        /* A saved UI selection has the same precedence as an explicit path,
         * but an actual CLI argument above always wins. */
        g_ds4_dir_explicit = 1;
    }
    resolve_ds4_dir();   /* launch from Finder/bundle: cwd = "/", the relative one must be resolved */
#ifdef _WIN32
    /* The portable Windows folder (make windows) ships ds4-server.exe and the
     * other engine binaries next to DStudio.exe. When no usable ds4 folder was
     * found, use that folder instead of asking the user to install one. */
    if (!ds4_dir_valid()) {
        char exe_dir[DSTUDIO_PATH_MAX];
        DWORD en = GetModuleFileNameA(NULL, exe_dir, sizeof exe_dir);
        char *slash = (en > 0 && en < sizeof exe_dir) ? strrchr(exe_dir, '\\') : NULL;
        if (slash) {
            *slash = '\0';
            if (ds4_dir_valid_path(exe_dir)) {
                fprintf(stderr, "engine: using bundled Windows ds4 binaries in %s\n", exe_dir);
                cstr_copy(g_ds4_dir, sizeof g_ds4_dir, exe_dir);
            }
        }
    }
#endif
    int test_mode = getenv("DS4UI_TEST_MODE") && getenv("DS4UI_TEST_MODE")[0];
    /* A persisted checkout of an engine DStudio does not run falls back to the
     * sibling main installation, which holds the same gguf/ store. The old
     * directory and its files are left exactly as they are. */
    if (checkout_engine_unsupported(g_ds4_dir)) {
        char main_dir[DSTUDIO_PATH_MAX];
        const char *slash = strrchr(g_ds4_dir, '/');
        int n = slash ? snprintf(main_dir, sizeof main_dir, "%.*s/ds4", (int)(slash - g_ds4_dir), g_ds4_dir) : -1;
        if (n > 0 && (size_t)n < sizeof main_dir && ds4_dir_valid_path(main_dir)) {
            fprintf(stderr, "engine: %s is not a DStudio engine; using %s\n", g_ds4_dir, main_dir);
            cstr_copy(g_ds4_dir, sizeof g_ds4_dir, main_dir);
            if (!test_mode) (void)persist_ds4_checkout(main_dir);
        }
    }

#ifndef _WIN32
    /* Existing persisted selections also receive newly shipped reversible
     * patches after an app update, without waiting for another folder pick. */
    if (!test_mode && !checkout_engine_unsupported(g_ds4_dir) && ds4_dir_valid_path(g_ds4_dir) &&
        !run_ext_script("scripts/apply-ds4-visible-downloads.sh", "apply")) {
        fprintf(stderr, "engine: visible-download patch failed for %s\n", g_ds4_dir);
    }
#endif

    const char *bind_env = getenv("DS4UI_HOST");
    if (bind_env && bind_env[0]) snprintf(g_bind_host, sizeof g_bind_host, "%s", bind_env);
    if (ds4ui_forced_port > 0) port = ds4ui_forced_port;   /* parent pre-picked a free port */
    int requested_port = port;
    g_http_port = port;
    if (!http_headers_init()) { close(g_srv_fd); g_srv_fd = -1; return 1; }

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    image_runtime_init();
    video_runtime_init();

    g_srv_fd = ds4ui_forced_port > 0 ? open_listener(g_bind_host, port) : open_first_listener(g_bind_host, &port);
    if (g_srv_fd < 0) {
        fprintf(stderr, "could not bind %s:%d (%s)\n", g_bind_host, port, strerror(errno));
        return 1;
    }
    if (port != requested_port)
        fprintf(stderr, "DStudio: port %d busy on %s — opening on %d instead\n", requested_port, g_bind_host, port);
    g_http_port = port;

    g_abuf = malloc(65536);
    g_acap = g_abuf ? 65536 : 0;

    store_load();   /* host-local browser history; LAN clients do not reach this store */

    /* Diagnose unverified legacy Agent edits without overwriting their backup. */
    if (!test_mode && !checkout_engine_unsupported(g_ds4_dir)) run_build_jsonl("restore");

    /* Startup is network-free for visual content. */
    if (!content_present())
        printf("design: bundled originals incomplete; rebuild or reinstall DStudio\n");

    int lan = strcmp(g_bind_host, "127.0.0.1") != 0;
    printf("DStudio: http://%s:%d  (page %s, ds4 %s)\n", g_bind_host, port, PAGE_PATH, g_ds4_dir);
    if (lan) {
        printf("\n  !  BOUND ON THE LAN (%s): non-local clients can open the app shell, /remote, /v1 and engine APIs.\n", g_bind_host);
        printf("     Host settings, store and model-download APIs stay loopback-only.\n");
        printf("     To go back to localhost only:  DS4UI_HOST=127.0.0.1 ./dstudio\n\n");
    }

    /* Automatic startup of the server with the defaults, if the port is free. */
    if (test_mode) {
        printf("engine: test mode - not starting ds4\n");
    } else if (getenv("DS4UI_DEFER_ENGINE_START")) {
        /* The native loading page owns the saved model choice. In particular,
         * do not adopt a leftover DeepSeek server before browser storage tells
         * us that the selected family is GLM or Laguna. */
        set_stage("Applying saved engine settings…", 2);
        printf("engine: waiting for the native loading page to apply saved launch settings\n");
    } else if (port_listening(engine_port_default())) {
        engine_cfg shared = ENGINE_DEFAULTS;
        shared.port = engine_port_default();
        if (ds4_server_compatible(shared.port)) {
            reuse_external_ds4(&shared, 1, 0);
            printf("engine: reusing compatible ds4-server already listening on :%d\n", shared.port);
        } else {
            snprintf(g_engine_err, sizeof g_engine_err,
                     "port %d is occupied by a service that is not DS4", shared.port);
            snprintf(g_stage, sizeof g_stage, "Engine port is busy");
            printf("engine: %s\n", g_engine_err);
        }
    } else {
        engine_cfg boot = ENGINE_DEFAULTS;
        boot.port = engine_port_default();
        char err[256];
        /* Gate on the model the server ACTUALLY loads — the selected variant
         * (variant_rel(g_variant), e.g. flash), the same check spawn_server makes
         * — NOT the standard filename. Otherwise a setup with only the
         * flash GGUF present never auto-starts ("no model") even though it could. */
        if (!model_rel_present(current_model_rel())) printf("engine: no model in %s - start it from the page\n", g_ds4_dir);
        else if (!spawn_server(&boot, err, sizeof err)) printf("engine: %s\n", err);
    }

    while (!g_stop) {
        chat_store_tick();
        lan_mirror_tick();
        http_headers_tick();
        reap_child();
        resident_tick();
        kvs_tick();
        drain_child(); /* also consumes a retained stdout suffix after upload pressure */
        launch_preparation_tick();
#ifndef _WIN32
        gguf_responders_reap();
#endif
        gsa_tools_install_reap();
        orch_tick();
        harness_install_tick();
        dtg_scheduler_tick(dstudio_now_ms());
        /* server + 2 child streams + 3 model RPC + 4 resident (owner, 2 logs, probe) + 1 slot snapshot */
        struct pollfd pfd[48];
        int nf = 0;
        pfd[nf].fd = g_srv_fd; pfd[nf].events = POLLIN; nf++;  /* rebindable: the LAN toggle swaps this */
        int oi = -1, ei = -1;
        if (g_out_fd >= 0 && child_stdout_can_drain()) { oi = nf; pfd[nf].fd = g_out_fd; pfd[nf].events = POLLIN; nf++; }
        if (g_err_fd >= 0) { ei = nf; pfd[nf].fd = g_err_fd; pfd[nf].events = POLLIN; nf++; }

        nf += model_rpc_pollfds(pfd + nf);
        nf += orch_pollfds(pfd + nf);
        nf += resident_pollfds(pfd + nf);
        nf += kvs_pollfds(pfd + nf);
        /* Reaping a canceled helper must not delay the next admitted request.
         * Windows anonymous pipes have no writable poll event in this host;
         * their nonblocking writes are retried with a bounded active cadence. */
        int poll_ms = g_store_write || g_lan_mirror_uploads || g_http_headers || model_rpc_fast_tick_needed() || kvs_fast_tick() ? 10 : 200;
#ifdef _WIN32
        if (model_rpc_any_active()) poll_ms = 10;
#endif
        int prc = poll(pfd, (nfds_t)nf, poll_ms);
        if (prc < 0) { if (errno == EINTR) continue; perror("poll"); continue; }
        resident_tick(); /* revoke a dead model's lease before publishing RPC bytes */
        kvs_tick();      /* a restore decision precedes the completion it held */
        model_rpc_tick();
        orch_io_tick();

        if ((oi >= 0 && (pfd[oi].revents & (POLLIN | POLLHUP))) ||
            (ei >= 0 && (pfd[ei].revents & (POLLIN | POLLHUP))))
            drain_child();

        /* server readiness via port even without traffic on the pipes */
        if (g_mode == ENGINE_SERVER && !resident_running() && !g_child_stop_requested && !g_ready && port_listening(g_cfg.port)) {
            set_stage("Ready", 100); g_ready = 1; maybe_complete_launch_task(ENGINE_SERVER);
        }

        if (pfd[0].revents & POLLIN) {
            int fd = accept(g_srv_fd, NULL, NULL);
            if (fd >= 0) { drain_child(); http_headers_accept(fd); }
        }

        /* push to the SSE clients: new pipe data wakes poll() immediately,
         * so streamed agent output has chat-like latency. */
        sse_flush();
    }
    sse_close_all();
    http_headers_shutdown();
    chat_store_shutdown();
    lan_mirror_shutdown();
    kvs_shutdown();
    orch_shutdown();
    model_rpc_shutdown();
    launch_preparation_shutdown();
    image_runtime_shutdown();
    video_runtime_shutdown();
    gsa_tools_install_shutdown();
#ifndef _WIN32
    gguf_responders_shutdown();
#endif
    dtg_store_shutdown();
    stop_child();
    return 0;
}
