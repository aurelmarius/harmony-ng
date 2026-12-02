/* Home Assistant entities on the Hub (payload/source/ha_bridge.c): the catalog the integration
 * sends, the Home Assistant device's commands (the "ha" transport: entityId and action, no code) and the ha_command / ha_command_result round trip.
 * The WebSocket is a fake: the test reads the frames the bridge sends and answers them from a
 * thread, as the integration does from Home Assistant. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

#include "../payload/source/cJSON.h"
#include "../payload/source/ha_bridge.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

/* ---- fake WebSocket ---------------------------------------------------------------------- */

static pthread_mutex_t g_ws_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_ws_fd = 7;
static unsigned int g_ws_gen = 3;
static int g_ws_up = 1;
static char g_last_frame[512];
static int g_frames;
static int g_changed;

static int fake_send(int fd, unsigned int gen, const char *text) {
    pthread_mutex_lock(&g_ws_lock);
    int ok = g_ws_up && fd == g_ws_fd && gen == g_ws_gen;
    if (ok) {
        snprintf(g_last_frame, sizeof(g_last_frame), "%s", text);
        g_frames++;
    }
    pthread_mutex_unlock(&g_ws_lock);
    return ok ? 0 : -1;
}

static int fake_alive(int fd, unsigned int gen) {
    pthread_mutex_lock(&g_ws_lock);
    int ok = g_ws_up && fd == g_ws_fd && gen == g_ws_gen;
    pthread_mutex_unlock(&g_ws_lock);
    return ok;
}

static void fake_changed(void) { g_changed++; }

static cJSON *last_frame(void) {
    pthread_mutex_lock(&g_ws_lock);
    cJSON *f = cJSON_Parse(g_last_frame);
    pthread_mutex_unlock(&g_ws_lock);
    return f;
}

/* The integration: answers the next ha_command after delay_ms with ok (or an error) */
typedef struct {
    int frames_before;
    int delay_ms;
    int ok;
} responder_t;

static void *responder(void *arg) {
    responder_t *r = (responder_t *)arg;
    for (int i = 0; i < 300; i++) {
        pthread_mutex_lock(&g_ws_lock);
        int n = g_frames;
        pthread_mutex_unlock(&g_ws_lock);
        if (n > r->frames_before) break;
        usleep(5000);
    }
    usleep((useconds_t)r->delay_ms * 1000);
    cJSON *f = last_frame();
    CHECK(f);
    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "action", "ha_command_result");
    cJSON_AddNumberToObject(res, "requestId", cJSON_GetObjectItem(f, "requestId")->valuedouble);
    cJSON_AddBoolToObject(res, "ok", r->ok);
    if (!r->ok) cJSON_AddStringToObject(res, "error", "Service light.toggle failed");
    CHECK(ha_bridge_result(res) == 0);
    cJSON_Delete(res);
    cJSON_Delete(f);
    return NULL;
}

static int send_answered(const char *key, const char *action, int delay_ms, int ok) {
    pthread_mutex_lock(&g_ws_lock);
    responder_t r = { g_frames, delay_ms, ok };
    pthread_mutex_unlock(&g_ws_lock);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, responder, &r) == 0);
    int rc = ha_bridge_send(key, action, 1);
    pthread_join(th, NULL);
    return rc;
}

/* ---- helpers ----------------------------------------------------------------------------- */

static const cJSON *find_ha_device(const cJSON *root) {
    const cJSON *d = NULL;
    cJSON_ArrayForEach(d, cJSON_GetObjectItem(root, "devices")) {
        const cJSON *t = cJSON_GetObjectItem(d, "type");
        if (cJSON_IsString(t) && strcmp(t->valuestring, "HomeAssistant") == 0) return d;
    }
    return NULL;
}

static const cJSON *find_cmd(const cJSON *dev, const char *name) {
    const cJSON *c = NULL;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(dev, "commands")) {
        if (strcmp(cJSON_GetObjectItem(c, "name")->valuestring, name) == 0) return c;
    }
    return NULL;
}

static int set_catalog(const char *json) {
    cJSON *arr = cJSON_Parse(json);
    CHECK(arr);
    char err[128] = {0};
    int n = ha_bridge_set_catalog(arr, g_ws_fd, g_ws_gen, err, sizeof(err));
    if (n < 0) printf("    refused: %s\n", err);
    cJSON_Delete(arr);
    return n;
}

int main(void) {
    char path[] = "/tmp/test_ha_bridge_XXXXXX";
    int tfd = mkstemp(path);
    CHECK(tfd >= 0);
    close(tfd);
    unlink(path);
    ha_bridge_set_catalog_path(path);
    ha_bridge_hooks_t hooks = { fake_send, fake_alive, fake_changed };
    ha_bridge_set_hooks(&hooks);
    ha_bridge_set_timeout_ms(300);

    /* 1. The action table */
    int n = 0;
    CHECK(ha_domain_actions("light", &n) && n == 5);
    CHECK(ha_domain_actions("cover", &n) && n == 3);
    CHECK(ha_domain_actions("media_player", &n) && n == 6);
    CHECK(ha_domain_actions("lock", &n) && n == 2);
    CHECK(ha_domain_actions("climate", &n) == NULL && n == 0);
    CHECK(ha_domain_action("light", "brightness_up")->repeats == 1);
    CHECK(ha_domain_action("light", "toggle")->repeats == 0);
    CHECK(ha_domain_action("switch", "brightness_up") == NULL);
    CHECK(ha_domain_action("input_boolean", "turn_on") != NULL);
    printf("[+] action table\n");

    /* 2. Nothing sent without a catalog or an integration */
    CHECK(!ha_bridge_connected());
    CHECK(ha_bridge_send("light.living", "toggle", 1) == HA_ERR_OFFLINE); /* no integration comes first */

    /* 3. Catalog validation: refused as a whole, the old catalog stays */
    CHECK(set_catalog("{}") < 0);
    CHECK(set_catalog("[{\"key\":\"Light.Living\",\"name\":\"x\"}]") < 0);
    CHECK(set_catalog("[{\"key\":\"light.living\",\"domain\":\"switch\"}]") < 0);
    CHECK(set_catalog("[{\"key\":\"climate.hall\",\"name\":\"Hall\"}]") < 0);
    CHECK(set_catalog("[{\"key\":\"light.a\"},{\"key\":\"light.a\"}]") < 0);
    {
        cJSON *big = cJSON_CreateArray();
        for (int i = 0; i < HA_CATALOG_MAX + 1; i++) {
            char k[32];
            snprintf(k, sizeof(k), "switch.s%d", i);
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "key", k);
            cJSON_AddItemToArray(big, o);
        }
        CHECK(ha_bridge_set_catalog(big, g_ws_fd, g_ws_gen, NULL, 0) < 0);
        cJSON_Delete(big);
    }
    CHECK(g_changed == 0);
    CHECK(ha_bridge_catalog_copy(NULL, 0) == 0);
    printf("[+] invalid catalogs refused\n");

    /* 4. A catalog: stored, written to the file, the client becomes the receiver */
    CHECK(set_catalog("[{\"key\":\"light.living\",\"domain\":\"light\",\"name\":\"Living lights\",\"area\":\"Living\"},"
                      "{\"key\":\"cover.blinds\",\"domain\":\"cover\",\"name\":\"Blinds <b>\\n\"},"
                      "{\"key\":\"scene.movie\",\"domain\":\"scene\",\"name\":\"Movie\"},"
                      "{\"key\":\"switch.lamp\",\"domain\":\"switch\",\"name\":\"Lamp\",\"area\":\"Office\"},"
                      "{\"key\":\"input_boolean.lamp\",\"domain\":\"input_boolean\",\"name\":\"Lamp\",\"area\":\"Hall\"},"
                      "{\"key\":\"script.no_name\"}]") == 6);
    CHECK(g_changed == 1);
    CHECK(ha_bridge_connected());
    CHECK(ha_bridge_is_owner(g_ws_fd, g_ws_gen));
    CHECK(!ha_bridge_is_owner(g_ws_fd, g_ws_gen + 1));
    ha_entity_t cat[HA_CATALOG_MAX];
    CHECK(ha_bridge_catalog_copy(cat, HA_CATALOG_MAX) == 6);
    CHECK(strcmp(cat[1].name, "Blinds b") == 0);  /* '<', '>' and control characters dropped */
    CHECK(strcmp(cat[5].name, "no_name") == 0);   /* no name: the object id */
    CHECK(strcmp(cat[0].area, "Living") == 0);
    {
        FILE *f = fopen(path, "r");
        CHECK(f);
        char buf[4096];
        size_t len = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[len] = '\0';
        cJSON *saved = cJSON_Parse(buf);
        CHECK(saved && cJSON_GetArraySize(cJSON_GetObjectItem(saved, "entities")) == 6);
        cJSON_Delete(saved);
    }
    cJSON *cj = ha_bridge_catalog_json();
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cj, "connected")));
    CHECK(cJSON_GetObjectItem(cj, "count")->valueint == 6);
    const cJSON *e0 = cJSON_GetArrayItem(cJSON_GetObjectItem(cj, "entities"), 0);
    const cJSON *a3 = cJSON_GetArrayItem(cJSON_GetObjectItem(e0, "actions"), 3);
    CHECK(strcmp(cJSON_GetObjectItem(a3, "id")->valuestring, "brightness_up") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(a3, "command")->valuestring, "Living lights: Dim +") == 0);
    cJSON_Delete(cj);
    printf("[+] catalog stored and saved\n");

    /* 5. The device: created once, one command per action, names unique */
    cJSON *root = cJSON_Parse("{\"devices\":[{\"id\":\"5\",\"name\":\"TV\",\"type\":\"IR\",\"commands\":[]},"
                              "{\"id\":12,\"name\":\"AVR\",\"commands\":[]}]}");
    CHECK(ha_bridge_merge_device(root) == 1);
    const cJSON *dev = find_ha_device(root);
    CHECK(dev);
    CHECK(strcmp(cJSON_GetObjectItem(dev, "id")->valuestring, "13") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(dev, "name")->valuestring, "Home Assistant") == 0);
    /* 5 light + 3 cover + 1 scene + 3 switch + 3 input_boolean + 1 script */
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(dev, "commands")) == 16);
    const cJSON *c = find_cmd(dev, "Living lights: Toggle");
    CHECK(c && strcmp(cJSON_GetObjectItem(c, "transport")->valuestring, "ha") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(c, "entityId")->valuestring, "light.living") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(c, "action")->valuestring, "toggle") == 0);
    CHECK(!cJSON_GetObjectItem(c, "keyCode") && !cJSON_GetObjectItem(c, "raw"));
    CHECK(find_cmd(dev, "Blinds b: Stop"));
    CHECK(find_cmd(dev, "Movie: Run"));
    CHECK(find_cmd(dev, "Lamp: On"));               /* the first Lamp */
    CHECK(find_cmd(dev, "Lamp (Hall): On"));        /* the second, by its area */
    CHECK(strcmp(cJSON_GetObjectItem(dev, "icon")->valuestring, HA_DEVICE_ICON) == 0);
    CHECK(ha_bridge_merge_device(root) == 0);       /* in step: nothing to save */
    /* a device made before the icon gets it, and so does one with the first test build's "home";
     * one the user picked stays */
    cJSON_DeleteItemFromObject((cJSON *)dev, "icon");
    CHECK(ha_bridge_merge_device(root) == 1);
    CHECK(strcmp(cJSON_GetObjectItem(dev, "icon")->valuestring, HA_DEVICE_ICON) == 0);
    cJSON_ReplaceItemInObject((cJSON *)dev, "icon", cJSON_CreateString("home"));
    CHECK(ha_bridge_merge_device(root) == 1);
    CHECK(strcmp(cJSON_GetObjectItem(dev, "icon")->valuestring, HA_DEVICE_ICON) == 0);
    cJSON_ReplaceItemInObject((cJSON *)dev, "icon", cJSON_CreateString("light"));
    CHECK(ha_bridge_merge_device(root) == 0);
    CHECK(strcmp(cJSON_GetObjectItem(dev, "icon")->valuestring, "light") == 0);
    printf("[+] device created with its commands\n");

    /* 5b. A stable id: recorded with the catalog; a deleted device comes back with it */
    {
        char did[32];
        ha_bridge_device_id(did, sizeof(did));
        CHECK(strcmp(did, "13") == 0);
        cJSON *saved = NULL;
        {
            FILE *f = fopen(path, "r");
            char buf[8192];
            size_t len = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;
            if (f) fclose(f);
            buf[len] = '\0';
            saved = cJSON_Parse(buf);
        }
        CHECK(saved && strcmp(cJSON_GetObjectItem(saved, "deviceId")->valuestring, "13") == 0);
        cJSON_Delete(saved);
        cJSON *devs = cJSON_GetObjectItem(root, "devices");
        cJSON *copy = cJSON_Duplicate(find_ha_device(root), 1);
        cJSON_DeleteItemFromArray(devs, 2); /* deleted on the Hub */
        cJSON_AddItemToArray(devs, cJSON_Parse("{\"id\":\"14\",\"name\":\"Lamp IR\",\"type\":\"IR\",\"commands\":[]}"));
        CHECK(ha_bridge_merge_device(root) == 1);
        const cJSON *back = find_ha_device(root);
        CHECK(back && strcmp(cJSON_GetObjectItem(back, "id")->valuestring, "13") == 0);
        CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(back, "commands")) == 16);
        /* the id taken by another device meanwhile: the next free one, recorded */
        int idx = 0;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, devs) { if (it == back) break; idx++; }
        cJSON_DeleteItemFromArray(devs, idx);
        cJSON_AddItemToArray(devs, cJSON_Parse("{\"id\":\"13\",\"name\":\"Fan IR\",\"type\":\"IR\",\"commands\":[]}"));
        CHECK(ha_bridge_merge_device(root) == 1);
        back = find_ha_device(root);
        CHECK(back && strcmp(cJSON_GetObjectItem(back, "id")->valuestring, "15") == 0);
        ha_bridge_device_id(did, sizeof(did));
        CHECK(strcmp(did, "15") == 0);
        CHECK(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(devs, 3), "type")->valuestring, "IR") == 0);
        /* two Home Assistant devices (an old copy): the recorded one is used, none is added */
        cJSON_ReplaceItemInObject(copy, "id", cJSON_CreateString("20"));
        cJSON_InsertItemInArray(devs, 0, copy);
        int before_n = cJSON_GetArraySize(devs);
        ha_bridge_merge_device(root);
        CHECK(cJSON_GetArraySize(devs) == before_n);
        ha_bridge_device_id(did, sizeof(did));
        CHECK(strcmp(did, "15") == 0);
        /* back to the earlier tree for the tests below: one Home Assistant device, id 13 */
        cJSON *keep = cJSON_Duplicate(back, 1);
        cJSON_Delete(root);
        root = cJSON_Parse("{\"devices\":[{\"id\":\"5\",\"name\":\"TV\",\"type\":\"IR\",\"commands\":[]},"
                           "{\"id\":12,\"name\":\"AVR\",\"commands\":[]}]}");
        cJSON_AddItemToArray(cJSON_GetObjectItem(root, "devices"), keep);
        cJSON *h = (cJSON *)find_ha_device(root);
        cJSON_ReplaceItemInObject(h, "id", cJSON_CreateString("13"));
        CHECK(ha_bridge_merge_device(root) == 0); /* found by type, in step */
        ha_bridge_device_id(did, sizeof(did));
        CHECK(strcmp(did, "13") == 0);
        dev = find_ha_device(root);
    }
    printf("[+] stable device id\n");

    /* the icon's file: written once, a PNG, left alone when it is already there */
    {
        char dir[] = "/tmp/test_ha_icon_XXXXXX";
        CHECK(mkdtemp(dir) != NULL);
        char sub[600], file[700];
        snprintf(sub, sizeof(sub), "%s/icons", dir);
        CHECK(ha_bridge_write_icon(sub) == 0);
        snprintf(file, sizeof(file), "%s/%s", sub, HA_DEVICE_ICON);
        size_t len = 0;
        const unsigned char *png = ha_bridge_icon_png(&len);
        CHECK(len > 100 && len <= 16384 && memcmp(png, "\x89PNG", 4) == 0);
        struct stat st;
        CHECK(stat(file, &st) == 0 && (size_t)st.st_size == len);
        time_t first = st.st_mtime;
        CHECK(ha_bridge_write_icon(sub) == 0);
        CHECK(stat(file, &st) == 0 && st.st_mtime == first);
        CHECK(ha_bridge_write_icon("") == -1);
        unlink(file);
        rmdir(sub);
        rmdir(dir);
    }
    printf("[+] icon written\n");

    /* 6. A long name is cut so the command name fits the senders' 64 bytes */
    {
        ha_entity_t e = {0};
        snprintf(e.name, sizeof(e.name), "%s", "Ceiling lights of the very long living room next to the kit");
        char out[HA_CMD_NAME_MAX];
        ha_bridge_command_name(&e, ha_domain_action("media_player", "play_pause"), out, sizeof(out));
        CHECK(strlen(out) < HA_CMD_NAME_MAX);
        CHECK(strstr(out, ": Play/Pause") == out + strlen(out) - strlen(": Play/Pause"));
        /* cut at a whole UTF-8 character */
        snprintf(e.name, sizeof(e.name), "%s", "Lumini sufragerie \xc8\x99i buc\xc4\x83t\xc4\x83rie \xc8\x99i hol \xc8\x99i balcon mare ok");
        ha_bridge_command_name(&e, ha_domain_action("light", "brightness_down"), out, sizeof(out));
        CHECK(strlen(out) < HA_CMD_NAME_MAX);
        for (const unsigned char *p = (const unsigned char *)out; *p; p++) {
            if ((*p & 0xE0) == 0xC0) { CHECK((p[1] & 0xC0) == 0x80); p++; }
        }
    }
    printf("[+] command names fit\n");

    /* 7. The round trip: an answer in time is the result, ok or not; none is a timeout */
    CHECK(send_answered("light.living", "toggle", 20, 1) == 0);
    cJSON *f = last_frame();
    CHECK(strcmp(cJSON_GetObjectItem(f, "type")->valuestring, "ha_command") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(f, "key")->valuestring, "light.living") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(f, "action")->valuestring, "toggle") == 0);
    CHECK(cJSON_GetObjectItem(f, "requestId")->valueint > 0);
    cJSON_Delete(f);
    CHECK(send_answered("cover.blinds", "open", 10, 0) == HA_ERR_FAILED);
    CHECK(ha_bridge_send("scene.movie", "run", 1) == HA_ERR_TIMEOUT);
    CHECK(ha_bridge_send("scene.movie", "toggle", 1) == HA_ERR_UNKNOWN);   /* not a scene's action */
    CHECK(ha_bridge_send("light.other", "toggle", 1) == HA_ERR_UNKNOWN);   /* not in the catalog */
    /* without waiting: sent, the late reply is only logged */
    int before = g_frames;
    CHECK(ha_bridge_send("scene.movie", "run", 0) == 0 && g_frames == before + 1);
    {
        cJSON *late = cJSON_Parse("{\"action\":\"ha_command_result\",\"requestId\":999999,\"ok\":true}");
        CHECK(ha_bridge_result(late) == 1);
        cJSON_Delete(late);
        cJSON *bad = cJSON_Parse("{\"action\":\"ha_command_result\",\"ok\":true}");
        CHECK(ha_bridge_result(bad) == -1);
        cJSON_Delete(bad);
    }
    printf("[+] ha_command round trip\n");

    /* 8. Keys: a release sends nothing, a held Toggle does not repeat, a held Dim + does */
    before = g_frames;
    CHECK(ha_bridge_send_keycode("HA:light.living:toggle", 3) == 0 && g_frames == before);
    CHECK(ha_bridge_send_keycode("HA:light.living:toggle", 2) == 0 && g_frames == before);
    CHECK(ha_bridge_send_keycode("HA:light.living:brightness_up", 2) == 0 && g_frames == before + 1);
    CHECK(ha_bridge_send_keycode("IR:nothing", 0) == HA_ERR_UNKNOWN);
    {
        cJSON *cmd = cJSON_Parse("{\"name\":\"x\",\"transport\":\"ha\",\"entityId\":\"light.living\",\"action\":\"brightness_up\"}");
        CHECK(ha_bridge_send_command(cmd, 2) == 0 && g_frames == before + 2);
        CHECK(ha_bridge_send_command(cmd, 3) == 0 && g_frames == before + 2);
        cJSON_Delete(cmd);
        cJSON *none = cJSON_Parse("{\"name\":\"x\",\"transport\":\"ha\"}");
        CHECK(ha_bridge_send_command(none, 0) == HA_ERR_UNKNOWN);
        cJSON_Delete(none);
    }
    CHECK(ha_bridge_catalog_has("light.living", "brightness_up") && !ha_bridge_catalog_has("light.living", "open"));
    char k[HA_KEY_MAX], a[HA_ACTION_MAX];
    CHECK(ha_bridge_parse_keycode("HA:media_player.tv:volume_up", k, sizeof(k), a, sizeof(a)));
    CHECK(strcmp(k, "media_player.tv") == 0 && strcmp(a, "volume_up") == 0);
    CHECK(!ha_bridge_parse_keycode("HA:light.x:", k, sizeof(k), a, sizeof(a)));
    printf("[+] keys: release, hold\n");

    /* 9. The integration gone: an error at once, the catalog stays */
    pthread_mutex_lock(&g_ws_lock);
    g_ws_up = 0;
    pthread_mutex_unlock(&g_ws_lock);
    CHECK(!ha_bridge_connected());
    CHECK(ha_bridge_send("light.living", "toggle", 1) == HA_ERR_OFFLINE);
    CHECK(ha_bridge_catalog_copy(NULL, 0) == 0 && ha_bridge_catalog_copy(cat, HA_CATALOG_MAX) == 6);
    cj = ha_bridge_catalog_json();
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cj, "connected")));
    cJSON_Delete(cj);
    /* another client in the same fd slot (a new generation) is not the receiver */
    pthread_mutex_lock(&g_ws_lock);
    g_ws_up = 1;
    g_ws_gen++;
    pthread_mutex_unlock(&g_ws_lock);
    CHECK(ha_bridge_send("light.living", "toggle", 1) == HA_ERR_OFFLINE);
    CHECK(strcmp(ha_bridge_strerror(HA_ERR_OFFLINE), "Home Assistant not connected") == 0);
    CHECK(ha_bridge_http_code(HA_ERR_OFFLINE) == 503 && ha_bridge_http_code(HA_ERR_TIMEOUT) == 504);
    CHECK(ha_bridge_strerror(-6) == NULL && ha_bridge_http_code(0) == 0);
    printf("[+] no integration: error, catalog kept\n");

    /* 10. A smaller catalog: the removed entities' commands stay, unavailable; back, available */
    CHECK(set_catalog("[{\"key\":\"light.living\",\"name\":\"Living lights\"}]") == 1);
    CHECK(ha_bridge_merge_device(root) == 1);
    dev = find_ha_device(root);
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(dev, "commands")) == 16);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(find_cmd(dev, "Movie: Run"), "unavailable")));
    CHECK(!cJSON_GetObjectItem(find_cmd(dev, "Living lights: On"), "unavailable"));
    /* a renamed entity keeps its commands' names (bindings use them) */
    CHECK(set_catalog("[{\"key\":\"light.living\",\"name\":\"Salon\"},{\"key\":\"scene.movie\",\"name\":\"Film\"}]") == 2);
    CHECK(ha_bridge_merge_device(root) == 1);
    CHECK(!cJSON_GetObjectItem(find_cmd(dev, "Movie: Run"), "unavailable"));
    CHECK(find_cmd(dev, "Living lights: Toggle") && !find_cmd(dev, "Salon: Toggle"));
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(dev, "commands")) == 16);
    /* a new entity whose name a kept command already has gets a number */
    CHECK(set_catalog("[{\"key\":\"switch.lamp2\",\"name\":\"Lamp\"}]") == 1);
    CHECK(ha_bridge_merge_device(root) == 1);
    CHECK(find_cmd(dev, "Lamp 2: On"));
    CHECK(strcmp(cJSON_GetObjectItem(find_cmd(dev, "Lamp 2: On"), "entityId")->valuestring, "switch.lamp2") == 0);
    /* a name the user gave a command stays: the command is found by its entity and action */
    cJSON *renamed = (cJSON *)find_cmd(dev, "Lamp 2: On");
    cJSON_ReplaceItemInObject(renamed, "name", cJSON_CreateString("Desk lamp on"));
    CHECK(ha_bridge_merge_device(root) == 0);
    CHECK(find_cmd(dev, "Desk lamp on") && !find_cmd(dev, "Lamp 2: On"));
    printf("[+] commands only grow\n");

    /* 10b. A combined device's "ha" commands follow the catalog too; its other commands do not */
    {
        cJSON *devs = cJSON_GetObjectItem(root, "devices");
        cJSON *comb = cJSON_Parse("{\"id\":\"30\",\"name\":\"Living\",\"type\":\"Combined\",\"transports\":[\"ir\",\"ha\"],"
                                  "\"commands\":[{\"name\":\"PowerToggle\",\"transport\":\"ir\",\"keyCode\":\"0000 006d\"},"
                                  "{\"name\":\"Lights\",\"transport\":\"ha\",\"entityId\":\"switch.lamp2\",\"action\":\"toggle\"},"
                                  "{\"name\":\"Old\",\"transport\":\"ha\",\"entityId\":\"light.gone\",\"action\":\"toggle\"}]}");
        cJSON_AddItemToArray(devs, comb);
        ha_bridge_merge_device(root);
        CHECK(!cJSON_GetObjectItem(find_cmd(comb, "Lights"), "unavailable"));
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(find_cmd(comb, "Old"), "unavailable")));
        CHECK(!cJSON_GetObjectItem(find_cmd(comb, "PowerToggle"), "unavailable"));
        CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(comb, "commands")) == 3);
        cJSON_DeleteItemFromArray(devs, cJSON_GetArraySize(devs) - 1);
    }
    /* 10c. The first test build's device (type "homeassistant", keyCode "HA:...") is taken over:
     * names kept, the commands in the transport's form */
    {
        cJSON *old = cJSON_Parse("{\"devices\":[{\"id\":\"10\",\"name\":\"Home Assistant\",\"type\":\"homeassistant\",\"commands\":["
                                 "{\"name\":\"Old lamp: On\",\"keyCode\":\"HA:switch.lamp2:turn_on\",\"raw\":\"HA:switch.lamp2:turn_on\"}]}]}");
        CHECK(ha_bridge_merge_device(old) == 1);
        cJSON *od = cJSON_GetArrayItem(cJSON_GetObjectItem(old, "devices"), 0);
        CHECK(strcmp(cJSON_GetObjectItem(od, "type")->valuestring, "HomeAssistant") == 0);
        CHECK(strcmp(cJSON_GetObjectItem(od, "id")->valuestring, "10") == 0);
        const cJSON *oc = find_cmd(od, "Old lamp: On");
        CHECK(oc && strcmp(cJSON_GetObjectItem(oc, "entityId")->valuestring, "switch.lamp2") == 0);
        CHECK(!cJSON_GetObjectItem(oc, "keyCode") && !find_cmd(od, "Lamp: On"));
        cJSON_Delete(old);
    }
    printf("[+] combined devices and the first test build's device\n");

    /* 11. An empty catalog never creates the device; the saved file is read back */
    cJSON *empty = cJSON_Parse("{\"devices\":[]}");
    CHECK(set_catalog("[]") == 0);
    CHECK(ha_bridge_merge_device(empty) == 0 && cJSON_GetArraySize(cJSON_GetObjectItem(empty, "devices")) == 0);
    cJSON_Delete(empty);
    CHECK(set_catalog("[{\"key\":\"lock.door\",\"name\":\"Door\"},{\"key\":\"fan.desk\",\"name\":\"Desk fan\"}]") == 2);
    {
        /* a missing file is no catalog; the saved one comes back as it was sent */
        ha_bridge_set_catalog_path("/tmp/test_ha_bridge_missing_file");
        CHECK(ha_bridge_load() == 0);
        ha_bridge_set_catalog_path(path);
        CHECK(ha_bridge_load() == 2);
        CHECK(ha_bridge_catalog_copy(cat, HA_CATALOG_MAX) == 2 && strcmp(cat[0].key, "lock.door") == 0);
        CHECK(strcmp(cat[1].name, "Desk fan") == 0);
        /* a damaged file leaves the catalog as it is */
        FILE *bad = fopen(path, "w");
        CHECK(bad);
        fputs("{\"entities\":[{\"key\":\"nope\"}]}", bad);
        fclose(bad);
        CHECK(ha_bridge_load() == 0);
        CHECK(ha_bridge_catalog_copy(cat, HA_CATALOG_MAX) == 2);
    }
    printf("[+] saved catalog reloaded\n");

    cJSON_Delete(root);
    unlink(path);
    printf("[+] test_ha_bridge: all passed\n");
    return 0;
}
