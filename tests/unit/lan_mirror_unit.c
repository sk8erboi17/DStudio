/* Real production workers and sockets, deterministic preparation barriers.
 * No source-string assertions, model, user profile or external network. */
#define DSTUDIO_LAN_MIRROR_TEST 1
#define main dstudio_embedded_main
#include "../../src/dstudio.c"
#undef main
#include <assert.h>
static pthread_mutex_t barrier_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t barrier_changed = PTHREAD_COND_INITIALIZER;
static int entered, release_workers;
static void prepared(lan_mirror_upload *job) {
    assert(job->body && job->id[0]);
    pthread_mutex_lock(&barrier_lock);
    entered++; pthread_cond_broadcast(&barrier_changed);
    while (!release_workers) pthread_cond_wait(&barrier_changed, &barrier_lock);
    pthread_mutex_unlock(&barrier_lock);
}
static int admit(const char *body) {
    int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(lan_mirror_begin(pair[1], body, strlen(body), (long)strlen(body)));
    return pair[0];
}
int main(void) {
    signal(SIGPIPE, SIG_IGN); alarm(10);
    g_lan_mirror_prepared = prepared;
    int a = admit("{\"clientId\":\"first\",\"chats\":[{\"text\":\"ORIGINAL\"}]}");
    int b = admit("{\"clientId\":\"second\",\"chats\":[{\"text\":\"SECOND\"}]}");
    pthread_mutex_lock(&barrier_lock);
    while (entered != 2) pthread_cond_wait(&barrier_changed, &barrier_lock);
    pthread_mutex_unlock(&barrier_lock);
    assert(!g_lan_clients && g_lan_clients_rev == 0);
    for (int i = 0; i < 100; i++) lan_mirror_tick();
    assert(!g_lan_clients && g_lan_clients_rev == 0);
    puts("PASS two independent preparations overlap; neither can mutate the catalog");
    pthread_mutex_lock(&barrier_lock); release_workers = 1; pthread_cond_broadcast(&barrier_changed); pthread_mutex_unlock(&barrier_lock);
    while (g_lan_mirror_uploads) {lan_mirror_tick(); usleep(1000);}
    close(a); close(b);
    assert(g_lan_clients_rev == 2 && lan_client_find("first") && lan_client_find("second"));
    for (int i = 0; i < 100; i++) lan_mirror_tick();
    assert(g_lan_clients_rev == 2);
    puts("PASS each candidate publishes once; repeated owner passes cannot duplicate a commit");
    pthread_mutex_lock(&barrier_lock); entered = release_workers = 0; pthread_mutex_unlock(&barrier_lock);
    a = admit("{\"clientId\":\"first\",\"chats\":[{\"text\":\"MUST NOT REPLACE ORIGINAL\"}]}");
    pthread_mutex_lock(&barrier_lock);
    while (entered != 1) pthread_cond_wait(&barrier_changed, &barrier_lock);
    pthread_mutex_unlock(&barrier_lock);
    MIRROR_LOCK(); g_lan_mirror_uploads->canceled = 1; MIRROR_UNLOCK();
    pthread_mutex_lock(&barrier_lock); release_workers = 1; pthread_cond_broadcast(&barrier_changed); pthread_mutex_unlock(&barrier_lock);
    while (g_lan_mirror_uploads) {lan_mirror_tick(); usleep(1000);}
    close(a);
    assert(g_lan_clients_rev == 2 && !strstr(lan_client_find("first")->json, "MUST NOT"));
    puts("PASS cancellation after preparation is revalidated before publication; prior data survives");
    while (g_lan_clients) {lan_client_snapshot *next = g_lan_clients->next; free(g_lan_clients->json); free(g_lan_clients); g_lan_clients = next;}
    alarm(0); return 0;
}
