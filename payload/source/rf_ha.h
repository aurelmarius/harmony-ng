#ifndef RF_HA_H
#define RF_HA_H

#include "rf_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Home Assistant entities on the remotes (discussion #351, phase 2; rf_proto.h RF_MSG_HA_*).
 * hub_rf reads the catalog the daemon keeps (ha_bridge.h HA_CATALOG_FILE), sends it to every
 * remote that reports RF_CAP_HA_ENTITIES, and passes the actions picked on a remote to the daemon
 * (POST /api/ha/action) on a worker thread; the answer goes back as RF_MSG_HA_RESULT. */

/* ha_bridge.h HA_CATALOG_FILE (not included: hub_rf does not link ha_bridge.c) */
#define RF_HA_CATALOG_FILE "/data/harmony/config/ha_catalog.json"
#define RF_HA_KEY_MAX 96

typedef struct {
    char key[RF_HA_KEY_MAX];         /* "light.living_room" */
    uint8_t domain;                  /* RF_HA_DOM_* */
    char name[RF_NAME_SIZE];         /* ASCII, as the remote shows it */
    char area[RF_HA_AREA_SIZE];
} rf_ha_entity_t;

typedef struct {
    int count;
    rf_ha_entity_t e[RF_HA_ENTITIES_MAX];
    char dev_id[8];                  /* the Home Assistant device's id ("" before the first) */
    uint16_t tag;                    /* rf_ha_tag(); 0 for an empty catalog */
} rf_ha_catalog_t;

/* The catalog from the file's text; entities of a domain the remote does not know are left out.
 * Returns the count (an unreadable text gives an empty catalog). */
int rf_ha_catalog_parse(const char *json, rf_ha_catalog_t *out);
/* The same from the catalog file; a missing file is an empty catalog */
int rf_ha_catalog_load(rf_ha_catalog_t *out);
/* The catalog's tag: a CRC of what the remote gets and the keys behind it, never 0 when the
 * catalog has entities, 0 when it has none */
uint16_t rf_ha_tag(const rf_ha_catalog_t *c);
/* UTF-8 text as the remote's font draws it: accented Latin letters without their accent, other
 * characters as '?'. Returns out. */
char *rf_ha_ascii(char *out, size_t out_len, const char *utf8);

/* The RF_MSG_HA_ENTITY_CHUNK frames of the catalog for a slot, ACK requested, numbered from
 * ++g_tx_seq; returns how many (at most max; an empty catalog is one frame) */
int rf_ha_build_frames(const rf_ha_catalog_t *c, uint8_t slot, rf_frame_t *frames, int max);
/* Frames the largest catalog needs */
#define RF_HA_FRAMES_MAX (RF_HA_ENTITIES_MAX * ((RF_NAME_SIZE + RF_HA_TEXT_BYTES - 1) / RF_HA_TEXT_BYTES + \
                                                (RF_HA_AREA_SIZE + RF_HA_TEXT_BYTES - 1) / RF_HA_TEXT_BYTES))

/* The config push: the catalog it carries for a slot (rf_ha_catalog_load()), and that the slot
 * acknowledged it */
void rf_ha_push_delivered(uint8_t slot, uint16_t tag);

/* RF_MSG_HA_ACTION from a remote (the RF receive thread): answered from a worker thread */
void rf_ha_action(const rf_frame_t *f);
/* The RF_HA_RES_* for the daemon's HTTP status (separate for the tests) */
uint8_t rf_ha_result_from_http(int http_status);

/* From the activity sync loop: a changed catalog goes to every remote that reports
 * RF_CAP_HA_ENTITIES and does not have it */
void rf_ha_poll(void);
/* A frame came from the slot (the remote is awake): what it missed goes again */
void rf_ha_remote_heard(uint8_t slot);
/* Its VERSION_REPORT: the tag of the catalog it holds (payload[6..7]) */
void rf_ha_remote_reported(uint8_t slot, uint16_t tag);

/* Tests: another catalog file, and everything sent forgotten */
void rf_ha_set_catalog_file(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* RF_HA_H */
