/*
 * hub_rf's side of the Home Assistant entities on the remotes (payload/source/rf_ha.c, discussion
 * #351 phase 2): the catalog file read and folded to ASCII, its tag, the RF_MSG_HA_ENTITY_CHUNK
 * frames, the domain and action table against the daemon's (ha_bridge.c), an RF_MSG_HA_ACTION
 * becoming POST /api/ha/action and its RF_MSG_HA_RESULT, and the catalog sent only to remotes
 * that report RF_CAP_HA_ENTITIES and do not hold it.
 * The daemon and the radio are stubs.
 *
 * Build: gcc -Wall -O2 -Ipayload/source tests/test_rf_ha.c payload/source/rf_ha.c \
 *            payload/source/ha_bridge.c payload/source/cJSON.c -lpthread -lm
 */
#include "rf_ha.h"
#include "rf_spi.h"
#include "ha_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

uint8_t g_tx_seq;
paired_remote_t g_paired_remotes[MAX_PAIRED_REMOTES];
remote_version_t g_remote_versions[MAX_PAIRED_REMOTES];
volatile bool g_config_push_running;

static int failures;
#define CHECK(cond, ...) do { if (cond) { printf("  [PASS] "); } else { printf("  [FAIL] "); failures++; } printf(__VA_ARGS__); printf("\n"); } while (0)

/* ── Daemon stub ── */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_endpoint[64], s_body[256];
static int s_status = 200;
static int s_requests;
static int s_delay_ms;

int http_request_local(int port, const char *method, const char *endpoint, const char *json_body,
                       char *resp, size_t resp_len, int timeout_ms) {
    (void)port; (void)method; (void)timeout_ms;
    pthread_mutex_lock(&s_lock);
    snprintf(s_endpoint, sizeof(s_endpoint), "%s", endpoint);
    snprintf(s_body, sizeof(s_body), "%s", json_body ? json_body : "");
    s_requests++;
    int st = s_status, delay = s_delay_ms;
    pthread_mutex_unlock(&s_lock);
    if (delay) usleep((useconds_t)delay * 1000);
    if (resp && resp_len) snprintf(resp, resp_len, "{}");
    return st;
}

/* ── Radio stub: every frame sent ── */
#define MAX_SENT 512
static rf_frame_t s_sent[MAX_SENT];
static int s_nsent;
static int s_no_ack;

int rf_send_frame(rf_frame_t *frame) {
    pthread_mutex_lock(&s_lock);
    if (s_nsent < MAX_SENT) s_sent[s_nsent] = *frame;
    s_nsent++;
    pthread_mutex_unlock(&s_lock);
    return 0;
}
int rf_send_frame_acked(rf_frame_t *frame, int timeout_ms) {
    (void)timeout_ms;
    rf_send_frame(frame);
    pthread_mutex_lock(&s_lock);
    int rc = s_no_ack ? -1 : 0;
    pthread_mutex_unlock(&s_lock);
    return rc;
}

static void reset(int status) {
    pthread_mutex_lock(&s_lock);
    s_status = status;
    s_endpoint[0] = s_body[0] = '\0';
    s_requests = 0;
    s_nsent = 0;
    s_no_ack = 0;
    s_delay_ms = 0;
    pthread_mutex_unlock(&s_lock);
}

static int nsent(void) {
    pthread_mutex_lock(&s_lock);
    int n = s_nsent;
    pthread_mutex_unlock(&s_lock);
    return n;
}

/* Waits until the count of frames sent stays the same for 100 ms */
static int settle(void) {
    int last = -1, same = 0;
    for (int i = 0; i < 400 && same < 20; i++) {
        int n = nsent();
        same = n == last ? same + 1 : 0;
        last = n;
        usleep(5000);
    }
    return last;
}

static const char *k_catalog =
    "{\"version\":1,\"deviceId\":\"10\",\"entities\":["
    "{\"key\":\"light.led_hol\",\"domain\":\"light\",\"name\":\"LED-Hol\",\"area\":\"Hol\"},"
    "{\"key\":\"light.lumina_hol\",\"domain\":\"light\",\"name\":\"Lumin\xC4\x83 Hol \xC8\x98tefan\"},"
    "{\"key\":\"cover.blinds\",\"domain\":\"cover\",\"name\":\"Bedroom Blinds With A Very Long Name Indeed\",\"area\":\"Bedroom\"},"
    "{\"key\":\"weather.home\",\"domain\":\"weather\",\"name\":\"Weather\"},"
    "{\"key\":\"scene.movie\",\"domain\":\"scene\",\"name\":\"\"}]}";

static void write_file(const char *path, const char *text) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    fputs(text, f);
    fclose(f);
    rename(tmp, path);
}

static void test_ascii(void) {
    printf("ASCII folding\n");
    char out[64];
    CHECK(strcmp(rf_ha_ascii(out, sizeof(out), "Lumin\xC4\x83 \xC8\x98" "a\xC8\x9B" "i"), "Lumina Sati") == 0, "Romanian letters lose their accents: %s", out);
    CHECK(strcmp(rf_ha_ascii(out, sizeof(out), "K\xC3\xBC" "che \xE2\x80\x93 Licht"), "Kuche - Licht") == 0, "German and a dash: %s", out);
    CHECK(strcmp(rf_ha_ascii(out, sizeof(out), "\xE2\x98\x80 Sun"), "? Sun") == 0, "other characters become '?': %s", out);
    CHECK(strcmp(rf_ha_ascii(out, sizeof(out), "bad \xC4"), "bad ?") == 0, "a cut sequence: %s", out);
    CHECK(strcmp(rf_ha_ascii(out, 5, "abcdefgh"), "abcd") == 0, "cut to the buffer: %s", out);
}

static void test_parse_and_tag(void) {
    printf("Catalog and tag\n");
    static rf_ha_catalog_t c, d;
    int n = rf_ha_catalog_parse(k_catalog, &c);
    CHECK(n == 4, "the weather entity (no remote domain) is left out: %d", n);
    CHECK(strcmp(c.dev_id, "10") == 0, "device id %s", c.dev_id);
    CHECK(c.e[0].domain == RF_HA_DOM_LIGHT && strcmp(c.e[0].area, "Hol") == 0, "domain code and area");
    CHECK(strcmp(c.e[1].name, "Lumina Hol Stefan") == 0, "name folded: %s", c.e[1].name);
    CHECK(strcmp(c.e[3].name, "movie") == 0, "an empty name falls back to the object id: %s", c.e[3].name);
    CHECK(strlen(c.e[2].name) == RF_NAME_SIZE - 1, "a long name is cut to the remote's size");
    CHECK(c.tag != 0, "tag 0x%04X", c.tag);
    rf_ha_catalog_parse(k_catalog, &d);
    CHECK(d.tag == c.tag, "the same catalog has the same tag");
    snprintf(d.e[0].name, sizeof(d.e[0].name), "LED Hol");
    CHECK(rf_ha_tag(&d) != c.tag, "a renamed entity changes it");
    rf_ha_catalog_parse(k_catalog, &d);
    snprintf(d.dev_id, sizeof(d.dev_id), "11");
    CHECK(rf_ha_tag(&d) != c.tag, "another device id changes it");
    CHECK(rf_ha_catalog_parse("{\"entities\":[]}", &d) == 0 && d.tag == 0, "an empty catalog has tag 0");
    CHECK(rf_ha_catalog_parse("not json", &d) == 0 && d.tag == 0, "an unreadable file is an empty catalog");
}

static void test_frames(void) {
    printf("RF_MSG_HA_ENTITY_CHUNK frames\n");
    static rf_ha_catalog_t c;
    rf_ha_catalog_parse(k_catalog, &c);
    static rf_frame_t f[RF_HA_FRAMES_MAX];
    int n = rf_ha_build_frames(&c, 3, f, RF_HA_FRAMES_MAX);
    /* LED-Hol: name + area; Lumina: name (17 chars: 2 pieces); Blinds: name 39 (3) + area (1); movie: 1 */
    CHECK(n == 2 + 2 + 4 + 1, "%d frames", n);
    CHECK(f[0].msg_type == RF_MSG_HA_ENTITY_CHUNK && f[0].dev_slot == 3 && (f[0].flags & RF_FLAG_ACK_REQ), "type, slot, ACK requested");
    CHECK(f[0].payload[0] == 0 && f[0].payload[1] == 4 && f[0].payload[2] == RF_HA_DOM_LIGHT, "index, count, domain");
    CHECK((f[0].payload[3] & 3) == RF_HA_FIELD_NAME && f[0].payload[4] == 0, "frame 0 is the first name piece");
    CHECK((uint16_t)(f[0].payload[5] | (f[0].payload[6] << 8)) == c.tag, "the tag");
    CHECK(memcmp(&f[0].payload[7], "10\0\0", 4) == 0, "the device id");
    CHECK(memcmp(&f[0].payload[11], "LED-Hol", 7) == 0 && f[0].payload[18] == 0, "the name");
    CHECK((f[1].payload[3] & 3) == RF_HA_FIELD_AREA && memcmp(&f[1].payload[11], "Hol", 3) == 0, "the area");
    CHECK(f[2].payload[0] == 1 && f[2].payload[4] == 0 && f[3].payload[4] == RF_HA_TEXT_BYTES, "a long name in pieces at their offsets");
    int last = 0;
    for (int i = 0; i < n; i++) last += (f[i].payload[3] & RF_HA_LAST) != 0;
    CHECK(last == 1 && (f[n - 1].payload[3] & RF_HA_LAST), "only the last frame is marked last");
    CHECK(f[n - 1].payload[2] == RF_HA_DOM_SCENE && f[n - 1].payload[0] == 3, "the scene last");

    static rf_ha_catalog_t empty;
    memset(&empty, 0, sizeof(empty));
    snprintf(empty.dev_id, sizeof(empty.dev_id), "10");
    n = rf_ha_build_frames(&empty, 1, f, RF_HA_FRAMES_MAX);
    CHECK(n == 1 && f[0].payload[1] == 0 && (f[0].payload[3] & RF_HA_LAST) && f[0].payload[5] == 0 && f[0].payload[6] == 0,
          "an empty catalog is one frame: count 0, tag 0, last");
    CHECK(rf_ha_build_frames(&c, 1, f, 3) == 3, "never more frames than room");
}

static void test_table(void) {
    printf("Domain and action table against ha_bridge.c\n");
    int bad = 0;
    for (uint8_t d = 1; d <= RF_HA_DOM_COUNT; d++) {
        const char *name = rf_ha_domain_name(d);
        int n = 0;
        const ha_action_t *a = ha_domain_actions(name, &n);
        const uint8_t *codes = NULL;
        int m = rf_ha_domain_actions(d, &codes);
        if (!a || n != m) { bad++; printf("    %s: %d actions on the Hub, %d on the remote\n", name, n, m); continue; }
        for (int i = 0; i < n; i++) {
            if (strcmp(a[i].id, rf_ha_action_id(codes[i])) != 0 || !!a[i].repeats != !!rf_ha_action_repeats(codes[i])) {
                bad++;
                printf("    %s: action %d is %s on the Hub, %s on the remote\n", name, i, a[i].id, rf_ha_action_id(codes[i]));
            }
        }
        if (rf_ha_domain_code(name) != d) bad++;
    }
    CHECK(bad == 0, "every domain has the same actions, in the same order, repeating alike");
    CHECK(rf_ha_domain_code("weather") == 0 && rf_ha_domain_name(0) == NULL && rf_ha_domain_name(RF_HA_DOM_COUNT + 1) == NULL,
          "unknown domains and codes");
    for (uint8_t a = 1; a <= RF_HA_ACT_COUNT; a++) {
        if (rf_ha_action_code(rf_ha_action_id(a)) != a) bad++;
    }
    CHECK(bad == 0, "action ids and codes round-trip");
    CHECK(strcmp(RF_HA_CATALOG_FILE, HA_CATALOG_FILE) == 0, "hub_rf reads the daemon's catalog file");
    uint8_t raw[32] = {0x12, 0x01, 0x40, 0};
    int valid = 1;
    for (uint8_t t = RF_MSG_HA_ENTITY_CHUNK; t <= RF_MSG_HA_RESULT; t++) {
        raw[3] = t;
        valid &= rf_is_valid_frame(raw, 30);
    }
    CHECK(valid, "RF_MSG_HA_* pass the frame check (else the remote and hub_rf drop them)");
}

static rf_frame_t action_frame(uint8_t slot, uint8_t idx, uint8_t act, uint16_t tag, uint8_t flags, uint8_t reqno) {
    rf_frame_t f;
    memset(&f, 0, sizeof(f));
    f.dev_slot = slot;
    f.msg_type = RF_MSG_HA_ACTION;
    f.payload[0] = idx;
    f.payload[1] = act;
    f.payload[2] = (uint8_t)(tag & 0xFF);
    f.payload[3] = (uint8_t)(tag >> 8);
    f.payload[4] = flags;
    f.payload[5] = reqno;
    return f;
}

/* The RF_MSG_HA_RESULT among the frames sent, or NULL */
static const rf_frame_t *result_frame(void) {
    for (int i = 0; i < s_nsent && i < MAX_SENT; i++) {
        if (s_sent[i].msg_type == RF_MSG_HA_RESULT) return &s_sent[i];
    }
    return NULL;
}

static void test_actions(const char *path) {
    printf("RF_MSG_HA_ACTION to the daemon and back\n");
    static rf_ha_catalog_t c;
    rf_ha_catalog_load(&c);
    CHECK(c.count == 4, "the catalog file is read");

    reset(200);
    rf_frame_t f = action_frame(2, 0, RF_HA_ACT_TOGGLE, c.tag, 0, 7);
    rf_ha_action(&f);
    settle();
    const rf_frame_t *r = result_frame();
    CHECK(strcmp(s_endpoint, "/api/ha/action") == 0, "POST /api/ha/action");
    CHECK(strstr(s_body, "\"entityId\":\"light.led_hol\"") && strstr(s_body, "\"action\":\"toggle\""), "body %s", s_body);
    CHECK(r && r->dev_slot == 2 && r->payload[0] == 0 && r->payload[1] == RF_HA_ACT_TOGGLE && r->payload[2] == RF_HA_RES_OK &&
          r->payload[3] == 7 && (r->flags & RF_FLAG_ACK_REQ), "RF_HA_RES_OK to slot 2 with the request number");

    static const struct { int http; uint8_t res; } map[] = {
        {503, RF_HA_RES_OFFLINE}, {504, RF_HA_RES_TIMEOUT}, {502, RF_HA_RES_FAILED}, {404, RF_HA_RES_UNKNOWN}, {-1, RF_HA_RES_TIMEOUT},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        reset(map[i].http);
        f = action_frame(2, 1, RF_HA_ACT_BRIGHTNESS_UP, c.tag, 0, 8);
        rf_ha_action(&f);
        settle();
        r = result_frame();
        CHECK(r && r->payload[2] == map[i].res, "HTTP %d -> result %u", map[i].http, (unsigned)map[i].res);
    }

    reset(200);
    f = action_frame(2, 0, RF_HA_ACT_OPEN, c.tag, 0, 9); /* a light has no Open */
    rf_ha_action(&f);
    settle();
    r = result_frame();
    CHECK(r && r->payload[2] == RF_HA_RES_UNKNOWN && s_requests == 0, "an action not in the entity's domain: UNKNOWN, no request");

    reset(200);
    f = action_frame(2, 0, RF_HA_ACT_TOGGLE, c.tag, RF_HA_REPEAT, 10);
    rf_ha_action(&f);
    settle();
    r = result_frame();
    CHECK(r && r->payload[2] == RF_HA_RES_UNKNOWN && s_requests == 0, "a held Toggle is not sent again");

    reset(200);
    f = action_frame(2, 0, RF_HA_ACT_TOGGLE, (uint16_t)(c.tag + 1), 0, 11);
    rf_ha_action(&f);
    settle();
    r = result_frame();
    int chunks = 0;
    for (int i = 0; i < s_nsent && i < MAX_SENT; i++) chunks += s_sent[i].msg_type == RF_MSG_HA_ENTITY_CHUNK;
    CHECK(r && r->payload[2] == RF_HA_RES_STALE && s_requests == 0, "an old catalog tag: STALE, no request");
    CHECK(chunks == 0, "not to a remote without the capability");
    g_paired_remotes[1].active = true;
    g_remote_versions[1].caps = RF_CAP_HA_ENTITIES;
    reset(200);
    rf_ha_action(&f);
    settle();
    chunks = 0;
    for (int i = 0; i < s_nsent && i < MAX_SENT; i++) chunks += s_sent[i].msg_type == RF_MSG_HA_ENTITY_CHUNK;
    CHECK(chunks == 9, "a remote with the capability gets the catalog again (%d frames)", chunks);

    /* One action at a time per remote: a second press while the first is with the daemon is
       BUSY; a held Dim that arrives then is dropped */
    reset(200);
    s_delay_ms = 200;
    f = action_frame(2, 1, RF_HA_ACT_BRIGHTNESS_UP, c.tag, 0, 12);
    rf_ha_action(&f);
    usleep(30000);
    rf_frame_t g = action_frame(2, 1, RF_HA_ACT_BRIGHTNESS_UP, c.tag, RF_HA_REPEAT, 12);
    rf_ha_action(&g);
    rf_frame_t h = action_frame(2, 0, RF_HA_ACT_TOGGLE, c.tag, 0, 13);
    rf_ha_action(&h);
    usleep(300000); /* the first answer comes after the daemon's 200 ms */
    settle();
    int busy = 0, ok = 0;
    for (int i = 0; i < s_nsent && i < MAX_SENT; i++) {
        if (s_sent[i].msg_type != RF_MSG_HA_RESULT) continue;
        busy += s_sent[i].payload[2] == RF_HA_RES_BUSY && s_sent[i].payload[3] == 13;
        ok += s_sent[i].payload[2] == RF_HA_RES_OK && s_sent[i].payload[3] == 12;
    }
    CHECK(ok == 1 && busy == 1 && s_requests == 1, "BUSY for a second press, a held repeat dropped, one request");
    (void)path;
}

static void test_poll(const char *path) {
    printf("The catalog to the remotes\n");
    rf_ha_set_catalog_file(path);
    memset(g_paired_remotes, 0, sizeof(g_paired_remotes));
    memset(g_remote_versions, 0, sizeof(g_remote_versions));
    g_paired_remotes[0].active = true;  /* slot 1: the capability */
    g_remote_versions[0].caps = RF_CAP_HA_ENTITIES | RF_CAP_SLEEP_TIMER;
    g_paired_remotes[2].active = true;  /* slot 3: an older remote */
    g_remote_versions[2].caps = RF_CAP_SLEEP_TIMER;

    reset(200);
    rf_ha_poll();
    int n = settle();
    int to3 = 0;
    for (int i = 0; i < n && i < MAX_SENT; i++) to3 += s_sent[i].dev_slot == 3;
    CHECK(n == 9 && to3 == 0, "at the start: the catalog to slot 1 only (%d frames)", n);

    reset(200);
    rf_ha_poll();
    CHECK(settle() == 0, "nothing again while the file is the same");

    static rf_ha_catalog_t c;
    rf_ha_catalog_load(&c);
    reset(200);
    rf_ha_remote_reported(1, c.tag);
    CHECK(settle() == 0, "a remote that reports the Hub's tag gets nothing");
    reset(200);
    rf_ha_remote_reported(1, 0);
    CHECK(settle() == 9, "a remote that reports none gets it");

    /* the file changes: a renamed entity */
    sleep(1); /* a new mtime */
    char *changed = strdup(k_catalog);
    memcpy(strstr(changed, "LED-Hol"), "LED-HOL", 7);
    write_file(path, changed);
    free(changed);
    reset(200);
    rf_ha_poll();
    CHECK(settle() == 9, "a changed file goes to the remote");

    /* not acknowledged (asleep): sent again when heard */
    sleep(1);
    write_file(path, k_catalog);
    reset(200);
    s_no_ack = 1;
    rf_ha_poll();
    n = settle();
    CHECK(n == 3, "the first frame is tried 3 times, then the send stops (%d)", n);
    reset(200);
    rf_ha_remote_heard(1);
    CHECK(settle() == 9, "the remote heard again gets it");

    /* a config push carries it: delivered, nothing more */
    sleep(1);
    write_file(path, "{\"deviceId\":\"10\",\"entities\":[]}");
    reset(200);
    g_config_push_running = true;
    rf_ha_poll();
    CHECK(settle() == 0, "nothing alone while a config push runs");
    rf_ha_push_delivered(1, 0);
    g_config_push_running = false;
    rf_ha_poll();
    CHECK(settle() == 0, "the push delivered the (empty) catalog: nothing more");

    sleep(1);
    write_file(path, k_catalog);
    reset(200);
    g_paired_remotes[0].active = false;
    rf_ha_poll();
    CHECK(settle() == 0, "an unpaired slot gets nothing");
}

int main(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/test_rf_ha_%d.json", (int)getpid());
    write_file(path, k_catalog);
    rf_ha_set_catalog_file(path);

    test_ascii();
    test_parse_and_tag();
    test_frames();
    test_table();
    test_actions(path);
    test_poll(path);

    unlink(path);
    if (failures) {
        printf("test_rf_ha: %d FAILED\n", failures);
        return 1;
    }
    printf("test_rf_ha: all checks passed\n");
    return 0;
}
