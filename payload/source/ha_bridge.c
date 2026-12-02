/* Home Assistant entities on the Hub: catalog, device commands and the ha_command round trip.
 * See ha_bridge.h. No condition variable (the Hub's kernel has no futex): a sender that waits
 * for the reply polls its slot every HA_POLL_MS. */
#define _GNU_SOURCE
#include "ha_bridge.h"
#include "atomic_file.h"
#include "ha_icon_png.h"

#include <ctype.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define HA_POLL_MS 10
#define HA_PENDING_MAX 8
#define HA_FILE_MAX (64 * 1024)

/* HW_BTN_ACTION_* of hw_action.h, not included here so the tests link this file alone */
#define BTN_TAP 0
#define BTN_PRESS 1
#define BTN_REPEAT 2
#define BTN_RELEASE 3

/* ------------------------------------------------------------------------------------------ */
/* Domain and action table (mirrored by the integration, custom_components/harmony_ng/ha_export.py) */

static const ha_action_t k_light[] = {
    {"toggle", "Toggle", 0}, {"turn_on", "On", 0}, {"turn_off", "Off", 0},
    {"brightness_up", "Dim +", 1}, {"brightness_down", "Dim -", 1},
};
static const ha_action_t k_switch[] = {
    {"toggle", "Toggle", 0}, {"turn_on", "On", 0}, {"turn_off", "Off", 0},
};
static const ha_action_t k_cover[] = {
    {"open", "Open", 0}, {"stop", "Stop", 0}, {"close", "Close", 0},
};
static const ha_action_t k_fan[] = {
    {"toggle", "Toggle", 0}, {"turn_on", "On", 0}, {"turn_off", "Off", 0},
    {"speed_up", "Speed +", 1}, {"speed_down", "Speed -", 1},
};
static const ha_action_t k_run[] = {
    {"run", "Run", 0},
};
static const ha_action_t k_media[] = {
    {"play_pause", "Play/Pause", 0}, {"volume_up", "Vol +", 1}, {"volume_down", "Vol -", 1},
    {"mute", "Mute", 0}, {"turn_on", "On", 0}, {"turn_off", "Off", 0},
};
static const ha_action_t k_lock[] = {
    {"lock", "Lock", 0}, {"unlock", "Unlock", 0},
};

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))
static const struct {
    const char *domain;
    const ha_action_t *actions;
    int count;
} k_domains[] = {
    {"light", k_light, N(k_light)},
    {"switch", k_switch, N(k_switch)},
    {"input_boolean", k_switch, N(k_switch)},
    {"cover", k_cover, N(k_cover)},
    {"fan", k_fan, N(k_fan)},
    {"scene", k_run, N(k_run)},
    {"script", k_run, N(k_run)},
    {"button", k_run, N(k_run)},
    {"media_player", k_media, N(k_media)},
    {"lock", k_lock, N(k_lock)},
};

const ha_action_t *ha_domain_actions(const char *domain, int *count) {
    if (count) *count = 0;
    if (!domain) return NULL;
    for (int i = 0; i < N(k_domains); i++) {
        if (strcmp(k_domains[i].domain, domain) == 0) {
            if (count) *count = k_domains[i].count;
            return k_domains[i].actions;
        }
    }
    return NULL;
}

const ha_action_t *ha_domain_action(const char *domain, const char *action_id) {
    int n = 0;
    const ha_action_t *a = ha_domain_actions(domain, &n);
    for (int i = 0; a && action_id && i < n; i++) {
        if (strcmp(a[i].id, action_id) == 0) return &a[i];
    }
    return NULL;
}

/* ------------------------------------------------------------------------------------------ */
/* State */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ha_entity_t g_catalog[HA_CATALOG_MAX];
static int g_count;
static int g_owner_fd = -1;
static unsigned int g_owner_gen;
/* The Home Assistant device's id, kept with the catalog: a device deleted on the Hub comes back
 * with the same id, so key maps, screen buttons and activity steps that name it work again */
static char g_device_id[32];
static ha_bridge_hooks_t g_hooks;
static char g_path[256] = HA_CATALOG_FILE;
static unsigned int g_timeout_ms = HA_COMMAND_TIMEOUT_MS;
static pthread_t g_main_thread;
static int g_main_thread_set;

typedef struct {
    unsigned int id;   /* 0: free */
    int done;
    int ok;
    char error[96];
} pending_t;
static pending_t g_pending[HA_PENDING_MAX];
static unsigned int g_next_request = 1;

void ha_bridge_set_hooks(const ha_bridge_hooks_t *hooks) {
    pthread_mutex_lock(&g_lock);
    if (hooks) g_hooks = *hooks;
    else memset(&g_hooks, 0, sizeof(g_hooks));
    pthread_mutex_unlock(&g_lock);
}

void ha_bridge_set_catalog_path(const char *path) {
    pthread_mutex_lock(&g_lock);
    snprintf(g_path, sizeof(g_path), "%s", path && path[0] ? path : HA_CATALOG_FILE);
    pthread_mutex_unlock(&g_lock);
}

void ha_bridge_set_timeout_ms(unsigned int ms) {
    g_timeout_ms = ms ? ms : HA_COMMAND_TIMEOUT_MS;
}

void ha_bridge_set_main_thread(void) {
    g_main_thread = pthread_self();
    g_main_thread_set = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* ------------------------------------------------------------------------------------------ */
/* Validation */

/* Copies text without control characters and '<' '>' (as the device sanitizer keeps names), cut
 * at a whole UTF-8 character so it fits in out_len */
static void copy_clean(char *out, size_t out_len, const char *in) {
    size_t j = 0;
    if (!out || !out_len) return;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p;) {
        size_t clen = 1;
        if (*p >= 0xF0) clen = 4;
        else if (*p >= 0xE0) clen = 3;
        else if (*p >= 0xC0) clen = 2;
        if (*p < 0x20 || *p == 0x7f || *p == '<' || *p == '>') {
            p++;
            continue;
        }
        size_t k = 0;
        while (k < clen && p[k]) k++;
        if (k < clen) break; /* a character cut at the end of the input */
        if (j + clen >= out_len) break;
        memcpy(out + j, p, clen);
        j += clen;
        p += clen;
    }
    /* no trailing blanks once cut */
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = '\0';
}

/* "<domain>.<object_id>", both [a-z0-9_], as Home Assistant's entity ids */
static int key_valid(const char *key, char *domain, size_t domain_len) {
    if (!key) return 0;
    size_t len = strlen(key);
    if (len < 3 || len >= HA_KEY_MAX) return 0;
    const char *dot = strchr(key, '.');
    if (!dot || dot == key || !dot[1] || strchr(dot + 1, '.')) return 0;
    for (const char *p = key; *p; p++) {
        if (p == dot) continue;
        if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '_')) return 0;
    }
    size_t dlen = (size_t)(dot - key);
    if (dlen >= domain_len) return 0;
    memcpy(domain, key, dlen);
    domain[dlen] = '\0';
    return 1;
}

static const char *json_text(const cJSON *o, const char *k) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(j) && j->valuestring ? j->valuestring : NULL;
}

/* Parses entities into out; returns the count or -1 with err set */
static int parse_entities(const cJSON *entities, ha_entity_t *out, char *err, size_t err_len) {
    if (!cJSON_IsArray(entities)) {
        snprintf(err, err_len, "entities must be an array");
        return -1;
    }
    int n = cJSON_GetArraySize(entities);
    if (n > HA_CATALOG_MAX) {
        snprintf(err, err_len, "at most %d entities", HA_CATALOG_MAX);
        return -1;
    }
    int count = 0;
    const cJSON *e = NULL;
    cJSON_ArrayForEach(e, entities) {
        ha_entity_t *d = &out[count];
        memset(d, 0, sizeof(*d));
        const char *key = json_text(e, "key");
        if (!cJSON_IsObject(e) || !key_valid(key, d->domain, sizeof(d->domain))) {
            snprintf(err, err_len, "entity %d: key must be an entity id (domain.object_id)", count);
            return -1;
        }
        const char *domain = json_text(e, "domain");
        if (domain && strcmp(domain, d->domain) != 0) {
            snprintf(err, err_len, "entity %s: domain does not match the key", key);
            return -1;
        }
        if (!ha_domain_actions(d->domain, NULL)) {
            snprintf(err, err_len, "entity %s: domain %s not supported", key, d->domain);
            return -1;
        }
        for (int i = 0; i < count; i++) {
            if (strcmp(out[i].key, key) == 0) {
                snprintf(err, err_len, "entity %s listed twice", key);
                return -1;
            }
        }
        snprintf(d->key, sizeof(d->key), "%s", key);
        copy_clean(d->name, sizeof(d->name), json_text(e, "name"));
        if (!d->name[0]) copy_clean(d->name, sizeof(d->name), strchr(key, '.') + 1);
        copy_clean(d->area, sizeof(d->area), json_text(e, "area"));
        count++;
    }
    return count;
}

static cJSON *entities_json(const ha_entity_t *list, int count, int with_actions) {
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; arr && i < count; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, "key", list[i].key);
        cJSON_AddStringToObject(o, "domain", list[i].domain);
        cJSON_AddStringToObject(o, "name", list[i].name);
        if (list[i].area[0]) cJSON_AddStringToObject(o, "area", list[i].area);
        if (with_actions) {
            int n = 0;
            const ha_action_t *a = ha_domain_actions(list[i].domain, &n);
            cJSON *acts = cJSON_AddArrayToObject(o, "actions");
            for (int k = 0; k < n; k++) {
                cJSON *ao = cJSON_CreateObject();
                cJSON_AddStringToObject(ao, "id", a[k].id);
                char cname[HA_CMD_NAME_MAX];
                ha_bridge_command_name(&list[i], &a[k], cname, sizeof(cname));
                cJSON_AddStringToObject(ao, "command", cname);
                cJSON_AddItemToArray(acts, ao);
            }
        }
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

/* ------------------------------------------------------------------------------------------ */
/* Catalog */

/* Writes the catalog file: the entities and the device's id. Takes copies, holds no lock. */
static void write_catalog_file(const char *path, const ha_entity_t *list, int n, const char *device_id) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);
    if (device_id && device_id[0]) cJSON_AddStringToObject(root, "deviceId", device_id);
    cJSON_AddItemToObject(root, "entities", entities_json(list, n, 0));
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt || atomic_file_write_str(path, txt) != 0) {
        fprintf(stderr, "[!] HA: could not write %s (the catalog stays in RAM)\n", path);
    }
    free(txt);
}

int ha_bridge_load(void) {
    char path[256];
    pthread_mutex_lock(&g_lock);
    snprintf(path, sizeof(path), "%s", g_path);
    pthread_mutex_unlock(&g_lock);

    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char *buf = (char *)malloc(HA_FILE_MAX + 1);
    size_t len = buf ? fread(buf, 1, HA_FILE_MAX, f) : 0;
    fclose(f);
    if (!buf) return 0;
    buf[len] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    static ha_entity_t tmp[HA_CATALOG_MAX];
    char err[128];
    int n = root ? parse_entities(cJSON_GetObjectItemCaseSensitive(root, "entities"), tmp, err, sizeof(err)) : -1;
    const char *did = root ? json_text(root, "deviceId") : NULL;
    char dev_id[sizeof(g_device_id)] = {0};
    if (did && strlen(did) < sizeof(dev_id)) snprintf(dev_id, sizeof(dev_id), "%s", did);
    cJSON_Delete(root);
    if (n < 0) {
        fprintf(stderr, "[!] HA: %s ignored (not a valid catalog)\n", path);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    memcpy(g_catalog, tmp, sizeof(ha_entity_t) * (size_t)n);
    g_count = n;
    snprintf(g_device_id, sizeof(g_device_id), "%s", dev_id);
    pthread_mutex_unlock(&g_lock);
    return n;
}

int ha_bridge_set_catalog(const cJSON *entities, int fd, unsigned int gen, char *err, size_t err_len) {
    static ha_entity_t tmp[HA_CATALOG_MAX];
    static pthread_mutex_t s_set_lock = PTHREAD_MUTEX_INITIALIZER; /* guards tmp */
    char ebuf[128] = {0};
    if (!err || !err_len) {
        err = ebuf;
        err_len = sizeof(ebuf);
    }
    pthread_mutex_lock(&s_set_lock);
    int n = parse_entities(entities, tmp, err, err_len);
    if (n < 0) {
        pthread_mutex_unlock(&s_set_lock);
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    int same = n == g_count && memcmp(g_catalog, tmp, sizeof(ha_entity_t) * (size_t)n) == 0;
    memcpy(g_catalog, tmp, sizeof(ha_entity_t) * (size_t)n);
    g_count = n;
    g_owner_fd = fd;
    g_owner_gen = gen;
    char path[256], dev_id[sizeof(g_device_id)];
    snprintf(path, sizeof(path), "%s", g_path);
    snprintf(dev_id, sizeof(dev_id), "%s", g_device_id);
    void (*changed)(void) = g_hooks.catalog_changed;
    pthread_mutex_unlock(&g_lock);

    if (!same) write_catalog_file(path, tmp, n, dev_id);
    pthread_mutex_unlock(&s_set_lock);
    printf("[+] HA: catalog of %d entities from the integration%s\n", n, same ? " (unchanged)" : "");
    /* also when unchanged: a device deleted on the Hub comes back with the next catalog */
    if (changed) changed();
    return n;
}

void ha_bridge_device_id(char *out, size_t out_len) {
    pthread_mutex_lock(&g_lock);
    snprintf(out, out_len, "%s", g_device_id);
    pthread_mutex_unlock(&g_lock);
}

/* A new id for the device: kept with the catalog (and written) when it changed */
static void remember_device_id(const char *id) {
    static ha_entity_t list[HA_CATALOG_MAX];
    pthread_mutex_lock(&g_lock);
    if (strcmp(g_device_id, id) == 0) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    snprintf(g_device_id, sizeof(g_device_id), "%s", id);
    int n = g_count;
    memcpy(list, g_catalog, sizeof(ha_entity_t) * (size_t)n);
    char path[256];
    snprintf(path, sizeof(path), "%s", g_path);
    pthread_mutex_unlock(&g_lock);
    write_catalog_file(path, list, n, id);
}

int ha_bridge_catalog_copy(ha_entity_t *out, int max) {
    pthread_mutex_lock(&g_lock);
    int n = g_count < max ? g_count : max;
    if (out && n > 0) memcpy(out, g_catalog, sizeof(ha_entity_t) * (size_t)n);
    pthread_mutex_unlock(&g_lock);
    return n;
}

static int owner_alive_locked(int *fd, unsigned int *gen) {
    if (g_owner_fd < 0) return 0;
    if (fd) *fd = g_owner_fd;
    if (gen) *gen = g_owner_gen;
    return g_hooks.alive ? g_hooks.alive(g_owner_fd, g_owner_gen) : 1;
}

int ha_bridge_connected(void) {
    pthread_mutex_lock(&g_lock);
    int alive = owner_alive_locked(NULL, NULL);
    pthread_mutex_unlock(&g_lock);
    return alive;
}

int ha_bridge_is_owner(int fd, unsigned int gen) {
    pthread_mutex_lock(&g_lock);
    int owner = fd >= 0 && g_owner_fd == fd && g_owner_gen == gen;
    pthread_mutex_unlock(&g_lock);
    return owner;
}

void ha_bridge_forget_client(void) {
    pthread_mutex_lock(&g_lock);
    g_owner_fd = -1;
    g_owner_gen = 0;
    pthread_mutex_unlock(&g_lock);
}

cJSON *ha_bridge_catalog_json(void) {
    static ha_entity_t copy[HA_CATALOG_MAX];
    static pthread_mutex_t s_copy_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&s_copy_lock);
    int n = ha_bridge_catalog_copy(copy, HA_CATALOG_MAX);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "connected", ha_bridge_connected());
    cJSON_AddNumberToObject(root, "count", n);
    cJSON_AddNumberToObject(root, "max", HA_CATALOG_MAX);
    char did[sizeof(g_device_id)];
    ha_bridge_device_id(did, sizeof(did));
    if (did[0]) cJSON_AddStringToObject(root, "deviceId", did);
    else cJSON_AddNullToObject(root, "deviceId");
    cJSON_AddItemToObject(root, "entities", entities_json(copy, n, 1));
    pthread_mutex_unlock(&s_copy_lock);
    return root;
}

/* ------------------------------------------------------------------------------------------ */
/* Commands */

int ha_bridge_parse_keycode(const char *keycode, char *key, size_t key_len, char *action, size_t action_len) {
    size_t plen = strlen(HA_KEYCODE_PREFIX);
    if (!keycode || strncasecmp(keycode, HA_KEYCODE_PREFIX, plen) != 0) return 0;
    const char *k = keycode + plen;
    const char *colon = strrchr(k, ':');
    if (!colon || colon == k || !colon[1]) return 0;
    size_t klen = (size_t)(colon - k);
    if (klen >= key_len || strlen(colon + 1) >= action_len) return 0;
    memcpy(key, k, klen);
    key[klen] = '\0';
    snprintf(action, action_len, "%s", colon + 1);
    return 1;
}

static pending_t *slot_take(unsigned int id) {
    for (int i = 0; i < HA_PENDING_MAX; i++) {
        if (g_pending[i].id == 0) {
            memset(&g_pending[i], 0, sizeof(g_pending[i]));
            g_pending[i].id = id;
            return &g_pending[i];
        }
    }
    return NULL;
}

int ha_bridge_send(const char *key, const char *action_id, int may_wait) {
    if (!key || !action_id) return HA_ERR_UNKNOWN;
    if (g_main_thread_set && pthread_equal(pthread_self(), g_main_thread)) may_wait = 0;

    pthread_mutex_lock(&g_lock);
    /* no integration first: the answer a person can act on, whatever the catalog holds */
    int fd = -1;
    unsigned int gen = 0;
    if (!owner_alive_locked(&fd, &gen) || !g_hooks.send) {
        pthread_mutex_unlock(&g_lock);
        printf("[!] HA: %s %s not sent: no Home Assistant integration connected\n", key, action_id);
        return HA_ERR_OFFLINE;
    }
    const ha_entity_t *ent = NULL;
    for (int i = 0; i < g_count; i++) {
        if (strcmp(g_catalog[i].key, key) == 0) {
            ent = &g_catalog[i];
            break;
        }
    }
    if (!ent || !ha_domain_action(ent->domain, action_id)) {
        pthread_mutex_unlock(&g_lock);
        printf("[!] HA: %s %s not sent: not in the catalog\n", key, action_id);
        return HA_ERR_UNKNOWN;
    }
    unsigned int id = g_next_request++;
    if (g_next_request == 0) g_next_request = 1;
    pending_t *slot = may_wait ? slot_take(id) : NULL;
    int (*send)(int, unsigned int, const char *) = g_hooks.send;
    pthread_mutex_unlock(&g_lock);

    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "type", "ha_command");
    cJSON_AddNumberToObject(ev, "requestId", id);
    cJSON_AddStringToObject(ev, "key", key);
    cJSON_AddStringToObject(ev, "action", action_id);
    cJSON_AddNumberToObject(ev, "ts", (double)time(NULL));
    char *txt = cJSON_PrintUnformatted(ev);
    cJSON_Delete(ev);
    int sent = txt && send(fd, gen, txt) == 0;
    free(txt);
    if (!sent) {
        if (slot) {
            pthread_mutex_lock(&g_lock);
            slot->id = 0;
            pthread_mutex_unlock(&g_lock);
        }
        printf("[!] HA: %s %s not sent: the integration's socket refused it\n", key, action_id);
        return HA_ERR_OFFLINE;
    }
    if (!slot) return 0;

    uint64_t deadline = now_ms() + g_timeout_ms;
    int rc = HA_ERR_TIMEOUT;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        if (slot->done) {
            rc = slot->ok ? 0 : HA_ERR_FAILED;
            if (!slot->ok) printf("[!] HA: %s %s failed: %s\n", key, action_id, slot->error[0] ? slot->error : "error");
            slot->id = 0;
            pthread_mutex_unlock(&g_lock);
            break;
        }
        if (now_ms() >= deadline) {
            slot->id = 0;
            pthread_mutex_unlock(&g_lock);
            printf("[!] HA: %s %s: no answer from Home Assistant within %u ms\n", key, action_id, g_timeout_ms);
            break;
        }
        pthread_mutex_unlock(&g_lock);
        usleep(HA_POLL_MS * 1000);
    }
    return rc;
}

/* The entity and action a command names: "entityId" and "action" (the "ha" transport), or the
 * first test build's keyCode "HA:<entity>:<action>" (converted at load, config_sanitize.c) */
static int command_target(const cJSON *c, char *key, size_t key_len, char *act, size_t act_len) {
    const char *e = json_text(c, "entityId");
    const char *a = json_text(c, "action");
    if (e && a && e[0] && a[0] && strlen(e) < key_len && strlen(a) < act_len) {
        snprintf(key, key_len, "%s", e);
        snprintf(act, act_len, "%s", a);
        return 1;
    }
    return ha_bridge_parse_keycode(json_text(c, "keyCode"), key, key_len, act, act_len);
}

int ha_bridge_send_entity(const char *key, const char *act, int btn_action) {
    if (!key || !act) return HA_ERR_UNKNOWN;
    if (btn_action == BTN_RELEASE) return 0;
    if (btn_action == BTN_REPEAT) {
        /* a held Toggle must not flip back and forth; Dim + and Vol - go on while held */
        char domain[HA_DOMAIN_MAX];
        if (!key_valid(key, domain, sizeof(domain))) return HA_ERR_UNKNOWN;
        const ha_action_t *a = ha_domain_action(domain, act);
        if (!a || !a->repeats) return 0;
        return ha_bridge_send(key, act, 0);
    }
    return ha_bridge_send(key, act, 1);
}

int ha_bridge_send_command(const cJSON *cmd, int btn_action) {
    char key[HA_KEY_MAX], act[HA_ACTION_MAX];
    if (!command_target(cmd, key, sizeof(key), act, sizeof(act))) return HA_ERR_UNKNOWN;
    return ha_bridge_send_entity(key, act, btn_action);
}

int ha_bridge_send_keycode(const char *keycode, int btn_action) {
    char key[HA_KEY_MAX], act[HA_ACTION_MAX];
    if (!ha_bridge_parse_keycode(keycode, key, sizeof(key), act, sizeof(act))) return HA_ERR_UNKNOWN;
    return ha_bridge_send_entity(key, act, btn_action);
}

int ha_bridge_catalog_has(const char *key, const char *act) {
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; key && act && i < g_count && !found; i++) {
        found = strcmp(g_catalog[i].key, key) == 0 && ha_domain_action(g_catalog[i].domain, act) != NULL;
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

int ha_bridge_result(const cJSON *req) {
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(req, "requestId");
    if (!cJSON_IsNumber(jid) || jid->valuedouble < 1) return -1;
    unsigned int id = (unsigned int)jid->valuedouble;
    int ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(req, "ok"));
    const char *error = json_text(req, "error");
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < HA_PENDING_MAX; i++) {
        if (g_pending[i].id == id && !g_pending[i].done) {
            g_pending[i].ok = ok;
            snprintf(g_pending[i].error, sizeof(g_pending[i].error), "%s", error ? error : "");
            g_pending[i].done = 1;
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (!ok) printf("[!] HA: request %u failed in Home Assistant: %s\n", id, error ? error : "error");
    return 1;
}

/* ------------------------------------------------------------------------------------------ */
/* The "homeassistant" device */

void ha_bridge_command_name(const ha_entity_t *e, const ha_action_t *a, char *out, size_t out_len) {
    if (!out || !out_len) return;
    size_t room = out_len > HA_CMD_NAME_MAX ? HA_CMD_NAME_MAX : out_len;
    size_t tail = strlen(a->label) + 2; /* ": " */
    char name[HA_NAME_MAX];
    copy_clean(name, room > tail ? room - tail : 1, e->name);
    snprintf(out, room, "%s: %s", name, a->label);
}

static int is_ha_device(const cJSON *d) {
    const char *t = json_text(d, "type");
    return t && strcasecmp(t, HA_DEVICE_TYPE) == 0;
}

static int is_combined_device(const cJSON *d) {
    const char *t = json_text(d, "type");
    return t && strcasecmp(t, "Combined") == 0;
}

/* A command on the "ha" transport (a combined device's, or any command of the Home Assistant device) */
static int command_on_ha(const cJSON *dev, const cJSON *c) {
    if (is_ha_device(dev)) return 1;
    const char *t = json_text(c, "transport");
    return is_combined_device(dev) && t && strcasecmp(t, "ha") == 0;
}

static cJSON *command_by_target(const cJSON *cmds, const char *key, const char *act) {
    cJSON *c = NULL;
    cJSON_ArrayForEach(c, cmds) {
        char k[HA_KEY_MAX], a[HA_ACTION_MAX];
        if (command_target(c, k, sizeof(k), a, sizeof(a)) && strcmp(k, key) == 0 && strcmp(a, act) == 0) return c;
    }
    return NULL;
}

static int command_name_taken(const cJSON *cmds, const char *name) {
    const cJSON *c = NULL;
    cJSON_ArrayForEach(c, cmds) {
        const char *n = json_text(c, "name");
        if (n && strcasecmp(n, name) == 0) return 1;
    }
    return 0;
}

/* A device's id as text (a number or a string in devices.json) */
static void device_id_of(const cJSON *d, char *out, size_t out_len) {
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(d, "id");
    if (cJSON_IsNumber(jid)) snprintf(out, out_len, "%ld", (long)jid->valuedouble);
    else if (cJSON_IsString(jid) && jid->valuestring) snprintf(out, out_len, "%s", jid->valuestring);
    else if (out_len) out[0] = '\0';
}

/* The next free numeric device id, as text */
static void next_device_id(const cJSON *devs, char *out, size_t out_len) {
    long max = 0;
    const cJSON *d = NULL;
    cJSON_ArrayForEach(d, devs) {
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(d, "id");
        long v = 0;
        if (cJSON_IsNumber(jid)) v = (long)jid->valuedouble;
        else if (cJSON_IsString(jid) && jid->valuestring) {
            char *end = NULL;
            v = strtol(jid->valuestring, &end, 10);
            if (!end || *end) v = 0;
        }
        if (v > max) max = v;
    }
    snprintf(out, out_len, "%ld", max + 1);
}

static void set_unavailable(cJSON *cmd, int unavailable, int *changed) {
    const cJSON *u = cJSON_GetObjectItemCaseSensitive(cmd, "unavailable");
    int now = cJSON_IsTrue(u);
    if (now == unavailable) return;
    cJSON_DeleteItemFromObjectCaseSensitive(cmd, "unavailable");
    if (unavailable) cJSON_AddTrueToObject(cmd, "unavailable");
    *changed = 1;
}

static void set_text(cJSON *o, const char *k, const char *v, int *changed) {
    const char *now = json_text(o, k);
    if (now && strcmp(now, v) == 0) return;
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddStringToObject(o, k, v);
    *changed = 1;
}

int ha_bridge_merge_device(cJSON *devices_root) {
    static ha_entity_t cat[HA_CATALOG_MAX];
    static pthread_mutex_t s_merge_lock = PTHREAD_MUTEX_INITIALIZER;
    if (!devices_root) return 0;
    cJSON *devs = cJSON_GetObjectItemCaseSensitive(devices_root, "devices");
    if (!devs) devs = cJSON_AddArrayToObject(devices_root, "devices");
    if (!cJSON_IsArray(devs)) return 0;

    pthread_mutex_lock(&s_merge_lock);
    int n = ha_bridge_catalog_copy(cat, HA_CATALOG_MAX);
    int changed = 0;
    /* the device by its recorded id first, then by its type: never a second one */
    char want_id[sizeof(g_device_id)];
    ha_bridge_device_id(want_id, sizeof(want_id));
    cJSON *dev = NULL;
    cJSON *d = NULL;
    int want_taken = 0;
    cJSON_ArrayForEach(d, devs) {
        char did[32];
        device_id_of(d, did, sizeof(did));
        if (want_id[0] && strcmp(did, want_id) == 0) {
            if (is_ha_device(d)) dev = d;
            else want_taken = 1; /* another device has the id now: the device gets a new one */
            break;
        }
    }
    cJSON_ArrayForEach(d, (dev ? NULL : devs)) {
        if (is_ha_device(d)) {
            dev = d;
            break;
        }
    }
    if (!dev && n > 0) {
        /* deleted on the Hub: back with the id it had, so the bindings that name it work again */
        char id[32];
        if (want_id[0] && !want_taken) snprintf(id, sizeof(id), "%s", want_id);
        else next_device_id(devs, id, sizeof(id));
        dev = cJSON_CreateObject();
        cJSON_AddStringToObject(dev, "id", id);
        cJSON_AddStringToObject(dev, "name", HA_DEVICE_NAME);
        cJSON_AddStringToObject(dev, "manufacturer", "Home Assistant");
        cJSON_AddStringToObject(dev, "model", "Entities");
        cJSON_AddStringToObject(dev, "type", HA_DEVICE_TYPE);
        /* a command goes out at once: the integration paces nothing */
        cJSON_AddNumberToObject(dev, "interDeviceDelay", 0);
        cJSON_AddNumberToObject(dev, "interKeyDelay", 0);
        cJSON_AddBoolToObject(dev, "isPowerAlwaysOn", 1);
        cJSON_AddArrayToObject(dev, "commands");
        cJSON_AddItemToArray(devs, dev);
        changed = 1;
        printf("[+] HA: device \"%s\" (id %s) created\n", HA_DEVICE_NAME, id);
    }
    if (dev) {
        char did[32];
        device_id_of(dev, did, sizeof(did));
        remember_device_id(did);
        /* the type's own spelling (the first test build wrote "homeassistant") */
        set_text(dev, "type", HA_DEVICE_TYPE, &changed);
        /* the icon only when the device has none: one picked in the web UI stays */
        const cJSON *icon = cJSON_GetObjectItemCaseSensitive(dev, "icon");
        int icon_unset = !(cJSON_IsString(icon) && icon->valuestring[0]) && !cJSON_IsNumber(icon);
        if (icon_unset || (cJSON_IsString(icon) && strcmp(icon->valuestring, HA_DEVICE_ICON_OLD) == 0)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dev, "icon");
            cJSON_AddStringToObject(dev, "icon", HA_DEVICE_ICON);
            changed = 1;
        }
        cJSON *cmds = cJSON_GetObjectItemCaseSensitive(dev, "commands");
        if (!cJSON_IsArray(cmds)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dev, "commands");
            cmds = cJSON_AddArrayToObject(dev, "commands");
            changed = 1;
        }

        /* every catalog action: there (available again, in the transport's form) or added */
        for (int i = 0; i < n; i++) {
            int na = 0;
            const ha_action_t *acts = ha_domain_actions(cat[i].domain, &na);
            for (int k = 0; k < na; k++) {
                cJSON *have = command_by_target(cmds, cat[i].key, acts[k].id);
                if (have) {
                    set_text(have, "transport", "ha", &changed);
                    set_text(have, "entityId", cat[i].key, &changed);
                    set_text(have, "action", acts[k].id, &changed);
                    if (cJSON_GetObjectItemCaseSensitive(have, "keyCode")) {
                        cJSON_DeleteItemFromObjectCaseSensitive(have, "keyCode");
                        cJSON_DeleteItemFromObjectCaseSensitive(have, "raw");
                        changed = 1;
                    }
                    continue;
                }
                char name[HA_CMD_NAME_MAX];
                ha_bridge_command_name(&cat[i], &acts[k], name, sizeof(name));
                /* two entities of one name ("Lamp" in two rooms), or a name a removed entity's
                 * command keeps: the area, then a number, makes it unique */
                if (command_name_taken(cmds, name) && cat[i].area[0]) {
                    ha_entity_t alt = cat[i];
                    char nm[HA_NAME_MAX + HA_AREA_MAX + 4];
                    snprintf(nm, sizeof(nm), "%s (%s)", cat[i].name, cat[i].area);
                    copy_clean(alt.name, sizeof(alt.name), nm);
                    ha_bridge_command_name(&alt, &acts[k], name, sizeof(name));
                }
                for (int s = 2; command_name_taken(cmds, name) && s < 100; s++) {
                    ha_entity_t alt = cat[i];
                    char nm[HA_NAME_MAX + 8];
                    snprintf(nm, sizeof(nm), "%s %d", cat[i].name, s);
                    copy_clean(alt.name, sizeof(alt.name), nm);
                    ha_bridge_command_name(&alt, &acts[k], name, sizeof(name));
                }
                cJSON *c = cJSON_CreateObject();
                cJSON_AddStringToObject(c, "name", name);
                cJSON_AddStringToObject(c, "transport", "ha");
                cJSON_AddStringToObject(c, "entityId", cat[i].key);
                cJSON_AddStringToObject(c, "action", acts[k].id);
                cJSON_AddItemToArray(cmds, c);
                changed = 1;
            }
        }
    }

    /* every Home Assistant command, on this device or on a combined one: unavailable while its
     * entity (or the action, for a domain that no longer has it) is not exported */
    cJSON_ArrayForEach(d, devs) {
        cJSON *c = NULL;
        cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(d, "commands")) {
            char key[HA_KEY_MAX], act[HA_ACTION_MAX];
            if (!command_on_ha(d, c) || !command_target(c, key, sizeof(key), act, sizeof(act))) continue;
            int found = 0;
            for (int i = 0; i < n && !found; i++) {
                found = strcmp(cat[i].key, key) == 0 && ha_domain_action(cat[i].domain, act) != NULL;
            }
            set_unavailable(c, !found, &changed);
        }
    }
    pthread_mutex_unlock(&s_merge_lock);
    return changed;
}

/* ------------------------------------------------------------------------------------------ */
/* The device's icon */

const unsigned char *ha_bridge_icon_png(size_t *len) {
    if (len) *len = sizeof(k_ha_icon_png);
    return k_ha_icon_png;
}

int ha_bridge_write_icon(const char *dir) {
    if (!dir || !dir[0]) return -1;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, HA_DEVICE_ICON);
    unsigned char buf[sizeof(k_ha_icon_png) + 1];
    FILE *f = fopen(path, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        fclose(f);
        if (n == sizeof(k_ha_icon_png) && memcmp(buf, k_ha_icon_png, n) == 0) return 0;
    }
    mkdir(dir, 0755);
    if (atomic_file_write(path, k_ha_icon_png, sizeof(k_ha_icon_png)) != 0) {
        fprintf(stderr, "[!] HA: could not write %s\n", path);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------ */

const char *ha_bridge_strerror(int rc) {
    switch (rc) {
    case HA_ERR_OFFLINE: return "Home Assistant not connected";
    case HA_ERR_TIMEOUT: return "Home Assistant did not answer in time";
    case HA_ERR_FAILED: return "Home Assistant could not run the action";
    case HA_ERR_UNKNOWN: return "The entity is no longer exported by Home Assistant";
    default: return NULL;
    }
}

int ha_bridge_http_code(int rc) {
    switch (rc) {
    case HA_ERR_OFFLINE: return 503;
    case HA_ERR_TIMEOUT: return 504;
    case HA_ERR_FAILED: return 502;
    case HA_ERR_UNKNOWN: return 404;
    default: return 0;
    }
}
