#define _POSIX_C_SOURCE 200809L

/*
 * Transport and session state -> the UI store.
 *
 * One direction only, and copied rather than referenced: the UI renders from plain structs it
 * owns, so nothing in src/ui/ ever sees a protobuf or a live transport. mesh_app_run() calls
 * mesh_app_publish_ui_state() every loop turn, which makes this the app's hot path - hence the
 * dirty flags and the ranking cut rather than a full rebuild each time.
 */

#include "inkwell/base/env.h"
#include "inkwell/base/log.h"
#include "inkwell/base/text.h"
#include "inkwell/base/time.h"

#include "app_internal.h"

#include "mesh/i18n/strings.h"

#include "inkwell/runtime/crash.h"
#include "inkwell/runtime/loop.h"
#include "inkwell/runtime/timer.h"
#include "mesh/core/channel_share.h"
#include "mesh/core/contact_share.h"
#include "mesh/core/version.h"
#include "mesh/geo/coords.h"
#include "mesh/proto/meshcore_url.h"
#include "mesh/transport/ble.h"
#include "mesh/transport/serial.h"
#include "mesh/transport/serial_usb.h"
#include "mesh/transport/tcp.h"
#include "mesh/ui/node_detail.h"
#include "mesh/ui/nodes.h"
#include "mesh/ui/preferences.h"
#include "mesh/ui/protocols.h"
#include "mesh/ui/route.h"
#include "mesh/utils/crash.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* A fixed two-second batching window, not a sliding debounce: a busy radio must still
   reach disk. A failed save stays dirty and is retried in the next window. The lifetime totals
   ride the same window: a count per packet would otherwise be a write per packet. */
void mesh_app_flush_ui_cache(struct mesh_app *app) {
    if (app->ui_handshake_cache_dirty && app->ui_handshake_cache_path[0] != '\0') {
        const int result = mesh_ui_store_save(&app->ui_store, app->ui_handshake_cache_path);
        if (result == 0) {
            app->ui_handshake_cache_dirty = false;
        } else {
            inkwell_log_debug("app", "Failed to persist handshake cache: %d", result);
        }
    }
    const int lifetime = mesh_lifetime_flush(&app->lifetime);
    if (lifetime < 0) {
        inkwell_log_debug("app", "Failed to persist the lifetime stats: %d", lifetime);
    }
}

void mesh_app_close_ui_cache_timer(struct mesh_app *app) {
    if (app->ui_cache_timer_armed) {
        inkwell_loop_remove_fd(&app->loop, app->ui_cache_timer_fd);
        inkwell_timer_close(app->ui_cache_timer_fd);
        app->ui_cache_timer_armed = false;
        app->ui_cache_timer_fd = -1;
    }
}

static void mesh_app_schedule_ui_cache(struct mesh_app *app);

static int mesh_app_ui_cache_timer(int fd, uint32_t events, void *userdata) {
    (void)events;
    if (inkwell_timer_read(fd) <= 0) {
        return 0;
    }
    struct mesh_app *app = userdata;
    mesh_app_close_ui_cache_timer(app);
    mesh_app_flush_ui_cache(app);
    mesh_app_schedule_ui_cache(app);
    return 0;
}

static void mesh_app_schedule_ui_cache(struct mesh_app *app) {
    const bool cache = app->ui_handshake_cache_dirty && app->ui_handshake_cache_path[0] != '\0';
    if ((!cache && !mesh_lifetime_dirty(&app->lifetime)) || app->ui_cache_timer_armed) {
        return;
    }
    const int fd = inkwell_timer_open();
    if (fd >= 0) {
        int result =
            inkwell_loop_add_fd(&app->loop, fd, INKWELL_LOOP_IN, mesh_app_ui_cache_timer, app);
        if (result == 0) {
            if (inkwell_timer_arm_once(fd, 2000U) == 0) {
                app->ui_cache_timer_fd = fd;
                app->ui_cache_timer_armed = true;
                return;
            }
            inkwell_loop_remove_fd(&app->loop, fd);
        }
        inkwell_timer_close(fd);
    }
    /* Persistence still works when an event source cannot be allocated. */
    mesh_app_flush_ui_cache(app);
}

/* Compare source state before formatting, ranking and merging it. Exact comparisons avoid
   missed updates from mutation paths that do not yet expose revision counters. Padding can
   cause an extra rebuild, but cannot hide a changed field. Allocation failure keeps the
   uncached path working. Dynamic client status is deliberately rebuilt every publish. */
struct mesh_app_publish_cache {
    bool valid;
    const struct inkcell_i18n_locale *locale;
    uint32_t roster_owner;
    /* Not part of `handshake`: the session's send path is not a field of the handshake status,
       so a drop that changed nothing else in that struct would not republish without this. */
    bool link_up;
    /* Nor is the lifetime stats' count of nodes ever heard, which the handshake carries. */
    uint32_t lifetime_revision;
    struct mesh_handshake_status handshake;
    struct mesh_message_log messages;
    struct mesh_waypoint_book waypoints;
    struct mesh_ui_message_list restored_messages;
    struct mesh_ui_preferences preferences;
    struct mesh_radio_settings settings;
    struct mesh_ui_settings flat_settings;
};

uint8_t mesh_app_primary_channel(const struct mesh_handshake_status *status) {
    if (status == NULL) {
        return 0U;
    }
    for (size_t i = 0; i < status->channel_count && i < MESH_SESSION_MAX_CHANNELS; ++i) {
        if (status->channels[i].role == meshtastic_Channel_Role_PRIMARY) {
            return status->channels[i].index;
        }
    }
    return 0U;
}

/* Resolves a node number to something a human can read, preferring the short name the NodeDB
   gave us and falling back to the Meshtastic-style "!hex" id. */
void mesh_app_format_peer_name(const struct mesh_handshake_status *status, uint32_t node_id,
                               char *out, size_t out_len) {
    if (out == NULL || out_len == 0U) {
        return;
    }

    if (node_id == MESH_MESSAGE_BROADCAST_ADDR) {
        snprintf(out, out_len, "%s", inkcell_str(MESH_STR_PEER_EVERYONE));
        return;
    }

    if (status != NULL) {
        for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
            if (status->nodes[i].node_id != node_id) {
                continue;
            }
            /* The names are already sanitised; the copy still has to respect character
               boundaries because peer_name is far shorter than long_name. */
            if (status->nodes[i].short_name[0] != '\0') {
                inkwell_text_sanitise_str(status->nodes[i].short_name, out, out_len);
                return;
            }
            if (status->nodes[i].long_name[0] != '\0') {
                inkwell_text_sanitise_str(status->nodes[i].long_name, out, out_len);
                return;
            }
            break;
        }
    }

    snprintf(out, out_len, "!%08" PRIx32, node_id);
}

/* A lifetime SET as the UI carries it. The set is capped at MESH_LIFETIME_NODES_MAX, so the
   clamp never bites; it is here so the narrowing is stated rather than assumed. */
static uint32_t mesh_app_lifetime_u32(const struct mesh_lifetime *lifetime,
                                      enum mesh_lifetime_stat stat) {
    const uint64_t value = mesh_lifetime_value(lifetime, stat);
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

/*
 * The nodes in the *whole* roster whose number ends in `last_byte`, up to two - which is all
 * anybody asking needs, because the answer is only ever "one node" or "more than one".
 *
 * Over `status`, the session's own slots, rather than over the rows the UI publishes: the rows
 * carry every slot today, but a byte that looks unique because its other claimant was left off a
 * shorter list is the one way this resolver can name a node confidently and wrongly. Ambiguity
 * is a fact about the mesh, so it is settled where the whole mesh is.
 */
static size_t mesh_app_relay_candidates(const struct mesh_handshake_status *status,
                                        uint8_t last_byte, uint32_t exclude,
                                        const struct mesh_node_summary **first) {
    size_t found = 0U;
    *first = NULL;
    if (status == NULL) {
        return 0U;
    }
    for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
        const struct mesh_node_summary *node = &status->nodes[i];
        if ((uint8_t)(node->node_id & 0xFFU) != last_byte) {
            continue;
        }
        if (exclude != 0U && node->node_id == exclude) {
            continue; /* it cannot have relayed a packet it is the far end of */
        }
        if (found == 0U) {
            *first = node;
        }
        if (++found > 1U) {
            break; /* two is as much as "more than one" needs */
        }
    }
    return found;
}

bool mesh_app_relay_byte_is_ambiguous(const struct mesh_handshake_status *status,
                                      uint8_t last_byte) {
    const struct mesh_node_summary *first = NULL;
    return mesh_app_relay_candidates(status, last_byte, 0U, &first) > 1U;
}

/* The one node whose key starts with `hash`, or 0 for none or several. */
static uint32_t mesh_app_path_node(const struct mesh_handshake_status *status, const uint8_t *hash,
                                   size_t len) {
    uint32_t found = 0U;
    for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
        const struct mesh_node_summary *node = &status->nodes[i];
        if (node->public_key_len >= len && memcmp(node->public_key, hash, len) == 0) {
            if (found != 0U) {
                return 0U;
            }
            found = node->node_id;
        }
    }
    return found;
}

_Static_assert(MESH_UI_NODE_PATH_HOPS == MESH_NODE_PATH_HOPS_SHOWN &&
                   MESH_UI_NODE_PATH_BYTES == MESH_NODE_PATH_BYTES,
               "a stored route is the same size either side of the publish");

/* A MeshCore contact's stored route, each shown hop named over the whole roster. */
static void mesh_app_copy_path(const struct mesh_handshake_status *status,
                               const struct mesh_node_summary *src,
                               struct mesh_ui_node_summary *dst) {
    dst->path_state = src->path_state;
    dst->path_hops = src->path_hops;
    dst->path_width = src->path_width;
    memcpy(dst->path, src->path, sizeof dst->path);
    memset(dst->path_node, 0, sizeof dst->path_node);
    if (src->path_state != MESH_NODE_PATH_KNOWN || src->path_width == 0U ||
        src->path_width > MESH_TRACEROUTE_HASH_MAX) {
        return;
    }
    for (uint8_t i = 0; i < src->path_hops && i < MESH_NODE_PATH_HOPS_SHOWN; ++i) {
        dst->path_node[i] =
            mesh_app_path_node(status, src->path + (size_t)i * src->path_width, src->path_width);
    }
}

/* The last-byte form of the same question; see app_internal.h for the ambiguity rule. */
void mesh_app_format_relay_name(const struct mesh_handshake_status *status, uint8_t last_byte,
                                uint32_t origin, int origin_hops, char *out, size_t out_len) {
    if (out == NULL || out_len == 0U) {
        return;
    }
    out[0] = '\0';

    if (last_byte == 0U) {
        return; /* upstream's NO_RELAY_NODE: the firmware named nobody */
    }

    /*
     * The byte is the sender's own, which is the firmware saying nothing carried this: a node
     * stamps itself into relay_node as it transmits, so a packet heard straight from its sender
     * names that sender. There is nothing to say and a chip saying it would be on most of the
     * transcript.
     *
     * Unless the hop count contradicts it. A packet that took at least one hop *was* relayed by
     * definition, so a byte matching the sender there is a collision - some other node ending in
     * the same byte carried it - and reading it as "straight from them" would hide the one relay
     * the reader could have been told about. `origin_hops` is negative when the firmware did not
     * say, which is not zero: see mesh_message's has_hops_away.
     */
    if (origin != 0U && (uint8_t)(origin & 0xFFU) == last_byte && origin_hops <= 0) {
        return;
    }

    /*
     * A packet we know travelled was not relayed by the node it came from, whatever the byte
     * says, so the sender is struck off the candidates rather than left in to be named. Without
     * this the row would answer "relayed by" with the sender's own name, which is the one
     * answer the hop count above it has already ruled out.
     */
    const uint32_t exclude = origin_hops > 0 ? origin : 0U;

    const struct mesh_node_summary *match = NULL;
    if (mesh_app_relay_candidates(status, last_byte, exclude, &match) != 1U) {
        match = NULL; /* none, or more than one, and a byte names neither */
    }

    if (match != NULL && match->short_name[0] != '\0') {
        inkwell_text_sanitise_str(match->short_name, out, out_len);
        return;
    }
    if (match != NULL && match->long_name[0] != '\0') {
        inkwell_text_sanitise_str(match->long_name, out, out_len);
        return;
    }
    inkcell_str_format(out, out_len, MESH_STR_NODE_VAL_RELAY_HEX, (unsigned)last_byte);
}

/* Position, device metrics, environment and the four sensor groups, from the session's structs
   into the UI's twins.
   Field by field rather than a memcpy: the two declarations are deliberately independent (the
   UI half must stay free of nanopb), so nothing but this function keeps them in step. */
static void mesh_app_copy_node_detail(const struct mesh_node_summary *src,
                                      struct mesh_ui_node_summary *dst) {
    dst->position.valid = src->position.valid;
    dst->position.latitude_i = src->position.latitude_i;
    dst->position.longitude_i = src->position.longitude_i;
    dst->position.has_altitude = src->position.has_altitude;
    dst->position.altitude = src->position.altitude;
    dst->position.time = src->position.time;
    dst->position.received = src->position.received;
    dst->position.sats_in_view = src->position.sats_in_view;
    dst->position.precision_bits = src->position.precision_bits;

    dst->metrics.valid = src->metrics.valid;
    dst->metrics.time = src->metrics.time;
    dst->metrics.has_battery = src->metrics.has_battery;
    dst->metrics.battery_level = src->metrics.battery_level;
    dst->metrics.has_voltage = src->metrics.has_voltage;
    dst->metrics.voltage = src->metrics.voltage;
    dst->metrics.has_channel_utilization = src->metrics.has_channel_utilization;
    dst->metrics.channel_utilization = src->metrics.channel_utilization;
    dst->metrics.has_air_util_tx = src->metrics.has_air_util_tx;
    dst->metrics.air_util_tx = src->metrics.air_util_tx;
    dst->metrics.has_uptime = src->metrics.has_uptime;
    dst->metrics.uptime_seconds = src->metrics.uptime_seconds;

    dst->environment.valid = src->environment.valid;
    dst->environment.time = src->environment.time;
    dst->environment.has_temperature = src->environment.has_temperature;
    dst->environment.temperature = src->environment.temperature;
    dst->environment.has_humidity = src->environment.has_humidity;
    dst->environment.relative_humidity = src->environment.relative_humidity;
    dst->environment.has_pressure = src->environment.has_pressure;
    dst->environment.barometric_pressure = src->environment.barometric_pressure;
    dst->environment.has_iaq = src->environment.has_iaq;
    dst->environment.iaq = src->environment.iaq;
    dst->environment.has_lux = src->environment.has_lux;
    dst->environment.lux = src->environment.lux;
    dst->environment.has_voltage = src->environment.has_voltage;
    dst->environment.voltage = src->environment.voltage;
    dst->environment.has_current = src->environment.has_current;
    dst->environment.current = src->environment.current;

    dst->power.valid = src->power.valid;
    dst->power.time = src->power.time;
    for (size_t ch = 0; ch < sizeof dst->power.channel / sizeof dst->power.channel[0]; ++ch) {
        dst->power.channel[ch].has_voltage = src->power.channel[ch].has_voltage;
        dst->power.channel[ch].voltage = src->power.channel[ch].voltage;
        dst->power.channel[ch].has_current = src->power.channel[ch].has_current;
        dst->power.channel[ch].current = src->power.channel[ch].current;
    }

    dst->air_quality.valid = src->air_quality.valid;
    dst->air_quality.time = src->air_quality.time;
    dst->air_quality.has_pm10 = src->air_quality.has_pm10;
    dst->air_quality.pm10_standard = src->air_quality.pm10_standard;
    dst->air_quality.has_pm25 = src->air_quality.has_pm25;
    dst->air_quality.pm25_standard = src->air_quality.pm25_standard;
    dst->air_quality.has_pm100 = src->air_quality.has_pm100;
    dst->air_quality.pm100_standard = src->air_quality.pm100_standard;
    dst->air_quality.has_co2 = src->air_quality.has_co2;
    dst->air_quality.co2 = src->air_quality.co2;
    dst->air_quality.has_voc_index = src->air_quality.has_voc_index;
    dst->air_quality.voc_index = src->air_quality.voc_index;
    dst->air_quality.has_nox_index = src->air_quality.has_nox_index;
    dst->air_quality.nox_index = src->air_quality.nox_index;

    dst->health.valid = src->health.valid;
    dst->health.time = src->health.time;
    dst->health.has_heart_bpm = src->health.has_heart_bpm;
    dst->health.heart_bpm = src->health.heart_bpm;
    dst->health.has_spo2 = src->health.has_spo2;
    dst->health.spo2 = src->health.spo2;
    dst->health.has_temperature = src->health.has_temperature;
    dst->health.temperature = src->health.temperature;

    dst->host.valid = src->host.valid;
    dst->host.time = src->host.time;
    dst->host.has_uptime = src->host.has_uptime;
    dst->host.uptime_seconds = src->host.uptime_seconds;
    dst->host.has_freemem = src->host.has_freemem;
    dst->host.freemem_kib = src->host.freemem_kib;
    dst->host.has_diskfree = src->host.has_diskfree;
    dst->host.diskfree_mib = src->host.diskfree_mib;
    dst->host.has_load = src->host.has_load;
    dst->host.load1 = src->host.load1;
    dst->host.load5 = src->host.load5;
    dst->host.load15 = src->host.load15;

    dst->relay.valid = src->relay.valid;
    dst->relay.time = src->relay.time;
    dst->relay.uptime_seconds = src->relay.uptime_seconds;
    dst->relay.tx_queue_len = src->relay.tx_queue_len;
    dst->relay.noise_floor = src->relay.noise_floor;
    dst->relay.last_rssi = src->relay.last_rssi;
    dst->relay.last_snr = src->relay.last_snr;
    dst->relay.packets_recv = src->relay.packets_recv;
    dst->relay.packets_sent = src->relay.packets_sent;
    dst->relay.recv_flood = src->relay.recv_flood;
    dst->relay.recv_direct = src->relay.recv_direct;
    dst->relay.sent_flood = src->relay.sent_flood;
    dst->relay.sent_direct = src->relay.sent_direct;
    dst->relay.flood_dups = src->relay.flood_dups;
    dst->relay.direct_dups = src->relay.direct_dups;
    dst->relay.air_time_secs = src->relay.air_time_secs;
    dst->relay.err_events = src->relay.err_events;
    dst->relay.has_rx_air_time = src->relay.has_rx_air_time;
    dst->relay.rx_air_time_secs = src->relay.rx_air_time_secs;
    dst->relay.has_recv_errors = src->relay.has_recv_errors;
    dst->relay.recv_errors = src->relay.recv_errors;
    dst->relay.has_posts = src->relay.has_posts;
    dst->relay.posted = src->relay.posted;
    dst->relay.post_pushes = src->relay.post_pushes;

    dst->neighbors.valid = src->neighbors.valid;
    dst->neighbors.time = src->neighbors.time;
    dst->neighbors.broadcast_interval_secs = src->neighbors.broadcast_interval_secs;
    dst->neighbors.count = src->neighbors.count > MESH_UI_MAX_NEIGHBORS
                               ? (uint8_t)MESH_UI_MAX_NEIGHBORS
                               : src->neighbors.count;
    for (uint8_t n = 0; n < dst->neighbors.count; ++n) {
        dst->neighbors.entries[n].node_id = src->neighbors.entries[n].node_id;
        dst->neighbors.entries[n].snr = src->neighbors.entries[n].snr;
    }
}

/*
 * The same copy the other way, for the roster the last run left on disk. Only the fields the
 * cache actually persists are restored - position, metrics, environment and the four sensor
 * groups come back through their own keys - so a node returns as what we knew, not as a blank
 * with a name.
 */
static void mesh_app_restore_node(const struct mesh_ui_node_summary *src,
                                  struct mesh_node_summary *dst) {
    memset(dst, 0, sizeof *dst);
    dst->node_id = src->node_id;
    (void)inkwell_str_copy(dst->long_name, sizeof dst->long_name, src->long_name);
    (void)inkwell_str_copy(dst->short_name, sizeof dst->short_name, src->short_name);
    (void)inkwell_str_copy(dst->user_id, sizeof dst->user_id, src->user_id);
    dst->has_user = src->has_user;
    dst->in_nodedb = src->in_nodedb;
    dst->last_heard = src->last_heard;
    dst->snr = src->snr;
    dst->snr_time = src->snr_time;
    dst->has_rssi = src->has_rssi;
    dst->rx_rssi = src->rx_rssi;
    dst->rssi_time = src->rssi_time;
    dst->via_mqtt = src->via_mqtt;
    dst->has_hops_away = src->has_hops_away;
    dst->hops_away = src->hops_away;
    dst->hw_model = src->hw_model;
    dst->role = src->role;
    dst->is_licensed = src->is_licensed;
    dst->is_unmessagable = src->is_unmessagable;
    dst->public_key_len = src->public_key_len > sizeof dst->public_key
                              ? (uint8_t)sizeof dst->public_key
                              : src->public_key_len;
    memcpy(dst->public_key, src->public_key, dst->public_key_len);
    dst->key_verified = src->key_verified;
    dst->is_favorite = src->is_favorite;
    dst->is_ignored = src->is_ignored;
    dst->is_muted = src->is_muted;
    dst->channel = src->channel;

    dst->position.valid = src->position.valid;
    dst->position.latitude_i = src->position.latitude_i;
    dst->position.longitude_i = src->position.longitude_i;
    dst->position.has_altitude = src->position.has_altitude;
    dst->position.altitude = src->position.altitude;
    dst->position.time = src->position.time;
    dst->position.received = src->position.received;
    dst->position.sats_in_view = src->position.sats_in_view;
    dst->position.precision_bits = src->position.precision_bits;

    dst->metrics.valid = src->metrics.valid;
    dst->metrics.time = src->metrics.time;
    dst->metrics.has_battery = src->metrics.has_battery;
    dst->metrics.battery_level = src->metrics.battery_level;
    dst->metrics.has_voltage = src->metrics.has_voltage;
    dst->metrics.voltage = src->metrics.voltage;
    dst->metrics.has_channel_utilization = src->metrics.has_channel_utilization;
    dst->metrics.channel_utilization = src->metrics.channel_utilization;
    dst->metrics.has_air_util_tx = src->metrics.has_air_util_tx;
    dst->metrics.air_util_tx = src->metrics.air_util_tx;
    dst->metrics.has_uptime = src->metrics.has_uptime;
    dst->metrics.uptime_seconds = src->metrics.uptime_seconds;

    dst->environment.valid = src->environment.valid;
    dst->environment.time = src->environment.time;
    dst->environment.has_temperature = src->environment.has_temperature;
    dst->environment.temperature = src->environment.temperature;
    dst->environment.has_humidity = src->environment.has_humidity;
    dst->environment.relative_humidity = src->environment.relative_humidity;
    dst->environment.has_pressure = src->environment.has_pressure;
    dst->environment.barometric_pressure = src->environment.barometric_pressure;
    dst->environment.has_iaq = src->environment.has_iaq;
    dst->environment.iaq = src->environment.iaq;
    dst->environment.has_lux = src->environment.has_lux;
    dst->environment.lux = src->environment.lux;
    dst->environment.has_voltage = src->environment.has_voltage;
    dst->environment.voltage = src->environment.voltage;
    dst->environment.has_current = src->environment.has_current;
    dst->environment.current = src->environment.current;

    dst->power.valid = src->power.valid;
    dst->power.time = src->power.time;
    for (size_t ch = 0; ch < sizeof dst->power.channel / sizeof dst->power.channel[0]; ++ch) {
        dst->power.channel[ch].has_voltage = src->power.channel[ch].has_voltage;
        dst->power.channel[ch].voltage = src->power.channel[ch].voltage;
        dst->power.channel[ch].has_current = src->power.channel[ch].has_current;
        dst->power.channel[ch].current = src->power.channel[ch].current;
    }

    dst->air_quality.valid = src->air_quality.valid;
    dst->air_quality.time = src->air_quality.time;
    dst->air_quality.has_pm10 = src->air_quality.has_pm10;
    dst->air_quality.pm10_standard = src->air_quality.pm10_standard;
    dst->air_quality.has_pm25 = src->air_quality.has_pm25;
    dst->air_quality.pm25_standard = src->air_quality.pm25_standard;
    dst->air_quality.has_pm100 = src->air_quality.has_pm100;
    dst->air_quality.pm100_standard = src->air_quality.pm100_standard;
    dst->air_quality.has_co2 = src->air_quality.has_co2;
    dst->air_quality.co2 = src->air_quality.co2;
    dst->air_quality.has_voc_index = src->air_quality.has_voc_index;
    dst->air_quality.voc_index = src->air_quality.voc_index;
    dst->air_quality.has_nox_index = src->air_quality.has_nox_index;
    dst->air_quality.nox_index = src->air_quality.nox_index;

    dst->health.valid = src->health.valid;
    dst->health.time = src->health.time;
    dst->health.has_heart_bpm = src->health.has_heart_bpm;
    dst->health.heart_bpm = src->health.heart_bpm;
    dst->health.has_spo2 = src->health.has_spo2;
    dst->health.spo2 = src->health.spo2;
    dst->health.has_temperature = src->health.has_temperature;
    dst->health.temperature = src->health.temperature;

    dst->host.valid = src->host.valid;
    dst->host.time = src->host.time;
    dst->host.has_uptime = src->host.has_uptime;
    dst->host.uptime_seconds = src->host.uptime_seconds;
    dst->host.has_freemem = src->host.has_freemem;
    dst->host.freemem_kib = src->host.freemem_kib;
    dst->host.has_diskfree = src->host.has_diskfree;
    dst->host.diskfree_mib = src->host.diskfree_mib;
    dst->host.has_load = src->host.has_load;
    dst->host.load1 = src->host.load1;
    dst->host.load5 = src->host.load5;
    dst->host.load15 = src->host.load15;

    dst->relay.valid = src->relay.valid;
    dst->relay.time = src->relay.time;
    dst->relay.uptime_seconds = src->relay.uptime_seconds;
    dst->relay.tx_queue_len = src->relay.tx_queue_len;
    dst->relay.noise_floor = src->relay.noise_floor;
    dst->relay.last_rssi = src->relay.last_rssi;
    dst->relay.last_snr = src->relay.last_snr;
    dst->relay.packets_recv = src->relay.packets_recv;
    dst->relay.packets_sent = src->relay.packets_sent;
    dst->relay.recv_flood = src->relay.recv_flood;
    dst->relay.recv_direct = src->relay.recv_direct;
    dst->relay.sent_flood = src->relay.sent_flood;
    dst->relay.sent_direct = src->relay.sent_direct;
    dst->relay.flood_dups = src->relay.flood_dups;
    dst->relay.direct_dups = src->relay.direct_dups;
    dst->relay.air_time_secs = src->relay.air_time_secs;
    dst->relay.err_events = src->relay.err_events;
    dst->relay.has_rx_air_time = src->relay.has_rx_air_time;
    dst->relay.rx_air_time_secs = src->relay.rx_air_time_secs;
    dst->relay.has_recv_errors = src->relay.has_recv_errors;
    dst->relay.recv_errors = src->relay.recv_errors;
    dst->relay.has_posts = src->relay.has_posts;
    dst->relay.posted = src->relay.posted;
    dst->relay.post_pushes = src->relay.post_pushes;

    dst->neighbors.valid = src->neighbors.valid;
    dst->neighbors.time = src->neighbors.time;
    dst->neighbors.broadcast_interval_secs = src->neighbors.broadcast_interval_secs;
    dst->neighbors.count = src->neighbors.count > MESH_NODE_MAX_NEIGHBORS
                               ? (uint8_t)MESH_NODE_MAX_NEIGHBORS
                               : src->neighbors.count;
    for (uint8_t n = 0; n < dst->neighbors.count; ++n) {
        dst->neighbors.entries[n].node_id = src->neighbors.entries[n].node_id;
        dst->neighbors.entries[n].snr = src->neighbors.entries[n].snr;
    }
}

/*
 * Hands the roster the last run persisted to the session, before any radio is attached. Without
 * it the roster would outlive a reconnect but not a restart, and the client would still forget
 * a node the moment the radio's 80-entry NodeDB did. The radio's own replay lands on top of
 * this a few seconds later and corrects whatever has changed since.
 */
void mesh_app_seed_nodes_from_cache(struct mesh_app *app) {
    if (app == NULL || !app->ui_store.handshake_valid) {
        return;
    }
    const struct mesh_ui_handshake_state *cached = &app->ui_store.handshake;
    /* Whose roster this is, before the nodes themselves: a radio other than this one must clear
       it on its first MyNodeInfo rather than merge its mesh into ours. */
    if (cached->roster_owner != 0U) {
        mesh_session_set_roster_owner(&app->session, cached->roster_owner);
    } else if (cached->has_my_info) {
        mesh_session_set_roster_owner(&app->session, cached->my_info.node_num);
    }
    uint32_t seeded = 0U;
    for (uint32_t i = 0; i < cached->node_count && i < MESH_UI_MAX_HANDSHAKE_NODES; ++i) {
        if (cached->nodes[i].node_id == 0U) {
            continue;
        }
        struct mesh_node_summary node;
        mesh_app_restore_node(&cached->nodes[i], &node);
        mesh_session_seed_node(&app->session, &node);
        ++seeded;
    }
    if (seeded > 0U) {
        inkwell_log_info("app", "Restored %" PRIu32 " node%s from the cached roster", seeded,
                         seeded == 1U ? "" : "s");
    }
    /* What the roster already knew before any radio was attached. Without this baseline the
       first sync of every launch would read a cache full of orphans as news and say so. */
    app->ui_nodes_off_radio_seen = mesh_session_forgettable_nodes(&app->session, true);
}

/* Lower is more important; see the ranking comment in mesh_app_publish_ui_state(). */
unsigned mesh_app_node_rank(const struct mesh_node_summary *node, uint32_t my_node,
                            const struct mesh_message_log *log,
                            const struct mesh_ui_preferences *prefs) {
    if (my_node != 0U && node->node_id == my_node) {
        return 0U;
    }
    /* A pinned node outranks even someone you are mid-conversation with: pinning is the user
       saying "keep this one where I can see it", and it is also what keeps a quiet node at the
       top of the list, and inside the session's roster, when the mesh is busy. */
    if (node->is_favorite) {
        return 1U;
    }
    /*
     * A radio of our own that we are not connected to right now. is_favorite lives in the
     * connected radio's NodeDB and is resolved per receiver, so a pin only ever teaches the
     * radio it was made on: move the Brick from one of your nodes to another and the node you
     * just unplugged arrives on the new radio as an ordinary stranger, ranked by last_heard,
     * sunk under every stranger heard since on a busy mesh. The client remembers its own
     * hardware instead (mesh_ui_preferences_note_radio), which needs no admin write and cannot
     * disagree with what "favorite" means on the radio.
     */
    if (mesh_ui_preferences_knows_radio(prefs, node->node_id)) {
        return 2U;
    }
    if (log != NULL) {
        for (size_t i = 0; i < log->count; ++i) {
            const struct mesh_message *message = mesh_message_log_at(log, i);
            if (message == NULL) {
                continue;
            }
            if (message->from == node->node_id || message->to == node->node_id) {
                return 3U;
            }
        }
    }
    return node->via_mqtt ? 5U : 4U;
}

/* Copies the newest MESH_UI_MAX_MESSAGES entries out of the transport ring into the store,
   merged with whatever history was restored from the cache at startup. */
/*
 * Copies the session's waypoint book into the store, resolving each sharer's name and whether
 * this client may withdraw the place.
 *
 * Both derived fields need our own node number, which is why they are settled here rather than
 * in a screen: `editable` decides whether the delete row offers to withdraw a place from the
 * mesh or only to stop showing it, and a screen that worked that out itself would be a second
 * opinion about it beside mesh_session_forget_waypoint()'s.
 */
static void mesh_app_publish_waypoints(struct mesh_app *app,
                                       const struct mesh_handshake_status *status) {
    const struct mesh_waypoint_book *book = mesh_session_waypoints(&app->session);
    if (book == NULL) {
        return;
    }
    const uint32_t me = status->has_my_info ? status->my_info.my_node_num : 0U;

    struct mesh_ui_waypoint_list list;
    memset(&list, 0, sizeof list);
    list.dropped = book->dropped;
    for (size_t i = 0; i < book->count && list.count < MESH_UI_MAX_WAYPOINTS; ++i) {
        const struct mesh_waypoint *source = mesh_waypoint_book_at(book, i);
        if (source == NULL) {
            continue;
        }
        struct mesh_ui_waypoint *target = &list.entries[list.count];
        target->id = source->id;
        target->latitude_i = source->latitude_i;
        target->longitude_i = source->longitude_i;
        target->has_coords = source->has_coords;
        target->expire = source->expire;
        target->locked_to = source->locked_to;
        target->icon = source->icon;
        target->from = source->from;
        target->heard = source->heard;
        target->channel = source->channel;
        target->ours = source->ours || (me != 0U && source->from == me);
        target->editable = (source->locked_to == 0U) || (me != 0U && source->locked_to == me);
        inkwell_str_copy(target->name, sizeof target->name, source->name);
        inkwell_str_copy(target->description, sizeof target->description, source->description);
        if (source->from != 0U) {
            mesh_app_format_peer_name(status, source->from, target->from_name,
                                      sizeof target->from_name);
        }
        list.count++;
    }

    mesh_ui_store_set_waypoints(&app->ui_store, &list);
}

/*
 * The open conversation's deep window: the card's transcript, with this session on top of it.
 *
 * Read from the card once, when the reader opens a conversation, and kept current after that by
 * folding the flat list into what is already in the store. That split is the whole design: the
 * archive is the expensive half and changes only when the reader moves, and the live half
 * changes constantly and is already in RAM. Re-reading the file every publish would put a card
 * read on the client's hot path for a file that has not changed.
 *
 * Nothing here runs for the all-traffic view, which is several conversations at once and has no
 * window by definition - mesh_ui_store_message_view() hands that screen the flat list.
 */
static void mesh_app_publish_thread(struct mesh_app *app, bool messages_changed) {
    const struct mesh_ui_nav *nav = &app->ui_store.nav;

    if (!nav->thread_open || nav->inbox) {
        /* Left the thread, so the window goes rather than being left to go stale. `valid` is
           tested first so the ordinary case - no thread open - costs a bool rather than a
           comparison of the largest record this client has. */
        if (app->ui_store.thread.valid) {
            mesh_ui_store_set_thread(&app->ui_store, NULL);
        }
        return;
    }

    const bool is_channel = (nav->target_node == MESH_MESSAGE_BROADCAST_ADDR);
    const uint8_t kind =
        is_channel ? (uint8_t)MESH_UI_CONVERSATION_CHANNEL : (uint8_t)MESH_UI_CONVERSATION_DIRECT;
    const uint32_t node = is_channel ? 0U : nav->target_node;
    const uint8_t channel = is_channel ? nav->target_channel : 0U;

    /*
     * Whether the window already in the store is a window over this conversation - asked of the
     * window rather than of a note the app kept beside it, because that note would be a second
     * opinion about which conversation is loaded and free to disagree with the record itself.
     * It also means anything that empties the window (a conversation deleted, say) is
     * automatically a re-read here rather than something that has to remember to say so.
     */
    const struct mesh_ui_thread *held = &app->ui_store.thread;
    const bool same =
        held->valid && held->kind == kind && held->node == node && held->channel == channel;

    /*
     * Nothing to do when the reader has not moved and no message has. This is the ordinary
     * publish - the loop turns for a node reporting, a position arriving, a tick - and without
     * the test each of them would copy, merge and compare a window of 256 messages to arrive
     * back where it started.
     */
    if (same && !messages_changed) {
        return;
    }

    /* On the stack rather than a field on the app, because it is the largest record this client
       has and the app would then hold a third copy of it beside the store's and the snapshot's.
       The client is single-threaded with the main thread's stack under it, which is the same
       reason store_file.c reads a cache into one. */
    /* Static, as every record publishing builds: too large for a handheld's stack. */
    static struct mesh_ui_thread window;
    if (same) {
        window = app->ui_store.thread;
    } else {
        const int result =
            mesh_ui_archive_load_thread(&app->ui_archive, kind, node, channel, &window);
        if (result < 0) {
            /* The card could not be read. An empty *valid* window rather than none, so the
               conversation still draws from this session's traffic and the failed read is not
               retried on every message that arrives. */
            inkwell_log_debug("app", "Could not read the transcript for this conversation: %d",
                              result);
            memset(&window, 0, sizeof window);
            window.kind = kind;
            window.node = node;
            window.channel = channel;
            window.valid = true;
        }
        if (!window.valid) {
            /* There is no archive at all - no directory to write one in. Nothing to merge into,
               so the store is told it has no window and every screen falls back to the flat
               list, which is exactly what this client did before there was a card to read. */
            if (app->ui_store.thread.valid) {
                mesh_ui_store_set_thread(&app->ui_store, NULL);
            }
            return;
        }
    }

    mesh_ui_thread_merge(&window, &app->ui_store.messages);
    mesh_ui_store_set_thread(&app->ui_store, &window);
}

/*
 * The card's half of what the client has been watching: this publish's readings out, and one
 * node's saved trend back in when the reader opens its detail screen.
 *
 * The same split as the transcript next door, for the same reason. The write is the cheap half
 * and runs every publish, because a reading that reached disk only at a clean exit would be a
 * reading that usually did not - `deploy-stop` sends SIGKILL and a battery can be pulled. The
 * read is the expensive half and runs when the reader moves, because only one node's trend is
 * ever drawn and the file has not changed in between.
 *
 * The read *replaces* what the history holds for that node rather than folding into it, which is
 * exactly what the write above makes safe: the log already holds this run's readings, so there
 * is nothing in the slot the card does not have. mesh/ui/store_trends.h has the rest of it.
 */
static void mesh_app_publish_trends(struct mesh_app *app) {
    /* A swap takes the files with it, because a node number means something different on the
       other radio's mesh - the store's history is dropped for the same reason and at the same
       moment. Whatever was restored from the old radio's log goes with them. */
    if (mesh_ui_trends_note_radio(&app->ui_trends, app->ui_store.handshake.roster_owner)) {
        app->ui_trend_node = 0U;
    }
    (void)mesh_ui_trends_append(&app->ui_trends, &app->ui_store.history);

    const struct mesh_ui_nav *nav = &app->ui_store.nav;
    /*
     * The screen is checked as well as the flag, which is the rule nav.c states where it takes a
     * press: `node_detail_open` says where the Nodes tab is *standing*, not what the reader is
     * looking at, and a shoulder walks off the tab with the detail still open behind it. Without
     * the screen, a node whose slot was evicted while the reader was on another tab would come
     * back to a detail this still thinks is loaded, and so to a trend that is no longer there.
     */
    const uint32_t open =
        (nav->screen == MESH_UI_SCREEN_NODES && nav->node_detail_open) ? nav->node_detail_node : 0U;
    /*
     * Asked of the node rather than of a flag, so leaving a detail screen and coming back to the
     * same node is not a re-read, and moving to another node is. A read that failed is not
     * retried on every publish either: the reader has moved on by the time it would matter, and
     * the live history is what the screen falls back to.
     */
    if (open == app->ui_trend_node) {
        return;
    }
    app->ui_trend_node = open;
    if (open == 0U) {
        return;
    }
    const int restored = mesh_ui_trends_restore(&app->ui_trends, open, &app->ui_store.history,
                                                (uint32_t)app->ui_store.now_ms);
    if (restored < 0) {
        inkwell_log_debug("app", "Could not read the trend log for this node: %d", restored);
    }
}

static void mesh_app_publish_messages(struct mesh_app *app,
                                      const struct mesh_handshake_status *status) {
    const struct mesh_message_log *log = mesh_session_messages(&app->session);
    if (log == NULL) {
        return;
    }

    /* Static, as every record publishing builds: too large for a handheld's stack. */
    static struct mesh_ui_message_list live;
    memset(&live, 0, sizeof(live));
    live.dropped = log->dropped;

    /* The ring holds more than the UI carries; take the newest tail of it. */
    size_t first = (log->count > MESH_UI_MAX_MESSAGES) ? log->count - MESH_UI_MAX_MESSAGES : 0U;
    for (size_t i = first; i < log->count; ++i) {
        const struct mesh_message *source = mesh_message_log_at(log, i);
        if (source == NULL) {
            continue;
        }

        struct mesh_ui_message *target = &live.entries[live.count];
        const bool outbound = (source->direction == MESH_MESSAGE_OUTBOUND);
        target->packet_id = source->packet_id;
        target->peer = outbound ? source->to : source->from;
        target->rx_time = source->rx_time;
        target->channel = source->channel;
        target->direction = source->direction;
        target->kind = source->kind;
        target->ack = source->ack;
        target->ack_error = source->ack_error;
        target->broadcast = (source->to == MESH_MESSAGE_BROADCAST_ADDR);
        target->pki_encrypted = source->pki_encrypted;
        target->reply_id = source->reply_id;
        target->is_reaction = source->is_reaction;
        mesh_app_format_peer_name(status, target->peer, target->peer_name,
                                  sizeof(target->peer_name));
        /* Against `source->from` either way, which for one of ours is our own radio: a send
           that went straight out to the mesh names nobody, exactly as a message heard direct
           from its sender does. */
        mesh_app_format_relay_name(status, source->relay_node, source->from,
                                   source->has_hops_away ? (int)source->hops_away : -1,
                                   target->relay_name, sizeof(target->relay_name));
        snprintf(target->text, sizeof(target->text), "%s", source->text);
        live.count++;
    }

    /*
     * The card's copy, written from the *live* half and never from the merged list below.
     *
     * The merged list carries the history restored at startup, which the run that heard it
     * already archived; appending that would grow every conversation's file by the whole of
     * itself once per launch. mesh/ui/store_archive.h states the rule; this is the one call
     * site that has to honour it.
     */
    (void)mesh_ui_archive_append(&app->ui_archive, &live);

    static struct mesh_ui_message_list list;
    mesh_ui_message_list_merge(&app->ui_messages_cached, &live, &list);

    mesh_ui_update_flags prev_flags = app->ui_store.pending_flags;
    mesh_ui_store_set_messages(&app->ui_store, &list);
    if (app->ui_handshake_cache_path[0] != '\0' &&
        (app->ui_store.pending_flags & MESH_UI_UPDATE_MESSAGES) != 0U &&
        (prev_flags & MESH_UI_UPDATE_MESSAGES) == 0U) {
        app->ui_handshake_cache_dirty = true;
    }
}

/*
 * A traceroute, from the protobuf's shape into the one the UI draws. RouteDiscovery gives the
 * *intermediate* nodes and a parallel array of link SNRs; what a reader wants is the whole
 * path with a reading against each stop it reached. So this stitches the ends on - us at the
 * front going out, the target at the front coming back - resolves every hop to a name, and
 * pairs hop i with snr[i - 1], the link that got the packet there.
 *
 * The SNR array is normally one longer than the route (one reading per link, not per node),
 * but a firmware that disagrees must not make us read off the end, so each pairing is bounds
 * checked rather than assumed.
 */
static uint8_t mesh_app_flatten_route(const struct mesh_handshake_status *status,
                                      uint32_t first_node, const uint32_t *route,
                                      uint8_t route_count, const int8_t *snr, uint8_t snr_count,
                                      const uint8_t (*hashes)[MESH_TRACEROUTE_HASH_MAX],
                                      uint8_t hash_size, uint32_t last_node,
                                      struct mesh_ui_traceroute_hop *out) {
    uint8_t count = 0U;
    /* The path is first_node, then every node that forwarded it, then the far end. */
    uint32_t path[MESH_UI_TRACEROUTE_MAX_HOPS];
    /* Which route entry each stop came from, for a MeshCore hop named only by its bytes. */
    int from_route[MESH_UI_TRACEROUTE_MAX_HOPS];
    from_route[count] = -1;
    path[count++] = first_node;
    for (uint8_t i = 0; i < route_count && count < MESH_UI_TRACEROUTE_MAX_HOPS - 1U; ++i) {
        from_route[count] = (int)i;
        path[count++] = route[i];
    }
    from_route[count] = -1;
    path[count++] = last_node;

    for (uint8_t i = 0; i < count; ++i) {
        struct mesh_ui_traceroute_hop *hop = &out[i];
        memset(hop, 0, sizeof *hop);
        hop->node_id = path[i];
        if (path[i] == 0U && from_route[i] >= 0 && hash_size > 0U &&
            hash_size <= MESH_TRACEROUTE_HASH_MAX) {
            /* A repeater the roster cannot name alone: the bytes the packet named it by, as a
               relay chip draws the one byte Meshtastic's header gives. */
            char hex[2U * MESH_TRACEROUTE_HASH_MAX + 1U];
            for (uint8_t b = 0; b < hash_size; ++b) {
                snprintf(hex + 2U * b, sizeof hex - 2U * b, "%02x", hashes[from_route[i]][b]);
            }
            inkcell_str_format(hop->name, sizeof hop->name, MESH_STR_NODE_VAL_HASH_HEX, hex);
        } else {
            mesh_app_format_peer_name(status, path[i], hop->name, sizeof hop->name);
        }
        /* The first stop is the sender: nothing carried the packet *to* it. */
        if (i > 0U && (uint8_t)(i - 1U) < snr_count) {
            hop->has_snr = true;
            hop->snr_quarter_db = snr[i - 1U];
        }
    }
    return count;
}

void mesh_app_flatten_traceroute(const struct mesh_handshake_status *status,
                                 const struct mesh_traceroute *src, uint32_t my_node,
                                 struct mesh_ui_traceroute *dst) {
    memset(dst, 0, sizeof *dst);
    if (src == NULL || src->state == MESH_TRACEROUTE_IDLE) {
        return;
    }
    dst->state = src->state;
    dst->target = src->target;
    dst->completed = src->completed;
    if (src->state != MESH_TRACEROUTE_DONE) {
        return;
    }
    dst->forward_count = mesh_app_flatten_route(status, my_node, src->route, src->route_count,
                                                src->snr, src->snr_count, src->route_hash,
                                                src->hash_size, src->target, dst->forward);
    /* The way back is only drawn when the firmware measured it; an empty route_back with no
       readings would otherwise render as a bare two-stop path that says nothing. MeshCore's
       reads no SNR, so a leg it decoded says so by its width - and one with no hops is an
       answer that came straight back, which is worth drawing. */
    if (src->snr_back_count > 0U || src->back_count > 0U || src->back_hash_size > 0U) {
        dst->back_count = mesh_app_flatten_route(
            status, src->target, src->route_back, src->back_count, src->snr_back,
            src->snr_back_count, src->back_hash, src->back_hash_size, my_node, dst->back);
    }
}

/* Mesh health, copied field by field for the same reason everything else here is: nothing
   keeps the session's declaration and the UI's in step but this function. */
static void mesh_app_flatten_radio_stats(const struct mesh_radio_stats *src,
                                         struct mesh_ui_radio_stats *dst) {
    memset(dst, 0, sizeof *dst);
    if (src == NULL) {
        return;
    }
    dst->has_storage = src->has_storage;
    dst->storage_used_kb = src->storage_used_kb;
    dst->storage_total_kb = src->storage_total_kb;
    if (!src->valid) {
        return;
    }
    dst->valid = true;
    dst->time = src->time;
    dst->uptime_seconds = src->uptime_seconds;
    dst->channel_utilization = src->channel_utilization;
    dst->air_util_tx = src->air_util_tx;
    dst->num_packets_tx = src->num_packets_tx;
    dst->num_packets_rx = src->num_packets_rx;
    dst->num_packets_rx_bad = src->num_packets_rx_bad;
    dst->num_rx_dupe = src->num_rx_dupe;
    dst->num_tx_relay = src->num_tx_relay;
    dst->num_tx_relay_canceled = src->num_tx_relay_canceled;
    dst->num_tx_dropped = src->num_tx_dropped;
    dst->num_online_nodes = src->num_online_nodes;
    dst->num_total_nodes = src->num_total_nodes;
    dst->has_heap = src->has_heap;
    dst->heap_total_bytes = src->heap_total_bytes;
    dst->heap_free_bytes = src->heap_free_bytes;
    dst->has_noise_floor = src->has_noise_floor;
    dst->noise_floor = src->noise_floor;
    dst->has_routes = src->has_routes;
    dst->sent_flood = src->sent_flood;
    dst->sent_direct = src->sent_direct;
    dst->recv_flood = src->recv_flood;
    dst->recv_direct = src->recv_direct;
}

/* The radio's own announcements, copied by hand for the reason above. Both are always copied,
   valid or not: `seq` 0 and `valid` false are what the renderers read as "nothing yet", and
   zeroing them here is what clears the last radio's words when a new one connects. */
static void mesh_app_flatten_radio_notice(const struct mesh_client_notification *src,
                                          struct mesh_ui_radio_notice *dst) {
    memset(dst, 0, sizeof *dst);
    if (src == NULL || src->seq == 0U) {
        return;
    }
    dst->seq = src->seq;
    dst->time = src->time;
    dst->received = src->received;
    dst->level = src->level;
    inkwell_str_copy(dst->text, sizeof dst->text, src->text);
}

static void mesh_app_flatten_queue_status(const struct mesh_queue_status *src,
                                          struct mesh_ui_queue_status *dst) {
    memset(dst, 0, sizeof *dst);
    if (src == NULL || !src->valid) {
        return;
    }
    dst->valid = true;
    dst->res = src->res;
    dst->free = src->free;
    dst->maxlen = src->maxlen;
}

/* The router's name comes out of the roster, so this one takes the handshake as well - a
   heartbeat is often the only packet a router sends, and the roster is what turns the node
   number it arrived from into something a row can say. */
static void mesh_app_flatten_store_forward(const struct mesh_handshake_status *status,
                                           const struct mesh_store_forward *src,
                                           struct mesh_ui_store_forward *dst) {
    memset(dst, 0, sizeof *dst);
    if (src == NULL) {
        return;
    }
    dst->state = src->state;
    dst->router = src->router;
    if (src->router != 0U) {
        mesh_app_format_peer_name(status, src->router, dst->router_name, sizeof dst->router_name);
    }
    dst->router_secondary = src->router_secondary;
    dst->expected = src->expected;
    dst->received = src->received;
    dst->stored = src->stored;
    dst->seq = src->seq;
    dst->has_stats = src->has_stats;
    dst->messages_saved = src->messages_saved;
    dst->messages_max = src->messages_max;
}

/* A record's holder by name: the roster's short name, or the "!hex" id when it has none. */
static void mesh_app_flatten_holder(const struct mesh_lifetime *lifetime,
                                    const struct mesh_handshake_status *status,
                                    enum mesh_lifetime_stat stat,
                                    struct mesh_ui_lifetime_holder *dst) {
    uint32_t node = 0U;
    uint32_t at = 0U;
    if (!mesh_lifetime_holder(lifetime, stat, &node, &at)) {
        return;
    }
    mesh_app_format_peer_name(status, node, dst->name, sizeof dst->name);
    dst->at = at;
}

/* The head of a trait's tally, as many rows as the page lists. */
static uint8_t mesh_app_flatten_top(const struct mesh_lifetime *lifetime,
                                    enum mesh_lifetime_trait trait,
                                    struct mesh_ui_lifetime_share *dst) {
    struct mesh_lifetime_share top[MESH_UI_LIFETIME_TOP];
    const size_t count = mesh_lifetime_top(lifetime, trait, top, MESH_UI_LIFETIME_TOP);
    for (size_t i = 0; i < count; ++i) {
        dst[i].value = top[i].value;
        dst[i].count = top[i].count;
    }
    return (uint8_t)count;
}

/* The lifetime stats for the Stats page, by name. The MAXes are small by nature - a hop count
   is a byte - so the narrowing is the clamp's, stated rather than assumed. */
static void mesh_app_flatten_lifetime(const struct mesh_lifetime *lifetime,
                                      const struct mesh_handshake_status *status,
                                      struct mesh_ui_lifetime_stats *dst) {
    dst->messages_sent = mesh_lifetime_value(lifetime, MESH_LIFETIME_MESSAGES_SENT);
    dst->messages_received = mesh_lifetime_value(lifetime, MESH_LIFETIME_MESSAGES_RECEIVED);
    dst->direct_sent = mesh_lifetime_value(lifetime, MESH_LIFETIME_DIRECT_SENT);
    dst->direct_received = mesh_lifetime_value(lifetime, MESH_LIFETIME_DIRECT_RECEIVED);
    dst->reactions_sent = mesh_lifetime_value(lifetime, MESH_LIFETIME_REACTIONS_SENT);
    dst->reactions_received = mesh_lifetime_value(lifetime, MESH_LIFETIME_REACTIONS_RECEIVED);
    dst->received_mqtt = mesh_lifetime_value(lifetime, MESH_LIFETIME_RECEIVED_MQTT);
    dst->direct_received_private =
        mesh_lifetime_value(lifetime, MESH_LIFETIME_DIRECT_RECEIVED_PRIVATE);
    struct mesh_lifetime_contact contact;
    if (mesh_lifetime_most_messaged(lifetime, &contact)) {
        mesh_app_format_peer_name(status, contact.node, dst->most_messaged,
                                  sizeof dst->most_messaged);
        dst->most_messaged_count = contact.count;
    }
    dst->messages_delivered = mesh_lifetime_value(lifetime, MESH_LIFETIME_MESSAGES_DELIVERED);
    dst->messages_failed = mesh_lifetime_value(lifetime, MESH_LIFETIME_MESSAGES_FAILED);
    dst->nodes_heard = mesh_app_lifetime_u32(lifetime, MESH_LIFETIME_NODES_HEARD);
    dst->nodes_heard_rf = mesh_app_lifetime_u32(lifetime, MESH_LIFETIME_NODES_HEARD_RF);
    dst->nodes_heard_direct = mesh_app_lifetime_u32(lifetime, MESH_LIFETIME_NODES_HEARD_DIRECT);
    dst->radios = mesh_app_lifetime_u32(lifetime, MESH_LIFETIME_RADIOS);
    dst->nodes_floor = !mesh_lifetime_complete(lifetime);
    dst->model_count = mesh_app_flatten_top(lifetime, MESH_LIFETIME_TRAIT_MODEL, dst->models);
    dst->role_count = mesh_app_flatten_top(lifetime, MESH_LIFETIME_TRAIT_ROLE, dst->roles);
    dst->most_hops = mesh_app_lifetime_u32(lifetime, MESH_LIFETIME_MOST_HOPS);
    dst->most_hops_measured = mesh_lifetime_measured(lifetime, MESH_LIFETIME_MOST_HOPS);
    dst->farthest_direct_m = mesh_lifetime_value(lifetime, MESH_LIFETIME_FARTHEST_DIRECT_M);
    dst->farthest_direct_measured =
        mesh_lifetime_measured(lifetime, MESH_LIFETIME_FARTHEST_DIRECT_M);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_MOST_HOPS, &dst->most_hops_holder);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_FARTHEST_DIRECT_M,
                            &dst->farthest_direct_holder);
    dst->farthest_heard_m = mesh_lifetime_value(lifetime, MESH_LIFETIME_FARTHEST_HEARD_M);
    dst->farthest_heard_measured = mesh_lifetime_measured(lifetime, MESH_LIFETIME_FARTHEST_HEARD_M);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_FARTHEST_HEARD_M,
                            &dst->farthest_heard_holder);
    /* An SNR is a few dozen dB either side of zero; the clamp is only against a hand-edited card.
     */
    const int64_t weakest = mesh_lifetime_signed(lifetime, MESH_LIFETIME_WEAKEST_SNR_QDB);
    dst->weakest_snr_qdb = (int32_t)(weakest < INT32_MIN   ? INT32_MIN
                                     : weakest > INT32_MAX ? INT32_MAX
                                                           : weakest);
    dst->weakest_snr_measured = mesh_lifetime_measured(lifetime, MESH_LIFETIME_WEAKEST_SNR_QDB);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_WEAKEST_SNR_QDB,
                            &dst->weakest_snr_holder);
    const int64_t quietest = mesh_lifetime_signed(lifetime, MESH_LIFETIME_WEAKEST_RSSI_DBM);
    dst->weakest_rssi_dbm = (int32_t)(quietest < INT32_MIN   ? INT32_MIN
                                      : quietest > INT32_MAX ? INT32_MAX
                                                             : quietest);
    dst->weakest_rssi_measured = mesh_lifetime_measured(lifetime, MESH_LIFETIME_WEAKEST_RSSI_DBM);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_WEAKEST_RSSI_DBM,
                            &dst->weakest_rssi_holder);
    dst->connections = mesh_lifetime_value(lifetime, MESH_LIFETIME_CONNECTIONS);
    dst->connected_s = mesh_lifetime_value(lifetime, MESH_LIFETIME_CONNECTED_S);
    dst->longest_connection_s = mesh_lifetime_value(lifetime, MESH_LIFETIME_LONGEST_CONNECTION_S);
    dst->longest_connection_measured =
        mesh_lifetime_measured(lifetime, MESH_LIFETIME_LONGEST_CONNECTION_S);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_LONGEST_CONNECTION_S,
                            &dst->longest_connection_holder);
    dst->longest_absence_s = mesh_lifetime_value(lifetime, MESH_LIFETIME_LONGEST_ABSENCE_S);
    dst->longest_absence_measured =
        mesh_lifetime_measured(lifetime, MESH_LIFETIME_LONGEST_ABSENCE_S);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_LONGEST_ABSENCE_S,
                            &dst->longest_absence_holder);
    dst->longest_known_s = mesh_lifetime_value(lifetime, MESH_LIFETIME_LONGEST_KNOWN_S);
    dst->longest_known_measured = mesh_lifetime_measured(lifetime, MESH_LIFETIME_LONGEST_KNOWN_S);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_LONGEST_KNOWN_S,
                            &dst->longest_known_holder);
    dst->traces = mesh_lifetime_value(lifetime, MESH_LIFETIME_TRACES);
    dst->longest_trace_hops = mesh_app_lifetime_u32(lifetime, MESH_LIFETIME_LONGEST_TRACE_HOPS);
    dst->longest_trace_measured =
        mesh_lifetime_measured(lifetime, MESH_LIFETIME_LONGEST_TRACE_HOPS);
    mesh_app_flatten_holder(lifetime, status, MESH_LIFETIME_LONGEST_TRACE_HOPS,
                            &dst->longest_trace_holder);
    dst->keys_verified = mesh_lifetime_value(lifetime, MESH_LIFETIME_KEYS_VERIFIED);
    dst->waypoints_sent = mesh_lifetime_value(lifetime, MESH_LIFETIME_WAYPOINTS_SENT);
    dst->waypoints_received = mesh_lifetime_value(lifetime, MESH_LIFETIME_WAYPOINTS_RECEIVED);
    dst->contacts_shared = mesh_lifetime_value(lifetime, MESH_LIFETIME_CONTACTS_SHARED);
    dst->contacts_added = mesh_lifetime_value(lifetime, MESH_LIFETIME_CONTACTS_ADDED);
    dst->channels_imported = mesh_lifetime_value(lifetime, MESH_LIFETIME_CHANNELS_IMPORTED);
    dst->sf_recovered = mesh_lifetime_value(lifetime, MESH_LIFETIME_SF_RECOVERED);
    dst->since = lifetime->since;
}

/* Flattens the transport's protobuf-typed view into the UI's plain struct. */
/* The About section's data: this client rather than the radio. The updater's state is copied
   across as a byte and a line of text so store.h stays free of the updater, the same way the
   radio's settings are copied free of nanopb. */
static void mesh_app_flatten_client_info(const struct mesh_app *app,
                                         struct mesh_ui_client_info *dst) {
    memset(dst, 0, sizeof *dst);
    snprintf(dst->version, sizeof dst->version, "%s", mesh_version_string());
    if (app == NULL) {
        return;
    }
    /* Moves on every install and delete, which is what makes the map reopen its packs. */
    dst->map_packs_revision = app->map_packs_revision + app->map_packs.installed_revision;
    dst->driven_presses = app->driven_presses;
    const char *backend = inkstand_frame_scheduler_backend_name(&app->ui_controller.frames);
    if (backend != NULL) {
        snprintf(dst->backend, sizeof dst->backend, "%s", backend);
    }
    /* The preferences file's directory: where a user looking for canned.txt or the caches
       should go, which on the Brick is inside the pak's userdata and not obvious. */
    if (app->ui_preferences_path[0] != '\0') {
        /* A path longer than the display field is clipped rather than refused: it is shown
           for orientation, not used to open anything. */
        inkwell_str_copy(dst->data_dir, sizeof dst->data_dir, app->ui_preferences_path);
        char *slash = strrchr(dst->data_dir, '/');
        if (slash != NULL && slash != dst->data_dir) {
            *slash = '\0';
        }
    }

    /*
     * Where a crash report would be, and whether one is waiting from the run before this.
     *
     * Published rather than asked for, exactly as the data directory above is: the About row
     * and the banner both need it, and neither the nav nor a backend is a place that may open a
     * file. The path is shown whether or not a report exists, because a row that only appeared
     * after a crash could never answer "where would it go" - which is the question somebody
     * setting up a bug report asks first.
     */
    (void)inkwell_crash_report_path(dst->crash_report_path, sizeof dst->crash_report_path);
    dst->crash_report_waiting = inkwell_crash_report_waiting();
    dst->crash_report_sendable = mesh_crash_upload_available(&app->crash_upload);
    dst->crash_report_sending = mesh_crash_upload_busy(&app->crash_upload);

    mesh_app_flatten_lifetime(&app->lifetime, mesh_session_handshake(&app->session),
                              &dst->lifetime);

    /* The theme every backend draws this frame with. Published like any other fact about the
       client, so the switch needs no path of its own down to the renderer. */
    const struct inkcell_theme *theme = app->ui_theme;
    snprintf(dst->theme, sizeof dst->theme, "%s", theme != NULL ? theme->id : "");
    snprintf(dst->theme_name, sizeof dst->theme_name, "%s", theme != NULL ? theme->name : "");
    /* Straight off the locale rather than out of the catalog: `name` is a required field of
       every locale and is always that language's own name for itself, whereas a catalog entry
       is optional by design - a partial translation that had not got to it yet would fall back
       to English and make About report the wrong language. */
    dst->language_from_env = inkcell_i18n_is_overridden();
    snprintf(dst->language_name, sizeof dst->language_name, "%s", inkcell_i18n_locale()->name);
    dst->theme_from_env = app->ui_theme_from_env;
    dst->text_size = app->ui_preferences.text_size;
    dst->text_size_from_env = inkwell_env_get("FB_SCALE") != NULL;
    dst->rail = app->ui_preferences.rail;

    const struct mesh_updater *updater = &app->updater;
    dst->update_state = (uint8_t)updater->state;
    dst->update_supported = mesh_updater_available(updater);
    dst->update_busy =
        updater->state == MESH_UPDATE_CHECKING || updater->state == MESH_UPDATE_DOWNLOADING;
    dst->update_can_install = mesh_updater_can_install(updater);
    dst->update_is_release = mesh_version_is_release();
    dst->update_allow_dev = updater->allow_dev;
    dst->update_allow_dev_from_env = updater->allow_dev_from_env;
    uint32_t progress = 0U;
    dst->update_progress_known = mesh_updater_progress(updater, &progress);
    dst->update_progress = (uint16_t)progress;
    snprintf(dst->update_message, sizeof dst->update_message, "%s", updater->message);
    snprintf(dst->update_latest, sizeof dst->update_latest, "%s", updater->latest);
    snprintf(dst->update_channel, sizeof dst->update_channel, "%s",
             mesh_update_channel_name(updater->channel));
}

/*
 * Which bus the radio is on, as the firmware module's own idea of a path.
 *
 * Derived here rather than recorded when a link comes up: a serial link is over the same USB
 * port a UF2 write would use and a BLE link is where an OTA would happen, so "could this be
 * done from where we are standing" is one comparison - and a flag set at connect time is a
 * second opinion about a fact the transport registry already holds.
 */
enum mesh_firmware_path mesh_app_firmware_bus(void) {
    if (mesh_app_connected_identifier() == NULL) {
        return MESH_FIRMWARE_PATH_NONE;
    }
    const struct mesh_transport *const active = mesh_app_active_transport();
    if (active == mesh_serial_transport()) {
        return MESH_FIRMWARE_PATH_USB;
    }
    /*
     * **Named rather than defaulted, and a network link is neither.** This read "anything that
     * is not serial is BLE" while the rows only reported, and that was already wrong about TCP -
     * it just cost nothing. It costs everything once the row is a press: an ESP32 on a network
     * cable would pass every check, queue its ota_request down the TCP link, and then hand the
     * loader scan a hostname to look for a Bluetooth address at. Wi-Fi OTA is not a path here
     * (one antenna - see the roadmap), so a TCP link is a bus with no firmware on it, and
     * `bus_connected` is what keeps that from reading as "no radio".
     */
    if (active == mesh_ble_transport()) {
        return MESH_FIRMWARE_PATH_BLE;
    }
    return MESH_FIRMWARE_PATH_NONE;
}

/* A port the serial transport lists under `key`, by its id or its path, that its bridge's
   control lines reach the ROM through. */
static const struct inkwell_serial_port_info *mesh_app_silent_bridge(const char *key) {
    size_t count = 0U;
    const struct inkwell_serial_port_info *ports =
        mesh_serial_transport_devices(mesh_serial_transport(), &count);
    for (size_t i = 0; key != NULL && ports != NULL && i < count; ++i) {
        if ((strcmp(ports[i].id, key) == 0 || strcmp(ports[i].path, key) == 0) &&
            mesh_serial_device_reaches_esp_rom(&ports[i])) {
            return &ports[i];
        }
    }
    return NULL;
}

const struct inkwell_serial_port_info *mesh_app_firmware_silent_port(struct mesh_app *app) {
    if (app == NULL) {
        return NULL;
    }
    /* A port that is up and answering is not silent. One being asked again is: auto-connect
       reopens a silent one once its mute runs out, and the rows about it should not blink out
       for that. A radio up over Bluetooth or TCP says nothing about the USB port, which is
       still offered beside it. */
    const char *const usb = mesh_serial_transport_connected_port(mesh_serial_transport());
    if (usb != NULL && usb[0] != '\0' && !mesh_app_probe_reasking_silent(app)) {
        return NULL;
    }
    /* An answer, or a list, already about one port stays about that one. */
    if (app->firmware.blank && app->firmware_blank_port[0] != '\0') {
        return mesh_app_silent_bridge(app->firmware_blank_port);
    }
    for (size_t nth = 0;; ++nth) {
        const char *const key = mesh_app_probe_silent(app, nth);
        if (key == NULL) {
            return NULL;
        }
        const struct inkwell_serial_port_info *const port = mesh_app_silent_bridge(key);
        if (port != NULL) {
            return port;
        }
    }
}

/*
 * The radio's firmware situation, flattened onto the settings snapshot - the same trick
 * flatten_client_info() plays for the client's own updater, and for the same reason: store.h
 * has no business seeing a module that talks to the network.
 *
 * Not part of the cached half above, because none of it comes out of mesh_radio_settings: a
 * check finishing changes these rows while the radio's own configuration has not moved.
 */
/*
 * The Maps section's data: the module's state, the packs on the card, and every catalog pack the
 * card does not already have at its newest cut - one on the card at an older cut is in the list
 * too, as an update. The catalog's packs are grouped the way the section shows them: the top of
 * the tree (the world base) with no group, and each catalog group that has something to offer as
 * one of `maps_groups`, in the catalog's order.
 */
_Static_assert(MESH_UI_MAPS_ROWS_MAX >= MESH_MAP_PACKS_INSTALLED_MAX + MESH_MAP_PACKS_ENTRIES_MAX,
               "every installed pack and every catalog pack needs a row");
_Static_assert(MESH_UI_MAPS_GROUPS_MAX >= MESH_MAP_PACKS_GROUPS_MAX,
               "every catalog group needs a slot");

static void mesh_app_flatten_maps(const struct mesh_app *app, struct mesh_ui_settings *dst) {
    const struct mesh_map_packs *const packs = &app->map_packs;
    dst->maps_supported = mesh_map_packs_available(packs);
    dst->maps_catalog = packs->catalog_valid;
    dst->maps_loading = packs->state == MESH_MAP_PACKS_LOADING;
    dst->maps_downloading = packs->state == MESH_MAP_PACKS_DOWNLOADING;
    uint16_t permille = 0U;
    dst->maps_progress = mesh_map_packs_progress(packs, &permille) ? permille : 0U;
    inkwell_str_copy(dst->maps_message, sizeof dst->maps_message, packs->message);
    inkwell_str_copy(dst->maps_download_name, sizeof dst->maps_download_name,
                     dst->maps_downloading ? packs->download.entry.name : "");
    dst->maps_row_count = 0U;
    dst->maps_group_count = 0U;

    for (size_t i = 0U; i < packs->installed_count && dst->maps_row_count < MESH_UI_MAPS_ROWS_MAX;
         ++i) {
        const struct mesh_map_packs_installed *const pack = &packs->installed[i];
        const struct mesh_map_packs_entry *const entry = mesh_map_packs_find(packs, pack->id);
        struct mesh_ui_maps_row *const row = &dst->maps_rows[dst->maps_row_count++];
        memset(row, 0, sizeof *row);
        row->kind = (uint8_t)MESH_UI_MAPS_ROW_INSTALLED;
        row->group = MESH_UI_MAPS_NO_GROUP;
        inkwell_str_copy(row->id, sizeof row->id, pack->id);
        inkwell_str_copy(row->name, sizeof row->name, entry != NULL ? entry->name : pack->id);
        inkwell_str_copy(row->cut, sizeof row->cut, pack->cut);
        row->bytes = pack->bytes;
        row->update = entry != NULL && strcmp(entry->cut, pack->cut) > 0;
    }
    if (!packs->catalog_valid) {
        return;
    }

    /* g == 0 is the top of the tree; g > 0 is catalog group g - 1. */
    for (size_t g = 0U; g <= packs->catalog.group_count; ++g) {
        const char *const parent = g == 0U ? "" : packs->catalog.groups[g - 1U].id;
        const uint8_t slot = g == 0U ? MESH_UI_MAPS_NO_GROUP : dst->maps_group_count;
        struct mesh_ui_maps_group *const group =
            g == 0U || slot >= MESH_UI_MAPS_GROUPS_MAX ? NULL : &dst->maps_groups[slot];
        if (g != 0U && group == NULL) {
            break;
        }
        if (group != NULL) {
            memset(group, 0, sizeof *group);
            inkwell_str_copy(group->name, sizeof group->name, packs->catalog.groups[g - 1U].name);
        }
        for (size_t i = 0U;
             i < packs->catalog.entry_count && dst->maps_row_count < MESH_UI_MAPS_ROWS_MAX; ++i) {
            const struct mesh_map_packs_entry *const entry = &packs->catalog.entries[i];
            if (strcmp(entry->parent, parent) != 0) {
                continue;
            }
            const struct mesh_map_packs_installed *const installed =
                mesh_map_packs_find_installed(packs, entry->id);
            const bool update = installed != NULL && strcmp(entry->cut, installed->cut) > 0;
            if (installed != NULL && !update) {
                continue;
            }
            struct mesh_ui_maps_row *const row = &dst->maps_rows[dst->maps_row_count++];
            memset(row, 0, sizeof *row);
            row->kind = (uint8_t)MESH_UI_MAPS_ROW_AVAILABLE;
            row->group = slot;
            inkwell_str_copy(row->id, sizeof row->id, entry->id);
            inkwell_str_copy(row->name, sizeof row->name, entry->name);
            inkwell_str_copy(row->cut, sizeof row->cut, entry->cut);
            row->bytes = entry->bytes;
            row->update = update;
            if (group != NULL) {
                group->count = group->count < UINT8_MAX ? (uint8_t)(group->count + 1U) : UINT8_MAX;
                group->update = group->update || update;
            }
        }
        /* A group with nothing to offer is not a row: it would open onto an empty list. */
        if (group != NULL && group->count > 0U) {
            ++dst->maps_group_count;
        }
    }
}

static void mesh_app_flatten_firmware(struct mesh_app *app, struct mesh_ui_settings *dst) {
    struct mesh_firmware *const firmware = &app->firmware;
    mesh_firmware_set_bus(firmware, mesh_app_firmware_bus(),
                          mesh_app_connected_identifier() != NULL);
    const struct inkwell_serial_port_info *const port =
        mesh_serial_transport_connected_device(mesh_serial_transport());
    mesh_firmware_set_bus_native_usb(firmware,
                                     port != NULL && !mesh_serial_device_reaches_esp_rom(port));

    /*
     * A check whose answer is about a radio that is no longer the one on the other end.
     *
     * What makes an answer still this radio's is mesh_firmware_answers_for(), which owns the
     * test because it owns the answer. Asked here rather than hooked onto the swap in
     * session.c, so every route to another radio is covered by the one call.
     *
     * Gated on knowing a model, because a link that has merely *dropped* clears the metadata
     * and the answer is still worth reading with the radio back in a pocket.
     *
     * The link's own copy rather than the Settings tab's: an answer stops being this radio's
     * when the *radio* changes, not when the tab is pointed at somebody else's over the mesh -
     * and read from the tab's, a retarget would throw the answer away and then re-fetch one for
     * a board that is not on the other end of this cable.
     */
    const meshtastic_DeviceMetadata *const radio =
        mesh_radio_settings_link_metadata(mesh_session_settings(&app->session));
    const uint32_t model = radio != NULL ? (uint32_t)radio->hw_model : 0U;
    /* An answer from the other protocol's documents is about another radio whatever it said,
       and is dropped the moment the link speaks the other one - not once the new radio has
       described itself, which leaves the old image installable through the handshake. */
    const enum mesh_firmware_source speaking = app->tern_bound ? MESH_FIRMWARE_SOURCE_TERN
                                               : app->meshcore_bound
                                                   ? MESH_FIRMWARE_SOURCE_MESHCORE
                                                   : MESH_FIRMWARE_SOURCE_MESHTASTIC;
    /* A silent radio's answer holds no link to anything, only the port: it lasts as long as
       that port is there and still says nothing. */
    const struct inkwell_serial_port_info *const silent = mesh_app_firmware_silent_port(app);
    if (firmware->blank) {
        if (silent == NULL && !mesh_firmware_update_busy(&app->firmware_update)) {
            mesh_firmware_forget(firmware);
        }
    } else if (firmware->state != MESH_FIRMWARE_IDLE &&
               mesh_firmware_radio_source(firmware) != speaking) {
        mesh_firmware_forget(firmware);
    } else if (app->tern_bound) {
        /* A Tern node names itself in INFO and SELF; until both have arrived there is nothing
           to hold an answer against. */
        if (app->tern.has_self &&
            !mesh_firmware_answers_for_tern(firmware, app->tern.board, app->tern.self.region,
                                            app->tern.release)) {
            mesh_firmware_forget(firmware);
        }
    } else if (app->meshcore_bound) {
        /* A MeshCore radio names itself in DEVICE_INFO, and until it has there is nothing to
           hold an answer against. */
        if (app->meshcore.has_device &&
            !mesh_firmware_answers_for_meshcore(
                firmware, app->meshcore.device.model, app->meshcore.device.version,
                mesh_app_firmware_bus() == MESH_FIRMWARE_PATH_USB)) {
            mesh_firmware_forget(firmware);
        }
    } else if (model != 0U &&
               !mesh_firmware_answers_for(firmware, model, radio->firmware_version)) {
        mesh_firmware_forget(firmware);
    }

    dst->fw_supported = mesh_firmware_available(firmware);
    dst->fw_busy = mesh_firmware_busy(firmware);
    inkwell_str_copy(dst->fw_channel, sizeof dst->fw_channel,
                     mesh_firmware_channel_name(firmware->channel));
    dst->fw_state = (uint8_t)firmware->state;
    inkwell_str_copy(dst->fw_message, sizeof dst->fw_message, firmware->message);
    inkwell_str_copy(dst->fw_latest, sizeof dst->fw_latest, firmware->release.version);

    const struct mesh_firmware_board *const board = mesh_firmware_board(firmware);
    /* The radio's own board, which a switch answer is not: that is the other firmware's name
       for it, and the Hardware row would read as the radio having changed already. */
    inkwell_str_copy(dst->fw_board, sizeof dst->fw_board,
                     board != NULL && !firmware->switching ? board->name : "");

    /*
     * The wrong-bus refusal is the one the module cannot phrase on its own: which bus to go and
     * use is a property of the board, and the board is here. Everything else is one line the
     * module already knows.
     */
    if (firmware->blocker == MESH_FIRMWARE_BLOCKER_WRONG_BUS && board != NULL) {
        inkwell_str_copy(dst->fw_blocker_reason, sizeof dst->fw_blocker_reason,
                         inkcell_str(board->path == MESH_FIRMWARE_PATH_USB
                                         ? MESH_STR_FW_BLOCK_CONNECT_USB
                                         : MESH_STR_FW_BLOCK_CONNECT_BLE));
    } else {
        inkwell_str_copy(dst->fw_blocker_reason, sizeof dst->fw_blocker_reason,
                         mesh_firmware_blocker_reason(firmware->blocker));
    }

    /* The install's half. The state and the progress are flattened the same way the check's
       are; `fw_can_install` is the one derived answer, and it is derived once so the row, the
       confirm sheet and the action bar cannot each decide it differently. */
    const struct mesh_firmware_update *const update = &app->firmware_update;
    dst->fw_bus = (uint8_t)firmware->bus;
    /* Over the link itself, whichever bus that is: the press and its sheet are the link's. */
    dst->fw_link = board != NULL && board->path == MESH_FIRMWARE_PATH_LINK;
    dst->fw_update_link =
        update->state != MESH_FIRMWARE_UPDATE_IDLE && update->path == MESH_FIRMWARE_PATH_LINK;
    dst->fw_update_state = (uint8_t)update->state;
    dst->fw_update_error = (uint8_t)update->error;
    dst->fw_update_progress = (uint8_t)mesh_firmware_update_progress(update);
    inkwell_str_copy(dst->fw_update_detail, sizeof dst->fw_update_detail, update->detail);
    if (update->state != MESH_FIRMWARE_UPDATE_IDLE) {
        inkwell_str_copy(dst->fw_update_version, sizeof dst->fw_update_version,
                         update->release.version);
        dst->fw_update_switch = update->release.wipe;
    }
    dst->fw_radio_in_loader = mesh_firmware_update_radio_in_loader(update);
    /*
     * Whether the press is offered at all.
     *
     * Five conditions, and every one of them is a way this could go wrong rather than a
     * tidiness point: something to install, a board that is exactly one board, a path from
     * here, a release with a manifest behind it (an index entry can exist before its assets
     * do), and a fetcher to get it with. Nothing already running is the sixth, and it is asked
     * as the state rather than as a lock - a failed install lifts it by failing.
     */
    dst->fw_can_install =
        firmware->state == MESH_FIRMWARE_AVAILABLE &&
        firmware->blocker == MESH_FIRMWARE_BLOCKER_NONE && board != NULL &&
        board->path != MESH_FIRMWARE_PATH_NONE &&
        (firmware->release.manifest_url[0] != '\0' || firmware->release.image_url[0] != '\0') &&
        mesh_firmware_update_available(update) && !mesh_firmware_update_busy(update);
    /*
     * The one of those five the blocker cannot phrase, said here so that an empty reason always
     * means there is nothing to say.
     *
     * `firmware_blocker()` is computed from the board and the bus, and this refusal is about
     * neither: the index entry is real and the board is fine, but the release has published no
     * assets yet, so there is no manifest to fetch an image through. That is ordinary on the
     * alpha channel in the minutes after a publish. Left unstated it is the one way an
     * AVAILABLE release reaches the section with no press and a blocker of NONE, and the row
     * that exists to explain a refusal would have nothing to draw.
     */
    if (!dst->fw_can_install && firmware->state == MESH_FIRMWARE_AVAILABLE &&
        firmware->blocker == MESH_FIRMWARE_BLOCKER_NONE && dst->fw_blocker_reason[0] == '\0' &&
        firmware->release.manifest_url[0] == '\0' && firmware->release.image_url[0] == '\0') {
        inkwell_str_copy(dst->fw_blocker_reason, sizeof dst->fw_blocker_reason,
                         inkcell_str(MESH_STR_FW_BLOCK_NO_ASSETS));
    }
    /*
     * The recovery press, which has none of the above and must be offered anyway.
     *
     * A radio in the OTA loader answers no handshake, so the check's answer has already been
     * dropped as being about a radio that is not there: the state is IDLE, the blocker is
     * NO_RADIO, and every condition above is false. The banner meanwhile says to press Install
     * again - so without this the banner points at a row that is not on the screen, which is a
     * banner that cannot resolve, and that is the one thing src/ui/tables/chrome.c's table is
     * written to prevent.
     *
     * What makes it safe to offer is that the job still holds what it needs: the board, the
     * release and the address it was going to. The bus is stated rather than read, because what
     * we are going back to is a loader rather than a radio and there is no link to ask.
     */
    if (mesh_firmware_update_can_resume(update) && mesh_firmware_update_available(update)) {
        dst->fw_can_install = true;
        dst->fw_bus = (uint8_t)update->path;
    }

    /*
     * The other firmware. Offered once a check has named this board and the board has a twin
     * there - the twin table, never a name that looks alike - and not while anything is running
     * or once the answer already is a switch.
     */
    /* A switch the recovery press would finish is one too, whatever the check holds now: the
       retry writes the whole flash again, and its sheet has to say so. */
    const bool resuming =
        mesh_firmware_update_can_resume(update) && mesh_firmware_update_available(update);
    dst->fw_switching = resuming ? update->release.wipe : firmware->switching;
    dst->fw_switch_to_meshcore =
        resuming ? update->board.meshcore : firmware->source == MESH_FIRMWARE_SOURCE_MESHCORE;
    const bool settled =
        firmware->state == MESH_FIRMWARE_AVAILABLE || firmware->state == MESH_FIRMWARE_UP_TO_DATE;
    const char *const twin = board == NULL || firmware->switching ? NULL
                             : app->meshcore_bound
                                 ? mesh_firmware_meshcore_target_for_device(board->name)
                                 : mesh_firmware_meshcore_device_for_target(board->target);
    /* ESP32 only: a switch has to erase what the last firmware kept, and only the ROM path
       erases (see firmware_conclude()). */
    inkwell_str_copy(dst->fw_silent_port, sizeof dst->fw_silent_port,
                     silent != NULL ? silent->path : "");
    dst->fw_silent_asked = firmware->blank;
    dst->fw_blank = firmware->blank && firmware->twin[0] != '\0';
    inkwell_str_copy(dst->fw_chosen_board, sizeof dst->fw_chosen_board,
                     dst->fw_blank ? firmware->blank_board : "");
    /* The chosen board's other firmware: back to MeshCore always, on to Meshtastic where the
       twin table has the board. */
    dst->fw_blank_other =
        dst->fw_blank && !dst->fw_busy &&
        (firmware->source == MESH_FIRMWARE_SOURCE_MESHTASTIC ||
         mesh_firmware_meshcore_target_for_device(firmware->blank_board) != NULL) &&
        !mesh_firmware_update_busy(update) && !mesh_firmware_update_can_resume(update);
    dst->fw_choice_count = 0U;
    if (firmware->blank && firmware->state == MESH_FIRMWARE_CHOOSING) {
        for (uint8_t i = 0; i < firmware->choices.count && i < MESH_UI_FW_CHOICES_MAX; ++i) {
            inkwell_str_copy(dst->fw_choices[i], sizeof dst->fw_choices[i],
                             firmware->choices.names[i]);
            dst->fw_choice_count++;
        }
    }
    /* From the job while a write waits to be finished: the answer it came from is gone. */
    dst->fw_other_build = resuming ? update->release.other_build
                                   : firmware->other_build && firmware->state != MESH_FIRMWARE_IDLE;
    /* The node's own name too: it is what the Bluetooth build advertises under, and without it
       nothing could reach for the radio once the cable goes quiet. */
    dst->fw_bluetooth_offer =
        app->meshcore_bound && app->meshcore.has_device && app->meshcore.has_self &&
        mesh_app_firmware_bus() == MESH_FIRMWARE_PATH_USB && !dst->fw_busy && !firmware->blank &&
        !firmware->switching &&
        /* A Bluetooth answer that failed is asked again from the same row. */
        !(dst->fw_other_build && firmware->state != MESH_FIRMWARE_FAILED) &&
        !mesh_firmware_update_busy(update) && !mesh_firmware_update_can_resume(update);
    dst->fw_switch_offer = settled && twin != NULL && !dst->fw_busy && !firmware->blank &&
                           mesh_firmware_architecture_uses_esp_rom(board->architecture) &&
                           !mesh_firmware_update_busy(update) &&
                           !mesh_firmware_update_can_resume(update);
}

/*
 * The widest scaled magnitude this will cast, chosen well inside INT64_MAX rather than at it.
 *
 * The two fields that reach here are a frequency in megahertz and a crystal trim in hertz, so
 * the real values are seven digits and this is fifteen. What it is actually sized against is
 * the cast below, which has to be given a number it can represent.
 */
#define MESH_APP_SCALED_MAX 9.0e15

/*
 * A protobuf float as the fixed-point integer the UI holds it in, and back.
 *
 * Half a unit is added before the truncation so a frequency that arrives as 906.8749998 - which
 * is what a float holding 906.875 actually is - reads back as the number somebody typed rather
 * than as the one below it. The reverse divides, which is exact for the magnitudes these two
 * fields carry.
 *
 * The bounds test is not a sanity check on the radio's taste, it is what keeps the cast
 * defined: casting a NaN, an infinity or a magnitude past INT64_MAX to an integer is undefined
 * behaviour, and a float field is four bytes of whatever a malformed or corrupted reply
 * carried. One comparison covers all three, because every comparison with a NaN is false - so
 * anything not demonstrably inside the bound is refused rather than cast.
 *
 * Refused means 0, which is what the row then shows. Nothing is lost by that: a value nobody
 * edits is never written back from this side - the save starts from the radio's own record - so
 * the garbage stays on the radio rather than being laundered into a number we made up.
 *
 * No <math.h>: src/geo/ is the only directory in this client that includes it, and the
 * comparison says the same thing without it.
 */
int64_t mesh_app_scale_float(float value, uint32_t digits) {
    double scale = 1.0;
    for (uint32_t i = 0; i < digits; ++i) {
        scale *= 10.0;
    }
    const double scaled = (double)value * scale;
    if (!(scaled >= -MESH_APP_SCALED_MAX && scaled <= MESH_APP_SCALED_MAX)) {
        return 0;
    }
    return (int64_t)(scaled < 0.0 ? scaled - 0.5 : scaled + 0.5);
}

float mesh_app_unscale_float(int64_t scaled, uint32_t digits) {
    double scale = 1.0;
    for (uint32_t i = 0; i < digits; ++i) {
        scale *= 10.0;
    }
    return (float)((double)scaled / scale);
}

/*
 * FromRadio.region_presets, from the wire's grouped form into the table the rows index.
 *
 * The grouping exists so the whole map fits in one packet: most of the thirty-eight regions
 * share the one standard preset list, so the firmware sends each distinct list once and points
 * every region at one by index. Resolving that here is the publish boundary doing its job -
 * the UI layer reads a *region*, and a screen that had to walk an index table to find out what
 * a row may be set to would be holding the packet's shape rather than the setting's.
 *
 * Anything the firmware did not describe is left at zero, which is the unconstrained reading:
 * a region absent from `region_groups`, a region code past the end of our table, and an index
 * pointing outside `groups` all mean the same thing to a row, which is "nothing is known".
 *
 * `LoRaPresetGroup.default_preset` is deliberately dropped. The proto suggests a client select
 * it when the current preset is not legal in a new region, and nothing here does: the row shows
 * what the radio is on, marks the disagreement, and one press reaches a legal value. *Which*
 * legal value to pick on the user's behalf is a second decision, and it wants its own argument
 * rather than a member nothing reads until somebody makes it.
 */
void mesh_app_flatten_region_presets(const meshtastic_LoRaRegionPresetMap *src,
                                     struct mesh_ui_region_presets *dst) {
    if (src == NULL || dst == NULL) {
        return;
    }
    dst->loaded = true;
    for (pb_size_t i = 0; i < src->region_groups_count; ++i) {
        const meshtastic_LoRaRegionPresets *entry = &src->region_groups[i];
        if ((uint32_t)entry->region >= MESH_UI_REGION_COUNT ||
            entry->group_index >= src->groups_count) {
            continue;
        }
        const meshtastic_LoRaPresetGroup *group = &src->groups[entry->group_index];
        struct mesh_ui_region_preset *out = &dst->region[(uint32_t)entry->region];
        for (pb_size_t p = 0; p < group->presets_count; ++p) {
            const uint32_t preset = (uint32_t)group->presets[p];
            /* A preset upstream adds past the width of the word is dropped rather than folded
               back onto bit 0, which a shift by 32 or more would do (and is undefined besides).
               Dropping one costs that preset its place in the row's set; wrapping would put
               another preset's bit there, which is worse than not knowing. */
            if (preset < 32U) {
                out->presets |= 1U << preset;
            }
        }
        out->licensed_only = group->licensed_only;
    }
}

static void mesh_app_flatten_settings(const struct mesh_radio_settings *src,
                                      struct mesh_ui_settings *dst) {
    memset(dst, 0, sizeof *dst);
    if (src == NULL) {
        return;
    }
    dst->loaded = mesh_radio_settings_loaded(src);
    dst->admin_ok = src->admin_replies > 0U;
    dst->admin_busy = mesh_radio_settings_busy(src) || src->queue_len > 0U;
    dst->write_pending = mesh_radio_settings_write_pending(src);
    dst->admin_replies = src->admin_replies;
    /* The number only. The name that goes with it comes out of the roster, which this
       flattening does not see and which moves on its own schedule - so the caller fills it in
       after, beside the radio's own position. */
    dst->admin_dest = mesh_radio_settings_admin_dest(src);

    if (src->has_owner) {
        dst->has_owner = true;
        snprintf(dst->long_name, sizeof dst->long_name, "%s", src->owner.long_name);
        snprintf(dst->short_name, sizeof dst->short_name, "%s", src->owner.short_name);
        dst->is_licensed = src->owner.is_licensed;
        dst->is_unmessagable = src->owner.has_is_unmessagable && src->owner.is_unmessagable;
    }
    if (src->has_device) {
        dst->has_device = true;
        dst->role = (uint8_t)src->device.role;
        dst->rebroadcast_mode = (uint8_t)src->device.rebroadcast_mode;
        snprintf(dst->tzdef, sizeof dst->tzdef, "%s", src->device.tzdef);
        dst->led_heartbeat_disabled = src->device.led_heartbeat_disabled;
        dst->double_tap_as_button_press = src->device.double_tap_as_button_press;
        dst->node_info_broadcast_secs = src->device.node_info_broadcast_secs;
    }
    if (src->has_display) {
        dst->has_display = true;
        dst->screen_on_secs = src->display.screen_on_secs;
        dst->carousel_secs = src->display.auto_screen_carousel_secs;
        dst->compass_orientation = (uint8_t)src->display.compass_orientation;
        dst->use_12h_clock = src->display.use_12h_clock;
        dst->units = (uint8_t)src->display.units;
        dst->flip_screen = src->display.flip_screen;
        dst->oled = (uint8_t)src->display.oled;
        dst->displaymode = (uint8_t)src->display.displaymode;
        dst->heading_bold = src->display.heading_bold;
        dst->wake_on_tap_or_motion = src->display.wake_on_tap_or_motion;
        dst->use_long_node_name = src->display.use_long_node_name;
        dst->enable_message_bubbles = src->display.enable_message_bubbles;
    }
    if (src->has_lora) {
        dst->has_lora = true;
        dst->use_preset = src->lora.use_preset;
        dst->modem_preset = (uint8_t)src->lora.modem_preset;
        dst->region = (uint8_t)src->lora.region;
        dst->bandwidth = src->lora.bandwidth;
        dst->spread_factor = src->lora.spread_factor;
        dst->coding_rate = src->lora.coding_rate;
        dst->hop_limit = (uint8_t)src->lora.hop_limit;
        dst->tx_enabled = src->lora.tx_enabled;
        dst->tx_power = (int8_t)src->lora.tx_power;
        dst->ignore_mqtt = src->lora.ignore_mqtt;
        dst->config_ok_to_mqtt = src->lora.config_ok_to_mqtt;
        dst->sx126x_rx_boosted_gain = src->lora.sx126x_rx_boosted_gain;
        dst->override_duty_cycle = src->lora.override_duty_cycle;
        dst->channel_num = (uint16_t)src->lora.channel_num;
        /* The two floats become the scaled integers their rows are typed in, rounded once here
           rather than once on the way out and again on the way back. */
        dst->override_frequency_scaled =
            mesh_app_scale_float(src->lora.override_frequency, MESH_UI_FREQUENCY_DIGITS);
        dst->frequency_offset_scaled =
            mesh_app_scale_float(src->lora.frequency_offset, MESH_UI_HERTZ_DIGITS);
        for (size_t i = 0; i < 3U; ++i) {
            dst->ignore_incoming[i] =
                i < src->lora.ignore_incoming_count ? src->lora.ignore_incoming[i] : 0U;
        }
    }
    /* Outside `has_lora` on purpose: the table describes the firmware rather than the radio's
       configuration, and it is worth having on a radio that has sent no LoRaConfig yet. */
    if (src->has_region_presets) {
        mesh_app_flatten_region_presets(&src->region_presets, &dst->region_presets);
    }
    if (src->has_bluetooth) {
        dst->has_bluetooth = true;
        dst->bluetooth_enabled = src->bluetooth.enabled;
        dst->pairing_mode = (uint8_t)src->bluetooth.mode;
        dst->fixed_pin = src->bluetooth.fixed_pin;
    }
    if (src->has_network) {
        dst->has_network = true;
        dst->wifi_enabled = src->network.wifi_enabled;
        snprintf(dst->wifi_ssid, sizeof dst->wifi_ssid, "%s", src->network.wifi_ssid);
        dst->eth_enabled = src->network.eth_enabled;
        dst->ipv6_enabled = src->network.ipv6_enabled;
        dst->address_mode = (uint8_t)src->network.address_mode;
        if (src->network.has_ipv4_config) {
            dst->ipv4_ip = src->network.ipv4_config.ip;
            dst->ipv4_gateway = src->network.ipv4_config.gateway;
            dst->ipv4_subnet = src->network.ipv4_config.subnet;
            dst->ipv4_dns = src->network.ipv4_config.dns;
        }
        snprintf(dst->ntp_server, sizeof dst->ntp_server, "%s", src->network.ntp_server);
        snprintf(dst->rsyslog_server, sizeof dst->rsyslog_server, "%s",
                 src->network.rsyslog_server);
        dst->enabled_protocols = src->network.enabled_protocols;
        /* wifi_psk is read off the wire into the radio record and stops there: it has no row,
           so it has no reason to be on this side of the fence. */
    }
    if (src->has_security) {
        dst->has_security = true;
        size_t key_len = src->security.public_key.size;
        if (key_len > sizeof dst->public_key) {
            key_len = sizeof dst->public_key;
        }
        memcpy(dst->public_key, src->security.public_key.bytes, key_len);
        dst->public_key_len = (uint8_t)key_len;
        dst->has_private_key = src->security.private_key.size > 0U;
        size_t private_len = src->security.private_key.size;
        if (private_len > sizeof dst->private_key) {
            private_len = sizeof dst->private_key;
        }
        memcpy(dst->private_key, src->security.private_key.bytes, private_len);
        dst->private_key_len = (uint8_t)private_len;
        dst->admin_key_count = (uint8_t)src->security.admin_key_count;
        for (unsigned i = 0; i < 3U && i < src->security.admin_key_count; ++i) {
            size_t len = src->security.admin_key[i].size;
            if (len > sizeof dst->admin_keys[i]) {
                len = sizeof dst->admin_keys[i];
            }
            memcpy(dst->admin_keys[i], src->security.admin_key[i].bytes, len);
            dst->admin_key_lens[i] = (uint8_t)len;
        }
        dst->is_managed = src->security.is_managed;
        dst->serial_enabled = src->security.serial_enabled;
        dst->debug_log_api_enabled = src->security.debug_log_api_enabled;
        dst->admin_channel_enabled = src->security.admin_channel_enabled;
        dst->packet_signature_policy = (uint8_t)src->security.packet_signature_policy;
    }
    if (src->has_position) {
        dst->has_position = true;
        dst->gps_mode = (uint8_t)src->position.gps_mode;
        dst->position_broadcast_secs = src->position.position_broadcast_secs;
        dst->position_broadcast_smart_enabled = src->position.position_broadcast_smart_enabled;
        dst->fixed_position = src->position.fixed_position;
        dst->gps_update_interval = src->position.gps_update_interval;
        dst->smart_minimum_distance = src->position.broadcast_smart_minimum_distance;
        dst->smart_minimum_interval_secs = src->position.broadcast_smart_minimum_interval_secs;
        dst->position_flags = src->position.position_flags;
    }
    if (src->has_power) {
        dst->has_power = true;
        dst->is_power_saving = src->power.is_power_saving;
        dst->ls_secs = src->power.ls_secs;
        dst->min_wake_secs = src->power.min_wake_secs;
        dst->on_battery_shutdown_after_secs = src->power.on_battery_shutdown_after_secs;
        dst->wait_bluetooth_secs = src->power.wait_bluetooth_secs;
    }
    if (src->has_mqtt) {
        dst->has_mqtt = true;
        dst->mqtt_enabled = src->mqtt.enabled;
        snprintf(dst->mqtt_address, sizeof dst->mqtt_address, "%s", src->mqtt.address);
        snprintf(dst->mqtt_username, sizeof dst->mqtt_username, "%s", src->mqtt.username);
        snprintf(dst->mqtt_password, sizeof dst->mqtt_password, "%s", src->mqtt.password);
        snprintf(dst->mqtt_root, sizeof dst->mqtt_root, "%s", src->mqtt.root);
        dst->mqtt_encryption_enabled = src->mqtt.encryption_enabled;
        dst->mqtt_tls_enabled = src->mqtt.tls_enabled;
        dst->mqtt_map_reporting_enabled = src->mqtt.map_reporting_enabled;
        dst->mqtt_proxy_to_client_enabled = src->mqtt.proxy_to_client_enabled;
        dst->mqtt_map_publish_interval_secs = src->mqtt.map_report_settings.publish_interval_secs;
        dst->mqtt_map_position_precision = src->mqtt.map_report_settings.position_precision;
        dst->mqtt_map_should_report_location = src->mqtt.map_report_settings.should_report_location;
    }
    if (src->has_store_forward) {
        dst->has_store_forward = true;
        dst->store_forward_enabled = src->store_forward.enabled;
        dst->store_forward_heartbeat = src->store_forward.heartbeat;
        dst->store_forward_is_server = src->store_forward.is_server;
        dst->store_forward_records = src->store_forward.records;
        dst->store_forward_history_return_max = src->store_forward.history_return_max;
        dst->store_forward_history_return_window = src->store_forward.history_return_window;
    }
    if (src->has_telemetry) {
        dst->has_telemetry = true;
        dst->device_update_interval = src->telemetry.device_update_interval;
        dst->device_telemetry_enabled = src->telemetry.device_telemetry_enabled;
        dst->environment_measurement_enabled = src->telemetry.environment_measurement_enabled;
        dst->environment_update_interval = src->telemetry.environment_update_interval;
        dst->environment_screen_enabled = src->telemetry.environment_screen_enabled;
        dst->environment_display_fahrenheit = src->telemetry.environment_display_fahrenheit;
        dst->air_quality_enabled = src->telemetry.air_quality_enabled;
        dst->air_quality_interval = src->telemetry.air_quality_interval;
        dst->air_quality_screen_enabled = src->telemetry.air_quality_screen_enabled;
        dst->power_measurement_enabled = src->telemetry.power_measurement_enabled;
        dst->power_update_interval = src->telemetry.power_update_interval;
        dst->power_screen_enabled = src->telemetry.power_screen_enabled;
        dst->health_measurement_enabled = src->telemetry.health_measurement_enabled;
        dst->health_update_interval = src->telemetry.health_update_interval;
        dst->health_screen_enabled = src->telemetry.health_screen_enabled;
    }
    if (src->has_neighbor_info) {
        dst->has_neighbor_info = true;
        dst->neighbor_info_enabled = src->neighbor_info.enabled;
        dst->neighbor_info_interval = src->neighbor_info.update_interval;
        dst->neighbor_info_over_lora = src->neighbor_info.transmit_over_lora;
    }
    if (src->has_range_test) {
        dst->has_range_test = true;
        dst->range_test_enabled = src->range_test.enabled;
        dst->range_test_sender = src->range_test.sender;
        dst->range_test_save = src->range_test.save;
        dst->range_test_clear_on_reboot = src->range_test.clear_on_reboot;
    }
    if (src->has_paxcounter) {
        dst->has_paxcounter = true;
        dst->paxcounter_enabled = src->paxcounter.enabled;
        dst->paxcounter_interval = src->paxcounter.paxcounter_update_interval;
        dst->paxcounter_wifi_threshold = src->paxcounter.wifi_threshold;
        dst->paxcounter_ble_threshold = src->paxcounter.ble_threshold;
    }
    if (src->has_tak) {
        dst->has_tak = true;
        dst->tak_team = (uint8_t)src->tak.team;
        dst->tak_role = (uint8_t)src->tak.role;
    }
    if (src->has_ambient_lighting) {
        dst->has_ambient_lighting = true;
        dst->ambient_led_state = src->ambient_lighting.led_state;
        dst->ambient_current = src->ambient_lighting.current;
        dst->ambient_red = src->ambient_lighting.red;
        dst->ambient_green = src->ambient_lighting.green;
        dst->ambient_blue = src->ambient_lighting.blue;
    }
    if (src->has_status_message) {
        dst->has_status_message = true;
        inkwell_str_copy(dst->status_message, sizeof dst->status_message,
                         src->status_message.node_status);
    }
    if (src->has_detection_sensor) {
        dst->has_detection_sensor = true;
        dst->detection_enabled = src->detection_sensor.enabled;
        dst->detection_minimum_broadcast_secs = src->detection_sensor.minimum_broadcast_secs;
        dst->detection_state_broadcast_secs = src->detection_sensor.state_broadcast_secs;
        dst->detection_send_bell = src->detection_sensor.send_bell;
        inkwell_str_copy(dst->detection_name, sizeof dst->detection_name,
                         src->detection_sensor.name);
        dst->detection_monitor_pin = src->detection_sensor.monitor_pin;
        dst->detection_trigger_type = (uint8_t)src->detection_sensor.detection_trigger_type;
        dst->detection_use_pullup = src->detection_sensor.use_pullup;
    }
    if (src->has_external_notification) {
        const meshtastic_ModuleConfig_ExternalNotificationConfig *ext = &src->external_notification;
        dst->has_external_notification = true;
        dst->extnotif_enabled = ext->enabled;
        dst->extnotif_output_ms = ext->output_ms;
        dst->extnotif_nag_timeout = ext->nag_timeout;
        dst->extnotif_active = ext->active;
        dst->extnotif_use_pwm = ext->use_pwm;
        dst->extnotif_use_i2s_as_buzzer = ext->use_i2s_as_buzzer;
        dst->extnotif_output = (uint8_t)ext->output;
        dst->extnotif_output_vibra = ext->output_vibra;
        dst->extnotif_output_buzzer = ext->output_buzzer;
        dst->extnotif_alert_message = ext->alert_message;
        dst->extnotif_alert_message_vibra = ext->alert_message_vibra;
        dst->extnotif_alert_message_buzzer = ext->alert_message_buzzer;
        dst->extnotif_alert_bell = ext->alert_bell;
        dst->extnotif_alert_bell_vibra = ext->alert_bell_vibra;
        dst->extnotif_alert_bell_buzzer = ext->alert_bell_buzzer;
    }
    if (src->has_traffic_management) {
        const meshtastic_ModuleConfig_TrafficManagementConfig *tm = &src->traffic_management;
        dst->has_traffic_management = true;
        dst->traffic_position_min_interval_secs = tm->position_min_interval_secs;
        dst->traffic_nodeinfo_max_hops = tm->nodeinfo_direct_response_max_hops;
        dst->traffic_rate_limit_window_secs = tm->rate_limit_window_secs;
        dst->traffic_rate_limit_max_packets = tm->rate_limit_max_packets;
        dst->traffic_unknown_packet_threshold = tm->unknown_packet_threshold;
    }
    if (src->has_mesh_beacon) {
        const meshtastic_ModuleConfig_MeshBeaconConfig *beacon = &src->mesh_beacon;
        dst->has_mesh_beacon = true;
        dst->beacon_flags = beacon->flags;
        dst->beacon_interval_secs = beacon->broadcast_interval_secs;
        snprintf(dst->beacon_message, sizeof dst->beacon_message, "%s", beacon->broadcast_message);
        if (beacon->has_broadcast_offer_channel) {
            const meshtastic_ChannelSettings *offer = &beacon->broadcast_offer_channel;
            snprintf(dst->beacon_offer_name, sizeof dst->beacon_offer_name, "%s", offer->name);
            size_t psk_len = offer->psk.size;
            if (psk_len > sizeof dst->beacon_offer_psk) {
                psk_len = sizeof dst->beacon_offer_psk;
            }
            memcpy(dst->beacon_offer_psk, offer->psk.bytes, psk_len);
            dst->beacon_offer_psk_len = (uint8_t)psk_len;
        }
        dst->beacon_offer_region = (uint32_t)beacon->broadcast_offer_region;
        /* One past itself, so 0 can mean "not offered" on a row: see the store's note. */
        dst->beacon_offer_preset =
            beacon->has_broadcast_offer_preset ? (uint32_t)beacon->broadcast_offer_preset + 1U : 0U;
        for (size_t i = 0; i < beacon->broadcast_targets_count && i < MESH_UI_BEACON_TARGETS; ++i) {
            const meshtastic_ModuleConfig_MeshBeaconConfig_BroadcastTarget *target =
                &beacon->broadcast_targets[i];
            struct mesh_ui_beacon_target *slot = &dst->beacon_targets[i];
            slot->preset = target->has_preset ? (uint32_t)target->preset + 1U : 0U;
            slot->region = (uint32_t)target->region;
            slot->channel = target->has_channel_index ? target->channel_index + 1U : 0U;
        }
    }
    for (size_t i = 0; i < MESH_RADIO_SETTINGS_MAX_CHANNELS && i < MESH_UI_MAX_CHANNELS; ++i) {
        if (!src->has_channel[i]) {
            continue;
        }
        const meshtastic_Channel *channel = &src->channels[i];
        struct mesh_ui_channel_detail *detail = &dst->channels[i];
        dst->has_channels = true;
        detail->present = true;
        detail->index = (uint8_t)i;
        detail->role = (uint8_t)channel->role;
        if (channel->has_settings) {
            snprintf(detail->name, sizeof detail->name, "%s", channel->settings.name);
            size_t psk_len = channel->settings.psk.size;
            if (psk_len > sizeof detail->psk) {
                psk_len = sizeof detail->psk;
            }
            memcpy(detail->psk, channel->settings.psk.bytes, psk_len);
            detail->psk_len = (uint8_t)psk_len;
            detail->id = channel->settings.id;
            detail->uplink_enabled = channel->settings.uplink_enabled;
            detail->downlink_enabled = channel->settings.downlink_enabled;
            detail->position_precision = channel->settings.has_module_settings
                                             ? channel->settings.module_settings.position_precision
                                             : 0U;
            detail->is_muted =
                channel->settings.has_module_settings && channel->settings.module_settings.is_muted;
        }
    }
    /* The whole set as one link, for the Share screen's QR code. Built here rather than from
       the rows above for the reason store_settings.h gives: the link carries the radio's own
       LoRaConfig bytes, and the rows are this client's reading of them. Empty until the radio
       has finished answering and has a primary in what it answered. */
    dst->channels_settled = mesh_channel_share_settled(src);
    (void)mesh_channel_share_url(src, dst->share_url, sizeof dst->share_url);

    /* And this radio's own identity as a contact link, for the contact code screen. Same
       boundary and same reason: it is built from the owner record and the key the radio
       reported, not from the rows flattened above them. Empty until that reply has landed. */
    (void)mesh_contact_share_url(src, dst->contact_url, sizeof dst->contact_url);

    if (src->has_ui_config) {
        dst->has_ui_config = true;
        dst->ui_theme = (uint8_t)src->ui_config.theme;
        dst->ui_language = (uint32_t)src->ui_config.language;
        dst->ui_brightness = src->ui_config.screen_brightness;
        dst->ui_screen_timeout = src->ui_config.screen_timeout;
        dst->ui_alert_enabled = src->ui_config.alert_enabled;
        dst->ui_banner_enabled = src->ui_config.banner_enabled;
        dst->ui_ring_tone_id = src->ui_config.ring_tone_id;
        dst->ui_compass_mode = (uint8_t)src->ui_config.compass_mode;
        dst->ui_gps_format = (uint8_t)src->ui_config.gps_format;
        dst->ui_clockface_analog = src->ui_config.is_clockface_analog;
        dst->ui_screen_lock = src->ui_config.screen_lock;
        dst->ui_settings_lock = src->ui_config.settings_lock;
    }
    if (src->has_canned_messages) {
        dst->has_canned_messages = true;
        inkwell_str_copy(dst->canned_messages, sizeof dst->canned_messages, src->canned_messages);
    }
    if (src->has_ringtone) {
        dst->has_ringtone = true;
        inkwell_str_copy(dst->ringtone, sizeof dst->ringtone, src->ringtone);
    }
    if (src->has_connection_status) {
        const meshtastic_DeviceConnectionStatus *conn = &src->connection_status;
        struct mesh_ui_connection_status *out = &dst->connection;
        out->valid = true;
        if (conn->has_wifi) {
            out->has_wifi = true;
            out->wifi_connected = conn->wifi.status.is_connected;
            snprintf(out->wifi_ssid, sizeof out->wifi_ssid, "%s", conn->wifi.ssid);
            out->wifi_rssi = conn->wifi.rssi;
            out->wifi_ip = conn->wifi.status.ip_address;
            out->wifi_mqtt = conn->wifi.status.is_mqtt_connected;
            out->wifi_syslog = conn->wifi.status.is_syslog_connected;
        }
        if (conn->has_ethernet) {
            out->has_ethernet = true;
            out->ethernet_connected = conn->ethernet.status.is_connected;
            out->ethernet_ip = conn->ethernet.status.ip_address;
            out->ethernet_mqtt = conn->ethernet.status.is_mqtt_connected;
            out->ethernet_syslog = conn->ethernet.status.is_syslog_connected;
        }
        if (conn->has_bluetooth) {
            out->has_bluetooth = true;
            out->bluetooth_connected = conn->bluetooth.is_connected;
            out->bluetooth_pin = conn->bluetooth.pin;
            out->bluetooth_rssi = conn->bluetooth.rssi;
        }
        if (conn->has_serial) {
            out->has_serial = true;
            out->serial_connected = conn->serial.is_connected;
            out->serial_baud = conn->serial.baud;
        }
    }
    if (src->has_metadata) {
        dst->has_metadata = true;
        snprintf(dst->firmware_version, sizeof dst->firmware_version, "%s",
                 src->metadata.firmware_version);
        dst->hw_model = (uint32_t)src->metadata.hw_model;
        dst->has_wifi = src->metadata.hasWifi;
        dst->has_bluetooth_radio = src->metadata.hasBluetooth;
        dst->has_ethernet = src->metadata.hasEthernet;
        dst->has_pkc = src->metadata.hasPKC;
        dst->can_shutdown = src->metadata.canShutdown;
        dst->excluded_modules = src->metadata.excluded_modules;
        dst->has_xeddsa = src->metadata.has_xeddsa;
    }
}

/*
 * Watching a message the user just sent, so its delivery result reaches them. Only a DM with
 * want_ack has one to wait for; a broadcast is fire-and-forget and is never watched.
 */
void mesh_app_watch_sent(struct mesh_app *app, uint32_t packet_id, const char *peer) {
    if (app == NULL || packet_id == 0U) {
        return;
    }
    const size_t capacity = sizeof app->ui_sent_watch / sizeof app->ui_sent_watch[0];
    if (app->ui_sent_watch_count >= capacity) {
        /* Drop the oldest: a result nobody has seen in eight messages is not news any more. */
        memmove(&app->ui_sent_watch[0], &app->ui_sent_watch[1],
                (capacity - 1U) * sizeof app->ui_sent_watch[0]);
        app->ui_sent_watch_count = capacity - 1U;
    }
    struct mesh_app_sent_watch *slot = &app->ui_sent_watch[app->ui_sent_watch_count++];
    slot->packet_id = packet_id;
    snprintf(slot->peer, sizeof slot->peer, "%s", peer != NULL ? peer : "");
}

void mesh_app_take_tern_sends(struct mesh_app *app) {
    if (app == NULL || !app->tern_bound) {
        return;
    }
    struct mesh_tern_queued queued;
    while (mesh_tern_take_queued(&app->tern, &queued)) {
        char peer[MESH_UI_NAV_TARGET_NAME_MAX] = "";
        for (size_t i = 0; i < app->ui_tern_send_count; ++i) {
            if (app->ui_tern_sends[i].ticket == queued.ticket) {
                snprintf(peer, sizeof peer, "%s", app->ui_tern_sends[i].peer);
                memmove(&app->ui_tern_sends[i], &app->ui_tern_sends[i + 1U],
                        (app->ui_tern_send_count - i - 1U) * sizeof app->ui_tern_sends[0]);
                app->ui_tern_send_count -= 1U;
                break;
            }
        }
        if (queued.id != 0U) {
            mesh_app_watch_sent(app, queued.id, peer);
            continue;
        }
        /* The node refused it: no room, or an address it will not send to. Nothing was logged,
           so this is the only place the user hears of it. */
        char toast[MESH_UI_NAV_TOAST_MAX];
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_SEND_FAILED, -ECANCELED);
        mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
        inkwell_log_warn("ui", "Tern node refused the message to %s", peer);
    }
}

/* Announces the delivery result of anything being watched, once. Failures only: a delivered
   message already shows "ok" on its row, and a toast per message would be noise. */
static void mesh_app_report_delivery(struct mesh_app *app) {
    if (app == NULL || app->ui_sent_watch_count == 0U) {
        return;
    }
    const struct mesh_message_log *log = mesh_session_messages(&app->session);
    if (log == NULL) {
        return;
    }

    size_t kept = 0U;
    for (size_t i = 0; i < app->ui_sent_watch_count; ++i) {
        struct mesh_app_sent_watch *watch = &app->ui_sent_watch[i];
        const struct mesh_message *message = NULL;
        for (size_t j = 0; j < log->count; ++j) {
            const struct mesh_message *entry = mesh_message_log_at(log, j);
            if (entry != NULL && entry->packet_id == watch->packet_id) {
                message = entry;
                break;
            }
        }
        if (message == NULL) {
            continue; /* evicted from the ring; nothing left to report */
        }
        if (message->ack == MESH_MESSAGE_ACK_PENDING || message->ack == MESH_MESSAGE_ACK_WAITING) {
            app->ui_sent_watch[kept++] = *watch;
            continue;
        }
        if (message->ack == MESH_MESSAGE_ACK_FAILED) {
            char toast[MESH_UI_NAV_TOAST_MAX];
            inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_NOT_DELIVERED, watch->peer,
                               mesh_message_ack_error_to_string(message->ack_error));
            mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
        }
    }
    app->ui_sent_watch_count = kept;
}

/*
 * Announces what the radio has said about itself since the last publish, once each.
 *
 * Both counters run forwards for the life of a connection and are reset to 0 with the
 * handshake, so "seq differs from what we last saw" is the test rather than "seq is greater":
 * a reconnect restarts the count at 1, and a greater-than test would swallow the first
 * notification of every connection after a talkative one.
 */
static void mesh_app_report_radio_notices(struct mesh_app *app) {
    const struct mesh_client_notification *notice = mesh_session_notification(&app->session);
    if (notice != NULL && notice->seq != app->ui_notice_seq_seen) {
        app->ui_notice_seq_seen = notice->seq;
        if (notice->seq != 0U && notice->text[0] != '\0' &&
            app->config.run_mode == MESH_APP_RUN_FOREGROUND) {
            /* The radio's words verbatim: it is describing a decision the firmware took, and
               nothing this side of the link knows how to say it better. */
            mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), notice->text);
        }
    }

    const uint32_t reboots = app->session.reboot_notices;
    if (reboots != app->ui_reboot_notices_seen) {
        app->ui_reboot_notices_seen = reboots;
        /* The session has already re-run the config sync by the time this is read; the toast
           exists so a screen that empties and refills looks like an event rather than a
           glitch. */
        if (reboots != 0U && app->config.run_mode == MESH_APP_RUN_FOREGROUND) {
            mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(),
                                    inkcell_str(MESH_STR_TOAST_RADIO_RESTARTED));
        }
    }
}

/*
 * How a request to a MeshCore node ended: a login's answer, or silence. Readings that arrived
 * say so on the node's screen and need no toast; readings that did not are worth one, since
 * nothing else would ever say the press came to nothing. Each is a toast naming the node,
 * queued behind any still showing.
 */
static void mesh_app_report_meshcore_notice(struct mesh_app *app,
                                            const struct mesh_meshcore_notice *notice) {
    inkcell_str_id what;
    switch (notice->answer) {
    case MESH_MESHCORE_ANSWER_GUEST:
    case MESH_MESHCORE_ANSWER_ADMIN:
        /* As what, where the server said. */
        what = notice->login > MESH_NODE_LOGIN_IN ? MESH_STR_TOAST_LOGGED_IN_AS
                                                  : MESH_STR_TOAST_LOGGED_IN;
        break;
    case MESH_MESHCORE_ANSWER_REFUSED:
        what = MESH_STR_TOAST_LOGIN_REFUSED;
        break;
    case MESH_MESHCORE_ANSWER_SILENT:
        switch (notice->cmd) {
        case MESH_MESHCORE_CMD_SEND_STATUS_REQ:
            what = MESH_STR_TOAST_NO_STATUS;
            break;
        case MESH_MESHCORE_CMD_SEND_BINARY_REQ:
            what = MESH_STR_TOAST_NO_NEIGHBOURS;
            break;
        case MESH_MESHCORE_CMD_SEND_TXT_MSG:
            what = MESH_STR_TOAST_NO_COMMAND_REPLY;
            break;
        default:
            what = MESH_STR_TOAST_NO_ANSWER;
            break;
        }
        break;
    case MESH_MESHCORE_ANSWER_UNSENT:
        what = MESH_STR_TOAST_NOT_SENT;
        break;
    default:
        return;
    }
    inkwell_log_info("meshcore", "Request %u to 0x%08" PRIx32 " ended: %u", (unsigned)notice->cmd,
                     notice->node_id, (unsigned)notice->answer);
    if (app->config.run_mode != MESH_APP_RUN_FOREGROUND) {
        return;
    }
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    mesh_app_format_peer_name(mesh_session_handshake(&app->session), notice->node_id, name,
                              sizeof name);
    char toast[MESH_UI_NAV_TOAST_MAX];
    inkcell_str_format(toast, sizeof toast, what, name,
                       inkcell_str(mesh_ui_node_login_name(notice->login)));
    mesh_ui_store_post_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

/* Every one that ended since the last publish, oldest first: several commands can time out in
   one tick, and the one said last is not the only one worth saying. Past what the conversation
   keeps, the oldest are gone. */
static void mesh_app_report_meshcore_answers(struct mesh_app *app) {
    const uint32_t notices = app->meshcore.notices;
    uint32_t seen = app->ui_meshcore_notices_seen;
    if (notices - seen > MESH_MESHCORE_NOTICES_KEPT) {
        seen = notices - MESH_MESHCORE_NOTICES_KEPT;
    }
    app->ui_meshcore_notices_seen = notices;
    for (; seen != notices; ++seen) {
        mesh_app_report_meshcore_notice(
            app, &app->meshcore.notice_log[seen % MESH_MESHCORE_NOTICES_KEPT]);
    }
    /* The radio says its list is full with every node it then hears, so this is said on the
       way in and again only after a removal has made room and the list filled once more. */
    if (app->meshcore.contacts_full && !app->ui_meshcore_full_told) {
        mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(),
                                inkcell_str(MESH_STR_TOAST_CONTACTS_FULL));
    }
    app->ui_meshcore_full_told = app->meshcore.contacts_full;
    if (app->meshcore.share_refusals != app->ui_meshcore_share_refusals_seen) {
        app->ui_meshcore_share_refusals_seen = app->meshcore.share_refusals;
        char name[MESH_UI_NAV_TARGET_NAME_MAX];
        char toast[MESH_UI_NAV_TOAST_MAX];
        mesh_app_format_peer_name(&app->session.handshake, app->meshcore.share_refused_node, name,
                                  sizeof name);
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_SHARE_NO_ADVERT, name);
        mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
    }
}

/*
 * The key-verification ceremony: expired, published, and put in front of the user.
 *
 * Three jobs, and they are one function because they are one question asked at three levels.
 * Nothing on the wire ends an exchange, so the expiry has to be driven from somewhere that
 * runs; the sheet has to be opened by the app because what raises it is a ClientNotification
 * rather than a press; and what the sheet *says* has to be published, because the nav holds
 * only whether it is on screen.
 *
 * The rule for when the sheet comes back is the whole of the behaviour worth reading twice.
 * It opens when the stage changes to one that asks something, and not otherwise - so "Later"
 * on the waiting sheet gets out of the way and stays out of the way, while the question that
 * arrives two minutes later does interrupt. A sheet that reopened on every publish would be
 * unclosable; one that never reopened would lose the ceremony.
 */
static void mesh_app_report_key_verification(struct mesh_app *app) {
    /* The expiry first, so the rest of this reads an exchange that is still worth showing. */
    struct mesh_key_verification expired;
    if (mesh_session_verify_key_tick(&app->session, &expired)) {
        if (app->config.run_mode == MESH_APP_RUN_FOREGROUND) {
            char toast[MESH_UI_NAV_TOAST_MAX];
            inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_VERIFY_TIMEOUT,
                               expired.remote_name[0] != '\0'
                                   ? expired.remote_name
                                   : inkcell_str(MESH_STR_COMMON_UNKNOWN));
            mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
        }
    }

    const struct mesh_key_verification *const live = mesh_session_verification(&app->session);

    /* Flattened onto the UI's own record, which is where the seam is: the sheet needs the
       stage, the digits and the characters, and none of the clocks the core keeps for the
       expiry above. See struct mesh_ui_verification. */
    struct mesh_ui_verification published;
    memset(&published, 0, sizeof published);
    published.stage = live->stage;
    published.we_initiated = live->we_initiated;
    published.remote_node = live->remote_node;
    published.security_number = live->security_number;
    (void)inkwell_str_copy(published.remote_name, sizeof published.remote_name, live->remote_name);
    (void)inkwell_str_copy(published.characters, sizeof published.characters, live->characters);
    mesh_ui_store_set_verification(&app->ui_store, &published);

    const bool moved = live->seq != app->ui_verify_seq_seen;
    const bool new_question = live->stage != app->ui_verify_stage_shown;
    app->ui_verify_seq_seen = live->seq;
    if (!moved && !new_question) {
        return;
    }

    /*
     * The two overlays are mutually exclusive and the stage decides which: the security number
     * is collected on the keyboard (it is the one stage that takes something *in*), and every
     * other question is the sheet. Closing the one that does not belong to this stage is what
     * stops a prompt outliving the question it was asked for - a link that drops mid-ceremony
     * resets the exchange to IDLE, and this is where that reaches the screen.
     *
     * `ui_verify_stage_shown` moves only once the overlay is actually up, which is the whole of
     * how a deferred prompt gets a second chance. Both overlays stand aside for a BlueZ pairing
     * prompt - it is blocking a bond on a thirty-second clock - and recording the stage anyway
     * would mean the question was never asked again: `new_question` would be false on every
     * publish afterwards, and the ceremony would run out its five minutes behind a screen that
     * had already gone.
     */
    if (live->stage == (uint8_t)MESH_KEY_VERIFICATION_ENTER_NUMBER) {
        mesh_ui_store_close_verify_sheet(&app->ui_store);
        if (mesh_ui_store_open_verify_number(&app->ui_store)) {
            app->ui_verify_stage_shown = live->stage;
        }
        return;
    }
    mesh_ui_store_close_verify_number(&app->ui_store);
    if (new_question && mesh_key_verification_active(live) &&
        app->config.run_mode == MESH_APP_RUN_FOREGROUND) {
        if (mesh_ui_store_open_verify_sheet(&app->ui_store)) {
            app->ui_verify_stage_shown = live->stage;
        }
        return;
    }
    /* Nothing to show: an exchange that ended, or a run mode with no screen to show it on.
       Either way the stage is settled, so record it and take the sheet away. */
    app->ui_verify_stage_shown = live->stage;
    if (!mesh_key_verification_active(live)) {
        mesh_ui_store_close_verify_sheet(&app->ui_store);
    }
}

/*
 * Announces the newest unseen critical alert, once.
 *
 * The Messages tab may not be the one on screen, and an ALERT_APP message is by definition the
 * one thing the firmware expects a client to interrupt for. Only the newest is announced: three
 * alerts arriving together are one situation, and three toasts in a row would show the user the
 * last one anyway.
 *
 * Only inbound, and only alerts. A detection is a sensor announcing itself, which belongs in
 * the conversation and not in front of whatever the user is doing.
 */
static void mesh_app_report_alerts(struct mesh_app *app) {
    const struct mesh_message_log *log = mesh_session_messages(&app->session);
    if (log == NULL || log->count == 0U) {
        return;
    }

    const struct mesh_message *newest = NULL;
    for (size_t i = log->count; i > 0U; --i) {
        const struct mesh_message *entry = mesh_message_log_at(log, i - 1U);
        if (entry != NULL && entry->kind == MESH_MESSAGE_KIND_ALERT &&
            entry->direction == MESH_MESSAGE_INBOUND) {
            newest = entry;
            break;
        }
    }
    if (newest == NULL || newest->packet_id == app->ui_alert_announced_id) {
        return;
    }
    app->ui_alert_announced_id = newest->packet_id;
    if (app->config.run_mode != MESH_APP_RUN_FOREGROUND) {
        return;
    }

    /* The sender's name and then the alert itself, truncated by the toast rather than by us -
       the first words of an alert are the ones that say what it is. */
    char peer[MESH_UI_NAV_TARGET_NAME_MAX];
    mesh_app_format_peer_name(mesh_session_handshake(&app->session), newest->from, peer,
                              sizeof peer);
    char toast[MESH_UI_NAV_TOAST_MAX];
    /* Built in two steps rather than one snprintf: the alert body is up to 233 bytes against a
       64-byte toast, and letting one format truncate it is both a compiler warning and a
       formatting decision made by accident. The name is bounded first so the text keeps
       whatever room is left, because the first words of an alert are the ones that say what
       it is. */
    const int prefix = inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ALERT_FROM, peer);
    if (prefix > 0 && (size_t)prefix < sizeof toast) {
        (void)inkwell_str_copy(toast + prefix, sizeof toast - (size_t)prefix, newest->text);
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

/*
 * Announces the newest unseen direct message, once.
 *
 * mesh_app_report_alerts()'s shape and its reasoning, with three conditions of its own, because
 * an ordinary message is worth less interruption than a critical alert and has to earn it:
 *
 *   - it is muted, and then it is not announced at all. That is the whole of what the press on
 *     the conversation list buys, and the predicate is the store's so that the tab badge, this
 *     notice and the row's own bell cannot disagree about who is muted.
 *   - the user is already looking at it. A notice sliding over the transcript to report the
 *     bubble that has just appeared on it is the client talking to itself; the all-traffic view
 *     counts as looking at it, because every conversation is on that screen.
 *   - it is the first pass. See ui_message_announce_primed.
 *
 * Every unseen one is announced rather than only the newest, which is where this parts company
 * with the alerts above and why the snackbar grew a queue. Three alerts arriving together are
 * one situation and the last of them describes it; three messages from three people are three
 * things somebody said to you, and showing the last is losing two. They post rather than set,
 * so they wait for whatever is on the snackbar instead of overwriting it - see
 * mesh_ui_nav_post_toast(). The queue's own depth is what bounds a burst.
 *
 * A log whose last announcement has since been evicted falls back to the newest alone: the
 * alternative is replaying however much of the ring is unaccounted for, which after a long
 * absence is the whole of it.
 */
static void mesh_app_report_direct_messages(struct mesh_app *app) {
    /*
     * The first pass adopts whatever the cache brought with it and says none of it - see
     * ui_message_announce_primed.
     *
     * Taken before the empty-log guard below, and that is the whole reason it is up here: a
     * client that starts with no cache at all would otherwise return without priming, and spend
     * the priming on the first message that genuinely arrived.
     */
    const bool announce = app->ui_message_announce_primed;
    app->ui_message_announce_primed = true;

    const struct mesh_message_log *log = mesh_session_messages(&app->session);
    if (log == NULL || log->count == 0U) {
        return;
    }

    /* Start after the last one announced. */
    size_t next = 0U;
    bool lost = false;
    if (app->ui_message_announced_id != 0U) {
        bool found = false;
        for (size_t i = 0; i < log->count; ++i) {
            const struct mesh_message *entry = mesh_message_log_at(log, i);
            if (entry != NULL && entry->packet_id == app->ui_message_announced_id) {
                next = i + 1U;
                found = true;
                break;
            }
        }
        /*
         * The message we last announced is not in the log any more, so where we had got to is
         * unknowable - and the honest answer to that is to say nothing and take our place again
         * from the newest, exactly as a launch does.
         *
         * The reachable way in is a *delete* rather than the ring: the log holds 64 and this
         * runs on every publish, so an eviction would need 64 messages between two turns of the
         * loop. Deleting the conversation the cursor was pointing into is one press, and
         * treating the deletion as "everything since is new" announced whatever inbound message
         * happened to be last - somebody else's, and one the user had already been told about,
         * arriving as a notice a second after they pressed delete.
         */
        if (!found) {
            lost = true;
            next = 0U;
        }
    }

    const struct mesh_ui_nav *nav = &app->ui_store.nav;
    const bool foreground = (app->config.run_mode == MESH_APP_RUN_FOREGROUND);

    for (size_t i = next; i < log->count; ++i) {
        const struct mesh_message *entry = mesh_message_log_at(log, i);
        if (entry == NULL) {
            continue;
        }
        /* A reaction has no bubble and no words to put in a notice - the whole of what it says
           is which message it is about - so it is skipped here exactly as the transcript and
           the unread count skip it. */
        if (entry->direction != MESH_MESSAGE_INBOUND || entry->is_reaction) {
            continue;
        }
        if (entry->to == MESH_MESSAGE_BROADCAST_ADDR) {
            continue;
        }
        /* An alert already announced itself, in its own words and its own sentence. */
        if (entry->kind != (uint8_t)MESH_MESSAGE_KIND_TEXT) {
            continue;
        }
        /* Nothing to remember it by, so it could never be marked announced. */
        if (entry->packet_id == 0U) {
            continue;
        }
        /*
         * History the user asked for, which is the one kind of inbound message that is not news.
         * radio_request_history() promises the fetched messages arrive in the transcript and are
         * counted by the section's own row, and nowhere else; a window of direct messages would
         * otherwise come back as a burst of notices about conversations from hours ago.
         *
         * Above the cursor rather than below it, with the other skips for things that could
         * never be announced at all, rather than with the mute and the open thread - those are a
         * message worth announcing that this moment does not want.
         */
        if (entry->replayed) {
            continue;
        }

        app->ui_message_announced_id = entry->packet_id;
        if (!announce || lost || !foreground) {
            continue;
        }
        if (mesh_ui_store_conversation_muted(&app->ui_store, (uint8_t)MESH_UI_CONVERSATION_DIRECT,
                                             entry->from, 0U)) {
            continue;
        }
        /* Already on screen: a notice reporting the bubble the reader is looking at is the
           client talking to itself. All traffic counts, because every conversation is there. */
        if (nav->thread_open && (nav->inbox || nav->target_node == entry->from)) {
            continue;
        }

        /* The sender's name, then what they said - the alert's two steps and for its reason: the
           body is up to 233 bytes against a 64-byte notice, and letting one format truncate the
           pair is a formatting decision made by accident. */
        char peer[MESH_UI_NAV_TARGET_NAME_MAX];
        mesh_app_format_peer_name(mesh_session_handshake(&app->session), entry->from, peer,
                                  sizeof peer);
        char toast[MESH_UI_NAV_TOAST_MAX];
        const int prefix =
            inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_MESSAGE_FROM, peer);
        if (prefix > 0 && (size_t)prefix < sizeof toast) {
            (void)inkwell_str_copy(toast + prefix, sizeof toast - (size_t)prefix, entry->text);
        }
        mesh_ui_store_post_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
    }
}

/*
 * Announces nodes the mesh has told us about for the first time: by name when there is one, as a
 * count when a burst arrived together.
 *
 * Held until a sync has *completed*, and that is the burst's reason. A sync against a roster
 * that already has nodes in it brings back whoever the radio heard while this client was not
 * running, one NodeInfo at a time across several seconds - so announcing as they land would be
 * a notice per node, and the user would read the last of five. Waiting for the sync to finish
 * makes them one notice with the right number in it. Completed rather than merely not running:
 * a link that drops mid-sync clears the request too, and announcing the half that had landed
 * would leave the retry to announce the other half as a second batch.
 *
 * Posted rather than set. A node discovery is something arriving, like a direct message, and
 * it waits behind whatever is showing rather than replacing it - which matters most when the
 * node was discovered *by* that message: the packet that brought a stranger's first words also
 * put them in the roster, and the words are the better notice. The batching above is what
 * keeps the queue from filling with one notice per node. Nothing while the Nodes tab is up -
 * the list is marking them already, and a notice reporting a row the reader is looking at is
 * the client talking to itself.
 */
static void mesh_app_report_new_nodes(struct mesh_app *app) {
    const uint32_t latest = mesh_session_nodes_discovered(&app->session);
    if (latest == app->ui_nodes_announced) {
        return;
    }
    /* Seen on the list is announced, sync or no sync: a reader who watched the rows arrive during
       a long replay and then walked away must not be told about them when it completes. */
    if (mesh_ui_nav_nodes_list_up(&app->ui_store.nav)) {
        app->ui_nodes_announced = latest;
        return;
    }
    const struct mesh_handshake_status *status = mesh_session_handshake(&app->session);
    if (status == NULL || !status->config_complete) {
        return;
    }
    const uint32_t fresh = latest - app->ui_nodes_announced;
    app->ui_nodes_announced = latest;
    if (app->config.run_mode != MESH_APP_RUN_FOREGROUND) {
        return;
    }

    /* The newest discovery by its stamp. A single one is named; it can have been forgotten or
       evicted since, in which case there is nobody to name and the count says it instead. */
    const struct mesh_node_summary *newest = NULL;
    if (status != NULL && fresh == 1U) {
        for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
            if (status->nodes[i].discovered == latest) {
                newest = &status->nodes[i];
                break;
            }
        }
    }
    char toast[MESH_UI_NAV_TOAST_MAX];
    if (newest != NULL) {
        char name[MESH_UI_NAV_TARGET_NAME_MAX];
        mesh_app_format_peer_name(status, newest->node_id, name, sizeof name);
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_NODE_NEW, name);
    } else {
        inkcell_str_format_plural(toast, sizeof toast, MESH_STR_TOAST_NODES_NEW_ONE, fresh,
                                  (unsigned)fresh);
    }
    mesh_ui_store_post_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
    inkwell_log_info("app", "Discovered %u new node%s", (unsigned)fresh, fresh == 1U ? "" : "s");
}

/* Nodes that have to appear on one sync before the divergence is worth interrupting for. */
#define MESH_APP_OFF_RADIO_HINT_MIN 8U

/*
 * Announces the roster and the radio's NodeDB parting company, once per sync.
 *
 * The roster outliving the radio's database is the point of having one - the radio holds 80
 * entries and evicts, so ours is often the only copy - but it makes one moment look broken:
 * after a NodeDB reset the Status screen says two nodes and the Nodes tab says eighty-one,
 * with nothing on either screen saying why. The Nodes tab now marks those rows, and this says
 * it once, in front of whatever the user is looking at, with the row that clears them named.
 *
 * A rise since the last completed sync is the trigger, not the count: a roster that has held
 * the same orphans for a week is not news, and the threshold below keeps an ordinary connect -
 * where the radio has evicted a node or two since we last looked - from saying anything at all.
 *
 * It counts what the row it names would drop rather than every off-radio node, so a toast that
 * sends the user to Settings never sends them to a row that has nothing to do: a roster whose
 * orphans are all pinned says nothing here.
 */
static void mesh_app_report_off_radio_nodes(struct mesh_app *app) {
    const struct mesh_handshake_status *status = mesh_session_handshake(&app->session);
    if (status == NULL || !status->config_complete ||
        status->config_complete_id == app->ui_nodes_off_radio_sync_id) {
        return;
    }
    const uint32_t before = app->ui_nodes_off_radio_seen;
    const uint32_t now = mesh_session_forgettable_nodes(&app->session, true);
    app->ui_nodes_off_radio_sync_id = status->config_complete_id;
    app->ui_nodes_off_radio_seen = now;
    if (now <= before || now - before < MESH_APP_OFF_RADIO_HINT_MIN ||
        app->config.run_mode != MESH_APP_RUN_FOREGROUND) {
        return;
    }
    char toast[MESH_UI_NAV_TOAST_MAX];
    inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_NODES_OFF_RADIO, now);
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
    inkwell_log_info("app", "Roster and NodeDB diverged: %" PRIu32 " off radio, was %" PRIu32, now,
                     before);
}

void mesh_app_publish_ui_state(struct mesh_app *app) {
    if (app == NULL) {
        return;
    }

    mesh_ui_store_tick(&app->ui_store, inkwell_time_monotonic_ms());
    mesh_app_take_tern_sends(app);
    mesh_app_take_tern_off(app);
    mesh_app_report_delivery(app);
    mesh_app_report_radio_notices(app);
    mesh_app_report_meshcore_answers(app);
    mesh_app_report_alerts(app);
    mesh_app_report_direct_messages(app);
    mesh_app_report_off_radio_nodes(app);
    mesh_app_report_new_nodes(app);
    mesh_app_report_key_verification(app);

    struct mesh_transport *ble = mesh_ble_transport();
    if (ble == NULL) {
        mesh_ui_store_set_transport_status(&app->ui_store,
                                           inkcell_str(MESH_STR_TRANSPORT_UNAVAILABLE));
        return;
    }

    const struct mesh_transport *active = mesh_app_active_transport();
    const char *transport_status =
        (active != NULL && active->ops != NULL && active->ops->status != NULL)
            ? active->ops->status(active)
            : NULL;
    mesh_ui_store_set_transport_status(
        &app->ui_store,
        transport_status != NULL ? transport_status : inkcell_str(MESH_STR_TRANSPORT_UNKNOWN));

    /*
     * The two facts a crash report wants about the moment before the fault: where the reader
     * was, and what the link was doing.
     *
     * Refreshed here, on every publish, rather than from the places that move the nav. That is
     * the same argument the route itself is built on - eleven presses open a level, and a note
     * updated by each of them is a note one of them forgets. Publishing already happens whenever
     * anything the user can see has changed, and a bounded copy into a static buffer is cheap
     * enough to do unconditionally.
     */
    struct mesh_ui_route place;
    mesh_ui_route_of(&app->ui_store.nav, &place);
    char route_note[INKWELL_CRASH_NOTE_MAX];
    mesh_ui_route_describe(&place, route_note, sizeof route_note);
    inkwell_crash_note(MESH_CRASH_NOTE_ROUTE, route_note);
    inkwell_crash_note(MESH_CRASH_NOTE_TRANSPORT, transport_status);

    struct mesh_ui_device ui_devices[MESH_UI_MAX_DEVICES];
    memset(ui_devices, 0, sizeof(ui_devices));
    size_t device_count = 0U;

    const char *connected_address = mesh_app_connected_identifier();
    bool connected_address_seen = false;

    /* Announce a dropped link once; auto-connect brings it back and the footer tracks it. */
    const bool link_connected = (connected_address != NULL && connected_address[0] != '\0');
    if (app->ui_link_was_connected && !link_connected &&
        app->config.run_mode == MESH_APP_RUN_FOREGROUND) {
        mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(),
                                inkcell_str(MESH_STR_TOAST_LINK_LOST));
    }
    app->ui_link_was_connected = link_connected;

    if (link_connected) {
        app->ui_report_link_error = false;
    }

    /* USB ports first: a plugged-in node needs no pairing and no range, so it is the one you
       almost always want, and putting it at the top makes it the default cursor row. */
    struct inkwell_serial_port_info serial_devices[MESH_SERIAL_MAX_DEVICES];
    const size_t serial_count = mesh_serial_transport_get_devices(
        mesh_serial_transport(), serial_devices, MESH_SERIAL_MAX_DEVICES);
    for (size_t i = 0; i < serial_count && device_count < MESH_UI_MAX_DEVICES; ++i) {
        struct mesh_ui_device *slot = &ui_devices[device_count];
        /* Before the bind there is no tty, so the sysfs id is all we can address it by. */
        const char *identifier =
            serial_devices[i].path[0] != '\0' ? serial_devices[i].path : serial_devices[i].id;
        inkwell_str_copy(slot->identifier, sizeof slot->identifier, identifier);
        snprintf(slot->name, sizeof slot->name, "%s", serial_devices[i].name);
        slot->kind = (uint8_t)MESH_UI_DEVICE_SERIAL;
        slot->rssi = 0;
        slot->in_range = true; /* a port that is enumerated is plugged in */
        slot->paired = true;   /* a cable has nothing to bond */
        slot->bootloader = !mesh_serial_device_is_radio(&serial_devices[i]);
        slot->connected = (connected_address != NULL && connected_address[0] != '\0' &&
                           strcmp(connected_address, identifier) == 0);
        if (slot->connected) {
            connected_address_seen = true;
        }
        ++device_count;
    }

    struct inkwell_ble_device ble_devices[MESH_UI_MAX_DEVICES];
    const size_t ble_count = mesh_ble_transport_get_devices(ble, ble_devices, MESH_UI_MAX_DEVICES);
    /* Which row the link is working on. Not the same as connected: a BLE connect is several
       seconds of pairing and service discovery before it is a connection. */
    const char *pending_address = mesh_ble_transport_pending_address(ble);
    for (size_t i = 0; i < ble_count && device_count < MESH_UI_MAX_DEVICES; ++i) {
        struct mesh_ui_device *slot = &ui_devices[device_count];
        /* Both sources are fixed-size arrays BlueZ filled in, not strings we can prove are
           terminated - a full 64-byte name with no NUL would send `%s` reading on into the next
           device in the array. inkwell_str_copy stops at the destination's size either way, which
           is what it was written for. */
        inkwell_str_copy(slot->identifier, sizeof slot->identifier, ble_devices[i].address);
        inkwell_str_copy(slot->name, sizeof slot->name, ble_devices[i].name);
        slot->kind = (uint8_t)MESH_UI_DEVICE_BLE;
        /* While a link holds the scan down no reading is live: the listing is not re-read
           for the length of a link, so what it still carries is frozen at the connect, and
           what BlueZ had already dropped the last scan's record stands in for. Either way the
           row says it is the last scan's. See enum mesh_ui_device_reading. */
        int16_t rssi = ble_devices[i].rssi;
        const bool held = mesh_ble_transport_scan_held(ble);
        bool last_scan = false;
        if (ble_devices[i].in_range && !held) {
            slot->reading = (uint8_t)MESH_UI_READING_LIVE;
        } else if (ble_devices[i].in_range ||
                   mesh_ble_transport_last_heard(ble, ble_devices[i].address, &rssi)) {
            slot->reading = (uint8_t)MESH_UI_READING_LAST_SCAN;
            last_scan = true;
        } else {
            rssi = 0;
            slot->reading =
                held ? (uint8_t)MESH_UI_READING_SCAN_HELD : (uint8_t)MESH_UI_READING_NONE;
        }
        if (rssi < INT8_MIN) {
            rssi = INT8_MIN;
        } else if (rssi > INT8_MAX) {
            rssi = INT8_MAX;
        }
        slot->rssi = (int8_t)rssi;
        slot->paired = ble_devices[i].paired;
        slot->busy =
            (pending_address != NULL && strcmp(pending_address, ble_devices[i].address) == 0);
        slot->connected = (connected_address != NULL && connected_address[0] != '\0' &&
                           strcmp(connected_address, ble_devices[i].address) == 0);
        /* A radio answering us is better evidence of range than any advertisement, and the
           scan is held down for the whole of a link - so the node we are on says so even
           after BlueZ has dropped the RSSI it was last heard at. A connect that is merely in
           flight is not evidence of anything: pressing A on a row for a radio that is at home
           would otherwise turn it "in range" with a 0 dBm reading for the whole of the
           connect timeout, and count it on the Status card while it did. */
        slot->in_range = ble_devices[i].in_range || last_scan || slot->connected;
        const char *const preferred = app->config.preferred_ble_device;
        slot->preferred =
            preferred[0] != '\0' && (strcasecmp(preferred, ble_devices[i].address) == 0 ||
                                     strcasecmp(preferred, ble_devices[i].name) == 0);
        if (slot->connected) {
            connected_address_seen = true;
        }
        ++device_count;
    }

    if (connected_address != NULL && connected_address[0] != '\0' && !connected_address_seen &&
        device_count < MESH_UI_MAX_DEVICES) {
        struct mesh_ui_device *slot = &ui_devices[device_count];
        /*
         * The link that is up but in nobody's list.
         *
         * For BLE and USB this is a race - a connect that beat its own discovery - and the row
         * is replaced by the real one the moment the scan catches up. For a network link it is
         * the steady state: nothing enumerates a host, so this is the only row a TCP link will
         * ever have, and what it says about itself is what the whole client says about itself
         * in the line under the keycaps.
         *
         * Which is why the kind is stated rather than left to the memset. BLE is 0, so an unset
         * `kind` is a Bluetooth radio - and a renderer asks it three separate questions. The
         * network link drew a Bluetooth disc, reported `0dBm` (the reading this file refuses
         * everywhere else, because an absent RSSI read as a number is the *strongest* signal on
         * the screen) and offered Y to forget a bond that was never made.
         */
        const bool over_network = (active == mesh_tcp_transport());

        snprintf(slot->identifier, sizeof slot->identifier, "%s", connected_address);
        slot->kind = over_network ? (uint8_t)MESH_UI_DEVICE_TCP : (uint8_t)MESH_UI_DEVICE_BLE;
        /*
         * A placeholder name is for something that is going to arrive. A radio's advertisement
         * does; a host's does not, so on a network link "Connected" would have stood
         * permanently where the address goes, and the address is the only thing about this row
         * the reader did not already know. Left empty, every label falls back to `identifier`.
         */
        if (!over_network) {
            snprintf(slot->name, sizeof slot->name, "%s",
                     inkcell_str(MESH_STR_DEVICES_CONNECTED_NAME));
        }
        slot->rssi = 0;
        /* The scan is held down while a link is up, so the node we are talking to has no
           fresh RSSI - but a radio answering us is the strongest evidence of range there is.
           A host answers from anywhere, so it is evidence of no distance at all. */
        slot->in_range = !over_network;
        slot->connected = true;
        ++device_count;
    }

    mesh_ui_store_set_discovery(&app->ui_store, ui_devices, device_count);
    /*
     * And the network address, which is not one of those rows and must not become one.
     *
     * `devices` is what discovery found; a host somebody wrote down was found by nobody, and it
     * exists whether or not anything answers at it - a cable is plugged in or it is not and a
     * node is advertising or it is not, but an address stays written down with the WiFi off.
     * The Devices tab's last row is where it is shown, and that row is also the only way to
     * type one. Taken from the transport rather than from `config` because a connect writes
     * the transport's copy, so this is the address auto-connect will actually reach for.
     */
    mesh_ui_store_set_network_host(&app->ui_store,
                                   mesh_tcp_transport_configured_target(mesh_tcp_transport()));

    /*
     * The BlueZ pairing agent's question, if it has one. It arrives in the middle of a connect
     * and BlueZ holds the bond open until it is answered, so the prompt is raised from here
     * rather than by a key press - and taken down again the moment the request is gone,
     * however it ended.
     */
    {
        struct mesh_ble_pairing_request request;
        if (mesh_ble_transport_pairing_request(ble, &request) &&
            !mesh_app_handoff_answer_pin(app, ble, &request)) {
            /* The advertised name beats a MAC on a 40-column prompt. */
            char label[MESH_UI_NAV_TARGET_NAME_MAX];
            snprintf(label, sizeof label, "%s", request.label);
            for (size_t i = 0; i < device_count; ++i) {
                if (ui_devices[i].kind == (uint8_t)MESH_UI_DEVICE_BLE &&
                    ui_devices[i].name[0] != '\0' &&
                    strcmp(ui_devices[i].identifier, request.address) == 0) {
                    inkwell_str_copy(label, sizeof label, ui_devices[i].name);
                    break;
                }
            }
            mesh_ui_store_open_passkey_prompt(&app->ui_store, label, request.passkey,
                                              request.kind ==
                                                  (uint8_t)INKWELL_BLE_AGENT_REQUEST_CONFIRM);
        } else {
            mesh_ui_store_close_passkey_prompt(&app->ui_store);
        }
    }

    bool preferences_modified = false;
    /*
     * A network link is deliberately not remembered here.
     *
     * This history is what auto-connect ranks a *scan* with - which of the radios in the list is
     * most recently yours - and a network host is not in any scan: it is found in configuration,
     * which already remembers it. Recorded, it would be filed under the only other kind there is,
     * so an IP address would sit in the BLE history as a preferred device no advertisement can
     * ever match, pushing a real radio out of eight slots to do it.
     */
    if (connected_address != NULL && connected_address[0] != '\0' &&
        active != mesh_tcp_transport()) {
        const uint8_t connected_kind = (active == mesh_serial_transport())
                                           ? (uint8_t)MESH_UI_DEVICE_SERIAL
                                           : (uint8_t)MESH_UI_DEVICE_BLE;
        /* The helper raises ui_preferences_dirty when the file needs rewriting, which the
           flush at the end of this function already acts on. */
        mesh_app_note_connected_device(app, connected_address, connected_kind);
    }

    if (app->publish_cache == NULL) {
        app->publish_cache = calloc(1U, sizeof *app->publish_cache);
    }
    struct mesh_app_publish_cache *cache = app->publish_cache;
    const struct mesh_handshake_status *source_status = mesh_session_handshake(&app->session);
    const struct mesh_message_log *source_messages = mesh_session_messages(&app->session);
    const bool handshake_changed =
        cache == NULL || !cache->valid ||
        memcmp(&cache->handshake, source_status, sizeof *source_status) != 0;
    const bool messages_changed =
        cache == NULL || !cache->valid ||
        memcmp(&cache->messages, source_messages, sizeof *source_messages) != 0;
    const bool roster_changed =
        handshake_changed || messages_changed ||
        cache->roster_owner != mesh_session_roster_owner(&app->session) ||
        cache->link_up != mesh_session_attached(&app->session) ||
        cache->lifetime_revision != app->lifetime.revision ||
        memcmp(&cache->preferences, &app->ui_preferences, sizeof app->ui_preferences) != 0;
    const struct mesh_waypoint_book *source_waypoints = mesh_session_waypoints(&app->session);
    const bool waypoints_changed =
        cache == NULL || !cache->valid ||
        memcmp(&cache->waypoints, source_waypoints, sizeof *source_waypoints) != 0;
    const bool message_view_changed = handshake_changed || messages_changed ||
                                      cache->locale != inkcell_i18n_locale() ||
                                      memcmp(&cache->restored_messages, &app->ui_messages_cached,
                                             sizeof app->ui_messages_cached) != 0;
    const struct mesh_handshake_status *status = source_status;
    const bool handshake_active = status->request_in_flight || status->config_complete ||
                                  status->has_my_info || status->has_config ||
                                  (status->node_count > 0U);

    if (roster_changed && handshake_active) {
        /* Static: ~200 KB, too large for a handheld's stack; publishing is the one loop's. */
        static struct mesh_ui_handshake_state ui_handshake;
        memset(&ui_handshake, 0, sizeof(ui_handshake));
        ui_handshake.request_in_flight = status->request_in_flight;
        ui_handshake.request_id = status->request_id;
        ui_handshake.config_complete = status->config_complete;
        ui_handshake.config_complete_id = status->config_complete_id;
        ui_handshake.has_my_info = status->has_my_info;
        ui_handshake.has_config = status->has_config;
        ui_handshake.sync_nodes = (uint32_t)mesh_session_synced_nodes(&app->session);
        ui_handshake.link_up = mesh_session_attached(&app->session);
        /* The roster outlives the connection, so a node list on screen is not proof of a live
           sync: what makes it live is something from this connection having arrived. */
        ui_handshake.roster_owner = mesh_session_roster_owner(&app->session);
        /* What each forget row would drop, counted over the whole session roster rather than
           the rows copied below, and through the same predicate the forget itself uses, so a
           row's number is what the press removes. The
           Nodes tab's "off radio" total is a different question and is counted from the rows
           it draws. */
        ui_handshake.nodes_forgettable_off_radio =
            mesh_session_forgettable_nodes(&app->session, true);
        ui_handshake.nodes_forgettable_all = mesh_session_forgettable_nodes(&app->session, false);
        ui_handshake.nodes_discovered = mesh_session_nodes_discovered(&app->session);
        ui_handshake.nodes_heard_ever =
            mesh_app_lifetime_u32(&app->lifetime, MESH_LIFETIME_NODES_HEARD);
        ui_handshake.nodes_heard_ever_rf =
            mesh_app_lifetime_u32(&app->lifetime, MESH_LIFETIME_NODES_HEARD_RF);
        ui_handshake.nodes_heard_ever_floor = !mesh_lifetime_complete(&app->lifetime);
        ui_handshake.cached = !status->config_complete && !status->has_my_info &&
                              !status->request_in_flight && !status->has_config;
        if (status->has_my_info) {
            const uint32_t my_node = status->my_info.my_node_num;
            /* Remember this radio as one of ours. Pins live in the radio's own NodeDB, so
               without this the node you connect to today is a stranger on the node you
               connect to tomorrow; see mesh_app_node_rank(). */
            if (mesh_ui_preferences_note_radio(&app->ui_preferences, my_node)) {
                preferences_modified = true;
            }
            ui_handshake.my_info.node_num = status->my_info.my_node_num;
            ui_handshake.my_info.nodedb_entries = status->my_info.nodedb_count;
            ui_handshake.my_info.reboot_count = status->my_info.reboot_count;
            for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
                if (status->nodes[i].node_id == my_node && status->nodes[i].short_name[0] != '\0') {
                    snprintf(ui_handshake.my_short_name, sizeof(ui_handshake.my_short_name), "%s",
                             status->nodes[i].short_name);
                    break;
                }
            }
        }

        /* The UI carries every node the session holds, in this order, and the order is the
           Nodes tab's default sort: ourselves, then pinned nodes, then our other radios, then
           anyone we have exchanged messages with, then nodes heard directly over RF by
           last_heard, then MQTT-fed nodes by last_heard. On a mesh with an MQTT uplink dozens
           of far-away nodes are "heard" every minute and would otherwise bury the radio you are
           actually talking to. Insertion sort: MESH_SESSION_MAX_NODES is small and this runs
           once per publish. */
        const struct mesh_message_log *message_log = mesh_session_messages(&app->session);
        size_t order[MESH_SESSION_MAX_NODES];
        unsigned rank[MESH_SESSION_MAX_NODES];
        size_t total = status->node_count > MESH_SESSION_MAX_NODES ? MESH_SESSION_MAX_NODES
                                                                   : status->node_count;
        const uint32_t my_node = status->has_my_info ? status->my_info.my_node_num : 0U;
        for (size_t i = 0; i < total; ++i) {
            const struct mesh_node_summary *node = &status->nodes[i];
            rank[i] = mesh_app_node_rank(node, my_node, message_log, &app->ui_preferences);
            size_t j = i;
            while (j > 0U) {
                const size_t prev_index = order[j - 1U];
                const struct mesh_node_summary *prev = &status->nodes[prev_index];
                if (rank[prev_index] < rank[i] ||
                    (rank[prev_index] == rank[i] && prev->last_heard >= node->last_heard)) {
                    break;
                }
                order[j] = prev_index;
                --j;
            }
            order[j] = i;
        }

        size_t copy_count = total;
        if (copy_count > MESH_UI_MAX_HANDSHAKE_NODES) {
            copy_count = MESH_UI_MAX_HANDSHAKE_NODES;
        }
        for (size_t i = 0; i < copy_count; ++i) {
            const struct mesh_node_summary *src = &status->nodes[order[i]];
            struct mesh_ui_node_summary *dst = &ui_handshake.nodes[i];
            dst->node_id = src->node_id;
            snprintf(dst->long_name, sizeof(dst->long_name), "%s", src->long_name);
            snprintf(dst->short_name, sizeof(dst->short_name), "%s", src->short_name);
            dst->last_heard = src->last_heard;
            dst->snr = src->snr;
            dst->snr_time = src->snr_time;
            dst->has_rssi = src->has_rssi;
            dst->rx_rssi = src->rx_rssi;
            dst->rssi_time = src->rssi_time;
            dst->via_mqtt = src->via_mqtt;
            dst->has_hops_away = src->has_hops_away;
            dst->hops_away = src->hops_away;
            dst->has_route = src->has_route;
            dst->relay_node = src->relay_node;
            dst->next_hop = src->next_hop;
            /* Settled here, over `status`, because that is the roster that decides it; see
               mesh_app_relay_byte_is_ambiguous(). */
            dst->relay_ambiguous = mesh_app_relay_byte_is_ambiguous(status, src->relay_node);
            dst->next_hop_ambiguous = mesh_app_relay_byte_is_ambiguous(status, src->next_hop);
            mesh_app_copy_path(status, src, dst);
            dst->login = src->login;
            dst->login_time = src->login_time;
            snprintf(dst->user_id, sizeof(dst->user_id), "%s", src->user_id);
            dst->has_user = src->has_user;
            dst->in_nodedb = src->in_nodedb;
            dst->hw_model = src->hw_model;
            dst->role = src->role;
            dst->is_licensed = src->is_licensed;
            dst->is_unmessagable = src->is_unmessagable;
            dst->public_key_len = src->public_key_len > sizeof(dst->public_key)
                                      ? (uint8_t)sizeof(dst->public_key)
                                      : src->public_key_len;
            memcpy(dst->public_key, src->public_key, dst->public_key_len);
            dst->key_verified = src->key_verified;
            dst->is_favorite = src->is_favorite;
            dst->is_ignored = src->is_ignored;
            dst->is_muted = src->is_muted;
            dst->channel = src->channel;
            dst->discovered = src->discovered;
            dst->has_card = src->has_card;
            dst->card_heard = src->card_heard;
            snprintf(dst->card_name, sizeof(dst->card_name), "%s", src->card_name);
            mesh_app_copy_node_detail(src, dst);
        }
        ui_handshake.node_count = (uint32_t)copy_count;
        /* `total`, not copy_count: what the roster knows, against what was copied. */
        ui_handshake.nodes_known = (uint32_t)total;

        /*
         * The map's roster, from the whole of `total`: every positioned node, whatever its
         * rank, because a node's rank says how likely you are to talk to it and a marker is on
         * the panel or it is not. Same order, because the order is the drawing order and ties
         * are settled by it.
         *
         * Positioned nodes only, and the bounds test rather than `valid` alone: the session
         * already refuses an out-of-range fix, and asking again here costs nothing and keeps a
         * hand-built roster from putting a marker off the edge of Earth.
         */
        size_t map_count = 0U;
        for (size_t i = 0; i < total && map_count < MESH_UI_MAX_MAP_NODES; ++i) {
            const struct mesh_node_summary *src = &status->nodes[order[i]];
            if (!src->position.valid ||
                !mesh_geo_coords_valid(src->position.latitude_i, src->position.longitude_i)) {
                continue;
            }
            struct mesh_ui_map_node *dst = &ui_handshake.map_nodes[map_count++];
            dst->node_id = src->node_id;
            dst->latitude_i = src->position.latitude_i;
            dst->longitude_i = src->position.longitude_i;
            dst->received = src->position.received;
            dst->precision_bits = src->position.precision_bits;
            dst->in_nodedb = src->in_nodedb;
            /* Both arrays are cut from `order`, so a row exists exactly when this node's place
               in the ranking is inside the cut - no search, and no second answer to disagree
               with the one mesh_ui_node_detail_find() gives. */
            dst->has_row = (i < copy_count);
            /* The short name, falling back to the long one - the rule is stated on the field.
               inkwell_str_copy rather than snprintf because the long name is longer than a label
               and cutting it is the expected case, not an overflow to be warned about. */
            inkwell_str_copy(dst->label, sizeof(dst->label),
                             src->short_name[0] != '\0' ? src->short_name : src->long_name);
        }
        ui_handshake.map_node_count = (uint32_t)map_count;

        size_t channel_count = status->channel_count;
        if (channel_count > MESH_UI_MAX_CHANNELS) {
            channel_count = MESH_UI_MAX_CHANNELS;
        }
        for (size_t i = 0; i < channel_count; ++i) {
            ui_handshake.channels[i].index = status->channels[i].index;
            ui_handshake.channels[i].role = status->channels[i].role;
            ui_handshake.channels[i].psk_len = status->channels[i].psk_len;
            ui_handshake.channels[i].uplink_enabled = status->channels[i].uplink_enabled;
            ui_handshake.channels[i].downlink_enabled = status->channels[i].downlink_enabled;
            ui_handshake.channels[i].position_precision = status->channels[i].position_precision;
            snprintf(ui_handshake.channels[i].name, sizeof(ui_handshake.channels[i].name), "%s",
                     status->channels[i].name);
            if (status->channels[i].role == 1U /* PRIMARY */) {
                snprintf(ui_handshake.primary_channel, sizeof(ui_handshake.primary_channel), "%s",
                         status->channels[i].name);
            }
        }
        ui_handshake.channel_count = (uint32_t)channel_count;

        mesh_ui_update_flags prev_flags = app->ui_store.pending_flags;
        mesh_ui_store_set_handshake(&app->ui_store, &ui_handshake);
        if (app->ui_handshake_cache_path[0] != '\0' &&
            (app->ui_store.pending_flags & MESH_UI_UPDATE_HANDSHAKE) != 0U &&
            (prev_flags & MESH_UI_UPDATE_HANDSHAKE) == 0U) {
            app->ui_handshake_cache_dirty = true;
        }

        if (ui_handshake.primary_channel[0] != '\0' &&
            strcmp(app->ui_preferences.preferred_channel, ui_handshake.primary_channel) != 0) {
            snprintf(app->ui_preferences.preferred_channel,
                     sizeof app->ui_preferences.preferred_channel, "%s",
                     ui_handshake.primary_channel);
            preferences_modified = true;
        }
    } else if (roster_changed) {
        mesh_ui_update_flags prev_flags = app->ui_store.pending_flags;
        mesh_ui_store_set_handshake(&app->ui_store, NULL);
        if (app->ui_handshake_cache_path[0] != '\0' &&
            (app->ui_store.pending_flags & MESH_UI_UPDATE_HANDSHAKE) != 0U &&
            (prev_flags & MESH_UI_UPDATE_HANDSHAKE) == 0U) {
            app->ui_handshake_cache_dirty = true;
        }
    }

    if (message_view_changed) {
        mesh_app_publish_messages(app, status);
    }
    /*
     * Unconditional, unlike the publish above, because the window turns over for two different
     * reasons and only one of them is traffic: opening a conversation is a press that changes
     * no message at all, and a window left behind on the conversation before it is a thread
     * that draws nothing until the next thing anybody says. What makes that affordable is the
     * test inside, which is the one that knows whether either reason applies.
     */
    mesh_app_publish_thread(app, message_view_changed);
    /* Unconditional for the same reason, and with its own test inside for the same reason: the
       readings this publish brought are worth writing whatever else moved, and opening a node's
       detail is a press that changes no reading at all. */
    mesh_app_publish_trends(app);
    /* The names on a waypoint row come out of the roster, so a NodeInfo arriving changes what
       this publishes even when the book itself has not moved - which is why the handshake is
       part of the test and not just the book. */
    if (waypoints_changed || handshake_changed) {
        mesh_app_publish_waypoints(app, status);
    }

    const struct mesh_radio_settings *radio_settings = mesh_session_settings(&app->session);
    /* Static for the handshake's reason above. */
    static struct mesh_ui_settings ui_settings;
    if (cache == NULL || !cache->valid ||
        memcmp(&cache->settings, radio_settings, sizeof *radio_settings) != 0) {
        mesh_app_flatten_settings(radio_settings, &ui_settings);
        if (cache != NULL) {
            cache->settings = *radio_settings;
            cache->flat_settings = ui_settings;
        }
    } else {
        ui_settings = cache->flat_settings;
    }
    /* flatten_settings() zeroes the struct, so the client's own facts go in after it. */
    mesh_app_flatten_client_info(app, &ui_settings.client);
    /* And which protocol the link speaks: the one the transports were handed in app.c. */
    const struct mesh_protocol protocol = mesh_app_protocol(app);
    mesh_ui_protocol_features(&protocol, &ui_settings.protocol, &ui_settings.protocol_lacks);
    /* A Tern node's features follow the version spoken on the link, and its receiver the node:
       FIX says whether it has one, and where its position came from. */
    if (app->tern_bound) {
        const struct mesh_tern *tern = &app->tern;
        const bool has_receiver = tern->has_fix && tern->fix.receiver != MESH_TERN_RECEIVER_NONE;
        ui_settings.protocol_lacks =
            mesh_ui_protocol_tern_lacks(tern->has_agreed ? tern->agreed : 0U, has_receiver);
        if (tern->has_fix) {
            /* Version 8's FIX is what Position is made of, so the section is there once it says. */
            ui_settings.has_position = true;
            ui_settings.receiver = tern->fix.receiver;
            ui_settings.fix_source = tern->fix.source;
            ui_settings.fix_satellites = tern->fix.satellites;
        }
    }
    if (app->meshcore_bound) {
        ui_settings.direct_text_max = (uint16_t)mesh_meshcore_text_max(&app->meshcore, 0U);
        ui_settings.channel_text_max =
            (uint16_t)mesh_meshcore_text_max(&app->meshcore, MESH_MESSAGE_BROADCAST_ADDR);
    }
    mesh_app_flatten_firmware(app, &ui_settings);
    mesh_app_flatten_maps(app, &ui_settings);
    mesh_app_backup_publish(app, &ui_settings.backups);
    mesh_app_profile_publish(app, &ui_settings.profiles);
    /* MeshCore's DEVICE_INFO is its DeviceMetadata: which firmware, on which board. After the
       firmware's own flatten, which would otherwise have the last word on `fw_board`. */
    /* A Tern node's INFO is the same two facts: its release, and the board it is built for -
       which is also the name its images go by. */
    if (app->tern_bound && app->tern.has_agreed) {
        ui_settings.has_metadata = true;
        inkwell_str_copy(ui_settings.firmware_version, sizeof ui_settings.firmware_version,
                         app->tern.release);
        inkwell_str_copy(ui_settings.fw_board, sizeof ui_settings.fw_board, app->tern.board);
    }
    if (app->meshcore_bound && app->meshcore.has_device) {
        ui_settings.has_metadata = true;
        inkwell_str_copy(ui_settings.firmware_version, sizeof ui_settings.firmware_version,
                         app->meshcore.device.version);
        inkwell_str_copy(ui_settings.fw_board, sizeof ui_settings.fw_board,
                         app->meshcore.device.model);
    }
    /* And its frequency from the kHz SELF_INFO carries, not through the record's float, which
       above a GHz no longer holds a tenth of a kHz and would show a value the save refuses. */
    if (app->meshcore_bound && app->meshcore.has_self) {
        ui_settings.override_frequency_scaled = (int64_t)app->meshcore.self.frequency_khz * 10;
        ui_settings.tx_power_max = app->meshcore.self.max_tx_power_dbm;
        ui_settings.has_meshcore_other = true;
        ui_settings.meshcore_manual_add = app->meshcore.self.manual_add_contacts;
        ui_settings.meshcore_telemetry_modes = app->meshcore.self.telemetry_modes;
        ui_settings.meshcore_advert_loc_policy = app->meshcore.self.advert_loc_policy;
        ui_settings.meshcore_multi_acks = app->meshcore.self.multi_acks;
    }
    if (app->meshcore_bound && app->meshcore.has_device) {
        ui_settings.has_meshcore_pin = true;
        ui_settings.meshcore_ble_pin = app->meshcore.device.ble_pin;
    }
    if (app->meshcore_bound && app->meshcore.has_autoadd) {
        ui_settings.has_meshcore_autoadd = true;
        ui_settings.meshcore_autoadd_config = app->meshcore.autoadd_config;
        ui_settings.meshcore_autoadd_max_hops = app->meshcore.autoadd_max_hops;
    }
    /* This radio as the MeshCore app's contact link - never the Meshtastic one the flatten may
       have made from the same name, which that app could not read. Its channels share one to a
       link, built from each slot on the share screen, so the set's Meshtastic link is dropped
       too; and the table is settled once the sync has read every slot, which is what READY
       means, rather than on Meshtastic's LoRa-and-eight-slots test. */
    if (app->meshcore_bound) {
        ui_settings.meshcore_ready = mesh_meshcore_ready(&app->meshcore);
        ui_settings.share_url[0] = '\0';
        ui_settings.channels_settled = ui_settings.meshcore_ready;
        ui_settings.contact_url[0] = '\0';
        if (app->meshcore.has_self) {
            struct mesh_meshcore_contact_link link;
            memset(&link, 0, sizeof link);
            memcpy(link.public_key, app->meshcore.self.public_key, sizeof link.public_key);
            inkwell_str_copy(link.name, sizeof link.name, app->meshcore.self.name);
            link.type = app->meshcore.self.adv_type != 0U ? app->meshcore.self.adv_type
                                                          : (uint8_t)MESH_MESHCORE_ADV_CHAT;
            (void)mesh_meshcore_contact_url_encode(&link, ui_settings.contact_url,
                                                   sizeof ui_settings.contact_url);
        }
    }
    /* And each channel's whole name, which the settings record - Meshtastic's twelve bytes -
       cannot carry: the editor opens on what the radio holds, not on the first eleven bytes. */
    if (app->meshcore_bound) {
        for (size_t i = 0; i < MESH_UI_MAX_CHANNELS && i < MESH_SESSION_MAX_CHANNELS; ++i) {
            struct mesh_ui_channel_detail *detail = &ui_settings.channels[i];
            if (detail->present && i < status->channel_count && detail->role != 0U) {
                inkwell_str_copy(detail->name, sizeof detail->name, status->channels[i].name);
            }
        }
    }
    /* And the name of the radio being administered, for the same reason: it is a roster fact,
       so a node that has just introduced itself renames the banner without the settings having
       moved at all. */
    if (ui_settings.admin_dest != 0U) {
        mesh_app_format_peer_name(status, ui_settings.admin_dest, ui_settings.admin_dest_name,
                                  sizeof ui_settings.admin_dest_name);
    }
    /* Where the radio says it is, which is not part of PositionConfig: it comes from our own
       node's record, and it is what the Position section's coordinate rows start from. */
    if (status->has_my_info) {
        const struct mesh_node_summary *self = NULL;
        for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
            if (status->nodes[i].node_id == status->my_info.my_node_num) {
                self = &status->nodes[i];
                break;
            }
        }
        if (self != NULL && self->position.valid) {
            ui_settings.has_own_position = true;
            ui_settings.own_latitude_i = self->position.latitude_i;
            ui_settings.own_longitude_i = self->position.longitude_i;
            ui_settings.has_own_altitude = self->position.has_altitude;
            ui_settings.own_altitude = self->position.altitude;
        }
    }
    mesh_app_flatten_radio_stats(mesh_session_radio_stats(&app->session), &ui_settings.stats);
    mesh_app_flatten_radio_notice(mesh_session_notification(&app->session), &ui_settings.notice);
    mesh_app_flatten_queue_status(mesh_session_queue_status(&app->session), &ui_settings.queue);
    mesh_app_flatten_store_forward(status, mesh_session_store_forward(&app->session),
                                   &ui_settings.store_forward);
    ui_settings.reboot_notices = app->session.reboot_notices;
    /*
     * A new airtime reading is worth a save, and the test is the newest sample's stamp rather
     * than the count: the ring fills after six hours and a count would stop noticing. Settings
     * change for a dozen other reasons - the queue, a notice, a reboot count - so dirtying on
     * MESH_UI_UPDATE_SETTINGS would write the cache far more often than there is anything new in
     * it to write. The once-a-minute readings from our own DeviceMetrics arrive with the roster,
     * which dirties the cache on its own.
     *
     * Without this a LocalStats reading reaches disk only when something else happens to dirty
     * the cache, or at a clean exit - so a battery pull, or the SIGKILL that `deploy-stop` sends,
     * would lose it.
     */
    const struct mesh_ui_airtime_sample *airtime_was =
        mesh_ui_history_airtime_newest(&app->ui_store.history);
    const uint32_t airtime_stamp = airtime_was != NULL ? airtime_was->time : 0U;
    const bool had_airtime = airtime_was != NULL;
    mesh_ui_store_set_settings(&app->ui_store, &ui_settings);
    const struct mesh_ui_airtime_sample *airtime_now =
        mesh_ui_history_airtime_newest(&app->ui_store.history);
    if (app->ui_handshake_cache_path[0] != '\0' && airtime_now != NULL &&
        (!had_airtime || airtime_now->time != airtime_stamp)) {
        app->ui_handshake_cache_dirty = true;
    }
    mesh_app_track_settings_save(app, radio_settings, link_connected);

    struct mesh_ui_traceroute ui_traceroute;
    mesh_app_flatten_traceroute(status, mesh_session_traceroute(&app->session),
                                status->has_my_info ? status->my_info.my_node_num : 0U,
                                &ui_traceroute);
    /*
     * A measured route is worth a save, and the test is the log's own revision rather than the
     * update flag: a trace being sent and a trace timing out both move the one slot and neither
     * leaves anything on the card to write. Without this a route reaches disk only when
     * something else happens to dirty the cache, or at a clean exit - so the SIGKILL that
     * `deploy-stop` sends would lose the minute the user spent waiting for it.
     */
    const uint32_t traces_was = app->ui_store.traceroutes.revision;
    mesh_ui_store_set_traceroute(&app->ui_store, &ui_traceroute);
    if (app->ui_handshake_cache_path[0] != '\0' &&
        app->ui_store.traceroutes.revision != traces_was) {
        app->ui_handshake_cache_dirty = true;
    }

    /* The second link, on the same terms as the first: read off the thing that owns it and
       handed to the store, which repaints only if something moved. */
    struct mesh_ui_mqtt_state ui_mqtt;
    mesh_app_mqtt_publish_state(app, &ui_mqtt);
    mesh_ui_store_set_mqtt(&app->ui_store, &ui_mqtt);

    if (cache != NULL) {
        if (handshake_changed) {
            cache->handshake = *source_status;
        }
        if (messages_changed) {
            cache->messages = *source_messages;
        }
        if (waypoints_changed) {
            cache->waypoints = *source_waypoints;
        }
        if (message_view_changed) {
            cache->restored_messages = app->ui_messages_cached;
        }
        cache->preferences = app->ui_preferences;
        cache->roster_owner = mesh_session_roster_owner(&app->session);
        cache->link_up = mesh_session_attached(&app->session);
        cache->lifetime_revision = app->lifetime.revision;
        cache->locale = inkcell_i18n_locale();
        cache->valid = true;
    }

    if (preferences_modified && app->ui_preferences_path[0] != '\0') {
        if (mesh_ui_preferences_save(&app->ui_preferences, app->ui_preferences_path) == 0) {
            app->ui_preferences_dirty = false;
        } else {
            app->ui_preferences_dirty = true;
        }
    } else if (app->ui_preferences_dirty && app->ui_preferences_path[0] != '\0') {
        if (mesh_ui_preferences_save(&app->ui_preferences, app->ui_preferences_path) == 0) {
            app->ui_preferences_dirty = false;
        }
    }

    /* Marking a conversation read touches nothing else, so watch the read state's own revision
       for it - which moves when a mark's saved fields do and not when one is merely looked at
       again, or an open thread would dirty the cache on every update reaching the store. */
    if (app->ui_store.read_state.revision != app->ui_read_state_revision) {
        app->ui_read_state_revision = app->ui_store.read_state.revision;
        if (app->ui_handshake_cache_path[0] != '\0') {
            app->ui_handshake_cache_dirty = true;
        }
    }

    mesh_app_schedule_ui_cache(app);
}
