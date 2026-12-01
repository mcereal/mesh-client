#pragma once

#include "mesh/core/message.h"
#include "mesh/core/radio_settings.h"
#include "mesh/core/session.h"
#include "mesh/transport/ble_gatt.h"
#include "mesh/transport/transport.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mesh_transport *mesh_ble_transport(void);
const struct inkwell_ble_device *mesh_ble_transport_devices(struct mesh_transport *transport,
                                                            size_t *count);
size_t mesh_ble_transport_get_devices(struct mesh_transport *transport,
                                      struct inkwell_ble_device *out, size_t capacity);
size_t mesh_ble_transport_refresh_devices(struct mesh_transport *transport);
/* The GATT profile `address` was found advertising in the last listing - which protocol that
   radio speaks - or NULL when it is not in the listing. The link itself connects under the
   bound protocol's profile, not this one; this is what lets a caller choose the protocol. */
const struct mesh_ble_profile *mesh_ble_transport_device_profile(struct mesh_transport *transport,
                                                                 const char *address);
/*
 * What the last scan heard, for the stretch the scan is held down.
 *
 * A link holds discovery off (see mesh_ble_sync_discovery()), and BlueZ drops every RSSI the
 * moment it stops, so the listing above says `in_range = false` about the radio beside the one
 * we are on. That is the stack's answer to "heard in the current scan", which there is none of,
 * and it is the answer auto-connect needs; it is not the answer a screen should give about where
 * a radio is. These are that second answer.
 *
 * held: discovery is off after having run at least once, so a missing reading says nothing
 * about range. Never true before the first scan, when a missing reading means "not heard yet".
 * last_heard: `address` was heard by a running scan, at *rssi - while the scan is held, by the
 * last one that ran; while it runs, within the last few seconds, which is what carries a row
 * across the gaps between advertisements and the first seconds of a resumed scan.
 */
bool mesh_ble_transport_scan_held(struct mesh_transport *transport);
bool mesh_ble_transport_last_heard(struct mesh_transport *transport, const char *address,
                                   int16_t *rssi);
/* Connects to a node BlueZ already holds a bond for (or one that needs none). An unpaired
   node in PIN mode gets as far as GATT and then fails on StartNotify: bonding is deliberate,
   so it is not started from here. This is the path auto-connect uses. */
int mesh_ble_transport_connect(struct mesh_transport *transport, const char *address);
/* The same, but bonds first when the node is not paired - one press of connect covering both,
   for a connect the user actually asked for. Returns 0 with the link in `pairing` when that is
   what it started, and the PIN prompt follows from mesh_ble_transport_pairing_request(). Never
   call it for an automatic connect: it would raise a PIN prompt nobody asked for. */
int mesh_ble_transport_connect_and_pair(struct mesh_transport *transport, const char *address);
/* Drops whatever is up, coming up, or pairing. -ENOTCONN when nothing was. */
int mesh_ble_transport_disconnect(struct mesh_transport *transport);

/*
 * Pairing, from inside the app. BlueZ does the bonding; we register an org.bluez.Agent1 for it
 * to ask questions on, and these are how the UI answers them. The one that matters on a
 * Meshtastic node is the six-digit PIN it shows on its own screen while pairing.
 */
struct mesh_ble_pairing_request {
    uint8_t kind;                          /* enum inkwell_ble_agent_request_kind */
    char address[INKWELL_BLE_ADDRESS_MAX]; /* the node the stack is bonding with */
    char label[16];                        /* its short form, e.g. "6D:DA", for a one-line prompt */
    uint32_t passkey; /* CONFIRM only: the number to check against the node's screen */
};

/* Bonds without connecting afterwards. */
int mesh_ble_transport_pair(struct mesh_transport *transport, const char *address);
/* Adapter1.RemoveDevice: drops the bond entirely, which is the fix when the node's PIN has
   changed under a bond BlueZ still thinks is good. Disconnects first if it is the live link. */
int mesh_ble_transport_forget(struct mesh_transport *transport, const char *address);
bool mesh_ble_transport_is_pairing(struct mesh_transport *transport);
/* The node the link is being brought up on (pairing or connecting), NULL when idle. The
   connected address stays NULL until GATT is wired, so this is the only way for the Devices
   tab to mark the row it is working on. */
const char *mesh_ble_transport_pending_address(struct mesh_transport *transport);
/* True while BlueZ is blocked on a question for the user (the PIN prompt's whole reason to
   exist). Poll it each turn; it clears itself once answered, cancelled or timed out. */
bool mesh_ble_transport_pairing_request(struct mesh_transport *transport,
                                        struct mesh_ble_pairing_request *out);
/* Answers a pending request with the digits the user typed. */
int mesh_ble_transport_submit_passkey(struct mesh_transport *transport, uint32_t passkey);
/* Rejects a pending request and abandons the pairing. */
int mesh_ble_transport_cancel_pairing(struct mesh_transport *transport);

struct mesh_ble_transport_stats {
    size_t frames_received;
    size_t bytes_received;
};

struct mesh_ble_transport_stats mesh_ble_transport_stats(struct mesh_transport *transport);
/* Queue one frame (raw, unframed) for the connected radio, as one GATT write. */
int mesh_ble_transport_send_packet(struct mesh_transport *transport, const uint8_t *packet,
                                   size_t len);
const char *mesh_ble_transport_connected_address(struct mesh_transport *transport);
/* True between a successful Device1.Connect and the end of GATT service discovery; the link
   is neither usable nor reported by mesh_ble_transport_connected_address() yet. */
bool mesh_ble_transport_is_connecting(struct mesh_transport *transport);

/* Asks BlueZ whether the device is still connected. BlueZ does not push a disconnect to us
   (we only watch characteristic properties), so tick() calls this every couple of seconds
   while linked. Returns 1 when the link is up, 0 when it was found down and has been reset
   (queued messages are marked failed), a negative errno when the question could not be asked.
   Exposed for tests. */
int mesh_ble_transport_check_link(struct mesh_transport *transport);

/* Encode and queue a TEXT_MESSAGE_APP packet for the connected node, and record it in the
   message log as outbound. Pass MESH_MESSAGE_BROADCAST_ADDR to broadcast on `channel`.
   want_ack is ignored for broadcasts, which the mesh never acks directly. On success the
   assigned packet id is stored in *out_packet_id (may be NULL) so the caller can watch for
   the delivery result. Returns -ENOTCONN when no node is connected. */
int mesh_ble_transport_send_text(struct mesh_transport *transport, uint32_t dest, uint8_t channel,
                                 const char *text, bool want_ack, uint32_t *out_packet_id);

/* Borrowed view of the inbox/outbox ring. Valid until the next transport tick. */
const struct mesh_message_log *mesh_ble_transport_messages(struct mesh_transport *transport);

/* The session this link feeds: handshake, node cache, message log and radio settings. The
   functions below are conveniences over it for callers that only hold the transport. */
struct mesh_session *mesh_ble_transport_session(struct mesh_transport *transport);

/* The session's handshake, its counts clamped to the session's tables, into `out` - which a
   caller provides because the record is ~180 KB, too large to hand back on a handheld's stack. */
void mesh_ble_transport_handshake_status(struct mesh_transport *transport,
                                         struct mesh_handshake_status *out);

/* Borrowed view of the connected radio's configuration (Config/ModuleConfig sections,
   owner, metadata, admin session). Reset with the handshake on every (re)connect. Valid
   until the next transport tick. */
const struct mesh_radio_settings *mesh_ble_transport_settings(struct mesh_transport *transport);

/* Re-reads every section the Settings tab shows through the admin path, one request per
   tick. Returns the number of requests queued, -ENOTCONN when no node is connected. */
int mesh_ble_transport_refresh_settings(struct mesh_transport *transport);

/* Queues one settings write (a SET_* request with its payload filled in; see
   mesh_radio_settings_queue_write) behind a passkey refresh and ahead of a read-back. The
   result arrives through the settings' writes_acked/writes_failed counters. Returns the
   number of requests queued, -ENOTCONN without a connected radio, -ENOSPC when the queue is
   full, -EINVAL for anything but a write. */
int mesh_ble_transport_write_settings(struct mesh_transport *transport,
                                      const struct mesh_admin_request *write);

#ifdef __cplusplus
}
#endif
