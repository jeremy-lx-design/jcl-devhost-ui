#include "jcl_dhui.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CIMGUI_DEFINE_ENUMS_AND_STRUCTS
#include "cimgui.h"

#include "jcl_paths.h"

#define MAX_SEEN        64
#define SEEN_TIMEOUT_S  15.0
#define STATS_PERIOD_S  2.0
#define REBOOT_WAIT_S   6.0

#define V2(x, y)         ((ImVec2_c){ (float)(x), (float)(y) })
#define V4(r, g, b, a)   ((ImVec4_c){ (float)(r), (float)(g), (float)(b), (float)(a) })
#define COL_OK           V4(0.40, 0.85, 0.45, 1)
#define COL_WARN         V4(0.95, 0.75, 0.30, 1)
#define COL_BAD          V4(0.95, 0.40, 0.40, 1)
#define COL_DIM          V4(0.60, 0.60, 0.60, 1)

typedef struct {
    bool     used;
    uint64_t addr;
    char     name[32];
    int8_t   rssi;
    uint8_t  flags;
    int8_t   tx1m;
    uint8_t  role;
    double   last_seen;
} seen_t;

/* Editable copy of the device's network settings. */
typedef struct {
    char  ssid[33];
    char  pass[65];
    bool  pass_set;
    int   tx_dbm;
    char  mqtt_uri[128];
    char  mqtt_user[64];
    char  mqtt_pass[64];
    bool  mqtt_pass_set;
    char  mqtt_prefix[32];
    char  ntp[64];
    bool  custom;       /* own network instead of the system's */
} net_form_t;

typedef struct {
    char  ssid[33];
    int   rssi;
    int   auth;
} ap_t;

struct jcl_dhui {
    jcl_dhui_cfg_t cfg;
    blelink_t     *ble;
    jcl_system_t  *sys;
    char           banner[256];   /* persistent error (e.g. no adapter) */
    char           toast[256];
    double         toast_until;
    double         now;

    seen_t         seen[MAX_SEEN];

    jcl_node_t     node;
    const cJSON   *form_src;      /* config object the forms were loaded from */
    net_form_t     form;
    double         next_stats;
    bool           stats_tab;

    ap_t           aps[16];
    int            n_aps;
    bool           scanning_wifi;

    double         reconnect_at;  /* auto-reconnect after a reboot */
    uint64_t       reconnect_addr;
    char           reconnect_name[32];
    bool           reconnect_remote;
    char           reconnect_id[13];
    bool           select_configure;

    bool           show_key;
    jcl_sys_net_t  net_edit;      /* system network form */
    bool           net_loaded;
    char           imp_id[JCL_SYSTEM_ID_MAX];
    char           imp_key[65];
};

void jcl_dhui_toast(jcl_dhui_t *ui, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ui->toast, sizeof(ui->toast), fmt, ap);
    va_end(ap);
    ui->toast_until = ui->now + 6.0;
}

const char *jcl_dhui_toast_text(jcl_dhui_t *ui)
{
    return ui->now < ui->toast_until ? ui->toast : NULL;
}

jcl_dhui_t *jcl_dhui_create(const jcl_dhui_cfg_t *cfg)
{
    jcl_dhui_t *ui = calloc(1, sizeof(*ui));
    ui->cfg = *cfg;
    ui->ble = cfg->ble;
    ui->sys = cfg->sys;
    ui->node.ble = cfg->ble;
    ui->node.sys = cfg->sys;
    if (cfg->banner) {
        snprintf(ui->banner, sizeof(ui->banner), "%s", cfg->banner);
    }
    if (ui->ble) {
        blelink_scan_start(ui->ble);
    }
    return ui;
}

void jcl_dhui_destroy(jcl_dhui_t *ui)
{
    if (!ui) {
        return;
    }
    jcl_node_close(&ui->node);
    free(ui);
}

jcl_node_t *jcl_dhui_node(jcl_dhui_t *ui)
{
    return &ui->node;
}

bool jcl_dhui_select_pending(const jcl_dhui_t *ui)
{
    return ui->select_configure;
}

void jcl_dhui_clear_select(jcl_dhui_t *ui)
{
    ui->select_configure = false;
}

/* ------------------------------------------------------------------ */
/* Scan list                                                           */

static void on_adv(jcl_dhui_t *ui, const blelink_event_t *ev)
{
    const jcl_dhui_beacon_t *b = &ui->cfg.beacon;
    if (!ev->has_mfg || ev->mfg_company != b->company || ev->mfg_len < 6 ||
        ev->mfg[0] != b->magic[0] || ev->mfg[1] != b->magic[1]) {
        return;
    }
    seen_t *slot = NULL, *oldest = NULL;
    for (int i = 0; i < MAX_SEEN; i++) {
        seen_t *s = &ui->seen[i];
        if (s->used && s->addr == ev->addr) {
            slot = s;
            break;
        }
        if (!s->used && !slot) {
            slot = s;
        }
        if (!oldest || s->last_seen < oldest->last_seen) {
            oldest = s;
        }
    }
    if (!slot) {
        slot = oldest;
    }
    if (!slot->used || slot->addr != ev->addr) {
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        slot->addr = ev->addr;
    }
    if (ev->name[0]) {
        snprintf(slot->name, sizeof(slot->name), "%s", ev->name);
    }
    slot->rssi = ev->rssi;
    /* mfg payload: magic(2) version(1) flags(1) tx1m(1) role(1) */
    slot->flags = ev->mfg[3];
    slot->tx1m = (int8_t)ev->mfg[4];
    slot->role = ev->mfg[5];
    slot->last_seen = ui->now;
}

static void connect_to(jcl_dhui_t *ui, uint64_t addr, const char *name)
{
    ui->form_src = NULL;
    ui->n_aps = 0;
    ui->reconnect_at = 0;
    jcl_node_open(&ui->node, ui->ble, ui->sys, addr, name);
    ui->select_configure = true;
}

void jcl_dhui_connect_remote(jcl_dhui_t *ui, const char *id, const char *name)
{
    ui->form_src = NULL;
    ui->n_aps = 0;
    ui->reconnect_at = 0;
    jcl_node_open_remote(&ui->node, ui->cfg.mqtt(ui->cfg.user), ui->sys, ui->cfg.prefix(ui->cfg.user), id, name);
    ui->select_configure = true;
}

static void schedule_reconnect(jcl_dhui_t *ui)
{
    /* over the network the device also has to rejoin Wi-Fi and the broker */
    ui->reconnect_at = ui->now + (ui->node.remote ? 15.0 : REBOOT_WAIT_S);
    ui->reconnect_addr = ui->node.addr;
    ui->reconnect_remote = ui->node.remote;
    snprintf(ui->reconnect_id, sizeof(ui->reconnect_id), "%s", ui->node.node_id);
    snprintf(ui->reconnect_name, sizeof(ui->reconnect_name), "%s", ui->node.name);
}

static void flag(const char *label, bool on, ImVec4_c on_col)
{
    igTextColored(on ? on_col : COL_DIM, "%s", label);
}

void jcl_dhui_draw_banner(jcl_dhui_t *ui)
{
    if (ui->banner[0]) {
        igTextColored(COL_BAD, "%s", ui->banner);
        igSeparator();
    }
}

void jcl_dhui_draw_nodes(jcl_dhui_t *ui)
{
    const jcl_dhui_beacon_t *b = &ui->cfg.beacon;
    igSeparatorText("Nearby nodes");
    if (!ui->ble) {
        igTextColored(COL_BAD, "Bluetooth unavailable");
        return;
    }
    ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH;
    if (igBeginTable("nodes", 3, tf, V2(0, 0), 0)) {
        igTableSetupColumn("Node", ImGuiTableColumnFlags_WidthStretch, 0, 0);
        igTableSetupColumn("RSSI", ImGuiTableColumnFlags_WidthFixed, 40, 0);
        igTableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 150, 0);
        igTableHeadersRow();
        int shown = 0;
        for (int i = 0; i < MAX_SEEN; i++) {
            seen_t *s = &ui->seen[i];
            if (!s->used) {
                continue;
            }
            if (ui->now - s->last_seen > SEEN_TIMEOUT_S) {
                s->used = false;
                continue;
            }
            shown++;
            igPushID_Ptr(s);
            igTableNextRow(0, 0);
            igTableNextColumn();
            char addr[18];
            blelink_addr_str(s->addr, addr);
            char label[80];
            snprintf(label, sizeof(label), "%s\n%s", s->name[0] ? s->name : "(no name)", addr);
            bool selected = ui->node.addr == s->addr && ui->node.state != JCL_NODE_IDLE;
            if (igSelectable_Bool(label, selected, ImGuiSelectableFlags_SpanAllColumns, V2(0, 0))) {
                connect_to(ui, s->addr, s->name);
            }
            igTableNextColumn();
            igText("%d", s->rssi);
            igTableNextColumn();
            flag("adopted", s->flags & b->flag_adopted, COL_OK);
            igSameLine(0, 4);
            flag("wifi", s->flags & b->flag_wifi, COL_OK);
            igSameLine(0, 4);
            flag("mqtt", s->flags & b->flag_server, COL_OK);
            igPopID();
        }
        igEndTable();
        if (!shown) {
            igTextDisabled("Scanning... (power a node within range)");
        }
    }
}

/* ------------------------------------------------------------------ */
/* System                                                              */

static void draw_system_network(jcl_dhui_t *ui);

void jcl_dhui_draw_system(jcl_dhui_t *ui)
{
    igSeparatorText("System");
    igText("ID: %s", ui->sys->id);
    if (igIsItemHovered(0)) {
        igSetTooltip("Stored in %s", ui->sys->path);
    }
    char hex[65];
    jcl_system_key_hex(ui->sys, hex);
    igCheckbox("Show key", &ui->show_key);
    if (ui->show_key) {
        igTextWrapped("%s", hex);
        if (igSmallButton("Copy key")) {
            igSetClipboardText(hex);
        }
        igSpacing();
        igTextDisabled("Import (use the same system on another computer):");
        igInputTextWithHint("##impid", "system id", ui->imp_id, sizeof(ui->imp_id), 0, NULL, NULL);
        igInputTextWithHint("##impkey", "key (64 hex)", ui->imp_key, sizeof(ui->imp_key),
                            ImGuiInputTextFlags_CharsNoBlank, NULL, NULL);
        if (igButton("Import", V2(0, 0))) {
            char msg[160];
            if (jcl_system_import(ui->sys, ui->imp_id, ui->imp_key, msg, sizeof(msg))) {
                jcl_dhui_toast(ui, "System imported: %s", ui->sys->id);
                ui->imp_id[0] = ui->imp_key[0] = '\0';
            } else {
                jcl_dhui_toast(ui, "%s", msg);
            }
        }
    }
    draw_system_network(ui);
}

static void draw_system_network(jcl_dhui_t *ui)
{
    jcl_sys_net_t *e = &ui->net_edit;
    if (!ui->net_loaded) {
        *e = ui->sys->net;
        ui->net_loaded = true;
    }
    if (!igCollapsingHeader_TreeNodeFlags("Network (all nodes)", jcl_system_net_ready(ui->sys) ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    igTextDisabled("Every node uses this unless it's set to its own network.");
    igInputText("Wi-Fi SSID", e->ssid, sizeof(e->ssid), 0, NULL, NULL);
    igInputText("Wi-Fi password", e->pass, sizeof(e->pass), ImGuiInputTextFlags_Password, NULL, NULL);
    igInputTextWithHint("Broker", "mqtt://192.168.1.10:1883", e->mqtt_uri, sizeof(e->mqtt_uri),
                        ImGuiInputTextFlags_CharsNoBlank, NULL, NULL);
    igInputText("MQTT user", e->mqtt_user, sizeof(e->mqtt_user), 0, NULL, NULL);
    igInputText("MQTT password", e->mqtt_pass, sizeof(e->mqtt_pass), ImGuiInputTextFlags_Password, NULL, NULL);
    igInputTextWithHint("Topic prefix", jcl_paths_app(), e->mqtt_prefix, sizeof(e->mqtt_prefix),
                        ImGuiInputTextFlags_CharsNoBlank, NULL, NULL);
    igInputTextWithHint("NTP server", "pool.ntp.org", e->ntp, sizeof(e->ntp), ImGuiInputTextFlags_CharsNoBlank,
                        NULL, NULL);
    bool changed = memcmp(e, &ui->sys->net, sizeof(*e)) != 0;
    igBeginDisabled(!changed);
    if (igButton("Save", V2(0, 0))) {
        char msg[160];
        ui->sys->net = *e;
        if (jcl_system_save(ui->sys, msg, sizeof(msg))) jcl_dhui_toast(ui, "System network saved"); else jcl_dhui_toast(ui, "%s", msg);
    }
    igEndDisabled();
    igSameLine(0, -1);
    igBeginDisabled(!e->ssid[0] || !e->mqtt_uri[0]);
    if (igButton("Save and send to nodes", V2(0, 0))) {
        char msg[160];
        ui->sys->net = *e;
        if (!jcl_system_save(ui->sys, msg, sizeof(msg))) {
            jcl_dhui_toast(ui, "%s", msg);
        } else {
            int custom = 0, sent = ui->cfg.push_network ? ui->cfg.push_network(ui->cfg.user, &custom) : 0;
            jcl_dhui_toast(ui, "Sent to %d node%s%s. Nodes that can't connect go back to their previous network after 2 min.",
                  sent, sent == 1 ? "" : "s", custom ? " (skipped nodes with their own network)" : "");
        }
    }
    igEndDisabled();
    if (ui->cfg.draw_net_status) ui->cfg.draw_net_status(ui->cfg.user);
}

/* ------------------------------------------------------------------ */
/* Node panel                                                          */

static const char *jstr(const cJSON *o, const char *k, const char *def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : def;
}

static double jnum(const cJSON *o, const char *k, double def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static bool jbool(const cJSON *o, const char *k)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, k));
}

static void load_form(jcl_dhui_t *ui, const cJSON *c)
{
    net_form_t *f = &ui->form;
    memset(f, 0, sizeof(*f));
    snprintf(f->ssid, sizeof(f->ssid), "%s", jstr(c, "wifi.ssid", ""));
    f->pass_set = jbool(c, "wifi.pass_set");
    f->tx_dbm = (int)jnum(c, "wifi.tx_dbm", 20);
    f->custom = jbool(c, "net.custom");
    snprintf(f->mqtt_uri, sizeof(f->mqtt_uri), "%s", jstr(c, "mqtt.uri", ""));
    snprintf(f->mqtt_user, sizeof(f->mqtt_user), "%s", jstr(c, "mqtt.user", ""));
    f->mqtt_pass_set = jbool(c, "mqtt.pass_set");
    snprintf(f->mqtt_prefix, sizeof(f->mqtt_prefix), "%s", jstr(c, "mqtt.prefix", jcl_paths_app()));
    snprintf(f->ntp, sizeof(f->ntp), "%s", jstr(c, "ntp.server", ""));
    if (ui->cfg.on_config) ui->cfg.on_config(ui->cfg.user, c);
}

void jcl_dhui_on_saved(void *user, const cJSON *res, const cJSON *err)
{
    jcl_dhui_t *ui = user;
    if (err) {
        jcl_dhui_toast(ui, "Save failed: %s", jstr(err, "msg", "?"));
        return;
    }
    if (jbool(res, "reboot")) {
        jcl_dhui_toast(ui, "Saved. Node is rebooting to apply network settings...");
        ui->node.rebooting = true;
        schedule_reconnect(ui);
    } else {
        jcl_dhui_toast(ui, "Saved");
        jcl_node_refresh_config(&ui->node);
    }
}

static void on_simple(void *user, const cJSON *res, const cJSON *err)
{
    jcl_dhui_t *ui = user;
    if (err) {
        jcl_dhui_toast(ui, "Failed: %s", jstr(err, "msg", "?"));
    }
}

static void on_stats(void *user, const cJSON *res, const cJSON *err)
{
    jcl_dhui_t *ui = user;
    if (res) {
        cJSON_Delete(ui->node.stats);
        ui->node.stats = cJSON_Duplicate(res, 1);
    }
}

static void on_wifi_scan(void *user, const cJSON *res, const cJSON *err)
{
    jcl_dhui_t *ui = user;
    ui->scanning_wifi = false;
    if (err) {
        jcl_dhui_toast(ui, "Wi-Fi scan failed: %s", jstr(err, "msg", "?"));
        return;
    }
    ui->n_aps = 0;
    const cJSON *a;
    cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(res, "aps"))
    {
        if (ui->n_aps >= (int)(sizeof(ui->aps) / sizeof(ui->aps[0]))) {
            break;
        }
        ap_t *ap = &ui->aps[ui->n_aps++];
        snprintf(ap->ssid, sizeof(ap->ssid), "%s", jstr(a, "ssid", ""));
        ap->rssi = (int)jnum(a, "rssi", 0);
        ap->auth = (int)jnum(a, "auth", 0);
    }
}

static void on_reboot(void *user, const cJSON *res, const cJSON *err)
{
    jcl_dhui_t *ui = user;
    if (err) {
        jcl_dhui_toast(ui, "Failed: %s", jstr(err, "msg", "?"));
        return;
    }
    ui->node.rebooting = true;
    schedule_reconnect(ui);
}

static void on_factory_reset(void *user, const cJSON *res, const cJSON *err)
{
    jcl_dhui_t *ui = user;
    if (err) {
        jcl_dhui_toast(ui, "Failed: %s", jstr(err, "msg", "?"));
        return;
    }
    jcl_dhui_toast(ui, "Factory reset. The node will come back unadopted.");
    ui->node.rebooting = true;
}

static const char *auth_name(int a)
{
    static const char *n[] = { "open", "WEP", "WPA", "WPA2", "WPA/WPA2", "Enterprise",
                               "WPA3", "WPA2/WPA3", "WAPI", "OWE" };
    return a >= 0 && a < (int)(sizeof(n) / sizeof(n[0])) ? n[a] : "?";
}

static void tab_network(jcl_dhui_t *ui)
{
    net_form_t *f = &ui->form;
    const jcl_sys_net_t *sn = &ui->sys->net;
    igCheckbox("Use its own network instead of the system's", &f->custom);
    if (igIsItemHovered(0)) {
        igSetTooltip("Off: this node uses the network set under System > Network, and follows\n"
                     "changes made there. On: set Wi-Fi and MQTT for this node only.");
    }
    if (!f->custom) {
        igSpacing();
        if (jcl_system_net_ready(ui->sys)) {
            igText("Follows the system network: Wi-Fi \"%s\", broker %s", sn->ssid, sn->mqtt_uri);
        } else {
            igTextColored(COL_WARN, "The system network isn't set up yet: System > Network (left panel).");
        }
        igSliderInt("Max TX power", &f->tx_dbm, 2, 20, "%d dBm", 0);
        if (igIsItemHovered(0)) {
            igSetTooltip("Per node (hardware dependent). Lower this if the node can't connect\n"
                         "(AUTH_EXPIRE): some boards can't transmit cleanly at full power.");
        }
        igSpacing();
        igBeginDisabled(!jcl_system_net_ready(ui->sys));
        if (igButton("Apply", V2(180, 0))) {
            cJSON *p = jcl_system_net_params(ui->sys);
            cJSON_AddNumberToObject(p, "wifi.tx_dbm", f->tx_dbm);
            jcl_node_call(&ui->node, "config.set", p, jcl_dhui_on_saved, ui);
        }
        igEndDisabled();
        igSameLine(0, -1);
        igTextDisabled("restarts the node only if something changed; reverts by itself if it can't connect");
        return;
    }
    igSeparatorText("Wi-Fi");
    igInputText("SSID", f->ssid, sizeof(f->ssid), 0, NULL, NULL);
    igSameLine(0, -1);
    igBeginDisabled(ui->scanning_wifi);
    if (igButton(ui->scanning_wifi ? "Scanning..." : "Scan", V2(0, 0))) {
        ui->scanning_wifi = true;
        jcl_node_call(&ui->node, "wifi.scan", NULL, on_wifi_scan, ui);
    }
    igEndDisabled();
    if (ui->n_aps > 0) {
        if (igBeginChild_Str("aps", V2(0, 120), ImGuiChildFlags_Borders, 0)) {
            for (int i = 0; i < ui->n_aps; i++) {
                char label[96];
                snprintf(label, sizeof(label), "%-32s %4d dBm  %s", ui->aps[i].ssid, ui->aps[i].rssi,
                         auth_name(ui->aps[i].auth));
                if (igSelectable_Bool(label, strcmp(f->ssid, ui->aps[i].ssid) == 0, 0, V2(0, 0))) {
                    snprintf(f->ssid, sizeof(f->ssid), "%s", ui->aps[i].ssid);
                }
            }
        }
        igEndChild();
    }
    igInputTextWithHint("Password", f->pass_set ? "(unchanged)" : "", f->pass, sizeof(f->pass),
                        ImGuiInputTextFlags_Password, NULL, NULL);
    igSliderInt("Max TX power", &f->tx_dbm, 2, 20, "%d dBm", 0);
    if (igIsItemHovered(0)) {
        igSetTooltip("Lower this if the node can't connect (AUTH_EXPIRE): some boards\n"
                     "can't transmit cleanly at full power.");
    }

    igSeparatorText("MQTT");
    igInputTextWithHint("Broker URI", "mqtt://192.168.1.10:1883", f->mqtt_uri, sizeof(f->mqtt_uri),
                        ImGuiInputTextFlags_CharsNoBlank, NULL, NULL);
    igInputText("Username", f->mqtt_user, sizeof(f->mqtt_user), 0, NULL, NULL);
    igInputTextWithHint("MQTT password", f->mqtt_pass_set ? "(unchanged)" : "", f->mqtt_pass,
                        sizeof(f->mqtt_pass), ImGuiInputTextFlags_Password, NULL, NULL);
    igInputText("Topic prefix", f->mqtt_prefix, sizeof(f->mqtt_prefix),
                ImGuiInputTextFlags_CharsNoBlank, NULL, NULL);

    igSeparatorText("Time");
    igInputText("NTP server", f->ntp, sizeof(f->ntp), ImGuiInputTextFlags_CharsNoBlank, NULL, NULL);

    igSpacing();
    if (igButton("Apply (reboots node)", V2(180, 0))) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddBoolToObject(p, "net.custom", true);
        cJSON_AddStringToObject(p, "wifi.ssid", f->ssid);
        if (f->pass[0] || !f->pass_set) {
            cJSON_AddStringToObject(p, "wifi.pass", f->pass);
        }
        cJSON_AddNumberToObject(p, "wifi.tx_dbm", f->tx_dbm);
        cJSON_AddStringToObject(p, "mqtt.uri", f->mqtt_uri);
        cJSON_AddStringToObject(p, "mqtt.user", f->mqtt_user);
        if (f->mqtt_pass[0] || !f->mqtt_pass_set) {
            cJSON_AddStringToObject(p, "mqtt.pass", f->mqtt_pass);
        }
        cJSON_AddStringToObject(p, "mqtt.prefix", f->mqtt_prefix);
        cJSON_AddStringToObject(p, "ntp.server", f->ntp);
        jcl_node_call(&ui->node, "config.set", p, jcl_dhui_on_saved, ui);
    }
}

void jcl_dhui_stat_row(const char *k, const char *fmt, ...)
{
    igTableNextRow(0, 0);
    igTableNextColumn();
    igTextDisabled("%s", k);
    igTableNextColumn();
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    igTextUnformatted(buf, NULL);
}

/* Names of the jcl bits set in a status register (jcl_status.h). */
static void status_names(uint32_t st, char *buf, size_t cap)
{
    static const char *const names[16] = { "adopted", "wifi", "server", "time", "ble", "authed", "ota", "unconfirmed",
                                           "net-trial", "identify", "screen", "reboot", NULL, NULL, NULL, "FAULT" };
    size_t n = 0;
    buf[0] = '\0';
    for (int i = 0; i < 16 && n < cap; i++) {
        if ((st & (1u << i)) && names[i]) n += (size_t)snprintf(buf + n, cap - n, "%s%s", n ? " " : "", names[i]);
    }
}

static void tab_stats(jcl_dhui_t *ui)
{
    ui->stats_tab = true;
    const cJSON *s = ui->node.stats;
    if (!s) {
        igTextDisabled("Loading...");
        return;
    }
    if (igBeginTable("stats", 2, ImGuiTableFlags_RowBg, V2(0, 0), 0)) {
        igTableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 160, 0);
        igTableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch, 0, 0);
        int up = (int)jnum(s, "up", 0);
        jcl_dhui_stat_row("Uptime", "%dd %02d:%02d:%02d", up / 86400, up / 3600 % 24, up / 60 % 60, up % 60);
        jcl_dhui_stat_row("Free heap", "%.1f KB (min %.1f KB)", jnum(s, "heap", 0) / 1024, jnum(s, "heap_min", 0) / 1024);
        if (jbool(s, "wifi")) {
            jcl_dhui_stat_row("Wi-Fi", "connected, %d dBm, %s", (int)jnum(s, "wifi_rssi", 0), jstr(s, "ip", ""));
        } else {
            jcl_dhui_stat_row("Wi-Fi", "not connected");
        }
        jcl_dhui_stat_row("MQTT", "%s", jbool(s, "mqtt") ? "connected" : "not connected");
        if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(s, "st"))) {
            char flags[160];
            status_names((uint32_t)jnum(s, "st", 0), flags, sizeof(flags));
            jcl_dhui_stat_row("Status", "0x%08x %s", (unsigned)jnum(s, "st", 0), flags);
        }
        if (ui->cfg.stats_rows) ui->cfg.stats_rows(ui->cfg.user, s);
        igEndTable();
    }
}

static void tab_maintenance(jcl_dhui_t *ui)
{
    const cJSON *i = ui->node.info;
    igText("Firmware %s on %s, id %s", jstr(i, "fw", "?"), jstr(i, "chip", "?"), jstr(i, "id", "?"));
    igSpacing();
    if (igButton("Reboot", V2(140, 0))) {
        jcl_node_call(&ui->node, "reboot", NULL, on_reboot, ui);
    }
    igSameLine(0, -1);
    igPushStyleColor_Vec4(ImGuiCol_Button, V4(0.55, 0.15, 0.15, 1));
    if (igButton("Factory reset...", V2(140, 0))) {
        igOpenPopup_Str("Factory reset?", 0);
    }
    igPopStyleColor(1);
    if (igBeginPopupModal("Factory reset?", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        igText("Erase all settings on %s and remove it from system %s?", ui->node.name, ui->sys->id);
        if (igButton("Erase", V2(120, 0))) {
            jcl_node_call(&ui->node, "factory_reset", NULL, on_factory_reset, ui);
            igCloseCurrentPopup();
        }
        igSameLine(0, -1);
        if (igButton("Cancel", V2(120, 0))) {
            igCloseCurrentPopup();
        }
        igEndPopup();
    }
}

void jcl_dhui_draw_node(jcl_dhui_t *ui)
{
    jcl_node_t *n = &ui->node;
    if (n->state == JCL_NODE_IDLE) {
        igTextDisabled("Select a node on the left to configure it.");
        return;
    }
    char addr[18];
    blelink_addr_str(n->addr, addr);
    igText("%s", n->name[0] ? n->name : "(no name)");
    igSameLine(0, -1);
    igTextDisabled("%s%s", addr, n->remote ? "  (over the network)" : "  (Bluetooth)");

    ImVec4_c col = n->state == JCL_NODE_READY ? COL_OK : n->state == JCL_NODE_FAILED ? COL_BAD : COL_WARN;
    igTextColored(col, "%s", n->status);
    if (ui->reconnect_at > 0) {
        igSameLine(0, -1);
        igTextDisabled("(reconnecting in %.0f s)", ui->reconnect_at - ui->now);
    }

    if (n->conn > 0 && n->state != JCL_NODE_CONNECTING) {
        if (igButton("Identify", V2(0, 0))) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddNumberToObject(p, "seconds", 5);
            jcl_node_call(n, "identify", p, on_simple, ui);
        }
        igSameLine(0, -1);
    }
    if (n->conn > 0 || n->remote || n->state == JCL_NODE_FAILED) {
        if (igButton(n->conn > 0 || (n->remote && n->state != JCL_NODE_FAILED) ? "Disconnect" : "Close", V2(0, 0))) {
            jcl_node_close(n);
            ui->reconnect_at = 0;
            return;
        }
        if (n->state == JCL_NODE_FAILED && !n->rebooting) {
            igSameLine(0, -1);
            if (igButton("Retry", V2(0, 0))) {
                char name[32], id[13];
                snprintf(name, sizeof(name), "%s", n->name);
                snprintf(id, sizeof(id), "%s", n->node_id);
                if (n->remote) jcl_dhui_connect_remote(ui, id, name); else connect_to(ui, n->addr, name);
            }
        }
    }
    igSeparator();

    if (n->state == JCL_NODE_UNADOPTED) {
        igTextWrapped("This node isn't part of a system yet. Adopting it gives it this "
                      "system's key; after that only computers with the key can configure it.");
        igSpacing();
        char label[64];
        snprintf(label, sizeof(label), "Adopt into %s", ui->sys->id);
        if (igButton(label, V2(220, 0))) {
            jcl_node_adopt(n);
        }
        return;
    }
    if (n->state != JCL_NODE_READY) {
        return;
    }

    if (n->config && n->config != ui->form_src) {
        load_form(ui, n->config);
        ui->form_src = n->config;
    }
    if (!n->config) {
        igTextDisabled("Loading config...");
        return;
    }

    ui->stats_tab = false;
    if (igBeginTabBar("tabs", 0)) {
        for (int i = 0; i < ui->cfg.n_tabs; i++) {
            const jcl_dhui_tab_t *t = &ui->cfg.tabs[i];
            if (!igBeginTabItem(t->name, NULL, 0)) {
                continue;
            }
            if (t->draw) t->draw(ui->cfg.user);
            else if (strcmp(t->name, "Network") == 0) tab_network(ui);
            else if (strcmp(t->name, "Stats") == 0) tab_stats(ui);
            else if (strcmp(t->name, "Maintenance") == 0) tab_maintenance(ui);
            igEndTabItem();
        }
        igEndTabBar();
    }
}

/* ------------------------------------------------------------------ */
/* Frame                                                               */

void jcl_dhui_tick(jcl_dhui_t *ui, double now)
{
    ui->now = now;

    blelink_event_t ev;
    while (ui->ble && blelink_poll(ui->ble, &ev)) {
        if (ev.type == BLELINK_EV_ADV) {
            on_adv(ui, &ev);
        } else if (ev.type == BLELINK_EV_ERROR) {
            jcl_dhui_toast(ui, "Bluetooth: %s", ev.msg);
        } else {
            jcl_node_handle_event(&ui->node, &ev);
        }
    }
    jcl_node_tick(&ui->node, now);

    if (ui->reconnect_at > 0 && now >= ui->reconnect_at) {
        ui->reconnect_at = 0;
        if (ui->reconnect_remote) {
            jcl_dhui_connect_remote(ui, ui->reconnect_id, ui->reconnect_name);
        } else {
            connect_to(ui, ui->reconnect_addr, ui->reconnect_name);
        }
    }
    if (ui->stats_tab && ui->node.state == JCL_NODE_READY && now >= ui->next_stats) {
        ui->next_stats = now + STATS_PERIOD_S;
        jcl_node_call(&ui->node, "stats", NULL, on_stats, ui);
    }
}
