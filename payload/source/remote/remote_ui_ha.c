/* Home Assistant entities on the remote (discussion #351, phase 2; rf_proto.h RF_MSG_HA_*).
 *
 * The Hub sends the entities the Home Assistant integration exports (RF_MSG_HA_ENTITY_CHUNK) and
 * names its "HomeAssistant" device; opening that device in the device browser (or from an
 * activity card) shows these screens instead of its command list: the domains that have entities
 * (Lights, Switches, Covers...), a domain's entities, and an entity's actions laid out for its
 * domain (a light: a large Toggle, On and Off, Dim - and Dim +). An action goes to the Hub
 * (RF_MSG_HA_ACTION), which runs it through Home Assistant and answers (RF_MSG_HA_RESULT); the
 * answer shows as a line under the title. Dim, Speed and Volume repeat while held; the others are
 * sent once. The screen covers the content area until it closes: the back button at the left of
 * the title, a swipe to the right, Back or Exit go one level up, and from the top close it.
 *
 * The catalog is kept in RAM and in HA_ENTITIES_FILE (the remote reports its tag to the Hub in
 * every VERSION_REPORT, so the Hub sends it only when it changed). */
#include "remote_ui.h"
#include "remote_fb.h"
#include "remote_rf.h"
#include "remote_config.h"
#include "remote_input.h"
#include "remote_ui_scroll.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define HA_ENTITIES_FILE "/data/ha_entities.json"

#define HA_RESULT_WAIT_MS  4000  /* no answer by then: the Hub is silent */
#define HA_RESULT_SHOW_MS  2500  /* a result line stays this long */
#define HA_HOLD_START_MS   450   /* a held repeating action starts repeating after this */
#define HA_HOLD_REPEAT_MS  350   /* and is sent again this often */

/* ── The catalog ── */

typedef struct {
    uint8_t domain;               /* RF_HA_DOM_* */
    char name[RF_NAME_SIZE];
    char area[RF_HA_AREA_SIZE];
} remote_ha_entity_t;

static pthread_mutex_t s_ha_lock = PTHREAD_MUTEX_INITIALIZER;
static remote_ha_entity_t s_ent[RF_HA_ENTITIES_MAX];
static int s_count;
static uint16_t s_tag;
static char s_dev_id[5];          /* the Home Assistant device's id, as in g_rf_devices[].id */

/* ── The screen ── */

typedef enum { HA_CLOSED = 0, HA_DOMAINS, HA_ENTITIES, HA_ACTIONS } ha_level_t;

static struct {
    ha_level_t level;
    int dev;                      /* the Home Assistant device, an index into g_rf_devices */
    bool single_domain;           /* the catalog has one domain: no domain list */
    uint8_t domain;               /* the domain shown (HA_ENTITIES, HA_ACTIONS) */
    int entity;                   /* the entity shown (HA_ACTIONS), an index into s_ent */
    int sel;                      /* the selected row or action button */
    int top;                      /* the first row shown (lists) */
    /* the last action sent and its answer */
    uint8_t reqno;
    bool waiting;
    uint64_t sent_ms;
    uint8_t result;               /* RF_HA_RES_*, valid when result_ms */
    uint64_t result_ms;
    /* a held repeating action: a key (code) or a touch on its button */
    int hold_key;
    bool hold_touch;
    uint8_t hold_action;
    int hold_x, hold_y, hold_w, hold_h; /* the held button: a finger that leaves it stops the repeats */
    uint64_t hold_next_ms;
    bool hold_repeated;           /* a touch hold sent repeats: its release sends nothing more */
} s_ui;

static const char *ascii_text(char *dst, size_t n, const uint8_t *src, size_t len) {
    size_t k = 0;
    for (; k < len && k + 1 < n && src[k]; k++) {
        dst[k] = (src[k] < 0x20 || src[k] > 0x7E) ? ' ' : (char)src[k];
    }
    dst[k] = '\0';
    return dst;
}

/* Writes the catalog file (s_ha_lock held) */
static void save_locked(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddNumberToObject(root, "tag", s_tag);
    cJSON_AddStringToObject(root, "deviceId", s_dev_id);
    cJSON *arr = cJSON_AddArrayToObject(root, "entities");
    for (int i = 0; i < s_count; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "domain", s_ent[i].domain);
        cJSON_AddStringToObject(e, "name", s_ent[i].name);
        if (s_ent[i].area[0]) cJSON_AddStringToObject(e, "area", s_ent[i].area);
        cJSON_AddItemToArray(arr, e);
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) return;
    char path[256], tmp[272];
    remote_fs_path(HA_ENTITIES_FILE, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    bool ok = f && fwrite(txt, 1, strlen(txt), f) == strlen(txt);
    if (f) {
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    if (ok && rename(tmp, path) == 0) {
        printf("[*] HA: %d entities saved (tag 0x%04X)\n", s_count, s_tag);
    } else {
        unlink(tmp);
        printf("[-] HA: %s could not be written\n", path);
    }
    free(txt);
}

void remote_ha_load(void) {
    char path[256];
    FILE *f = fopen(remote_fs_path(HA_ENTITIES_FILE, path, sizeof(path)), "r");
    char *buf = NULL;
    size_t n = 0;
    if (f) {
        buf = malloc(32 * 1024 + 1);
        if (buf) n = fread(buf, 1, 32 * 1024, f);
        fclose(f);
    }
    cJSON *root = NULL;
    if (buf) {
        buf[n] = '\0';
        root = cJSON_Parse(buf);
        free(buf);
    }
    pthread_mutex_lock(&s_ha_lock);
    memset(s_ent, 0, sizeof(s_ent));
    s_count = 0;
    s_tag = 0;
    s_dev_id[0] = '\0';
    if (root) {
        const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "tag");
        const cJSON *jd = cJSON_GetObjectItemCaseSensitive(root, "deviceId");
        if (cJSON_IsNumber(jt)) s_tag = (uint16_t)jt->valueint;
        if (cJSON_IsString(jd)) copy_str(s_dev_id, sizeof(s_dev_id), jd->valuestring);
        const cJSON *e = NULL;
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(root, "entities")) {
            if (s_count >= RF_HA_ENTITIES_MAX) break;
            const cJSON *jdom = cJSON_GetObjectItemCaseSensitive(e, "domain");
            const cJSON *jn = cJSON_GetObjectItemCaseSensitive(e, "name");
            const cJSON *ja = cJSON_GetObjectItemCaseSensitive(e, "area");
            remote_ha_entity_t *x = &s_ent[s_count++];
            x->domain = cJSON_IsNumber(jdom) ? (uint8_t)jdom->valueint : 0;
            copy_str(x->name, sizeof(x->name), cJSON_IsString(jn) ? jn->valuestring : "");
            copy_str(x->area, sizeof(x->area), cJSON_IsString(ja) ? ja->valuestring : "");
        }
    }
    if (s_count == 0) s_tag = 0;
    pthread_mutex_unlock(&s_ha_lock);
    cJSON_Delete(root);
}

uint16_t remote_ha_tag(void) {
    pthread_mutex_lock(&s_ha_lock);
    uint16_t t = s_tag;
    pthread_mutex_unlock(&s_ha_lock);
    return t;
}

int remote_ha_count(void) {
    pthread_mutex_lock(&s_ha_lock);
    int n = s_count;
    pthread_mutex_unlock(&s_ha_lock);
    return n;
}

bool remote_ha_is_device(int dev) {
    if (dev < 0 || dev >= g_rf_device_count) return false;
    pthread_mutex_lock(&s_ha_lock);
    bool yes = s_count > 0 && s_dev_id[0] && strncmp(g_rf_devices[dev].id, s_dev_id, 4) == 0;
    pthread_mutex_unlock(&s_ha_lock);
    return yes;
}

static void validate_ui_locked(void);

/* RF_MSG_HA_ENTITY_CHUNK, on the RF thread (rf_proto.h has the layout) */
void remote_ha_on_chunk(const rf_frame_t *f) {
    const uint8_t *p = f->payload;
    uint8_t idx = p[0], count = p[1], field = p[3] & 0x03, off = p[4];
    bool last = (p[3] & RF_HA_LAST) != 0;
    if (count > RF_HA_ENTITIES_MAX) count = RF_HA_ENTITIES_MAX;
    pthread_mutex_lock(&s_ha_lock);
    if (idx == 0 && field == RF_HA_FIELD_NAME && off == 0) { /* a new catalog */
        memset(s_ent, 0, sizeof(s_ent));
        s_count = count;
        s_tag = (uint16_t)(p[5] | (p[6] << 8));
        ascii_text(s_dev_id, sizeof(s_dev_id), &p[7], 4);
    }
    if (idx < s_count && idx < RF_HA_ENTITIES_MAX) {
        remote_ha_entity_t *e = &s_ent[idx];
        e->domain = p[2];
        char *dst = field == RF_HA_FIELD_AREA ? e->area : e->name;
        size_t size = field == RF_HA_FIELD_AREA ? sizeof(e->area) : sizeof(e->name);
        size_t len = strlen(dst);
        if (off > len) off = (uint8_t)len; /* never leave a gap if an earlier part was lost */
        if (off < size - 1) {
            char piece[RF_HA_TEXT_BYTES + 1];
            ascii_text(piece, sizeof(piece), &p[11], RF_HA_TEXT_BYTES);
            size_t n = strlen(piece);
            if (n > size - 1 - off) n = size - 1 - off;
            memcpy(dst + off, piece, n);
            dst[off + n] = '\0';
        }
    }
    if (s_count == 0) s_tag = 0;
    if (last) {
        printf("[*] HA: catalog of %d entities from the Hub (tag 0x%04X, device %s)\n", s_count, s_tag, s_dev_id);
        save_locked();
        validate_ui_locked();
    }
    pthread_mutex_unlock(&s_ha_lock);
    /* a config push's stall timer counts only its own chunks: keep it from timing out */
    pthread_mutex_lock(&g_sync_lock);
    if (g_is_syncing_config) g_sync_last_packet_ms = get_monotonic_ms();
    pthread_mutex_unlock(&g_sync_lock);
    g_screen_dirty = true;
}

/* ── Labels ── */

static remote_str_id_t domain_str(uint8_t dom) {
    switch (dom) {
        case RF_HA_DOM_LIGHT: return STR_HA_DOM_LIGHT;
        case RF_HA_DOM_SWITCH: return STR_HA_DOM_SWITCH;
        case RF_HA_DOM_INPUT_BOOLEAN: return STR_HA_DOM_INPUT_BOOLEAN;
        case RF_HA_DOM_COVER: return STR_HA_DOM_COVER;
        case RF_HA_DOM_FAN: return STR_HA_DOM_FAN;
        case RF_HA_DOM_SCENE: return STR_HA_DOM_SCENE;
        case RF_HA_DOM_SCRIPT: return STR_HA_DOM_SCRIPT;
        case RF_HA_DOM_BUTTON: return STR_HA_DOM_BUTTON;
        case RF_HA_DOM_MEDIA_PLAYER: return STR_HA_DOM_MEDIA_PLAYER;
        default: return STR_HA_DOM_LOCK;
    }
}

static remote_str_id_t action_str(uint8_t act) {
    switch (act) {
        case RF_HA_ACT_TOGGLE: return STR_HA_ACT_TOGGLE;
        case RF_HA_ACT_TURN_ON: return STR_HA_ACT_ON;
        case RF_HA_ACT_TURN_OFF: return STR_HA_ACT_OFF;
        case RF_HA_ACT_BRIGHTNESS_UP: return STR_HA_ACT_DIM_UP;
        case RF_HA_ACT_BRIGHTNESS_DOWN: return STR_HA_ACT_DIM_DOWN;
        case RF_HA_ACT_OPEN: return STR_HA_ACT_OPEN;
        case RF_HA_ACT_STOP: return STR_HA_ACT_STOP;
        case RF_HA_ACT_CLOSE: return STR_HA_ACT_CLOSE;
        case RF_HA_ACT_SPEED_UP: return STR_HA_ACT_SPEED_UP;
        case RF_HA_ACT_SPEED_DOWN: return STR_HA_ACT_SPEED_DOWN;
        case RF_HA_ACT_RUN: return STR_HA_ACT_RUN;
        case RF_HA_ACT_PLAY_PAUSE: return STR_HA_ACT_PLAY_PAUSE;
        case RF_HA_ACT_VOLUME_UP: return STR_HA_ACT_VOL_UP;
        case RF_HA_ACT_VOLUME_DOWN: return STR_HA_ACT_VOL_DOWN;
        case RF_HA_ACT_MUTE: return STR_HA_ACT_MUTE;
        case RF_HA_ACT_LOCK: return STR_HA_ACT_LOCK;
        default: return STR_HA_ACT_UNLOCK;
    }
}

/* The icon keyword of a domain's rows, for resolve_button_icon(); NULL: none */
static const char *domain_icon(uint8_t dom) {
    switch (dom) {
        case RF_HA_DOM_LIGHT: return "light";
        case RF_HA_DOM_SWITCH: case RF_HA_DOM_INPUT_BOOLEAN: return "plug";
        case RF_HA_DOM_COVER: return "blind";
        case RF_HA_DOM_MEDIA_PLAYER: return "play";
        default: return NULL;
    }
}

/* ── The action page layout ──
 * Rows of one or two buttons; a "big" row is taller (the action used most). */
#define HA_MAX_ROWS 4
#define HA_MAX_CELLS 8
typedef struct {
    uint8_t act[2];   /* the second 0: one button across the width */
    bool big;
} ha_row_t;

static int action_layout(uint8_t dom, ha_row_t *rows) {
    int n = 0;
#define ROW(a, b, big_) do { rows[n].act[0] = (a); rows[n].act[1] = (b); rows[n].big = (big_); n++; } while (0)
    switch (dom) {
        case RF_HA_DOM_LIGHT:
            ROW(RF_HA_ACT_TOGGLE, 0, true);
            ROW(RF_HA_ACT_TURN_ON, RF_HA_ACT_TURN_OFF, false);
            ROW(RF_HA_ACT_BRIGHTNESS_DOWN, RF_HA_ACT_BRIGHTNESS_UP, false);
            break;
        case RF_HA_DOM_SWITCH: case RF_HA_DOM_INPUT_BOOLEAN:
            ROW(RF_HA_ACT_TOGGLE, 0, true);
            ROW(RF_HA_ACT_TURN_ON, RF_HA_ACT_TURN_OFF, false);
            break;
        case RF_HA_DOM_FAN:
            ROW(RF_HA_ACT_TOGGLE, 0, true);
            ROW(RF_HA_ACT_TURN_ON, RF_HA_ACT_TURN_OFF, false);
            ROW(RF_HA_ACT_SPEED_DOWN, RF_HA_ACT_SPEED_UP, false);
            break;
        case RF_HA_DOM_COVER: /* a column, top to bottom as the cover moves */
            ROW(RF_HA_ACT_OPEN, 0, false);
            ROW(RF_HA_ACT_STOP, 0, false);
            ROW(RF_HA_ACT_CLOSE, 0, false);
            break;
        case RF_HA_DOM_MEDIA_PLAYER:
            ROW(RF_HA_ACT_PLAY_PAUSE, 0, true);
            ROW(RF_HA_ACT_VOLUME_DOWN, RF_HA_ACT_VOLUME_UP, false);
            ROW(RF_HA_ACT_MUTE, 0, false);
            ROW(RF_HA_ACT_TURN_ON, RF_HA_ACT_TURN_OFF, false);
            break;
        case RF_HA_DOM_LOCK:
            ROW(RF_HA_ACT_LOCK, RF_HA_ACT_UNLOCK, true);
            break;
        default: /* scene, script, button */
            ROW(RF_HA_ACT_RUN, 0, true);
            break;
    }
#undef ROW
    return n;
}

/* Geometry, shared by drawing and touch */
#define HA_BACK_X       8
#define HA_BACK_W       30
#define HA_TITLE_ROW_H  34
#define HA_STATUS_Y     (UI_CONTENT_Y + 36)
#define HA_LIST_Y       (UI_CONTENT_Y + 60)
#define HA_LIST_ROWS    ((FB_HEIGHT - HA_LIST_Y) / LIST_ROW_PITCH)
#define HA_BTN_Y        (UI_CONTENT_Y + 62)
#define HA_BTN_H        42
#define HA_BTN_BIG_H    58
#define HA_BTN_GAP      8
#define HA_BTN_X        12
#define HA_BTN_W        (FB_WIDTH - 2 * HA_BTN_X)
#define HA_HALF_W       ((HA_BTN_W - HA_BTN_GAP) / 2)

typedef struct {
    int x, y, w, h;
    uint8_t act;
    int row;
} ha_cell_t;

static int action_cells(uint8_t dom, ha_cell_t *cells) {
    ha_row_t rows[HA_MAX_ROWS];
    int nr = action_layout(dom, rows), n = 0, y = HA_BTN_Y;
    for (int r = 0; r < nr; r++) {
        int h = rows[r].big ? HA_BTN_BIG_H : HA_BTN_H;
        int two = rows[r].act[1] != 0;
        for (int c = 0; c <= two; c++) {
            cells[n].x = HA_BTN_X + c * (HA_HALF_W + HA_BTN_GAP);
            cells[n].y = y;
            cells[n].w = two ? HA_HALF_W : HA_BTN_W;
            cells[n].h = h;
            cells[n].act = rows[r].act[c];
            cells[n].row = r;
            n++;
        }
        y += h + HA_BTN_GAP;
    }
    return n;
}

/* ── Lists (s_ha_lock held) ── */

/* The domains that have entities, in code order; returns how many */
static int domains_locked(uint8_t *out) {
    int n = 0;
    for (uint8_t d = 1; d <= RF_HA_DOM_COUNT; d++) {
        for (int i = 0; i < s_count; i++) {
            if (s_ent[i].domain == d) { out[n++] = d; break; }
        }
    }
    return n;
}

static int domain_entity_count_locked(uint8_t dom) {
    int n = 0;
    for (int i = 0; i < s_count; i++) n += s_ent[i].domain == dom;
    return n;
}

/* The entity on row r of the domain's list, -1 when none */
static int domain_entity_locked(uint8_t dom, int r) {
    for (int i = 0; i < s_count; i++) {
        if (s_ent[i].domain == dom && r-- == 0) return i;
    }
    return -1;
}

static int rows_locked(void) {
    uint8_t doms[RF_HA_DOM_COUNT];
    if (s_ui.level == HA_DOMAINS) return domains_locked(doms);
    if (s_ui.level == HA_ENTITIES) return domain_entity_count_locked(s_ui.domain);
    ha_cell_t cells[HA_MAX_CELLS];
    return action_cells(s_ui.domain, cells);
}

static void keep_visible_locked(void) {
    if (s_ui.level == HA_ACTIONS) return;
    if (s_ui.sel < s_ui.top) s_ui.top = s_ui.sel;
    if (s_ui.sel >= s_ui.top + HA_LIST_ROWS) s_ui.top = s_ui.sel - HA_LIST_ROWS + 1;
    int max_top = rows_locked() - HA_LIST_ROWS;
    if (s_ui.top > max_top) s_ui.top = max_top;
    if (s_ui.top < 0) s_ui.top = 0;
}

static void set_level_locked(ha_level_t level, int sel) {
    s_ui.level = level;
    s_ui.sel = sel;
    s_ui.top = 0;
    s_ui.hold_key = 0;
    s_ui.hold_touch = false;
    keep_visible_locked();
    g_screen_dirty = true;
}

/* The first level: the domain list, or the entities of the only domain */
static void open_top_locked(void) {
    uint8_t doms[RF_HA_DOM_COUNT];
    int nd = domains_locked(doms);
    s_ui.single_domain = nd == 1;
    if (nd == 1) {
        s_ui.domain = doms[0];
        set_level_locked(HA_ENTITIES, 0);
    } else {
        set_level_locked(HA_DOMAINS, 0);
    }
}

/* A new catalog while the screen shows: back to its first level, closed when it is empty */
static void validate_ui_locked(void) {
    if (s_ui.level == HA_CLOSED) return;
    if (s_count == 0) {
        s_ui.level = HA_CLOSED;
    } else {
        open_top_locked();
    }
    g_screen_dirty = true;
}

/* ── Open, close, back ── */

bool ui_ha_active(void) {
    pthread_mutex_lock(&s_ha_lock);
    bool a = s_ui.level != HA_CLOSED;
    pthread_mutex_unlock(&s_ha_lock);
    return a;
}

bool ui_ha_open(int dev) {
    if (!remote_ha_is_device(dev)) return false;
    pthread_mutex_lock(&s_ha_lock);
    uint8_t reqno = s_ui.reqno;
    memset(&s_ui, 0, sizeof(s_ui));
    s_ui.reqno = reqno;
    s_ui.dev = dev;
    open_top_locked();
    pthread_mutex_unlock(&s_ha_lock);
    return true;
}

void ui_ha_close(void) {
    pthread_mutex_lock(&s_ha_lock);
    if (s_ui.level != HA_CLOSED) g_screen_dirty = true;
    s_ui.level = HA_CLOSED;
    s_ui.hold_key = 0;
    s_ui.hold_touch = false;
    pthread_mutex_unlock(&s_ha_lock);
}

/* One level up; from the first level the screen closes */
static void back_locked(void) {
    if (s_ui.level == HA_ACTIONS) {
        int row = 0;
        for (int i = 0; i < s_ui.entity; i++) row += s_ent[i].domain == s_ui.domain;
        s_ui.waiting = false;
        s_ui.result_ms = 0;
        set_level_locked(HA_ENTITIES, row);
    } else if (s_ui.level == HA_ENTITIES && !s_ui.single_domain) {
        uint8_t doms[RF_HA_DOM_COUNT];
        int nd = domains_locked(doms), row = 0;
        for (int i = 0; i < nd; i++) if (doms[i] == s_ui.domain) row = i;
        set_level_locked(HA_DOMAINS, row);
    } else {
        s_ui.level = HA_CLOSED;
        g_screen_dirty = true;
    }
}

void ui_ha_back(void) {
    pthread_mutex_lock(&s_ha_lock);
    back_locked();
    pthread_mutex_unlock(&s_ha_lock);
}

/* ── Sending ── */

static void send_locked(uint8_t act, bool repeat) {
    if (s_ui.entity < 0 || s_ui.entity >= s_count) return;
    if (!repeat) s_ui.reqno = (uint8_t)(s_ui.reqno + 1);
    rf_send_ha_action((uint8_t)s_ui.entity, act, s_tag, repeat ? RF_HA_REPEAT : 0, s_ui.reqno);
    s_ui.waiting = true;
    s_ui.sent_ms = get_monotonic_ms();
    if (!repeat) s_ui.result_ms = 0;
    g_screen_dirty = true;
}

/* Activates the selected row or button (OK, or a tap) */
static void activate_locked(int sel) {
    if (s_ui.level == HA_DOMAINS) {
        uint8_t doms[RF_HA_DOM_COUNT];
        int nd = domains_locked(doms);
        if (sel < 0 || sel >= nd) return;
        s_ui.domain = doms[sel];
        set_level_locked(HA_ENTITIES, 0);
    } else if (s_ui.level == HA_ENTITIES) {
        int e = domain_entity_locked(s_ui.domain, sel);
        if (e < 0) return;
        s_ui.entity = e;
        s_ui.waiting = false;
        s_ui.result_ms = 0;
        set_level_locked(HA_ACTIONS, 0);
    } else if (s_ui.level == HA_ACTIONS) {
        ha_cell_t cells[HA_MAX_CELLS];
        int n = action_cells(s_ui.domain, cells);
        if (sel < 0 || sel >= n) return;
        s_ui.sel = sel;
        send_locked(cells[sel].act, false);
    }
}

/* RF_MSG_HA_RESULT, on the RF thread */
void ui_ha_on_result(const rf_frame_t *f) {
    pthread_mutex_lock(&s_ha_lock);
    if (f->payload[3] == s_ui.reqno && (s_ui.waiting || s_ui.result_ms)) {
        s_ui.waiting = false;
        s_ui.result = f->payload[2];
        s_ui.result_ms = get_monotonic_ms();
        g_screen_dirty = true;
    }
    pthread_mutex_unlock(&s_ha_lock);
}

/* Main loop: the Hub not answering, results fading, held actions repeating */
void ui_ha_tick(uint64_t now) {
    pthread_mutex_lock(&s_ha_lock);
    if (s_ui.level != HA_CLOSED) {
        if (s_ui.waiting && ms_since(now, s_ui.sent_ms) >= HA_RESULT_WAIT_MS) {
            s_ui.waiting = false;
            s_ui.result = 0xFF; /* the Hub is silent */
            s_ui.result_ms = now;
            g_screen_dirty = true;
        }
        if (!s_ui.waiting && s_ui.result_ms && ms_since(now, s_ui.result_ms) >= HA_RESULT_SHOW_MS) {
            s_ui.result_ms = 0;
            g_screen_dirty = true;
        }
        bool held = s_ui.hold_key ? remote_hard_key_down(s_ui.hold_key)
                                  : s_ui.hold_touch && g_touch_is_down && g_touch_cur_x >= s_ui.hold_x &&
                                    g_touch_cur_x < s_ui.hold_x + s_ui.hold_w && g_touch_cur_y >= s_ui.hold_y &&
                                    g_touch_cur_y < s_ui.hold_y + s_ui.hold_h;
        if ((s_ui.hold_key || s_ui.hold_touch) && !held) {
            s_ui.hold_key = 0;
            s_ui.hold_touch = false;
        } else if (held && s_ui.level == HA_ACTIONS && now >= s_ui.hold_next_ms) {
            send_locked(s_ui.hold_action, true);
            s_ui.hold_repeated = true;
            s_ui.hold_next_ms = now + HA_HOLD_REPEAT_MS;
        }
        /* a finger resting on a repeating button starts the hold (the tap comes at the release) */
        if (!s_ui.hold_key && !s_ui.hold_touch && g_touch_is_down && !g_touch_need_down_latch &&
            s_ui.level == HA_ACTIONS && ms_since(now, g_touch_down_ms) >= HA_HOLD_START_MS) {
            ha_cell_t cells[HA_MAX_CELLS];
            int n = action_cells(s_ui.domain, cells);
            for (int i = 0; i < n; i++) {
                const ha_cell_t *c = &cells[i];
                if (g_touch_down_x >= c->x && g_touch_down_x < c->x + c->w && g_touch_down_y >= c->y &&
                    g_touch_down_y < c->y + c->h && rf_ha_action_repeats(c->act) && !s_ui.hold_repeated) {
                    s_ui.sel = i;
                    s_ui.hold_touch = true;
                    s_ui.hold_action = c->act;
                    s_ui.hold_x = c->x;
                    s_ui.hold_y = c->y;
                    s_ui.hold_w = c->w;
                    s_ui.hold_h = c->h;
                    s_ui.reqno = (uint8_t)(s_ui.reqno + 1);
                    send_locked(c->act, true);
                    s_ui.hold_repeated = true;
                    s_ui.hold_next_ms = now + HA_HOLD_REPEAT_MS;
                    break;
                }
            }
        }
    }
    pthread_mutex_unlock(&s_ha_lock);
}

/* ── Drawing ── */

/* The Home Assistant device's name, as the user named it on the Hub */
static const char *device_title(void) {
    if (s_ui.dev >= 0 && s_ui.dev < g_rf_device_count && g_rf_devices[s_ui.dev].name[0]) return g_rf_devices[s_ui.dev].name;
    return tr(STR_HA_TITLE);
}

static void draw_back_and_title(const char *title) {
    int y = UI_CONTENT_Y;
    int by = y + 2, bh = 30, cx = HA_BACK_X + HA_BACK_W / 2 - 3, cy = by + bh / 2;
    fb_fill_rect(HA_BACK_X, by, HA_BACK_W, bh, RGB_CARD);
    fb_draw_rect(HA_BACK_X, by, HA_BACK_W, bh, RGB_CARD_BORDER);
    for (int k = -7; k <= 7; k++) fb_fill_rect(cx - 3 + (k < 0 ? -k : k) * 6 / 7, cy + k, 3, 1, RGB_WHITE);
    char fit[RF_NAME_SIZE + 8];
    int tx = HA_BACK_X + HA_BACK_W + 10;
    fb_draw_text_aa(tx, y + 8, fb_fit_text_aa(fit, sizeof(fit), title, &g_font_title, FB_WIDTH - tx - 8), RGB_WHITE, &g_font_title);
}

static void draw_status_line(const char *text, uint16_t color) {
    char fit[64];
    fb_draw_text_aa(12, HA_STATUS_Y, fb_fit_text_aa(fit, sizeof(fit), text, &g_font_main, FB_WIDTH - 24), color, &g_font_main);
}

static void draw_row(int y, const char *label, const char *right, const char *icon, bool sel, bool more) {
    fb_fill_rect(8, y, FB_WIDTH - 16, LIST_ROW_H, sel ? RGB_CARD_SEL : RGB_CARD);
    fb_draw_rect(8, y, FB_WIDTH - 16, LIST_ROW_H, sel ? RGB_TEAL : g_theme.pal.outline);
    int text_x = 16;
    char path[128];
    if (icon && resolve_button_icon(NULL, icon, path, sizeof(path)) && blit_png_file(14, y + (LIST_ROW_H - 22) / 2, 22, 22, path)) {
        text_x = 42;
    }
    /* The area at the right, muted, only where the whole label still fits */
    int right_w = 0;
    char rfit[RF_HA_AREA_SIZE];
    int room = FB_WIDTH - (more ? 30 : 16) - text_x;
    if (right && right[0]) {
        fb_fit_text_aa(rfit, sizeof(rfit), right, &g_font_main, 72);
        right_w = fb_text_width_aa(rfit, &g_font_main) + 8;
        if (fb_text_width_aa(label, &g_font_main) + right_w > room) right_w = 0;
    }
    int end = FB_WIDTH - (more ? 30 : 16) - right_w;
    char fit[RF_NAME_SIZE];
    fb_draw_text_aa(text_x, y + 9, fb_fit_text_aa(fit, sizeof(fit), label, &g_font_main, end - text_x), sel ? RGB_WHITE : RGB_CYAN, &g_font_main);
    if (right_w) fb_draw_text_aa(end + 4, y + 9, rfit, RGB_TEXT_MUTED, &g_font_main);
    if (more) fb_draw_text_aa(FB_WIDTH - 24, y + 8, ">", sel ? RGB_CYAN : RGB_TEXT_MUTED, &g_font_title);
}

static void draw_button(const ha_cell_t *c, bool sel, bool busy) {
    fb_fill_rect(c->x, c->y, c->w, c->h, sel ? RGB_CARD_SEL : RGB_CARD);
    fb_draw_rect(c->x, c->y, c->w, c->h, sel ? RGB_TEAL : RGB_CARD_BORDER);
    if (sel && busy) fb_draw_rect(c->x + 1, c->y + 1, c->w - 2, c->h - 2, RGB_TEAL);
    const font_aa_t *font = &g_font_title;
    char fit[32];
    fb_fit_text_aa(fit, sizeof(fit), tr(action_str(c->act)), font, c->w - 10);
    int tw = fb_text_width_aa(fit, font);
    fb_draw_text_aa(c->x + (c->w - tw) / 2, c->y + (c->h - 18) / 2, fit, sel ? RGB_WHITE : RGB_CYAN, font);
}

static void result_text(uint8_t result, const char **text, uint16_t *color) {
    *color = RGB_RED;
    switch (result) {
        case RF_HA_RES_OK: *text = tr(STR_HA_DONE); *color = RGB_GREEN; break;
        case RF_HA_RES_OFFLINE: *text = tr(STR_HA_OFFLINE); break;
        case RF_HA_RES_TIMEOUT: *text = tr(STR_HA_TIMEOUT); break;
        case RF_HA_RES_UNKNOWN: *text = tr(STR_HA_UNKNOWN); break;
        case RF_HA_RES_STALE: *text = tr(STR_HA_STALE); *color = RGB_YELLOW; break;
        case RF_HA_RES_BUSY: *text = tr(STR_HA_BUSY); *color = RGB_YELLOW; break;
        case 0xFF: *text = tr(STR_LINK_HUB_SILENT); break;
        default: *text = tr(STR_HA_FAILED); break;
    }
}

void render_ha(void) {
    pthread_mutex_lock(&s_ha_lock);
    if (s_ui.level == HA_CLOSED) {
        pthread_mutex_unlock(&s_ha_lock);
        return;
    }
    int y0 = UI_CONTENT_Y;
    fb_fill_rect(0, y0 - 3, FB_WIDTH, FB_HEIGHT - y0 + 3, RGB_BG);
    char line[64];
    if (s_ui.level == HA_DOMAINS) {
        draw_back_and_title(device_title());
        uint8_t doms[RF_HA_DOM_COUNT];
        int nd = domains_locked(doms);
        fb_fill_rect(12, HA_LIST_Y - 6, FB_WIDTH - 24, 1, RGB_DIVIDER);
        for (int r = s_ui.top; r < nd && r < s_ui.top + HA_LIST_ROWS; r++) {
            snprintf(line, sizeof(line), "%d", domain_entity_count_locked(doms[r]));
            draw_row(HA_LIST_Y + (r - s_ui.top) * LIST_ROW_PITCH, tr(domain_str(doms[r])), line, domain_icon(doms[r]),
                     r == s_ui.sel, true);
        }
    } else if (s_ui.level == HA_ENTITIES) {
        draw_back_and_title(tr(domain_str(s_ui.domain)));
        draw_status_line(device_title(), RGB_TEXT_MUTED);
        fb_fill_rect(12, HA_LIST_Y - 6, FB_WIDTH - 24, 1, RGB_DIVIDER);
        int n = domain_entity_count_locked(s_ui.domain);
        for (int r = s_ui.top; r < n && r < s_ui.top + HA_LIST_ROWS; r++) {
            int e = domain_entity_locked(s_ui.domain, r);
            draw_row(HA_LIST_Y + (r - s_ui.top) * LIST_ROW_PITCH, s_ent[e].name, s_ent[e].area, domain_icon(s_ui.domain),
                     r == s_ui.sel, true);
        }
    } else {
        const remote_ha_entity_t *e = &s_ent[s_ui.entity];
        draw_back_and_title(e->name);
        const char *text = e->area[0] ? e->area : tr(domain_str(s_ui.domain));
        uint16_t color = RGB_TEXT_MUTED;
        if (s_ui.waiting) {
            text = tr(STR_HA_SENDING);
            color = RGB_CYAN;
        } else if (s_ui.result_ms) {
            result_text(s_ui.result, &text, &color);
        }
        draw_status_line(text, color);
        ha_cell_t cells[HA_MAX_CELLS];
        int n = action_cells(s_ui.domain, cells);
        for (int i = 0; i < n; i++) draw_button(&cells[i], i == s_ui.sel, s_ui.waiting);
    }
    pthread_mutex_unlock(&s_ha_lock);
    render_list_scrollbar_ha();
}

/* The thumb at the right edge of a list longer than the screen */
void render_list_scrollbar_ha(void) {
    pthread_mutex_lock(&s_ha_lock);
    int total = s_ui.level == HA_ACTIONS || s_ui.level == HA_CLOSED ? 0 : rows_locked();
    int top = s_ui.top;
    pthread_mutex_unlock(&s_ha_lock);
    if (total <= HA_LIST_ROWS) return;
    int track = HA_LIST_ROWS * LIST_ROW_PITCH - LIST_ROW_GAP;
    int thumb = track * HA_LIST_ROWS / total;
    if (thumb < 16) thumb = 16;
    int max = total - HA_LIST_ROWS;
    fb_fill_rect(FB_WIDTH - 5, HA_LIST_Y + (track - thumb) * top / max, 3, thumb, RGB_TEXT_MUTED);
}

/* ── Input ── */

/* The selection moved by the D-pad: a list moves by rows; on the action page left and right move
 * within a row, up and down between rows */
static void move_locked(int dx, int dy) {
    int n = rows_locked();
    if (n <= 0) return;
    if (s_ui.level != HA_ACTIONS) {
        if (dy) s_ui.sel = ((s_ui.sel + dy) % n + n) % n;
        keep_visible_locked();
        return;
    }
    ha_cell_t cells[HA_MAX_CELLS];
    action_cells(s_ui.domain, cells);
    const ha_cell_t *cur = &cells[s_ui.sel];
    if (dx) {
        int t = s_ui.sel + dx;
        if (t >= 0 && t < n && cells[t].row == cur->row) s_ui.sel = t;
    } else if (dy) {
        int row = cur->row + dy, best = -1;
        for (int i = 0; i < n; i++) {
            if (cells[i].row != row) continue;
            /* the button of that row under this one's centre, else its first */
            int cx = cur->x + cur->w / 2;
            if (best < 0 || (cx >= cells[i].x && cx < cells[i].x + cells[i].w)) best = i;
        }
        if (best >= 0) s_ui.sel = best;
    }
}

bool ui_ha_handle_key(int code) {
    bool handled = true;
    pthread_mutex_lock(&s_ha_lock);
    switch (code) {
        case 105: move_locked(-1, 0); break;           /* left */
        case 106: move_locked(1, 0); break;            /* right */
        case 103: case 78: move_locked(0, -1); break;  /* up, rocker */
        case 108: case 74: move_locked(0, 1); break;   /* down, rocker */
        case 28: case 352: case 148: {                 /* OK (KEY_ENTER, KEY_OK), KEY_PROG1 */
            ha_level_t level = s_ui.level;
            activate_locked(s_ui.sel);
            if (level == HA_ACTIONS) {
                ha_cell_t cells[HA_MAX_CELLS];
                int n = action_cells(s_ui.domain, cells);
                if (s_ui.sel < n && rf_ha_action_repeats(cells[s_ui.sel].act)) {
                    s_ui.hold_key = code; /* held: sent again (ui_ha_tick) */
                    s_ui.hold_action = cells[s_ui.sel].act;
                    s_ui.hold_next_ms = get_monotonic_ms() + HA_HOLD_START_MS;
                }
            }
            break;
        }
        case 158: case 202: case 174:                  /* Back, KEY_PROG3, Exit */
            back_locked();
            break;
        default:
            handled = false;
    }
    pthread_mutex_unlock(&s_ha_lock);
    if (!handled) return false;
    g_screen_dirty = true;
    render_screen();
    return true;
}

void ui_ha_handle_tap(int x, int y) {
    pthread_mutex_lock(&s_ha_lock);
    bool repeated = s_ui.hold_repeated;
    s_ui.hold_repeated = false;
    s_ui.hold_touch = false;
    if (y >= UI_CONTENT_Y && y < UI_CONTENT_Y + HA_TITLE_ROW_H && x < FB_WIDTH / 2) {
        back_locked(); /* the back button (and the title next to it) */
    } else if (s_ui.level == HA_ACTIONS) {
        ha_cell_t cells[HA_MAX_CELLS];
        int n = action_cells(s_ui.domain, cells);
        for (int i = 0; i < n; i++) {
            if (x >= cells[i].x && x < cells[i].x + cells[i].w && y >= cells[i].y && y < cells[i].y + cells[i].h) {
                s_ui.sel = i;
                if (!repeated) activate_locked(i); /* a held button already sent */
                break;
            }
        }
    } else if (y >= HA_LIST_Y) {
        int r = s_ui.top + (y - HA_LIST_Y) / LIST_ROW_PITCH;
        if ((y - HA_LIST_Y) % LIST_ROW_PITCH < LIST_ROW_H && r < rows_locked()) {
            s_ui.sel = r;
            activate_locked(r);
        }
    }
    pthread_mutex_unlock(&s_ha_lock);
    render_screen();
}

/* A swipe: to the right goes back, up and down scroll a list by a page */
void ui_ha_handle_swipe(int dx, int dy) {
    pthread_mutex_lock(&s_ha_lock);
    s_ui.hold_touch = false;
    s_ui.hold_repeated = false;
    if (dx > 0 && abs(dx) >= abs(dy)) {
        back_locked();
    } else if (dy && s_ui.level != HA_ACTIONS) {
        int n = rows_locked();
        s_ui.top += dy < 0 ? HA_LIST_ROWS - 1 : -(HA_LIST_ROWS - 1);
        if (s_ui.top > n - HA_LIST_ROWS) s_ui.top = n - HA_LIST_ROWS;
        if (s_ui.top < 0) s_ui.top = 0;
        if (s_ui.sel < s_ui.top) s_ui.sel = s_ui.top;
        if (s_ui.sel >= s_ui.top + HA_LIST_ROWS) s_ui.sel = s_ui.top + HA_LIST_ROWS - 1;
    }
    g_screen_dirty = true;
    pthread_mutex_unlock(&s_ha_lock);
    render_screen();
}

/* ── The renderer and the tests ── */

/* The screen at a level without the Hub: level 0 domains, 1 the first domain's entities, 2 the
 * actions of entity (an index into the catalog); sel the selected row or button; result >= 0
 * shows that RF_HA_RES_* under the title */
void ui_ha_preview(int dev, int level, int entity, int sel, int result) {
    if (!ui_ha_open(dev)) return;
    pthread_mutex_lock(&s_ha_lock);
    if (level >= 1 && s_ui.level == HA_DOMAINS) {
        uint8_t doms[RF_HA_DOM_COUNT];
        domains_locked(doms);
        s_ui.domain = entity >= 0 && entity < s_count ? s_ent[entity].domain : doms[0];
        set_level_locked(HA_ENTITIES, 0);
    }
    if (level >= 2 && entity >= 0 && entity < s_count) {
        s_ui.domain = s_ent[entity].domain;
        s_ui.entity = entity;
        set_level_locked(HA_ACTIONS, 0);
    }
    if (sel >= 0 && sel < rows_locked()) s_ui.sel = sel;
    keep_visible_locked();
    if (result >= 0) {
        s_ui.result = (uint8_t)result;
        s_ui.result_ms = get_monotonic_ms();
    }
    pthread_mutex_unlock(&s_ha_lock);
}

/* What the screen shows, for the tests: the level (0 closed, 1 domains, 2 entities, 3 actions),
 * the selection, and the entity of the action page */
void ui_ha_state(int *level, int *sel, int *entity) {
    pthread_mutex_lock(&s_ha_lock);
    if (level) *level = (int)s_ui.level;
    if (sel) *sel = s_ui.sel;
    if (entity) *entity = s_ui.entity;
    pthread_mutex_unlock(&s_ha_lock);
}
