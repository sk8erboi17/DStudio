/* Accepted connections are not requests until their headers are complete.
 * The HTTP owner stages at most 16 sockets / 1 MiB of header bytes, with no
 * waiting queue. Nonblocking reads keep an idle preconnect or fragmented LAN
 * header off the control path. Five-second idle / thirty-second total bounds
 * apply only to header reception, never to inference. A complete candidate is
 * removed before routing; the normal route still owns authorization and bodies.
 * Shutdown retires all candidates. Forked workers close inherited staging and
 * mirror sockets; only their explicitly routed request may cross that boundary.
 */
#define HTTP_HEADERS_MAX 16
typedef struct http_header_pending {
    int fd;
    size_t have;
    long long accepted, last_byte;
    char *bytes;
    struct http_header_pending *next;
} http_header_pending;
static http_header_pending *g_http_headers;
static size_t g_http_header_count;
static void handle_connection_headers(int fd, char *req, size_t got, size_t header_len);

static void http_header_reject(int fd, const char *response, size_t len) {
    /* One nonblocking attempt; an unread peer must not stall error reporting. */
    (void)send(fd, response, len, 0);
    close(fd);
}

static void http_headers_accept(int fd) {
    if (set_nonblock(fd) < 0) { close(fd); return; }
#ifdef _WIN32
    if (!SetHandleInformation((HANDLE)(intptr_t)fd, HANDLE_FLAG_INHERIT, 0)) { close(fd); return; }
#else
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) { close(fd); return; }
#endif
    http_header_pending *job = NULL;
    if (g_http_header_count < HTTP_HEADERS_MAX) job = calloc(1, sizeof *job);
    if (job) job->bytes = malloc(REQ_BUF + 1);
    if (!job || !job->bytes) {
        free(job);
        static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        http_header_reject(fd, busy, sizeof busy - 1);
        return;
    }
    job->fd = fd; job->accepted = job->last_byte = model_rpc_now_ms();
    http_header_pending **tail = &g_http_headers;
    while (*tail) tail = &(*tail)->next;
    *tail = job; g_http_header_count++;
}

static int http_header_blocking(int fd) {
#ifdef _WIN32
    u_long mode = 0;
    return ioctlsocket((SOCKET)(intptr_t)fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) == 0;
#endif
}

static void http_headers_tick(void) {
    long long now = model_rpc_now_ms();
    http_header_pending **link = &g_http_headers;
    while (*link) {
        http_header_pending *job = *link;
        const char *response = NULL;
        size_t header_len = 0;
        int retire = 0;
        if (now - job->last_byte >= IO_TIMEOUT_S * 1000LL || now - job->accepted >= 30000) {
            response = "HTTP/1.1 408 Request Timeout\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            retire = 1;
        } else {
            ssize_t n = recv(job->fd, job->bytes + job->have, REQ_BUF - job->have, 0);
            if (n > 0) {
                job->have += (size_t)n; job->bytes[job->have] = 0;
                job->last_byte = now;
                char *end = strstr(job->bytes, "\r\n\r\n");
                if (end) { header_len = (size_t)(end - job->bytes) + 4; retire = 1; }
                else if (job->have == REQ_BUF) {
                    response = "HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    retire = 1;
                }
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) retire = 1;
        }
        if (!retire) { link = &job->next; continue; }
        *link = job->next; g_http_header_count--;
        if (header_len && http_header_blocking(job->fd)) {
            /* Route at most one complete request per owner pass. Older idle
             * connections never prevent a later complete request from routing. */
            handle_connection_headers(job->fd, job->bytes, job->have, header_len);
            free(job->bytes); free(job);
            return;
        }
        if (response) http_header_reject(job->fd, response, strlen(response));
        else close(job->fd);
        free(job->bytes); free(job);
    }
}

#ifndef _WIN32
static void http_headers_after_fork(void) {
    /* Async-signal-safe descriptor retirement only. No allocator or mutex may
     * be used in the child of this multithreaded host before exec/_exit. */
    for (http_header_pending *job = g_http_headers; job; job = job->next) close(job->fd);
    g_http_headers = NULL; g_http_header_count = 0;
    for (lan_mirror_upload *job = g_lan_mirror_uploads; job; job = job->next) close(job->fd);
    g_lan_mirror_uploads = NULL; g_lan_mirror_upload_count = g_lan_mirror_upload_bytes = 0;
    g_lan_mirror_transfers = NULL;
}
#endif

static int http_headers_init(void) {
#ifndef _WIN32
    return pthread_atfork(NULL, NULL, http_headers_after_fork) == 0;
#else
    return 1;
#endif
}

static void http_headers_shutdown(void) {
    while (g_http_headers) {
        http_header_pending *job = g_http_headers; g_http_headers = job->next;
        close(job->fd); free(job->bytes); free(job);
    }
    g_http_header_count = 0;
}
