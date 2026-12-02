/* The remote's Home Assistant screens (payload/source/remote/remote_ui_ha.c, discussion #351
 * phase 2). The catalog frames come from hub_rf's own encoder (rf_ha.c, through
 * test_remote_ha_hub.c), so this checks the encoding and the decoding together:
 *   - a remote without a catalog keeps the Home Assistant device's command list (as before);
 *   - the catalog: ACKs, the tag in the VERSION_REPORT, the file kept across a restart;
 *   - Devices -> Home Assistant -> domain -> entity -> action page, Back on every level (key, back
 *     button, swipe to the right), the Activities key closing it;
 *   - an action: RF_MSG_HA_ACTION with the entity, action, tag and request number; the Hub's
 *     answer under the title; a held Dim repeats, a held Toggle does not;
 *   - an empty catalog closes the screens; "Off" gets no fast-forward icon.
 * The radio is a pipe. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "remote/remote_state.h"
#include "remote/remote_ui.h"
#include "remote/remote_rf.h"
#include "remote/remote_rf_sync.h"
#include "remote/remote_input.h"
#include "remote/remote_config.h"

int test_hub_ha_frames(const char *json, uint8_t slot, rf_frame_t *out, int max, uint16_t *tag);

static int s_fail;
#define CHECK(cond, ...) do { if (cond) printf("[+] "); else { printf("[-] FAIL: "); s_fail = 1; } printf(__VA_ARGS__); printf("\n"); } while (0)

static int s_rx = -1; /* the read end of the radio pipe */

/* The frames the remote sent since the last call: their types and payloads */
typedef struct { uint8_t type; uint8_t flags; uint8_t p[25]; } sent_t;
static int drain(sent_t *out, int max) {
    uint8_t buf[32];
    int n = 0;
    while (read(s_rx, buf, sizeof(buf)) == (ssize_t)sizeof(buf)) {
        if (n < max) {
            out[n].type = buf[5];
            out[n].flags = buf[6];
            memcpy(out[n].p, &buf[7], 25);
        }
        n++;
    }
    return n;
}

static int count_type(const sent_t *s, int n, uint8_t type) {
    int k = 0;
    for (int i = 0; i < n; i++) k += s[i].type == type;
    return k;
}

static const sent_t *find_type(const sent_t *s, int n, uint8_t type) {
    for (int i = 0; i < n; i++) if (s[i].type == type) return &s[i];
    return NULL;
}

static void tap(int x, int y) {
    g_touch_down_x = x;
    g_touch_down_y = y;
    g_touch_is_down = false;
    handle_screen_touch_tap(x, y);
}

static void swipe_right(void) {
    g_touch_down_x = 30;
    g_touch_down_y = 200;
    g_touch_is_down = false;
    handle_screen_touch_tap(150, 205);
}

static void hub_frame(rf_frame_t *f) {
    handle_hub_frame_remote(f);
}

static int push_catalog(const char *json, uint16_t *tag) {
    static rf_frame_t frames[400];
    int n = test_hub_ha_frames(json, 1, frames, 400, tag);
    for (int i = 0; i < n; i++) hub_frame(&frames[i]);
    return n;
}

static void result(uint8_t entity, uint8_t action, uint8_t res, uint8_t reqno) {
    rf_frame_t f;
    uint8_t p[25] = {0};
    p[0] = entity; p[1] = action; p[2] = res; p[3] = reqno;
    rf_build_frame(&f, 1, RF_MSG_HA_RESULT, 99, RF_FLAG_ACK_REQ, p, 4);
    hub_frame(&f);
}

static const char *k_catalog =
    "{\"deviceId\":\"10\",\"entities\":["
    "{\"key\":\"light.led_hol\",\"domain\":\"light\",\"name\":\"LED-Hol\",\"area\":\"Hol\"},"
    "{\"key\":\"light.lumina_hol\",\"domain\":\"light\",\"name\":\"Lumin\xC4\x83 Hol\",\"area\":\"Hol\"},"
    "{\"key\":\"cover.blinds\",\"domain\":\"cover\",\"name\":\"Bedroom Blinds\",\"area\":\"Bedroom\"},"
    "{\"key\":\"switch.coffee\",\"domain\":\"switch\",\"name\":\"Coffee Maker With A Name Longer Than Fits\"}]}";

int main(void) {
    char root[] = "/tmp/test_remote_ha.XXXXXX";
    if (!mkdtemp(root)) return 1;
    char dir[128];
    snprintf(dir, sizeof(dir), "%s/data", root);
    mkdir(dir, 0755);
    g_fs_root = root;

    int fds[2];
    if (pipe(fds) != 0) return 1;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    s_rx = fds[0];
    g_rf_fd = fds[1];
    g_remote_slot = 1;

    g_fb_size = FB_SIZE;
    g_fb_mem = (uint16_t *)calloc(1, FB_SIZE);
    g_screen_on = true;
    g_touch_enabled = true;
    g_rf_link_connected = true;
    g_key_hint_pending = false; /* the one-time key hint would take the first tap */

    /* the device list: Kodi, Home Assistant (id 10), Smart Home */
    g_rf_device_count = 3;
    snprintf(g_rf_devices[0].id, sizeof(g_rf_devices[0].id), "5");
    snprintf(g_rf_devices[0].name, sizeof(g_rf_devices[0].name), "Kodi");
    snprintf(g_rf_devices[1].id, sizeof(g_rf_devices[1].id), "10");
    snprintf(g_rf_devices[1].name, sizeof(g_rf_devices[1].name), "Home Assistant");
    snprintf(g_rf_devices[2].id, sizeof(g_rf_devices[2].id), "100");
    snprintf(g_rf_devices[2].name, sizeof(g_rf_devices[2].name), "Smart Home");
    store_rf_dev_cmd(1, 0, "LED-Hol: Toggle");
    store_rf_dev_cmd(1, 1, "LED-Hol: Off");

    sent_t s[64];
    int n;

    printf("[-] without a catalog (an older Hub, or no entities exported)\n");
    remote_ha_load();
    CHECK(remote_ha_count() == 0 && remote_ha_tag() == 0, "no catalog");
    open_device_browser();
    device_browser_activate(1);
    CHECK(!ui_ha_active() && g_browse_dev == 1, "the Home Assistant device opens its command list");
    device_browser_back();
    drain(s, 64);
    send_version_report_rf();
    n = drain(s, 64);
    const sent_t *vr = find_type(s, n, RF_MSG_VERSION_REPORT);
    CHECK(vr && (vr->p[5] & (RF_CAP_HA_ENTITIES >> 8)) && vr->p[6] == 0 && vr->p[7] == 0,
          "VERSION_REPORT: the capability, catalog tag 0");

    printf("[-] the catalog from the Hub\n");
    uint16_t tag = 0;
    int frames = push_catalog(k_catalog, &tag);
    n = drain(s, 64);
    CHECK(count_type(s, n, RF_MSG_ACK) == frames, "every frame acknowledged (%d)", frames);
    CHECK(remote_ha_count() == 4 && remote_ha_tag() == tag && tag != 0, "4 entities, tag 0x%04X", tag);
    CHECK(remote_ha_is_device(1) && !remote_ha_is_device(0) && !remote_ha_is_device(2),
          "the device with id 10 is the Home Assistant device (not 100)");
    send_version_report_rf();
    n = drain(s, 64);
    vr = find_type(s, n, RF_MSG_VERSION_REPORT);
    CHECK(vr && (uint16_t)(vr->p[6] | (vr->p[7] << 8)) == tag, "VERSION_REPORT carries the tag");
    remote_ha_load(); /* a restart reads the file */
    CHECK(remote_ha_count() == 4 && remote_ha_tag() == tag, "kept in the file");
    CHECK(!g_is_syncing_config, "catalog frames alone do not start a config sync");

    printf("[-] Devices -> Home Assistant -> Lights -> LED-Hol\n");
    open_device_browser();
    device_browser_activate(1);
    int level, sel, entity;
    ui_ha_state(&level, &sel, &entity);
    CHECK(ui_ha_active() && level == 1, "the domain list (three domains)");
    ui_ha_handle_key(108); /* down */
    ui_ha_state(&level, &sel, &entity);
    CHECK(sel == 1, "down moves the selection");
    ui_ha_handle_key(103); /* up */
    ui_ha_handle_key(28);  /* OK: Lights */
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 2, "the entities of Lights");
    ui_ha_handle_key(28);  /* OK: LED-Hol */
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 3 && entity == 0 && sel == 0, "LED-Hol's actions, Toggle selected");
    render_screen();

    printf("[-] an action\n");
    drain(s, 64);
    ui_ha_handle_key(28); /* Toggle */
    n = drain(s, 64);
    const sent_t *a = find_type(s, n, RF_MSG_HA_ACTION);
    CHECK(a && a->p[0] == 0 && a->p[1] == RF_HA_ACT_TOGGLE && (uint16_t)(a->p[2] | (a->p[3] << 8)) == tag &&
          a->p[4] == 0 && count_type(s, n, RF_MSG_HA_ACTION) == 1, "RF_MSG_HA_ACTION: LED-Hol, Toggle, the tag, once");
    uint8_t reqno = a ? a->p[5] : 0;
    result(0, RF_HA_ACT_TOGGLE, RF_HA_RES_OFFLINE, (uint8_t)(reqno + 1)); /* another request's answer */
    render_screen();
    result(0, RF_HA_ACT_TOGGLE, RF_HA_RES_OK, reqno);
    n = drain(s, 64);
    CHECK(count_type(s, n, RF_MSG_ACK) == 2, "the answers are acknowledged");
    render_screen();

    printf("[-] the action page's buttons by key and touch\n");
    ui_ha_handle_key(108); /* down: On */
    ui_ha_handle_key(106); /* right: Off */
    ui_ha_handle_key(108); /* down: Dim + (under Off) */
    ui_ha_state(&level, &sel, &entity);
    CHECK(sel == 4, "Dim + is under Off (%d)", sel);
    drain(s, 64);
    tap(70, UI_CONTENT_Y + 62 + 58 + 8 + 10); /* On, the first button of the second row */
    n = drain(s, 64);
    a = find_type(s, n, RF_MSG_HA_ACTION);
    CHECK(a && a->p[1] == RF_HA_ACT_TURN_ON, "a tap on On sends On");

    /* a finger held on Dim +: repeats after the hold delay, nothing more at the release */
    int dim_y = UI_CONTENT_Y + 62 + 58 + 8 + 42 + 8 + 10;
    drain(s, 64);
    g_touch_down_x = g_touch_cur_x = 180;
    g_touch_down_y = g_touch_cur_y = dim_y;
    g_touch_is_down = true;
    uint64_t now = get_monotonic_ms();
    g_touch_down_ms = now;
    ui_ha_tick(now + 100);
    CHECK(drain(s, 64) == 0, "not yet after 100 ms");
    ui_ha_tick(now + 500);
    ui_ha_tick(now + 900);
    n = drain(s, 64);
    CHECK(count_type(s, n, RF_MSG_HA_ACTION) == 2 && s[0].p[1] == RF_HA_ACT_BRIGHTNESS_UP && (s[0].p[4] & RF_HA_REPEAT),
          "held: Dim + sent again, marked as held (%d)", count_type(s, n, RF_MSG_HA_ACTION));
    g_touch_cur_y = dim_y + 60; /* the finger slides off the button: no more repeats */
    ui_ha_tick(now + 1300);
    CHECK(drain(s, 64) == 0, "a finger that leaves the button stops the repeats");
    g_touch_is_down = false;
    ui_ha_tick(now + 1700);
    handle_screen_touch_tap(180, dim_y);
    n = drain(s, 64);
    CHECK(count_type(s, n, RF_MSG_HA_ACTION) == 0, "the release sends nothing more");

    /* a finger held on Toggle: once, at the release */
    int toggle_y = UI_CONTENT_Y + 62 + 20;
    g_touch_down_x = g_touch_cur_x = 120;
    g_touch_down_y = g_touch_cur_y = toggle_y;
    g_touch_is_down = true;
    now = get_monotonic_ms();
    g_touch_down_ms = now;
    ui_ha_tick(now + 600);
    ui_ha_tick(now + 1000);
    CHECK(drain(s, 64) == 0, "a held Toggle does not repeat");
    g_touch_is_down = false;
    handle_screen_touch_tap(120, toggle_y);
    n = drain(s, 64);
    CHECK(count_type(s, n, RF_MSG_HA_ACTION) == 1 && find_type(s, n, RF_MSG_HA_ACTION)->p[1] == RF_HA_ACT_TOGGLE,
          "Toggle sent once at the release");

    /* no answer: the Hub is silent */
    ui_ha_tick(get_monotonic_ms() + 5000);
    render_screen();

    printf("[-] back\n");
    ui_ha_handle_key(158); /* Back */
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 2 && sel == 0, "Back: the entities, LED-Hol selected");
    swipe_right();
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 1 && sel == 0, "a swipe to the right: the domains, Lights selected");
    tap(20, UI_CONTENT_Y + 10); /* the back button */
    CHECK(!ui_ha_active() && g_current_view == VIEW_DEVICE_BROWSER && g_browse_dev < 0,
          "the back button closes it: the device list");

    printf("[-] Covers, from a tap, and the Activities key\n");
    device_browser_activate(1);
    tap(100, UI_CONTENT_Y + 60 + 39 + 10); /* the second domain row: Switches (domain order) */
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 2, "a tap opens a domain");
    handle_navigation_key(364, 1); /* the Activities key */
    CHECK(!ui_ha_active(), "the Activities key closes the screens");

    printf("[-] an activity card's device row\n");
    g_current_view = VIEW_DEVICES;
    open_device_from_card(1);
    CHECK(ui_ha_active() && g_current_view == VIEW_DEVICES, "opens over the card");
    ui_ha_back();
    CHECK(!ui_ha_active() && g_current_view == VIEW_DEVICES, "Back returns to the card");
    open_device_from_card(0);
    CHECK(!ui_ha_active() && g_current_view == VIEW_DEVICE_BROWSER && g_browse_dev == 0, "another device: its commands");
    device_browser_back();

    printf("[-] one domain: no domain list\n");
    push_catalog("{\"deviceId\":\"10\",\"entities\":[{\"key\":\"light.a\",\"domain\":\"light\",\"name\":\"A\"}]}", &tag);
    open_device_browser();
    device_browser_activate(1);
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 2, "straight to the entities");
    ui_ha_handle_key(158);
    CHECK(!ui_ha_active(), "and Back closes");

    printf("[-] a new catalog while the screens show, then an empty one\n");
    push_catalog(k_catalog, &tag);
    device_browser_activate(1);
    ui_ha_handle_key(28);
    ui_ha_handle_key(28);
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 3, "on an action page");
    push_catalog("{\"deviceId\":\"10\",\"entities\":[{\"key\":\"light.b\",\"domain\":\"light\",\"name\":\"B\"},"
                 "{\"key\":\"switch.c\",\"domain\":\"switch\",\"name\":\"C\"}]}", &tag);
    ui_ha_state(&level, &sel, &entity);
    CHECK(level == 1, "a changed catalog goes back to the first level");
    drain(s, 64);
    push_catalog("{\"deviceId\":\"10\",\"entities\":[]}", &tag);
    n = drain(s, 64);
    CHECK(n == 1 && !ui_ha_active() && remote_ha_count() == 0 && remote_ha_tag() == 0, "an empty catalog closes them");
    device_browser_activate(1);
    CHECK(!ui_ha_active() && g_browse_dev == 1, "and the device shows its commands again");
    device_browser_back();

    printf("[-] icons: \"Off\" is not fast forward\n");
    char path[128];
    bool icon = resolve_button_icon(NULL, "LED-Hol: Off", path, sizeof(path));
    CHECK(!icon || !strstr(path, "commands/76.png"), "LED-Hol: Off");
    icon = resolve_button_icon(NULL, "Off", path, sizeof(path));
    CHECK(!icon || !strstr(path, "commands/76.png"), "Off");
    icon = resolve_button_icon(NULL, "FF", path, sizeof(path));
    CHECK(icon && strstr(path, "commands/76.png"), "FF still is");
    icon = resolve_button_icon(NULL, "FFwd", path, sizeof(path));
    CHECK(icon && strstr(path, "commands/76.png"), "FFwd still is");

    char cmd[200];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0) { /* left in /tmp */ }
    if (s_fail) {
        printf("[-] test_remote_ha: FAILED\n");
        return 1;
    }
    printf("[+] test_remote_ha: all checks passed\n");
    return 0;
}
