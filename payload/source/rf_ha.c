/* Home Assistant entities on the remotes (discussion #351, phase 2). The daemon keeps the catalog
 * the integration exports (ha_bridge.c writes HA_CATALOG_FILE); hub_rf sends it to the remotes
 * that report RF_CAP_HA_ENTITIES as RF_MSG_HA_ENTITY_CHUNK frames: in the config push, and alone
 * when the file changes or a remote reports (VERSION_REPORT) a catalog tag that is not the Hub's.
 * An action picked on a remote (RF_MSG_HA_ACTION) goes to the daemon (POST /api/ha/action) on a
 * short-lived thread, so the RF loop never waits for HTTP, and its answer goes back as
 * RF_MSG_HA_RESULT. The pattern is rf_sleep.c's. */
#define _GNU_SOURCE
#include "rf_ha.h"
#include "rf_spi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define HA_FILE_MAX (64 * 1024)
#define HA_SEND_TRIES 3
#define HA_ACK_MS 300

/* ── Text ── */

/* Latin-1 Supplement and Latin Extended-A letters (U+00C0..U+017F) without their accents */
static char fold_codepoint(unsigned cp) {
    static const char latin1[] = /* U+00C0..U+00FF */
        "AAAAAAACEEEEIIII" "DNOOOOO*OUUUUYTs" "aaaaaaaceeeeiiii" "dnooooo/ouuuuyty";
    static const char ext_a[] = /* U+0100..U+017F */
        "AaAaAaCcCcCcCcDd" "DdEeEeEeEeEeGgGg" "GgGgHhHhIiIiIiIi" "IiJjJjKkkLlLlLlL"
        "lLlNnNnNnnNnOoOo" "OoOoRrRrRrSsSsSs" "SsTtTtTtUuUuUuUu" "UuUuWwYyYZzZzZzs";
    if (cp >= 0xC0 && cp <= 0xFF) return latin1[cp - 0xC0];
    if (cp >= 0x100 && cp <= 0x17F) return ext_a[cp - 0x100];
    if (cp == 0x218) return 'S'; /* S and T with comma below (Romanian) */
    if (cp == 0x219) return 's';
    if (cp == 0x21A) return 'T';
    if (cp == 0x21B) return 't';
    if (cp == 0x2013 || cp == 0x2014) return '-';
    if (cp == 0x2018 || cp == 0x2019) return '\'';
    if (cp == 0x201C || cp == 0x201D) return '"';
    return '?';
}

char *rf_ha_ascii(char *out, size_t out_len, const char *utf8) {
    if (!out || out_len == 0) return out;
    size_t o = 0;
    const unsigned char *s = (const unsigned char *)(utf8 ? utf8 : "");
    while (*s && o + 1 < out_len) {
        unsigned c = *s;
        if (c < 0x80) {
            out[o++] = (c < 0x20 || c == 0x7F) ? ' ' : (char)c;
            s++;
            continue;
        }
        int n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
        unsigned cp = n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
        int k = 1;
        for (; k <= n && (s[k] & 0xC0) == 0x80; k++) cp = (cp << 6) | (s[k] & 0x3F);
        if (n == 0 || k <= n) { /* not a whole sequence: one '?' for the byte */
            out[o++] = '?';
            s++;
            continue;
        }
        out[o++] = fold_codepoint(cp);
        s += n + 1;
    }
    out[o] = '\0';
    return out;
}

/* ── The catalog ── */

static const char *json_str(const cJSON *o, const char *k) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(j) && j->valuestring ? j->valuestring : NULL;
}

uint16_t rf_ha_tag(const rf_ha_catalog_t *c) {
    if (!c || c->count <= 0) return 0;
    uint16_t crc = 0xFFFF;
    /* rf_crc16 over the pieces, chained */
#define TAG_ADD(p, n) do { \
        const uint8_t *b_ = (const uint8_t *)(p); \
        for (size_t i_ = 0; i_ < (size_t)(n); i_++) { \
            crc ^= (uint16_t)b_[i_] << 8; \
            for (int j_ = 0; j_ < 8; j_++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1); \
        } \
    } while (0)
    TAG_ADD(c->dev_id, strnlen(c->dev_id, 4) + 1);
    for (int i = 0; i < c->count; i++) {
        const rf_ha_entity_t *e = &c->e[i];
        TAG_ADD(&e->domain, 1);
        TAG_ADD(e->key, strlen(e->key) + 1);
        TAG_ADD(e->name, strlen(e->name) + 1);
        TAG_ADD(e->area, strlen(e->area) + 1);
    }
#undef TAG_ADD
    return crc ? crc : 1;
}

int rf_ha_catalog_parse(const char *json, rf_ha_catalog_t *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    cJSON *root = json ? cJSON_Parse(json) : NULL;
    if (!root) return 0;
    const char *did = json_str(root, "deviceId");
    if (did && strlen(did) < sizeof(out->dev_id)) snprintf(out->dev_id, sizeof(out->dev_id), "%s", did);
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "entities");
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (out->count >= RF_HA_ENTITIES_MAX) break;
        const char *key = json_str(it, "key");
        uint8_t dom = rf_ha_domain_code(json_str(it, "domain"));
        if (!key || !key[0] || strlen(key) >= RF_HA_KEY_MAX || !dom) continue;
        rf_ha_entity_t *e = &out->e[out->count++];
        snprintf(e->key, sizeof(e->key), "%s", key);
        e->domain = dom;
        const char *name = json_str(it, "name");
        rf_ha_ascii(e->name, sizeof(e->name), name && name[0] ? name : strchr(key, '.') ? strchr(key, '.') + 1 : key);
        rf_ha_ascii(e->area, sizeof(e->area), json_str(it, "area"));
    }
    cJSON_Delete(root);
    out->tag = rf_ha_tag(out);
    return out->count;
}

static char s_path[256] = RF_HA_CATALOG_FILE;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

static int load_path(const char *path, rf_ha_catalog_t *out) {
    FILE *f = fopen(path, "r");
    if (!f) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    char *buf = malloc(HA_FILE_MAX + 1);
    size_t n = buf ? fread(buf, 1, HA_FILE_MAX, f) : 0;
    fclose(f);
    if (!buf) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    buf[n] = '\0';
    int count = rf_ha_catalog_parse(buf, out);
    free(buf);
    return count;
}

int rf_ha_catalog_load(rf_ha_catalog_t *out) {
    char path[sizeof(s_path)];
    pthread_mutex_lock(&s_lock);
    snprintf(path, sizeof(path), "%s", s_path);
    pthread_mutex_unlock(&s_lock);
    return load_path(path, out);
}

/* ── Frames ── */

static int add_field(const rf_ha_catalog_t *c, uint8_t slot, int idx, uint8_t field, const char *text, int always,
                     rf_frame_t *frames, int n, int max) {
    size_t len = strlen(text);
    for (size_t off = 0; (off < len || (always && off == 0)) && n < max; off += RF_HA_TEXT_BYTES) {
        uint8_t p[25] = {0};
        p[0] = (uint8_t)idx;
        p[1] = (uint8_t)c->count;
        p[2] = c->count ? c->e[idx].domain : 0;
        p[3] = field;
        p[4] = (uint8_t)off;
        p[5] = (uint8_t)(c->tag & 0xFF);
        p[6] = (uint8_t)(c->tag >> 8);
        memcpy(&p[7], c->dev_id, strnlen(c->dev_id, 4));
        size_t k = len - off < RF_HA_TEXT_BYTES ? len - off : RF_HA_TEXT_BYTES;
        if (off < len) memcpy(&p[11], text + off, k);
        rf_build_frame(&frames[n++], slot, RF_MSG_HA_ENTITY_CHUNK, ++g_tx_seq, RF_FLAG_ACK_REQ, p, sizeof(p));
        if (always && len == 0) break;
    }
    return n;
}

int rf_ha_build_frames(const rf_ha_catalog_t *c, uint8_t slot, rf_frame_t *frames, int max) {
    if (!c || !frames || max <= 0) return 0;
    int n = 0;
    if (c->count <= 0) {
        rf_ha_catalog_t empty;
        memset(&empty, 0, sizeof(empty));
        memcpy(empty.dev_id, c->dev_id, sizeof(empty.dev_id));
        n = add_field(&empty, slot, 0, RF_HA_FIELD_NAME, "", 1, frames, 0, max);
    } else {
        for (int i = 0; i < c->count && n < max; i++) {
            n = add_field(c, slot, i, RF_HA_FIELD_NAME, c->e[i].name, 1, frames, n, max);
            n = add_field(c, slot, i, RF_HA_FIELD_AREA, c->e[i].area, 0, frames, n, max);
        }
    }
    if (n > 0) frames[n - 1].payload[3] |= RF_HA_LAST;
    return n;
}

/* ── Sending the catalog to the remotes ──
 * s_cur is the file as last read. Each slot's s_has is the tag its remote holds when s_known
 * (from its VERSION_REPORT, or a catalog it acknowledged); a kicked slot whose remote reports
 * RF_CAP_HA_ENTITIES gets the catalog when it does not hold it, or when what it holds is not
 * known (hub_rf just started). A send that is not acknowledged
 * (the remote is asleep) goes again when the remote is heard. */

static rf_ha_catalog_t s_cur;
static int s_loaded;
static struct stat s_file_st;
static int s_file_exists;
static uint16_t s_has[MAX_PAIRED_REMOTES + 1];
static int s_known[MAX_PAIRED_REMOTES + 1];
static int s_kick[MAX_PAIRED_REMOTES + 1];
static int s_inflight[MAX_PAIRED_REMOTES + 1];
static int s_busy[MAX_PAIRED_REMOTES + 1];      /* an action of this slot is with the daemon */

void rf_ha_set_catalog_file(const char *path) {
    pthread_mutex_lock(&s_lock);
    snprintf(s_path, sizeof(s_path), "%s", path && path[0] ? path : RF_HA_CATALOG_FILE);
    memset(&s_cur, 0, sizeof(s_cur));
    memset(&s_file_st, 0, sizeof(s_file_st));
    s_file_exists = 0;
    s_loaded = 0;
    memset(s_has, 0, sizeof(s_has));
    memset(s_known, 0, sizeof(s_known));
    memset(s_kick, 0, sizeof(s_kick));
    memset(s_busy, 0, sizeof(s_busy));
    pthread_mutex_unlock(&s_lock);
}

static int slot_has_cap(int slot) {
    return slot >= 1 && slot <= MAX_PAIRED_REMOTES && g_paired_remotes[slot - 1].active &&
           (g_remote_versions[slot - 1].caps & RF_CAP_HA_ENTITIES);
}

static uint8_t frame_slot(const rf_frame_t *f) {
    uint8_t slot = f->dev_slot & 0x0F;
    return (slot < 1 || slot > MAX_PAIRED_REMOTES) ? 1 : slot;
}

/* Reads the file again when it changed (s_lock held); returns 1 when the catalog changed */
static int refresh_locked(void) {
    struct stat st;
    int exists = stat(s_path, &st) == 0;
    if (s_loaded && exists == s_file_exists &&
        (!exists || (st.st_mtime == s_file_st.st_mtime && st.st_size == s_file_st.st_size && st.st_ino == s_file_st.st_ino)))
        return 0;
    uint16_t before = s_cur.tag;
    char dev_before[sizeof(s_cur.dev_id)];
    memcpy(dev_before, s_cur.dev_id, sizeof(dev_before));
    load_path(s_path, &s_cur);
    s_file_exists = exists;
    if (exists) s_file_st = st;
    int first = !s_loaded;
    s_loaded = 1;
    return first || before != s_cur.tag || memcmp(dev_before, s_cur.dev_id, sizeof(dev_before)) != 0;
}

typedef struct {
    uint8_t slot;
    rf_ha_catalog_t cat;
} catalog_job_t;

static void *catalog_worker(void *arg) {
    catalog_job_t *job = arg;
    rf_frame_t *frames = malloc(sizeof(rf_frame_t) * RF_HA_FRAMES_MAX);
    int n = frames ? rf_ha_build_frames(&job->cat, job->slot, frames, RF_HA_FRAMES_MAX) : 0;
    int ok = n > 0;
    for (int i = 0; i < n && ok; i++) {
        ok = 0;
        for (int attempt = 0; attempt < HA_SEND_TRIES && !ok; attempt++) {
            ok = rf_send_frame_acked(&frames[i], HA_ACK_MS) == 0;
        }
    }
    printf("[*] HA: %d entities (tag 0x%04X) to slot %d: %s\n", job->cat.count, job->cat.tag, job->slot,
           ok ? "acknowledged" : "not acknowledged, again when the remote is heard");
    pthread_mutex_lock(&s_lock);
    if (ok) {
        s_has[job->slot] = job->cat.tag;
        s_known[job->slot] = 1;
    }
    s_inflight[job->slot] = 0;
    pthread_mutex_unlock(&s_lock);
    free(frames);
    free(job);
    return NULL;
}

/* Starts the sends the kicked slots need; s_lock held. A config push carries the catalog itself:
 * the kicks wait for its end. */
static void dispatch_locked(void) {
    if (g_config_push_running) return;
    for (int slot = 1; slot <= MAX_PAIRED_REMOTES; slot++) {
        if (!s_kick[slot] || s_inflight[slot]) continue;
        s_kick[slot] = 0;
        if (!slot_has_cap(slot) || (s_known[slot] && s_has[slot] == s_cur.tag)) continue;
        catalog_job_t *job = malloc(sizeof(*job));
        if (!job) continue;
        job->slot = (uint8_t)slot;
        job->cat = s_cur;
        pthread_t th;
        if (rf_create_thread(&th, 64 * 1024, catalog_worker, job) == 0) {
            s_inflight[slot] = 1;
            pthread_detach(th);
        } else {
            free(job);
        }
    }
}

void rf_ha_poll(void) {
    pthread_mutex_lock(&s_lock);
    if (refresh_locked()) {
        for (int slot = 1; slot <= MAX_PAIRED_REMOTES; slot++) s_kick[slot] = 1;
    }
    dispatch_locked();
    pthread_mutex_unlock(&s_lock);
}

void rf_ha_remote_heard(uint8_t slot) {
    if (slot < 1 || slot > MAX_PAIRED_REMOTES) return;
    pthread_mutex_lock(&s_lock);
    s_kick[slot] = 1;
    dispatch_locked();
    pthread_mutex_unlock(&s_lock);
}

void rf_ha_remote_reported(uint8_t slot, uint16_t tag) {
    if (slot < 1 || slot > MAX_PAIRED_REMOTES) return;
    pthread_mutex_lock(&s_lock);
    refresh_locked();
    s_has[slot] = tag;
    s_known[slot] = 1;
    s_kick[slot] = 1;
    dispatch_locked();
    pthread_mutex_unlock(&s_lock);
}

void rf_ha_push_delivered(uint8_t slot, uint16_t tag) {
    if (slot < 1 || slot > MAX_PAIRED_REMOTES) return;
    pthread_mutex_lock(&s_lock);
    s_has[slot] = tag;
    s_known[slot] = 1;
    s_kick[slot] = 1; /* the file may have changed during the push */
    pthread_mutex_unlock(&s_lock);
}

/* ── Actions ── */

uint8_t rf_ha_result_from_http(int http_status) {
    switch (http_status) {
        case 200: return RF_HA_RES_OK;
        case 503: return RF_HA_RES_OFFLINE;
        case 504: return RF_HA_RES_TIMEOUT;
        case 404: return RF_HA_RES_UNKNOWN;
        case 0: case -1: return RF_HA_RES_TIMEOUT; /* the daemon did not answer */
        default: return RF_HA_RES_FAILED;
    }
}

typedef struct {
    uint8_t slot;
    uint8_t idx;
    uint8_t action;
    uint8_t reqno;
    uint8_t result;          /* answered without the daemon when not RF_HA_RES_OK */
    char key[RF_HA_KEY_MAX];
} action_job_t;

static void send_result(const action_job_t *job, uint8_t result) {
    uint8_t p[25] = {0};
    p[0] = job->idx;
    p[1] = job->action;
    p[2] = result;
    p[3] = job->reqno;
    rf_frame_t f;
    rf_build_frame(&f, job->slot, RF_MSG_HA_RESULT, ++g_tx_seq, RF_FLAG_ACK_REQ, p, 4);
    for (int attempt = 0; attempt < HA_SEND_TRIES; attempt++) {
        if (rf_send_frame_acked(&f, HA_ACK_MS) == 0) return;
    }
    printf("[-] HA: no ACK for the result of request %u from slot %d\n", (unsigned)job->reqno, job->slot);
}

static void *action_worker(void *arg) {
    action_job_t *job = arg;
    uint8_t result = job->result;
    if (result == RF_HA_RES_OK) {
        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "entityId", job->key);
        cJSON_AddStringToObject(body, "action", rf_ha_action_id(job->action));
        char *txt = body ? cJSON_PrintUnformatted(body) : NULL;
        cJSON_Delete(body);
        char resp[256] = {0};
        int st = txt ? http_request_local(DAEMON_PORT, "POST", "/api/ha/action", txt, resp, sizeof(resp), 3000) : 500;
        free(txt);
        result = rf_ha_result_from_http(st);
        printf("[*] HA action from slot %d: %s %s -> HTTP %d, result %u\n", job->slot, job->key,
               rf_ha_action_id(job->action), st, (unsigned)result);
        pthread_mutex_lock(&s_lock);
        s_busy[job->slot] = 0;
        pthread_mutex_unlock(&s_lock);
    }
    send_result(job, result);
    free(job);
    return NULL;
}

void rf_ha_action(const rf_frame_t *f) {
    action_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->slot = frame_slot(f);
    job->idx = f->payload[0];
    job->action = f->payload[1];
    uint16_t tag = (uint16_t)(f->payload[2] | (f->payload[3] << 8));
    int repeat = (f->payload[4] & RF_HA_REPEAT) != 0;
    job->reqno = f->payload[5];

    pthread_mutex_lock(&s_lock);
    refresh_locked();
    if (tag != s_cur.tag || job->idx >= s_cur.count) {
        job->result = RF_HA_RES_STALE;
        s_known[job->slot] = 1;
        s_has[job->slot] = tag;
        s_kick[job->slot] = 1;
    } else {
        const rf_ha_entity_t *e = &s_cur.e[job->idx];
        const uint8_t *acts = NULL;
        int n = rf_ha_domain_actions(e->domain, &acts);
        int known = 0;
        for (int i = 0; i < n; i++) known |= acts[i] == job->action;
        if (!known || (repeat && !rf_ha_action_repeats(job->action))) {
            job->result = RF_HA_RES_UNKNOWN;
        } else if (s_busy[job->slot]) {
            job->result = RF_HA_RES_BUSY;
        } else {
            snprintf(job->key, sizeof(job->key), "%s", e->key);
            s_busy[job->slot] = 1;
        }
    }
    pthread_mutex_unlock(&s_lock);

    if (repeat && job->result == RF_HA_RES_BUSY) { /* a held Dim: the next one comes soon */
        free(job);
        return;
    }
    if (job->result != RF_HA_RES_OK) {
        printf("[-] HA action from slot %d refused: entity %u, action %u, tag 0x%04X: result %u\n", job->slot,
               (unsigned)job->idx, (unsigned)job->action, tag, (unsigned)job->result);
    }
    pthread_t th;
    if (rf_create_thread(&th, 64 * 1024, action_worker, job) == 0) {
        pthread_detach(th);
    } else {
        if (job->result == RF_HA_RES_OK) {
            pthread_mutex_lock(&s_lock);
            s_busy[job->slot] = 0;
            pthread_mutex_unlock(&s_lock);
        }
        free(job);
    }
    pthread_mutex_lock(&s_lock);
    dispatch_locked(); /* a stale catalog goes again */
    pthread_mutex_unlock(&s_lock);
}
