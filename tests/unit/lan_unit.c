#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define main dstudio_embedded_main_for_tests
#include "../../src/dstudio.c"
#undef main

static uint32_t ip4(const char *s) {
    struct in_addr a;
    assert(inet_pton(AF_INET, s, &a) == 1);
    return ntohl(a.s_addr);
}

static int test_valid_utf8(const unsigned char *s) {
    while (*s) {
        if (*s < 0x80) { s++; continue; }
        int continuation = 0;
        if ((*s & 0xe0) == 0xc0) continuation = 1;
        else if ((*s & 0xf0) == 0xe0) continuation = 2;
        else if ((*s & 0xf8) == 0xf0) continuation = 3;
        else return 0;
        s++;
        for (int i = 0; i < continuation; i++, s++)
            if ((*s & 0xc0) != 0x80) return 0;
    }
    return 1;
}

#ifndef _WIN32
/* The engine has no LAN authorization of its own: only the DStudio listener
 * may face the network. Launch a fixture ds4-server through the real spawn path
 * and read back the address the process was actually told to bind. */
static void engine_listens_on_loopback(const char *listener) {
    char temp[] = "/tmp/dstudio-lan-engine.XXXXXX", path[2048], got[64] = "";
    assert(mkdtemp(temp));
    snprintf(path, sizeof path, "%s/gguf", temp);
    assert(!mkdir(path, 0755));
    snprintf(path, sizeof path, "%s/%s", temp, MODEL_STD);
    assert(jsonl_write_file(path, "fixture", 7));
    static const char script[] =
        "#!/bin/sh\n"
        "while [ $# -gt 0 ]; do\n"
        "  [ \"$1\" = --host ] && { printf %s \"$2\" > host.tmp; mv host.tmp host; }\n"
        "  shift\n"
        "done\n";
    snprintf(path, sizeof path, "%s/ds4-server", temp);
    assert(jsonl_write_file(path, script, sizeof script - 1) && !chmod(path, 0755));

    /* A port nobody listens on, released again before the launch. */
    int probe = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t any_len = sizeof any;
    assert(probe >= 0 && !bind(probe, (struct sockaddr *)&any, sizeof any) &&
           !getsockname(probe, (struct sockaddr *)&any, &any_len));
    close(probe);

    char saved_dir[sizeof g_ds4_dir], saved_model[sizeof g_model_override], saved_bind[sizeof g_bind_host];
    cstr_copy(saved_dir, sizeof saved_dir, g_ds4_dir);
    cstr_copy(saved_model, sizeof saved_model, g_model_override);
    cstr_copy(saved_bind, sizeof saved_bind, g_bind_host);
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, temp);
    cstr_copy(g_model_override, sizeof g_model_override, MODEL_STD);
    cstr_copy(g_bind_host, sizeof g_bind_host, listener);

    engine_cfg cfg = ENGINE_DEFAULTS;
    cfg.ssd_streaming = SSD_STREAMING_OFF;
    cfg.port = ntohs(any.sin_port);
    launch_prepared prepared = { .server_pld = -1 };   /* plain ds4-server */
    char error[512] = "";
    if (!spawn_server_prepared(&cfg, error, sizeof error, &prepared)) {
        fprintf(stderr, "lan_unit: fixture engine did not start: %s\n", error);
        abort();
    }
    int status = 0;
    assert(waitpid(g_child, &status, 0) == g_child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(g_out_fd); close(g_err_fd);
    g_out_fd = g_err_fd = -1; g_child = -1; g_mode = ENGINE_NONE;

    snprintf(path, sizeof path, "%s/host", temp);
    FILE *f = fopen(path, "r");
    assert(f && fgets(got, sizeof got, f));
    fclose(f);
    if (strcmp(got, "127.0.0.1")) {
        fprintf(stderr, "lan_unit: listener %s started the engine on %s\n", listener, got);
        abort();
    }
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, saved_dir);
    cstr_copy(g_model_override, sizeof g_model_override, saved_model);
    cstr_copy(g_bind_host, sizeof g_bind_host, saved_bind);
    rm_rf(temp);
}
#endif

int main(void) {
#ifndef _WIN32
    engine_listens_on_loopback("127.0.0.1");
    engine_listens_on_loopback("0.0.0.0");
    {
        char label[160] = "";
        assert(image_error_label_json(
            "{\"ok\":false,\"state\":\"error\",\"label\":\"VAE decode failed\"}",
            label, sizeof label));
        assert(!strcmp(label, "VAE decode failed"));
        assert(!image_error_label_json(
            "{\"ok\":true,\"state\":\"running\",\"label\":\"sampling\"}",
            label, sizeof label));
        label[0] = '\0';
        assert(image_error_label_json(
            "{\"ok\":false,\"state\":\"error\"}", label, sizeof label));
        assert(!strcmp(label, "Local image inference failed."));
    }
    {
        int plen[] = { 7000, 4000 };
        pdf_rag_chunk *chunks = NULL;
        int n = pdf_build_rag_chunks(plen, 2, 2, &chunks);
        assert(n == 5);
        assert(chunks[0].page == 0 && chunks[0].start == 0 && chunks[0].len == 3200);
        assert(chunks[1].page == 0 && chunks[1].start == 2700);
        assert(chunks[2].page == 0 && chunks[2].start == 5400 && chunks[2].len == 1600);
        assert(chunks[3].page == 1 && chunks[3].start == 0);
        assert(chunks[4].page == 1 && chunks[4].start == 2700 && chunks[4].len == 1300);
        free(chunks);

        const char *pages[] = { "abcdefghij", "klmnopqrst", "uvwxyzABCD" };
        int short_len[] = { 10, 10, 10 };
        pdf_rag_chunk middle = { 1, 0, 10 };
        char *window = pdf_rag_chunk_text(pages, short_len, 3, &middle);
        assert(window);
        assert(strstr(window, "Previous page tail:\nabcdefghij") != NULL);
        assert(strstr(window, "Physical PDF page 2 passage:\nklmnopqrst") != NULL);
        assert(strstr(window, "Next page head:\nuvwxyzABCD") != NULL);
        free(window);

        /* Every independently chosen byte boundary must be moved to a UTF-8
         * code-point boundary before it is JSON-escaped for the sidecar. */
        char prev_utf8[322], next_utf8[323];
        memset(prev_utf8, 'p', sizeof prev_utf8 - 1);
        prev_utf8[0] = (char)0xe2; prev_utf8[1] = (char)0x80; prev_utf8[2] = (char)0x94;
        prev_utf8[321] = '\0';
        memset(next_utf8, 'n', sizeof next_utf8 - 1);
        next_utf8[318] = (char)0xe2; next_utf8[319] = (char)0x80; next_utf8[320] = (char)0x94;
        next_utf8[322] = '\0';
        const char current_utf8[] = { (char)0xe2, (char)0x80, (char)0x94,
                                      'b', 'o', 'd', 'y', '\0' };
        const char *utf8_pages[] = { prev_utf8, current_utf8, next_utf8 };
        int utf8_len[] = { 321, 7, 322 };
        pdf_rag_chunk split_middle = { 1, 1, 6 };
        window = pdf_rag_chunk_text(utf8_pages, utf8_len, 3, &split_middle);
        assert(window);
        assert(test_valid_utf8((const unsigned char *)window));
        assert(strstr(window, "Physical PDF page 2 passage:\nbody") != NULL);
        free(window);

        pdf_rag_term terms[PDF_RAG_MAX_QUERY_TERMS] = {0};
        int nt = pdf_rag_terms("HNSW nearest-neighbor nearest", terms,
                               PDF_RAG_MAX_QUERY_TERMS);
        assert(nt == 3); /* duplicate query terms are collapsed */
        int first = -1;
        pdf_rag_term cat = { "cat", 3, 0 };
        int count = 0;
        pdf_rag_term_counts("cat concatenate CAT", 19, &cat, 1, &count, &first);
        assert(count == 2);
        assert(first == 0);

        int scores[PDF_MAX_TOTAL_PAGES];
        unsigned char selected[PDF_MAX_TOTAL_PAGES];
        for (int i = 0; i < PDF_MAX_TOTAL_PAGES; i++) scores[i] = INT_MIN;
        scores[0] = 100; scores[1] = 99; scores[2] = 20;
        scores[4] = 40; scores[5] = 98; scores[6] = 35;
        scores[8] = 30; scores[9] = 97; scores[10] = 25;
        assert(pdf_select_semantic_pages(selected, scores, 0, 10, 6) == 6);
        assert(selected[0] && selected[5] && selected[9]);
    }
#endif
#ifndef _WIN32
    char lock_path[] = "/tmp/dstudio-lock-test.XXXXXX";
    int lock_fd = mkstemp(lock_path);
    assert(lock_fd >= 0);
    assert(setenv("DS4_LOCK_FILE", lock_path, 1) == 0);
    assert(flock(lock_fd, LOCK_EX | LOCK_NB) == 0);
    assert(ftruncate(lock_fd, 0) == 0);
    dprintf(lock_fd, "%ld\n", (long)getpid());
    assert(ds4_instance_lock_owner() == getpid());
    assert(flock(lock_fd, LOCK_UN) == 0);
    assert(ds4_instance_lock_owner() == 0);
    close(lock_fd);
    unlink(lock_path);
    unsetenv("DS4_LOCK_FILE");
#endif
    assert(!ipv4_usable_lan(ip4("127.0.0.1")));
    assert(!ipv4_usable_lan(ip4("169.254.1.10")));
    assert(ipv4_usable_lan(ip4("192.168.1.10")));
    assert(ipv4_usable_lan(ip4("25.17.235.135")));

    assert(ipv4_private_lan(ip4("10.1.2.3")));
    assert(ipv4_private_lan(ip4("192.168.1.207")));
    assert(ipv4_private_lan(ip4("172.16.0.1")));
    assert(ipv4_private_lan(ip4("172.31.255.254")));
    assert(!ipv4_private_lan(ip4("172.32.0.1")));
    assert(!ipv4_private_lan(ip4("25.17.235.135")));

    char out[INET_ADDRSTRLEN];
    assert(lan_ip_text(" 192.168.1.207\n", out, sizeof out));
    assert(strcmp(out, "192.168.1.207") == 0);
    assert(lan_ip_text("\t25.17.235.135 extra\n", out, sizeof out));
    assert(strcmp(out, "25.17.235.135") == 0);
    assert(!lan_ip_text("127.0.0.1\n", out, sizeof out));
    assert(!lan_ip_text("169.254.5.7\n", out, sizeof out));
    assert(!lan_ip_text("not-an-ip\n", out, sizeof out));

    const char *glm_catalog =
        "HTTP/1.1 200 OK\r\n\r\n{\"data\":[{\"id\":\"glm-5.3-flash\",\"owned_by\":\"ds4.c\"}]}";
    const char *deepseek_catalog =
        "HTTP/1.1 200 OK\r\n\r\n{\"data\":[{\"id\":\"deepseek-v4-flash\",\"owned_by\":\"ds4.c\"}]}";
    const char *laguna_catalog =
        "HTTP/1.1 200 OK\r\n\r\n{\"data\":[{\"id\":\"laguna-s-2.1\",\"owned_by\":\"ds4.c\"}]}";
    snprintf(g_model_override, sizeof g_model_override, "%s", MODEL_GLM53_Q2);
    assert(ds4_catalog_matches_selected_model(glm_catalog));
    assert(!ds4_catalog_matches_selected_model(deepseek_catalog));
    snprintf(g_model_override, sizeof g_model_override, "%s", MODEL_LAGUNA);
    assert(ds4_catalog_matches_selected_model(laguna_catalog));
    assert(!ds4_catalog_matches_selected_model(glm_catalog));
    snprintf(g_model_override, sizeof g_model_override, "%s", MODEL_FLASH);
    assert(ds4_catalog_matches_selected_model(deepseek_catalog));
    assert(!ds4_catalog_matches_selected_model(glm_catalog));
    g_model_override[0] = '\0';

#ifndef _WIN32
    /* A server with metrics can still be the old, non-optimized GLM build.
     * Check the binary contract without loading a model or opening a port. */
    char runtime_dir[] = "/tmp/dstudio-runtime-test.XXXXXX";
    assert(mkdtemp(runtime_dir));
    char previous_ds4[DSTUDIO_PATH_MAX];
    cstr_copy(previous_ds4, sizeof previous_ds4, g_ds4_dir);
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, runtime_dir);
    char runtime_file[PATH_MAX];
    snprintf(runtime_file, sizeof runtime_file, "%s/ds4.c", runtime_dir);
    FILE *runtime_fp = fopen(runtime_file, "wb");
    assert(runtime_fp);
    fputs("static bool ds4_model_is_glm53", runtime_fp);
    fclose(runtime_fp);
    snprintf(runtime_file, sizeof runtime_file, "%s/ds4-server", runtime_dir);
    runtime_fp = fopen(runtime_file, "wb");
    assert(runtime_fp);
    fputs("decode_tokens_per_second\n decode_elapsed_seconds", runtime_fp);
    fclose(runtime_fp);
    assert(chmod(runtime_file, 0700) == 0);
#ifdef __APPLE__
    assert(!setup_server_metrics_binary_ready());
#else
    assert(setup_server_metrics_binary_ready());
#endif
    runtime_fp = fopen(runtime_file, "ab");
    assert(runtime_fp);
    fputs("\nDS4_METAL_DISABLE_M2_GLM53_TOP8_STREAM_ADDR", runtime_fp);
    fclose(runtime_fp);
    assert(setup_server_metrics_binary_ready());
#ifdef __APPLE__
    char metal_file[PATH_MAX];
    snprintf(metal_file, sizeof metal_file, "%s/ds4_metal.m", runtime_dir);
    runtime_fp = fopen(metal_file, "wb");
    assert(runtime_fp);
    fputs("updated Metal implementation", runtime_fp);
    fclose(runtime_fp);
    struct timespec binary_times[2] = {{100, 0}, {100, 0}};
    struct timespec source_times[2] = {{200, 0}, {200, 0}};
    assert(utimensat(AT_FDCWD, runtime_file, binary_times, 0) == 0);
    assert(utimensat(AT_FDCWD, metal_file, source_times, 0) == 0);
    assert(!setup_server_metrics_binary_ready()); /* Same capability, stale code. */
    binary_times[0].tv_sec = binary_times[1].tv_sec = 200;
    source_times[0].tv_nsec = source_times[1].tv_nsec = 500000000;
    assert(utimensat(AT_FDCWD, runtime_file, binary_times, 0) == 0);
    assert(utimensat(AT_FDCWD, metal_file, source_times, 0) == 0);
    assert(!setup_server_metrics_binary_ready()); /* Same second still invalidates. */
    binary_times[0].tv_sec = binary_times[1].tv_sec = 300;
    assert(utimensat(AT_FDCWD, runtime_file, binary_times, 0) == 0);
    assert(setup_server_metrics_binary_ready());
    assert(unlink(metal_file) == 0);
#endif
    assert(unlink(runtime_file) == 0);
    snprintf(runtime_file, sizeof runtime_file, "%s/ds4.c", runtime_dir);
    assert(unlink(runtime_file) == 0);
    assert(rmdir(runtime_dir) == 0);
    cstr_copy(g_ds4_dir, sizeof g_ds4_dir, previous_ds4);

    char data_dir[] = "/tmp/dstudio-port-test.XXXXXX";
    assert(mkdtemp(data_dir));
    assert(setenv("DS4UI_DATA_DIR", data_dir, 1) == 0);
    assert(persist_http_port(15550));
    char port_file[PATH_MAX];
    snprintf(port_file, sizeof port_file, "%s/http-port", data_dir);
    FILE *pf = fopen(port_file, "rb");
    assert(pf);
    int saved_port = 0;
    assert(fscanf(pf, "%d", &saved_port) == 1 && saved_port == 15550);
    fclose(pf);

    char checkout_dir[PATH_MAX], checkout_file[PATH_MAX], loaded_checkout[PATH_MAX];
    snprintf(checkout_dir, sizeof checkout_dir, "%s/ds4 custom", data_dir);
    assert(mkdir(checkout_dir, 0755) == 0);
    assert(persist_ds4_checkout(checkout_dir));
    assert(load_persisted_ds4_checkout(loaded_checkout, sizeof loaded_checkout));
    assert(strcmp(loaded_checkout, checkout_dir) == 0);
    snprintf(checkout_file, sizeof checkout_file, "%s/engine-checkout", data_dir);
    unlink(checkout_file);
    rmdir(checkout_dir);
    unlink(port_file);
    rmdir(data_dir);
    unsetenv("DS4UI_DATA_DIR");
#endif

    assert(lan_client_id_ok("client-abc_123.test"));
    assert(!lan_client_id_ok("ab"));
    assert(!lan_client_id_ok("client with spaces"));
    assert(!lan_client_id_ok("client/slash"));

    char err[256] = {0};
    remote_start_cfg remote_start = {0};
    assert(parse_remote_start(
        "{\"modelBackend\":\"remote\",\"remoteBaseUrl\":\"http://25.17.235.135:5500\",\"remoteModel\":\"ds4\"}",
        1, &remote_start, err, sizeof err));
    assert(strcmp(remote_start.base_url, "http://25.17.235.135:5500") == 0);
    assert(strcmp(remote_start.model, "ds4") == 0);
    assert(g_remote_base_url[0] == '\0' && g_remote_model[0] == '\0');
    assert(parse_remote_start(
        "{\"modelBackend\":\"remote\",\"remoteBaseUrl\":\"https://25.17.235.135:5500\"}",
        1, &remote_start, err, sizeof err));
    assert(strcmp(remote_start.base_url, "https://25.17.235.135:5500") == 0);
    assert(!parse_remote_start(
        "{\"modelBackend\":\"remote\",\"remoteBaseUrl\":\"http://25.17.235.135:5500\"}",
        0, &remote_start, err, sizeof err));
    assert(strstr(err, "only valid for agent/design") != NULL);
    assert(!parse_remote_start("{\"lanClient\":true}", 1, &remote_start, err, sizeof err));
    assert(strstr(err, "remote model host") != NULL);
    assert(parse_remote_start("{}", 1, &remote_start, err, sizeof err));
    assert(remote_start.base_url[0] == '\0');
    assert(remote_start.model[0] == '\0');

    engine_cfg remote_cfg = ENGINE_DEFAULTS;
    assert(ENGINE_DEFAULTS.port == 28000);
    assert(ENGINE_DEFAULTS.ctx == 65536);
    assert(ENGINE_DEFAULTS.ssd_streaming == SSD_STREAMING_OFF);
    assert(strcmp(MODEL_FLASH, MODEL_STD) == 0);
    assert(strcmp(variant_rel("flash"), MODEL_STD) == 0);
    engine_cfg parsed_default = ENGINE_DEFAULTS;
    int parsed_bad = 0;
    parse_cfg("{}", &parsed_default, &parsed_bad);
    assert(!parsed_bad && parsed_default.port == 28000);
    parse_cfg("{\"model\":\"standard\"}", &parsed_default, &parsed_bad);
    assert(!parsed_bad);
    /* Modified-weight selections are no longer offered: rejected, not remapped. */
    parse_cfg("{\"model\":\"uncensored\"}", &parsed_default, &parsed_bad);
    assert(parsed_bad);

    const unsigned long long gib = 1024ull * 1024ull * 1024ull;
    assert(flash_context_memory_bytes(65536) < gib);
    assert(flash_context_memory_bytes(1048576) > 10ull * gib);
    assert(flash_context_memory_bytes(1048576) < 11ull * gib);
    assert(flash_largest_safe_context(1048576, 86720111488ull, 0, 88ull * gib) == 262144);
    assert(flash_largest_safe_context(1048576, 86720111488ull, 5989114272ull, 88ull * gib) == 0);
#ifdef __APPLE__
    if (file_present(MODEL_STD) && file_present(MODEL_DSPARK_UPSTREAM) &&
        local_metal_budget_bytes() > 0) {
        engine_cfg oversized = ENGINE_DEFAULTS;
        oversized.ctx = 1048576;
        oversized.ssd_streaming = SSD_STREAMING_OFF;
        g_dspark_enabled = 1;
        char adjustment[384] = "";
        unsigned long long required = 0, budget = 0;
        int requested_dspark = 1;
        assert(!normalize_flash_memory_request(&oversized, 0, current_model_rel(), &requested_dspark, 0,
                                              adjustment, sizeof adjustment,
                                              &required, &budget));
        assert(g_dspark_enabled);
        assert(oversized.ctx == 1048576);
        assert(required > budget && budget > 0);
        assert(strstr(adjustment, "exceeds this Mac's") != NULL);
        assert(strstr(adjustment, "terminate the engine") != NULL);
        assert(normalize_flash_memory_request(&oversized, 0, current_model_rel(), &requested_dspark, 1,
                                             adjustment, sizeof adjustment,
                                             &required, &budget));
        assert(g_dspark_enabled);
        assert(strstr(adjustment, "user confirmation") != NULL);
    }
#endif

    remote_cfg.ssd_streaming = SSD_STREAMING_ON;
    char ssd_reason[192] = "", ssd_err[256] = "";
    assert(engine_effective_ssd_streaming(&remote_cfg, 1, ssd_reason, sizeof ssd_reason,
                                          ssd_err, sizeof ssd_err) == -1);
    assert(strstr(ssd_err, "local-engine-only") != NULL);
    remote_cfg.ssd_streaming = SSD_STREAMING_AUTO;
    g_dspark_enabled = 1;
    assert(engine_effective_ssd_streaming(&remote_cfg, 0, ssd_reason, sizeof ssd_reason,
                                          ssd_err, sizeof ssd_err) == 0);
    assert(strstr(ssd_reason, "DSpark") != NULL);
    remote_cfg.ssd_streaming = SSD_STREAMING_ON;
    assert(engine_effective_ssd_streaming(&remote_cfg, 0, ssd_reason, sizeof ssd_reason,
                                          ssd_err, sizeof ssd_err) == -1);
    assert(strstr(ssd_err, "DSpark") != NULL);
    g_dspark_enabled = 0;
    remote_cfg.ssd_streaming = SSD_STREAMING_AUTO;
    assert(engine_effective_ssd_streaming(&remote_cfg, 0, ssd_reason, sizeof ssd_reason,
                                          ssd_err, sizeof ssd_err) == 0);
    assert(strstr(ssd_reason, "sole active heavyweight model") != NULL);

    snprintf(g_bind_host, sizeof g_bind_host, "127.0.0.1");
    assert(lan_public_path_allowed("GET", "/"));
    assert(lan_public_path_allowed("GET", "/remote"));
    assert(lan_public_path_allowed("POST", "/api/remote/chat"));
    assert(lan_public_path_allowed("POST", "/api/lan-client/chats"));
    assert(lan_public_path_allowed("OPTIONS", "/api/lan-client/chats"));
    assert(lan_public_path_allowed("GET", "/api/lan-health"));
    assert(lan_public_path_allowed("OPTIONS", "/api/lan-health"));
    assert(!lan_public_path_allowed("POST", "/api/lan-health"));
    assert(!lan_public_path_allowed("POST", "/api/web-search"));
    assert(!lan_public_path_allowed("POST", "/api/web-read"));
    assert(!lan_public_path_allowed("POST", "/api/http-probe"));
    assert(!lan_public_path_allowed("OPTIONS", "/api/web-search"));
    assert(!lan_public_path_allowed("GET", "/api/store"));
    assert(!lan_public_path_allowed("GET", "/api/lan-client/chats"));
    assert(!lan_public_path_allowed("GET", "/v1/models"));

    snprintf(g_bind_host, sizeof g_bind_host, "0.0.0.0");
    assert(lan_public_path_allowed("GET", "/v1/models"));
    assert(lan_public_path_allowed("POST", "/v1/chat/completions"));
    assert(lan_public_path_allowed("POST", "/api/web-search"));
    assert(lan_public_path_allowed("POST", "/api/web-read"));
    assert(lan_public_path_allowed("POST", "/api/http-probe"));
    assert(lan_public_path_allowed("OPTIONS", "/api/web-search"));
    assert(lan_public_path_allowed("OPTIONS", "/api/web-read"));
    assert(lan_public_path_allowed("OPTIONS", "/api/http-probe"));
    assert(!lan_public_path_allowed("OPTIONS", "/api/start"));
    assert(!lan_public_path_allowed("POST", "/api/start"));
    assert(!lan_public_path_allowed("POST", "/api/fs/list"));
    assert(!lan_public_path_allowed("POST", "/api/pdf/evidence"));
    assert(!lan_public_path_allowed("OPTIONS", "/api/pdf/evidence"));
    assert(!lan_public_path_allowed("GET", "/api/design/files"));
    assert(!lan_public_path_allowed("GET", "/api/store"));
    assert(!lan_public_path_allowed("POST", "/api/lan"));

    char cwd[DSTUDIO_PATH_MAX];
    assert(getcwd(cwd, sizeof cwd) != NULL);
    assert(setenv("DS4UI_PAGE_FROM_DISK", "1", 1) == 0);
    assert(chdir("tests/.build") == 0);
    size_t page_len = 0;
    char *page = read_page(&page_len);
    assert(page && page_len > 1000);
    free(page);
    size_t loading_len = 0;
    char *loading = read_loading_page(&loading_len);
    assert(loading && loading_len > 1000);
    free(loading);
    size_t annotator_len = 0;
    char *annotator = read_design_annotator(&annotator_len);
    assert(annotator && annotator_len > 1000);
    assert(mem_contains_ci(annotator, annotator_len, "dstudio:annotator:selected"));
    free(annotator);
    assert(chdir(cwd) == 0);
    unsetenv("DS4UI_PAGE_FROM_DISK");

    assert(design_preview_annotation_requested("?annotate=1"));
    assert(design_preview_annotation_requested("?t=42&annotate=1"));
    assert(design_preview_annotation_requested("?annotate=1&t=42"));
    assert(!design_preview_annotation_requested(""));
    assert(!design_preview_annotation_requested("?annotate=0"));
    assert(!design_preview_annotation_requested("?notannotate=1"));
    assert(!strcmp(design_content_type("assets/generated.mp4"), "video/mp4"));
    assert(!strcmp(design_content_type("assets/generated.webm"), "video/webm"));
    assert(!strcmp(design_content_type("assets/poster.avif"), "image/avif"));
    assert(!strcmp(design_content_type("SCREENS/LANDING.HTML"), "text/html; charset=utf-8"));
    assert(!strcmp(design_content_type("assets/HERO.MP4"), "video/mp4"));

    {
        char temp[] = "/tmp/dstudio-annotator-test-XXXXXX";
        assert(mkdtemp(temp) != NULL);
        char fixture[DSTUDIO_PATH_MAX];
        snprintf(fixture, sizeof fixture, "%s/landing.html", temp);
        FILE *f = fopen(fixture, "wb");
        assert(f != NULL);
        const char *document = "<!doctype html><html><head>"
            "<meta http-equiv=\"Content-Security-Policy\" content=\"script-src 'none'\">"
            "</head><body><main id=\"target\">fixture</main></body></html>";
        assert(fwrite(document, 1, strlen(document), f) == strlen(document));
        fclose(f);

        snprintf(g_design_dir, sizeof g_design_dir, "%s", temp);
        int pair[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        serve_design_project_file(pair[0], "landing.html", 0, 1);
        shutdown(pair[0], SHUT_WR);
        close(pair[0]);
        char response[20000];
        size_t used = 0;
        ssize_t chunk;
        while ((chunk = read(pair[1], response + used, sizeof response - 1 - used)) > 0) {
            used += (size_t)chunk;
            assert(used < sizeof response - 1);
        }
        assert(used > 0);
        response[used] = '\0';
        close(pair[1]);
        const char *bridge = strstr(response, "data-dstudio-preview-bridge=\"1\"");
        const char *meta = strstr(response, "Content-Security-Policy\" content");
        assert(bridge != NULL && meta != NULL && bridge < meta);
        assert(strstr(response, "Content-Type: text/html; charset=utf-8") != NULL);

        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        api_design_annotator_script(pair[0], 0);
        shutdown(pair[0], SHUT_WR);
        close(pair[0]);
        used = 0;
        while ((chunk = read(pair[1], response + used, sizeof response - 1 - used)) > 0) {
            used += (size_t)chunk;
            assert(used < sizeof response - 1);
        }
        assert(used > 0);
        response[used] = '\0';
        close(pair[1]);
        assert(strstr(response, "Content-Type: text/javascript; charset=utf-8") != NULL);
        assert(strstr(response, "dstudio:annotator:selected") != NULL);

        g_design_dir[0] = '\0';
        assert(unlink(fixture) == 0);
        assert(rmdir(temp) == 0);
    }

    int start = 25000 + (int)(getpid() % 20000);
    int p1 = start;
    int fd1 = open_first_listener("127.0.0.1", &p1);
    assert(fd1 >= 0);
#ifndef _WIN32
    assert((fcntl(fd1, F_GETFD, 0) & FD_CLOEXEC) != 0);
#endif
    int p2 = p1;
    int fd2 = open_first_listener("127.0.0.1", &p2);
    assert(fd2 >= 0);
    assert(p2 > p1);
    close(fd1);
    close(fd2);

    /* SHA-256 of LAN device tokens and pairing codes, against Python's
     * hashlib as the oracle (padding boundaries included). */
    {
        static const struct { size_t n; const char *hex; } vectors[] = {
            {0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
            {3, "6ab0dba1f4f1dfbb37b4f9eeb092c09fca4900ad32bdcd147d8dde35d6c87c35"},
            {55, "1deace58c745f3ecadde68a5923f494c3703fa73f0306483ccb898a5826e8d70"},
            {56, "06dbe23685750e4d3881ded95047abaf93fa8f9c5d3501dc57c717a72ff1398e"},
            {63, "47fb38b12335c9298d09280515c0666489a189d1554bb0ac1a0740806ce9d8b6"},
            {64, "dfa798724b1a8014994f363e5da7474ed26ce3757fb29e07aa47ad5a9352d37b"},
            {65, "dd2eab5a5507d7717c63ce953d9ac61752c21e664425ad1227054722a0d97f69"},
            {119, "c6e0f435df5d7d265baacca31e0602c00aa22fa6d3819aed664649294c743756"},
            {120, "17eb8960823a644bde3065620bb9d45931fe8993fd8eb692a17aff0fd725db6a"},
            {128, "3a9c1e22e20578eebe442238f431befd688bd56698eb7c77d95d3f97d8f58207"},
            {1000, "a9425c416f534025a4e2422bd14adba4ec3d4a68d10c3329be8df612964d2b6e"},
        };
        unsigned char msg[1000];
        for (size_t i = 0; i < sizeof msg; i++) msg[i] = (unsigned char)((i * 7 + 3) % 251);
        char hex[65];
        for (size_t v = 0; v < sizeof vectors / sizeof vectors[0]; v++) {
            lan_sha256_hex(msg, vectors[v].n, hex);
            assert(!strcmp(hex, vectors[v].hex));
        }
        lan_sha256_hex("abc", 3, hex);
        assert(!strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
        char *million = malloc(1000000);
        assert(million);
        memset(million, 'a', 1000000);
        lan_sha256_hex(million, 1000000, hex);
        free(million);
        assert(!strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
        assert(lan_digest_equal(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
        assert(!lan_digest_equal(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd1"));
    }

    puts("lan_unit: ok");
    return 0;
}
