/* Derived LAN views, never the client's durable conversation store. The HTTP
 * owner admits at most four uploads / 64 MiB, with no queue beyond those leases.
 * Each detached worker owns its socket/body through receive and validation;
 * only the owner publishes a complete candidate. Publication follows admission
 * order, so a slow older upload cannot overwrite a newer one. An interrupted,
 * invalid, expired or canceled upload leaves the previous mirror untouched.
 * Uploads have a five-second idle / thirty-second total network deadline (not
 * an inference deadline). Shutdown cancels them. No worker accesses the catalog,
 * ambient CORS globals, other workers' candidates or the authoritative store. */
#define LAN_MIRROR_UPLOADS_MAX 4
#define LAN_MIRROR_BODY_MAX (16u * 1024u * 1024u)
#define LAN_MIRROR_BYTES_MAX (64u * 1024u * 1024u)
#define LAN_MIRROR_PART_MAX 8192u

typedef struct lan_mirror_transfer {
    char client[128], id[64], last_digest[65];
    char *body;
    size_t total, have, last_offset, last_len;
    int busy, complete;
    long long touched;
    unsigned long long admission;
    struct lan_mirror_transfer *next;
} lan_mirror_transfer;
static lan_mirror_transfer *g_lan_mirror_transfers;
static unsigned long long g_lan_mirror_admission;

typedef struct lan_mirror_upload {
    int fd, done, canceled, result, cors;
    char origin[256], id[128], name[160];
    char *initial, *body;
    size_t initial_len, len, received_len;
    lan_mirror_transfer *transfer;
    char *candidate;
    size_t offset, next_offset, reserved;
    unsigned long long admission;
    char digest[65];
    long long admitted_ms;
    struct lan_mirror_upload *next;
} lan_mirror_upload;
#ifdef DSTUDIO_LAN_MIRROR_TEST
static void (*g_lan_mirror_prepared)(lan_mirror_upload *);
#endif
static lan_mirror_upload *g_lan_mirror_uploads;
static size_t g_lan_mirror_upload_count, g_lan_mirror_upload_bytes;
#ifdef _WIN32
static SRWLOCK g_lan_mirror_lock = SRWLOCK_INIT;
#define MIRROR_LOCK() AcquireSRWLockExclusive(&g_lan_mirror_lock)
#define MIRROR_UNLOCK() ReleaseSRWLockExclusive(&g_lan_mirror_lock)
#else
static pthread_mutex_t g_lan_mirror_lock = PTHREAD_MUTEX_INITIALIZER;
#define MIRROR_LOCK() pthread_mutex_lock(&g_lan_mirror_lock)
#define MIRROR_UNLOCK() pthread_mutex_unlock(&g_lan_mirror_lock)
#endif

static int lan_mirror_canceled(lan_mirror_upload *job) {
    MIRROR_LOCK(); int canceled = job->canceled; MIRROR_UNLOCK();
    return canceled;
}

/* Walk only top-level fields, using the shared grammar and bounded Unicode
 * decoder. Nested clientId strings, duplicate identities and truncated names
 * cannot acquire another mirror's identity. Large chat strings stay verbatim. */
static int lan_mirror_validate(lan_mirror_upload *job) {
    char error[128];
    const char *end = job->body + job->len;
    if (memchr(job->body, 0, job->len) ||
        !dtg_json_validate_complete(job->body, '{', error, sizeof error)) return 0;
    const char *p = dtg_json_syntax_ws(job->body, end) + 1;
    int have_id = 0, have_name = 0;
    for (;;) {
        p = dtg_json_syntax_ws(p, end);
        if (p == end || *p == '}') break;
        const char *key_end = dtg_json_syntax_string(p, end, error, sizeof error);
        char key[128];
        if (!key_end || !dstudio_wire_string_decode(p, key_end, key, sizeof key, NULL)) return 0;
        const char *value = dtg_json_syntax_ws(key_end, end) + 1;
        value = dtg_json_syntax_ws(value, end);
        const char *value_end = dtg_json_syntax_value(value, end, 1, error, sizeof error);
        if (!value_end) return 0;
        if (!strcmp(key, "clientId")) {
            if (have_id++ || !dstudio_wire_string_decode(value, value_end, job->id, sizeof job->id, NULL)) return 0;
        } else if (!strcmp(key, "clientName")) {
            if (have_name++ || !dstudio_wire_string_decode(value, value_end, job->name, sizeof job->name, NULL)) return 0;
        }
        p = dtg_json_syntax_ws(value_end, end);
        if (p < end && *p == ',') p++;
    }
    return have_id == 1 && lan_client_id_ok(job->id);
}

#include "dstudio_lan_mirror_parts.c"

#ifdef _WIN32
static DWORD WINAPI lan_mirror_worker(LPVOID context) {
#else
static void *lan_mirror_worker(void *context) {
#endif
    lan_mirror_upload *job = context;
    job->body = malloc(job->len + 1);
    int result = job->body ? job->transfer ? 408 : 400 : 503;
    size_t have = job->initial_len;
    if (job->body && have) memcpy(job->body, job->initial, have);
    free(job->initial); job->initial = NULL;
    long long last_byte = job->admitted_ms;
    while (job->body && have < job->len && !lan_mirror_canceled(job)) {
        long long now = model_rpc_now_ms();
        if (now - last_byte >= 5000 || now - job->admitted_ms >= 30000) { result = 408; break; }
        struct pollfd socket = {.fd = job->fd, .events = POLLIN};
        int ready = poll(&socket, 1, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) break;
        if (!ready) continue;
        size_t count = job->len - have; if (count > 65536) count = 65536;
        ssize_t n = recv(job->fd, job->body + have, count, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) break;
        have += (size_t)n; last_byte = model_rpc_now_ms();
    }
    if (job->body && have == job->len && !lan_mirror_canceled(job)) {
        job->body[have] = 0;
        result = job->transfer ? lan_mirror_part_prepare(job) : lan_mirror_validate(job) ? 200 : 400;
    }
#ifdef DSTUDIO_LAN_MIRROR_TEST
    if (g_lan_mirror_prepared) g_lan_mirror_prepared(job);
#endif
    /* Last access before returning: detached-thread lifetime ends here, and
     * the owner may retire the private candidate once it observes done. */
    job->received_len = have;
    MIRROR_LOCK(); job->result = result; job->done = 1; MIRROR_UNLOCK();
    return 0;
}

/* Transfers fd ownership only on successful admission. Initial bytes are a
 * bounded copy of the already-read header buffer; bulk allocation is private. */
static int lan_mirror_begin_common(int fd, const char *initial, size_t have, long length,
                                   lan_mirror_transfer *transfer, size_t offset) {
    if (length < 0 || (unsigned long)length > LAN_MIRROR_BODY_MAX) {
        send_json_cors(fd, "413 Payload Too Large", "{\"ok\":false,\"error\":\"LAN client snapshot too large\"}"); return 0;
    }
    if (g_lan_mirror_upload_count == LAN_MIRROR_UPLOADS_MAX ||
        (!transfer && (size_t)length > LAN_MIRROR_BYTES_MAX - g_lan_mirror_upload_bytes)) {
        send_json_cors(fd, "503 Service Unavailable", "{\"ok\":false,\"code\":\"mirror_busy\"}"); return 0;
    }
    lan_mirror_upload *job = calloc(1, sizeof *job);
    if (!job) goto fail;
    job->fd = fd; job->len = (size_t)length;
    job->transfer = transfer; job->offset = offset;
    job->admission = transfer ? transfer->admission : ++g_lan_mirror_admission;
    job->reserved = transfer ? 0 : job->len;
    job->initial_len = have < job->len ? have : job->len;
    if (job->initial_len) {
        job->initial = malloc(job->initial_len);
        if (!job->initial) goto fail;
        memcpy(job->initial, initial, job->initial_len);
    }
    if (set_nonblock(fd) < 0) goto fail;
#ifdef _WIN32
    if (!SetHandleInformation((HANDLE)(intptr_t)fd, HANDLE_FLAG_INHERIT, 0)) goto fail;
#else
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) goto fail;
#endif
    job->cors = g_reply_cors;
    cstr_copy(job->origin, sizeof job->origin, g_cors_origin);
    job->admitted_ms = model_rpc_now_ms();
    if (transfer) { job->candidate = transfer->body; transfer->body = NULL; transfer->busy = 1; }
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, lan_mirror_worker, job, 0, NULL);
    if (!thread) goto fail;
    CloseHandle(thread);
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) goto fail;
    int started = !pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) &&
                  !pthread_create(&(pthread_t){0}, &attr, lan_mirror_worker, job);
    pthread_attr_destroy(&attr);
    if (!started) goto fail;
#endif
    lan_mirror_upload **tail = &g_lan_mirror_uploads;
    while (*tail) tail = &(*tail)->next;
    *tail = job; g_lan_mirror_upload_count++; g_lan_mirror_upload_bytes += job->reserved;
    dstudio_log_event("info", "lan-mirror", 0, "Admitted snapshot upload (%zu bytes; %zu active)", job->len, g_lan_mirror_upload_count);
    return 1;
fail:
    if (job) {
        if (transfer && transfer->busy) { transfer->body = job->candidate; transfer->busy = 0; }
        free(job->initial); free(job);
    }
    send_json_cors(fd, "503 Service Unavailable", "{\"ok\":false,\"error\":\"LAN mirror upload could not start\"}");
    return 0;
}

static int lan_mirror_begin(int fd, const char *initial, size_t have, long length) {
    return lan_mirror_begin_common(fd, initial, have, length, NULL, 0);
}

static int lan_mirror_part_begin(int fd, const char *path, const char *initial, size_t have, long length) {
    lan_mirror_transfer *transfer = NULL; size_t offset = 0;
    if (!lan_mirror_part_admit(fd, path, length, &transfer, &offset)) return 0;
    int adopted = lan_mirror_begin_common(fd, initial, have, length, transfer, offset);
    if (!adopted && !transfer->have) { transfer->touched = 0; lan_mirror_transfers_expire(0); }
    return adopted;
}

static void lan_mirror_tick(void) {
    lan_mirror_transfers_expire(0);
    /* At most four bounded catalog commits per owner pass, in admission order.
     * Complete publication is pointer ownership, never parsing or copying. */
    while (g_lan_mirror_uploads) {
        lan_mirror_upload *job = g_lan_mirror_uploads;
        MIRROR_LOCK(); int done = job->done, canceled = job->canceled; MIRROR_UNLOCK();
        if (!done) return;
        size_t wire_len = job->len;
        int reply_cors = g_reply_cors;
        char origin[sizeof g_cors_origin]; memcpy(origin, g_cors_origin, sizeof origin);
        g_reply_cors = job->cors; cstr_copy(g_cors_origin, sizeof g_cors_origin, job->origin);
        lan_mirror_transfer *transfer = job->transfer;
        int publish = job->result == 200 && !canceled && (!transfer || !transfer->complete);
        if (publish) {
            if (transfer) {
                free(job->body); job->body = job->candidate; job->candidate = NULL;
                job->len = transfer->total;
            }
            lan_client_snapshot *c = lan_client_find(job->id);
            lan_client_snapshot *fresh = c ? NULL : calloc(1, sizeof *fresh);
            if (c && c->admission > job->admission) job->result = 409;
            else if (!c && !fresh) job->result = 503;
            else {
                lan_clients_make_room(c, job->len);
                if (!c) {
                    c = fresh; cstr_copy(c->id, sizeof c->id, job->id);
                    c->next = g_lan_clients; g_lan_clients = c;
                }
                char *previous = c->json;
                cstr_copy(c->name, sizeof c->name, job->name[0] ? job->name : job->id);
                c->json = job->body; c->json_len = job->len; job->body = previous;
                c->updated_ms = (long)(time(NULL) * 1000L);
                c->touched_rev = ++g_lan_clients_rev;
                c->admission = job->admission;
                char response[80]; snprintf(response, sizeof response, "{\"ok\":true,\"rev\":%ld}", g_lan_clients_rev);
                if (!transfer) send_json_cors(job->fd, "200 OK", response);
            }
        }
        if (transfer) {
            if (!canceled && (job->result == 202 || job->result == 200)) {
                transfer->have = job->next_offset;
                transfer->last_offset = job->offset; transfer->last_len = job->received_len;
                cstr_copy(transfer->last_digest, sizeof transfer->last_digest, job->digest);
                if (job->result == 200 && !transfer->complete) {
                    transfer->complete = 1; g_lan_mirror_upload_bytes -= transfer->total;
                }
                char reply[160]; snprintf(reply, sizeof reply,
                    "{\"ok\":true,\"protocol\":1,\"next\":%zu,\"complete\":%s,\"rev\":%ld}",
                    transfer->have, transfer->complete ? "true" : "false", g_lan_clients_rev);
                send_json_cors(job->fd, transfer->complete ? "200 OK" : "202 Accepted", reply);
            }
            transfer->body = job->candidate; job->candidate = NULL;
            transfer->busy = 0; transfer->touched = model_rpc_now_ms();
            if (job->result == 400 || job->result == 409 || job->result == 503 || canceled)
                transfer->touched = 0; /* fail closed; expiry retires it next owner pass */
        }
        if (job->result != 200 && job->result != 202 && !canceled) {
            const char *status = job->result == 408 ? "408 Request Timeout" : job->result == 503 ? "503 Service Unavailable" : job->result == 409 ? "409 Conflict" : "400 Bad Request";
            send_json_cors(job->fd, status, "{\"ok\":false,\"error\":\"Incomplete or invalid LAN mirror; previous snapshot retained\"}");
        }
        dstudio_log_event((job->result == 200 || job->result == 202) && !canceled ? "info" : "warn", "lan-mirror", 0,
            "Snapshot upload %s: received %zu/%zu bytes (HTTP %d)",
            canceled ? "canceled" : job->result == 200 ? "prepared" : job->result == 202 ? "part prepared" : "rejected",
            job->received_len, wire_len, job->result);
        g_reply_cors = reply_cors; memcpy(g_cors_origin, origin, sizeof origin);
        g_lan_mirror_uploads = job->next;
        g_lan_mirror_upload_count--; g_lan_mirror_upload_bytes -= job->reserved;
        close(job->fd); free(job->body); free(job->candidate); free(job);
    }
}

static void lan_mirror_shutdown(void) {
    for (lan_mirror_upload *job = g_lan_mirror_uploads; job; job = job->next) {
        MIRROR_LOCK(); job->canceled = 1; MIRROR_UNLOCK();
#ifdef _WIN32
        shutdown((SOCKET)(intptr_t)job->fd, SD_BOTH);
#else
        shutdown(job->fd, SHUT_RDWR);
#endif
    }
    while (g_lan_mirror_uploads) { lan_mirror_tick(); if (g_lan_mirror_uploads) usleep(1000); }
    lan_mirror_transfers_expire(1);
}
