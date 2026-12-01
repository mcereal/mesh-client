#ifndef _GNU_SOURCE /* a build that defines it already (ESP-IDF does) keeps its own */
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "inkwell/base/log.h"
#include "inkwell/base/text.h"
#include "inkwell/base/time.h"

#include "mesh/i18n/strings.h"
#include "mesh/transport/serial.h"

#include "mesh/core/config.h"
#include "mesh/proto/stream_framing.h"
#include "mesh/transport/stream_link.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Rescan of sysfs from tick() is rate limited; a hotplugged node shows up within this. */
#define MESH_SERIAL_SCAN_INTERVAL_MS 3000U
/*
 * The radio may be asleep, and its own frame parser may be mid-packet from whatever was on the
 * port before us. The Meshtastic clients send a run of bare START2 bytes, which cannot complete
 * a frame and so forces a resync, then pause before the first real packet. Which byte that is,
 * and whether a protocol wants the burst at all, is its framing's `wake_byte`.
 */
#define MESH_SERIAL_WAKE_BYTES 32U
#define MESH_SERIAL_WAKE_SETTLE_MS 100U
/* How long the generic driver gets to publish a tty after the bind. It has always been well
   under this on the Brick; past it the node is not going to get one. */
#define MESH_SERIAL_BIND_TIMEOUT_MS 1000U

enum mesh_serial_state {
    MESH_SERIAL_STATE_DISABLED = 0,
    MESH_SERIAL_STATE_IDLE,
    MESH_SERIAL_STATE_READY,
};

enum mesh_serial_link_state {
    MESH_SERIAL_LINK_DISCONNECTED = 0,
    /* The bind is in and the tty has not appeared yet; `connected` is the port it is for. */
    MESH_SERIAL_LINK_BINDING,
    MESH_SERIAL_LINK_WAKING,
    MESH_SERIAL_LINK_CONNECTED,
};

struct mesh_serial_transport_state {
    enum mesh_serial_state state;
    enum mesh_serial_link_state link_state;
    struct inkwell_loop *loop;
    struct inkwell_serial_port_info devices[MESH_SERIAL_MAX_DEVICES];
    size_t device_count;
    uint64_t last_scan_ms;

    /* The descriptor, the frame parser and the outbound queue: everything about this link
       that a TCP link does identically. See mesh/transport/stream_link.h. */
    struct mesh_stream_link link;
    struct inkwell_serial_port_info connected;
    uint64_t wake_done_at_ms;
    uint64_t bind_deadline_ms;

    /* The conversation itself. The link attaches to it once the port is awake. `protocol` is
       what the code uses; `own_session` is the Meshtastic session it falls back to when nothing
       was handed in (tests, --list-devices), and is unused otherwise. */
    struct mesh_session own_session;
    struct mesh_protocol protocol;
    /* Why the last connect attempt failed, in words, waiting to be shown once. */
    char last_error[MESH_TRANSPORT_ERROR_MAX];
};

/* Records a failure for the UI to pick up. First one wins until it is read. */
/* As in the BLE transport: a catalog id rather than a format string, so the one place a
   transport writes text a person reads cannot be handed an English sentence. */
static void mesh_serial_set_error(struct mesh_serial_transport_state *state, inkcell_str_id text,
                                  ...) {
    if (state == NULL || state->last_error[0] != '\0') {
        return;
    }
    va_list args;
    va_start(args, text);
    (void)inkcell_str_vformat(state->last_error, sizeof state->last_error, text, args);
    va_end(args);
}

static const char *mesh_serial_state_to_string(enum mesh_serial_state state) {
    switch (state) {
    case MESH_SERIAL_STATE_DISABLED:
        return inkcell_str(MESH_STR_TRANSPORT_DISABLED);
    case MESH_SERIAL_STATE_IDLE:
        return inkcell_str(MESH_STR_TRANSPORT_NO_PORTS);
    case MESH_SERIAL_STATE_READY:
        return inkcell_str(MESH_STR_TRANSPORT_RUNNING);
    }
    return inkcell_str(MESH_STR_TRANSPORT_UNKNOWN);
}

static void mesh_serial_reset_link(struct mesh_serial_transport_state *state, const char *reason);
static size_t mesh_serial_scan_internal(struct mesh_serial_transport_state *state);
static int mesh_serial_open_port(struct mesh_transport *transport,
                                 struct mesh_serial_transport_state *state,
                                 const struct inkwell_serial_port_info *device);

/* ------------------------------------------------------------------ send */

/*
 * The link reports a failed write and stops; deciding what that means is this transport's job,
 * and what it means here is that the cable went away mid-packet.
 */
static int mesh_serial_session_send(void *ctx, const uint8_t *packet, size_t len,
                                    uint32_t packet_id) {
    struct mesh_serial_transport_state *state = (struct mesh_serial_transport_state *)ctx;
    if (state == NULL) {
        return -ENOTCONN;
    }
    const int result = mesh_stream_link_send(&state->link, packet, len, packet_id);
    if (result == -EIO) {
        mesh_serial_reset_link(state, "write failed");
    }
    return result;
}

/* ------------------------------------------------------------------ read path */

int mesh_serial_transport_pump(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return -EINVAL;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;

    const int result = mesh_stream_link_pump(&state->link);
    if (result == -ENOTCONN) {
        /* A tty does not normally report EOF; the node was unplugged. */
        mesh_serial_reset_link(state, "port closed");
    } else if (result == -EIO) {
        mesh_serial_reset_link(state, "read failed");
    }
    return result;
}

static int mesh_serial_fd_callback(int fd, uint32_t events, void *userdata) {
    (void)fd;
    struct mesh_transport *transport = (struct mesh_transport *)userdata;
    if (transport == NULL || transport->state == NULL) {
        return 0;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;

    if ((events & (uint32_t)(INKWELL_LOOP_ERR | INKWELL_LOOP_HUP)) != 0U) {
        mesh_serial_reset_link(state, "port hung up");
        return 0;
    }
    if ((events & (uint32_t)INKWELL_LOOP_OUT) != 0U) {
        if (mesh_stream_link_flush(&state->link) == -EIO) {
            mesh_serial_reset_link(state, "write failed");
            return 0;
        }
    }
    if ((events & (uint32_t)INKWELL_LOOP_IN) != 0U) {
        (void)mesh_serial_transport_pump(transport);
    }
    return 0;
}

/* ------------------------------------------------------------------ link */

static void mesh_serial_reset_link(struct mesh_serial_transport_state *state, const char *reason) {
    if (state == NULL || state->link_state == MESH_SERIAL_LINK_DISCONNECTED) {
        return;
    }
    char port[sizeof state->connected.path];
    snprintf(port, sizeof port, "%s",
             state->connected.path[0] != '\0' ? state->connected.path : "port");
    state->link_state = MESH_SERIAL_LINK_DISCONNECTED;
    state->wake_done_at_ms = 0U;
    state->bind_deadline_ms = 0U;
    mesh_protocol_detach(&state->protocol);
    /* Unwatches and closes the descriptor, resets the parser, and marks whatever was still
       queued FAILED in the message log - the three things this used to do by hand. */
    mesh_stream_link_close(&state->link);
    memset(&state->connected, 0, sizeof state->connected);
    inkwell_log_info("serial", "Disconnected from %s (%s)", port, reason);
}

/* Matches a sysfs interface id ("1-1:1.1") or a device node ("/dev/ttyUSB0"). */
static struct inkwell_serial_port_info *
mesh_serial_find_device(struct mesh_serial_transport_state *state, const char *identifier) {
    for (size_t i = 0; i < state->device_count; ++i) {
        struct inkwell_serial_port_info *device = &state->devices[i];
        if (strcmp(device->id, identifier) == 0) {
            return device;
        }
        if (device->path[0] != '\0' && strcmp(device->path, identifier) == 0) {
            return device;
        }
    }
    return NULL;
}

int mesh_serial_transport_connect(struct mesh_transport *transport, const char *identifier) {
    if (transport == NULL || transport->state == NULL || identifier == NULL ||
        identifier[0] == '\0') {
        return -EINVAL;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    /* A new attempt supersedes whatever the last one failed with. */
    state->last_error[0] = '\0';

    if (state->state == MESH_SERIAL_STATE_DISABLED) {
        mesh_serial_set_error(state, MESH_STR_LINK_USB_DISABLED);
        return -ENODEV;
    }
    if (state->link_state != MESH_SERIAL_LINK_DISCONNECTED) {
        return -EBUSY;
    }

    struct inkwell_serial_port_info *device = mesh_serial_find_device(state, identifier);
    if (device == NULL) {
        mesh_serial_scan_internal(state);
        device = mesh_serial_find_device(state, identifier);
    }
    if (device == NULL) {
        inkwell_log_warn("serial", "No USB serial port matches '%s'", identifier);
        mesh_serial_set_error(state, MESH_STR_LINK_USB_GONE);
        return -ENODEV;
    }

    /*
     * A bootloader is not a radio. It presents a CDC pair like the firmware it replaced - same
     * device, often the same product string - so everything below would work: the bind would
     * take, the tty would appear, DTR would go out, and the handshake would then be asked of
     * something that speaks no protobuf and will never answer. What the frame shows for that is
     * a connected radio with the progress bar turning forever, which is the one state a link is
     * not allowed to have. Refuse here rather than at the callers: auto-connect and a press in
     * the Devices tab both arrive through this function.
     */
    if (!mesh_serial_device_is_radio(device)) {
        inkwell_log_info("serial", "%s (%04x:%04x) is in its bootloader, not running firmware",
                         device->name, device->vendor_id, device->product_id);
        mesh_serial_set_error(state, MESH_STR_LINK_USB_BOOTLOADER, device->name);
        return -ENOTSUP;
    }

    /*
     * On the Brick the node has no driver until we ask for one, and no tty until it binds -
     * usually at once, and otherwise on a later tick: the bind answers -EAGAIN rather than
     * sleeping on the loop, and the tick asks again until the deadline.
     */
    if (!device->bound || device->path[0] == '\0') {
        state->connected = *device;
        const int bind_result = inkwell_serial_bind(&state->connected);
        if (bind_result == -EAGAIN) {
            state->link_state = MESH_SERIAL_LINK_BINDING;
            state->bind_deadline_ms = inkwell_time_monotonic_ms() + MESH_SERIAL_BIND_TIMEOUT_MS;
            return 0;
        }
        const struct inkwell_serial_port_info bound = state->connected;
        memset(&state->connected, 0, sizeof state->connected);
        if (bind_result < 0) {
            mesh_serial_set_error(state, MESH_STR_LINK_USB_NO_DRIVER, device->name, bind_result);
            return bind_result;
        }
        *device = bound;
    }
    return mesh_serial_open_port(transport, state, device);
}

/* The port has its tty: open it, assert DTR and start waking the radio. */
static int mesh_serial_open_port(struct mesh_transport *transport,
                                 struct mesh_serial_transport_state *state,
                                 const struct inkwell_serial_port_info *device) {
    const int fd = inkwell_serial_open(device->path, MESH_SERIAL_BAUD);
    if (fd < 0) {
        inkwell_log_warn("serial", "Cannot open %s: %s", device->path, strerror(-fd));
        mesh_serial_set_error(state, MESH_STR_LINK_USB_OPEN_FAILED, device->path, strerror(-fd));
        return fd;
    }
    state->connected = *device;

    /*
     * The node discards its output until the host sets the CDC line state. The generic
     * usbserial driver cannot do that, so it goes out of band through usbfs; a real tty driver
     * takes the normal TIOCMBIS.
     */
    if (device->needs_line_state) {
        const int line_result = inkwell_serial_set_line_state(device, true, true);
        if (line_result < 0) {
            inkwell_log_warn("serial", "%s: could not assert DTR (%s); the node may stay silent",
                             device->path, strerror(-line_result));
        }
    } else {
        const int dtr_result = inkwell_serial_set_dtr(fd, true);
        if (dtr_result < 0 && dtr_result != -ENOTTY && dtr_result != -EINVAL) {
            inkwell_log_debug("serial", "%s: TIOCMBIS failed (%s)", device->path,
                              strerror(-dtr_result));
        }
    }

    /* The link takes the descriptor from here, parser and queue reset with it. */
    const int opened = mesh_stream_link_open(&state->link, fd, MESH_STREAM_LINK_FILE, state->loop,
                                             mesh_serial_fd_callback, transport);
    if (opened < 0) {
        inkwell_log_warn("serial", "Cannot watch %s: %d", device->path, opened);
        inkwell_serial_close(fd);
        memset(&state->connected, 0, sizeof state->connected);
        return opened;
    }

    const struct mesh_stream_framing *framing = mesh_protocol_stream_framing(&state->protocol);
    const bool wants_wake = framing != NULL && framing->wake_byte >= 0;
    if (wants_wake) {
        uint8_t wake[MESH_SERIAL_WAKE_BYTES];
        memset(wake, framing->wake_byte, sizeof wake);
        if (mesh_stream_link_write_raw(&state->link, wake, sizeof wake) < 0) {
            inkwell_log_debug("serial", "%s: wake write failed (%s)", device->path,
                              strerror(errno));
        }
    }

    /* WAKING either way, so the conversation always starts from tick() and never from inside
       the connect call - a protocol with no burst just has no settle to wait out. */
    state->link_state = MESH_SERIAL_LINK_WAKING;
    state->wake_done_at_ms =
        inkwell_time_monotonic_ms() + (wants_wake ? MESH_SERIAL_WAKE_SETTLE_MS : 0U);
    inkwell_log_info("serial", "Opened %s (%s); waking the radio", device->path, device->name);
    return 0;
}

/* Runs while BINDING: asks for the tty again, and gives up at the deadline. */
static void mesh_serial_finish_bind(struct mesh_transport *transport,
                                    struct mesh_serial_transport_state *state) {
    int result = inkwell_serial_bind(&state->connected);
    if (result == -EAGAIN && inkwell_time_monotonic_ms() < state->bind_deadline_ms) {
        return;
    }
    if (result == -EAGAIN) {
        inkwell_log_warn("serial", "No tty appeared for %s after %u ms", state->connected.id,
                         MESH_SERIAL_BIND_TIMEOUT_MS);
        result = -ENODEV;
    }
    const struct inkwell_serial_port_info device = state->connected;
    /* Back to where a connect starts, quietly: nothing was opened, so there is nothing to
       report as a disconnect. */
    state->link_state = MESH_SERIAL_LINK_DISCONNECTED;
    state->bind_deadline_ms = 0U;
    memset(&state->connected, 0, sizeof state->connected);
    if (result < 0) {
        mesh_serial_set_error(state, MESH_STR_LINK_USB_NO_DRIVER, device.name, result);
        return;
    }
    /* The scan's copy learns the tty too, so the next connect need not bind again. */
    struct inkwell_serial_port_info *listed = mesh_serial_find_device(state, device.id);
    if (listed != NULL) {
        *listed = device;
    }
    (void)mesh_serial_open_port(transport, state, &device);
}

/* Runs while WAKING: once the radio has had its moment, start the conversation. */
static void mesh_serial_finish_wake(struct mesh_serial_transport_state *state) {
    if (state->link_state != MESH_SERIAL_LINK_WAKING ||
        inkwell_time_monotonic_ms() < state->wake_done_at_ms) {
        return;
    }

    state->link_state = MESH_SERIAL_LINK_CONNECTED;
    mesh_protocol_attach(&state->protocol, mesh_serial_session_send, state);
    const int handshake = mesh_protocol_begin(&state->protocol);
    if (handshake < 0) {
        inkwell_log_warn("serial", "Failed to request config sync: %d", handshake);
        mesh_serial_set_error(state, MESH_STR_LINK_USB_NO_ANSWER, state->connected.path);
        mesh_serial_reset_link(state, "handshake failed");
        return;
    }
    inkwell_log_info("serial", "Connected to %s", state->connected.path);
}

int mesh_serial_transport_disconnect(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return -EINVAL;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    if (state->link_state == MESH_SERIAL_LINK_DISCONNECTED) {
        return -ENOTCONN;
    }
    mesh_serial_reset_link(state, "requested");
    return 0;
}

/* ------------------------------------------------------------------ discovery */

static size_t mesh_serial_scan_internal(struct mesh_serial_transport_state *state) {
    state->device_count = inkwell_serial_scan(state->devices, MESH_SERIAL_MAX_DEVICES);
    if (state->state != MESH_SERIAL_STATE_DISABLED) {
        state->state = state->device_count > 0U ? MESH_SERIAL_STATE_READY : MESH_SERIAL_STATE_IDLE;
    }
    return state->device_count;
}

size_t mesh_serial_transport_refresh_devices(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return 0U;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    state->last_scan_ms = inkwell_time_monotonic_ms();
    return mesh_serial_scan_internal(state);
}

const struct inkwell_serial_port_info *
mesh_serial_transport_devices(struct mesh_transport *transport, size_t *count) {
    if (transport == NULL || transport->state == NULL) {
        if (count != NULL) {
            *count = 0U;
        }
        return NULL;
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    if (count != NULL) {
        *count = state->device_count;
    }
    return state->devices;
}

size_t mesh_serial_transport_get_devices(struct mesh_transport *transport,
                                         struct inkwell_serial_port_info *out, size_t capacity) {
    if (out == NULL || capacity == 0U) {
        return 0U;
    }
    size_t count = 0U;
    const struct inkwell_serial_port_info *devices =
        mesh_serial_transport_devices(transport, &count);
    if (devices == NULL) {
        return 0U;
    }
    if (count > capacity) {
        count = capacity;
    }
    for (size_t i = 0; i < count; ++i) {
        out[i] = devices[i];
    }
    return count;
}

/* ------------------------------------------------------------------ transport ops */

static void mesh_serial_tick(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    if (state->state == MESH_SERIAL_STATE_DISABLED) {
        return;
    }

    const uint64_t now = inkwell_time_monotonic_ms();

    if (state->link_state == MESH_SERIAL_LINK_BINDING) {
        mesh_serial_finish_bind(transport, state);
    } else if (state->link_state == MESH_SERIAL_LINK_WAKING) {
        mesh_serial_finish_wake(state);
    } else if (state->link_state == MESH_SERIAL_LINK_CONNECTED) {
        if (mesh_stream_link_flush(&state->link) == -EIO) {
            mesh_serial_reset_link(state, "write failed");
        } else {
            mesh_protocol_tick(&state->protocol, now);
            if (mesh_protocol_silent(&state->protocol)) {
                mesh_serial_reset_link(state, "radio stopped answering");
            }
        }
    }

    /* Only rescan while idle: a live link holds the port, and sysfs will not change under it. */
    if (state->link_state == MESH_SERIAL_LINK_DISCONNECTED &&
        now - state->last_scan_ms >= MESH_SERIAL_SCAN_INTERVAL_MS) {
        state->last_scan_ms = now;
        mesh_serial_scan_internal(state);
    }
}

static int mesh_serial_start(struct mesh_transport *transport, const struct mesh_app_config *config,
                             struct inkwell_loop *loop) {
    if (transport == NULL || config == NULL || transport->state == NULL) {
        return -EINVAL;
    }

    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    /* The injected protocol outlives a restart; everything else is cleared. */
    const struct mesh_protocol injected = state->protocol;
    const bool keep = mesh_protocol_bound(&injected) && injected.self != &state->own_session;
    memset(state, 0, sizeof *state);
    state->loop = loop;
    state->link_state = MESH_SERIAL_LINK_DISCONNECTED;
    /* The app hands every link the same protocol; standalone (tests, --list-devices) each link
       falls back to a Meshtastic session of its own and initialises it here. */
    if (keep) {
        state->protocol = injected;
    } else {
        mesh_session_init(&state->own_session);
        state->protocol = mesh_session_protocol(&state->own_session);
    }
    mesh_stream_link_init(&state->link, "serial", &state->protocol);

    if (!config->enable_serial) {
        inkwell_log_info("serial", "Serial transport disabled by configuration");
        state->state = MESH_SERIAL_STATE_DISABLED;
        return 0;
    }

    state->state = MESH_SERIAL_STATE_IDLE;
    const size_t found = mesh_serial_scan_internal(state);
    state->last_scan_ms = inkwell_time_monotonic_ms();
    if (found == 0U) {
        inkwell_log_info("serial",
                         "No USB serial ports found; watching for a node to be plugged in");
    } else {
        for (size_t i = 0; i < found; ++i) {
            const struct inkwell_serial_port_info *device = &state->devices[i];
            inkwell_log_info("serial", "Found %s (%04x:%04x) at %s%s%s", device->name,
                             device->vendor_id, device->product_id,
                             device->bound ? device->path : "(unbound)",
                             device->needs_line_state ? ", needs DTR over usbfs" : "",
                             mesh_serial_device_is_radio(device) ? "" : ", in its bootloader");
        }
    }

    return 0;
}

static void mesh_serial_stop(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    mesh_serial_reset_link(state, "shutting down");
    mesh_stream_link_close(&state->link);
    state->device_count = 0U;
    state->loop = NULL;
    state->state = MESH_SERIAL_STATE_IDLE;
}

static const char *mesh_serial_status(const struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return inkcell_str(MESH_STR_TRANSPORT_UNAVAILABLE);
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    switch (state->link_state) {
    case MESH_SERIAL_LINK_BINDING:
    case MESH_SERIAL_LINK_WAKING:
        return inkcell_str(MESH_STR_TRANSPORT_CONNECTING);
    case MESH_SERIAL_LINK_CONNECTED:
        return inkcell_str(MESH_STR_TRANSPORT_CONNECTED);
    case MESH_SERIAL_LINK_DISCONNECTED:
        break;
    }
    return mesh_serial_state_to_string(state->state);
}

static void mesh_serial_set_protocol(struct mesh_transport *transport,
                                     const struct mesh_protocol *protocol) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    state->protocol = protocol != NULL ? *protocol : (struct mesh_protocol){NULL, NULL};
    mesh_stream_link_set_protocol(&state->link, &state->protocol);
}

static bool mesh_serial_take_error(struct mesh_transport *transport, char *out, size_t out_len) {
    if (transport == NULL || transport->state == NULL || out == NULL || out_len == 0U) {
        return false;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    if (state->last_error[0] == '\0') {
        return false;
    }
    snprintf(out, out_len, "%s", state->last_error);
    state->last_error[0] = '\0';
    return true;
}

static const struct mesh_transport_ops k_serial_ops = {
    .start = mesh_serial_start,
    .stop = mesh_serial_stop,
    .status = mesh_serial_status,
    .tick = mesh_serial_tick,
    .set_protocol = mesh_serial_set_protocol,
    .take_error = mesh_serial_take_error,
};

/* ------------------------------------------------------------------ accessors */

const char *mesh_serial_transport_connected_port(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    if (state->link_state != MESH_SERIAL_LINK_CONNECTED || state->connected.path[0] == '\0') {
        return NULL;
    }
    return state->connected.path;
}

int mesh_serial_transport_touch_bootloader(struct mesh_transport *transport) {
    const struct inkwell_serial_port_info *const connected =
        mesh_serial_transport_connected_device(transport);
    if (connected == NULL || connected->path[0] == '\0') {
        return -ENOTCONN;
    }
    /* A port on the generic usbserial driver (the Brick's native-USB boards) is not a CDC tty:
       neither its rate nor its DTR reaches the device through termios. Both go through usbfs
       instead, in the order the bootloader reads them - the rate, then DTR falling. */
    if (connected->needs_line_state) {
        const struct inkwell_serial_port_info device = *connected;
        (void)mesh_serial_transport_disconnect(transport);
        int result = inkwell_serial_set_line_coding(&device, MESH_SERIAL_TOUCH_BAUD);
        if (result == 0) {
            result = inkwell_serial_set_line_state(&device, false, false);
        }
        if (result < 0) {
            inkwell_log_warn("serial", "The 1200-baud touch on %s through usbfs failed: %s",
                             device.path, strerror(-result));
            return result;
        }
        inkwell_log_info("serial", "Touched %s at %u baud through usbfs for its bootloader",
                         device.path, MESH_SERIAL_TOUCH_BAUD);
        return 0;
    }
    char path[sizeof connected->path];
    inkwell_str_copy(path, sizeof path, connected->path);
    /* The link's descriptor first: a second open of one tty shares its line settings with the
       first, and the rate is the whole message. */
    (void)mesh_serial_transport_disconnect(transport);
    const int fd = inkwell_serial_open(path, MESH_SERIAL_TOUCH_BAUD);
    if (fd < 0) {
        inkwell_log_warn("serial", "Could not reopen %s at %u baud: %s", path,
                         MESH_SERIAL_TOUCH_BAUD, strerror(-fd));
        return fd;
    }
    /* The rate set again explicitly, since an open's termios constant is not every platform's
       last word on a CDC port's line coding; then DTR down, which is the touch. */
    int result = inkwell_serial_set_baud(fd, MESH_SERIAL_TOUCH_BAUD);
    if (result == 0) {
        result = inkwell_serial_set_lines(fd, false, false);
    }
    inkwell_serial_close(fd);
    if (result < 0) {
        inkwell_log_warn("serial", "The 1200-baud touch on %s failed: %s", path, strerror(-result));
        return result;
    }
    inkwell_log_info("serial", "Touched %s at %u baud for its bootloader", path,
                     MESH_SERIAL_TOUCH_BAUD);
    return 0;
}

const struct inkwell_serial_port_info *
mesh_serial_transport_connected_device(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    return state->link_state == MESH_SERIAL_LINK_CONNECTED ? &state->connected : NULL;
}

const char *mesh_serial_transport_connected_id(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    if (state->link_state != MESH_SERIAL_LINK_CONNECTED || state->connected.id[0] == '\0') {
        return NULL;
    }
    return state->connected.id;
}

bool mesh_serial_transport_is_connecting(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return false;
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    return state->link_state == MESH_SERIAL_LINK_BINDING ||
           state->link_state == MESH_SERIAL_LINK_WAKING;
}

struct mesh_serial_transport_stats mesh_serial_transport_stats(struct mesh_transport *transport) {
    struct mesh_serial_transport_stats stats = {0U, 0U, 0U};
    if (transport == NULL || transport->state == NULL) {
        return stats;
    }
    const struct mesh_serial_transport_state *state =
        (const struct mesh_serial_transport_state *)transport->state;
    const struct mesh_stream_link_stats link = mesh_stream_link_stats(&state->link);
    stats.frames_received = link.frames_received;
    stats.bytes_received = link.bytes_received;
    stats.junk_bytes = link.junk_bytes;
    return stats;
}

struct mesh_session *mesh_serial_transport_session(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return NULL;
    }
    struct mesh_serial_transport_state *state =
        (struct mesh_serial_transport_state *)transport->state;
    return state->protocol.self == &state->own_session ? &state->own_session : NULL;
}

void mesh_serial_transport_handshake_status(struct mesh_transport *transport,
                                            struct mesh_handshake_status *out) {
    if (out == NULL) {
        return;
    }
    const struct mesh_session *session = mesh_serial_transport_session(transport);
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

struct mesh_transport *mesh_serial_transport(void) {
    /* The descriptor reads as closed before start() calls mesh_stream_link_init(): a zeroed
       struct would have fd 0, which is stdin and is very much open. Set on first use rather than
       by an initializer, which would put the whole state - a Meshtastic session - in .data: see
       mesh_tcp_transport(). */
    static struct mesh_serial_transport_state state;
    static bool state_ready;
    if (!state_ready) {
        state.link.stream.fd = -1;
        state_ready = true;
    }
    static struct mesh_transport transport = {
        .name = "serial",
        .state = &state,
        .ops = &k_serial_ops,
    };
    return &transport;
}
