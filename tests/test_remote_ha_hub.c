/* hub_rf's catalog frames for test_remote_ha.c: rf_ha.c built with the remote's code, so the
 * remote decodes what the Hub encodes. The Hub's globals rf_ha.c reads are stubs here (a separate
 * file: the Hub's and the remote's state headers do not go in one translation unit). */
#include "rf_ha.h"

paired_remote_t g_paired_remotes[MAX_PAIRED_REMOTES];
remote_version_t g_remote_versions[MAX_PAIRED_REMOTES];
volatile bool g_config_push_running;

int http_request_local(int port, const char *method, const char *endpoint, const char *json_body,
                       char *resp, size_t resp_len, int timeout_ms) {
    (void)port; (void)method; (void)endpoint; (void)json_body; (void)resp; (void)resp_len; (void)timeout_ms;
    return 500;
}

int rf_send_frame_acked(rf_frame_t *frame, int timeout_ms) {
    (void)frame; (void)timeout_ms;
    return -1;
}

int test_hub_ha_frames(const char *json, uint8_t slot, rf_frame_t *out, int max, uint16_t *tag) {
    static rf_ha_catalog_t c;
    rf_ha_catalog_parse(json, &c);
    if (tag) *tag = c.tag;
    return rf_ha_build_frames(&c, slot, out, max);
}
