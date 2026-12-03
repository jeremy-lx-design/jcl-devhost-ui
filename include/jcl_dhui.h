/*
 * jcl-devhost-ui: Dear ImGui panels to manage jcl-devrpc devices: nearby
 * devices (from their beacon), the selected device's session (adopt,
 * identify, disconnect), configuration tabs (built in: Network, Stats,
 * Maintenance; the application adds its own), the system panel (id,
 * key, import, shared network settings), and new boards found nearby or on
 * USB, to adopt or flash.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "blelink.h"
#include "cJSON.h"
#include "jcl_mqtt.h"
#include "jcl_node.h"
#include "jcl_system.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct jcl_dhui jcl_dhui_t;

/* Configuration tab. draw NULL: the built-in tab of that name ("Network", "Stats", "Maintenance"). */
typedef struct {
    const char *name;
    void (*draw)(void *user);
} jcl_dhui_tab_t;

/* How devices advertise: manufacturer data [magic0 magic1 version flags tx1m role]. */
typedef struct {
    uint16_t company;
    uint8_t  magic[2];
    uint8_t  flag_adopted, flag_wifi, flag_server;
} jcl_dhui_beacon_t;

typedef struct {
    blelink_t        *ble;    /* NULL: no Bluetooth */
    jcl_system_t     *sys;
    const char       *banner; /* persistent error, or NULL */
    jcl_dhui_beacon_t beacon;
    /* remote (MQTT) sessions and network sync, provided by the application */
    jcl_mqtt_t *(*mqtt)(void *user);
    const char *(*prefix)(void *user);
    int (*push_network)(void *user, int *skipped_custom);
    void (*draw_net_status)(void *user);
    /* configuration tabs, in order */
    const jcl_dhui_tab_t *tabs;
    int                   n_tabs;
    void (*on_config)(void *user, const cJSON *config); /* a new config was loaded: refresh your forms */
    void (*stats_rows)(void *user, const cJSON *stats); /* extra rows in the Stats tab (jcl_dhui_stat_row) */
    /*
     * Boards on USB (jcl-devhost with JCL_DEVHOST_FLASH): offered for adoption or flashing.
     * fw_dir: folder holding ESP-IDF build dirs (NULL or "": no flashing);
     * fw_project: only builds of this project are offered (NULL: any).
     */
    const char *(*fw_dir)(void *user);
    const char *fw_project;
    void       *user;
} jcl_dhui_cfg_t;

jcl_dhui_t *jcl_dhui_create(const jcl_dhui_cfg_t *cfg);
void        jcl_dhui_destroy(jcl_dhui_t *ui);

/* Once per frame, before drawing: BLE events, sessions, reconnects, stats polling. */
void        jcl_dhui_tick(jcl_dhui_t *ui, double now);

void        jcl_dhui_draw_banner(jcl_dhui_t *ui);
void        jcl_dhui_draw_nodes(jcl_dhui_t *ui);  /* nearby devices */
void        jcl_dhui_draw_system(jcl_dhui_t *ui); /* system id / key / network */
void        jcl_dhui_draw_node(jcl_dhui_t *ui);   /* selected device: session + tabs */

/* A device was just selected: switch to the configure view, then clear it once shown. */
bool        jcl_dhui_select_pending(const jcl_dhui_t *ui);
void        jcl_dhui_clear_select(jcl_dhui_t *ui);

void        jcl_dhui_connect_remote(jcl_dhui_t *ui, const char *node_id, const char *name);
jcl_node_t *jcl_dhui_node(jcl_dhui_t *ui);

/* Status line. */
void        jcl_dhui_toast(jcl_dhui_t *ui, const char *fmt, ...);
const char *jcl_dhui_toast_text(jcl_dhui_t *ui); /* NULL when nothing to show */

/* jcl_node_cb for config.set: toasts, and reconnects if the device restarts. user = the jcl_dhui_t. */
void        jcl_dhui_on_saved(void *ui, const cJSON *result, const cJSON *error);

/* A row in the Stats table (from stats_rows). */
void        jcl_dhui_stat_row(const char *key, const char *fmt, ...);

#ifdef __cplusplus
}
#endif
