#define _POSIX_C_SOURCE 200809L

/*
 * What the navigation model cannot do by itself: talk to the radio.
 *
 * One handler per mesh_ui_action_type, and a table naming them, reached from the UI controller.
 * Everything a handler needs from the rest of the app - connecting a link, queueing a settings
 * write, naming a peer - is in app_internal.h, so a handler stays a translation of one press
 * rather than growing logic of its own.
 *
 * The unit is the handler, which is worth stating because this was one 1200-line switch and the
 * arm was not a unit of anything: an arm shared its locals with every other arm, so a `toast`
 * filled in twelve arms up was in scope in this one, and the two longest had grown sub-switches
 * nothing outside them could see. A handler declares the `toast` and `now` it uses and cannot
 * reach another's, and what it may assume before it runs - today only that there is a BLE
 * adapter - is a column in the table rather than four lines repeated at the top of it.
 */

#include "inkwell/base/env.h"
#include "inkwell/base/log.h"
#include "inkwell/base/text.h"
#include "inkwell/base/time.h"

#include "app_internal.h"

#include "inkwell/base/wipe.h"
#include "inkwell/runtime/crash.h"
#include "mesh/core/crash_upload.h"
#include "mesh/core/version.h"
#include "mesh/geo/coords.h"
#include "mesh/i18n/net_reason.h"
#include "mesh/i18n/strings.h"
#include "mesh/proto/ble_profile.h"
#include "mesh/proto/channel_url.h"
#include "mesh/proto/contact_url.h"
#include "mesh/proto/meshcore_url.h"
#include "mesh/transport/ble.h"
#include "mesh/transport/ble_hci.h"
#include "mesh/transport/serial.h"
#include "mesh/transport/tcp.h"
#include "mesh/ui/contact_share.h"
#include "mesh/ui/node_detail.h"
#include "mesh/ui/preferences.h"
#include "mesh/utils/crash.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* ---- installing the radio's firmware ------------------------------------------------------ */

/*
 * The four things src/core/firmware/firmware_update.c cannot do for itself, because doing any of
 * them would mean knowing what a session or a transport registry is.
 *
 * Both arms *queue*: the admin queue drains from the session's tick, which a transport calls
 * from its own, so what these return is "it is on its way out" rather than "the radio has it".
 * That is the same split every other admin verb here lives with, and it is why the link is not
 * released until the handover has left arming.
 */
/* The loader wants 7.5 ms. A wrapper keeps that policy out of the install state machine. */
static int mesh_app_firmware_interval(struct inkwell_ble_central *central, const char *address) {
    return mesh_ble_ota_request_interval(central, address);
}

/*
 * Both arms answer the session's question - "how many did you queue" - and the install's hook
 * answers its own: 0, or -errno. So both of them translate, and the translation is not a
 * tidying. A queued verb counts 1, which the install reads as a refusal: it says the radio
 * would not take the request, stops, and leaves the radio it really did arm sitting in a
 * bootloader with nothing on its way to it.
 */
static int mesh_app_firmware_arm_usb(void *userdata) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    /* MeshCore has no verb for it, so its board is touched instead: the link lets go of the
       port and the rate it is reopened at is the request. */
    if (app->meshcore_bound) {
        return mesh_serial_transport_touch_bootloader(mesh_serial_transport());
    }
    const int queued = mesh_session_radio_action(&app->session, MESH_ADMIN_ENTER_DFU_MODE);
    return queued < 0 ? queued : 0;
}

static int mesh_app_firmware_arm_ble(void *userdata, const uint8_t sha256[32]) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    const int queued = mesh_session_request_ble_ota(&app->session, sha256);
    return queued < 0 ? queued : 0;
}

/*
 * Whether the radio to arm on is back - **the same one**, not any one.
 *
 * A connected link with metadata was the first answer and it was wrong in the one way that
 * matters here. The BLE path takes the antenna down for the length of the download, so by the
 * time this is asked auto-connect has been running free for half a minute: it may have landed
 * on a different node, and a USB radio plugged in meanwhile wins its priority outright. Arming
 * whatever answered would put the `ota_request` down a session belonging to another radio while
 * the job still held the first one's board, image and address - so the wrong radio goes into a
 * loader, holding the hash of an image that is not for it.
 *
 * Three questions, because it takes three to be sure it is the same radio: the bus the job is
 * for, the address or port it was on, and the model the image was chosen for. The model alone
 * is not enough - two Heltec V3s on one desk share it - and the address alone is not enough
 * either, since it is the one field a reconnect to a *different* transport does not compare
 * against anything.
 *
 * `has_metadata` is what makes the last of those answerable: a link whose handshake has not
 * landed has not said what it is yet, and this is deliberately not the place to guess.
 */
static bool mesh_app_firmware_radio_ready(void *userdata) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    const struct mesh_firmware_update *const update = &app->firmware_update;
    const char *const identifier = mesh_app_connected_identifier();
    /* A Tern node over its own link: the one whose INFO named the board the image is for. The
       link itself holds the update to the node it began on, by address. */
    if (update->path == MESH_FIRMWARE_PATH_LINK) {
        return identifier != NULL && app->tern_bound &&
               strcasecmp(app->tern.board, update->board.target) == 0;
    }
    /* The *link's* metadata, not the Settings tab's: what this asks is whether the radio now on
       the other end is the one the image was chosen for, and the tab may be describing a node
       over the mesh that has nothing to do with this cable. */
    const meshtastic_DeviceMetadata *const metadata =
        mesh_radio_settings_link_metadata(mesh_session_settings(&app->session));
    /* A MeshCore radio has no DeviceMetadata; its DEVICE_INFO is the same proof it has
       answered, and its name is what it is held to - the image was chosen for the flasher's
       device that name matched, and a MeshCore board carries no model number (a Meshtastic
       one always does, so an install chosen for one never takes the other). */
    /* A switch's board is the other firmware's, which this radio is not yet: it is held to
       what it said it was when the install was pressed instead. */
    if (update->release.wipe) {
        if (identifier == NULL || mesh_app_firmware_bus() != update->path) {
            return false;
        }
        const bool same =
            app->meshcore_bound
                ? app->meshcore.has_device && app->firmware_switch_model[0] != '\0' &&
                      strcmp(app->meshcore.device.model, app->firmware_switch_model) == 0
                : metadata != NULL && app->firmware_switch_hw_model != 0U &&
                      (uint32_t)metadata->hw_model == app->firmware_switch_hw_model;
        const char *const now_at = mesh_serial_transport_connected_id(mesh_serial_transport());
        return same && (update->where[0] == '\0' ||
                        (now_at != NULL && strcasecmp(now_at, update->where) == 0));
    }
    const bool meshcore =
        app->meshcore_bound && app->meshcore.has_device && update->hw_model == 0U &&
        mesh_firmware_meshcore_names(app->meshcore.device.model, update->board.name);
    if (identifier == NULL || (metadata == NULL && !meshcore)) {
        return false;
    }
    if (mesh_app_firmware_bus() != update->path) {
        return false;
    }
    /* And a Meshtastic radio only for a Meshtastic board, which always names a model: an
       install with none was chosen for MeshCore. */
    if (!meshcore && (update->hw_model == 0U || (uint32_t)metadata->hw_model != update->hw_model)) {
        return false;
    }
    /* The USB path names the port by the transport's own id rather than by the row's label, for
       the reason the install does - see where `where` is filled in below. An empty `where` is
       the recovery case and matches anything, which is the same "any" the handover means. */
    const char *const now_at = update->path == MESH_FIRMWARE_PATH_USB
                                   ? mesh_serial_transport_connected_id(mesh_serial_transport())
                                   : identifier;
    if (update->where[0] == '\0') {
        return true;
    }
    return now_at != NULL && strcasecmp(now_at, update->where) == 0;
}

/*
 * The radio has said everything it is going to; stop using the bus.
 *
 * How much of the bus depends on which one, and the two are not the same amount - see below.
 */
static void mesh_app_firmware_release_link(void *userdata) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    if (app->firmware_update.path == MESH_FIRMWARE_PATH_USB) {
        /*
         * The tty, and only the tty. The registry goes on ticking on purpose: the radio's port
         * disappearing is what the serial transport notices, and there is no second scan to get
         * out of the way of - a UF2 bootloader is found by walking sysfs, not over a bus this
         * client is sharing. Stopping everything here would be taking away the one thing
         * watching for the board to come back.
         */
        inkwell_log_info("ui", "Releasing the serial link for the firmware install");
        (void)mesh_serial_transport_disconnect(mesh_serial_transport());
        return;
    }
    if (app->firmware_transports_stopped) {
        return;
    }
    /*
     * Over Bluetooth it is the whole registry, and that is the point: the thing on the other end
     * from here is a loader's GATT, and a transport left running would scan for radios beside an
     * install doing its own discovery and then connect to the one device it found - which is the
     * radio being written to. The install has its own D-Bus connection for the neighbouring
     * reason, and gets the adapter to itself by this.
     *
     * Restarted when the job ends, by the completion below.
     */
    inkwell_log_info("ui", "Stopping transports for the firmware install");
    mesh_transport_registry_stop_all(&app->transport_registry);
    app->firmware_transports_stopped = true;
}

/*
 * The five of them together: what the press hands over, and what a suite can hold to the
 * contracts above without standing an install up around them.
 */
struct mesh_firmware_update_hooks mesh_app_firmware_hooks(struct mesh_app *app) {
    const struct mesh_firmware_update_hooks hooks = {
        .arm_usb = mesh_app_firmware_arm_usb,
        .arm_ble = mesh_app_firmware_arm_ble,
        .radio_ready = mesh_app_firmware_radio_ready,
        .release_link = mesh_app_firmware_release_link,
        .request_interval = mesh_app_firmware_interval,
        .tern = &app->tern,
        .userdata = app,
    };
    return hooks;
}

/*
 * A radio we have just reflashed has to prove its bond still works.
 *
 * This client is the only thing that changes a radio's own half of a BLE bond, and on an ESP32
 * a firmware change rotates its keys: after 2.8.0.47db0e3 a Heltec V3 answered every connect
 * with le-connection-abort-by-local, because the LTK on this side was one the radio no longer
 * had. Nothing in the link layer can say so. BlueZ reports the device Paired - our half of the
 * bond is intact and on disk - so mesh_ble_do_connect() takes the bonded branch, the encryption
 * it sets up is refused, and the only sentence the client has left is "connect failed". The way
 * out is to forget the node and pair again, which is not something a user can be expected to
 * derive from those two words.
 *
 * So the install arms a watch instead of an answer. A radio that comes back inside it kept its
 * bond and nothing happens - dropping every bond after every update would charge a PIN to the
 * upgrades that did not need one. A radio that does not come back has a bond this client can
 * see is dead, and dropping it is what turns the dead end into LINK_NEEDS_PAIRING, which says
 * which button to press.
 *
 * USB is deliberately not watched. A serial radio has no bond to lose, and the same reflash
 * over a cable leaves nothing behind to go stale.
 */
#define MESH_APP_FIRMWARE_BOND_GRACE_MS 60000U
/* How long to leave a removal that failed for a reason that can pass before trying it again. */
#define MESH_APP_FIRMWARE_BOND_RETRY_MS 5000U

void mesh_app_firmware_watch_bond(struct mesh_app *app, const struct mesh_firmware_update *update,
                                  uint64_t now) {
    if (app == NULL || update == NULL || update->path != MESH_FIRMWARE_PATH_BLE) {
        return;
    }
    /* The OTA's own answer where it has one: it derives the radio's address from the loader's
       when a job was resumed against a board already in a loader, and that is the case where
       the press never knew which radio this was. */
    const char *const address =
        update->ble.radio_address[0] != '\0' ? update->ble.radio_address : update->where;
    if (address[0] == '\0') {
        return;
    }
    inkwell_str_copy(app->firmware_bond_watch, sizeof app->firmware_bond_watch, address);
    app->firmware_bond_watch_until_ms = now + MESH_APP_FIRMWARE_BOND_GRACE_MS;
    inkwell_log_info("ui", "Watching %s for %u s to see whether its bond survived the update",
                     address, (unsigned)(MESH_APP_FIRMWARE_BOND_GRACE_MS / 1000U));
}

/* One turn of that watch. Returns true when it dropped a bond, which is only ever once. */
bool mesh_app_firmware_settle_bond(struct mesh_app *app, const char *connected, uint64_t now) {
    if (app == NULL || app->firmware_bond_watch[0] == '\0') {
        return false;
    }
    /* Back on the link, so the bond outlived the firmware that shared it. Handed in rather than
       read from mesh_app_connected_identifier() here: what this answers is a question about two
       addresses and a clock, and taking them as arguments is what lets a suite ask it. */
    if (connected != NULL && strcasecmp(connected, app->firmware_bond_watch) == 0) {
        inkwell_log_info("ui", "%s came back after its update; its bond is intact",
                         app->firmware_bond_watch);
        app->firmware_bond_watch[0] = '\0';
        app->firmware_bond_watch_until_ms = 0U;
        return false;
    }
    /*
     * Some *other* radio is on the link, so this bond has not been tested and the clock has no
     * business running.
     *
     * mesh_app_autoconnect() returns early whenever a link is up - one radio at a time - so a
     * serial node plugged in after the update, or a TCP target that answered, means BLE is never
     * reached for and the watched address could not match however long this waited. Expiring
     * against that would throw away a bond nothing had found fault with, and charge a PIN for
     * it. Re-armed rather than merely held, so the radio gets a whole grace from the moment the
     * bus is free to try it.
     */
    if (connected != NULL) {
        app->firmware_bond_watch_until_ms = now + MESH_APP_FIRMWARE_BOND_GRACE_MS;
        return false;
    }
    if (now < app->firmware_bond_watch_until_ms) {
        return false;
    }

    struct mesh_transport *const ble = mesh_ble_transport();
    const int dropped =
        ble != NULL ? mesh_ble_transport_forget(ble, app->firmware_bond_watch) : -ENODEV;
    /*
     * -ENOENT is bluetoothd's DoesNotExist, which is the state this was trying to reach: no bond
     * on that address any more. Anything else can pass - an adapter still coming back from the
     * install, a transport between its stop and its start - and an adapter that is away has not
     * lost the bond it persisted, so clearing the watch on one would leave the stale key in
     * place and the reconnects failing, which is what this exists to end. Retried instead, on a
     * slow cadence, because the watch is only ever armed by an install that has just finished.
     */
    if (dropped < 0 && dropped != -ENOENT) {
        app->firmware_bond_watch_until_ms = now + MESH_APP_FIRMWARE_BOND_RETRY_MS;
        inkwell_log_info("ui", "Could not drop %s's bond yet (%d); retrying",
                         app->firmware_bond_watch, dropped);
        return false;
    }

    const bool removed = dropped == 0;
    if (removed) {
        /* Deliberately *not* dropped from the preferred devices, unlike the Devices tab's
           Forget. That press means "stop reaching for this radio"; this one means "reach for it,
           but pair first" - it is the radio the user just spent minutes updating. */
        inkwell_log_warn("ui",
                         "%s did not come back after its update; dropped the stale bond so it can "
                         "be paired with again",
                         app->firmware_bond_watch);
    } else {
        inkwell_log_info("ui", "%s did not come back and had no bond left to drop",
                         app->firmware_bond_watch);
    }
    app->firmware_bond_watch[0] = '\0';
    app->firmware_bond_watch_until_ms = 0U;
    return removed;
}

void mesh_app_firmware_update_done(void *userdata, const struct mesh_firmware_update *update) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    const uint64_t now = inkwell_time_monotonic_ms();
    char toast[MESH_UI_NAV_TOAST_MAX];

    if (app->firmware_transports_stopped) {
        /* Whatever happened, the bus is ours to give back: a radio that came through this is
           one auto-connect should be reaching for again, and one that did not is still a device
           the Devices tab has to be able to show. */
        (void)mesh_transport_registry_start_all(&app->transport_registry, &app->config, &app->loop);
        app->firmware_transports_stopped = false;
    }

    if (update->state == MESH_FIRMWARE_UPDATE_DONE) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_INSTALLED,
                           update->release.version);
        inkwell_log_info("ui", "Radio firmware %s installed", update->release.version);
        /*
         * The check's answer was about the firmware this radio *was* running. Dropping it means
         * the rows go back to "not checked" rather than going on offering an install of what is
         * now installed - and the next handshake carries the new version, which is what a fresh
         * check would compare against anyway.
         */
        mesh_firmware_forget(&app->firmware);
        mesh_app_firmware_watch_bond(app, update, now);
        if (app->firmware_ble_handoff[0] != '\0') {
            /* From now: the write may have been resumed long after it was started. */
            app->firmware_ble_handoff_until_ms = now + MESH_APP_BLE_HANDOFF_MS;
            inkwell_log_info("ui", "Looking for %s over Bluetooth", app->firmware_ble_handoff);
        }
        /* A switch: the cable now carries the other protocol, from a blank flash. */
        if (update->release.wipe && update->path == MESH_FIRMWARE_PATH_USB) {
            mesh_app_probe_expect(app, update->where, update->board.meshcore, now);
        }
    } else {
        /* The radio's own words where it supplied any, our name for the category where not.
           Untranslated either way, like a log line. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_FAILED,
                           update->detail[0] != '\0'
                               ? update->detail
                               : mesh_firmware_update_error_name(update->error));
        inkwell_log_warn("ui", "Radio firmware install failed: %s (%s)",
                         mesh_firmware_update_error_name(update->error), update->detail);
        /* Kept for a write that can be resumed: the retry returns through the resume and never
           reaches the press that set it, and what it finishes is still the Bluetooth build. */
        if (!mesh_firmware_update_can_resume(update)) {
            app->firmware_ble_handoff[0] = '\0';
        }
    }
    /* Posted rather than set: the press that started this was minutes ago and whatever is on
       the screen now is the answer to something else. */
    mesh_ui_store_post_toast(&app->ui_store, now, toast);
}

void mesh_app_firmware_update_tick(struct mesh_app *app, uint64_t now) {
    if (app == NULL) {
        return;
    }
    /*
     * What the radio said since the last turn, handed to an install that is waiting for it.
     *
     * Only while something is running, and only once per notification: the sequence is what
     * stops a "Rebooting to BLE OTA" from an earlier install - or from another client on the
     * same radio - being replayed into the arming step of the next one.
     */
    if (mesh_firmware_update_busy(&app->firmware_update)) {
        const struct mesh_client_notification *const note =
            mesh_session_notification(&app->session);
        if (note != NULL && note->seq != app->firmware_notification_seq) {
            app->firmware_notification_seq = note->seq;
            mesh_firmware_update_radio_said(&app->firmware_update, note->text);
        }
    }
    /* A silent radio whose firmware is being chosen stays passed over by auto-connect, so the
       rows choosing it are not taken down under somebody by a reopen. */
    if (app->firmware.blank && app->firmware_blank_port[0] != '\0') {
        mesh_app_probe_hold(app, app->firmware_blank_port, now + MESH_APP_PROBE_MUTE_MS);
    }
    mesh_firmware_update_tick(&app->firmware_update, now);
    if (mesh_app_firmware_settle_bond(app, mesh_app_connected_identifier(), now)) {
        char toast[MESH_UI_NAV_TOAST_MAX];
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_REPAIR,
                           app->firmware_update.release.version);
        mesh_ui_store_post_toast(&app->ui_store, now, toast);
    }
}

/* ---- one handler per press ----------------------------------------------------------------- */

/*
 * The name to put in a toast for the node an action names.
 *
 * Nine of the handlers below open with this and the reading is the same every time: the session
 * roster is the authority, and mesh_app_format_peer_name() falls back to the "!hex" id when it
 * has no short name to give. A wrapper so an arm says which node it is talking about rather than
 * how a node is spelled.
 */
static void action_peer_name(const struct mesh_app *app, uint32_t node, char *out, size_t out_len) {
    mesh_app_format_peer_name(mesh_session_handshake(&app->session), node, out, out_len);
}

static void on_connect(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    /* The kind, in the log's own words. Inline rather than behind a helper because
       scripts/check-strings.py exempts a literal inside inkcell_log() and nowhere else, and
       these three are log words - untranslated, like every other line this file writes. */
    inkwell_log_info("ui", "Connect to %s (%s) requested from the device", action->identifier,
                     action->kind == (uint8_t)MESH_UI_DEVICE_SERIAL ? "usb"
                     : action->kind == (uint8_t)MESH_UI_DEVICE_TCP  ? "network"
                                                                    : "ble");
    /*
     * A network link is deliberately not remembered here, for the reason
     * mesh_app_publish_ui_state() does not remember it either: this history is what
     * auto-connect ranks a *scan* with, and a host is in no scan - configuration already
     * holds it. Recorded, an address would sit in the eight slots a real radio needs,
     * matching nothing that could ever be scanned.
     */
    if (action->kind != (uint8_t)MESH_UI_DEVICE_TCP) {
        mesh_app_note_connected_device(app, action->identifier, action->kind);
    }
    /* Asking for a radio lifts a hold an earlier disconnect put on auto-connect. */
    app->autoconnect_held = false;
    app->autoconnect_failures = 0U;
    app->autoconnect_preferred_failures = 0U;
    app->autoconnect_tried_preferred = false;
    app->autoconnect_preferred_missing_ms = 0U;
    app->autoconnect_retry_at_ms = 0U;

    /* A user pick beats whatever auto-connect is doing or has done, on either link. */
    const int result = mesh_app_link_connect(app, action->identifier, action->kind);
    /*
     * A host gets a preference of its own instead of a slot in the list above, and it is
     * kept whether or not the radio answered: a connect that timed out is a radio that is
     * off or a Brick on the wrong WiFi, and the address is still the one the user wrote
     * down. What it is not kept for is a target the transport refused outright - a typo, a
     * name, the link disabled by configuration - because the link never adopted one of
     * those and the file would then name a host nothing is reaching for.
     *
     * So the test is that *this* press's address is the one the transport ended up pointed
     * at, rather than that the transport is pointed at anything: with --tcp-host naming a
     * host and nothing saved yet, "the link has a target" is true before the press, and a
     * refused press would have written the flag's host into the file - persisting a choice
     * the user did not make out of a press that failed.
     */
    const char *adopted = mesh_tcp_transport_configured_target(mesh_tcp_transport());
    if (action->kind == (uint8_t)MESH_UI_DEVICE_TCP && adopted != NULL &&
        strcmp(adopted, action->identifier) == 0 &&
        strcmp(app->ui_preferences.network_host, adopted) != 0) {
        inkwell_str_copy(app->ui_preferences.network_host, sizeof app->ui_preferences.network_host,
                         adopted);
        app->ui_preferences_dirty = true;
    }
    if (result == 0 || result == -EALREADY || result == -EINPROGRESS) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONNECTING, action->identifier);
        /* BLE resolves services from tick(), so a 0 here is not yet a connection. Arm the
           error report so whatever goes wrong next reaches the screen. */
        app->ui_report_link_error = true;
    } else if (mesh_transport_registry_take_error(&app->transport_registry, toast, sizeof toast)) {
        inkwell_log_warn("ui", "Connect to %s failed: %s (%d)", action->identifier, toast, result);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONNECT_FAILED, result);
        inkwell_log_warn("ui", "Connect to %s failed: %d", action->identifier, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/* A message or a reply, through whichever conversation holds the link. MeshCore has no
   threading and no reactions, so a reply goes as a plain message and a reaction - which the
   protocol's feature row keeps off the screen - is refused rather than sent as a bubble. */
static int mesh_app_send_message(struct mesh_app *app, const struct mesh_ui_action *action,
                                 uint32_t *packet_id) {
    const bool broadcast = (action->dest == MESH_MESSAGE_BROADCAST_ADDR);
    /* Tern has neither channels nor threads nor reactions: a message is to one node. Its id is
       the node's to give, so it is watched once the answer names it (mesh_app_take_tern_sends())
       and `packet_id` stays 0 here. */
    if (app->tern_bound) {
        if (action->is_reaction || broadcast) {
            return -ENOTSUP;
        }
        uint32_t ticket = 0U;
        const int result = mesh_tern_send_text(&app->tern, action->dest, action->text, &ticket);
        if (result == 0) {
            const size_t capacity = sizeof app->ui_tern_sends / sizeof app->ui_tern_sends[0];
            if (app->ui_tern_send_count >= capacity) {
                memmove(&app->ui_tern_sends[0], &app->ui_tern_sends[1],
                        (capacity - 1U) * sizeof app->ui_tern_sends[0]);
                app->ui_tern_send_count = capacity - 1U;
            }
            struct mesh_app_tern_send *slot = &app->ui_tern_sends[app->ui_tern_send_count++];
            slot->ticket = ticket;
            snprintf(slot->peer, sizeof slot->peer, "%s", app->ui_store.nav.target_name);
        }
        return result;
    }
    if (app->meshcore_bound) {
        if (action->is_reaction) {
            return -ENOTSUP;
        }
        return mesh_meshcore_send_text(&app->meshcore, action->dest, action->channel, action->text,
                                       packet_id);
    }
    return action->is_reaction
               ? mesh_session_send_reaction(&app->session, action->dest, action->channel,
                                            action->text, action->reply_id, packet_id)
               : mesh_session_send_reply(&app->session, action->dest, action->channel, action->text,
                                         !broadcast, action->reply_id, packet_id);
}

static void on_send_text(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    uint32_t packet_id = 0U;
    /*
     * Three sends behind one action: a reaction names its target and asks for nothing back,
     * a reply names its target and is a message like any other, and everything else is a
     * message with no target. The session tells them apart on the wire; the difference
     * here is which of the three the nav filled in.
     */
    const int result = mesh_app_send_message(app, action, &packet_id);
    if (result == 0 && action->is_reaction) {
        /* A tapback has no bubble and nothing to wait for, so it is not watched: there is
           no delivery mark for a report to land on. */
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REACTION_SENT));
        inkwell_log_info("ui", "Reacted \"%s\" to packet %" PRIu32 " in %s", action->text,
                         action->reply_id, app->ui_store.nav.target_name);
    } else if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_SENT_TO,
                           app->ui_store.nav.target_name);
        if (action->reply_id != 0U) {
            inkwell_log_info(
                "ui", "Sent \"%s\" to %s (packet %" PRIu32 ", replying to %" PRIu32 ")",
                action->text, app->ui_store.nav.target_name, packet_id, action->reply_id);
        } else {
            inkwell_log_info("ui", "Sent \"%s\" to %s (packet %" PRIu32 ")", action->text,
                             app->ui_store.nav.target_name, packet_id);
        }
        if (packet_id != 0U) {
            mesh_app_watch_sent(app, packet_id, app->ui_store.nav.target_name);
        }
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -EBUSY) {
        /* MeshCore: every place in line for a repeater's reply is taken. */
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REQUEST_BUSY));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_SEND_FAILED, result);
        inkwell_log_warn("ui", "Send to %s failed: %d", app->ui_store.nav.target_name, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * One message that came back undelivered, sent again.
 *
 * A new packet with a new id rather than the old one put back on the air: a Routing reply has
 * already been seen for that id, so re-using it would hand every node on the path a duplicate
 * of something it has already forwarded and answered - and this client would have two log
 * entries claiming the same id, which is what mesh_message_log_find() resolves by taking the
 * newest. The words, the destination, the channel and whatever it was replying to are the
 * same; nothing else about it is.
 *
 * The failed bubble stays. The transcript is a record of what happened on the air and that
 * attempt happened, so the retry appears under it as its own message - which is also the only
 * honest thing to draw while the second one is still pending.
 */
static void on_resend(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    uint32_t packet_id = 0U;
    /* Never a reaction: one is drawn on the message it names rather than as a bubble, so it is
       filtered out of the thread and can never be the row under the cursor. */
    const int result = mesh_app_send_message(app, action, &packet_id);
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_RESENT_TO,
                           app->ui_store.nav.target_name);
        inkwell_log_info(
            "ui", "Resent \"%s\" to %s as packet %" PRIu32 " (packet %" PRIu32 " went undelivered)",
            action->text, app->ui_store.nav.target_name, packet_id, action->number);
        /* Watched like any other send, so the retry's own result reaches the user. The failed
           attempt has already been reported and is no longer watched. */
        if (packet_id != 0U) {
            mesh_app_watch_sent(app, packet_id, app->ui_store.nav.target_name);
        }
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_SEND_FAILED, result);
        inkwell_log_warn("ui", "Resend to %s failed: %d", app->ui_store.nav.target_name, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_refresh_settings(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const int result = app->meshcore_bound ? mesh_meshcore_refresh_settings(&app->meshcore)
                                           : mesh_session_refresh_settings(&app->session);
    if (result > 0 && action->edit_count > 0U) {
        inkcell_str_format_plural(toast, sizeof toast, MESH_STR_TOAST_REFRESH_EDITS_ONE,
                                  action->edit_count, result, (unsigned)action->edit_count);
    } else if (result > 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REFRESHING, result);
    } else if (result == 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REFRESH_IN_PROGRESS));
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REFRESH_FAILED, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * Point the Settings tab at another node's radio, or bring it back to our own.
 *
 * One handler for both directions because the verb is one verb: `dest` says which radio, and 0
 * is the one on the end of the link. What it says afterwards is the new subject rather than the
 * refresh it queued - the round trips are the progress bar's business, and on a remote target
 * there are nearly thirty of them over the air, so a count here would be promising a wait
 * rather than reporting a change.
 */
static void on_set_admin_target(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = mesh_session_set_admin_dest(&app->session, action->dest);
    if (result >= 0 && action->dest == 0U) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_ADMIN_LOCAL));
    } else if (result >= 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ADMIN_REMOTE, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -EINVAL || result == -ENOENT) {
        /* The one thing this side can check: an admin request to a remote node is sealed to
           that node's key, and a node that has never broadcast one cannot be addressed at all.
           Said as what is missing rather than as a press that failed. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ADMIN_NO_KEY, name);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ADMIN_FAILED, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_save_settings(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();

    mesh_app_save_settings(app, action, now);
}

/*
 * Reboot, shutdown, the three resets and the backup trio: the rows that are one AdminMessage
 * and an announcement of what was asked for.
 *
 * A table for the reason the ones in src/ui/tables/actions.c are: the row that was confirmed, the
 * request it becomes and the words it answers with belong on one line, where they can be read
 * against the settings row that raised the press. Nothing here waits for an answer - the radio
 * acts a few seconds after acking and takes the link with it - so `asked` is phrased as the
 * request rather than as the outcome. A shutdown in particular has no reconnect to promise: the
 * radio has to be switched on by hand, so it says so rather than leaving auto-connect to look
 * broken while it retries a node that is off.
 */
struct radio_admin_verb {
    enum mesh_ui_settings_action row;
    enum mesh_admin_request_kind kind;
    inkcell_str_id asked;
    /* A restore is the one that changes what the radio holds, and the settings it changes are
       the ones this tab is showing - so it is followed by a refresh rather than left to a
       screen that would keep drawing the values it had before. */
    bool refresh_after;
};

/* MeshCore's advert. The row is only listed for MeshCore, so a press on another protocol is
   refused rather than sent as something else. */
static void radio_send_advert(struct mesh_app *app, bool flood, uint64_t now) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const int result =
        app->meshcore_bound ? mesh_meshcore_send_advert(&app->meshcore, flood) : -ENOTSUP;
    if (result >= 0) {
        snprintf(toast, sizeof toast, "%s",
                 inkcell_str(flood ? MESH_STR_TOAST_ADVERT_FLOOD : MESH_STR_TOAST_ADVERT_NEARBY));
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Advert failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static const struct radio_admin_verb k_radio_admin_verbs[] = {
    {MESH_UI_SETTINGS_ACTION_REBOOT, MESH_ADMIN_REBOOT, MESH_STR_TOAST_REBOOTING, false},
    {MESH_UI_SETTINGS_ACTION_SHUTDOWN, MESH_ADMIN_SHUTDOWN, MESH_STR_TOAST_SHUTTING_DOWN, false},
    /* Says what it did *not* touch as well: the Brick's own roster outliving the reset is the
       difference between the Status screen's 2 nodes and the Nodes tab's 81, and the row below
       the one just pressed is what clears it. */
    {MESH_UI_SETTINGS_ACTION_RESET_NODEDB, MESH_ADMIN_RESET_NODEDB, MESH_STR_TOAST_NODEDB_RESET,
     false},
    {MESH_UI_SETTINGS_ACTION_FACTORY_RESET_CONFIG, MESH_ADMIN_FACTORY_RESET_CONFIG,
     MESH_STR_TOAST_FACTORY_CONFIG, false},
    {MESH_UI_SETTINGS_ACTION_FACTORY_RESET_DEVICE, MESH_ADMIN_FACTORY_RESET_DEVICE,
     MESH_STR_TOAST_FACTORY_DEVICE, false},
    {MESH_UI_SETTINGS_ACTION_BACKUP_CONFIG, MESH_ADMIN_BACKUP_PREFERENCES, MESH_STR_TOAST_BACKED_UP,
     false},
    {MESH_UI_SETTINGS_ACTION_RESTORE_CONFIG, MESH_ADMIN_RESTORE_PREFERENCES,
     MESH_STR_TOAST_RESTORED, true},
    {MESH_UI_SETTINGS_ACTION_REMOVE_BACKUP, MESH_ADMIN_REMOVE_BACKUP_PREFERENCES,
     MESH_STR_TOAST_BACKUP_REMOVED, false},
};

/* NULL for a row the nav should never have confirmed, which is what the old switch's `default`
   arm meant: the press is dropped rather than guessed at. */
static const struct radio_admin_verb *radio_admin_verb_for(uint32_t row) {
    for (size_t i = 0; i < sizeof k_radio_admin_verbs / sizeof k_radio_admin_verbs[0]; ++i) {
        if ((uint32_t)k_radio_admin_verbs[i].row == row) {
            return &k_radio_admin_verbs[i];
        }
    }
    return NULL;
}

/* The card's copy of the radio's settings, asked for by name: always written, never skipped as
   unchanged (mesh_app_backup_take()), and said as what happened to it. */
static void radio_save_backup(struct mesh_app *app, uint64_t now) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const int result = mesh_app_backup_take(app, MESH_RADIO_BACKUP_MANUAL);
    if (result > 0) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_CARD_BACKUP_SAVED));
    } else if (result == -EAGAIN) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_CARD_BACKUP_WAIT));
    } else if (result == -ENODEV) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_CARD_BACKUP_NO_CARD));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CARD_BACKUP_FAILED, result);
        inkwell_log_warn("ui", "Backup to the card failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * Asking a Store & Forward router for what we missed. Not an AdminMessage at all - it is a
 * packet to another node on the mesh - so it leaves before the admin queue, the way the
 * fixed-position pair does.
 *
 * The toast says which of the two things the press did, because they take different amounts of
 * time: with a router already known it is one packet and an answer, and with none it is a
 * broadcast ping first and up to half a minute of waiting. Nothing here announces the messages
 * themselves; they arrive in the transcript, and the section's own row counts them.
 */
static void radio_request_history(struct mesh_app *app, uint64_t now) {
    const struct mesh_store_forward *before = mesh_session_store_forward(&app->session);
    const bool knew_router = before != NULL && before->router != 0U;
    char name[MESH_UI_STORE_FORWARD_NAME_MAX];
    inkwell_str_copy(name, sizeof name, app->ui_store.settings.store_forward.router_name);

    const int result = mesh_session_request_history(&app->session);
    char toast[MESH_UI_NAV_TOAST_MAX];
    if (result == -EBUSY) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_HISTORY_RUNNING));
    } else if (result < 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_HISTORY_FAILED, result);
    } else if (knew_router) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_HISTORY_ASKED, name);
    } else {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_HISTORY_LOOKING));
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_radio_action(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    const enum mesh_ui_settings_action row = (enum mesh_ui_settings_action)action->number;

    /* Three rows reach this verb without being admin requests at all, so they are answered
       ahead of the table. The two fixed-position rows are radio actions but not destructive
       ones: they are a save the user pressed for, they read the coordinate rows above them, and
       they are announced through the same "Saving ..." machinery a section save uses. */
    if (row == MESH_UI_SETTINGS_ACTION_SET_FIXED_POSITION ||
        row == MESH_UI_SETTINGS_ACTION_CLEAR_FIXED_POSITION) {
        mesh_app_save_fixed_position(app, action, now);
        return;
    }
    /* Ham mode is the same shape one step further along: a row that reads the three above it,
       announced like a save, and the only one of them behind the confirm sheet. */
    if (row == MESH_UI_SETTINGS_ACTION_SET_HAM_MODE) {
        mesh_app_save_ham_mode(app, action, now);
        return;
    }
    if (row == MESH_UI_SETTINGS_ACTION_REQUEST_HISTORY) {
        radio_request_history(app, now);
        return;
    }
    if (row == MESH_UI_SETTINGS_ACTION_SAVE_BACKUP) {
        radio_save_backup(app, now);
        return;
    }
    if (row == MESH_UI_SETTINGS_ACTION_SAVE_BACKUP_IDENTITY) {
        mesh_app_backup_take_identity(app);
        return;
    }
    if (row == MESH_UI_SETTINGS_ACTION_SEND_ADVERT ||
        row == MESH_UI_SETTINGS_ACTION_SEND_FLOOD_ADVERT) {
        radio_send_advert(app, row == MESH_UI_SETTINGS_ACTION_SEND_FLOOD_ADVERT, now);
        return;
    }

    const struct radio_admin_verb *const verb = radio_admin_verb_for(action->number);
    if (verb == NULL) {
        return;
    }
    /* MeshCore has a reboot and none of the rest; the rows for the rest are not listed for it
       (MESH_UI_FEATURE_RADIO_MAINTENANCE, MESH_UI_FEATURE_RADIO_OFF), so a press that gets here
       anyway is refused. */
    int result = 0;
    /* The three that replace what the radio holds - with its defaults, or with whatever its
       flash copy was - are the ones worth a copy of what it held first. */
    if (row == MESH_UI_SETTINGS_ACTION_FACTORY_RESET_CONFIG ||
        row == MESH_UI_SETTINGS_ACTION_FACTORY_RESET_DEVICE ||
        row == MESH_UI_SETTINGS_ACTION_RESTORE_CONFIG) {
        mesh_app_backup_before(app, MESH_RADIO_BACKUP_BEFORE_WRITE);
    }
    if (app->meshcore_bound) {
        result =
            row == MESH_UI_SETTINGS_ACTION_REBOOT ? mesh_meshcore_reboot(&app->meshcore) : -ENOTSUP;
    } else if (app->tern_bound) {
        /* Tern's one radio verb is OFF (version 9; MESH_UI_FEATURE_RADIO_OFF lists the row). How
           it ends is said by mesh_app_take_tern_off(); asked twice is the same OFF. */
        const int off =
            row == MESH_UI_SETTINGS_ACTION_SHUTDOWN ? mesh_tern_turn_off(&app->tern) : -ENOTSUP;
        result = off == 0 ? 1 : (off == -EALREADY ? 0 : off);
    } else {
        result = mesh_session_radio_action(&app->session, verb->kind);
    }
    if (result > 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(verb->asked));
        if (verb->refresh_after) {
            (void)mesh_session_refresh_settings(&app->session);
        }
    } else if (result == 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_ALREADY_REQUESTED));
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Radio action %u failed: %d", (unsigned)action->number, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_forget_nodes(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    /*
     * The two rows in Radio actions that ask nothing of the radio. The roster is this
     * client's - it outlives the link on purpose, because the radio's NodeDB holds 80
     * entries and evicts - so emptying it is a local edit, works with no link at all, and
     * says how many went rather than leaving the user to count the list.
     *
     * Published here rather than on the next turn, for the reason the theme switch is:
     * the frame this press draws is the answer, and it has to show the shorter list.
     */
    const bool all = (action->number != 0U);
    const int dropped = mesh_session_forget_nodes(&app->session, !all);
    if (dropped > 0) {
        inkcell_str_format_plural(toast, sizeof toast, MESH_STR_TOAST_FORGOT_NODES_ONE,
                                  (uint32_t)dropped, dropped);
        inkwell_log_info("ui", "Forgot %d cached node%s from Settings (%s)", dropped,
                         dropped == 1 ? "" : "s", all ? "all" : "off-radio only");
    } else if (dropped == 0) {
        snprintf(toast, sizeof toast, "%s",
                 inkcell_str(all ? MESH_STR_TOAST_NOTHING_CACHED : MESH_STR_TOAST_ALL_ON_RADIO));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FORGET_FAILED, dropped);
        inkwell_log_warn("ui", "Forget nodes failed: %d", dropped);
    }
    /* The hint that sent the user here compares each sync against the last, so the press
       that acts on it has to move that baseline too: without this, a divergence the user
       has just cleared would still be the number the next sync is measured against. */
    app->ui_nodes_off_radio_seen = mesh_session_forgettable_nodes(&app->session, true);
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    mesh_app_publish_ui_state(app);
}

/*
 * The Stats page's reset, confirmed. Both files go and every count is 0; the stats keep
 * counting from here, on the same directory, so a reset is a new start rather than a stop.
 * Written through at once rather than on the cache window, because the page this press draws
 * is the answer and a restart inside that window would otherwise bring the old numbers back.
 */
static void on_reset_stats(struct mesh_app *app, const struct mesh_ui_action *action) {
    (void)action;
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    const int result = mesh_lifetime_reset(&app->lifetime);
    /* The radio on the link is one in use today, and the handshake that said so will not come
       again until the next connect: the session announces a radio once per handshake. So it is
       written back here, or "Radios used" reads 0 beside counts that are already moving. */
    const struct mesh_handshake_status *status = &app->session.handshake;
    if (mesh_session_attached(&app->session) && status->has_my_info) {
        mesh_lifetime_note_radio(&app->lifetime, status->my_info.my_node_num);
    }
    if (result == 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_STATS_RESET));
        inkwell_log_info("ui", "Lifetime stats reset from the Stats page");
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_STATS_RESET_FAILED, result);
        inkwell_log_warn("ui", "Lifetime stats reset failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    mesh_app_publish_ui_state(app);
}

static void on_toggle_favorite(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const bool favorite = (action->number != 0U);
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = app->meshcore_bound
                           ? mesh_meshcore_set_favorite(&app->meshcore, action->dest, favorite)
                           : mesh_session_set_node_favorite(&app->session, action->dest, favorite);
    if (result > 0 && app->meshcore_bound) {
        /* Asked, not done: the radio's record is read and written back first, and the row
           follows its OK. */
        inkcell_str_format(toast, sizeof toast,
                           favorite ? MESH_STR_TOAST_PINNING : MESH_STR_TOAST_UNPINNING, name);
        inkwell_log_info("ui", "Asked to %s contact 0x%08" PRIx32, favorite ? "pin" : "unpin",
                         action->dest);
    } else if (result > 0) {
        inkcell_str_format(toast, sizeof toast,
                           favorite ? MESH_STR_TOAST_PINNED : MESH_STR_TOAST_UNPINNED, name);
        inkwell_log_info("ui", "%s node 0x%08" PRIx32 " from the Nodes tab",
                         favorite ? "Pinned" : "Unpinned", action->dest);
    } else if (result == 0) {
        inkcell_str_format(
            toast, sizeof toast,
            favorite ? MESH_STR_TOAST_ALREADY_PINNED : MESH_STR_TOAST_ALREADY_UNPINNED, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_PIN_FAILED, result);
        inkwell_log_warn("ui", "Favorite for 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_request_node_info(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = mesh_session_request_node_info(&app->session, action->dest);
    if (result == 0) {
        /* Nothing here can promise an answer: the node may be out of range, asleep, or
           simply slow, and no ack comes back for the request itself. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ASKED_NAME, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -EAGAIN) {
        /* Our own owner record has not landed yet, and sending a placeholder would erase
           this node's name on whoever received it. */
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_STILL_SYNCING));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "NodeInfo request for 0x%08" PRIx32 " failed: %d", action->dest,
                         result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_request_reading(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const bool position = (action->type == MESH_UI_ACTION_REQUEST_POSITION);
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    int result;
    if (app->meshcore_bound) {
        /* MeshCore's one request is its readings; a position comes with them, if at all. */
        result = position ? -EINVAL : mesh_meshcore_request_telemetry(&app->meshcore, action->dest);
    } else {
        result = position ? mesh_session_request_position(&app->session, action->dest)
                          : mesh_session_request_telemetry(&app->session, action->dest);
    }
    if (result == 0) {
        /* Nothing here can promise an answer either: the request carries no want_ack, and a
           node that is out of range, asleep or simply not equipped answers nothing. */
        inkcell_str_format(
            toast, sizeof toast,
            position ? MESH_STR_TOAST_ASKED_POSITION : MESH_STR_TOAST_ASKED_TELEMETRY, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REQUEST_BUSY));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "%s request for 0x%08" PRIx32 " failed: %d",
                         position ? "Position" : "Telemetry", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/* A login to a MeshCore repeater or room server. Its answer arrives later, as a notice the
   publish turns into a toast; this one says only that it went, and as whom. */
static void on_login(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = app->meshcore_bound
                           ? mesh_meshcore_login(&app->meshcore, action->dest, action->text)
                           : -ENOTSUP;
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast,
                           action->text[0] != '\0' ? MESH_STR_TOAST_LOGGING_IN
                                                   : MESH_STR_TOAST_LOGGING_IN_GUEST,
                           name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REQUEST_BUSY));
    } else if (result == -EINVAL || result == -ENOTSUP) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Login to 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

/* A MeshCore repeater's or room server's status. The counters land on its node screen when
   they come; silence is a notice the publish says, with the likely reason. */
static void on_request_status(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result =
        app->meshcore_bound ? mesh_meshcore_request_status(&app->meshcore, action->dest) : -ENOTSUP;
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ASKED_STATUS, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REQUEST_BUSY));
    } else if (result == -EINVAL || result == -ENOTSUP) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Status request to 0x%08" PRIx32 " failed: %d", action->dest,
                         result);
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

/* Have the radio forget a MeshCore contact's stored route; the next message floods. */
static void on_reset_path(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result =
        app->meshcore_bound ? mesh_meshcore_reset_path(&app->meshcore, action->dest) : -ENOTSUP;
    if (result >= 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_RESETTING_PATH, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EALREADY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NO_PATH));
    } else if (result == -EINVAL || result == -ENOTSUP) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Route reset for 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

/* A MeshCore contact's advert, again, to the nodes in earshot. A refusal is said by the publish
   when the radio answers. */
static void on_share_nearby(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result =
        app->meshcore_bound ? mesh_meshcore_share_contact(&app->meshcore, action->dest) : -ENOTSUP;
    if (result >= 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_SHARING_NEARBY, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EINVAL || result == -ENOTSUP) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Sharing 0x%08" PRIx32 " nearby failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

/* The nodes a MeshCore repeater hears. Its list lands in the node's Neighbours group when it
   comes; silence is a notice the publish says, with the likely reason. */
static void on_request_neighbors(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = app->meshcore_bound
                           ? mesh_meshcore_request_neighbours(&app->meshcore, action->dest)
                           : -ENOTSUP;
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_ASKED_NEIGHBOURS, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REQUEST_BUSY));
    } else if (result == -EINVAL || result == -ENOTSUP) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_ASK));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, result);
        inkwell_log_warn("ui", "Neighbours request to 0x%08" PRIx32 " failed: %d", action->dest,
                         result);
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

static void on_toggle_ignore(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const bool ignored = (action->number != 0U);
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = mesh_session_set_node_ignored(&app->session, action->dest, ignored);
    if (result > 0) {
        /* Said as what it does to the traffic, not as a preference that was recorded. */
        inkcell_str_format(toast, sizeof toast,
                           ignored ? MESH_STR_TOAST_IGNORING : MESH_STR_TOAST_UNIGNORING, name);
        inkwell_log_info("ui", "%s node 0x%08" PRIx32 " from the Nodes tab",
                         ignored ? "Ignoring" : "Unignoring", action->dest);
    } else if (result == 0) {
        inkcell_str_format(
            toast, sizeof toast,
            ignored ? MESH_STR_TOAST_ALREADY_IGNORED : MESH_STR_TOAST_ALREADY_UNIGNORED, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_IGNORE));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_IGNORE_FAILED, result);
        inkwell_log_warn("ui", "Ignore for 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_toggle_mute(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = mesh_session_toggle_node_muted(&app->session, action->dest);
    if (result == 0) {
        /* Already on its way. Two local flips for one toggle on the wire would leave the
           row stating the opposite of what the radio is about to do. */
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_MUTE_REQUESTED));
    } else if (result > 0) {
        /* The session flipped the cached flag on the way through, so what it now holds is
           what we asked the radio for. */
        const struct mesh_ui_node_summary *node =
            mesh_ui_node_detail_find(&app->ui_store.handshake, action->dest);
        const bool muted = node != NULL ? node->is_muted : true;
        inkcell_str_format(toast, sizeof toast,
                           muted ? MESH_STR_TOAST_MUTED : MESH_STR_TOAST_UNMUTED, name);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_MUTE_FAILED, result);
        inkwell_log_warn("ui", "Mute for 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_remove_node(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = app->meshcore_bound
                           ? mesh_meshcore_remove_contact(&app->meshcore, action->dest)
                           : mesh_session_remove_node(&app->session, action->dest);
    if (result > 0 && app->meshcore_bound) {
        /* Asked, not done: the node leaves the list when the radio says OK, and stays if it
           refuses. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REMOVING_CONTACT, name);
        inkwell_log_info("ui", "Asked the radio to remove contact 0x%08" PRIx32, action->dest);
    } else if (result > 0) {
        /* Says how it comes back, because the row that would have undone it has gone with
           the node. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REMOVED_NODE, name);
        inkwell_log_info("ui", "Removed node 0x%08" PRIx32 " from the Nodes tab", action->dest);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REMOVE_SELF));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REMOVE_FAILED, result);
        inkwell_log_warn("ui", "Remove of 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * One bubble, out of all four places it lives.
 *
 * The conversation delete below explains the first three - the transport's ring, the history
 * read back at startup, and the store - and the fourth is the card's own transcript, which is
 * the one that would otherwise put the message back the next time the reader opened the thread
 * rather than merely on the next publish.
 *
 * The count reported is the store's, because that is what the reader was looking at. The other
 * three can legitimately differ: the ring may have evicted the message already, the restored
 * history may never have held it, and the archive holds the reactions the store also drops.
 */
static void on_delete_message(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    const uint32_t packet_id = action->number;

    if (packet_id == 0U) {
        return; /* nothing names this message; the sheet does not open on one */
    }

    const bool is_channel = (action->dest == MESH_MESSAGE_BROADCAST_ADDR);
    const uint8_t kind =
        is_channel ? (uint8_t)MESH_UI_CONVERSATION_CHANNEL : (uint8_t)MESH_UI_CONVERSATION_DIRECT;
    const uint32_t node = is_channel ? 0U : action->dest;
    const uint8_t channel = is_channel ? action->channel : 0U;

    /*
     * All four scoped to the conversation the press came from, not just to the packet id.
     *
     * The archive is scoped by construction - it opens that conversation's file and no other -
     * and the three in RAM have to be told, because a packet id is only unique per sender for a
     * few minutes (mesh_session_next_packet_id). An id on its own would let one press delete a
     * message in a conversation the user was never looking at, and the handshake cache would
     * then write that absence to the card.
     */
    const uint32_t ring_peer = is_channel ? MESH_MESSAGE_BROADCAST_ADDR : action->dest;
    (void)mesh_session_forget_message(&app->session, ring_peer, action->channel, packet_id);
    (void)mesh_ui_message_list_forget_message(&app->ui_messages_cached, kind, node, channel,
                                              packet_id);
    const int archived =
        mesh_ui_archive_forget_message(&app->ui_archive, kind, node, channel, packet_id);
    if (archived < 0) {
        inkwell_log_warn("ui",
                         "Could not remove message %" PRIu32 " from the stored transcript: %d",
                         packet_id, archived);
    }
    const uint32_t removed =
        mesh_ui_store_forget_message(&app->ui_store, kind, node, channel, packet_id);

    /* Written straight back out, so the message does not come back on the next start. */
    if (app->ui_handshake_cache_path[0] != '\0') {
        app->ui_handshake_cache_dirty = true;
        mesh_app_flush_ui_cache(app);
    }

    if (removed > 0U || archived > 0) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_MESSAGE_DELETED));
        inkwell_log_info("ui", "Deleted message %" PRIu32, packet_id);
    } else {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_MESSAGE_NOT_FOUND));
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_delete_conversation(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    /*
     * A message lives in three places at once, and the delete has to reach all three or the
     * next publish undoes it: the transport's ring, the history read back from the cache at
     * startup, and the store the backends draw. The ring is the one that matters most -
     * mesh_app_publish_messages() rebuilds the store from it on every frame that carries
     * traffic, so a store-only delete would survive about a second.
     */
    const bool is_channel = (action->number == (uint32_t)MESH_UI_CONVERSATION_CHANNEL);
    const uint32_t peer = is_channel ? MESH_MESSAGE_BROADCAST_ADDR : action->dest;
    /* The name the row was showing, carried on the action. */
    const char *name = action->text;

    (void)mesh_session_forget_conversation(&app->session, peer, action->channel);
    (void)mesh_ui_message_list_forget(&app->ui_messages_cached, (uint8_t)action->number,
                                      action->dest, action->channel);
    /* And the fourth place, which is the one that outlives the other three: the card's own
       transcript. A conversation deleted everywhere else and left on the card would come back
       in full the next time the reader opened it. */
    const int archived = mesh_ui_archive_forget_conversation(
        &app->ui_archive, (uint8_t)action->number, action->dest, action->channel);
    if (archived < 0) {
        inkwell_log_warn("ui", "Could not remove the stored transcript for %s: %d", name, archived);
    }
    const uint32_t removed = mesh_ui_store_forget_conversation(
        &app->ui_store, (uint8_t)action->number, action->dest, action->channel);

    /* Written straight back out, so the messages do not come back on the next start. */
    if (app->ui_handshake_cache_path[0] != '\0') {
        app->ui_handshake_cache_dirty = true;
        mesh_app_flush_ui_cache(app);
    }

    if (removed > 0U) {
        inkcell_str_format_plural(toast, sizeof toast, MESH_STR_TOAST_DELETED_MESSAGES_ONE, removed,
                                  (unsigned)removed, name);
        inkwell_log_info("ui", "Deleted %u message(s) in the conversation with %s",
                         (unsigned)removed, name);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_NOTHING_TO_DELETE, name);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_mute_conversation(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    /*
     * Purely local: nothing goes on the air, and the only state that moves is the read mark
     * this conversation shares a slot with. It comes through an action all the same because
     * the nav is handed a `const` store and cannot write one - the delete above is here for
     * the same reason, and both raise the toast from the row's own name.
     *
     * The press is a bare toggle, so what it means is decided here, where both halves of
     * mesh_ui_store_conversation_muted() can be asked apart. A direct conversation whose
     * node the *radio* is muting has nothing a local unmute could achieve, so it is told
     * rather than silently doing nothing - the row would still draw itself muted, and a
     * press that appears to fail is worse than one that explains itself.
     */
    const uint8_t kind = (uint8_t)action->number;
    const char *name = action->text;
    const bool local = mesh_ui_store_conversation_muted_locally(&app->ui_store, kind, action->dest,
                                                                action->channel);
    const bool effective =
        mesh_ui_store_conversation_muted(&app->ui_store, kind, action->dest, action->channel);

    if (!local && effective) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONVO_MUTED_ON_RADIO, name);
        mesh_ui_store_set_toast(&app->ui_store, now, toast);
        return;
    }

    (void)mesh_ui_store_set_conversation_mute(&app->ui_store, kind, action->dest, action->channel,
                                              !local);

    /*
     * And what the press actually achieved, asked again rather than assumed.
     *
     * Both halves can be on at once - mute a conversation here, then mute the same node from
     * the Nodes tab or from another client - and there the guard above does not fire,
     * because the local half really was on and really has just been cleared. What has not
     * changed is the row: the radio is still muting that node, so it draws itself muted and
     * goes on interrupting nobody. Saying "Unmuted" there is the one thing worse than the
     * press doing nothing, which is the press lying about it.
     */
    const bool still_muted =
        mesh_ui_store_conversation_muted(&app->ui_store, kind, action->dest, action->channel);
    if (local && still_muted) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONVO_MUTED_ON_RADIO, name);
        mesh_ui_store_set_toast(&app->ui_store, now, toast);
        inkwell_log_info("ui", "Cleared the local mute on %s; the radio still mutes it", name);
        return;
    }
    inkcell_str_format(toast, sizeof toast,
                       !local ? MESH_STR_TOAST_CONVO_MUTED : MESH_STR_TOAST_CONVO_UNMUTED, name);
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    inkwell_log_info("ui", "%s the conversation with %s", !local ? "Muted" : "Unmuted", name);
}

static void on_traceroute(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    /* MeshCore traces a repeater or room server along the route its radio keeps, which reads
       an SNR on every link; anything else - or one with no route yet - gets a path discovery,
       which finds the route but reads none. Both are among the requests its radio keeps one of
       at a time, so busy there is the shared lock, not a trace already running. */
    int result = 0;
    if (app->meshcore_bound) {
        result = mesh_meshcore_trace_path(&app->meshcore, action->dest);
        if (result == -EINVAL || result == -EAGAIN) {
            result = mesh_meshcore_discover_path(&app->meshcore, action->dest);
        }
    } else {
        result = mesh_session_send_traceroute(&app->session, action->dest);
    }
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_TRACING, name);
        inkwell_log_info("ui", "Traceroute to 0x%08" PRIx32 " from the Nodes tab", action->dest);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EBUSY && app->meshcore_bound) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_REQUEST_BUSY));
    } else if (result == -EBUSY) {
        /* One trace at a time is this client's half of the firmware's rate limit. */
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_TRACE_RUNNING));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CANNOT_TRACE));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_TRACE_FAILED, result);
        inkwell_log_warn("ui", "Traceroute to 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_share_waypoint(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    /*
     * Two jobs behind one action, told apart by `number`: 0 is a new place at a node's fix,
     * anything else re-broadcasts a place we already hold.
     *
     * The coordinate is read here rather than carried through the nav on purpose. The
     * session roster is the authority - it is current rather than a snapshot from whenever
     * the key was pressed - so a node that moved while its name was being typed is saved where
     * it actually is.
     */
    const struct mesh_handshake_status *status = mesh_session_handshake(&app->session);
    struct mesh_waypoint waypoint;
    memset(&waypoint, 0, sizeof waypoint);

    uint8_t channel = 0U;
    if (action->number != 0U) {
        const struct mesh_waypoint *existing =
            mesh_waypoint_book_get(mesh_session_waypoints(&app->session), action->number);
        if (existing == NULL) {
            snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_WAYPOINT_GONE));
            mesh_ui_store_set_toast(&app->ui_store, now, toast);
            return;
        }
        waypoint = *existing;
        channel = existing->channel;
    } else {
        if (action->text[0] == '\0') {
            snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_WAYPOINT_NAME_NEEDED));
            mesh_ui_store_set_toast(&app->ui_store, now, toast);
            return;
        }
        /* `dest` of 0 means our own radio, which is the "New waypoint here" row; anything
           else is the node a "Save this place" row was pressed on. */
        const uint32_t source = action->dest != 0U
                                    ? action->dest
                                    : (status->has_my_info ? status->my_info.my_node_num : 0U);
        const struct mesh_node_summary *node = NULL;
        for (size_t i = 0; i < status->node_count && i < MESH_SESSION_MAX_NODES; ++i) {
            if (source != 0U && status->nodes[i].node_id == source) {
                node = &status->nodes[i];
                break;
            }
        }
        if (node == NULL || !node->position.valid ||
            !mesh_geo_coords_valid(node->position.latitude_i, node->position.longitude_i)) {
            snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_WAYPOINT_NO_FIX));
            mesh_ui_store_set_toast(&app->ui_store, now, toast);
            return;
        }
        waypoint.has_coords = true;
        waypoint.latitude_i = node->position.latitude_i;
        waypoint.longitude_i = node->position.longitude_i;
        inkwell_str_copy(waypoint.name, sizeof waypoint.name, action->text);
        /*
         * Locked to us: we made it, and nobody else on the mesh has a reason to move it.
         * Left open, any client could edit or withdraw it - which upstream allows and which
         * is the wrong default for a place somebody deliberately marked.
         */
        waypoint.locked_to = status->has_my_info ? status->my_info.my_node_num : 0U;
        channel = mesh_app_primary_channel(status);
    }

    uint32_t id = 0U;
    const int result = mesh_session_send_waypoint(&app->session, &waypoint, channel, &id);
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_WAYPOINT_SHARED, waypoint.name);
        inkwell_log_info("ui", "Shared waypoint %" PRIu32 " on channel %u", id, (unsigned)channel);
    } else if (result == -ENOTCONN) {
        /* The session kept the place regardless - see mesh_session_send_waypoint(). What
           did not happen is the mesh hearing about it, and that is what the toast says. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_WAYPOINT_SAVED, waypoint.name);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_WAYPOINT_FAILED, result);
        inkwell_log_warn("ui", "Sharing a waypoint failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    mesh_app_publish_ui_state(app);
}

static void on_forget_waypoint(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const struct mesh_waypoint *existing =
        mesh_waypoint_book_get(mesh_session_waypoints(&app->session), action->number);
    char name[MESH_WAYPOINT_NAME_MAX + 1U];
    inkwell_str_copy(name, sizeof name,
                     (existing != NULL && existing->name[0] != '\0')
                         ? existing->name
                         : inkcell_str(MESH_STR_WAYPOINTS_UNNAMED));

    bool shared = false;
    const int result = mesh_session_forget_waypoint(&app->session, action->number, &shared);
    if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_WAYPOINT_GONE));
    } else if (shared) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_WAYPOINT_DELETED, name);
    } else {
        /* The place is gone from here either way; the toast says whether the mesh heard
           about it, because a locked place and a dead link both end up here. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_WAYPOINT_FORGOT, name);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    mesh_app_publish_ui_state(app);
}

/*
 * Every transport gets its own arm, and the last one is not an "everything else".
 * mesh_app_active_transport() can name any of the three, and each of these casts
 * transport->state to its own struct - so a link routed to the wrong one is not a
 * disconnect that fails, it is a read of one transport's state through another's type.
 */
static int disconnect_transport(struct mesh_transport *transport) {
    if (transport == mesh_serial_transport()) {
        return mesh_serial_transport_disconnect(transport);
    }
    if (transport == mesh_tcp_transport()) {
        return mesh_tcp_transport_disconnect(transport);
    }
    if (transport == mesh_ble_transport()) {
        return mesh_ble_transport_disconnect(transport);
    }
    return -ENOTCONN;
}

void mesh_app_take_tern_off(struct mesh_app *app) {
    if (app == NULL || !app->tern_bound) {
        return;
    }
    uint8_t code = 0U;
    const enum mesh_tern_off off = mesh_tern_take_off(&app->tern, &code);
    char toast[MESH_UI_NAV_TOAST_MAX];
    switch (off) {
    case MESH_TERN_OFF_DONE:
        /* The node is turning off and nothing here turns it on again: auto-connect would only
           spend the next minutes asking an empty room. Held as an explicit disconnect is, and the
           link stood down now rather than left for a port that may stay open on a cable. */
        app->autoconnect_held = true;
        app->ui_report_link_error = false;
        (void)disconnect_transport(mesh_app_active_transport());
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_RADIO_OFF));
        inkwell_log_info("ui", "Tern node turned off; auto-connect held");
        break;
    case MESH_TERN_OFF_REFUSED:
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_REQUEST_FAILED, (int)code);
        inkwell_log_warn("ui", "Tern node refused OFF (error %u)", (unsigned)code);
        break;
    case MESH_TERN_OFF_UNCONFIRMED:
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_RADIO_OFF_UNCONFIRMED));
        inkwell_log_warn("ui", "Tern node did not answer OFF");
        break;
    default:
        return;
    }
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

static void on_disconnect(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    struct mesh_transport *transport = mesh_app_active_transport();
    const char *identifier = mesh_app_connected_identifier();
    char name[64];
    snprintf(name, sizeof name, "%s",
             action->identifier[0] != '\0' ? action->identifier
                                           : (identifier != NULL ? identifier : ""));

    const int result = disconnect_transport(transport);

    if (result == 0) {
        /* Holding auto-connect is the point of the press: without it the next loop turn
           takes the same radio straight back. */
        app->autoconnect_held = true;
        app->ui_report_link_error = false;
        if (name[0] != '\0') {
            inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_DISCONNECTED_FROM, name);
        } else {
            snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_DISCONNECTED));
        }
        inkwell_log_info("ui", "Disconnect requested from the device (%s)",
                         name[0] != '\0' ? name : "active link");
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOTHING_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_DISCONNECT_FAILED, result);
        inkwell_log_warn("ui", "Disconnect failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_forget(struct mesh_app *app, const struct mesh_ui_action *action) {
    struct mesh_transport *const ble = mesh_ble_transport();
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    if (action->kind == (uint8_t)MESH_UI_DEVICE_TCP) {
        /*
         * Clearing the network address, which the Devices tab raises by finishing its
         * keyboard with an empty field. Three places hold it and all three have to let go
         * or auto-connect goes on reaching for a host with no row on any screen: the
         * transport, which is what auto-connect asks; `config`, which seeds the transport
         * on the next start; and the preferences file, which seeds `config`.
         */
        if (app->config.preferred_tcp_host[0] == '\0' &&
            app->ui_preferences.network_host[0] == '\0') {
            mesh_ui_store_set_toast(&app->ui_store, now,
                                    inkcell_str(MESH_STR_TOAST_NO_NETWORK_HOST));
            return;
        }
        (void)mesh_tcp_transport_forget(mesh_tcp_transport());
        app->config.preferred_tcp_host[0] = '\0';
        app->ui_preferences.network_host[0] = '\0';
        app->ui_preferences_dirty = true;
        /* A host we have just thrown away is not one to reconnect to on the next tick. */
        app->autoconnect_tcp_retry_at_ms = 0U;
        inkwell_log_info("ui", "Forgot the network address");
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_FORGOT_NETWORK));
        mesh_app_publish_ui_state(app);
        return;
    }
    if (ble == NULL || action->kind != (uint8_t)MESH_UI_DEVICE_BLE) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_BLE_ONLY_PAIRING));
        return;
    }
    const bool was_connected = (mesh_app_connected_identifier() != NULL &&
                                strcmp(mesh_app_connected_identifier(), action->identifier) == 0);
    const int result = mesh_ble_transport_forget(ble, action->identifier);
    if (result == 0) {
        /* The bond is gone, so a reconnect would only fail on StartNotify until the user
           pairs again; do not let auto-connect spend the next minute proving it. */
        if (was_connected) {
            app->autoconnect_held = true;
        }
        /* And drop it from the radios we reach for. A node whose bond we just threw away
           is the one thing auto-connect must not rank first the next time it is in the
           room; the list falls through to the radio used before it. */
        if (mesh_ui_preferences_forget_device(&app->ui_preferences, action->identifier,
                                              action->kind)) {
            app->ui_preferences_dirty = true;
        }
        if (strcasecmp(app->config.preferred_ble_device, action->identifier) == 0) {
            snprintf(app->config.preferred_ble_device, sizeof app->config.preferred_ble_device,
                     "%s",
                     app->ui_preferences.preferred_device_kind == (uint8_t)MESH_UI_DEVICE_SERIAL
                         ? ""
                         : app->ui_preferences.preferred_device);
        }
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FORGOT_DEVICE, action->identifier);
        inkwell_log_info("ui", "Forgot BLE node %s", action->identifier);
    } else if (mesh_transport_registry_take_error(&app->transport_registry, toast, sizeof toast)) {
        inkwell_log_warn("ui", "Forget %s failed: %s (%d)", action->identifier, toast, result);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FORGET_DEVICE_FAILED, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_submit_passkey(struct mesh_app *app, const struct mesh_ui_action *action) {
    /* Non-NULL: the table's needs_ble is what asked. */
    struct mesh_transport *const ble = mesh_ble_transport();
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const unsigned long value = strtoul(action->text, NULL, 10);
    const int result = mesh_ble_transport_submit_passkey(ble, (uint32_t)value);
    if (result == 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_PAIRING));
        /* Whatever goes wrong from here is reported by the transport, not by this call. */
        app->ui_report_link_error = true;
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_PAIRING_EXPIRED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_PAIRING_FAILED, result);
        inkwell_log_warn("ui", "Passkey submit failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_cancel_pairing(struct mesh_app *app, const struct mesh_ui_action *action) {
    struct mesh_transport *const ble = mesh_ble_transport();
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    if (ble != NULL) {
        (void)mesh_ble_transport_cancel_pairing(ble);
    }
    /* A cancelled pairing is a cancelled connect: do not let auto-connect start it over. */
    app->autoconnect_held = true;
    app->ui_report_link_error = false;
    mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_PAIRING_CANCELLED));
}

static void on_add_contact(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = app->meshcore_bound ? mesh_meshcore_add_contact(&app->meshcore, action->dest)
                                           : mesh_session_add_contact(&app->session, action->dest);
    if (result > 0) {
        /* "Sent", not "added": the radio's database may be full, and what settles whether
           the entry landed is this node's next NodeInfo rather than the ack for this
           request. Claiming the row early would promise an encrypted direct message that
           may still have nothing to encrypt with. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONTACT_SENT, name);
        inkwell_log_info("ui", "Added node 0x%08" PRIx32 " to the NodeDB from the Nodes tab",
                         action->dest);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EADDRINUSE) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CONTACT_CLASHES));
    } else if (result == -EINVAL) {
        /* The one thing this verb cannot do without, said as the reason rather than as a
           refusal: an entry with no key is what the radio would build for itself. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONTACT_NO_KEY, name);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONTACT_FAILED, result);
        inkwell_log_warn("ui", "Add contact for 0x%08" PRIx32 " failed: %d", action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_verify_key(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    action_peer_name(app, action->dest, name, sizeof name);
    const int result = mesh_session_verify_key_begin(&app->session, action->dest);
    if (result > 0) {
        /* Said as what happens next rather than as "started": the two radios have to reach
           each other before anything is asked of anybody, and on a mesh that is seconds at
           best. The sheet arrives on its own when there is something to answer. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_VERIFY_STARTED, name);
        /* A press is always a new question. A second press on an exchange that is still waiting
           starts over in the stage the sheet last showed, and the publish opens the sheet only
           on a stage it has not shown - so a waiting sheet dismissed with B never came back. */
        app->ui_verify_stage_shown = (uint8_t)MESH_KEY_VERIFICATION_IDLE;
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -ENOENT) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NODE_GONE));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_VERIFY_NO_KEY));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_VERIFY_BUSY));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_VERIFY_FAILED, result);
        inkwell_log_warn("ui", "Key verification with 0x%08" PRIx32 " failed to start: %d",
                         action->dest, result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_verify_number(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const unsigned long value = strtoul(action->text, NULL, 10);
    const int result = mesh_session_verify_key_number(&app->session, (uint32_t)value);
    if (result >= 0) {
        /* Nothing to announce: the radios now finish the handshake and the sheet comes
           back with the characters to compare, which is a better answer than a toast. */
        return;
    }
    if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_VERIFY_FAILED, result);
        inkwell_log_warn("ui", "Security number rejected: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_verify_answer(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    const bool verified = (action->number != 0U);
    /* The name is read before the answer, because answering ends the exchange and takes
       the name with it. */
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    const struct mesh_key_verification *const live = mesh_session_verification(&app->session);
    (void)inkwell_str_copy(name, sizeof name,
                           live->remote_name[0] != '\0' ? live->remote_name
                                                        : inkcell_str(MESH_STR_COMMON_UNKNOWN));
    const int result = mesh_session_verify_key_settle(&app->session, verified);
    if (result < 0 && result != -ENOTCONN) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_VERIFY_FAILED, result);
        inkwell_log_warn("ui", "Key verification answer rejected: %d", result);
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        inkcell_str_format(toast, sizeof toast,
                           verified ? MESH_STR_TOAST_VERIFY_DONE : MESH_STR_TOAST_VERIFY_REFUSED,
                           name);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_cycle_update_channel(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    /* Steps DEFAULT -> STABLE -> PRERELEASE -> DEFAULT. Saved immediately rather than
       collected as a pending edit: About has no Y-save, because there is no radio write
       behind it. */
    const enum mesh_update_channel next = (enum mesh_update_channel)(
        ((unsigned)app->updater.channel + 1U) % (unsigned)MESH_UPDATE_CHANNEL_COUNT);
    if (!mesh_updater_set_channel(&app->updater, next)) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_BUSY_RETRY));
        return;
    }
    app->ui_preferences.update_channel = (uint8_t)app->updater.channel;
    app->ui_preferences_dirty = true;
    inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_UPDATE_CHANNEL,
                       (int)(sizeof toast - 18U), mesh_update_channel_name(app->updater.channel));
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_cycle_language(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    if (inkcell_i18n_is_overridden()) {
        return;
    }
    const size_t count = inkcell_i18n_locale_count();
    for (size_t i = 0; i < count; ++i) {
        if (inkcell_i18n_locale_at(i) != inkcell_i18n_locale()) {
            continue;
        }
        const struct inkcell_i18n_locale *next = inkcell_i18n_locale_at((i + 1U) % count);
        (void)inkcell_i18n_set_locale(next->id);
        inkwell_str_copy(app->ui_preferences.language, sizeof app->ui_preferences.language,
                         next->id);
        app->ui_preferences_dirty = true;
        mesh_ui_store_set_toast(&app->ui_store, now, next->name);
        /* Persist and rebuild formatted snapshot text before the queued redraw. */
        mesh_app_publish_ui_state(app);
        break;
    }
}

static void on_cycle_theme(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    /* Saved immediately rather than collected as a pending edit, for the reason the update
       channel is: About has no Y-save, because there is no radio write behind it.
       The frame after this one is drawn in the new theme - the backends read it out of the
       client info in the snapshot - so the press is its own confirmation. */
    if (app->ui_theme_from_env) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_THEME_HELD));
        return;
    }
    const struct inkcell_theme *next = inkcell_theme_next(app->ui_theme);
    if (next == NULL) {
        return;
    }
    app->ui_theme = next;
    inkwell_str_copy(app->ui_preferences.theme, sizeof app->ui_preferences.theme, next->id);
    app->ui_preferences_dirty = true;
    inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_THEME, (int)(sizeof toast - 8U),
                       next->name);
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    /*
     * Published here rather than left to the next loop turn. This handler runs inside
     * inkwell_loop_run(), and the toast above has already queued a redraw that the same
     * turn will drain - so without this the press's own frame would arrive with the new
     * toast drawn in the old theme, and the switch would land a turn later. That gap is
     * exactly what "the frame the press draws is the answer" is not.
     */
    mesh_app_publish_ui_state(app);
}

/*
 * Standard, then large, then small, then round again. Standard first after small so a reader who
 * overshot is one press from the size the client shipped with; large first after standard
 * because that is the direction almost everybody who looks for this row is going.
 */
static void on_cycle_text_size(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    if (inkwell_env_get("FB_SCALE") != NULL) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_TEXT_SIZE_HELD));
        return;
    }
    const int8_t size = app->ui_preferences.text_size;
    const int8_t next = size == MESH_UI_TEXT_SIZE_STANDARD ? (int8_t)MESH_UI_TEXT_SIZE_LARGE
                        : size == MESH_UI_TEXT_SIZE_LARGE  ? (int8_t)MESH_UI_TEXT_SIZE_SMALL
                                                           : (int8_t)MESH_UI_TEXT_SIZE_STANDARD;
    app->ui_preferences.text_size = next;
    app->ui_preferences_dirty = true;
    inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_TEXT_SIZE, (int)(sizeof toast - 8U),
                       inkcell_str(mesh_ui_text_size_name(next)));
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    /* The press's own frame is the answer, for the reason on_cycle_theme() publishes. */
    mesh_app_publish_ui_state(app);
}

/*
 * The rail's toggle: folded to icons or unfolded into rows, and remembered, so a reader who
 * likes one keeps it across launches. Set outright rather than flipped, because on automatic the
 * app never knew which width the window drew - the press says what the reader saw.
 */
static void on_set_rail(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint8_t rail = action->number != 0U ? MESH_UI_RAIL_EXPANDED : MESH_UI_RAIL_COLLAPSED;
    if (app->ui_preferences.rail == rail) {
        return;
    }
    app->ui_preferences.rail = rail;
    app->ui_preferences_dirty = true;
    /* The press's own frame is the answer, for the reason on_cycle_theme() publishes. */
    mesh_app_publish_ui_state(app);
}

static void on_save_quick_reply(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();
    char path[sizeof app->ui_preferences_path + 16U];
    const int added = mesh_app_canned_path(app, path, sizeof path)
                          ? mesh_ui_canned_add(path, action->text)
                          : -ENOENT;
    if (added < 0) {
        inkwell_log_warn("app", "Could not keep a quick reply: %d", added);
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(MESH_STR_TOAST_QUICK_REPLY_FAILED));
        return;
    }
    mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_QUICK_REPLY_SAVED));
    /* The list is read at draw time, so the frame the toast asks for already has it. */
    mesh_app_publish_ui_state(app);
}

static void on_toggle_dev_updates(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    if (!mesh_updater_set_allow_dev(&app->updater, !app->updater.allow_dev)) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_BUSY_RETRY));
        return;
    }
    app->ui_preferences.update_allow_dev = app->updater.allow_dev;
    app->ui_preferences_dirty = true;
    mesh_ui_store_set_toast(&app->ui_store, now,
                            inkcell_str(app->updater.allow_dev ? MESH_STR_TOAST_DEV_UPDATES_ON
                                                               : MESH_STR_TOAST_DEV_UPDATES_OFF));
}

static void on_discard_crash_report(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    /*
     * Local, immediate and its own confirmation, like the theme above: About has no Y-save
     * because there is no radio write behind any of it.
     *
     * No confirm dialog either. The five questions that get one all take something away
     * that cannot be had back - a radio's config, a node the mesh may not mention again -
     * and this takes away a copy of a file the user has already been told where to find.
     * A dialog here would be spending a press to protect a diagnostic.
     *
     * The publish is what clears the banner and the two rows in the same frame: both read
     * `crash_report_waiting`, which is re-read from the module rather than assumed, so a
     * discard that somehow failed leaves the notice standing rather than hiding a report
     * that is still on the card.
     */
    const int result = inkwell_crash_discard();
    if (result < 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CRASH_DISCARD_FAILED, -result);
        mesh_ui_store_set_toast(&app->ui_store, now, toast);
        return;
    }
    mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CRASH_DISCARDED));
    mesh_app_publish_ui_state(app);
}

static void on_send_crash_report(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    /*
     * The press is the consent, and it is consent to what About's help says goes: the
     * addresses, the build, the version and where the reader was - never the log. What is read
     * out of the file is mesh_crash_report_parse()'s allowlist, so there is no path by which
     * a line of the log could reach the request.
     *
     * The report stays on the card until the server has said it has it: a send lost to a
     * dropped network leaves the banner and both rows exactly as they were, and pressing again
     * sends the same event id, which the server keeps once.
     */
    char path[INKWELL_CRASH_PATH_MAX];
    if (!inkwell_crash_report_waiting() || !inkwell_crash_report_path(path, sizeof path)) {
        return;
    }
    struct mesh_crash_context context;
    mesh_crash_context_init(&context, (uint64_t)time(NULL));
    const int result = mesh_crash_upload_send(&app->crash_upload, path, &context, now);
    if (result == -EBUSY) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_BUSY_RETRY));
        return;
    }
    if (result < 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CRASH_SEND_FAILED, -result);
        mesh_ui_store_set_toast(&app->ui_store, now, toast);
        return;
    }
    mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CRASH_SENDING));
    mesh_app_publish_ui_state(app);
}

void mesh_app_on_crash_upload_done(void *userdata, const struct mesh_crash_upload *upload) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    if (app == NULL || upload == NULL) {
        return;
    }
    if (upload->state == MESH_CRASH_UPLOAD_SENT) {
        /* The server has it, so the copy on the card has done its job - and the banner that
           asked for it resolves the same way a discard does. A discard that fails leaves the
           notice up, which is the honest answer: the file is still there. */
        (void)inkwell_crash_discard();
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CRASH_SENT));
    } else if (upload->status != 0) {
        /* The server answered and said no: its status is the thing to quote. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CRASH_SEND_FAILED, upload->status);
        mesh_ui_store_set_toast(&app->ui_store, now, toast);
    } else if (mesh_net_reason_format(&upload->failure, upload->host, NULL, toast, sizeof toast)) {
        /* Nothing answered, and the network can say why - "no such host" is something a reader
           on a handheld with no WiFi can act on. */
        mesh_ui_store_set_toast(&app->ui_store, now, toast);
    } else {
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(MESH_STR_TOAST_CRASH_SEND_UNREACHABLE));
    }
    mesh_app_publish_ui_state(app);
}

static void on_check_update(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    const int result = mesh_updater_check(&app->updater, now);
    if (result == 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CHECKING_UPDATES));
    } else if (result == -ENOTSUP) {
        inkwell_str_copy(toast, sizeof toast,
                         app->updater.message[0] != '\0'
                             ? app->updater.message
                             : inkcell_str(MESH_STR_TOAST_UPDATES_UNAVAILABLE));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_ALREADY_CHECKING));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_UPDATE_CHECK_FAILED, result);
        inkwell_log_warn("ui", "Update check could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * Maps. What each press did is the section's own status row (the module's `message`), so these
 * say something only when the press did nothing: a toast for a refusal, the row for an outcome.
 */
static void maps_refused(struct mesh_app *app, int result) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_MAPS_BUSY));
    } else if (result == -ENOSPC) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_MAPS_FULL,
                           (unsigned)MESH_MAP_PACKS_DRAWN_MAX);
    } else if (result == -ENOTSUP) {
        /* The module's own reason when it has one - no TLS, or MESHCLIENT_MAP_PACK choosing
           the map - rather than a guess at which it was. */
        inkwell_str_copy(toast, sizeof toast,
                         app->map_packs.message[0] != '\0'
                             ? app->map_packs.message
                             : inkcell_str(MESH_STR_MAP_PACKS_NO_TLS));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_MAPS_FAILED, strerror(-result));
    }
    inkwell_log_warn("maps", "Press refused: %s", strerror(-result));
    mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(), toast);
}

static void on_maps_refresh(struct mesh_app *app, const struct mesh_ui_action *action) {
    (void)action;
    const int result = mesh_map_packs_refresh(&app->map_packs, inkwell_time_monotonic_ms());
    if (result < 0) {
        maps_refused(app, result);
    }
}

static void on_maps_download(struct mesh_app *app, const struct mesh_ui_action *action) {
    const int result =
        mesh_map_packs_download(&app->map_packs, action->identifier, inkwell_time_monotonic_ms());
    if (result < 0) {
        maps_refused(app, result);
    }
}

static void on_maps_cancel(struct mesh_app *app, const struct mesh_ui_action *action) {
    (void)action;
    mesh_map_packs_cancel(&app->map_packs);
}

static void on_maps_delete(struct mesh_app *app, const struct mesh_ui_action *action) {
    const int result = mesh_map_packs_delete(&app->map_packs, action->identifier);
    if (result < 0) {
        maps_refused(app, result);
    }
}

static void on_backup_compare(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_backup_compare(app, action->dest, action->number);
}

static void on_backup_delete(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_backup_delete(app, action->dest, action->number);
}

static void on_backup_restore(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_backup_restore(app, action->dest, action->number);
}

static void on_backup_restore_identity(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_backup_restore_identity(app, action->dest, action->number, action->channel != 0U,
                                     action->reply_id);
}

static void on_backup_restore_option(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_backup_restore_option(app, action->number);
}

static void on_profile_draft(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_draft(app, action->dest, action->number);
}

static void on_profile_draft_toggle(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_draft_toggle(app, action->number);
}

static void on_profile_make(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_make(app, action->text);
}

static void on_profile_compare(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_compare(app, action->number);
}

static void on_profile_apply(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_apply(app, action->number, action->dest);
}

static void on_profile_export(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_export(app, action->number);
}

static void on_profile_delete(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_delete(app, action->number);
}

static void on_profile_import(struct mesh_app *app, const struct mesh_ui_action *action) {
    mesh_app_profile_import(app, action->identifier);
}

static void on_profile_rescan(struct mesh_app *app, const struct mesh_ui_action *action) {
    (void)action;
    mesh_app_profile_rescan(app);
}

static void on_backup_restore_stop(struct mesh_app *app, const struct mesh_ui_action *action) {
    (void)action;
    mesh_app_backup_restore_stop(app);
}

static void on_cycle_firmware_channel(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    const enum mesh_firmware_channel next = (enum mesh_firmware_channel)(
        ((unsigned)app->firmware.channel + 1U) % (unsigned)MESH_FIRMWARE_CHANNEL_COUNT);
    if (!mesh_firmware_set_channel(&app->firmware, next)) {
        /* Refused, which here only ever means a check is in flight. */
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_ALREADY_CHECKING));
        return;
    }
    app->ui_preferences.firmware_channel = (uint8_t)app->firmware.channel;
    app->ui_preferences_dirty = true;
    inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_CHANNEL,
                       mesh_firmware_channel_name(app->firmware.channel));
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_check_radio_firmware(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    /* What the radio said about itself is the whole input: the model number decides which
       board this is and the version decides whether the newest release is news. Both may
       be absent, and a check on either still reports what upstream has published - see
       mesh_firmware_check().
       The link's copy, because the image this leads to is written to the radio on the end of
       the link. While the Settings tab is administering another node it is *that* node's model
       in `metadata`, and checking against it would offer an image for a board nobody here is
       holding. */
    const meshtastic_DeviceMetadata *const metadata =
        mesh_radio_settings_link_metadata(mesh_session_settings(&app->session));
    /* A MeshCore radio says the same two things in DEVICE_INFO, in words: its board's name
       and its version. The build it runs is the one for the bus it answers on. */
    /* A Tern node says which board its firmware is built for in INFO, and the region its image
       is built for in SELF; its release is SemVer. */
    const int result =
        app->tern_bound ? mesh_firmware_check_tern(&app->firmware, app->tern.board,
                                                   app->tern.has_self ? app->tern.self.region : "",
                                                   app->tern.release, now)
        : app->meshcore_bound
            ? mesh_firmware_check_meshcore(
                  &app->firmware, app->meshcore.has_device ? app->meshcore.device.model : "",
                  app->meshcore.has_device ? app->meshcore.device.version : "",
                  mesh_app_firmware_bus() == MESH_FIRMWARE_PATH_USB, now)
            : mesh_firmware_check(&app->firmware,
                                  metadata != NULL ? (uint32_t)metadata->hw_model : 0U,
                                  metadata != NULL ? metadata->firmware_version : "", now);
    if (result == 0) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_CHECKING_FIRMWARE));
    } else if (result == -ENOTSUP) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_UPDATES_UNAVAILABLE));
    } else if (result == -EBUSY) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_ALREADY_CHECKING));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_UPDATE_CHECK_FAILED, result);
        inkwell_log_warn("ui", "Firmware check could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * What the other firmware has for this board: MeshCore's USB companion for a radio on
 * Meshtastic, Meshtastic's newest for one on MeshCore. The board is the one the last check
 * named - a switch is asked of a board already identified, through the twin table - and the
 * radio is described as a check describes it, so the answer is held to it the same way.
 */
static void firmware_check_toast(struct mesh_app *app, int result, uint64_t now);

static void on_check_firmware_switch(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;
    /* A silent radio's board, chosen: the other firmware's answer for the same board. Nothing
       runs on it to switch from, so the press only turns which of the two is on offer. */
    if (app->firmware.blank) {
        char chosen[MESH_FIRMWARE_TARGET_MAX];
        inkwell_str_copy(chosen, sizeof chosen, app->firmware.blank_board);
        if (chosen[0] == '\0' || mesh_firmware_busy(&app->firmware)) {
            mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
            return;
        }
        firmware_check_toast(app,
                             app->firmware.source == MESH_FIRMWARE_SOURCE_MESHCORE
                                 ? mesh_firmware_check_blank_meshtastic(&app->firmware, chosen, now)
                                 : mesh_firmware_check_blank(&app->firmware, chosen, now),
                             now);
        return;
    }
    const struct mesh_firmware_board *const board = mesh_firmware_board(&app->firmware);
    if (board == NULL || app->firmware.switching) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
        return;
    }
    /* Copied out: the check forgets the answer `board` points into before it reads it. */
    char named[MESH_FIRMWARE_TARGET_MAX];
    inkwell_str_copy(named, sizeof named, app->meshcore_bound ? board->name : board->target);
    const meshtastic_DeviceMetadata *const metadata =
        mesh_radio_settings_link_metadata(mesh_session_settings(&app->session));
    const int result =
        app->meshcore_bound
            ? mesh_firmware_check_switch_to_meshtastic(
                  &app->firmware, app->meshcore.has_device ? app->meshcore.device.model : "",
                  app->meshcore.has_device ? app->meshcore.device.version : "",
                  mesh_app_firmware_bus() == MESH_FIRMWARE_PATH_USB, named, now)
            : mesh_firmware_check_switch_to_meshcore(
                  &app->firmware, metadata != NULL ? (uint32_t)metadata->hw_model : 0U,
                  metadata != NULL ? metadata->firmware_version : "", named, now);
    if (result == 0) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_CHECKING_FIRMWARE));
    } else if (result == -ENOTSUP) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_UPDATES_UNAVAILABLE));
    } else if (result == -EBUSY) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_ALREADY_CHECKING));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_UPDATE_CHECK_FAILED, result);
        inkwell_log_warn("ui", "Firmware switch check could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/* The toast a check's start earns, shared by the three that a silent radio's rows start. */
static void firmware_check_toast(struct mesh_app *app, int result, uint64_t now) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    if (result == 0) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_CHECKING_FIRMWARE));
    } else if (result == -ENOTSUP) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_UPDATES_UNAVAILABLE));
    } else if (result == -EBUSY) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_ALREADY_CHECKING));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_UPDATE_CHECK_FAILED, result);
        inkwell_log_warn("ui", "Firmware check could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * The boards a radio that answers nothing on a cable could be. The port is settled here and
 * held to for the rest of the flow - the list, the answer and the install are all about it -
 * and it stays passed over by auto-connect while they are.
 */
static void on_list_firmware_boards(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;
    const struct inkwell_serial_port_info *const port = mesh_app_firmware_silent_port(app);
    if (port == NULL) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_FW_NO_RADIO));
        return;
    }
    const int result = mesh_firmware_list_blank(&app->firmware, now);
    if (result == 0) {
        inkwell_str_copy(app->firmware_blank_port, sizeof app->firmware_blank_port,
                         port->id[0] != '\0' ? port->id : port->path);
        mesh_app_probe_hold(app, app->firmware_blank_port, now + MESH_APP_PROBE_MUTE_MS);
        inkwell_log_info("ui", "Listing boards for the silent radio on %s", port->path);
        /* A radio up over the air is put down: the answer is now this port's, and what comes
           up on it once it is written is the link to have. Auto-connect waits on the answer. */
        struct mesh_transport *const transport = mesh_app_active_transport();
        if (transport == mesh_ble_transport()) {
            (void)mesh_ble_transport_disconnect(transport);
        } else if (transport == mesh_tcp_transport()) {
            (void)mesh_tcp_transport_disconnect(transport);
        }
    }
    firmware_check_toast(app, result, now);
}

/* A MeshCore radio on its cable, asked for the Bluetooth build of what it runs. */
static void on_check_firmware_bluetooth(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;
    if (!app->meshcore_bound || !app->meshcore.has_device || !app->meshcore.has_self ||
        mesh_app_firmware_bus() != MESH_FIRMWARE_PATH_USB) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_FW_NO_RADIO));
        return;
    }
    firmware_check_toast(app,
                         mesh_firmware_check_meshcore_bluetooth(&app->firmware,
                                                                app->meshcore.device.model,
                                                                app->meshcore.device.version, now),
                         now);
}

/* One of them picked, by name - which has to be one the list offered. */
static void on_pick_firmware_board(struct mesh_app *app, const struct mesh_ui_action *action) {
    const uint64_t now = inkwell_time_monotonic_ms();
    const struct mesh_firmware *const firmware = &app->firmware;
    bool listed = false;
    for (uint8_t i = 0; firmware->blank && firmware->state == MESH_FIRMWARE_CHOOSING &&
                        i < firmware->choices.count && !listed;
         ++i) {
        listed = strcmp(firmware->choices.names[i], action->identifier) == 0;
    }
    if (!listed) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
        return;
    }
    firmware_check_toast(app, mesh_firmware_check_blank(&app->firmware, action->identifier, now),
                         now);
}

static void on_install_update(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();
    (void)action;

    const int result = mesh_updater_install(&app->updater, now);
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_DOWNLOADING, app->updater.latest);
        inkwell_log_info("ui", "Installing update %s from the About screen", app->updater.latest);
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_ALREADY_WORKING));
    } else if (result == -EINVAL) {
        /* Nothing to install: the check has not run, or found nothing newer. */
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
    } else if (result == -ENOTSUP) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_UPDATES_UNAVAILABLE));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_UPDATE_FAILED, result);
        inkwell_log_warn("ui", "Update install could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * Going back to a radio already in its loader, which is the press the banner promises. True
 * when the press was spent on it, so the install below knows to stand down.
 *
 * It is answered before everything the install does because none of it applies: there is no
 * link, so no bus and no board to identify, and the check's answer was dropped when the radio
 * stopped answering. What stands in for all of it is the job's own memory of what it was doing
 * - and the hooks lose their two radio-facing halves, because a loader is not a radio: nothing
 * is armed (firmware_ota.c takes a NULL arm as "already in there") and nothing is waited for (a
 * NULL radio_ready is "go now").
 */
static bool firmware_resume_install(struct mesh_app *app, uint64_t now, bool switch_agreed,
                                    bool bluetooth_agreed) {
    if (!mesh_firmware_update_can_resume(&app->firmware_update)) {
        return false;
    }
    /* The sheet agreed to has to be the one for what the retry writes: a whole flash only
       under the switch sheet, the Bluetooth build only under its own, and an update only under
       an update's. */
    if (app->firmware_update.release.wipe != switch_agreed ||
        app->firmware_update.release.other_build != bluetooth_agreed) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
        inkwell_log_warn("ui", "Refusing a firmware resume: the sheet and the job disagree "
                               "about whether this is a switch");
        return true;
    }
    char toast[MESH_UI_NAV_TOAST_MAX];
    const struct mesh_firmware_board board = app->firmware_update.board;
    const struct mesh_firmware_release release = app->firmware_update.release;
    char where[sizeof app->firmware_update.where];
    inkwell_str_copy(where, sizeof where, app->firmware_update.where);
    const struct mesh_firmware_update_hooks resume = {
        .release_link = mesh_app_firmware_release_link,
        .request_interval = mesh_app_firmware_interval,
        .userdata = app,
    };
    const int resumed = mesh_firmware_update_start(&app->firmware_update, &board, &release,
                                                   app->firmware_update.path, where, &resume,
                                                   mesh_app_firmware_update_done, app);
    if (resumed == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_INSTALLING_FIRMWARE,
                           release.version);
        inkwell_log_info("ui", "Resuming the firmware install: %s is in its OTA loader",
                         where[0] != '\0' ? where : board.target);
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_FAILED,
                           mesh_firmware_update_error_name(app->firmware_update.error));
        inkwell_log_warn("ui", "Firmware install could not resume: %d", resumed);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
    return true;
}

/*
 * The install for a silent radio: the board somebody chose, down the port the list was for.
 *
 * Nothing about it is the link's. There is no radio to arm or to wait for - the ROM is reached
 * through the bridge's control lines whatever the flash holds - so the hooks are the recovery's,
 * and the port must still be the one the answer was about and still be saying nothing. Which
 * chip it has is the image's header against the ROM's answer, refused before any erase.
 */
static void firmware_install_blank(struct mesh_app *app, const struct mesh_firmware_board *board,
                                   uint64_t now) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const struct inkwell_serial_port_info *const port = mesh_app_firmware_silent_port(app);
    if (port == NULL || board->path != MESH_FIRMWARE_PATH_USB) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_FW_NO_RADIO));
        return;
    }
    app->firmware_switch_hw_model = 0U;
    app->firmware_switch_model[0] = '\0';
    const struct mesh_firmware_update_hooks hooks = {
        .release_link = mesh_app_firmware_release_link,
        .userdata = app,
    };
    const int result = mesh_firmware_update_start(
        &app->firmware_update, board, &app->firmware.release, MESH_FIRMWARE_PATH_USB,
        app->firmware_blank_port, &hooks, mesh_app_firmware_update_done, app);
    if (result == 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_INSTALLING_FIRMWARE,
                           app->firmware.release.version);
        inkwell_log_info("ui", "Installing %s %s for \"%s\" on the silent radio at %s",
                         board->meshcore ? "MeshCore" : "Meshtastic", app->firmware.release.version,
                         app->firmware.blank_board, port->path);
    } else if (result == -EBUSY) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_ALREADY_WORKING));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_FAILED,
                           mesh_firmware_update_error_name(app->firmware_update.error));
        inkwell_log_warn("ui", "Radio firmware install could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_install_radio_firmware(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    if (firmware_resume_install(app, now, action->number == 2U, action->number == 3U)) {
        return;
    }
    /*
     * The board the check identified, never one of several candidates: mesh_firmware_board()
     * answers NULL when the model is claimed by more than one target, and flashing the wrong
     * variant of the right board is the failure this feature must not have.
     */
    const struct mesh_firmware_board *const board = mesh_firmware_board(&app->firmware);
    if (board == NULL || app->firmware.state != MESH_FIRMWARE_AVAILABLE) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
        return;
    }
    /* While the radio is still on the link to be read: a switch erases the whole flash, and
       even an update is a write nobody can take back. A refusal below costs a spare copy. */
    mesh_app_backup_before(app, MESH_RADIO_BACKUP_BEFORE_FIRMWARE);
    /*
     * The bus the sheet named, against the bus this would actually use.
     *
     * `number` is what the user agreed to and the other two are what is true now, and the
     * whole reason the sheet carries a bus at all is that the two warnings are different
     * sentences: one is a cable that has to stay in and the other is a radio leaving the
     * mesh. A link that changed between the question and the answer - a cable pulled while
     * the sheet was up, an auto-connect landing on the other transport - would otherwise
     * have somebody agree to the mild warning and get the severe one. Refused rather than
     * re-asked: the row is still there, and it will be offering the right sheet.
     */
    const enum mesh_firmware_path agreed = action->number == 1U   ? MESH_FIRMWARE_PATH_BLE
                                           : action->number == 4U ? MESH_FIRMWARE_PATH_LINK
                                                                  : MESH_FIRMWARE_PATH_USB;
    /* And the sheet for a switch - the one that says everything on the radio goes - against
       whether the answer is one: an update agreed to must never write the whole flash, nor a
       switch go ahead on the milder sheet. */
    const bool switch_agreed = action->number == 2U;
    /* And the Bluetooth build's sheet - the cable stops answering - against that answer. */
    const bool bluetooth_agreed = action->number == 3U;
    if (switch_agreed != app->firmware.switching || app->firmware.release.wipe != switch_agreed ||
        bluetooth_agreed != app->firmware.other_build) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
        inkwell_log_warn("ui", "Refusing a firmware install: the sheet and the answer disagree "
                               "about whether this is a switch");
        return;
    }
    if (app->firmware.blank) {
        firmware_install_blank(app, board, now);
        return;
    }
    /* Over the link the bus is whichever one the link is on, so only the board is asked. */
    if (!mesh_firmware_board_takes(board, agreed) ||
        (agreed != MESH_FIRMWARE_PATH_LINK && app->firmware.bus != agreed)) {
        mesh_ui_store_set_toast(&app->ui_store, now, inkcell_str(MESH_STR_TOAST_CHECK_FIRST));
        inkwell_log_warn("ui",
                         "Refusing a firmware install: the sheet said %s and the radio is "
                         "on %s",
                         agreed == MESH_FIRMWARE_PATH_BLE    ? "BLE"
                         : agreed == MESH_FIRMWARE_PATH_LINK ? "the link"
                                                             : "USB",
                         app->firmware.bus == MESH_FIRMWARE_PATH_BLE ? "BLE" : "USB");
        return;
    }
    /*
     * Where the radio is, in whichever terms its own bus uses - a serial port id, or a BLE
     * address. It is what the handover watches for the radio coming back on, and on the USB
     * path it is also what stops a write following a board that moved to another port.
     *
     * Read now rather than when the handover starts, because the download takes the link
     * down: by the time the image has landed there is nothing to ask.
     */
    const char *where = agreed == MESH_FIRMWARE_PATH_LINK ? "" : mesh_app_connected_identifier();
    if (agreed == MESH_FIRMWARE_PATH_USB) {
        /*
         * The transport's own id, not the identifier the device row carries. That field is a
         * *label* - the tty when there is one - and the bootloader is looked for on the USB
         * device, so a label makes the handover wait out its timeout and report that no
         * bootloader came. The same correction phase 3's CLI path already carries.
         */
        where = mesh_serial_transport_connected_id(mesh_serial_transport());
    }
    /*
     * Where the radio's own notices have got to, so this install starts from now.
     *
     * Without it, a "Rebooting to BLE OTA" left over from an earlier install - or from
     * another client on the same radio - is the first thing the relay below hands over, and
     * arming believes it and moves on before the radio has heard anything.
     */
    const struct mesh_client_notification *const seen = mesh_session_notification(&app->session);
    app->firmware_notification_seq = seen != NULL ? seen->seq : 0U;
    /* What the radio is before a switch makes it the other firmware's board. */
    app->firmware_switch_hw_model = app->firmware.switching ? app->firmware.hw_model : 0U;
    inkwell_str_copy(app->firmware_switch_model, sizeof app->firmware_switch_model,
                     app->firmware.switching ? app->firmware.model : "");
    const struct mesh_firmware_update_hooks hooks = mesh_app_firmware_hooks(app);
    const int result = mesh_firmware_update_start(
        &app->firmware_update, board, &app->firmware.release, agreed, where != NULL ? where : "",
        &hooks, mesh_app_firmware_update_done, app);
    if (result == 0) {
        /* The name the Bluetooth build advertises under - its prefix and the node's own name -
           for auto-connect to reach for once the cable has gone quiet. */
        app->firmware_ble_handoff[0] = '\0';
        if (bluetooth_agreed && app->meshcore.has_self) {
            snprintf(app->firmware_ble_handoff, sizeof app->firmware_ble_handoff, "%s%s",
                     MESH_BLE_MESHCORE_NAME_PREFIX, app->meshcore.self.name);
            memcpy(app->firmware_ble_handoff_key, app->meshcore.self.public_key,
                   sizeof app->firmware_ble_handoff_key);
            app->firmware_ble_handoff_tried[0] = '\0';
            app->firmware_ble_handoff_bonded[0] = '\0';
            memset(app->firmware_ble_handoff_wrong, 0, sizeof app->firmware_ble_handoff_wrong);
            app->firmware_ble_handoff_pin =
                app->meshcore.has_device ? app->meshcore.device.ble_pin : 0U;
            app->firmware_ble_handoff_pin_used[0] = '\0';
            app->firmware_ble_handoff_until_ms = now + MESH_APP_BLE_HANDOFF_MS;
        }
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_INSTALLING_FIRMWARE,
                           app->firmware.release.version);
        inkwell_log_info("ui", "Installing radio firmware %s on %s", app->firmware.release.version,
                         board->target);
    } else if (result == -EBUSY) {
        inkwell_str_copy(toast, sizeof toast, inkcell_str(MESH_STR_TOAST_ALREADY_WORKING));
    } else {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_FIRMWARE_FAILED,
                           mesh_firmware_update_error_name(app->firmware_update.error));
        inkwell_log_warn("ui", "Radio firmware install could not start: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/* ---- the table ------------------------------------------------------------------------------ */

/*
 * What each press runs, one row per verb.
 *
 * A table for the reason the ones in src/ui/tables/actions.c, status.c and help.c are: what an
 * action does should be readable in one place and checkable against the nav that raises it. The
 * order is the order the verbs are declared in mesh/ui/nav.h, so a new one goes where its
 * enumerator is rather than wherever the last was appended.
 *
 * `needs_ble` is the one condition four of them share - no adapter means nothing to ask - and it
 * is a column rather than the first four lines of each of those arms. Everything else a press
 * needs to be true is its own handler's business, the way a status row states its own condition
 * and nothing else's.
 */
struct app_action_entry {
    enum mesh_ui_action_type type;
    void (*run)(struct mesh_app *app, const struct mesh_ui_action *action);
    bool needs_ble;
};

/*
 * A Meshtastic channel link, joined.
 *
 * The link is parsed here rather than in the nav, against the radio's table *as it stands now*:
 * the sheet the user answered may have been up while a read-back landed, and what gets
 * overwritten is whatever is on the radio at this moment. Parsing twice is the cheap half of
 * that; the nav's parse decided whether to raise the sheet at all.
 */
/* The settings-save bookkeeping an import starts, so the Settings tab says "saving" while its
   writes are in flight and reports the first the radio refuses. */
static void import_save_started(struct mesh_app *app, uint64_t now) {
    const struct mesh_radio_settings *radio = mesh_session_settings(&app->session);
    app->settings_save_pending = true;
    app->settings_writes_acked_seen = radio != NULL ? radio->writes_acked : 0U;
    app->settings_writes_failed_seen = radio != NULL ? radio->writes_failed : 0U;
    app->settings_reboot_generation_seen = app->session.reboot_generation;
    app->settings_save_started_ms = now;
    snprintf(app->settings_save_section, sizeof app->settings_save_section, "%s",
             inkcell_str(MESH_STR_SETTINGS_SECTION_CHANNELS));
}

/* A MeshCore channel link, to a MeshCore radio: one channel, into the first free slot. */
static void import_meshcore_channel(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    struct mesh_meshcore_channel_link link;
    if (!mesh_meshcore_channel_url_decode(action->text, &link)) {
        meshtastic_ChannelSet other;
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(mesh_channel_url_decode(action->text, &other, NULL)
                                                ? MESH_STR_TOAST_CHANNEL_LINK_OTHER
                                                : MESH_STR_TOAST_IMPORT_NOT_A_LINK));
        return;
    }
    uint8_t slot = 0U;
    mesh_app_backup_before(app, MESH_RADIO_BACKUP_BEFORE_WRITE);
    const int result = mesh_meshcore_import_channel(&app->meshcore, link.name, link.secret, &slot);
    if (result > 0) {
        import_save_started(app, now);
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CHANNEL_JOINING, link.name,
                           (unsigned)slot);
    } else if (result == -EEXIST) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_IMPORT_NO_CHANGE));
    } else if (result == -ENOSPC) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CHANNEL_SLOTS_FULL));
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -EBUSY) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_BUSY_RETRY));
    } else {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_IMPORT_FAILED));
        inkwell_log_warn("ui", "Channel import failed: %d", result);
    }
    inkwell_wipe(&link, sizeof link);
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_import_channels(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    if (app->meshcore_bound) {
        import_meshcore_channel(app, action);
        return;
    }
    meshtastic_ChannelSet set;
    bool add = false;
    if (!mesh_channel_url_decode(action->text, &set, &add)) {
        struct mesh_meshcore_channel_link other;
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(mesh_meshcore_channel_url_decode(action->text, &other)
                                                ? MESH_STR_TOAST_CHANNEL_LINK_OTHER
                                                : MESH_STR_TOAST_IMPORT_NOT_A_LINK));
        return;
    }

    mesh_app_backup_before(app, MESH_RADIO_BACKUP_BEFORE_WRITE);
    const int queued = mesh_session_import_channels(&app->session, &set, add);
    if (queued > 0) {
        /*
         * Announced like a section save, because that is what it is: several channel writes and
         * a LoRa config, acked one at a time, with a reboot at the end. Tracking it through the
         * same counters is what makes the Settings tab say "saving" while they are in flight
         * and report the first one that the radio refuses.
         */
        import_save_started(app, now);
        inkcell_str_format_plural(toast, sizeof toast, MESH_STR_TOAST_IMPORT_QUEUED_ONE,
                                  (uint32_t)set.settings_count, (unsigned)set.settings_count);
    } else if (queued == 0) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_IMPORT_NO_CHANGE));
    } else if (queued == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_IMPORT_FAILED));
        inkwell_log_warn("ui", "Channel import failed: %d", queued);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

/*
 * A Meshtastic contact link, added to the radio's NodeDB.
 *
 * on_import_channels()'s shape, and the link is parsed here rather than in the nav for its
 * reason: the nav's parse decided whether to raise the sheet at all, and this one runs against
 * the session as it stands now, which is what will carry the write.
 *
 * The one case worth its own sentence is a link naming this radio - somebody reading our own
 * contact code back in to see what happens, which is the likeliest way to arrive at a refusal
 * here. It is asked before the session is, so that the answer can say which of the two -EINVALs
 * it was: the session refuses our own node and a contact with no key with the same code, and
 * the decoder above has already ruled the second out.
 */
/* A MeshCore contact link, to a MeshCore radio: added by its key, as the MeshCore app would. */
static void import_meshcore_contact(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    struct mesh_meshcore_contact_link link;
    static struct mesh_meshcore_card card;
    const bool plain = mesh_meshcore_contact_url_decode(action->text, &link);
    if (!plain && !mesh_meshcore_card_decode(action->text, &card)) {
        meshtastic_SharedContact other;
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(mesh_contact_url_decode(action->text, &other)
                                                ? MESH_STR_TOAST_CONTACT_LINK_OTHER
                                                : MESH_STR_TOAST_CONTACT_LINK_INVALID));
        return;
    }
    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    if (!mesh_ui_contact_link_name(action->text, name, sizeof name)) {
        name[0] = '\0';
    }
    /* A card is the node's own signed advert and goes to the radio whole, which checks it; a
       plain link is a key and a name this client writes into a contact record. */
    const int result =
        plain ? mesh_meshcore_import_contact(&app->meshcore, link.public_key, link.name, link.type)
              : mesh_meshcore_import_card(&app->meshcore, card.packet, card.len, card.public_key);
    if (result > 0) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONTACT_LINK_QUEUED, name);
        inkwell_log_info("ui", "Asked the radio to add a contact from a link");
    } else if (result == -EEXIST) {
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONTACT_EXISTS, name);
    } else if (result == -EADDRINUSE) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CONTACT_CLASHES));
    } else if (result == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else if (result == -EINVAL) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CONTACT_LINK_IS_SELF));
    } else {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CONTACT_LINK_FAILED));
        inkwell_log_warn("ui", "Contact import failed: %d", result);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static void on_import_contact(struct mesh_app *app, const struct mesh_ui_action *action) {
    char toast[MESH_UI_NAV_TOAST_MAX];
    const uint64_t now = inkwell_time_monotonic_ms();

    if (app->meshcore_bound) {
        import_meshcore_contact(app, action);
        return;
    }
    meshtastic_SharedContact contact;
    if (!mesh_contact_url_decode(action->text, &contact)) {
        struct mesh_meshcore_contact_link other;
        static struct mesh_meshcore_card other_card;
        const bool meshcore = mesh_meshcore_contact_url_decode(action->text, &other) ||
                              mesh_meshcore_card_decode(action->text, &other_card);
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(meshcore ? MESH_STR_TOAST_CONTACT_LINK_OTHER
                                                     : MESH_STR_TOAST_CONTACT_LINK_INVALID));
        return;
    }

    const struct mesh_handshake_status *const status = mesh_session_handshake(&app->session);
    if (status != NULL && status->has_my_info && contact.node_num == status->my_info.my_node_num) {
        mesh_ui_store_set_toast(&app->ui_store, now,
                                inkcell_str(MESH_STR_TOAST_CONTACT_LINK_IS_SELF));
        return;
    }

    char name[MESH_UI_NAV_TARGET_NAME_MAX];
    if (!mesh_ui_contact_link_name(action->text, name, sizeof name)) {
        name[0] = '\0';
    }
    const int queued = mesh_session_import_contact(&app->session, &contact);
    if (queued > 0) {
        /* "Sent", not "added", for the reason on_add_contact() gives: the radio's database may
           be full, and what settles whether the entry landed is this node's next NodeInfo
           rather than the ack for this request. */
        inkcell_str_format(toast, sizeof toast, MESH_STR_TOAST_CONTACT_LINK_QUEUED, name);
        inkwell_log_info("ui", "Added node 0x%08x to the NodeDB from a contact link",
                         (unsigned)contact.node_num);
    } else if (queued == -ENOTCONN) {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_NOT_CONNECTED));
    } else {
        snprintf(toast, sizeof toast, "%s", inkcell_str(MESH_STR_TOAST_CONTACT_LINK_FAILED));
        inkwell_log_warn("ui", "Contact import failed: %d", queued);
    }
    mesh_ui_store_set_toast(&app->ui_store, now, toast);
}

static const struct app_action_entry k_app_actions[] = {
    {MESH_UI_ACTION_CONNECT, on_connect, false},
    {MESH_UI_ACTION_SEND_TEXT, on_send_text, true},
    {MESH_UI_ACTION_RESEND, on_resend, true},
    {MESH_UI_ACTION_REFRESH_SETTINGS, on_refresh_settings, true},
    {MESH_UI_ACTION_SAVE_SETTINGS, on_save_settings, true},
    {MESH_UI_ACTION_RADIO_ACTION, on_radio_action, false},
    {MESH_UI_ACTION_FORGET_NODES, on_forget_nodes, false},
    {MESH_UI_ACTION_RESET_STATS, on_reset_stats, false},
    {MESH_UI_ACTION_TOGGLE_FAVORITE, on_toggle_favorite, false},
    {MESH_UI_ACTION_REQUEST_NODE_INFO, on_request_node_info, false},
    {MESH_UI_ACTION_REQUEST_POSITION, on_request_reading, false},
    {MESH_UI_ACTION_REQUEST_TELEMETRY, on_request_reading, false},
    {MESH_UI_ACTION_LOGIN, on_login, false},
    {MESH_UI_ACTION_REQUEST_STATUS, on_request_status, false},
    {MESH_UI_ACTION_REQUEST_NEIGHBORS, on_request_neighbors, false},
    {MESH_UI_ACTION_RESET_PATH, on_reset_path, false},
    {MESH_UI_ACTION_SHARE_NEARBY, on_share_nearby, false},
    {MESH_UI_ACTION_TOGGLE_IGNORE, on_toggle_ignore, false},
    {MESH_UI_ACTION_TOGGLE_MUTE, on_toggle_mute, false},
    {MESH_UI_ACTION_REMOVE_NODE, on_remove_node, false},
    {MESH_UI_ACTION_DELETE_CONVERSATION, on_delete_conversation, false},
    {MESH_UI_ACTION_DELETE_MESSAGE, on_delete_message, false},
    {MESH_UI_ACTION_MUTE_CONVERSATION, on_mute_conversation, false},
    {MESH_UI_ACTION_TRACEROUTE, on_traceroute, false},
    {MESH_UI_ACTION_SHARE_WAYPOINT, on_share_waypoint, false},
    {MESH_UI_ACTION_FORGET_WAYPOINT, on_forget_waypoint, false},
    {MESH_UI_ACTION_DISCONNECT, on_disconnect, false},
    {MESH_UI_ACTION_FORGET, on_forget, false},
    {MESH_UI_ACTION_SUBMIT_PASSKEY, on_submit_passkey, true},
    {MESH_UI_ACTION_CANCEL_PAIRING, on_cancel_pairing, false},
    {MESH_UI_ACTION_ADD_CONTACT, on_add_contact, false},
    {MESH_UI_ACTION_VERIFY_KEY, on_verify_key, false},
    {MESH_UI_ACTION_VERIFY_NUMBER, on_verify_number, false},
    {MESH_UI_ACTION_VERIFY_ANSWER, on_verify_answer, false},
    {MESH_UI_ACTION_CYCLE_UPDATE_CHANNEL, on_cycle_update_channel, false},
    {MESH_UI_ACTION_CYCLE_LANGUAGE, on_cycle_language, false},
    {MESH_UI_ACTION_CYCLE_THEME, on_cycle_theme, false},
    {MESH_UI_ACTION_CYCLE_TEXT_SIZE, on_cycle_text_size, false},
    {MESH_UI_ACTION_SET_RAIL, on_set_rail, false},
    {MESH_UI_ACTION_SAVE_QUICK_REPLY, on_save_quick_reply, false},
    {MESH_UI_ACTION_TOGGLE_DEV_UPDATES, on_toggle_dev_updates, false},
    {MESH_UI_ACTION_DISCARD_CRASH_REPORT, on_discard_crash_report, false},
    {MESH_UI_ACTION_SEND_CRASH_REPORT, on_send_crash_report, false},
    {MESH_UI_ACTION_CHECK_UPDATE, on_check_update, false},
    {MESH_UI_ACTION_CYCLE_FIRMWARE_CHANNEL, on_cycle_firmware_channel, false},
    {MESH_UI_ACTION_CHECK_RADIO_FIRMWARE, on_check_radio_firmware, false},
    {MESH_UI_ACTION_CHECK_FIRMWARE_SWITCH, on_check_firmware_switch, false},
    {MESH_UI_ACTION_LIST_FIRMWARE_BOARDS, on_list_firmware_boards, false},
    {MESH_UI_ACTION_PICK_FIRMWARE_BOARD, on_pick_firmware_board, false},
    {MESH_UI_ACTION_CHECK_FIRMWARE_BLUETOOTH, on_check_firmware_bluetooth, false},
    {MESH_UI_ACTION_INSTALL_UPDATE, on_install_update, false},
    {MESH_UI_ACTION_INSTALL_RADIO_FIRMWARE, on_install_radio_firmware, false},
    {MESH_UI_ACTION_IMPORT_CHANNELS, on_import_channels, false},
    {MESH_UI_ACTION_IMPORT_CONTACT, on_import_contact, false},
    {MESH_UI_ACTION_SET_ADMIN_TARGET, on_set_admin_target, false},
    {MESH_UI_ACTION_MAPS_REFRESH, on_maps_refresh, false},
    {MESH_UI_ACTION_MAPS_DOWNLOAD, on_maps_download, false},
    {MESH_UI_ACTION_MAPS_CANCEL, on_maps_cancel, false},
    {MESH_UI_ACTION_MAPS_DELETE, on_maps_delete, false},
    {MESH_UI_ACTION_BACKUP_COMPARE, on_backup_compare, false},
    {MESH_UI_ACTION_BACKUP_DELETE, on_backup_delete, false},
    {MESH_UI_ACTION_BACKUP_RESTORE, on_backup_restore, false},
    {MESH_UI_ACTION_BACKUP_RESTORE_OPTION, on_backup_restore_option, false},
    {MESH_UI_ACTION_BACKUP_RESTORE_STOP, on_backup_restore_stop, false},
    {MESH_UI_ACTION_BACKUP_RESTORE_IDENTITY, on_backup_restore_identity, false},
    {MESH_UI_ACTION_PROFILE_DRAFT, on_profile_draft, false},
    {MESH_UI_ACTION_PROFILE_DRAFT_TOGGLE, on_profile_draft_toggle, false},
    {MESH_UI_ACTION_PROFILE_MAKE, on_profile_make, false},
    {MESH_UI_ACTION_PROFILE_COMPARE, on_profile_compare, false},
    {MESH_UI_ACTION_PROFILE_APPLY, on_profile_apply, false},
    {MESH_UI_ACTION_PROFILE_EXPORT, on_profile_export, false},
    {MESH_UI_ACTION_PROFILE_DELETE, on_profile_delete, false},
    {MESH_UI_ACTION_PROFILE_IMPORT, on_profile_import, false},
    {MESH_UI_ACTION_PROFILE_RESCAN, on_profile_rescan, false},
};

/*
 * Every verb but MESH_UI_ACTION_NONE has a row.
 *
 * This is the one thing the table gives up against the switch it replaced. A `case` that was
 * never written is at least a gap somebody scrolling past can see; a missing row is a press
 * that arrives, matches nothing and returns, and the screen simply does not answer. Counted
 * rather than checked verb by verb, which is enough to catch the mistake that actually happens
 * - a row masking another's absence would mean writing the duplicate on purpose.
 */
_Static_assert(sizeof k_app_actions / sizeof k_app_actions[0] == (size_t)MESH_UI_ACTION_COUNT - 1U,
               "every mesh_ui_action_type but NONE needs a row in k_app_actions");

/* NULL for MESH_UI_ACTION_NONE and for anything the nav should never have sent, which is the
   `default: return;` the switch ended with. */
static const struct app_action_entry *app_action_entry_for(enum mesh_ui_action_type type) {
    for (size_t i = 0; i < sizeof k_app_actions / sizeof k_app_actions[0]; ++i) {
        if (k_app_actions[i].type == type) {
            return &k_app_actions[i];
        }
    }
    return NULL;
}

void mesh_app_on_ui_action(void *userdata, const struct mesh_ui_action *action) {
    struct mesh_app *const app = (struct mesh_app *)userdata;
    if (app == NULL || action == NULL) {
        return;
    }
    const struct app_action_entry *const entry = app_action_entry_for(action->type);
    if (entry == NULL) {
        return;
    }
    if (entry->needs_ble && mesh_ble_transport() == NULL) {
        mesh_ui_store_set_toast(&app->ui_store, inkwell_time_monotonic_ms(),
                                inkcell_str(MESH_STR_TOAST_BLE_UNAVAILABLE));
        return;
    }
    entry->run(app, action);
}
