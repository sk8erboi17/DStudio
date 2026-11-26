/* Resumable derived snapshots. Owner: the HTTP loop. Identity: client + random
 * immutable-snapshot ID + total UTF-8 byte length. Four receiving transfers,
 * eight receiving/completed receipts, sharing the upload pool's 64 MiB budget.
 * Each part is <=8 KiB and only one worker may own a transfer's candidate.
 * Allocation, copying, duplicate-byte comparison and final JSON validation run
 * on that private worker. The owner commits only its bounded offset/ownership
 * receipt; a final whole-snapshot admission is revalidated before publication.
 * Acknowledged parts survive a broken connection. Exact duplicates are safe;
 * a gap, changed total/client, mismatched duplicate or invalid final body fails
 * closed. Completed receipts retain only the final part's SHA-256, never a
 * second transcript. Idle entries expire after 90s; progress is count/byte
 * bounded (at most 2048 parts), not cut off by a whole-upload clock. Shutdown
 * cancels workers and retires all buffers. No persistence, model/KV or tool
 * state lives here, and a host restart requires resending the derived view.
 */
static void lan_sha256_hex(const void *data, size_t n, char out[65]); /* shared LAN SHA-256 below */
static void lan_mirror_transfers_expire(int all) {
    long long now = model_rpc_now_ms();
    lan_mirror_transfer **link = &g_lan_mirror_transfers;
    while (*link) {
        lan_mirror_transfer *t = *link;
        if (!t->busy && (all || !t->touched || now - t->touched >= 90000)) {
            *link = t->next;
            if (!t->complete) g_lan_mirror_upload_bytes -= t->total;
            free(t->body); free(t);
        } else link = &t->next;
    }
}

static int lan_mirror_part_query(const char *path, char *client, char *id,
                                  size_t *offset, size_t *total) {
    const char *p = strchr(path, '?'); if (!p) return 0;
    char fields[4][128] = {{0}}; unsigned seen = 0;
    for (p++; *p;) {
        const char *end = strchr(p, '&'); if (!end) end = p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p)); if (!eq) return 0;
        const char *keys[] = {"part", "client", "offset", "total"}; int key = -1;
        for (int i = 0; i < 4; i++) if ((size_t)(eq - p) == strlen(keys[i]) && !memcmp(p, keys[i], (size_t)(eq - p))) key = i;
        size_t n = (size_t)(end - eq - 1);
        if (key < 0 || (seen & (1u << key)) || !n || n >= sizeof fields[0]) return 0;
        memcpy(fields[key], eq + 1, n); fields[key][n] = 0; seen |= 1u << key;
        p = *end ? end + 1 : end;
    }
    if (seen != 15 || !lan_client_id_ok(fields[0]) || strlen(fields[0]) >= 64 || !lan_client_id_ok(fields[1])) return 0;
    size_t numbers[2] = {0};
    for (int i = 0; i < 2; i++) for (const char *n = fields[i + 2]; *n; n++) {
        if (*n < '0' || *n > '9' || numbers[i] > LAN_MIRROR_BODY_MAX / 10) return 0;
        numbers[i] = numbers[i] * 10 + (unsigned)(*n - '0');
        if (numbers[i] > LAN_MIRROR_BODY_MAX) return 0;
    }
    cstr_copy(id, 64, fields[0]); cstr_copy(client, 128, fields[1]);
    *offset = numbers[0]; *total = numbers[1]; return *total > 0;
}

static int lan_mirror_part_admit(int fd, const char *path, long length,
                                 lan_mirror_transfer **out, size_t *offset) {
    char client[128], id[64]; size_t total;
    if (!lan_mirror_part_query(path, client, id, offset, &total) || length <= 0 ||
        length > (long)LAN_MIRROR_PART_MAX || *offset >= total || *offset % LAN_MIRROR_PART_MAX ||
        (size_t)length != (total - *offset < LAN_MIRROR_PART_MAX ? total - *offset : LAN_MIRROR_PART_MAX)) {
        send_json_cors(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid mirror part bounds\"}"); return 0;
    }
    lan_mirror_transfers_expire(0);
    lan_mirror_transfer *found = NULL; int entries = 0, receiving = 0;
    for (lan_mirror_transfer *t = g_lan_mirror_transfers; t; t = t->next) {
        entries++; receiving += !t->complete;
        if (!strcmp(t->id, id) && !strcmp(t->client, client)) found = t;
    }
    if (found && (found->total != total || *offset > found->have)) {
        send_json_cors(fd, "409 Conflict", "{\"ok\":false,\"error\":\"mirror transfer identity/offset changed\"}"); return 0;
    }
    if (!found) {
        if (*offset) { send_json_cors(fd, "409 Conflict", "{\"ok\":false,\"restart\":true}"); return 0; }
        /* A client has one immutable flight; refuse a second receiving ID
         * rather than racing two candidate buffers into its same mirror. */
        for (lan_mirror_transfer *t = g_lan_mirror_transfers; t; t = t->next)
            if (!t->complete && !strcmp(t->client, client)) {
                send_json_cors(fd, "503 Service Unavailable", "{\"ok\":false,\"code\":\"mirror_busy\"}"); return 0;
            }
        if (receiving >= 4 || total > LAN_MIRROR_BYTES_MAX - g_lan_mirror_upload_bytes) goto busy;
        if (entries >= 8) {
            lan_mirror_transfer *oldest = NULL;
            for (lan_mirror_transfer *t = g_lan_mirror_transfers; t; t = t->next)
                if (t->complete && !t->busy && (!oldest || t->touched < oldest->touched)) oldest = t;
            if (!oldest) goto busy;
            oldest->touched = 0; lan_mirror_transfers_expire(0);
        }
        found = calloc(1, sizeof *found); if (!found) goto busy;
        cstr_copy(found->client, sizeof found->client, client); cstr_copy(found->id, sizeof found->id, id);
        found->total = total; found->admission = ++g_lan_mirror_admission;
        found->next = g_lan_mirror_transfers; g_lan_mirror_transfers = found;
        g_lan_mirror_upload_bytes += total;
    }
    if (found->busy) goto busy;
    found->touched = model_rpc_now_ms(); *out = found; return 1;
busy:
    send_json_cors(fd, "503 Service Unavailable", "{\"ok\":false,\"code\":\"mirror_busy\"}"); return 0;
}

static int lan_mirror_part_prepare(lan_mirror_upload *job) {
    const lan_mirror_transfer *t = job->transfer;
    job->next_offset = t->have;
    lan_sha256_hex(job->body, job->len, job->digest);
    if (t->complete) {
        return job->offset == t->last_offset && job->len == t->last_len &&
            !strcmp(job->digest, t->last_digest) ? 200 : 409;
    }
    if (job->offset < t->have) {
        return job->offset + job->len <= t->have && job->candidate &&
            !memcmp(job->candidate + job->offset, job->body, job->len) ? 202 : 409;
    }
    if (job->offset != t->have) return 409;
    if (!job->candidate) { job->candidate = malloc(t->total + 1); if (!job->candidate) return 503; }
    memcpy(job->candidate + job->offset, job->body, job->len);
    job->next_offset = job->offset + job->len;
    if (job->next_offset != t->total) return 202;
    job->candidate[t->total] = 0;
    lan_mirror_upload view = {.body = job->candidate, .len = t->total};
    if (!lan_mirror_validate(&view) || strcmp(view.id, t->client)) return 400;
    cstr_copy(job->id, sizeof job->id, view.id); cstr_copy(job->name, sizeof job->name, view.name);
    return 200;
}
