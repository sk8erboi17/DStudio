/* Production workers/owner over sockets. Authored bytes, no model/profile. */
#define DSTUDIO_LAN_MIRROR_TEST 1
#define main dstudio_embedded_main
#include "../../src/dstudio.c"
#undef main
#include <assert.h>
static pthread_mutex_t candidate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t candidate_changed = PTHREAD_COND_INITIALIZER;
static int prepared_candidate, release_candidate;
static void pause_prepared(lan_mirror_upload *job) {
    assert(job->candidate);
    pthread_mutex_lock(&candidate_lock);
    prepared_candidate = 1; pthread_cond_broadcast(&candidate_changed);
    while (!release_candidate) pthread_cond_wait(&candidate_changed, &candidate_lock);
    pthread_mutex_unlock(&candidate_lock);
}
static int part(const char *client, const char *id, const char *bytes, size_t total,
                  size_t offset, size_t count) {
    int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    char path[512]; snprintf(path, sizeof path,
        "/api/lan-client/chats?part=%s&client=%s&offset=%zu&total=%zu", id, client, offset, total);
    if (!lan_mirror_part_begin(pair[1], path, bytes, count, (long)count)) close(pair[1]);
    while (g_lan_mirror_uploads) {lan_mirror_tick(); usleep(1000);}
    char reply[512] = {0}; size_t have = 0; ssize_t n;
    while ((n = read(pair[0], reply + have, sizeof reply - 1 - have)) > 0) have += (size_t)n;
    close(pair[0]); int status = 0; assert(sscanf(reply, "HTTP/1.1 %d", &status) == 1); return status;
}
int main(void) {
    signal(SIGPIPE, SIG_IGN); alarm(15);
    char body[8300]; memset(body, 'x', sizeof body);
    const char *prefix = "{\"clientId\":\"resume-client\",\"chats\":[{\"transcript\":\"";
    memcpy(body, prefix, strlen(prefix)); memcpy(body + sizeof body - 6, "\"}]}\n", 6);
    size_t total = strlen(body);
    assert(total > LAN_MIRROR_PART_MAX);
    assert(part("resume-client", "snapshot-one", body, total, 0, 8192) == 202);
    assert(!g_lan_clients && g_lan_mirror_upload_bytes == total);
    assert(part("resume-client", "snapshot-one", body, total, 0, 8192) == 202);
    assert(!g_lan_clients && g_lan_mirror_transfers->have == 8192);
    assert(part("resume-client", "snapshot-one", body + 8192, total, 8192, total - 8192) == 200);
    assert(g_lan_clients_rev == 1 && !strcmp(lan_client_find("resume-client")->json, body));
    assert(g_lan_mirror_upload_bytes == 0);
    assert(part("resume-client", "snapshot-one", body + 8192, total, 8192, total - 8192) == 200);
    assert(g_lan_clients_rev == 1 && !g_lan_mirror_upload_bytes);
    body[8192] = 'y';
    assert(part("resume-client", "snapshot-one", body + 8192, total, 8192, total - 8192) == 409);
    assert(g_lan_clients_rev == 1 && lan_client_find("resume-client")->json[8192] == 'x');
    puts("PASS exact part/final retries cannot duplicate publication; changed retry bytes cannot alter prior work");
    body[8192] = 'x';
    assert(part("wrong-client", "wrong-identity", body, total, 0, 8192) == 202);
    assert(part("wrong-client", "wrong-identity", body + 8192, total, 8192, total - 8192) == 400);
    lan_mirror_transfers_expire(0);
    assert(!g_lan_mirror_upload_bytes && g_lan_clients_rev == 1);
    puts("PASS complete source/client identity is revalidated before any snapshot publication");
    assert(part("resume-client", "cancel-candidate", body, total, 0, 8192) == 202);
    int pending[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pending));
    char path[256]; snprintf(path, sizeof path,
        "/api/lan-client/chats?part=cancel-candidate&client=resume-client&offset=8192&total=%zu", total);
    g_lan_mirror_prepared = pause_prepared;
    assert(lan_mirror_part_begin(pending[1], path, body+8192, total-8192, (long)(total-8192)));
    pthread_mutex_lock(&candidate_lock);
    while (!prepared_candidate) pthread_cond_wait(&candidate_changed, &candidate_lock);
    pthread_mutex_unlock(&candidate_lock);
    assert(g_lan_clients_rev == 1);
    MIRROR_LOCK(); g_lan_mirror_uploads->canceled = 1; MIRROR_UNLOCK();
    pthread_mutex_lock(&candidate_lock); release_candidate = 1; pthread_cond_broadcast(&candidate_changed); pthread_mutex_unlock(&candidate_lock);
    while (g_lan_mirror_uploads) {lan_mirror_tick(); usleep(1000);}
    close(pending[0]); g_lan_mirror_prepared = NULL; lan_mirror_transfers_expire(0);
    assert(g_lan_clients_rev == 1 && !g_lan_mirror_upload_bytes);
    puts("PASS cancellation after final preparation cannot publish a candidate or erase prior committed work");
    for (int i = 0; i < 4; i++) {
        char id[64]; snprintf(id, sizeof id, "bounded-client-%d", i);
        assert(part(id, id, body, LAN_MIRROR_BODY_MAX, 0, 8192) == 202);
    }
    assert(g_lan_mirror_upload_bytes == LAN_MIRROR_BYTES_MAX);
    assert(part("overflow-client", "overflow-client", body, total, 0, 8192) == 503);
    assert(g_lan_mirror_upload_bytes == LAN_MIRROR_BYTES_MAX);
    for (lan_mirror_transfer *t = g_lan_mirror_transfers; t; t = t->next) t->touched = 0;
    lan_mirror_transfers_expire(0);
    assert(!g_lan_mirror_transfers && !g_lan_mirror_upload_bytes && g_lan_clients_rev == 1);
    puts("PASS four transfers share the 64 MiB upload budget; expiry/overload preserve the committed mirror");
    printf("Catalog entry size: %zu bytes; upload job: %zu; transfer metadata: %zu\n",
        sizeof(lan_client_snapshot), sizeof(lan_mirror_upload), sizeof(lan_mirror_transfer));
    free(g_lan_clients->json); free(g_lan_clients); g_lan_clients = NULL;
    alarm(0); return 0;
}
