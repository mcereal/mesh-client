#ifndef _GNU_SOURCE /* a build that defines it already (ESP-IDF does) keeps its own */
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "inkwell/base/array.h"
#include "inkwell/base/env.h"
#include "inkwell/base/log.h"
#include "inkwell/base/text.h"
#include "inkwell/base/time.h"
#include "inkwell/base/wipe.h"
#include "inkwell/runtime/loop.h"
#include "inkwell/runtime/timer.h"
#include "inkwell/runtime/wake.h"

#include "mesh/i18n/strings.h"
#include "mesh/transport/ble.h"

#include "mesh/core/config.h"

#include "mesh/transport/ble_gatt.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define MESH_BLE_MAX_OUTBOUND_PACKETS 8U
/*
 * FromRadio reads complete through the event loop. Bound immediately available completions
 * as well (including mocks), so a large NodeDB sync cannot monopolize a callback.
 */
#define MESH_BLE_READS_PER_TURN 4U
/* Transient ReadValue failures are retried with exponential backoff, then the link is dropped. */
#define MESH_BLE_DRAIN_RETRY_BASE_MS 250U
#define MESH_BLE_DRAIN_MAX_FAILURES 5U
/* Device-list refresh from tick() is rate limited; the 5 s timer is the steady-state refresher.
 */
#define MESH_BLE_TICK_REFRESH_MIN_MS 1000U
/* BlueZ's Connect returns as soon as the link is up; the GATT characteristics only appear once
   service discovery finishes, which can take several seconds when nothing is cached. */
#define MESH_BLE_SERVICES_POLL_MS 250U
/* How often Device1.Connected is re-read while linked; a dropped radio is noticed within this. */
#define MESH_BLE_LINK_POLL_MS 2000U
#define MESH_BLE_SERVICES_TIMEOUT_MS 20000U
/* How long to wait for BlueZ to answer Device1.Connect before giving up on the attempt. */
#define MESH_BLE_CONNECT_TIMEOUT_MS 30000U
/* How long a Device1.Pair may run. The clock is stopped while the agent is waiting on the user,
   so this bounds BlueZ's own work rather than how long someone takes to type six digits. */
#define MESH_BLE_PAIR_TIMEOUT_MS 45000U
/* How often the BlueZ bring-up is retried while the transport is not ready, and how often a
   ready transport re-checks that bluetoothd is still on the bus. */
#define MESH_BLE_BLUEZ_POLL_MS 2000U
/* How long a teardown keeps the scan down for. Long enough to cover the auto-connect retry that
   follows almost every drop (MESH_APP_AUTOCONNECT_RETRY_MS, plus the turn it is noticed on), and
   short enough that a link nobody is coming back to still lists devices promptly. */
#define MESH_BLE_SCAN_RESUME_GRACE_MS 3000U

enum mesh_ble_state {
    MESH_BLE_STATE_DISABLED = 0,
    MESH_BLE_STATE_IDLE,
    MESH_BLE_STATE_WAITING_FOR_BLUEZ,
    MESH_BLE_STATE_WAITING_FOR_ADAPTER,
    MESH_BLE_STATE_READY,
};

enum mesh_ble_link_state {
    MESH_BLE_LINK_DISCONNECTED = 0,
    /* Bonding with BlueZ before the link is even attempted. A node in PIN mode has to get
       through this before any of its characteristics will answer. */
    MESH_BLE_LINK_PAIRING,
    MESH_BLE_LINK_CONNECTING,
    MESH_BLE_LINK_CONNECTED,
};

/* One ToRadio protobuf. Meshtastic BLE has no stream framing: one packet per GATT write. */
struct mesh_ble_outbound_packet {
    size_t length;
    uint32_t packet_id; /* message log id to fail if this never reaches the radio; 0 = none */
    uint8_t data[MESH_BLE_MAX_PACKET_SIZE];
};

/* One remembered roster entry: what mesh_ble_reload_devices() treats as news about a device.
   The address and name are sized to match inkwell_ble_device's, since they are copies of
   those fields and a shorter buffer here would compare a truncation against a full string. */
struct mesh_ble_logged_device {
    char address[INKWELL_BLE_ADDRESS_MAX];
    char name[INKWELL_BLE_NAME_MAX];
    bool paired;
    bool in_range;
};

/*
 * How long a radio a running scan has stopped hearing keeps the reading it was last heard at.
 *
 * An advertisement every second or so is not one every reload, and a scan that has just resumed
 * after a link has heard nobody at all: without this every row read "not in range" for the first
 * several seconds after each disconnect, the radio in your hand included.
 */
#define MESH_BLE_HEARD_WINDOW_MS 15000U

/*
 * How long a connect waits for the kernel to let go of the link before it.
 *
 * Linux 4.9 on the Brick can miss a disconnect: switching radios within a second or two left the
 * old link in BT_DISCONN with bluetoothd already calling it gone, the next link reused its handle
 * (dmesg: a duplicate hci0:0), and every connect to the old radio failed "already in progress"
 * until the controller was reset. A clean release takes well under a second, so a connect waits
 * for it - and one still not released after this long is stranded, which only a reset ends.
 */
#define MESH_BLE_RELEASE_WAIT_MS 5000U
/* And the breath a controller gets after a reset before a Connect is put to it. */
#define MESH_BLE_RESET_SETTLE_MS 1000U

/* How long a StartDiscovery gets to land before the adapter's own state is held against it. */
#define MESH_BLE_DISCOVERY_SETTLE_MS 5000U

struct mesh_ble_transport_state {
    enum mesh_ble_state state;
    bool client_initialised;
    bool discovery_active; /* asked for; the adapter's own word is inkwell_ble_discovering() */
    uint64_t discovery_requested_ms;      /* when discovery_active last changed */
    uint64_t discovery_settle_ms;         /* MESH_BLE_DISCOVERY_SETTLE_MS, or the knob */
    unsigned discovery_restarts;          /* in a row, each waiting twice as long as the last */
    char adapter[INKWELL_BLE_HANDLE_MAX]; /* for the log: what the stack called it */
    struct inkwell_ble_central central;
    struct inkwell_ble_device devices[16];
    /* The profile each of `devices` was found advertising: which protocol that radio speaks. */
    const struct mesh_ble_profile *device_profiles[16];
    size_t device_count;
    /* What the log was last told, so a restated roster is not restated again. Only the fields
       mesh_ble_reload_devices() counts as a change, which is why it is not a second
       inkwell_ble_device: the reading that drifts is exactly what is left out. */
    struct mesh_ble_logged_device logged[16];
    size_t logged_count;
    /* What running scans have heard, and when: the readings a held scan leaves behind are all
       gone, and a scan that has just resumed has not heard anybody yet, so these are what
       mesh_ble_transport_last_heard() answers from in both. */
    struct {
        char address[INKWELL_BLE_ADDRESS_MAX];
        int16_t rssi;
        uint64_t heard_ms;
    } scanned[16];
    size_t scanned_count;
    bool scanned_ever;
    int refresh_timer_fd;
    struct inkwell_wake drain_wake; /* continue a FromRadio drain on the next loop turn */
    uint64_t last_refresh_ms;
    struct inkwell_loop *loop;
    enum mesh_ble_link_state link_state;
    char connected_address[INKWELL_BLE_ADDRESS_MAX];
    /* The node a connect is under way to (or up on). connected_address is only published once
       the link is usable; this is the address every call to the stack names meanwhile. */
    char link_address[INKWELL_BLE_ADDRESS_MAX];
    bool notifications_enabled;
    uint64_t connect_started_ms;    /* Device1.Connect returned; link_state is CONNECTING */
    uint64_t next_services_poll_ms; /* earliest next ServicesResolved poll */
    bool services_wait_logged;
    bool connect_pending; /* Device1.Connect sent, reply not yet seen */
    /* CONNECTING, but Connect not sent yet: waiting on the kernel to release the link before
       (released_address) or on a controller reset to settle. See MESH_BLE_RELEASE_WAIT_MS. */
    bool connect_waiting;
    char released_address[INKWELL_BLE_ADDRESS_MAX]; /* the last link to end, until it is gone */
    uint64_t released_at_ms;
    uint64_t connect_not_before_ms; /* after a controller reset */
    uint64_t release_wait_ms;       /* MESH_BLE_RELEASE_WAIT_MS, or the knob */
    /* The characteristics are found and FromNum's subscribe is waiting on the stack - which on
       a node whose bond went stale can be a pairing, and on macOS the user answering a dialog. */
    bool subscribe_pending;
    /* In-flight pairing: which node, and whether a connect should follow it (the Devices tab
       asks for one press, so an unpaired node pairs and then connects). */
    char pairing_address[INKWELL_BLE_ADDRESS_MAX];
    bool pair_then_connect;
    /* Whether a human is watching: an attended pairing may ask for a PIN, an unattended one
       (auto-connect reaching an unpaired node) must answer or refuse on its own. */
    bool pair_attended;
    /* Set when we refused a PIN request ourselves, so the failure that follows is reported as
       "needs a human" rather than as a wrong PIN. */
    bool pair_refused_pin;
    /* Set once the user's digits have gone to BlueZ: only then is a refused bond a wrong PIN. */
    bool pair_sent_pin;
    /* A node that asked an unattended bond for a PIN. Auto-connect stops trying to bond it -
       it can only ever fail, and each attempt is a failed pairing at the node - until the user
       connects to it from the Devices tab. */
    char pair_needs_pin_address[INKWELL_BLE_ADDRESS_MAX];
    uint64_t pair_started_ms;
    uint64_t next_link_poll_ms;    /* earliest next Device1.Connected check while CONNECTED */
    uint64_t next_bluez_poll_ms;   /* earliest next bring-up retry, or bluetoothd health check */
    uint64_t scan_resume_at_ms;    /* earliest a teardown lets the scan back on (sync_discovery) */
    uint64_t scan_resume_grace_ms; /* how long that hold lasts; 0 disables it */
    /* Why the transport is parked, so a retry every couple of seconds logs a change of reason
       rather than the same line forever. */
    char waiting_reason[256];
    bool drain_again;           /* a notification raced an in-flight read */
    bool drain_pending;         /* more FromRadio packets may be waiting */
    uint64_t drain_retry_at_ms; /* earliest time to run the pending drain (0 = now) */
    unsigned drain_failures;    /* consecutive ReadValue failures */
    /* The GATT contract the live link was brought up under - the protocol's, taken on connect -
       and the handles it found for it. */
    const struct mesh_ble_profile *profile;
    struct mesh_ble_chars chars;
    size_t frames_received;
    size_t bytes_received;
    struct mesh_ble_outbound_packet write_queue[MESH_BLE_MAX_OUTBOUND_PACKETS];
    size_t write_queue_head;
    size_t write_queue_len;
    /* The conversation itself. The link attaches to it while connected and feeds it every
       packet it reads. `protocol` is what the code uses; `own_session` is the Meshtastic session
       it falls back to when nothing was handed in (tests, --list-devices). */
    struct mesh_session own_session;
    struct mesh_protocol protocol;
    /* Why the last connect attempt failed, in words, waiting to be shown once. A connect that
       returned 0 can still fail several seconds later from tick(), so the errno the caller saw
       cannot explain it. */
    char last_error[MESH_TRANSPORT_ERROR_MAX];
};

/* Records a failure for the UI to pick up. First one wins until it is read, so the message the
   user sees is the thing that actually went wrong rather than whatever cleanup reported last. */
/* The transports' one user-facing surface: take_error() hands this straight to a toast. The
   parameter is a catalog id rather than a format string, which is what stops an English
   sentence being written here by accident - a literal will not compile. */
static void mesh_ble_set_error(struct mesh_ble_transport_state *state, inkcell_str_id text, ...) {
    if (state == NULL || state->last_error[0] != '\0') {
        return;
    }
    va_list args;
    va_start(args, text);
    (void)inkcell_str_vformat(state->last_error, sizeof state->last_error, text, args);
    va_end(args);
}

/* A short label for a node: the last four hex digits are what the Meshtastic apps show and what
   is printed on the case, so "6DDA" beats the full MAC in a 64-column toast. */
static const char *mesh_ble_short_label(const char *address) {
    if (address == NULL || address[0] == '\0') {
        return inkcell_str(MESH_STR_PAIRING_NODE_FALLBACK);
    }
    const size_t len = strlen(address);
    /* "FB:17:7C:37:6D:DA" -> "6D:DA"; anything shorter is used as-is. */
    return (len > 5U) ? address + (len - 5U) : address;
}

/* Plain English for the errnos inkwell's BLE central maps a stack's errors onto. */
static const char *mesh_ble_connect_failure_text(int err) {
    switch (err) {
    case -EACCES:
        return inkcell_str(MESH_STR_LINK_FAIL_NEEDS_PAIRING);
    case -ETIMEDOUT:
        return inkcell_str(MESH_STR_LINK_FAIL_NO_ANSWER);
    case -EBUSY:
    case -EALREADY:
        return inkcell_str(MESH_STR_LINK_FAIL_BUSY);
    case -ENOENT:
        return inkcell_str(MESH_STR_LINK_FAIL_NOT_IN_RANGE);
    case -ENOTCONN:
        return inkcell_str(MESH_STR_LINK_FAIL_BT_NOT_READY);
    default:
        return inkcell_str(MESH_STR_LINK_FAIL_GENERIC);
    }
}

static const char *mesh_ble_state_to_string(enum mesh_ble_state state) {
    switch (state) {
    case MESH_BLE_STATE_DISABLED:
        return inkcell_str(MESH_STR_TRANSPORT_DISABLED);
    case MESH_BLE_STATE_IDLE:
        return inkcell_str(MESH_STR_TRANSPORT_INACTIVE);
    case MESH_BLE_STATE_WAITING_FOR_BLUEZ:
        return inkcell_str(MESH_STR_TRANSPORT_WAITING_BLUEZ);
    case MESH_BLE_STATE_WAITING_FOR_ADAPTER:
        return inkcell_str(MESH_STR_TRANSPORT_WAITING_ADAPTER);
    case MESH_BLE_STATE_READY:
        return inkcell_str(MESH_STR_TRANSPORT_RUNNING);
    }
    return inkcell_str(MESH_STR_TRANSPORT_UNKNOWN);
}

static size_t mesh_ble_refresh_devices_internal(struct mesh_transport *transport);
static void mesh_ble_refresh_devices_periodic(struct mesh_transport *transport);
static size_t mesh_ble_reload_devices(struct mesh_ble_transport_state *state);
static void mesh_ble_clear_write_queue(struct mesh_ble_transport_state *state);
static int mesh_ble_queue_packet(struct mesh_ble_transport_state *state, const uint8_t *packet,
                                 size_t len, uint32_t packet_id);
static int mesh_ble_session_send(void *ctx, const uint8_t *packet, size_t len, uint32_t packet_id);
static int mesh_ble_flush_write_queue(struct mesh_ble_transport_state *state);
static void mesh_ble_drain_from_radio(struct mesh_ble_transport_state *state);
static void mesh_ble_schedule_drain(struct mesh_ble_transport_state *state, uint64_t delay_ms);
static void mesh_ble_reset_link(struct mesh_ble_transport_state *state, const char *reason);
static void mesh_ble_notification_handler(const uint8_t *data, size_t len, void *userdata);
static void mesh_ble_poll_connecting(struct mesh_ble_transport_state *state);
static void mesh_ble_poll_pairing(struct mesh_ble_transport_state *state);
static int mesh_ble_begin_pair(struct mesh_ble_transport_state *state, const char *address,
                               bool then_connect, bool attended);
static void mesh_ble_service_agent(struct mesh_ble_transport_state *state);
static int mesh_ble_complete_connect(struct mesh_ble_transport_state *state);
static int mesh_ble_send_connect(struct mesh_ble_transport_state *state);
static int mesh_ble_do_connect(struct mesh_ble_transport_state *state, const char *address,
                               bool allow_pair);
static void mesh_ble_bring_up(struct mesh_transport *transport);
static void mesh_ble_demote(struct mesh_ble_transport_state *state);
static void mesh_ble_sync_discovery(struct mesh_ble_transport_state *state);

static void mesh_ble_requests_ready(void *userdata) {
    struct mesh_ble_transport_state *state = userdata;
    if (state->drain_wake.fd >= 0) {
        const int signalled = inkwell_wake_signal(&state->drain_wake);
        if (signalled < 0) {
            inkwell_log_warn("ble", "request wake write failed: %s", strerror(-signalled));
        }
    }
}

static void mesh_ble_read_ready(void *userdata) {
    struct mesh_ble_transport_state *state = userdata;
    if (state->link_state == MESH_BLE_LINK_CONNECTED) {
        mesh_ble_schedule_drain(state, 0U);
    }
}

static void mesh_ble_tick(struct mesh_transport *transport) {
    if (transport == NULL) {
        return;
    }

    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    uint64_t now = inkwell_time_monotonic_ms();
    if (state != NULL && state->client_initialised) {
        inkwell_ble_process(&state->central);
        /* bluetoothd is not a given. It can arrive after we did - the first launch after the
           Brick wakes from sleep routinely beats it onto the bus - and it can leave under a
           running link when Bluetooth is toggled in NextUI. Neither shows up at startup, so
           both are watched for here. */
        if (now >= state->next_bluez_poll_ms) {
            state->next_bluez_poll_ms = now + MESH_BLE_BLUEZ_POLL_MS;
            if (state->state == MESH_BLE_STATE_READY) {
                /* Gone (-ENODEV), or - on a Mac - Bluetooth access revoked in System Settings
                   under a running client (-EACCES). Either way the adapter, the device list and
                   the link belonged to a stack we can no longer talk to, and bring_up() is what
                   notices it coming back. */
                const int ready = inkwell_ble_check_ready(&state->central);
                if (ready == -ENODEV || ready == -EACCES) {
                    mesh_ble_demote(state);
                }
            } else {
                mesh_ble_bring_up(transport);
            }
        }
        /* Before any link work: a question from the pairing agent that nothing is waiting on
           has to be refused rather than left to expire on BlueZ's own timeout. */
        mesh_ble_service_agent(state);
        (void)mesh_ble_flush_write_queue(state);
        if (state->link_state == MESH_BLE_LINK_PAIRING) {
            mesh_ble_poll_pairing(state);
        } else if (state->link_state == MESH_BLE_LINK_CONNECTING) {
            mesh_ble_poll_connecting(state);
        } else if (state->link_state == MESH_BLE_LINK_CONNECTED &&
                   now >= state->next_link_poll_ms) {
            state->next_link_poll_ms = now + MESH_BLE_LINK_POLL_MS;
            (void)mesh_ble_transport_check_link(transport);
        }
        /* After the link work, so a link that just came up or just went away is reflected in the
           scan on the same turn rather than a second later. */
        mesh_ble_sync_discovery(state);
        if (state->link_state == MESH_BLE_LINK_CONNECTED) {
            mesh_protocol_tick(&state->protocol, now);
            /* BlueZ can hold a link up with nothing answering on the other end of it; the
               protocol is what notices, and dropping it is what lets auto-connect try. */
            if (mesh_protocol_silent(&state->protocol)) {
                mesh_ble_reset_link(state, "radio stopped answering");
            }
        }
        /* Fallback for the drain wake, and the path that services delayed retries. */
        if (state->drain_pending && now >= state->drain_retry_at_ms) {
            mesh_ble_drain_from_radio(state);
        }
    }

    if (state == NULL || now - state->last_refresh_ms >= MESH_BLE_TICK_REFRESH_MIN_MS) {
        mesh_ble_refresh_devices_periodic(transport);
        if (state != NULL) {
            state->last_refresh_ms = now;
        }
    }
}

static int mesh_ble_drain_wake_callback(int fd, uint32_t events, void *userdata) {
    (void)fd;
    (void)events;
    struct mesh_transport *transport = (struct mesh_transport *)userdata;
    if (transport == NULL) {
        return 0;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (state != NULL) {
        const int drained = inkwell_wake_drain(&state->drain_wake);
        if (drained < 0) {
            inkwell_log_warn("ble", "drain wake read failed: %s", strerror(-drained));
        }
    }
    if (state != NULL) {
        (void)mesh_ble_flush_write_queue(state);
        /* A services query or the subscribe after it has its answer. */
        if ((state->central.requests[1].state == 2 || state->central.requests[3].state == 2) &&
            state->link_state == MESH_BLE_LINK_CONNECTING) {
            state->next_services_poll_ms = 0U;
            mesh_ble_poll_connecting(state);
        }
        if (state->central.requests[2].state == 2 && state->link_state == MESH_BLE_LINK_CONNECTED) {
            (void)mesh_ble_transport_check_link(transport);
        }
    }
    if (state != NULL && state->drain_pending &&
        inkwell_time_monotonic_ms() >= state->drain_retry_at_ms) {
        mesh_ble_drain_from_radio(state);
    }
    return 0;
}

static int mesh_ble_setup_drain_wake(struct mesh_transport *transport,
                                     struct mesh_ble_transport_state *state,
                                     struct inkwell_loop *loop) {
    if (loop == NULL) {
        return 0;
    }
    const int opened = inkwell_wake_open(&state->drain_wake);
    if (opened < 0) {
        inkwell_log_warn("ble", "creating the drain wake failed: %s", strerror(-opened));
        return opened;
    }
    int add_result = inkwell_loop_add_fd(loop, state->drain_wake.fd, INKWELL_LOOP_IN,
                                         mesh_ble_drain_wake_callback, transport);
    if (add_result < 0) {
        inkwell_log_warn("ble", "Failed to add drain wake fd: %d", add_result);
        inkwell_wake_close(&state->drain_wake);
        return add_result;
    }
    return 0;
}

static void mesh_ble_teardown_drain_wake(struct mesh_ble_transport_state *state) {
    if (state->drain_wake.fd >= 0) {
        if (state->loop != NULL) {
            inkwell_loop_remove_fd(state->loop, state->drain_wake.fd);
        }
        inkwell_wake_close(&state->drain_wake);
    }
}

static void mesh_ble_schedule_drain(struct mesh_ble_transport_state *state, uint64_t delay_ms) {
    state->drain_pending = true;
    state->drain_retry_at_ms = delay_ms == 0U ? 0U : inkwell_time_monotonic_ms() + delay_ms;
    if (delay_ms == 0U && state->drain_wake.fd >= 0) {
        const int signalled = inkwell_wake_signal(&state->drain_wake);
        if (signalled < 0) {
            inkwell_log_warn("ble", "drain wake write failed: %s", strerror(-signalled));
        }
    }
    /* A delayed retry is picked up by tick() instead - deliberately, because a wake has no
       clock and a busy-wait until the delay elapsed is exactly what the delay is avoiding. That
       makes the retry only as prompt as the caller's own timeout, which is the contract
       inkwell_loop_run() now actually keeps: it used to return only on an idle epoll, so a
       UI that was animating - the progress bar this stalled handshake is what raises - held the
       loop and no tick ever ran. A single failed read then wedged the link permanently. */
}

static int mesh_ble_refresh_timer_callback(int fd, uint32_t events, void *userdata) {
    (void)events;
    struct mesh_transport *transport = (struct mesh_transport *)userdata;
    if (transport == NULL) {
        return 0;
    }
    const int64_t expired = inkwell_timer_read(fd);
    if (expired < 0) {
        inkwell_log_warn("ble", "refresh timer read failed: %s", strerror((int)-expired));
    }
    mesh_ble_refresh_devices_periodic(transport);
    return 0;
}

static int mesh_ble_setup_refresh_timer(struct mesh_transport *transport,
                                        struct mesh_ble_transport_state *state,
                                        struct inkwell_loop *loop) {
    if (loop == NULL) {
        return 0;
    }

    const int fd = inkwell_timer_open();
    if (fd < 0) {
        inkwell_log_warn("ble", "creating the refresh timer failed: %s", strerror(-fd));
        return fd;
    }
    const int armed = inkwell_timer_arm_every(fd, 5000U);
    if (armed < 0) {
        inkwell_log_warn("ble", "arming the refresh timer failed: %s", strerror(-armed));
        inkwell_timer_close(fd);
        return armed;
    }
    state->refresh_timer_fd = fd;

    int add_result = inkwell_loop_add_fd(loop, state->refresh_timer_fd, INKWELL_LOOP_IN,
                                         mesh_ble_refresh_timer_callback, transport);
    if (add_result < 0) {
        inkwell_log_warn("ble", "Failed to add refresh timer fd: %d", add_result);
        inkwell_timer_close(state->refresh_timer_fd);
        state->refresh_timer_fd = -1;
        return add_result;
    }

    state->loop = loop;
    return 0;
}

static void mesh_ble_teardown_refresh_timer(struct mesh_ble_transport_state *state) {
    if (state->refresh_timer_fd >= 0) {
        if (state->loop != NULL) {
            inkwell_loop_remove_fd(state->loop, state->refresh_timer_fd);
        }
        inkwell_timer_close(state->refresh_timer_fd);
        state->refresh_timer_fd = -1;
    }
}

/* bluetoothd not on the bus, or - on a Mac - the radio switched off. */
static const char k_ble_no_bluez[] = "No Bluetooth stack answering; waiting for it";

/* Parks the transport in a waiting state. The reason is logged only when it changes, because
   tick() retries every couple of seconds and the same warning every 2 s buries the log. */
static void mesh_ble_enter_wait(struct mesh_ble_transport_state *state,
                                enum mesh_ble_state wait_state, const char *reason) {
    state->state = wait_state;
    if (strcmp(state->waiting_reason, reason) == 0) {
        return;
    }
    snprintf(state->waiting_reason, sizeof state->waiting_reason, "%s", reason);
    inkwell_log_warn("ble", "%s", reason);
}

/* Scanning is a function of the link, not something a call site switches on and off.
 *
 * A Meshtastic node negotiates a **1000 ms supervision timeout** at a 30 ms connection interval
 * (both read off an HCI trace of this radio), so a little over a second of missed connection
 * events ends the link - and the Brick has one antenna, on an XRadio combo part it also shares
 * with Wi-Fi. BlueZ's discovery is an *active* LE scan, 11.25 ms of listening and SCAN_REQs of
 * our own out of every 22.5 ms, and bluetoothd restarts it every ten seconds for as long as any
 * client wants it - which, before this, was for the whole life of the app. Held across a link
 * that is second after second of solid ATT traffic, it eventually takes the radio away for
 * longer than the second the node allows, and the link drops mid-roster. A four-node radio syncs
 * in about four seconds and usually gets away with it; a 135-node radio needs a minute and never
 * did, which is why this looked like a bug in one particular node.
 *
 * So: scan only while there is no link to protect. Deriving it from link_state rather than
 * pairing a stop with every connect is the point - there are several ways into CONNECTING and
 * PAIRING between here, auto-connect and the Devices tab, and the one that forgot to stop the
 * scan would fail only on a radio with a big NodeDB. tick() calls this every turn, and
 * do_connect() and begin_pair() call it the moment they commit, so the radio is ours before the
 * request goes out rather than up to a turn later.
 *
 * The cost is that RSSI stops updating while connected, and that BlueZ eventually forgets a
 * device that was only ever seen by scanning. Neither reaches a bonded node - which is the only
 * kind connect() will take - and GetManagedObjects still lists everything BlueZ holds.
 *
 * "No link to protect" also has to mean "and none about to be made". A drop is followed about a
 * second later by the auto-connect retry, and keying only on link_state spent that second
 * starting a scan for the connect to tear straight back down - measured on the Brick as four
 * LE Set Scan Enable transitions inside 110 ms, immediately before LE Create Connection. An
 * active scan is 100% duty cycle radio time and SCAN_REQs of our own, which is the last thing
 * the one antenna should be doing while a link is being established over it. So a teardown also
 * arms scan_resume_at_ms, and the scan simply never starts on the usual reconnect. A link nobody
 * comes back to is past the grace by its next turn and scans as before. */
static void mesh_ble_sync_discovery(struct mesh_ble_transport_state *state) {
    if (state == NULL || state->state != MESH_BLE_STATE_READY || state->adapter[0] == '\0') {
        return;
    }
    const uint64_t now = inkwell_time_monotonic_ms();
    const bool wanted =
        state->link_state == MESH_BLE_LINK_DISCONNECTED && now >= state->scan_resume_at_ms;
    if (wanted != state->discovery_active) {
        state->discovery_restarts = 0U; /* a change of mind, not a retry */
    } else {
        /*
         * Asked is not scanning. StartDiscovery is sent and not waited for, and BlueZ answers
         * InProgress to one that lands on a stop still settling - a quick disconnect and
         * reconnect does exactly that. The refusal was only logged, discovery_active said
         * scanning, nothing was ever heard again and auto-connect waited on an empty list for
         * the rest of the session. So a scan we want is checked against the adapter's own word
         * once the request has had time to land, and asked for again when the two disagree.
         *
         * Only this way round: a stop that did not take costs throughput, and asking again
         * would fight any other client of the adapter that is scanning for its own reasons.
         * And backing off, doubling to 16x: a controller that has stopped answering altogether
         * (the Brick's has, and only a reboot brought it back) is otherwise two warnings every
         * few seconds for the rest of the session.
         */
        const unsigned shift = state->discovery_restarts < 4U ? state->discovery_restarts : 4U;
        if (!wanted || now - state->discovery_requested_ms < state->discovery_settle_ms << shift) {
            return;
        }
        if (inkwell_ble_discovering(&state->central) != 0) {
            state->discovery_restarts = 0U;
            return;
        }
        state->discovery_restarts++;
        /* Stopped first, because of how BlueZ refuses: a start from a client already on the
           adapter's list of discovery sessions answers InProgress whether or not the adapter is
           scanning, and the refused start that got us here left us on it. The stop takes us off
           and the start after it - same connection, so in order - is a fresh session. */
        inkwell_log_info("ble", "%s is not scanning though it was asked to; restarting the scan",
                         state->adapter);
        (void)inkwell_ble_stop_discovery(&state->central);
    }
    const int result = wanted ? inkwell_ble_start_discovery(&state->central)
                              : inkwell_ble_stop_discovery(&state->central);
    if (result < 0) {
        /* Not fatal either way: scanning that would not stop costs throughput, and scanning that
           would not start leaves the device list as stale as it already was. Both are retried on
           the next tick. */
        inkwell_log_debug("ble", "%s failed on %s: %s", wanted ? "StartDiscovery" : "StopDiscovery",
                          state->adapter, strerror(-result));
        return;
    }
    state->discovery_active = wanted;
    state->discovery_requested_ms = now;
    if (wanted) {
        /* However long the hold was, the new scan gets the whole window to hear each radio
           again before its last reading stops standing in. */
        for (size_t k = 0; k < state->scanned_count; ++k) {
            state->scanned[k].heard_ms = now;
        }
    }
    inkwell_log_debug("ble", wanted ? "Scanning resumed" : "Scanning held while the link is up");
}

/* Everything between "BlueZ is on the bus" and "scanning": adapter, pairing agent, discovery,
   the periodic timers. start() calls it once and tick() keeps calling it for as long as the
   transport is not ready, so a MeshClient that launched before bluetoothd - which is what the
   first launch after a wake from sleep does - heals itself instead of sitting in
   waiting-for-bluez until the user restarts the app. Every step re-queries D-Bus and nothing
   here is remembered from a previous attempt, so a retry is simply another first attempt. */
static void mesh_ble_bring_up(struct mesh_transport *transport) {
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (!state->client_initialised || state->state == MESH_BLE_STATE_DISABLED) {
        return;
    }

    char reason[sizeof state->waiting_reason];
    const int ready_result = inkwell_ble_check_ready(&state->central);
    if (ready_result < 0) {
        if (ready_result == -ENODEV) {
            snprintf(reason, sizeof reason, "%s", k_ble_no_bluez);
        } else if (ready_result == -ENOTCONN) {
            snprintf(reason, sizeof reason, "BlueZ client not connected");
        } else if (ready_result == -ENOSYS) {
            snprintf(reason, sizeof reason, "BlueZ readiness check unsupported on this build");
        } else if (ready_result == -EAGAIN) {
            /* CoreBluetooth before it has reported whether the radio is on. */
            snprintf(reason, sizeof reason, "Bluetooth is starting");
        } else if (ready_result == -EACCES) {
            snprintf(reason, sizeof reason,
                     "Bluetooth access denied; allow it under Privacy & Security > Bluetooth");
        } else {
            snprintf(reason, sizeof reason, "Error talking to BlueZ: %s", strerror(-ready_result));
        }
        mesh_ble_enter_wait(state, MESH_BLE_STATE_WAITING_FOR_BLUEZ, reason);
        return;
    }

    char adapter[sizeof(state->adapter)];
    int adapter_result = inkwell_ble_find_adapter(&state->central, adapter, sizeof(adapter));
    if (adapter_result < 0) {
        enum mesh_ble_state wait_state = MESH_BLE_STATE_WAITING_FOR_ADAPTER;
        if (adapter_result == -ENODEV) {
            snprintf(reason, sizeof reason, "No BlueZ adapters available; waiting for device");
        } else if (adapter_result == -ENOTCONN) {
            snprintf(reason, sizeof reason, "BlueZ client disconnected before adapter search");
            wait_state = MESH_BLE_STATE_WAITING_FOR_BLUEZ;
        } else if (adapter_result == -ENOSYS) {
            snprintf(reason, sizeof reason, "Adapter search unsupported on this build");
            wait_state = MESH_BLE_STATE_WAITING_FOR_BLUEZ;
        } else {
            snprintf(reason, sizeof reason, "Adapter search failed: %s", strerror(-adapter_result));
        }
        mesh_ble_enter_wait(state, wait_state, reason);
        return;
    }

    snprintf(state->adapter, sizeof(state->adapter), "%s", adapter);

    /* Registering the pairing agent is what lets a PIN-mode node be bonded from inside the app
       instead of from bluetoothctl. Not fatal: without it, connecting to such a node still
       fails the way it always did, with "needs pairing" on screen. */
    int agent_result = inkwell_ble_agent_register(&state->central);
    if (agent_result < 0) {
        inkwell_log_warn("ble", "No pairing agent (%d); PIN-mode nodes must be paired out of band",
                         agent_result);
    }

    int discovery_result = inkwell_ble_start_discovery(&state->central);
    if (discovery_result < 0) {
        snprintf(reason, sizeof reason, "StartDiscovery failed on %s: %s", state->adapter,
                 strerror(-discovery_result));
        mesh_ble_enter_wait(state, MESH_BLE_STATE_WAITING_FOR_ADAPTER, reason);
        return;
    }

    state->discovery_active = true;
    state->discovery_requested_ms = inkwell_time_monotonic_ms();
    state->state = MESH_BLE_STATE_READY;
    state->waiting_reason[0] = '\0';
    mesh_ble_refresh_devices_internal(transport);

    /* Both outlive a BlueZ outage - they are ours, not BlueZ's - so a retry adopts the ones the
       first attempt already made rather than leaking a second timer. */
    if (state->refresh_timer_fd < 0 &&
        mesh_ble_setup_refresh_timer(transport, state, state->loop) < 0) {
        inkwell_log_debug("ble", "Refresh timer unavailable; continuing without periodic updates");
    }
    if (state->drain_wake.fd < 0 && mesh_ble_setup_drain_wake(transport, state, state->loop) < 0) {
        inkwell_log_debug("ble", "Drain wake unavailable; FromRadio drains continue from tick()");
    }

    inkwell_log_info("ble", "Scanning for Meshtastic nodes via %s", state->adapter);
}

/* bluetoothd left the bus under a ready transport - Bluetooth toggled off in NextUI, a resume
   from sleep that restarted it. The adapter path, the device list and the GATT handles all
   belonged to that instance of BlueZ, so they go, and tick() brings the transport back up when
   the name reappears. */
static void mesh_ble_demote(struct mesh_ble_transport_state *state) {
    /* A bond in flight belonged to the daemon that is gone, and reset_link() does not know
       about bonds: left alone, pair_state stays in-flight and every later Pair comes back
       -EBUSY. The agent registration goes the same way - the new bluetoothd has no record of
       it, and register_agent() short-circuits on the cached flag, so PIN-mode nodes would be
       unpairable until the app was restarted. */
    if (state->link_state == MESH_BLE_LINK_PAIRING) {
        inkwell_ble_pair_cancel(&state->central);
    }
    inkwell_ble_agent_unregister(&state->central);
    if (state->link_state != MESH_BLE_LINK_DISCONNECTED) {
        mesh_ble_reset_link(state, "bluez stopped");
    }
    mesh_ble_set_error(state, MESH_STR_LINK_BT_STOPPED);
    state->pairing_address[0] = '\0';
    state->pair_then_connect = false;
    state->discovery_active = false;
    state->adapter[0] = '\0';
    state->device_count = 0U;
    state->logged_count = 0U;
    state->scanned_count = 0U;
    state->scanned_ever = false;
    state->state = MESH_BLE_STATE_WAITING_FOR_BLUEZ;
    /* The first attempt to come back happens on the next loop turn rather than a poll later:
       BlueZ restarting is exactly the case where it may already be back. */
    state->next_bluez_poll_ms = 0U;
    /* Pre-loaded so the retry that follows does not log the same thing again. */
    snprintf(state->waiting_reason, sizeof state->waiting_reason, "%s", k_ble_no_bluez);
    inkwell_log_warn("ble", "The Bluetooth stack stopped answering; waiting for it to come back");
}

static int mesh_ble_start(struct mesh_transport *transport, const struct mesh_app_config *config,
                          struct inkwell_loop *loop) {
    if (transport == NULL || config == NULL) {
        return -EINVAL;
    }

    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    state->state = MESH_BLE_STATE_IDLE;
    state->client_initialised = false;
    state->discovery_active = false;
    state->adapter[0] = '\0';
    state->device_count = 0;
    state->logged_count = 0U;
    /* What a previous run's scans heard is not evidence about this one: the transport is a
       process-wide singleton, and a stop/start around a firmware install would otherwise carry
       those readings into a link made before this run's scan had heard anybody. */
    state->scanned_count = 0U;
    state->scanned_ever = false;
    state->refresh_timer_fd = -1;
    state->drain_wake.fd = -1;
    state->drain_wake.write_fd = -1;
    state->last_refresh_ms = 0U;
    state->next_bluez_poll_ms = 0U;
    state->scan_resume_at_ms = 0U;
    /* Read once rather than per turn. It is a knob because the right value follows the
       auto-connect retry, which is the app's to choose, and because a bench needs to be able to
       turn the hold off outright. */
    state->scan_resume_grace_ms = (uint64_t)inkwell_env_int("SCAN_RESUME_GRACE_MS", 0, 60000,
                                                            (long)MESH_BLE_SCAN_RESUME_GRACE_MS);
    /* A knob for the same reason: a test cannot wait five seconds, and a bench may want it. */
    state->discovery_settle_ms = (uint64_t)inkwell_env_int("DISCOVERY_SETTLE_MS", 0, 60000,
                                                           (long)MESH_BLE_DISCOVERY_SETTLE_MS);
    state->discovery_requested_ms = 0U;
    state->discovery_restarts = 0U;
    state->release_wait_ms =
        (uint64_t)inkwell_env_int("BLE_RELEASE_WAIT_MS", 0, 60000, (long)MESH_BLE_RELEASE_WAIT_MS);
    state->connect_waiting = false;
    state->released_address[0] = '\0';
    state->connect_not_before_ms = 0U;
    state->waiting_reason[0] = '\0';
    state->drain_retry_at_ms = 0U;
    state->drain_failures = 0U;
    state->drain_again = false;
    state->loop = loop;
    state->link_state = MESH_BLE_LINK_DISCONNECTED;
    state->connected_address[0] = '\0';
    state->link_address[0] = '\0';
    state->pairing_address[0] = '\0';
    state->pair_then_connect = false;
    state->pair_needs_pin_address[0] = '\0';
    state->pair_started_ms = 0U;
    state->notifications_enabled = false;
    memset(&state->chars, 0, sizeof(state->chars));
    state->profile = NULL;
    state->frames_received = 0U;
    state->bytes_received = 0U;
    /* The app hands every link the same protocol; standalone (tests, --list-devices) each link
       falls back to a Meshtastic session of its own and initialises it here. */
    if (!mesh_protocol_bound(&state->protocol)) {
        state->protocol = mesh_session_protocol(&state->own_session);
    }
    if (state->protocol.self == &state->own_session) {
        mesh_session_init(&state->own_session);
    }
    mesh_ble_clear_write_queue(state);

    if (!config->enable_ble) {
        inkwell_log_info("ble", "BLE transport disabled by configuration");
        state->state = MESH_BLE_STATE_DISABLED;
        return 0;
    }

    const int init_result = inkwell_ble_open(&state->central);
    if (init_result < 0) {
        if (init_result == -ENOSYS) {
            inkwell_log_warn("ble",
                             "BLE transport built without D-Bus support; skipping BlueZ startup");
            state->state = MESH_BLE_STATE_IDLE;
            return 0;
        }

        inkwell_log_warn("ble", "Failed to initialise BlueZ client: %s", strerror(-init_result));
        state->state = MESH_BLE_STATE_IDLE;
        return 0;
    }

    state->client_initialised = true;
    state->state = MESH_BLE_STATE_WAITING_FOR_BLUEZ;

    if (loop != NULL) {
        int attach_result = inkwell_ble_attach_loop(&state->central, loop);
        if (attach_result < 0) {
            inkwell_log_warn("ble", "Failed to attach BlueZ client to event loop: %d",
                             attach_result);
        }
    }

    inkwell_ble_set_notification_handler(&state->central, mesh_ble_notification_handler, state);
    state->central.read_ready = mesh_ble_read_ready;
    state->central.requests_ready = mesh_ble_requests_ready;
    state->central.userdata = state;

    mesh_ble_bring_up(transport);
    if (state->state == MESH_BLE_STATE_READY && config->preferred_ble_device[0] != '\0') {
        inkwell_log_info("ble", "Attempting to connect to preferred device '%s'",
                         config->preferred_ble_device);
    }

    return 0;
}

static void mesh_ble_stop(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }

    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (state->discovery_active && state->adapter[0] != '\0') {
        int stop_result = inkwell_ble_stop_discovery(&state->central);
        if (stop_result < 0) {
            inkwell_log_warn("ble", "StopDiscovery failed on %s: %s", state->adapter,
                             strerror(-stop_result));
        }
    }

    mesh_ble_teardown_refresh_timer(state);
    mesh_ble_teardown_drain_wake(state);

    if (state->client_initialised) {
        if (state->link_state == MESH_BLE_LINK_PAIRING) {
            inkwell_ble_pair_cancel(&state->central);
        }
        /* A CONNECTING link is up at the controller even though setup never finished. */
        if (state->link_state != MESH_BLE_LINK_DISCONNECTED && state->link_address[0] != '\0') {
            inkwell_ble_disconnect(&state->central, state->link_address);
        }
        inkwell_ble_set_notification_handler(&state->central, NULL, NULL);
        inkwell_ble_detach_loop(&state->central);
        inkwell_ble_close(&state->central);
        state->client_initialised = false;
    }

    state->state = MESH_BLE_STATE_IDLE;
    state->waiting_reason[0] = '\0';
    state->next_bluez_poll_ms = 0U;
    state->discovery_active = false;
    state->adapter[0] = '\0';
    state->device_count = 0;
    state->logged_count = 0U;
    state->scanned_count = 0U;
    state->scanned_ever = false;
    state->link_state = MESH_BLE_LINK_DISCONNECTED;
    state->connected_address[0] = '\0';
    state->link_address[0] = '\0';
    state->pairing_address[0] = '\0';
    state->pair_then_connect = false;
    state->pair_needs_pin_address[0] = '\0';
    state->notifications_enabled = false;
    state->drain_pending = false;
    memset(&state->chars, 0, sizeof(state->chars));
    state->profile = NULL;
    state->frames_received = 0U;
    state->bytes_received = 0U;
    mesh_protocol_detach(&state->protocol);
    mesh_ble_clear_write_queue(state);
    state->loop = NULL;
    inkwell_log_info("ble", "BLE transport stopped");
}

static const char *mesh_ble_status(const struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return inkcell_str(MESH_STR_TRANSPORT_UNKNOWN);
    }

    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    if (state->state == MESH_BLE_STATE_READY) {
        if (state->link_state == MESH_BLE_LINK_PAIRING) {
            return inkcell_str(MESH_STR_TRANSPORT_PAIRING);
        }
        if (state->link_state == MESH_BLE_LINK_CONNECTING) {
            return inkcell_str(MESH_STR_TRANSPORT_CONNECTING);
        }
        if (state->link_state == MESH_BLE_LINK_CONNECTED) {
            return inkcell_str(MESH_STR_TRANSPORT_CONNECTED);
        }
    }
    return mesh_ble_state_to_string(state->state);
}

static void mesh_ble_set_protocol(struct mesh_transport *transport,
                                  const struct mesh_protocol *protocol) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    ((struct mesh_ble_transport_state *)transport->state)->protocol =
        protocol != NULL ? *protocol : (struct mesh_protocol){NULL, NULL};
}

static bool mesh_ble_take_error(struct mesh_transport *transport, char *out, size_t out_len) {
    if (transport == NULL || transport->state == NULL || out == NULL || out_len == 0U) {
        return false;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (state->last_error[0] == '\0') {
        return false;
    }
    snprintf(out, out_len, "%s", state->last_error);
    state->last_error[0] = '\0';
    return true;
}

static const struct mesh_transport_ops k_ble_ops = {
    .start = mesh_ble_start,
    .stop = mesh_ble_stop,
    .status = mesh_ble_status,
    .tick = mesh_ble_tick,
    .set_protocol = mesh_ble_set_protocol,
    .take_error = mesh_ble_take_error,
};

size_t mesh_ble_transport_get_devices(struct mesh_transport *transport,
                                      struct inkwell_ble_device *out, size_t capacity) {
    if (transport == NULL || out == NULL || capacity == 0U) {
        return 0U;
    }

    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    size_t to_copy = state->device_count;
    if (to_copy > capacity) {
        to_copy = capacity;
    }
    for (size_t i = 0; i < to_copy; ++i) {
        out[i] = state->devices[i];
    }
    return to_copy;
}

bool mesh_ble_transport_scan_held(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return false;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    return state->state == MESH_BLE_STATE_READY && !state->discovery_active && state->scanned_ever;
}

bool mesh_ble_transport_last_heard(struct mesh_transport *transport, const char *address,
                                   int16_t *rssi) {
    if (transport == NULL || transport->state == NULL || address == NULL || address[0] == '\0') {
        return false;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    if (state->state != MESH_BLE_STATE_READY) {
        return false;
    }
    /* Held, every remembered reading stands; scanning, only those inside the window. */
    const bool held = !state->discovery_active;
    const uint64_t now = inkwell_time_monotonic_ms();
    for (size_t i = 0; i < state->scanned_count; ++i) {
        if (!held && now - state->scanned[i].heard_ms > MESH_BLE_HEARD_WINDOW_MS) {
            continue;
        }
        if (strcasecmp(state->scanned[i].address, address) == 0) {
            if (rssi != NULL) {
                *rssi = state->scanned[i].rssi;
            }
            return true;
        }
    }
    return false;
}

const struct inkwell_ble_device *mesh_ble_transport_devices(struct mesh_transport *transport,
                                                            size_t *count) {
    if (transport == NULL || count == NULL) {
        if (count != NULL) {
            *count = 0U;
        }
        return NULL;
    }

    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    *count = state->device_count;
    return state->devices;
}

const struct mesh_ble_profile *mesh_ble_transport_device_profile(struct mesh_transport *transport,
                                                                 const char *address) {
    if (transport == NULL || transport->state == NULL || address == NULL) {
        return NULL;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    for (size_t i = 0; i < state->device_count; ++i) {
        if (strcasecmp(state->devices[i].address, address) == 0) {
            return state->device_profiles[i];
        }
    }
    return NULL;
}

/* The remembered roster is indexed by the live one's count, so a `logged` array shorter than
   `devices` would be written past its end the first time sixteen radios were in the room. */
_Static_assert(INKWELL_ARRAY_LEN(((struct mesh_ble_transport_state *)0)->logged) >=
                   INKWELL_ARRAY_LEN(((struct mesh_ble_transport_state *)0)->devices),
               "the logged roster must hold as many devices as the enumeration can find");

/* Folds what a running scan hears into the remembered roster, and ages out what it has not heard
   for the window above. Only a running scan's readings mean anything: a held one has none. */
static void mesh_ble_note_heard(struct mesh_ble_transport_state *state) {
    const uint64_t now = inkwell_time_monotonic_ms();
    for (size_t i = 0; i < state->device_count; ++i) {
        const struct inkwell_ble_device *device = &state->devices[i];
        if (!device->in_range) {
            continue;
        }
        size_t slot = state->scanned_count;
        size_t oldest = 0U;
        for (size_t k = 0; k < state->scanned_count; ++k) {
            if (strcasecmp(state->scanned[k].address, device->address) == 0) {
                slot = k;
                break;
            }
            if (state->scanned[k].heard_ms < state->scanned[oldest].heard_ms) {
                oldest = k;
            }
        }
        if (slot == state->scanned_count) {
            if (state->scanned_count < INKWELL_ARRAY_LEN(state->scanned)) {
                state->scanned_count++;
            } else {
                slot = oldest;
            }
            inkwell_str_copy(state->scanned[slot].address, sizeof state->scanned[slot].address,
                             device->address);
        }
        state->scanned[slot].rssi = device->rssi;
        state->scanned[slot].heard_ms = now;
    }
    size_t kept = 0U;
    for (size_t k = 0; k < state->scanned_count; ++k) {
        if (now - state->scanned[k].heard_ms <= MESH_BLE_HEARD_WINDOW_MS) {
            state->scanned[kept++] = state->scanned[k];
        }
    }
    state->scanned_count = kept;
    state->scanned_ever = true;
}

/*
 * Every radio advertising a profile this client knows, each tagged with the profile it was found
 * under - the known ones in order, then the bound protocol's if it is not among them. A radio
 * found under two keeps the first, so the order of mesh_ble_known_profiles[] is the tie-break.
 *
 * Fails only when the first listing does: that one is what says whether the stack answered at
 * all, and a later profile's refusal should not blank the radios the earlier ones found.
 */
static int mesh_ble_list_known(struct mesh_ble_transport_state *state, size_t *count) {
    const struct mesh_ble_profile *profiles[8];
    size_t profile_count = 0U;
    for (size_t i = 0; i < mesh_ble_known_profile_count && profile_count < 8U; ++i) {
        profiles[profile_count++] = mesh_ble_known_profiles[i];
    }
    const struct mesh_ble_profile *bound = mesh_protocol_ble_profile(&state->protocol);
    bool known = bound == NULL;
    for (size_t i = 0; i < profile_count && !known; ++i) {
        known = profiles[i] == bound;
    }
    if (!known && profile_count < 8U) {
        profiles[profile_count++] = bound;
    }

    *count = 0U;
    const size_t capacity = INKWELL_ARRAY_LEN(state->devices);
    for (size_t p = 0; p < profile_count && *count < capacity; ++p) {
        struct inkwell_ble_device found[INKWELL_ARRAY_LEN(state->devices)];
        size_t found_count = 0U;
        /* The whole array, not what is left: duplicates are dropped below, and a query capped at
           the free slots could spend them on radios already listed. */
        const int result = mesh_ble_list_profile(&state->central, profiles[p], found,
                                                 INKWELL_ARRAY_LEN(found), &found_count);
        if (result < 0) {
            if (p == 0U) {
                return result;
            }
            continue;
        }
        for (size_t i = 0; i < found_count && *count < capacity; ++i) {
            bool listed = false;
            for (size_t j = 0; j < *count && !listed; ++j) {
                listed = strcasecmp(state->devices[j].address, found[i].address) == 0;
            }
            if (!listed) {
                state->devices[*count] = found[i];
                state->device_profiles[*count] = profiles[p];
                *count += 1U;
            }
        }
    }
    return 0;
}

static size_t mesh_ble_reload_devices(struct mesh_ble_transport_state *state) {
    if (state == NULL) {
        return 0U;
    }

    /* Nothing to enumerate unless BlueZ is up, and whatever was found before an outage was
       found through a bus name that is now gone. */
    if (state->state != MESH_BLE_STATE_READY) {
        state->device_count = 0U;
        state->logged_count = 0U;
        return 0U;
    }

    size_t device_count = 0;
    int list_result = mesh_ble_list_known(state, &device_count);
    if (list_result < 0) {
        inkwell_log_debug("ble", "Device enumeration failed: %s", strerror(-list_result));
        state->device_count = 0;
        state->logged_count = 0U;
        return 0U;
    }

    if (device_count != state->device_count) {
        inkwell_log_info("ble", "Discovered %zu radio(s)", device_count);
    }
    state->device_count = device_count;

    if (state->discovery_active) {
        mesh_ble_note_heard(state);
    }

    /*
     * The per-device lines are the *changes* to the roster, not its current contents.
     *
     * This runs from the tick, throttled to once a second, for as long as the client is looking
     * for a radio - so an unguarded loop here wrote one line per visible device per second for
     * the length of the session. At the `debug` level `launch.sh` used to hardcode that was the
     * single largest thing in the log on the card, and all of it the same list restated.
     *
     * RSSI is deliberately not part of what counts as a change: it moves on almost every read,
     * so comparing it would re-log the roster every second and put this straight back where it
     * started. What is worth a line is a device arriving, leaving, or changing what it says
     * about itself - so the address, the name and the two flags are compared, and the reading
     * that drifts is only ever printed alongside one of those.
     */
    bool roster_changed = device_count != state->logged_count;
    for (size_t i = 0; !roster_changed && i < device_count; ++i) {
        const struct inkwell_ble_device *now = &state->devices[i];
        const struct mesh_ble_logged_device *before = &state->logged[i];
        roster_changed = strcmp(now->address, before->address) != 0 ||
                         strcmp(now->name, before->name) != 0 || now->paired != before->paired ||
                         now->in_range != before->in_range;
    }

    if (roster_changed) {
        for (size_t i = 0; i < device_count; ++i) {
            inkwell_log_debug("ble", "  %s (%s) RSSI=%d", state->devices[i].name,
                              state->devices[i].address, (int)state->devices[i].rssi);
        }
        for (size_t i = 0; i < device_count; ++i) {
            inkwell_str_copy(state->logged[i].address, sizeof state->logged[i].address,
                             state->devices[i].address);
            inkwell_str_copy(state->logged[i].name, sizeof state->logged[i].name,
                             state->devices[i].name);
            state->logged[i].paired = state->devices[i].paired;
            state->logged[i].in_range = state->devices[i].in_range;
        }
        state->logged_count = device_count;
    }

    return state->device_count;
}

static size_t mesh_ble_refresh_devices_internal(struct mesh_transport *transport) {
    if (transport == NULL) {
        return 0U;
    }
    return mesh_ble_reload_devices((struct mesh_ble_transport_state *)transport->state);
}

/*
 * The enumeration the tick and the 5 s timer make on their own - as opposed to the one a caller
 * explicitly asks for through mesh_ble_transport_refresh_devices().
 *
 * It is a *blocking* GetManagedObjects: a walk of everything BlueZ holds, answered on the bus
 * while this loop waits, and bluetoothd on this device has been measured taking over a second
 * to answer a far smaller call (see the central's property deadline). That is worth paying only
 * while the answer can change, and it cannot once there is a link to protect: sync_discovery()
 * has the scan held from the connect onward, so no device can appear and every RSSI is frozen
 * at the 0 a stopped scan leaves behind. Asking anyway spent a blocking second, every second,
 * in the one loop that was meanwhile reading a 135-node roster off the radio a packet at a time.
 *
 * The guard lives here rather than at the two call sites because it belongs to the enumeration:
 * a third periodic caller would otherwise have to remember it, which is the mistake the first
 * pass at this made by fixing only the tick and leaving the timer running.
 *
 * What the last scan found is kept rather than cleared, so the Devices tab still lists it.
 */
static void mesh_ble_refresh_devices_periodic(struct mesh_transport *transport) {
    if (transport == NULL) {
        return;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    if (state != NULL && (state->link_state == MESH_BLE_LINK_CONNECTED ||
                          state->link_state == MESH_BLE_LINK_CONNECTING)) {
        return;
    }
    (void)mesh_ble_refresh_devices_internal(transport);
}

/* Drops everything still queued. Messages among them never reached the radio, so their
   delivery state becomes FAILED rather than staying PENDING forever. */
static void mesh_ble_clear_write_queue(struct mesh_ble_transport_state *state) {
    if (state == NULL) {
        return;
    }

    while (state->write_queue_len > 0U) {
        struct mesh_ble_outbound_packet *packet = &state->write_queue[state->write_queue_head];
        mesh_protocol_frame_failed(&state->protocol, packet->packet_id);
        /* Zeroed, not just retired: a frame can carry a secret (a MeshCore login's password),
           and a slot is otherwise only overwritten when the ring comes round to it. */
        inkwell_wipe(packet, sizeof *packet);
        state->write_queue_head = (state->write_queue_head + 1U) % MESH_BLE_MAX_OUTBOUND_PACKETS;
        state->write_queue_len--;
    }
    state->write_queue_head = 0U;
    state->write_queue_len = 0U;
}

/* A GATT write that fails means the link is gone in practice (BlueZ says "Not connected"), so
   the link is reset here and auto-connect takes it from there. Returns the write error. */
static int mesh_ble_flush_write_queue(struct mesh_ble_transport_state *state) {
    if (state == NULL || state->write_queue_len == 0U || !state->client_initialised ||
        state->chars.write[0] == '\0') {
        return 0;
    }

    while (state->write_queue_len > 0U) {
        struct mesh_ble_outbound_packet *packet = &state->write_queue[state->write_queue_head];

        int result =
            inkwell_ble_write(&state->central, state->chars.write, packet->data, packet->length);
        if (result == -EAGAIN) {
            return 0;
        }
        if (result < 0) {
            inkwell_log_warn("ble", "GATT write failed: %d; dropping link", result);
            mesh_ble_reset_link(state, "write failed");
            return result;
        }

        inkwell_wipe(packet, sizeof *packet); /* as in mesh_ble_clear_write_queue() */
        state->write_queue_head = (state->write_queue_head + 1U) % MESH_BLE_MAX_OUTBOUND_PACKETS;
        state->write_queue_len--;
    }
    return 0;
}

static int mesh_ble_queue_packet(struct mesh_ble_transport_state *state, const uint8_t *packet,
                                 size_t len, uint32_t packet_id) {
    if (state == NULL || packet == NULL || len == 0U) {
        return -EINVAL;
    }

    const size_t limit =
        state->profile != NULL ? state->profile->max_frame : (size_t)MESH_BLE_MAX_PACKET_SIZE;
    if (len > limit) {
        inkwell_log_warn("ble", "outbound frame of %zu bytes exceeds %zu byte limit", len, limit);
        return -EMSGSIZE;
    }

    if (state->write_queue_len >= MESH_BLE_MAX_OUTBOUND_PACKETS) {
        inkwell_log_warn("ble", "write queue full, dropping %zu byte packet", len);
        return -ENOSPC;
    }

    size_t index =
        (state->write_queue_head + state->write_queue_len) % MESH_BLE_MAX_OUTBOUND_PACKETS;
    struct mesh_ble_outbound_packet *slot = &state->write_queue[index];
    slot->length = len;
    slot->packet_id = packet_id;
    memcpy(slot->data, packet, len);
    state->write_queue_len++;

    return mesh_ble_flush_write_queue(state);
}

/* The protocol's send path while this link is up: one GATT write per frame. */
static int mesh_ble_session_send(void *ctx, const uint8_t *packet, size_t len, uint32_t packet_id) {
    return mesh_ble_queue_packet((struct mesh_ble_transport_state *)ctx, packet, len, packet_id);
}

/*
 * Pull everything the node has queued, for a PULL profile. Meshtastic serves one FromRadio
 * protobuf per read and an empty value once the FIFO is drained; FromNum only tells us that there
 * is something to read. A NOTIFY profile has no read characteristic, so this does nothing there.
 */
static void mesh_ble_drain_from_radio(struct mesh_ble_transport_state *state) {
    if (state == NULL || !state->client_initialised ||
        state->link_state != MESH_BLE_LINK_CONNECTED || state->chars.read[0] == '\0') {
        return;
    }

    state->drain_pending = false;
    state->drain_retry_at_ms = 0U;
    uint8_t packet[MESH_BLE_MAX_PACKET_SIZE];
    for (size_t i = 0; i < MESH_BLE_READS_PER_TURN; ++i) {
        size_t len = 0U;
        int result =
            inkwell_ble_read(&state->central, state->chars.read, packet, sizeof(packet), &len);
        if (result == -EAGAIN) {
            return; /* completion or timeout wakes us; pending is not a failed read */
        }
        if (result < 0) {
            state->drain_failures += 1U;
            if (state->drain_failures >= MESH_BLE_DRAIN_MAX_FAILURES) {
                inkwell_log_error("ble",
                                  "FromRadio read failed %u times in a row (%s); dropping link",
                                  state->drain_failures, strerror(-result));
                mesh_ble_reset_link(state, "FromRadio unreadable");
                return;
            }
            /* The FromNum notification already told us a packet is waiting; do not lose it. */
            uint64_t delay = (uint64_t)MESH_BLE_DRAIN_RETRY_BASE_MS << (state->drain_failures - 1U);
            inkwell_log_warn("ble", "FromRadio read failed (%s); retrying in %" PRIu64 " ms",
                             strerror(-result), delay);
            mesh_ble_schedule_drain(state, delay);
            return;
        }
        state->drain_failures = 0U;
        if (len == 0U) {
            if (state->drain_again) {
                state->drain_again = false;
                mesh_ble_schedule_drain(state, 0U);
            }
            return; /* FIFO drained */
        }

        state->frames_received += 1U;
        state->bytes_received += len;
        inkwell_log_debug("ble", "FromRadio packet (%zu bytes)", len);
        mesh_protocol_receive(&state->protocol, packet, len);
    }

    /* Budget for this turn spent; yield to the event loop and come straight back. */
    mesh_ble_schedule_drain(state, 0U);
}

static void mesh_ble_notification_handler(const uint8_t *data, size_t len, void *userdata) {
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)userdata;
    if (state == NULL || data == NULL || len == 0U) {
        return;
    }

    if (state->link_state != MESH_BLE_LINK_CONNECTED) {
        return;
    }

    /* A NOTIFY profile: the value is the frame. The central subscribes to one characteristic per
       link, so there is no asking which one this came from. */
    if (state->profile != NULL && state->profile->inbound == MESH_BLE_INBOUND_NOTIFY) {
        if (len > state->profile->max_frame) {
            inkwell_log_warn("ble", "%s notification of %zu bytes exceeds %zu; dropped",
                             state->profile->name, len, state->profile->max_frame);
            return;
        }
        state->frames_received += 1U;
        state->bytes_received += len;
        inkwell_log_debug("ble", "%s frame notified (%zu bytes)", state->profile->name, len);
        mesh_protocol_receive(&state->protocol, data, len);
        return;
    }

    /* FromNum carries a little-endian uint32 packet counter; the value itself is only informative.
     */
    uint32_t from_num = 0U;
    for (size_t i = 0; i < len && i < 4U; ++i) {
        from_num |= (uint32_t)data[i] << (8U * i);
    }
    inkwell_log_trace("ble", "FromNum notification (%" PRIu32 ")", from_num);
    if (state->central.read_state != 0) {
        state->drain_again = true;
    }
    mesh_ble_drain_from_radio(state);
}

size_t mesh_ble_transport_refresh_devices(struct mesh_transport *transport) {
    return mesh_ble_refresh_devices_internal(transport);
}

int mesh_ble_transport_connect(struct mesh_transport *transport, const char *address) {
    if (transport == NULL || address == NULL) {
        return -EINVAL;
    }
    return mesh_ble_do_connect((struct mesh_ble_transport_state *)transport->state, address, false);
}

int mesh_ble_transport_connect_and_pair(struct mesh_transport *transport, const char *address) {
    if (transport == NULL || address == NULL) {
        return -EINVAL;
    }
    return mesh_ble_do_connect((struct mesh_ble_transport_state *)transport->state, address, true);
}

/*
 * `allow_pair` is what keeps one press of A on an unpaired node doing the whole job: the first
 * call bonds and comes back here with it clear once BlueZ says the bond is in place, rather
 * than looking at a Paired flag that the device-list refresh may not have caught up with yet.
 */
static int mesh_ble_do_connect(struct mesh_ble_transport_state *state, const char *address,
                               bool allow_pair) {
    if (state == NULL || address == NULL) {
        return -EINVAL;
    }

    /* A new attempt supersedes whatever the last one failed with. */
    state->last_error[0] = '\0';

    if (!state->client_initialised) {
        mesh_ble_set_error(state, MESH_STR_LINK_BT_UNAVAILABLE);
        return -ENOTCONN;
    }

    if (state->state != MESH_BLE_STATE_READY) {
        mesh_ble_set_error(state, MESH_STR_LINK_BT_NOT_READY);
        return -EAGAIN;
    }

    if (state->link_state == MESH_BLE_LINK_CONNECTED &&
        strcmp(state->connected_address, address) == 0) {
        return -EALREADY;
    }
    if (state->link_state == MESH_BLE_LINK_CONNECTING) {
        return strcmp(state->connected_address, address) == 0 ? -EINPROGRESS : -EBUSY;
    }
    if (state->link_state == MESH_BLE_LINK_PAIRING) {
        return strcmp(state->pairing_address, address) == 0 ? -EINPROGRESS : -EBUSY;
    }

    const struct inkwell_ble_device *devices = state->devices;
    const struct inkwell_ble_device *device = NULL;
    for (size_t i = 0; i < state->device_count; ++i) {
        if (strcmp(devices[i].address, address) == 0) {
            device = &devices[i];
            break;
        }
    }
    if (device == NULL) {
        mesh_ble_set_error(state, MESH_STR_LINK_NOT_IN_RANGE, mesh_ble_short_label(address));
        return -ENOENT;
    }

    /*
     * An unpaired node is bonded first, whoever asked for the connect. Letting the bond happen
     * implicitly inside StartNotify instead is what deadlocks: that is a blocking D-Bus call,
     * BlueZ answers it by asking our agent, and the loop that would answer the agent is the
     * one sitting in the call. An unattended bond (auto-connect) then refuses a PIN request
     * rather than prompting for one; see mesh_ble_service_agent().
     */
    if (!device->paired) {
        if (!allow_pair && strcmp(address, state->pair_needs_pin_address) == 0) {
            /* Already established that this one wants a PIN. Retrying on a timer is a failed
               pairing at the node every few seconds and can never end differently. */
            mesh_ble_set_error(state, MESH_STR_LINK_NEEDS_PAIRING, mesh_ble_short_label(address));
            return -EACCES;
        }
        return mesh_ble_begin_pair(state, address, true, allow_pair);
    }
    /* Bonded: whatever it wanted before, it is not waiting on a human now. */
    if (strcmp(address, state->pair_needs_pin_address) == 0) {
        state->pair_needs_pin_address[0] = '\0';
    }

    if (state->adapter[0] == '\0') {
        return -EINVAL;
    }

    state->link_state = MESH_BLE_LINK_CONNECTING;
    /* Before Connect rather than on the next tick: the connection request needs the radio too,
       and leaving the scan up across it is the one window the derivation would otherwise miss. */
    mesh_ble_sync_discovery(state);
    snprintf(state->connected_address, sizeof(state->connected_address), "%s", address);
    snprintf(state->link_address, sizeof(state->link_address), "%s", address);
    state->connect_pending = false;
    state->subscribe_pending = false;
    state->connect_waiting = true;
    state->connect_started_ms = inkwell_time_monotonic_ms();
    const int result = mesh_ble_send_connect(state);
    if (result < 0) {
        return result;
    }
    /* Device1.Connect can take BlueZ many seconds (or the full 25 s D-Bus timeout when the node
       does not answer), so the reply is collected from tick(). With the mock it completes here,
       and so does a bonded node whose GATT database BlueZ already holds. */
    mesh_ble_poll_connecting(state);
    return 0;
}

/*
 * Whether the link before this one is gone from the kernel, resetting the controller when it has
 * been stranded there. True when a Connect may go out now. See MESH_BLE_RELEASE_WAIT_MS.
 */
static bool mesh_ble_link_released(struct mesh_ble_transport_state *state, uint64_t now) {
    if (now < state->connect_not_before_ms) {
        return false;
    }
    if (state->released_address[0] == '\0') {
        return true;
    }
    /* An error is a stack that cannot say (no HCI socket, no CAP_NET_RAW), and not knowing is
       no reason to hold a connect up. */
    if (inkwell_ble_link_held(&state->central, state->released_address) <= 0) {
        inkwell_log_debug("ble", "The link to %s is released (%llu ms)", state->released_address,
                          (unsigned long long)(now - state->released_at_ms));
        state->released_address[0] = '\0';
        return true;
    }
    if (now - state->released_at_ms < state->release_wait_ms) {
        return false;
    }
    inkwell_log_warn("ble",
                     "The kernel still holds the link to %s %llu ms after it ended; resetting "
                     "the controller",
                     state->released_address, (unsigned long long)(now - state->released_at_ms));
    state->released_address[0] = '\0';
    if (inkwell_ble_reset_adapter(&state->central) < 0) {
        return true; /* nothing more to try; the connect may yet work */
    }
    state->connect_not_before_ms = now + MESH_BLE_RESET_SETTLE_MS;
    return false;
}

/* Sends Device1.Connect for the attempt do_connect() set up, once the link before it is gone.
   0 while it waits or once sent; a negative errno when the send itself fails, with the link
   dropped back to DISCONNECTED. */
static int mesh_ble_send_connect(struct mesh_ble_transport_state *state) {
    const uint64_t now = inkwell_time_monotonic_ms();
    if (!mesh_ble_link_released(state, now)) {
        return 0;
    }
    state->connect_waiting = false;
    inkwell_log_debug("ble", "Connect sent to %s", state->link_address);
    const int result = inkwell_ble_connect_begin(&state->central, state->link_address);
    if (result < 0) {
        mesh_ble_set_error(state, MESH_STR_LINK_DETAIL, mesh_ble_short_label(state->link_address),
                           mesh_ble_connect_failure_text(result));
        state->link_state = MESH_BLE_LINK_DISCONNECTED;
        state->connected_address[0] = '\0';
        state->link_address[0] = '\0';
        return result;
    }
    state->connect_pending = true;
    state->connect_started_ms = now;
    state->next_services_poll_ms = 0U;
    state->services_wait_logged = false;
    return 0;
}

/* Runs while link_state is CONNECTING: completes the connect once BlueZ reports
   ServicesResolved, and drops the link if discovery errors out or overruns the timeout. */
static void mesh_ble_poll_connecting(struct mesh_ble_transport_state *state) {
    if (state == NULL || state->link_state != MESH_BLE_LINK_CONNECTING) {
        return;
    }

    uint64_t now = inkwell_time_monotonic_ms();

    if (state->connect_waiting) {
        if (mesh_ble_send_connect(state) < 0 || state->connect_waiting) {
            return;
        }
    }

    if (state->connect_pending) {
        int connect_result = 0;
        int poll = inkwell_ble_connect_poll(&state->central, &connect_result);
        if (poll == 0) {
            if (now - state->connect_started_ms >= MESH_BLE_CONNECT_TIMEOUT_MS) {
                inkwell_log_warn("ble", "%s: no reply to Connect after %u ms",
                                 state->connected_address, MESH_BLE_CONNECT_TIMEOUT_MS);
                mesh_ble_set_error(state, MESH_STR_LINK_NO_ANSWER,
                                   mesh_ble_short_label(state->connected_address));
                mesh_ble_reset_link(state, "connect timed out");
            }
            return;
        }
        state->connect_pending = false;
        /* The stranded link again, found the other way: a Connect to a radio the kernel still
           holds a dead link to. Nothing short of a reset gets that radio back. */
        if (connect_result == -EALREADY &&
            inkwell_ble_link_held(&state->central, state->connected_address) == 1) {
            inkwell_log_warn("ble", "The kernel holds a stale link to %s; resetting the controller",
                             state->connected_address);
            if (inkwell_ble_reset_adapter(&state->central) == 0) {
                state->connect_not_before_ms = now + MESH_BLE_RESET_SETTLE_MS;
            }
        }
        if (poll < 0 || connect_result < 0) {
            mesh_ble_set_error(state, MESH_STR_LINK_DETAIL,
                               mesh_ble_short_label(state->connected_address),
                               mesh_ble_connect_failure_text(connect_result));
            mesh_ble_reset_link(state, "connect failed");
            return;
        }
        /* Link is up; service discovery starts now, so time it from here. */
        state->connect_started_ms = now;
    }

    /* The subscribe has a deadline of its own, inside the central; this only asks again. */
    if (state->subscribe_pending) {
        const int completed = mesh_ble_complete_connect(state);
        if (completed < 0 && completed != -EAGAIN) {
            mesh_ble_reset_link(state, "characteristic setup failed");
        }
        return;
    }

    if (now < state->next_services_poll_ms) {
        return;
    }
    state->next_services_poll_ms = now + MESH_BLE_SERVICES_POLL_MS;

    bool resolved = false;
    int result = inkwell_ble_services_resolved(&state->central, state->link_address, &resolved);
    if (result == -EAGAIN) {
        return;
    }
    /*
     * -ETIMEDOUT is not a discovery failure: it is BlueZ not having answered this one
     * Properties.Get inside the central's property deadline. That deadline exists to stop
     * tracking a request whose reply may never come, not to end a link - and bluetoothd is
     * slowest to answer exactly when it is busiest, which is mid-connect. Treating it as fatal
     * ended the link seconds into a twenty-second budget and then retried into the same wall on
     * the auto-connect timer, for ever. So it means what it says instead: services are not
     * resolved *yet*. The request was cancelled on timeout, so the next poll issues a fresh
     * Get, and MESH_BLE_SERVICES_TIMEOUT_MS below stays the only bound on how long discovery
     * may take - which is what still ends the link on a genuinely wedged bluetoothd, with the
     * error that says so.
     */
    if (result == -ETIMEDOUT) {
        inkwell_log_debug("ble", "%s: ServicesResolved poll timed out; reissuing",
                          state->connected_address);
        resolved = false;
    } else if (result < 0) {
        inkwell_log_warn("ble", "ServicesResolved query failed for %s (%d)",
                         state->connected_address, result);
        mesh_ble_set_error(state, MESH_STR_LINK_DISCOVERY_FAILED,
                           mesh_ble_short_label(state->connected_address));
        mesh_ble_reset_link(state, "service discovery failed");
        return;
    }

    if (!resolved) {
        if (now - state->connect_started_ms >= MESH_BLE_SERVICES_TIMEOUT_MS) {
            inkwell_log_warn("ble", "%s: GATT services still unresolved after %u ms",
                             state->connected_address, MESH_BLE_SERVICES_TIMEOUT_MS);
            mesh_ble_set_error(state, MESH_STR_LINK_NO_GATT,
                               mesh_ble_short_label(state->connected_address));
            mesh_ble_reset_link(state, "service discovery timed out");
            return;
        }
        if (!state->services_wait_logged) {
            inkwell_log_info("ble", "Link to %s is up; waiting for GATT service discovery",
                             state->connected_address);
            state->services_wait_logged = true;
        }
        return;
    }

    const int completed = mesh_ble_complete_connect(state);
    if (completed < 0 && completed != -EAGAIN) {
        mesh_ble_reset_link(state, "characteristic setup failed");
    }
}

/* Finds the characteristics and subscribes to FromNum: 0 once the link is up, -EAGAIN while the
   subscribe waits on the stack (poll_connecting() calls again), or the failure. */
static int mesh_ble_complete_connect(struct mesh_ble_transport_state *state) {
    const char *address = state->connected_address;

    if (!state->subscribe_pending) {
        /* The protocol says what to look for. The scan's tag only says what the radio
           advertised, and a radio that speaks something else shows up here as a missing
           characteristic. */
        const struct mesh_ble_profile *profile = mesh_protocol_ble_profile(&state->protocol);
        if (!mesh_ble_profile_usable(profile)) {
            inkwell_log_warn("ble", "protocol %s has no usable BLE profile",
                             mesh_protocol_name(&state->protocol));
            mesh_ble_set_error(state, MESH_STR_LINK_NOT_MESHTASTIC, mesh_ble_short_label(address));
            return -ENOTSUP;
        }
        struct mesh_ble_chars chars;
        const int found = mesh_ble_find_characteristics(&state->central, address, profile, &chars);
        if (found < 0) {
            inkwell_log_warn("ble", "%s does not expose the %s service characteristics (%d)",
                             address, profile->name, found);
            mesh_ble_set_error(state, MESH_STR_LINK_NOT_MESHTASTIC, mesh_ble_short_label(address));
            return found;
        }
        inkwell_log_debug("ble", "%s write %s", profile->name, chars.write);
        inkwell_log_debug("ble", "%s notify %s", profile->name, chars.notify);
        if (chars.read[0] != '\0') {
            inkwell_log_debug("ble", "%s read %s", profile->name, chars.read);
        }
        state->profile = profile;
        state->chars = chars;
        state->subscribe_pending = true;
    }

    const int result = inkwell_ble_subscribe(&state->central, state->chars.notify);
    if (result == -EAGAIN) {
        return -EAGAIN;
    }
    state->subscribe_pending = false;
    if (result < 0) {
        inkwell_log_warn("ble", "%s StartNotify failed (%d); is the node paired?",
                         state->profile->name, result);
        /* The overwhelmingly common cause, and the only one the user can act on: a node in PIN
           pairing mode has to be bonded with BlueZ out of band before its characteristics will
           notify. Say so instead of printing an errno. */
        if (result == -EACCES) {
            mesh_ble_set_error(state, MESH_STR_LINK_NEEDS_PAIRING, mesh_ble_short_label(address));
        } else if (result == -ENOTCONN) {
            /* BlueZ answers "Not Connected" instead of "Not paired" when the node has already
               torn the ACL down by the time StartNotify goes out - which is what an unpaired
               node in PIN mode does after a couple of refused attempts. Same fix either way. */
            mesh_ble_set_error(state, MESH_STR_LINK_DROPPED, mesh_ble_short_label(address));
        } else {
            mesh_ble_set_error(state, MESH_STR_LINK_SUBSCRIBE_FAILED, mesh_ble_short_label(address),
                               result);
        }
        return result;
    }

    state->link_state = MESH_BLE_LINK_CONNECTED;
    state->notifications_enabled = true;
    state->drain_pending = false;
    state->drain_retry_at_ms = 0U;
    state->drain_failures = 0U;
    state->drain_again = false;
    state->frames_received = 0U;
    state->bytes_received = 0U;
    inkwell_ble_process(&state->central);
    mesh_protocol_attach(&state->protocol, mesh_ble_session_send, state);
    int handshake_result = mesh_protocol_begin(&state->protocol);
    if (handshake_result < 0) {
        inkwell_log_warn("ble", "Failed to request config sync: %d", handshake_result);
    }
    inkwell_log_info("ble", "Connected to %s", address);
    /* The node may already have packets queued, and a FromNum notify can race the subscription. */
    mesh_ble_drain_from_radio(state);
    return 0;
}

/* The link to `address` has ended here; the next connect waits for the kernel to agree. */
static void mesh_ble_note_released(struct mesh_ble_transport_state *state, const char *address) {
    if (address == NULL || address[0] == '\0') {
        return;
    }
    inkwell_str_copy(state->released_address, sizeof state->released_address, address);
    state->released_at_ms = inkwell_time_monotonic_ms();
}

static void mesh_ble_reset_link(struct mesh_ble_transport_state *state, const char *reason) {
    if (state == NULL) {
        return;
    }
    inkwell_ble_read_cancel(&state->central);
    inkwell_ble_requests_cancel(&state->central);
    /* A Connect that never went out left nothing in the kernel to wait for. */
    if (state->connect_waiting) {
        state->link_address[0] = '\0';
    }
    mesh_ble_note_released(state, state->link_address);
    if (state->client_initialised && state->link_address[0] != '\0') {
        int result = inkwell_ble_disconnect(&state->central, state->link_address);
        if (result < 0) {
            inkwell_log_debug("ble", "Disconnect during link reset returned %d", result);
        }
    }
    if (state->connect_pending) {
        inkwell_ble_connect_cancel(&state->central);
    }
    state->link_state = MESH_BLE_LINK_DISCONNECTED;
    state->connect_pending = false;
    state->connect_waiting = false;
    state->subscribe_pending = false;
    state->next_link_poll_ms = 0U;
    /* Every way a link ends comes through here, which is why the scan hold is armed here rather
       than at the several call sites that would each have to remember to. */
    state->scan_resume_at_ms = inkwell_time_monotonic_ms() + state->scan_resume_grace_ms;
    state->notifications_enabled = false;
    state->drain_pending = false;
    state->drain_retry_at_ms = 0U;
    state->drain_failures = 0U;
    state->drain_again = false;
    state->connected_address[0] = '\0';
    state->link_address[0] = '\0';
    memset(&state->chars, 0, sizeof(state->chars));
    state->profile = NULL;
    mesh_protocol_detach(&state->protocol);
    mesh_ble_clear_write_queue(state);
    inkwell_log_info("ble", "Disconnected from %s radio (%s)", mesh_protocol_name(&state->protocol),
                     reason);
}

/* ---- pairing ---------------------------------------------------------------------------------
 *
 * BlueZ bonds; we only drive it and carry the PIN. The pairing itself is asynchronous twice
 * over - Device1.Pair does not answer until the bond is done, and the bond does not finish
 * until our agent has answered BlueZ's question - so both live in tick() rather than blocking
 * the loop. `pair_then_connect` is what makes one press of A on an unpaired node pair it and
 * then connect.
 */

static int mesh_ble_begin_pair(struct mesh_ble_transport_state *state, const char *address,
                               bool then_connect, bool attended) {
    if (state->adapter[0] == '\0') {
        return -EINVAL;
    }

    if (attended) {
        state->pair_needs_pin_address[0] = '\0';
    }

    /* PAIRING first, exactly as do_connect() commits to CONNECTING first: a bond needs the radio
       as much as a link does, and sync_discovery() reads link_state rather than being told. */
    state->link_state = MESH_BLE_LINK_PAIRING;
    mesh_ble_sync_discovery(state);
    int result = inkwell_ble_pair_begin(&state->central, address);
    if (result < 0) {
        state->link_state = MESH_BLE_LINK_DISCONNECTED;
        mesh_ble_set_error(state, MESH_STR_LINK_PAIRING_START_FAILED, mesh_ble_short_label(address),
                           result);
        return result;
    }

    state->pair_then_connect = then_connect;
    state->pair_attended = attended;
    state->pair_refused_pin = false;
    state->pair_sent_pin = false;
    state->pair_started_ms = inkwell_time_monotonic_ms();
    snprintf(state->pairing_address, sizeof(state->pairing_address), "%s", address);
    /* With the mock (and with a node that needs no PIN) this can already be done. */
    mesh_ble_poll_pairing(state);
    return 0;
}

/* Puts the link back down after a pairing that will not be continued. */
static void mesh_ble_end_pairing(struct mesh_ble_transport_state *state) {
    state->link_state = MESH_BLE_LINK_DISCONNECTED;
    state->pairing_address[0] = '\0';
    state->pair_then_connect = false;
    state->pair_attended = false;
    state->pair_started_ms = 0U;
}

/*
 * The agent's questions, answered from the loop rather than from the UI where they can be.
 * Three cases, and the first two are why this exists at all:
 *  - nobody asked for this bond (BlueZ started one behind a GATT operation): refuse it, or a
 *    PIN prompt appears over whatever the user was doing for a node they never picked;
 *  - an unattended bond (auto-connect on an unpaired node) cannot ask anyone for a PIN, so it
 *    refuses one and accepts the questions that need no human;
 *  - an attended bond leaves the question standing for the prompt the app raises from it.
 */
static void mesh_ble_service_agent(struct mesh_ble_transport_state *state) {
    struct inkwell_ble_agent_request request;
    if (state == NULL || !state->client_initialised ||
        !inkwell_ble_agent_request(&state->central, &request)) {
        return;
    }
    if (state->link_state != MESH_BLE_LINK_PAIRING) {
        inkwell_log_warn("ble", "Refusing a pairing request nobody asked for (%s)",
                         request.address);
        (void)inkwell_ble_agent_reject(&state->central);
        return;
    }
    if (state->pair_attended) {
        return; /* the UI is answering this one */
    }
    if (request.kind == INKWELL_BLE_AGENT_REQUEST_CONFIRM) {
        /* Just Works, which is what a node with no PIN set ends up in: nothing to ask. */
        (void)inkwell_ble_agent_confirm(&state->central);
        return;
    }
    inkwell_log_info("ble", "%s wants a PIN; connect to it from the Devices tab to enter one",
                     state->pairing_address);
    state->pair_refused_pin = true;
    snprintf(state->pair_needs_pin_address, sizeof(state->pair_needs_pin_address), "%s",
             state->pairing_address);
    (void)inkwell_ble_agent_reject(&state->central);
}

static void mesh_ble_poll_pairing(struct mesh_ble_transport_state *state) {
    if (state == NULL || state->link_state != MESH_BLE_LINK_PAIRING) {
        return;
    }

    mesh_ble_service_agent(state);

    int pair_result = 0;
    const int poll = inkwell_ble_pair_poll(&state->central, &pair_result);
    if (poll == 0) {
        /* The timeout is on BlueZ, not on the user: while the agent is holding a question the
           clock is stopped, or a PIN prompt left on screen would cancel itself. */
        struct inkwell_ble_agent_request request;
        if (inkwell_ble_agent_request(&state->central, &request)) {
            state->pair_started_ms = inkwell_time_monotonic_ms();
            return;
        }
        if (inkwell_time_monotonic_ms() - state->pair_started_ms >= MESH_BLE_PAIR_TIMEOUT_MS) {
            inkwell_log_warn("ble", "Pairing with %s timed out", state->pairing_address);
            mesh_ble_set_error(state, MESH_STR_LINK_PAIRING_TIMEOUT,
                               mesh_ble_short_label(state->pairing_address));
            inkwell_ble_pair_cancel(&state->central);
            mesh_ble_end_pairing(state);
        }
        return;
    }

    if (poll < 0 || pair_result < 0) {
        inkwell_log_warn("ble", "Pairing with %s failed (%d)", state->pairing_address, pair_result);
        if (state->pair_refused_pin) {
            /* We are the ones who said no: the node wanted a PIN and nobody was there to type
               it. Saying "wrong PIN" here would send the user looking for a typo. */
            mesh_ble_set_error(state, MESH_STR_LINK_NEEDS_PAIRING,
                               mesh_ble_short_label(state->pairing_address));
        } else {
            mesh_ble_set_error(state, MESH_STR_LINK_DETAIL,
                               mesh_ble_short_label(state->pairing_address),
                               inkcell_str(pair_result == -EACCES && state->pair_sent_pin
                                               ? MESH_STR_LINK_FAIL_WRONG_PIN
                                               : MESH_STR_LINK_FAIL_PAIRING));
        }
        inkwell_ble_pair_cancel(&state->central);
        mesh_ble_end_pairing(state);
        return;
    }

    /* Trusted is what keeps the next connect from needing the agent (and the PIN) again. */
    int trusted = inkwell_ble_set_trusted(&state->central, state->pairing_address, true);
    if (trusted < 0) {
        inkwell_log_debug("ble", "Could not mark %s trusted (%d)", state->pairing_address, trusted);
    }
    inkwell_log_info("ble", "Paired with %s", state->pairing_address);
    /* The bond was made over a link of its own, which the kernel still holds for a moment - and
       which would read as the last link stranded, and reset a controller mid-connection. */
    if (strcmp(state->released_address, state->pairing_address) == 0) {
        state->released_address[0] = '\0';
    }

    char address[sizeof(state->pairing_address)];
    snprintf(address, sizeof(address), "%s", state->pairing_address);
    const bool then_connect = state->pair_then_connect;
    mesh_ble_end_pairing(state);
    /* The Paired flag the UI shows comes from BlueZ, so re-read the list rather than guessing
       at it - and the connect below needs the node to still be in that list. */
    (void)mesh_ble_reload_devices(state);
    state->last_refresh_ms = inkwell_time_monotonic_ms();

    if (then_connect) {
        int result = mesh_ble_do_connect(state, address, false);
        if (result < 0 && result != -EALREADY && result != -EINPROGRESS) {
            inkwell_log_warn("ble", "Connect after pairing with %s failed (%d)", address, result);
        }
    }
}

int mesh_ble_transport_pair(struct mesh_transport *transport, const char *address) {
    if (transport == NULL || transport->state == NULL || address == NULL) {
        return -EINVAL;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    state->last_error[0] = '\0';
    if (!state->client_initialised || state->state != MESH_BLE_STATE_READY) {
        mesh_ble_set_error(state, MESH_STR_LINK_BT_NOT_READY);
        return -ENOTCONN;
    }
    if (state->link_state == MESH_BLE_LINK_PAIRING) {
        return strcmp(state->pairing_address, address) == 0 ? -EINPROGRESS : -EBUSY;
    }
    return mesh_ble_begin_pair(state, address, false, true);
}

int mesh_ble_transport_forget(struct mesh_transport *transport, const char *address) {
    if (transport == NULL || transport->state == NULL || address == NULL) {
        return -EINVAL;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (!state->client_initialised) {
        return -ENOTCONN;
    }

    /* Forgetting the node we are talking to would leave a link BlueZ no longer has a record
       of, so the link goes down first. */
    if (state->link_state != MESH_BLE_LINK_DISCONNECTED &&
        strcmp(state->connected_address, address) == 0) {
        (void)mesh_ble_transport_disconnect(transport);
    }
    if (state->link_state == MESH_BLE_LINK_PAIRING &&
        strcmp(state->pairing_address, address) == 0) {
        inkwell_ble_pair_cancel(&state->central);
        mesh_ble_end_pairing(state);
    }

    if (state->adapter[0] == '\0') {
        return -EINVAL;
    }
    int result = inkwell_ble_forget(&state->central, address);
    if (result < 0) {
        mesh_ble_set_error(state, MESH_STR_LINK_FORGET_FAILED, mesh_ble_short_label(address),
                           result);
        return result;
    }
    if (strcmp(address, state->pair_needs_pin_address) == 0) {
        state->pair_needs_pin_address[0] = '\0';
    }
    inkwell_log_info("ble", "Forgot %s", address);
    /* BlueZ has dropped its record; the node reappears on the next advertisement, unpaired. */
    (void)mesh_ble_reload_devices(state);
    state->last_refresh_ms = inkwell_time_monotonic_ms();
    return 0;
}

const char *mesh_ble_transport_pending_address(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    if (state->link_state == MESH_BLE_LINK_PAIRING) {
        return state->pairing_address[0] != '\0' ? state->pairing_address : NULL;
    }
    if (state->link_state == MESH_BLE_LINK_CONNECTING) {
        return state->connected_address[0] != '\0' ? state->connected_address : NULL;
    }
    return NULL;
}

bool mesh_ble_transport_is_pairing(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return false;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    return state->link_state == MESH_BLE_LINK_PAIRING;
}

bool mesh_ble_transport_pairing_request(struct mesh_transport *transport,
                                        struct mesh_ble_pairing_request *out) {
    if (transport == NULL || transport->state == NULL) {
        return false;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    struct inkwell_ble_agent_request request;
    if (!state->client_initialised || !inkwell_ble_agent_request(&state->central, &request)) {
        return false;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->kind = (uint8_t)request.kind;
        out->passkey = request.passkey;
        snprintf(out->address, sizeof(out->address), "%s",
                 request.address[0] != '\0' ? request.address : state->pairing_address);
        snprintf(out->label, sizeof(out->label), "%s", mesh_ble_short_label(out->address));
    }
    return true;
}

int mesh_ble_transport_submit_passkey(struct mesh_transport *transport, uint32_t passkey) {
    if (transport == NULL || transport->state == NULL) {
        return -EINVAL;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (!state->client_initialised) {
        return -ENOTCONN;
    }
    int result = inkwell_ble_agent_submit_passkey(&state->central, passkey);
    if (result == 0) {
        state->pair_sent_pin = true;
        /* BlueZ can take several seconds from here; the clock restarts now that it is its turn
           to work again. */
        state->pair_started_ms = inkwell_time_monotonic_ms();
        mesh_ble_poll_pairing(state);
    }
    return result;
}

int mesh_ble_transport_cancel_pairing(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return -EINVAL;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (!state->client_initialised) {
        return -ENOTCONN;
    }
    if (state->link_state != MESH_BLE_LINK_PAIRING) {
        (void)inkwell_ble_agent_reject(&state->central);
        return -ENOENT;
    }
    inkwell_log_info("ble", "Pairing with %s cancelled", state->pairing_address);
    inkwell_ble_pair_cancel(&state->central);
    mesh_ble_end_pairing(state);
    return 0;
}

int mesh_ble_transport_check_link(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return -EINVAL;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (!state->client_initialised || state->link_state != MESH_BLE_LINK_CONNECTED ||
        state->link_address[0] == '\0') {
        return -ENOTCONN;
    }

    bool connected = true;
    int result = inkwell_ble_device_connected(&state->central, state->link_address, &connected);
    if (result < 0) {
        /* -EAGAIN is the request saying "asked, not answered yet", which is what every poll
           before the reply lands returns; the answer arrives at a later poll. Logging it as a
           failure put a line in the log every two seconds for the whole life of a link and
           buried the reads that actually did fail. */
        if (result != -EAGAIN) {
            inkwell_log_debug("ble", "Could not read Device1.Connected: %d", result);
        }
        return result;
    }
    if (connected) {
        return 1;
    }
    inkwell_log_warn("ble", "BlueZ reports %s disconnected", state->connected_address);
    mesh_ble_reset_link(state, "link dropped");
    return 0;
}

int mesh_ble_transport_disconnect(struct mesh_transport *transport) {
    if (transport == NULL) {
        return -EINVAL;
    }

    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    if (state->link_state == MESH_BLE_LINK_PAIRING) {
        /* Nothing is connected yet, but the user asking to stop still has to stop it. */
        inkwell_ble_pair_cancel(&state->central);
        mesh_ble_end_pairing(state);
        return 0;
    }
    if (state->link_state == MESH_BLE_LINK_DISCONNECTED) {
        return -ENOTCONN;
    }
    if (state->link_state == MESH_BLE_LINK_CONNECTING) {
        /* The ACL is up at the controller even though GATT setup never finished, so this has
           to go through the same teardown rather than just forgetting the attempt. */
        mesh_ble_reset_link(state, "requested");
        state->scan_resume_at_ms = 0U;
        return 0;
    }

    int result = inkwell_ble_disconnect(&state->central, state->link_address);
    if (result < 0) {
        return result;
    }
    mesh_ble_note_released(state, state->link_address);
    state->link_address[0] = '\0'; /* already disconnected; reset_link must not repeat it */
    mesh_ble_reset_link(state, "requested");
    /* The hold exists to keep the scan out of an imminent reconnect's way, and nothing is coming
       back after a disconnect the user asked for - they are on their way to the device list. */
    state->scan_resume_at_ms = 0U;
    return 0;
}

struct mesh_ble_transport_stats mesh_ble_transport_stats(struct mesh_transport *transport) {
    struct mesh_ble_transport_stats stats = {0U, 0U};
    if (transport == NULL || transport->state == NULL) {
        return stats;
    }

    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    stats.frames_received = state->frames_received;
    stats.bytes_received = state->bytes_received;
    return stats;
}

bool mesh_ble_transport_is_connecting(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return false;
    }
    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    return state->link_state == MESH_BLE_LINK_CONNECTING;
}

const char *mesh_ble_transport_connected_address(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }

    const struct mesh_ble_transport_state *state =
        (const struct mesh_ble_transport_state *)transport->state;
    if (state->link_state != MESH_BLE_LINK_CONNECTED || state->connected_address[0] == '\0') {
        return NULL;
    }
    return state->connected_address;
}

struct mesh_session *mesh_ble_transport_session(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }
    struct mesh_ble_transport_state *state = (struct mesh_ble_transport_state *)transport->state;
    return state->protocol.self == &state->own_session ? &state->own_session : NULL;
}

const struct mesh_radio_settings *mesh_ble_transport_settings(struct mesh_transport *transport) {
    return mesh_session_settings(mesh_ble_transport_session(transport));
}

int mesh_ble_transport_refresh_settings(struct mesh_transport *transport) {
    struct mesh_session *session = mesh_ble_transport_session(transport);
    return session != NULL ? mesh_session_refresh_settings(session) : -EINVAL;
}

int mesh_ble_transport_write_settings(struct mesh_transport *transport,
                                      const struct mesh_admin_request *write) {
    struct mesh_session *session = mesh_ble_transport_session(transport);
    return session != NULL ? mesh_session_write_settings(session, write) : -EINVAL;
}

int mesh_ble_transport_send_packet(struct mesh_transport *transport, const uint8_t *packet,
                                   size_t len) {
    struct mesh_session *session = mesh_ble_transport_session(transport);
    return session != NULL ? mesh_session_send_packet(session, packet, len) : -EINVAL;
}

int mesh_ble_transport_send_text(struct mesh_transport *transport, uint32_t dest, uint8_t channel,
                                 const char *text, bool want_ack, uint32_t *out_packet_id) {
    struct mesh_session *session = mesh_ble_transport_session(transport);
    if (session == NULL) {
        return -EINVAL;
    }
    return mesh_session_send_text(session, dest, channel, text, want_ack, out_packet_id);
}

const struct mesh_message_log *mesh_ble_transport_messages(struct mesh_transport *transport) {
    return mesh_session_messages(mesh_ble_transport_session(transport));
}

void mesh_ble_transport_handshake_status(struct mesh_transport *transport,
                                         struct mesh_handshake_status *out) {
    if (out == NULL) {
        return;
    }
    const struct mesh_session *session = mesh_ble_transport_session(transport);
    if (session == NULL) {
        memset(out, 0, sizeof *out);
        return;
    }
    *out = session->handshake;
    if (out->node_count > MESH_SESSION_MAX_NODES) {
        out->node_count = MESH_SESSION_MAX_NODES;
    }
    if (out->channel_count > MESH_SESSION_MAX_CHANNELS) {
        out->channel_count = MESH_SESSION_MAX_CHANNELS;
    }
}

struct mesh_transport *mesh_ble_transport(void) {
    static struct mesh_ble_transport_state state;
    static struct mesh_transport transport = {
        .name = "ble",
        .state = &state,
        .ops = &k_ble_ops,
    };
    return &transport;
}
