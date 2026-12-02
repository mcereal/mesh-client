/*
 * What this client hands inkcell, and the two questions it answers that a snapshot cannot.
 *
 * inkcell owns the panel: the pages, the flip, the damage and the clock. It calls up into here
 * once a frame, with a snapshot it treats as an opaque pointer. Everything that knows what a
 * Meshtastic client is about is on this side of that call.
 *
 * The two facts pushed down are the ones no snapshot carries, because both are about the
 * *previous* frame rather than about the present one:
 *
 *   - Which way the reader moved. A snapshot says where they are; only something that remembers
 *     where they were can tell an entrance from an exit, and what counts as "further in" is this
 *     client's tab order and screen stack rather than anything a UI toolkit could know.
 *   - Which theme they chose. The app publishes it in the client info and the backend adopts it
 *     on the next frame, rather than anything reaching in to push at it - which is what keeps a
 *     frame a function of the snapshot.
 */

#include "fb_internal.h"

#include "mesh/ui/backends/fb.h"
#include "mesh/ui/backends/fb_capture.h"
#include "mesh/ui/store.h"
#include "mesh/utils/crash.h"

#include "inkwell/runtime/crash.h"

#include "inkcell/ui/density.h"
#include "inkcell/ui/widgets/focus.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

struct fb_app *fb_app_of(const struct inkcell_draw_state *state) {
    return state != NULL ? (struct fb_app *)state->app.ctx : NULL;
}

static void fb_app_render(struct inkcell_draw_state *state, const void *snapshot_ptr, void *ctx) {
    const struct mesh_ui_snapshot *const snapshot = (const struct mesh_ui_snapshot *)snapshot_ptr;
    struct fb_app *const app = (struct fb_app *)ctx;
    if (state == NULL || snapshot == NULL || app == NULL) {
        return;
    }

    /*
     * The installed map packs, when the snapshot says they are not the ones open. Here rather
     * than at backend start, because inkcell starts the backend and there is no call up into
     * this client that has the state before the first frame - and here is also where a download
     * finishing, or a pack being deleted, reaches the renderer. 0 leaves a capture's own packs
     * alone.
     */
    const uint32_t packs = snapshot->settings.client.map_packs_revision;
    if (packs != 0U && packs != app->map_packs_revision) {
        app->map_packs_revision = packs;
        fb_basemap_open_default(state);
    }

    /* A key the control socket pressed shows the cursor, as a key of the window's own does. */
    const uint32_t driven = snapshot->settings.client.driven_presses;
    if (driven != app->driven_presses) {
        app->driven_presses = driven;
        (void)inkcell_fb_set_cursor_hidden(state, false);
    }

    /* The theme the snapshot names, if this build knows it and is not already drawing with it. */
    (void)inkcell_fb_state_set_theme_by_id(state, snapshot->settings.client.theme);

    /*
     * And the text size, a whole glyph step either side of the size the frame would otherwise
     * have. After the theme, because a theme switch brings that theme's scale with it.
     * MESHCLIENT_FB_SCALE, or a capture's `scale` line, is kept as it stands - which is also
     * what keeps every capture drawing at the size its scene asked for. A window sized for its
     * display is pinned too, but by the backend, so the step is taken from what it chose.
     */
    const int step = (int)snapshot->settings.client.text_size * INKCELL_SCALE(1);
    if (!state->scale_pinned) {
        /* The size the theme would draw at on this panel: its body as a length when the panel's
           density is known, as inkcell_fb_state_set_theme() works it out, and the theme's own
           pixel scale only when it is not. Taking the pixel scale regardless drew a 2.8" panel
           at the Brick's size - twice what its density asks for. */
        const int fitted = inkcell_scale_for_dp(state->theme->metrics.body_dp, state->ppi,
                                                inkcell_fb_font(state)->height);
        app->text_base = inkcell_theme_clamp_scale(state->theme, fitted);
    } else if (snapshot->settings.client.text_size_from_env) {
        app->text_base = 0;
    } else if (app->text_base == 0 || state->scale != app->text_applied) {
        app->text_base = state->scale;
    }
    if (app->text_base > 0) {
        const int wanted = inkcell_theme_clamp_scale(state->theme, app->text_base + step);
        if (wanted != state->scale) {
            inkcell_fb_state_set_theme(state, state->theme, wanted);
        }
        app->text_applied = state->scale;
    }

    /* The form factor, for a crash report: what size this frame is being laid out for. */
    if (state->surface.width != app->noted_width || state->surface.height != app->noted_height ||
        state->scale != app->noted_scale) {
        app->noted_width = state->surface.width;
        app->noted_height = state->surface.height;
        app->noted_scale = state->scale;
        char screen[48];
        (void)snprintf(screen, sizeof screen, "%ux%u@%d", (unsigned)state->surface.width,
                       (unsigned)state->surface.height, state->scale);
        inkwell_crash_note(MESH_CRASH_NOTE_SCREEN, screen);
    }

    /*
     * The move, worked out here because the comparison is about this client's places.
     *
     * First sight adopts, the rule the animation table follows for an id it has not seen: a
     * screen that slid in on the frame the client came up would be announcing itself rather than
     * reporting a move.
     *
     * The route *under the layers*, because what is drawn over a screen is not a move: the two
     * questions, a node's verbs and a message's faces all arrive on layers of their own over
     * the body they are about, and a body that slid out from under an arriving panel would be
     * two things travelling at once. Everything else that asks where the user is still wants
     * the whole route.
     */
    struct mesh_ui_route route;
    fb_body_route(state, snapshot, &route);
    if (!app->route_valid) {
        app->route = route;
        app->route_valid = true;
    } else {
        const enum inkcell_transition move = fb_render_split_pair(state, &app->route, &route)
                                                 ? INKCELL_TRANSITION_NONE
                                                 : mesh_ui_route_move(&app->route, &route);
        app->route = route;
        inkcell_fb_transition_begin(state, move);
    }

    fb_render_snapshot(state, snapshot);
}

static bool fb_app_pending(void *ctx) {
    const struct fb_app *const app = (const struct fb_app *)ctx;
    if (app == NULL) {
        return false;
    }
    /* A tile still to decode and a body still travelling are the same answer to inkcell's
       question - the next frame will show something this one could not - and neither is an
       entry in the animation table. See `scrolling` on struct fb_app. */
    return app->scrolling || (app->basemap != NULL && app->basemap->pending);
}

static void fb_app_frame_begin(void *ctx) {
    struct fb_app *const app = (struct fb_app *)ctx;
    if (app != NULL && app->basemap != NULL) {
        app->basemap->pending = false;
    }
}

/*
 * Drops everything this client hung off the backend's state.
 *
 * Called on shutdown, and again whenever a memo has to go - a reference render, a geometry
 * change. Both caches are this client's: a thread cache is laid-out message threads and a
 * render cache is a drawn screen, and neither is a thing a UI toolkit could have an opinion
 * about. inkcell keeps the two slots because the state is what a renderer is handed.
 *
 * The basemap goes too, and it has to go through the state rather than through `ctx`, because
 * closing a pack is what fb_basemap_close() does and it is written against the state like
 * everything else in fb_map.c.
 */
static void fb_app_drop_caches(struct inkcell_draw_state *state, void *ctx) {
    (void)ctx;
    if (state == NULL) {
        return;
    }
    fb_thread_cache_free(state);
    fb_render_cache_free(state);
}

/*
 * Teardown: the memos, and the pack the memos were drawn over.
 *
 * The basemap is here and not in fb_app_drop_caches() because it is not a memo - a tile pack is
 * a file this client opened, and a reference render wanting a fresh frame is no reason to close
 * it. Getting that wrong left every frame after the first reference render drawing a map with
 * nothing under it.
 */
static void fb_app_close(struct inkcell_draw_state *state, void *ctx) {
    fb_app_drop_caches(state, ctx);
    fb_basemap_close(state);
    free(ctx);
}

/*
 * An off-screen page with this client behind it.
 *
 * inkcell opens a capture with nothing installed - it has no way to know what an application
 * draws - so this is the wrapper that supplies it, the same way mesh_app_select_fb() does for
 * the device backend. Without it a captured frame is a cleared panel, which is a picture of
 * nothing that looks a lot like a picture of a bug.
 */
int mesh_ui_capture_open(struct inkcell_capture **out, uint32_t width, uint32_t height, int scale) {
    const int result = inkcell_capture_open(out, width, height, scale);
    if (result == 0 && out != NULL && *out != NULL) {
        inkcell_fb_set_app(inkcell_capture_state(*out), fb_app_vtable());
    }
    return result;
}

struct inkcell_box mesh_ui_capture_content(struct inkcell_capture *capture) {
    return fb_render_content(inkcell_capture_state(capture));
}

/*
 * Opens a tile pack on a capture, so a captured map has a basemap under it.
 *
 * The harness half of fb_basemap_open(): a scene names its pack, because a frame that quietly
 * picked up whatever pack the developer happened to have installed would render differently on
 * two machines. It installs the app first, since a capture is opened by inkcell with nothing
 * behind it.
 */
int mesh_ui_capture_open_map_pack(struct inkcell_capture *capture, const char *path) {
    struct inkcell_draw_state *const state = inkcell_capture_state(capture);
    if (state == NULL) {
        return -EINVAL;
    }
    return fb_basemap_open(state, path);
}

/* The same, stacked on the packs already open the way a device's maps directory is. */
int mesh_ui_capture_add_map_pack(struct inkcell_capture *capture, const char *path) {
    struct inkcell_draw_state *const state = inkcell_capture_state(capture);
    if (state == NULL) {
        return -EINVAL;
    }
    return fb_basemap_add(state, path);
}

/*
 * One app per backend, not one per process.
 *
 * It looks like there is only ever one panel, and on the device there is - but a capture is a
 * backend too, and the suite opens several, sometimes two at once to compare them. Sharing one
 * static across them shares the remembered route, so a capture opened after another one had
 * been to the same screen saw no move and drew a transition in place; and it shares the
 * basemap, so closing either capture closed the pack the other was drawing over.
 *
 * The vtable itself is static because inkcell_fb_set_app() copies it; only what it points at
 * has to outlive the call, which is the allocation below and fb_app_close() freeing it.
 */
const struct inkcell_fb_app *fb_app_vtable(void) {
    static struct inkcell_fb_app vtable;
    struct fb_app *const app = calloc(1U, sizeof *app);
    vtable = (struct inkcell_fb_app){
        .ctx = app,
        .render = fb_app_render,
        .pending = fb_app_pending,
        .frame_begin = fb_app_frame_begin,
        .drop_caches = fb_app_drop_caches,
        .close = fb_app_close,
    };
    return &vtable;
}
