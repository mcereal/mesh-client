#pragma once

/*
 * A panel the program the client runs in draws itself.
 *
 * On a handheld whose firmware owns the display - an ESP32 with an SPI panel and no framebuffer -
 * the firmware supplies the UI backend (struct inkcell_backend, as mesh_app_config.host_ui) and
 * the client hands that backend's init() this context: what draws a frame, and where the
 * device's presses go. The backend presents frames the way inkcell's headless one does - a
 * capture page rendered with `app`, then pushed to the panel - and reads its own keys, so the
 * client opens no input of its own.
 */

#include "inkcell/ui/fb_draw.h"
#include "inkcell/ui/key.h"
#include "inkwell/runtime/loop.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mesh_app_host_ui {
    /* What draws the frame: install it with inkcell_fb_set_app() on the backend's draw state. The
       backend owns what it points at from then on, and closing that draw state frees it; a
       backend that never installs it calls app->close(NULL, app->ctx) at shutdown instead. */
    const struct inkcell_fb_app *app;
    /* The client's loop: the one thread the backend's input sources - an interrupt's eventfd, a
       keyboard's poll timer - are registered on, so a key reaches on_key() on the client's own. */
    struct inkwell_loop *loop;
    /* A d-pad direction or a face button, as a window's keyboard reports one: while a field takes
       text, only START (submit), X (delete) and B (back) mean anything. */
    void (*on_key)(void *userdata, enum inkcell_key key);
    /* Text typed on a keyboard, UTF-8, while a field takes it (text_active()). */
    void (*on_text)(void *userdata, const char *utf8);
    /* Whether a field is taking text: a keyboard's letters are text then, and keys otherwise. */
    bool (*text_active)(void *userdata);
    /* Asks for a frame: something only the backend knows of changed (it was resized, say). */
    void (*request_frame)(void *userdata);
    void *userdata;
};

#ifdef __cplusplus
}
#endif
