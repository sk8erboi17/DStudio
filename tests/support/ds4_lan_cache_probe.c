/* Compile against each exact isolated upstream tree. These are the upstream
 * cache-index/header tests with authored checkpoint fixtures, not inference or
 * a claim that a tensor payload was numerically restored. No network address
 * participates in the server's production prefix lookup API. */
#define DS4_SERVER_TEST 1
#define DS4_SERVER_TEST_NO_MAIN 1
#include "ds4_server.c"

int main(void) {
    test_kv_cache_lookup_uses_longest_text_prefix();
    test_kv_cache_lookup_rejects_wrong_model();
    test_kv_cache_lookup_rejects_stale_payload_abi();
    if (test_failures) return 1;
    puts("PASS native cache index: longest matching prefix; changed prefix misses; wrong model and stale payload ABI rejected");
    return 0;
}
