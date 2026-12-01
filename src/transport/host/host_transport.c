/*
 * The host link (mesh/transport/host.h): a radio inside the program, reached through calls the
 * program hands in.
 *
 * Simpler than every other link because there is nothing to find and nothing to lose: no scan, no
 * pairing, no socket that can close under it. It is up from start() until stop(), and what can go
 * wrong is the conversation - the radio stops answering - which the protocol reports as silence,
 * and which is answered as a link that dropped is: detach, attach, and begin again.
 *
 * It has no Meshtastic session of its own to fall back on, unlike the stream links. A host link
 * exists only where an application put a radio beside the client, and that application binds the
 * protocol its radio speaks; until it has, a frame from the radio has nowhere to go and is dropped.
 */
#include "mesh/transport/host.h"

#include "inkwell/base/log.h"
#include "inkwell/base/time.h"
#include "mesh/core/protocol.h"
#include "mesh/i18n/strings.h"

#include <errno.h>
#include <string.h>

#define MESH_HOST_FRAME_MAX 256U

struct mesh_host_transport_state {
    struct mesh_host_link link;
    struct mesh_protocol protocol;
    struct inkwell_loop *loop;
    bool watching;
    bool up;
};

static int mesh_host_send(void *ctx, const uint8_t *frame, size_t len, uint32_t frame_id) {
    (void)frame_id;
    struct mesh_host_transport_state *state = (struct mesh_host_transport_state *)ctx;
    if (state == NULL || !state->up || state->link.send == NULL) {
        return -ENOTCONN;
    }
    return state->link.send(state->link.ctx, frame, len);
}

/* The conversation begun again, as after any link that dropped: the protocol forgets what it
   was waiting for and opens with its first frame. */
static void mesh_host_begin(struct mesh_host_transport_state *state) {
    if (!mesh_protocol_bound(&state->protocol)) {
        return;
    }
    mesh_protocol_detach(&state->protocol);
    mesh_protocol_attach(&state->protocol, mesh_host_send, state);
    const int begun = mesh_protocol_begin(&state->protocol);
    if (begun < 0) {
        inkwell_log_warn("host", "the radio did not take the first frame: %d", begun);
    }
}

static int mesh_host_on_ready(int fd, uint32_t events, void *userdata) {
    (void)fd;
    (void)events;
    struct mesh_host_transport_state *state = (struct mesh_host_transport_state *)userdata;
    if (state->link.clear != NULL) {
        state->link.clear(state->link.ctx);
    }
    uint8_t frame[MESH_HOST_FRAME_MAX];
    for (;;) {
        const int got = state->link.receive(state->link.ctx, frame, sizeof frame);
        if (got <= 0) {
            if (got < 0) {
                inkwell_log_warn("host", "a frame from the radio could not be taken: %d", got);
            }
            break;
        }
        if (mesh_protocol_bound(&state->protocol)) {
            mesh_protocol_receive(&state->protocol, frame, (size_t)got);
        }
    }
    return 0;
}

static int mesh_host_start(struct mesh_transport *transport, const struct mesh_app_config *config,
                           struct inkwell_loop *loop) {
    (void)config;
    if (transport == NULL || transport->state == NULL || loop == NULL) {
        return -EINVAL;
    }
    struct mesh_host_transport_state *state = (struct mesh_host_transport_state *)transport->state;
    if (state->link.send == NULL || state->link.receive == NULL || state->link.fd < 0) {
        return -EINVAL;
    }
    state->loop = loop;
    const int added =
        inkwell_loop_add_fd(loop, state->link.fd, INKWELL_LOOP_IN, mesh_host_on_ready, state);
    if (added < 0) {
        return added;
    }
    state->watching = true;
    state->up = true;
    inkwell_log_info("host", "Link to %s up", state->link.name != NULL ? state->link.name : "-");
    mesh_host_begin(state);
    return 0;
}

static void mesh_host_stop(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    struct mesh_host_transport_state *state = (struct mesh_host_transport_state *)transport->state;
    if (state->watching && state->loop != NULL) {
        (void)inkwell_loop_remove_fd(state->loop, state->link.fd);
    }
    state->watching = false;
    state->up = false;
    mesh_protocol_detach(&state->protocol);
    state->loop = NULL;
}

static const char *mesh_host_status(const struct mesh_transport *transport) {
    return mesh_host_transport_connected(transport) ? inkcell_str(MESH_STR_TRANSPORT_CONNECTED)
                                                    : inkcell_str(MESH_STR_TRANSPORT_UNAVAILABLE);
}

static void mesh_host_tick(struct mesh_transport *transport) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    struct mesh_host_transport_state *state = (struct mesh_host_transport_state *)transport->state;
    if (!state->up || !mesh_protocol_bound(&state->protocol)) {
        return;
    }
    mesh_protocol_tick(&state->protocol, inkwell_time_monotonic_ms());
    if (mesh_protocol_silent(&state->protocol)) {
        inkwell_log_warn("host", "%s stopped answering; starting the conversation again",
                         state->link.name != NULL ? state->link.name : "the radio");
        mesh_host_begin(state);
    }
}

static void mesh_host_set_protocol(struct mesh_transport *transport,
                                   const struct mesh_protocol *protocol) {
    if (transport == NULL || transport->state == NULL) {
        return;
    }
    struct mesh_host_transport_state *state = (struct mesh_host_transport_state *)transport->state;
    mesh_protocol_detach(&state->protocol);
    state->protocol = protocol != NULL ? *protocol : (struct mesh_protocol){NULL, NULL};
    /* Bound while up - the app binds the radio's protocol after the registry started - so the
       conversation begins now rather than at the next silence. */
    if (state->up) {
        mesh_host_begin(state);
    }
}

static const struct mesh_transport_ops k_host_ops = {
    .start = mesh_host_start,
    .stop = mesh_host_stop,
    .status = mesh_host_status,
    .tick = mesh_host_tick,
    .set_protocol = mesh_host_set_protocol,
};

/* Zeroed, so .bss: see mesh_tcp_transport() for why a link's state is not initialised here. */
static struct mesh_host_transport_state g_state;
static struct mesh_transport g_transport = {.name = "host", .state = &g_state, .ops = &k_host_ops};

struct mesh_transport *mesh_host_transport(const struct mesh_host_link *link) {
    if (link == NULL) {
        return NULL;
    }
    g_state.link = *link;
    return &g_transport;
}

bool mesh_host_transport_is(const struct mesh_transport *transport) {
    return transport != NULL && transport == &g_transport;
}

bool mesh_host_transport_connected(const struct mesh_transport *transport) {
    return mesh_host_transport_is(transport) && g_state.up;
}

const char *mesh_host_transport_name(const struct mesh_transport *transport) {
    return mesh_host_transport_connected(transport) ? g_state.link.name : NULL;
}
