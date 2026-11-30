#pragma once

/*
 * A radio inside the program the client runs in.
 *
 * On a handheld that is the radio - a T-Deck whose firmware runs a Tern node on one task and this
 * client on another - there is no Bluetooth, no cable and no socket between the two: the radio
 * is a pair of queues in the same memory. The firmware describes them here, and the client speaks
 * to the radio over them as it would over any link, one whole frame at a time, as Bluetooth
 * delivers one (no stream framing).
 *
 * The client owns none of it. It is handed the calls and a descriptor; the firmware owns the
 * queues, the radio and when either goes away.
 *
 * The radio speaks Tern's companion protocol: a Tern node is the one radio a firmware hosts
 * beside the client today (the node's tern_node.h), and the app binds Tern to every link when a
 * host link is configured.
 */

#include "mesh/transport/transport.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mesh_host_link {
    void *ctx;
    /*
     * Hands one frame to the radio: 0, or a negative errno - -EAGAIN when it cannot take one now.
     * It must queue the frame and return: an answer delivered from inside this call would arrive
     * while the protocol is still sending the request, which it is not written to take.
     */
    int (*send)(void *ctx, const uint8_t *frame, size_t len);
    /* The next frame from the radio into `out`: its length, 0 when none is waiting, or a negative
       errno. */
    int (*receive)(void *ctx, uint8_t *out, size_t cap);
    /*
     * A descriptor the client's loop waits on, readable when the radio may have frames for it -
     * an eventfd the radio's side writes, on ESP-IDF. Each time it is, the transport calls
     * clear() and then receive() until it says none is waiting: cleared first, so that a frame
     * queued while the others are taken signals it again rather than waiting for the next.
     */
    int fd;
    /* Optional: makes `fd` stop being readable. */
    void (*clear)(void *ctx);
    /* What the client calls the radio where it names a link: "built-in", say. */
    const char *name;
};

/*
 * The transport over `link`, which is copied. Up as soon as it is started: it begins the bound
 * protocol's conversation (Tern's HELLO) at once, and again whenever the protocol says the radio
 * has gone silent. One per program; a second call replaces the first's link.
 */
struct mesh_transport *mesh_host_transport(const struct mesh_host_link *link);

/* Whether `transport` is the host link, and whether it is up. */
bool mesh_host_transport_is(const struct mesh_transport *transport);
bool mesh_host_transport_connected(const struct mesh_transport *transport);
/* The link's name, as mesh_app_connected_identifier() reports a link: NULL when it is down. */
const char *mesh_host_transport_name(const struct mesh_transport *transport);

#ifdef __cplusplus
}
#endif
