#ifndef HARMONY_HA_BRIDGE_H
#define HARMONY_HA_BRIDGE_H

/*
 * Home Assistant entities on the Hub (roadmap 4.3 to 4.5, phase 1).
 *
 * The ha-harmony-ng integration sends the entities the user picked in its options over the
 * WebSocket it already holds (action ha_catalog). The Hub keeps that catalog in RAM and in
 * HA_CATALOG_FILE, and keeps one device of type "HomeAssistant" whose commands are the
 * catalog's entity actions, named "<entity name>: <action>", on the "ha" transport
 * ({"transport": "ha", "entityId", "action"}, net_device.h DEV_TR_HA; no code), so
 * keys, screen buttons, activity steps and the web UI can use them like any device command.
 *
 * Sending one of those commands is the event ha_command {"requestId", "key", "action"} to the
 * WebSocket client that sent the catalog. The integration calls the service and answers with
 * the action ha_command_result {"requestId", "ok", "error"}. A sender that may wait (an HTTP
 * worker, the key channel of the remotes) waits up to HA_COMMAND_TIMEOUT_MS for it; the main
 * loop (WebSocket and MQTT commands, activity steps) cannot, because the reply arrives on the
 * main loop itself: it sends and goes on, and the reply is only logged.
 *
 * No Home Assistant token on the Hub, no MQTT, no automation. One integration at a time: the
 * last catalog wins.
 */

#include "cJSON.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef HA_CATALOG_FILE
#define HA_CATALOG_FILE "/data/harmony/config/ha_catalog.json"
#endif
#define HA_CATALOG_MAX 64
/* Refusals of a by-hand change of the Home Assistant device (http_api_devices.c) */
#define HA_MANAGED_MSG "The Home Assistant device is managed by the Home Assistant integration: its type and transports cannot be changed (its name, icon and command names can)"
#define HA_CREATED_MSG "The Home Assistant device is created by the Home Assistant integration: no other device can take its type (a combined device adds Home Assistant commands instead)"
/* The device type; the first test build wrote "homeassistant" (any case is the same type) */
#define HA_DEVICE_TYPE "HomeAssistant"
#define HA_DEVICE_NAME "Home Assistant"
/* The device's icon: a custom icon compiled into hub_daemon (ha_icon_png.h), written to
 * HA_ICON_DIR as HA_DEVICE_ICON once the catalog has entities, so the web UI shows it and hub_rf sends it to the remotes
 * like an uploaded icon. Without an icon the remote guessed a TV. */
#define HA_DEVICE_ICON "custom_home_assistant.png"
/* The stock icon a first test build gave the device: replaced by HA_DEVICE_ICON like a missing one */
#define HA_DEVICE_ICON_OLD "home"
#ifndef HA_ICON_DIR
#define HA_ICON_DIR "/data/harmony/custom_icons"
#endif
#define HA_KEYCODE_PREFIX "HA:"
#define HA_COMMAND_TIMEOUT_MS 2000

#define HA_KEY_MAX 96    /* "light.living_room", with its terminator */
#define HA_DOMAIN_MAX 24
#define HA_NAME_MAX 64   /* the entity's name as the catalog gives it (cut at a character) */
#define HA_AREA_MAX 48
#define HA_ACTION_MAX 24
/* A command name of the Hub's senders fits in 64 bytes (hub_cmd.c, hw_action.c): the entity
 * part of "<name>: <action>" is cut so the whole name fits */
#define HA_CMD_NAME_MAX 64

/* Results of ha_bridge_send(), outside the errno range and the other HW_ERR_* codes */
#define HA_ERR_OFFLINE (-1101)  /* no integration connected */
#define HA_ERR_TIMEOUT (-1102)  /* no ha_command_result within HA_COMMAND_TIMEOUT_MS */
#define HA_ERR_FAILED  (-1103)  /* the integration answered ok: false */
#define HA_ERR_UNKNOWN (-1104)  /* the entity is not in the catalog or the action not in its domain */

/* The fixed action profile of a domain (the same table in the integration) */
typedef struct {
    const char *id;     /* sent in ha_command: "toggle", "brightness_up", ... */
    const char *label;  /* the command name's action part: "Toggle", "Dim +", ... */
    int repeats;        /* 1: a held key sends it again with every hold (Dim +, Vol -) */
} ha_action_t;

/* The actions of a domain, NULL (and *count 0) for a domain the Hub does not support */
const ha_action_t *ha_domain_actions(const char *domain, int *count);
/* The action of a domain by id, NULL when the domain has no such action */
const ha_action_t *ha_domain_action(const char *domain, const char *action_id);

typedef struct {
    char key[HA_KEY_MAX];
    char domain[HA_DOMAIN_MAX];
    char name[HA_NAME_MAX];
    char area[HA_AREA_MAX];
} ha_entity_t;

/* What the daemon provides (hub_ws.c installs them); tests install their own. Each may be NULL. */
typedef struct {
    /* a text frame to the WebSocket client fd of generation gen; 0 when it was taken */
    int (*send)(int fd, unsigned int gen, const char *text);
    /* 1 while the client fd of generation gen is connected */
    int (*alive)(int fd, unsigned int gen);
    /* the catalog changed: bring the "HomeAssistant" device in step (ha_bridge_merge_device) */
    void (*catalog_changed)(void);
} ha_bridge_hooks_t;

void ha_bridge_set_hooks(const ha_bridge_hooks_t *hooks);
/* The catalog file (tests); HA_CATALOG_FILE by default */
void ha_bridge_set_catalog_path(const char *path);
/* The wait for a reply, in ms (tests); HA_COMMAND_TIMEOUT_MS by default */
void ha_bridge_set_timeout_ms(unsigned int ms);
/* Called once by the main loop's thread: a send from it never waits for the reply */
void ha_bridge_set_main_thread(void);
/* Reads the catalog file (a missing or bad file leaves the catalog empty); returns the count */
int ha_bridge_load(void);

/*
 * Replaces the catalog with entities (a JSON array of {"key", "domain", "name", "area"}) that
 * client fd (generation gen) sent; that client then receives the ha_command events. Writes the
 * file and calls the catalog_changed hook. Returns the entity count, or -1 with a reason in err
 * (not an array, more than HA_CATALOG_MAX entities, an entity without a valid key, a domain the
 * Hub does not support): the catalog stays as it was.
 */
int ha_bridge_set_catalog(const cJSON *entities, int fd, unsigned int gen, char *err, size_t err_len);
/* The catalog as GET /api/ha/catalog returns it: {"connected", "count", "max", "entities": [...]} */
cJSON *ha_bridge_catalog_json(void);
/* A copy of the catalog: up to max entities into out; returns the count */
int ha_bridge_catalog_copy(ha_entity_t *out, int max);
/* The Home Assistant device's id as recorded with the catalog ("" before the first device) */
void ha_bridge_device_id(char *out, size_t out_len);
/* 1 while the client that sent the catalog is connected */
int ha_bridge_connected(void);
/* 1 when client fd of generation gen is the one that sent the catalog */
int ha_bridge_is_owner(int fd, unsigned int gen);
/* The client that sent the catalog went away (or a test): the catalog stays, nothing is sent */
void ha_bridge_forget_client(void);

/*
 * Sends ha_command for entity key and action id. may_wait: the caller can wait for the reply
 * (never on the main loop's thread, whatever it passes). Returns 0 (sent, and answered ok when
 * it waited), or HA_ERR_*.
 */
int ha_bridge_send(const char *key, const char *action_id, int may_wait);
/* A press of an entity action: ha_bridge_send(), with btn_action as hw_action.h's
 * HW_BTN_ACTION_*: a release sends nothing, a hold (repeat) sends again only an action that
 * repeats (and does not wait). */
int ha_bridge_send_entity(const char *key, const char *action_id, int btn_action);
/* The same for a command on the "ha" transport ({"entityId", "action"}; also the first test
 * build's keyCode "HA:<key>:<action>") */
int ha_bridge_send_command(const cJSON *cmd, int btn_action);
int ha_bridge_send_keycode(const char *keycode, int btn_action);
/* 1 when the catalog exports entity key with an action of that id */
int ha_bridge_catalog_has(const char *key, const char *action_id);
/* Splits "HA:<key>:<action>"; 1 when it is one */
int ha_bridge_parse_keycode(const char *keycode, char *key, size_t key_len, char *action, size_t action_len);

/* The action ha_command_result: {"requestId": n, "ok": bool, "error": "..."}. Returns 0 when it
 * answered a waiting send, 1 when nobody waited for it (the main loop's sends, a late reply),
 * -1 when the request is not a valid result. */
int ha_bridge_result(const cJSON *req);

/*
 * Brings the "HomeAssistant" device of a devices.json tree in step with the catalog. It is found
 * by the id recorded with the catalog, then by its type (never a second one); created when the
 * catalog has entities and there is none (a device deleted on the Hub), with the recorded id
 * while no other device has it (else the next free number; the id is recorded), name
 * HA_DEVICE_NAME; one command per entity action ({"name", "transport": "ha", "entityId", "action"}),
 * added when missing and found by its entity and action, so a name the user changed stays.
 * Every command on the "ha" transport (this device's and a combined device's) whose entity left
 * the catalog stays, with "unavailable": true, so no binding breaks silently. Commands are never
 * renamed or removed. Returns 1 when the tree changed, 0 when not.
 */
int ha_bridge_merge_device(cJSON *devices_root);
/* The command name of an entity action, made unique against names already taken by the caller */
void ha_bridge_command_name(const ha_entity_t *e, const ha_action_t *a, char *out, size_t out_len);

/* The PNG of HA_DEVICE_ICON (ha_icon_png.h) and its size */
const unsigned char *ha_bridge_icon_png(size_t *len);
/* Writes HA_DEVICE_ICON into dir unless it is there with the same bytes; 0 when it is there */
int ha_bridge_write_icon(const char *dir);

/* The text and the HTTP code for an HA_ERR_* result; NULL and 0 for any other value */
const char *ha_bridge_strerror(int rc);
int ha_bridge_http_code(int rc);

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_HA_BRIDGE_H */
