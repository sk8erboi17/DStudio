/* Actual header staging, socket lifetime and fork cleanup. No model or profile. */
#define main dstudio_embedded_main
#include "../../src/dstudio.c"
#undef main
#include <assert.h>
int main(void) {
    signal(SIGPIPE, SIG_IGN); alarm(10);
    assert(http_headers_init());
    int peers[HTTP_HEADERS_MAX];
    for (int i = 0; i < HTTP_HEADERS_MAX; i++) {
        int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        peers[i] = pair[0]; http_headers_accept(pair[1]);
    }
    assert(g_http_header_count == HTTP_HEADERS_MAX);
    for (int i = 0; i < 100; i++) http_headers_tick();
    assert(g_http_header_count == HTTP_HEADERS_MAX);
    int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    http_headers_accept(pair[1]); char response[128] = {0};
    assert(read(pair[0], response, sizeof response - 1) > 0);
    assert(strstr(response, "503 Service Unavailable")); close(pair[0]);
    assert(g_http_header_count == HTTP_HEADERS_MAX);
    puts("PASS header count/bytes remain bounded; overload is explicit and cannot acquire a slot");
    int mirror[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, mirror));
    assert(lan_mirror_begin(mirror[1], "{", 1, 100));
    int ready[2], release[2]; assert(!pipe(ready) && !pipe(release));
    pid_t child = fork(); assert(child >= 0);
    if (!child) {
        close(ready[0]); close(release[1]);
        char byte = 'r'; assert(write(ready[1], &byte, 1) == 1);
        assert(read(release[0], &byte, 1) == 1); _exit(0);
    }
    close(ready[1]); close(release[0]); char byte;
    assert(read(ready[0], &byte, 1) == 1);
    http_headers_shutdown(); assert(!g_http_headers && !g_http_header_count);
    lan_mirror_shutdown(); assert(!g_lan_mirror_uploads && !g_lan_mirror_upload_count);
    for (int i = 0; i < HTTP_HEADERS_MAX; i++) {
        struct pollfd peer = {.fd = peers[i], .events = POLLIN};
        assert(poll(&peer, 1, 1000) == 1);
        assert(read(peers[i], &byte, 1) == 0); close(peers[i]);
    }
    struct pollfd mirror_peer = {.fd = mirror[0], .events = POLLIN};
    assert(poll(&mirror_peer, 1, 1000) == 1);
    assert(read(mirror[0], &byte, 1) == 0); close(mirror[0]);
    assert(write(release[1], "x", 1) == 1); close(release[1]); close(ready[0]);
    int status; assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("PASS a forked worker cannot retain staged header or mirror sockets after owner cancellation/shutdown");
    alarm(0); return 0;
}
