#define _POSIX_C_SOURCE 200809L

/*
 * The host link (mesh/transport/host.h): a radio inside the program, reached through calls it hands
 * in. The radio here is a pair of arrays and a pipe for its descriptor, and the protocol a fake
 * that records what it was sent and can be told to go silent - so what is held is the link's own
 * part: it begins the conversation when it starts, clears its descriptor before it takes frames,
 * delivers each whole frame to the protocol, and begins again when the radio stops answering.
 */

#include "framework/mesh_test.h"

#include "inkwell/base/fd.h"
#include "inkwell/runtime/loop.h"
#include "mesh/core/protocol.h"
#include "mesh/transport/host.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ the radio */

struct fake_radio {
    int pipe[2];
    uint8_t sent[4][16]; /* what the client handed it */
    size_t sent_len[4];
    size_t sent_count;
    uint8_t waiting[4][16]; /* what it has for the client */
    size_t waiting_len[4];
    size_t waiting_count;
    size_t taken;
    size_t clears;
    size_t receives_before_clear;
};

static int radio_send(void *ctx, const uint8_t *frame, size_t len) {
    struct fake_radio *radio = ctx;
    if (radio->sent_count == 4U || len > sizeof radio->sent[0]) {
        return -EAGAIN;
    }
    memcpy(radio->sent[radio->sent_count], frame, len);
    radio->sent_len[radio->sent_count++] = len;
    return 0;
}

static int radio_receive(void *ctx, uint8_t *out, size_t cap) {
    struct fake_radio *radio = ctx;
    if (radio->clears == 0U) {
        radio->receives_before_clear += 1U;
    }
    if (radio->taken == radio->waiting_count) {
        return 0;
    }
    const size_t len = radio->waiting_len[radio->taken];
    if (len > cap) {
        return -EMSGSIZE;
    }
    memcpy(out, radio->waiting[radio->taken++], len);
    return (int)len;
}

static void radio_clear(void *ctx) {
    struct fake_radio *radio = ctx;
    uint8_t drain[8];
    while (read(radio->pipe[0], drain, sizeof drain) > 0) {
    }
    radio->clears += 1U;
}

/* A frame for the client, and the descriptor made readable for it. */
static void radio_tell(struct fake_radio *radio, const uint8_t *frame, size_t len) {
    memcpy(radio->waiting[radio->waiting_count], frame, len);
    radio->waiting_len[radio->waiting_count++] = len;
    const uint8_t one = 1U;
    (void)write(radio->pipe[1], &one, 1);
}

/* ------------------------------------------------------------------ the protocol */

struct fake_protocol {
    mesh_protocol_send_fn send;
    void *send_ctx;
    size_t begins;
    size_t frames;
    uint8_t last[16];
    size_t last_len;
    bool silent;
};

static void fake_attach(void *self, mesh_protocol_send_fn send, void *send_ctx) {
    struct fake_protocol *fake = self;
    fake->send = send;
    fake->send_ctx = send_ctx;
}

static void fake_detach(void *self) {
    struct fake_protocol *fake = self;
    fake->send = NULL;
    fake->send_ctx = NULL;
    fake->silent = false; /* the detach a dropped link does is what clears silence */
}

static const uint8_t k_hello[] = {0x01U, 0x01U, 0x14U};

static int fake_begin(void *self) {
    struct fake_protocol *fake = self;
    fake->begins += 1U;
    return fake->send != NULL ? fake->send(fake->send_ctx, k_hello, sizeof k_hello, 0U) : -ENOTCONN;
}

static void fake_receive(void *self, const uint8_t *frame, size_t len) {
    struct fake_protocol *fake = self;
    fake->frames += 1U;
    fake->last_len = len < sizeof fake->last ? len : sizeof fake->last;
    memcpy(fake->last, frame, fake->last_len);
}

static bool fake_silent(const void *self) { return ((const struct fake_protocol *)self)->silent; }

static const struct mesh_protocol_ops k_fake_ops = {
    .name = "fake",
    .attach = fake_attach,
    .detach = fake_detach,
    .begin = fake_begin,
    .receive = fake_receive,
    .silent = fake_silent,
};

/* ------------------------------------------------------------------ the fixture */

struct host_fixture {
    struct inkwell_loop loop;
    struct fake_radio radio;
    struct fake_protocol fake;
    struct mesh_transport *transport;
};

static bool host_fixture_open(struct host_fixture *f) {
    memset(f, 0, sizeof *f);
    if (pipe(f->radio.pipe) != 0) {
        return false;
    }
    /* Not blocking, as an eventfd is: the clear drains until there is nothing left. */
    for (int i = 0; i < 2; ++i) {
        if (inkwell_fd_set_nonblocking_cloexec(f->radio.pipe[i]) != 0) {
            return false;
        }
    }
    if (inkwell_loop_init(&f->loop) != 0) {
        return false;
    }
    const struct mesh_host_link link = {
        .ctx = &f->radio,
        .send = radio_send,
        .receive = radio_receive,
        .fd = f->radio.pipe[0],
        .clear = radio_clear,
        .name = "built-in",
    };
    f->transport = mesh_host_transport(&link);
    const struct mesh_protocol protocol = {&k_fake_ops, &f->fake};
    f->transport->ops->set_protocol(f->transport, &protocol);
    return true;
}

static void host_fixture_close(struct host_fixture *f) {
    f->transport->ops->stop(f->transport);
    /* Unbound as well: the transport is the program's one, and the fake is on this case's stack,
       so the next case's set_protocol() would detach it after it is gone. */
    f->transport->ops->set_protocol(f->transport, NULL);
    inkwell_loop_shutdown(&f->loop);
    (void)close(f->radio.pipe[0]);
    (void)close(f->radio.pipe[1]);
}

/* ------------------------------------------------------------------ the cases */

MESH_TEST_CASE(host_link_begins_the_conversation_when_it_starts, unit) {
    struct host_fixture f;
    MESH_TEST_FAIL_IF(!host_fixture_open(&f), "fixture");
    const struct mesh_app_config config = mesh_app_config_default();
    MESH_TEST_FAIL_IF_CLEANUP(f.transport->ops->start(f.transport, &config, &f.loop) != 0,
                              host_fixture_close(&f), "the host link did not start");
    MESH_TEST_FAIL_IF_CLEANUP(f.fake.begins != 1U || f.radio.sent_count != 1U ||
                                  f.radio.sent_len[0] != sizeof k_hello ||
                                  memcmp(f.radio.sent[0], k_hello, sizeof k_hello) != 0,
                              host_fixture_close(&f), "the first frame did not reach the radio");
    MESH_TEST_FAIL_IF_CLEANUP(!mesh_host_transport_connected(f.transport) ||
                                  strcmp(mesh_host_transport_name(f.transport), "built-in") != 0,
                              host_fixture_close(&f), "a started host link is not up");
    host_fixture_close(&f);
    record_success(test_name);
}

MESH_TEST_CASE(host_link_clears_its_descriptor_then_delivers_every_frame, unit) {
    struct host_fixture f;
    MESH_TEST_FAIL_IF(!host_fixture_open(&f), "fixture");
    const struct mesh_app_config config = mesh_app_config_default();
    MESH_TEST_FAIL_IF_CLEANUP(f.transport->ops->start(f.transport, &config, &f.loop) != 0,
                              host_fixture_close(&f), "the host link did not start");
    static const uint8_t info[] = {0x42U, 0x01U, 0x14U, 0x00U};
    static const uint8_t news[] = {0x60U, 0x00U};
    radio_tell(&f.radio, info, sizeof info);
    radio_tell(&f.radio, news, sizeof news);
    (void)inkwell_loop_run(&f.loop, 0);
    MESH_TEST_FAIL_IF_CLEANUP(f.radio.receives_before_clear != 0U || f.radio.clears == 0U,
                              host_fixture_close(&f),
                              "frames were taken before the descriptor was cleared");
    MESH_TEST_FAIL_IF_CLEANUP(f.fake.frames != 2U || f.fake.last_len != sizeof news ||
                                  memcmp(f.fake.last, news, sizeof news) != 0,
                              host_fixture_close(&f), "not every frame reached the protocol");
    host_fixture_close(&f);
    record_success(test_name);
}

MESH_TEST_CASE(host_link_begins_again_when_the_radio_goes_silent, unit) {
    struct host_fixture f;
    MESH_TEST_FAIL_IF(!host_fixture_open(&f), "fixture");
    const struct mesh_app_config config = mesh_app_config_default();
    MESH_TEST_FAIL_IF_CLEANUP(f.transport->ops->start(f.transport, &config, &f.loop) != 0,
                              host_fixture_close(&f), "the host link did not start");
    f.transport->ops->tick(f.transport);
    MESH_TEST_FAIL_IF_CLEANUP(f.fake.begins != 1U, host_fixture_close(&f),
                              "an answering radio was greeted again");
    f.fake.silent = true;
    f.transport->ops->tick(f.transport);
    MESH_TEST_FAIL_IF_CLEANUP(f.fake.begins != 2U || f.radio.sent_count != 2U || f.fake.silent,
                              host_fixture_close(&f),
                              "a silent radio was not detached and greeted again");
    host_fixture_close(&f);
    record_success(test_name);
}

MESH_TEST_CASE(host_link_refuses_to_send_once_stopped, unit) {
    struct host_fixture f;
    MESH_TEST_FAIL_IF(!host_fixture_open(&f), "fixture");
    const struct mesh_app_config config = mesh_app_config_default();
    MESH_TEST_FAIL_IF_CLEANUP(f.transport->ops->start(f.transport, &config, &f.loop) != 0,
                              host_fixture_close(&f), "the host link did not start");
    mesh_protocol_send_fn send = f.fake.send;
    void *send_ctx = f.fake.send_ctx;
    f.transport->ops->stop(f.transport);
    MESH_TEST_FAIL_IF_CLEANUP(f.fake.send != NULL, host_fixture_close(&f),
                              "a stopped link left the protocol attached");
    MESH_TEST_FAIL_IF_CLEANUP(send(send_ctx, k_hello, sizeof k_hello, 0U) != -ENOTCONN,
                              host_fixture_close(&f), "a stopped link still sent");
    MESH_TEST_FAIL_IF_CLEANUP(mesh_host_transport_connected(f.transport) ||
                                  mesh_host_transport_name(f.transport) != NULL,
                              host_fixture_close(&f), "a stopped link still reads as up");
    host_fixture_close(&f);
    record_success(test_name);
}

MESH_TEST_CASE(host_link_without_its_calls_does_not_start, unit) {
    struct inkwell_loop loop;
    MESH_TEST_FAIL_IF(inkwell_loop_init(&loop) != 0, "loop");
    const struct mesh_host_link incomplete = {.fd = -1, .name = "nothing"};
    struct mesh_transport *transport = mesh_host_transport(&incomplete);
    const struct mesh_app_config config = mesh_app_config_default();
    const int started = transport->ops->start(transport, &config, &loop);
    inkwell_loop_shutdown(&loop);
    MESH_TEST_FAIL_IF(started != -EINVAL, "a link with no calls or descriptor started");
    MESH_TEST_FAIL_IF(mesh_host_transport(NULL) != NULL, "a NULL link made a transport");
    record_success(test_name);
}
