#define _POSIX_C_SOURCE 200809L

/*
 * The map, drawn.
 *
 * A file outside the fb_screens_* set rather than one of them, and that is not a filing
 * decision: it is the one screen in the client that is not a list. Every one of those describes
 * rows and hands them to a component; this places things at coordinates, because that is what a
 * map is. Keeping it apart is what stops "a screen renderer never computes a pixel" - which is
 * true of every other screen - from becoming a rule with an exception buried in it.
 *
 * What it still does not do is decide anything. Which markers exist is src/ui/views/map.c, where
 * the viewport is looking is the nav, which marker is selected is mesh_ui_map_selected(), and every
 * colour, radius and margin comes from the theme. This file is placement and ink.
 */

#include "inkcell/ui/latency.h"
#include "inkcell/ui/widgets.h"
#include "inkwell/base/array.h"
#include "inkwell/base/file.h"
#include "inkwell/base/log.h"
#include "inkwell/base/text.h"

#include "fb_internal.h"

#include "mesh/geo/coords.h"
#include "mesh/i18n/strings.h"
#include "mesh/map/tile_image.h"
#include "mesh/ui/map.h"
#include "mesh/ui/settings.h"
#include "mesh/ui/units.h"
#include "mesh/ui/waypoints.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * The graticule's steps, in fixed-point 1e-7 degrees.
 *
 * A 1-2-5 ladder, which is the sequence every ruler and every chart axis is divided by: each
 * step is a round number in the units the reader is being asked to think in, and the ratios
 * between neighbours are small enough that a zoom never has to jump two rungs to find a
 * spacing that fits. Ten degrees at the top, because at zoom 0 the whole world is 256 pixels
 * across and anything finer is a grey field; a thousandth of a degree at the bottom, which is
 * about a hundred metres and finer than any fix on a mesh is reported to.
 */
static const int32_t k_graticule_steps[] = {
    1000,   2000,    5000,    10000,   20000,    50000,    100000,   200000,
    500000, 1000000, 2000000, 5000000, 10000000, 20000000, 50000000, 100000000,
};

/* The narrowest a graticule cell may be drawn. Below this the grid stops being a scale and
   starts being a texture - and a texture behind markers is what makes a marker hard to find. */
#define FB_MAP_GRID_MIN_PX 70

/* How many labels the map will draw. Past this the panel is a wall of names with the markers
   hidden behind them, and the ones that survive are the ones the roster ranked highest - which
   is the order the list the reader came from is in. */
#define FB_MAP_LABELS_MAX 24

/* How many rectangles the collision test will remember: every visible marker, and then the
   labels placed around them. Past this a marker stops blocking a name, which draws a name over
   a dot - the mildest way for a crowded panel to run out of bookkeeping, and the reason the
   number is a cap rather than a failure. */
#define FB_MAP_BOXES_MAX 64

/* A rectangle already spoken for, so the next label can be asked to stand down rather than
   drawn over. */
struct fb_map_box {
    int x;
    int y;
    int w;
    int h;
};

static bool fb_map_boxes_overlap(const struct fb_map_box *a, const struct fb_map_box *b) {
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/*
 * The map's artwork is clipped to the map's own body, and this is what does it.
 *
 * `visible` is a statement about a marker's *centre*, which is all a placement can honestly say -
 * but a marker is not a point when it is drawn. A rounded-position footprint can be a hundred
 * pixels across and a label is a run of text, so a marker whose centre is a pixel inside the top
 * edge paints most of itself over the app bar. Testing the centre and drawing a shape is the
 * whole of that bug, and no amount of care at the call sites fixes it: the shapes have different
 * extents and two of them are drawn by components that do not take a bounding box.
 *
 * So the clip goes on the state, where inkcell_fb_fill_packed() already honours one - every fill,
 * glyph and icon span in this backend goes through that one function, so a rectangle set here
 * covers the discs, the pins and the names alike.
 *
 * It *intersects* rather than replaces, and that is not defensive: fb_render_snapshot() sets a
 * clip of its own for the partial-redraw path, and a map that overwrote it would repaint rows
 * outside the damage the frame had promised to touch.
 */
struct fb_map_clip {
    bool active;
    struct inkcell_fb_damage_rect rect;
};

static void fb_map_clip_push(struct inkcell_draw_state *state, const struct fb_map_box *body,
                             struct fb_map_clip *saved) {
    saved->active = state->clip_active;
    saved->rect = state->clip;

    struct inkcell_fb_damage_rect wanted = {
        .x = body->x,
        .y = body->y,
        .right = body->x + body->w,
        .bottom = body->y + body->h,
        .valid = true,
    };
    if (state->clip_active) {
        if (state->clip.x > wanted.x) {
            wanted.x = state->clip.x;
        }
        if (state->clip.y > wanted.y) {
            wanted.y = state->clip.y;
        }
        if (state->clip.right < wanted.right) {
            wanted.right = state->clip.right;
        }
        if (state->clip.bottom < wanted.bottom) {
            wanted.bottom = state->clip.bottom;
        }
    }
    state->clip = wanted;
    state->clip_active = true;
}

static void fb_map_clip_pop(struct inkcell_draw_state *state, const struct fb_map_clip *saved) {
    state->clip_active = saved->active;
    state->clip = saved->rect;
}

/*
 * How big a marker is drawn, in pixels.
 *
 * Off the cap height rather than a constant, so it stays in proportion to the names beside it
 * at every glyph scale the theme can be asked for - the same reason an icon in a row slot is
 * measured against inkcell_font_cap() rather than against the cell.
 */
static int fb_map_marker_radius(const struct inkcell_draw_state *state) {
    const int radius = inkcell_font_cap(inkcell_fb_font(state), state->scale) / 3;
    return radius < 3 ? 3 : radius;
}

/* A filled disc, which is the one shape this file draws that fb_widgets.h has no name for: a
   rounded rectangle whose radius is half its shorter side is a circle, and
   inkcell_fb_fill_round_rect() already clamps anything larger to exactly that. */
static void fb_map_disc(const struct inkcell_draw_state *state, int cx, int cy, int radius,
                        struct inkcell_rgb color) {
    if (radius <= 0) {
        return;
    }
    inkcell_fb_fill_round_rect(state, cx - radius, cy - radius, radius * 2, radius * 2, radius,
                               color);
}

/* How far a footprint's inside is moved towards its colour, and how wide its edge is. Light
   enough that the streets under it still read; the edge is what says where the area ends. */
#define FB_MAP_FOOTPRINT_TINT_PERCENT 22
#define FB_MAP_FOOTPRINT_EDGE_PX 2

/*
 * A see-through disc with a solid edge: an area on top of a map rather than a hole in it.
 *
 * There is no alpha on this panel, but the frame under the disc is ours and was drawn a moment
 * ago, so the inside is the scrim's trick one row at a time - what is there moved a little
 * towards `color` - and only the edge is written flat.
 */
/* The half-width of a disc's row, in whole pixels - an integer square root, since this
   directory stays off <math.h>. */
static int fb_map_half_width(int radius, int dy) {
    unsigned long rest = (unsigned long)((long)radius * radius - (long)dy * dy);
    unsigned long root = 0UL;
    unsigned long bit = 1UL << 30;
    while (bit > rest) {
        bit >>= 2;
    }
    while (bit != 0UL) {
        if (rest >= root + bit) {
            rest -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return (int)root;
}

static void fb_map_footprint(const struct inkcell_draw_state *state, int cx, int cy, int radius,
                             struct inkcell_rgb color) {
    const int edge = FB_MAP_FOOTPRINT_EDGE_PX;
    const int inner = radius - edge;
    for (int dy = -radius; dy <= radius; ++dy) {
        const int outer_w = fb_map_half_width(radius, dy);
        const int inner_w =
            (inner > 0 && dy > -inner && dy < inner) ? fb_map_half_width(inner, dy) : -1;
        if (inner_w < 0) {
            inkcell_fb_fill_rect(state, cx - outer_w, cy + dy, outer_w * 2 + 1, 1, color);
            continue;
        }
        inkcell_fb_fill_rect(state, cx - outer_w, cy + dy, outer_w - inner_w, 1, color);
        inkcell_fb_fill_rect(state, cx + inner_w + 1, cy + dy, outer_w - inner_w, 1, color);
        inkcell_fb_scrim_rect(
            state,
            (struct inkcell_fb_rect){.x = cx - inner_w, .y = cy + dy, .w = inner_w * 2 + 1, .h = 1},
            color, FB_MAP_FOOTPRINT_TINT_PERCENT);
    }
}

/*
 * The graticule step that gives cells at least FB_MAP_GRID_MIN_PX across.
 *
 * Longitude decides it for both axes. Longitude is linear in Mercator and latitude is not, so a
 * step chosen against latitude would change as the view moved north - a grid that breathed as
 * the reader panned, which reads as a fault rather than as a scale.
 */
static int32_t fb_map_grid_step(const struct mesh_map_viewport *viewport) {
    const double world = (double)MESH_MAP_TILE_SIZE * (double)(1UL << viewport->zoom);
    for (size_t i = 0; i < sizeof k_graticule_steps / sizeof k_graticule_steps[0]; ++i) {
        const double pixels = ((double)k_graticule_steps[i] / 3600000000.0) * world;
        if (pixels >= (double)FB_MAP_GRID_MIN_PX) {
            return k_graticule_steps[i];
        }
    }
    return k_graticule_steps[(sizeof k_graticule_steps / sizeof k_graticule_steps[0]) - 1U];
}

/* Rounds a coordinate down to the graticule below it - where the first line inside the view is.
   Integer division truncates towards zero, so the southern and western hemispheres need the
   extra step or every line there lands one cell inside the view. */
static int32_t fb_map_grid_floor(int32_t value, int32_t step) {
    int32_t floored = (value / step) * step;
    if (value < 0 && floored != value) {
        floored -= step;
    }
    return floored;
}

/*
 * The grid, which is the whole of the basemap for now.
 *
 * It is drawn rather than left blank because a map with nothing under it gives a reader no way
 * to judge that a pan moved anything: two markers on a plain field look the same however far
 * the world has slid under them. Lines of latitude and longitude are the honest thing to fill
 * that with - they are real, they are what the scale bar measures against, and they are the one
 * thing a client with no tiles is entitled to draw.
 */
static void fb_map_draw_grid(const struct inkcell_draw_state *state,
                             const struct mesh_map_viewport *viewport,
                             const struct fb_map_box *body, struct inkcell_rgb ink) {
    const int32_t step = fb_map_grid_step(viewport);
    const int thickness = inkcell_fb_rule_height(state, state->scale);

    /* What the corners of the body are looking at, which is what says which lines are inside
       it. Asked of the viewport rather than derived here: the wrap and the polar clamp are
       geo's business and this must not hold a second opinion about either. */
    int32_t north = 0;
    int32_t west = 0;
    int32_t south = 0;
    int32_t east = 0;
    mesh_map_viewport_at(viewport, 0, 0, &north, &west);
    mesh_map_viewport_at(viewport, body->w - 1, body->h - 1, &south, &east);

    /*
     * The meridians. Walked from the western edge in whole steps rather than by incrementing a
     * longitude, so a view straddling the antimeridian - where `east` is numerically smaller
     * than `west` - is walked the same way as any other: the loop counts cells across the
     * panel, and each one's position comes from placing its own coordinate.
     */
    const int32_t first_lon = fb_map_grid_floor(west, step);
    for (int cell = 0; cell <= (body->w / FB_MAP_GRID_MIN_PX) + 2; ++cell) {
        const int64_t raw = (int64_t)first_lon + (int64_t)cell * (int64_t)step;
        struct mesh_map_placement placement;
        if (!mesh_map_viewport_place(viewport, viewport->center_latitude_i,
                                     mesh_geo_longitude_wrap_i(raw), &placement)) {
            continue;
        }
        if (placement.x < 0 || placement.x >= body->w) {
            continue;
        }
        inkcell_fb_fill_rect(state, body->x + placement.x, body->y, thickness, body->h, ink);
    }

    /* The parallels. Latitude does not wrap, so these are walked as coordinates and stopped at
       the southern edge - and clamped at the poles, where there is nothing further to draw. */
    for (int64_t lat = fb_map_grid_floor(north, step) + step; lat >= (int64_t)south; lat -= step) {
        if (lat > MESH_GEO_LATITUDE_I_MAX || lat < -MESH_GEO_LATITUDE_I_MAX) {
            continue;
        }
        struct mesh_map_placement placement;
        if (!mesh_map_viewport_place(viewport, (int32_t)lat, viewport->center_longitude_i,
                                     &placement)) {
            continue;
        }
        if (placement.y < 0 || placement.y >= body->h) {
            continue;
        }
        inkcell_fb_fill_rect(state, body->x, body->y + placement.y, body->w, thickness, ink);
    }
}

/*
 * The two ways a word is made legible over a picture, and why the map needs both.
 *
 * A glyph carries coverage rather than a mask, so every piece of text in this backend is blended
 * against a colour the caller says it has just filled (inkcell_fb_draw_text()'s `ground`). Over the
 * map's own surface that claim is true by construction. Over a basemap tile it is a guess, and
 * the way it goes wrong is a fringe of panel colour around every letter standing on a street -
 * which on a pale style is a name nobody can read.
 *
 * A marker's name gets a **halo**: the same run drawn a pixel out in each direction in the
 * ground colour, then the name over it. That is what every map in the world does with a label,
 * and it is the right shape here for the map's own reason - a name belongs to the thing under
 * it, so it has to stay readable without hiding the streets it is standing on.
 *
 * The ruler and the credit get a **plate**, because they are not on the map: they are chrome
 * pinned to a corner, they never move, and a chip under them is what keeps a corner readable
 * whatever the pack happens to draw there.
 *
 * Both are drawn only where a tile is. Over the bare graticule the ground they lay down is the
 * colour that is already there, and all they would achieve is rubbing out the grid lines a
 * distance is judged against.
 */
static void fb_map_plate(const struct inkcell_draw_state *state, int x, int y, int w, int h,
                         int scale) {
    const int pad = inkcell_fb_space_at(state, INKCELL_SPACE_XS, scale);
    inkcell_fb_fill_round_rect(state, x - pad, y - pad, w + pad * 2, h + pad * 2,
                               inkcell_fb_radius(state, INKCELL_SHAPE_SM),
                               inkcell_fb_color(state, INKCELL_COLOR_SURFACE_LOW));
}

static void fb_map_text(const struct inkcell_draw_state *state, int x, int y, const char *text,
                        int scale, struct inkcell_rgb ink, struct inkcell_rgb ground, bool halo) {
    if (halo) {
        const int out = inkcell_fb_rule_height(state, scale);
        inkcell_fb_draw_text(state, x - out, y, text, scale, ground, ground);
        inkcell_fb_draw_text(state, x + out, y, text, scale, ground, ground);
        inkcell_fb_draw_text(state, x, y - out, text, scale, ground, ground);
        inkcell_fb_draw_text(state, x, y + out, text, scale, ground, ground);
    }
    inkcell_fb_draw_text(state, x, y, text, scale, ink, ground);
}

/*
 * The scale bar: a round distance, and how long that is on this panel.
 *
 * The one thing on the frame that makes the grid readable as a measurement rather than as
 * decoration. The distance is chosen off the same 1-2-5 ladder the grid is, for the same
 * reason - a bar that read "137 m" would be a bar nobody could estimate against.
 */
static void fb_map_draw_scale(const struct inkcell_draw_state *state,
                              const struct mesh_map_viewport *viewport,
                              const struct fb_map_box *body, bool imperial, bool plate, int scale) {
    const double metres_per_pixel = mesh_map_viewport_metres_per_pixel(viewport);
    if (metres_per_pixel <= 0.0) {
        return;
    }

    /* A quarter of the body, which is long enough to be a ruler and short enough to leave the
       markers above it alone. The ladder then rounds it to something sayable. */
    double target = (double)body->w * 0.25 * metres_per_pixel;
    double unit = 1.0;
    while (target >= 10.0) {
        target /= 10.0;
        unit *= 10.0;
    }
    while (target < 1.0 && unit > 1e-6) {
        target *= 10.0;
        unit /= 10.0;
    }
    const double rounded = (target >= 5.0 ? 5.0 : (target >= 2.0 ? 2.0 : 1.0)) * unit;
    const int length = (int)(rounded / metres_per_pixel);
    if (length <= 0 || length > body->w) {
        return;
    }

    char label[24];
    mesh_ui_format_distance(rounded, imperial, label, sizeof label);

    const int pad = inkcell_fb_space_at(state, INKCELL_SPACE_SM, scale);
    const int thickness = inkcell_fb_rule_height(state, state->scale);
    const int cap = inkcell_font_cap(inkcell_fb_font(state), scale);
    const int x = body->x + pad;
    /* Everything is measured up from the body's own bottom edge, so the whole bar lives inside
       the map rather than half in the line underneath it. The ticks stand up from the rule and
       the label sits above them, which is the order a ruler is read in. */
    const int bar_y = body->y + body->h - pad - thickness;
    const int tick = cap / 2;
    const int text_y = bar_y - tick - inkcell_fb_line_adv(state, scale);

    const struct inkcell_rgb ink = inkcell_fb_color(state, INKCELL_COLOR_TEXT_DIM);
    const struct inkcell_rgb ground = inkcell_fb_color(state, INKCELL_COLOR_SURFACE_LOW);
    /* Over a picture the whole bar needs a ground of its own - see fb_map_plate(). Over the
       graticule it needs none, and would cover the lines it is the ruler for. */
    if (plate) {
        fb_map_plate(state, x, text_y, length, bar_y + thickness - text_y, scale);
    }
    /* The bar and a tick at each end, so the length being measured is the span between two
       marks rather than a line that might be a rule. */
    inkcell_fb_fill_rect(state, x, bar_y, length, thickness, ink);
    inkcell_fb_fill_rect(state, x, bar_y - tick, thickness, tick, ink);
    inkcell_fb_fill_rect(state, x + length - thickness, bar_y - tick, thickness, tick, ink);
    inkcell_fb_draw_text(state, x, text_y, label, scale, ink, ground);
}

/*
 * Who made the map: a line of credit in the corner, drawn only when there are tiles to credit.
 *
 * Every raster style that permits offline use asks for it, which is why a pack carries the line
 * rather than the client holding a table of them - the builder knows what it converted and the
 * client does not. It is drawn from the pack's own bytes and not translated, for the reason a
 * hardware model name is not: it is a name somebody else chose.
 *
 * The bottom right, because the bottom left is the scale bar's and the top is the app bar's.
 * It is the one thing on this screen that may be dropped for want of room: a panel too narrow to
 * hold the credit and the ruler is a panel where the ruler wins, and the pack is still named in
 * the log and in the settings row that eventually lists what is installed.
 */
static void fb_map_draw_attribution(const struct inkcell_draw_state *state,
                                    const struct fb_map_box *body, const char *attribution,
                                    int scale) {
    if (attribution == NULL || attribution[0] == '\0') {
        return;
    }
    const int pad = inkcell_fb_space_at(state, INKCELL_SPACE_SM, scale);
    /* Measured, not counted: the credit is right-aligned against the body's far edge, so a
       width taken as a cell count times the nominal advance puts a proportional run either
       over the edge or short of it. */
    const int width = inkcell_fb_text_width(state, attribution, scale);
    const int height = inkcell_scale_px((int)inkcell_fb_font(state)->height, scale);
    const int x = body->x + body->w - pad - width;
    const int y = body->y + body->h - pad - height;
    /* Half the body, so a long credit is dropped rather than drawn across the ruler it would
       otherwise meet in the middle. */
    if (width <= 0 || width > body->w / 2) {
        return;
    }
    fb_map_plate(state, x, y, width, height, scale);
    inkcell_fb_draw_text(state, x, y, attribution, scale,
                         inkcell_fb_color(state, INKCELL_COLOR_TEXT_DIM),
                         inkcell_fb_color(state, INKCELL_COLOR_SURFACE_LOW));
}

/*
 * The crosshair: where the selection is aimed.
 *
 * Four ticks around a gap rather than a cross through the middle, because the thing being aimed
 * at is a marker a few pixels across and a cross would be drawn straight over it. The gap is
 * what the reader looks *into*.
 */
static void fb_map_draw_crosshair(const struct inkcell_draw_state *state,
                                  const struct fb_map_box *body, bool on_something) {
    const int cx = body->x + body->w / 2;
    const int cy = body->y + body->h / 2;
    const int cap = inkcell_font_cap(inkcell_fb_font(state), state->scale);
    const int arm = cap / 2;
    const int gap = cap / 2;
    const int thickness = inkcell_fb_rule_height(state, state->scale) * 2;
    /*
     * The primary when it is on a marker, the dim ink when it is on nothing - so what A would do
     * is readable off the crosshair alone. It is the same predicate the press asks
     * (mesh_ui_map_selected()), passed in rather than asked again here, which is what keeps the
     * ring, the line under the body and the press from ever being three answers.
     */
    const struct inkcell_rgb ink =
        on_something
            ? inkcell_fb_paint(state, INKCELL_FAMILY_PRIMARY, INKCELL_SLOT_BASE, INKCELL_STATE_REST)
                  .fill
            : inkcell_fb_color(state, INKCELL_COLOR_TEXT_DIM);

    inkcell_fb_fill_rect(state, cx - thickness / 2, cy - gap - arm, thickness, arm, ink);
    inkcell_fb_fill_rect(state, cx - thickness / 2, cy + gap, thickness, arm, ink);
    inkcell_fb_fill_rect(state, cx - gap - arm, cy - thickness / 2, arm, thickness, ink);
    inkcell_fb_fill_rect(state, cx + gap, cy - thickness / 2, arm, thickness, ink);
}

/* Which family a marker is drawn in: ourselves, a place, a node, a node the radio has
   forgotten. A table here rather than a chain of conditionals at each of the three places that
   need it - the disc, the ring and the label all ask this one question. */
static enum inkcell_family fb_map_marker_family(const struct mesh_ui_map_marker *marker) {
    switch ((enum mesh_ui_map_marker_kind)marker->kind) {
    case MESH_UI_MAP_MARKER_SELF:
        return INKCELL_FAMILY_PRIMARY;
    case MESH_UI_MAP_MARKER_WAYPOINT:
        return INKCELL_FAMILY_TERTIARY;
    case MESH_UI_MAP_MARKER_NODE:
    default:
        return marker->stale ? INKCELL_FAMILY_WARNING : INKCELL_FAMILY_SECONDARY;
    }
}

/* Where the line under the map starts: the map's own leading edge, which is the region's rather
   than the panel's once a rail stands beside the body. */
static int fb_map_left(const struct inkcell_draw_state *state) {
    return inkcell_fb_region(state).x + inkcell_fb_margin(state);
}

/*
 * The line under the map: what the crosshair is on, and how far away it is.
 *
 * It costs a body row and is worth one. A marker is four characters and a dot; who it is, how
 * far off, how old the fix is and how much of it to believe are four more facts that have to go
 * somewhere, and the alternative - a label beside every marker carrying all of them - is the
 * panel covered in text with the map underneath it.
 */
static void fb_map_draw_selection(const struct inkcell_draw_state *state,
                                  const struct mesh_ui_snapshot *snapshot,
                                  const struct mesh_ui_map_view *view,
                                  const struct mesh_map_viewport *viewport, int y, int scale) {
    const struct inkcell_rgb ground = inkcell_fb_color(state, INKCELL_COLOR_BG);
    uint32_t index = 0U;
    if (!mesh_ui_map_selected(view, viewport, &index)) {
        inkcell_fb_draw_text(state, fb_map_left(state), y,
                             inkcell_str(MESH_STR_MAP_NOTHING_SELECTED), scale,
                             inkcell_fb_color(state, INKCELL_COLOR_TEXT_DIM), ground);
        return;
    }

    const struct mesh_ui_map_marker *marker = &view->markers[index];
    const bool imperial = mesh_ui_units_imperial(snapshot->settings.units);

    /*
     * The range from our own radio rather than from the middle of the view.
     *
     * The crosshair is wherever the reader has panned to, so a distance measured from it would
     * change every time they nudged the d-pad and would answer a question nobody asked. "How
     * far is that from me" is the question, and it is the same one the Waypoints tab answers -
     * through the same call, so the two screens cannot disagree about a distance.
     */
    char range[MESH_UI_WAYPOINT_RANGE_MAX];
    range[0] = '\0';
    int32_t our_latitude = 0;
    int32_t our_longitude = 0;
    if (view->has_self && marker->kind != MESH_UI_MAP_MARKER_SELF) {
        our_latitude = view->markers[view->self_index].latitude_i;
        our_longitude = view->markers[view->self_index].longitude_i;
        (void)mesh_ui_waypoint_format_range(our_latitude, our_longitude, marker->latitude_i,
                                            marker->longitude_i, imperial, range, sizeof range);
    }

    /* What else is worth saying, in the order a reader needs it: our own radio names itself,
       a node the radio has forgotten says so, and a rounded fix says how far out it may be. */
    char note[48];
    note[0] = '\0';
    if (marker->kind == MESH_UI_MAP_MARKER_SELF) {
        inkwell_str_copy(note, sizeof note, inkcell_str(MESH_STR_MAP_SELECTED_SELF));
    } else if (marker->stale) {
        inkwell_str_copy(note, sizeof note, inkcell_str(MESH_STR_MAP_SELECTED_OFF_RADIO));
    } else if (mesh_ui_settings_precision_metres(marker->precision_bits) > 0U) {
        char footprint[24];
        mesh_ui_settings_format_precision(marker->precision_bits, imperial, footprint,
                                          sizeof footprint);
        inkcell_str_format(note, sizeof note, MESH_STR_MAP_SELECTED_APPROX, footprint);
    }

    char line[128];
    if (range[0] != '\0' && note[0] != '\0') {
        char tail[80];
        inkcell_str_format(tail, sizeof tail, MESH_STR_MAP_SELECTED_RANGE, range, note);
        inkcell_str_format(line, sizeof line, MESH_STR_MAP_SELECTED_RANGE, marker->label, tail);
    } else if (range[0] != '\0' || note[0] != '\0') {
        inkcell_str_format(line, sizeof line, MESH_STR_MAP_SELECTED_RANGE, marker->label,
                           range[0] != '\0' ? range : note);
    } else {
        inkwell_str_copy(line, sizeof line, marker->label);
    }

    const struct inkcell_paint paint = inkcell_fb_paint(state, fb_map_marker_family(marker),
                                                        INKCELL_SLOT_BASE, INKCELL_STATE_REST);
    inkcell_fb_draw_text(state, fb_map_left(state), y, line, scale, paint.fill, ground);
}

/* ---- the basemap -------------------------------------------------------------------------- */

/*
 * Where packs land when nobody names one: every `*.mctp` in the maps directory, drawn as one
 * map (mesh/map/stack.h), and the single file a sideload went to before there was a directory.
 *
 * Under the client's own directory rather than beside the pak, because the pak is what
 * self-update replaces and a map is the user's file: a reader who spent an afternoon converting
 * a region should not lose it to an update. `$HOME` on the device is the launcher's userdata
 * directory (Tools/tg5040/MeshClient.pak/launch.sh), which is where the node cache and the
 * preferences already live.
 */
#define FB_BASEMAP_DEFAULT_DIR "%s/.meshclient/maps"
#define FB_BASEMAP_DEFAULT_PATH "%s/.meshclient/map.mctp"

/* How far a tile's pixels are apart, row to row: the decoder's format, not the panel's. */
#define FB_BASEMAP_TILE_STRIDE ((size_t)MESH_MAP_TILE_SIZE * (size_t)MESH_MAP_TILE_PIXEL_BYTES)

bool fb_basemap_pending(const struct inkcell_draw_state *state) {
    return state != NULL && fb_app_of(state)->basemap != NULL && fb_app_of(state)->basemap->pending;
}

/*
 * Forgets what the last frame wanted, before this one says what it wants.
 *
 * The flag is what keeps the repaint timer running while a view fills, so it has to be a
 * statement about *this* frame rather than a latch. Left set, a reader who opened the map and
 * walked off to Settings before it finished would leave the client asking for thirty frames a
 * second of a screen with no map on it, for as long as the client ran - which on a handheld is
 * the battery, and is invisible because every one of those frames is correct.
 */
void fb_basemap_frame_begin(struct inkcell_draw_state *state) {
    if (state != NULL && fb_app_of(state)->basemap != NULL) {
        fb_app_of(state)->basemap->pending = false;
    }
}

static void fb_basemap_free(struct fb_basemap *basemap) {
    if (basemap != NULL) {
        mesh_map_tile_cache_deinit(&basemap->cache);
        mesh_map_stack_close(&basemap->stack);
        free(basemap->encoded);
        free(basemap);
    }
}

void fb_basemap_close(struct inkcell_draw_state *state) {
    if (state == NULL || fb_app_of(state)->basemap == NULL) {
        return;
    }
    struct fb_basemap *const basemap = fb_app_of(state)->basemap;
    fb_app_of(state)->basemap = NULL;
    fb_basemap_free(basemap);
}

int fb_basemap_add(struct inkcell_draw_state *state, const char *path) {
    if (state == NULL || path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    struct fb_basemap *basemap = fb_app_of(state)->basemap;
    const bool created = basemap == NULL;
    if (created) {
        basemap = calloc(1U, sizeof *basemap);
        if (basemap == NULL) {
            return -ENOMEM;
        }
        mesh_map_stack_init(&basemap->stack);
        int result = mesh_map_tile_cache_init(&basemap->cache, MESH_MAP_TILE_CACHE_BYTES_DEFAULT);
        if (result == 0) {
            basemap->encoded = malloc(MESH_MAP_TILE_BYTES_MAX);
            result = basemap->encoded != NULL ? 0 : -ENOMEM;
        }
        if (result < 0) {
            fb_basemap_free(basemap);
            return result;
        }
    }

    const size_t before = basemap->stack.count;
    int result = 0;
    if (inkwell_file_is_dir(path)) {
        result = mesh_map_stack_add_dir(&basemap->stack, path) > 0U ? 0 : -ENOENT;
    } else {
        result = mesh_map_stack_add(&basemap->stack, path);
    }
    if (result < 0) {
        if (created) {
            fb_basemap_free(basemap);
        }
        return result;
    }

    /* A new pack changes which pack answers for some keys, so what the cache holds under them
       may be the wrong picture now - see mesh/map/stack.h on why a key alone is enough to
       cache by only while the set of packs stands still. */
    mesh_map_tile_cache_clear(&basemap->cache);
    basemap->open = true;
    fb_app_of(state)->basemap = basemap;
    inkwell_log_info("ui", "Map: %s added %zu pack(s), %zu in all, holding up to %zu KiB of tiles",
                     path, basemap->stack.count - before, basemap->stack.count,
                     mesh_map_tile_cache_bytes(&basemap->cache) / 1024U);
    return 0;
}

int fb_basemap_open(struct inkcell_draw_state *state, const char *path) {
    if (state == NULL || path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    /* Whatever was open goes first, and its cache goes with it - see the header's note on why a
       tile key outlives the file it came out of. */
    fb_basemap_close(state);
    return fb_basemap_add(state, path);
}

void fb_basemap_open_default(struct inkcell_draw_state *state) {
    if (state == NULL) {
        return;
    }
    const char *named = getenv("MESHCLIENT_MAP_PACK");
    if (named != NULL && named[0] != '\0') {
        const int opened = fb_basemap_open(state, named);
        if (opened < 0) {
            /* Named and unreadable is worth a line: somebody pointed the client at a file, and
               the map about to draw a bare graticule is the only other evidence they get. */
            inkwell_log_warn("ui", "Map pack %s could not be opened: %s", named, strerror(-opened));
        }
        return;
    }

    fb_basemap_close(state);
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return;
    }
    /* Nothing installed is the ordinary case and says nothing: a client that warned about a
       missing map on every launch would be warning about a feature nobody asked for. A pack
       in the directory that will not open is logged by the stack, one line a file. */
    char path[512];
    if (snprintf(path, sizeof path, FB_BASEMAP_DEFAULT_DIR, home) < (int)sizeof path &&
        inkwell_file_is_dir(path)) {
        (void)fb_basemap_add(state, path);
    }
    if (snprintf(path, sizeof path, FB_BASEMAP_DEFAULT_PATH, home) < (int)sizeof path &&
        access(path, R_OK) == 0) {
        const int opened = fb_basemap_add(state, path);
        if (opened < 0) {
            inkwell_log_warn("ui", "Map pack %s could not be opened: %s", path, strerror(-opened));
        }
    }
}

/*
 * `key` drawn from `above`, the ancestor the stack picked to draw it from, into a cache slot of its
 * own - or NULL when the ancestor is not held after all.
 *
 * The slot is claimed before the ancestor's pixels are asked for, because a claim may evict and
 * the pointer get() hands back is only good until the next one. Asked in that order, an
 * ancestor the claim pushed out is a MISS here rather than a read of freed pixels, and the next
 * frame reads it again.
 */
static const uint8_t *fb_basemap_overzoom(struct fb_basemap *basemap,
                                          struct mesh_map_tile_key above,
                                          struct mesh_map_tile_key key) {
    uint8_t *const slot = mesh_map_tile_cache_claim(&basemap->cache, key);
    if (slot == NULL) {
        return NULL;
    }
    const uint8_t *from = NULL;
    if (mesh_map_tile_cache_get(&basemap->cache, above, &from) != MESH_MAP_TILE_READY ||
        mesh_map_tile_overzoom(from, above, key, slot, MESH_MAP_TILE_CACHE_TILE_BYTES) != 0) {
        mesh_map_tile_cache_abandon(&basemap->cache, key);
        return NULL;
    }
    mesh_map_tile_cache_commit(&basemap->cache, key);
    return slot;
}

/*
 * The tiles under the markers: what is held, one that is not, and the grid showing through the
 * holes.
 *
 * Three properties of this loop are the whole of the fill strategy, and none of them is obvious
 * from the shape of it.
 *
 * **One read per frame.** A cold tile off the Brick's card is 2-5 ms and a view stands on about
 * twenty of them, so filling the panel in one pass is a tenth of a second in which nothing else
 * is serviced - on a client that is one epoll loop, that is the BLE link going unread. One tile
 * a frame fills the same view in about twenty frames with input handled between each, which is
 * what the measurement in that document asked for.
 *
 * **A hole costs nothing to learn.** A pack is a rectangle of the world with sea in it, and
 * mesh_map_source_has() answers out of the index already in RAM - so a tile the pack does not
 * hold is recorded as absent without touching the card, and the frame's one read is spent on a
 * tile that will actually arrive. Without that record the single read would go to the same hole
 * every frame forever and the tiles *around* it would never load.
 *
 * **The tile that is read is the one nearest the middle.** The crosshair is in the middle of the
 * body and so is whatever the reader is aiming at, so a view fills outwards from what is being
 * looked at rather than from its top-left corner.
 *
 * What a missing tile is drawn as is the graticule the map drew before there were tiles at all,
 * and MISS and ABSENT are drawn the same: a placeholder square would cover the markers for the
 * two-thirds of a second a view takes to fill, which is a worse frame than the grid. The two
 * states differ in what the client *does* - one asks for another frame and the other stops
 * asking - which is the difference that matters on a handheld.
 *
 * **Which pack draws a tile is the stack's answer** (mesh/map/stack.h), and past a pack's
 * deepest level that answer is an ancestor to enlarge. The map opens at zoom 14 and a region is
 * cut to 13, so without it the first view of a freshly installed pack is the grid. The
 * enlargement is made once and kept in the cache under the deeper tile's own key, so it costs a
 * copy the frame it is made and a blit on every frame after, like any other tile; a change to
 * the set of packs clears it with the rest.
 *
 * Returns whether any tile was drawn, which is what decides whether the names on top of them
 * need a plate behind them.
 */
static bool fb_map_draw_basemap(struct inkcell_draw_state *state,
                                const struct mesh_map_viewport *viewport,
                                const struct fb_map_box *body) {
    struct fb_basemap *const basemap = fb_app_of(state)->basemap;
    if (basemap == NULL || !basemap->open) {
        return false;
    }
    struct mesh_map_tile_span span;
    if (!mesh_map_viewport_tiles(viewport, &span)) {
        return false;
    }

    bool drew = false;
    unsigned wanted = 0U;
    int64_t nearest = 0;
    struct mesh_map_stack_pick next;
    int next_x = 0;
    int next_y = 0;
    memset(&next, 0, sizeof next);

    for (int32_t row = 0; row < span.rows; ++row) {
        for (int32_t column = 0; column < span.columns; ++column) {
            struct mesh_map_tile_key key;
            if (!mesh_map_tile_span_key(&span, column, row, &key)) {
                continue;
            }
            const int x = body->x + span.origin_x + column * MESH_MAP_TILE_SIZE;
            const int y = body->y + span.origin_y + row * MESH_MAP_TILE_SIZE;

            const uint8_t *pixels = NULL;
            const enum mesh_map_tile_state held =
                mesh_map_tile_cache_get(&basemap->cache, key, &pixels);
            if (held == MESH_MAP_TILE_READY) {
                inkcell_fb_blit_bgra(state, x, y, MESH_MAP_TILE_SIZE, MESH_MAP_TILE_SIZE, pixels,
                                     FB_BASEMAP_TILE_STRIDE);
                drew = true;
                continue;
            }
            if (held == MESH_MAP_TILE_ABSENT) {
                continue;
            }

            /* What this position is filled from: the tile itself, or an ancestor to enlarge. */
            struct mesh_map_stack_pick pick;
            if (!mesh_map_stack_resolve(&basemap->stack, key, &pick)) {
                mesh_map_tile_cache_note_absent(&basemap->cache, key);
                continue;
            }
            if (pick.key.zoom != key.zoom) {
                const enum mesh_map_tile_state above =
                    mesh_map_tile_cache_get(&basemap->cache, pick.key, NULL);
                if (above == MESH_MAP_TILE_READY) {
                    pixels = fb_basemap_overzoom(basemap, pick.key, key);
                    if (pixels != NULL) {
                        inkcell_fb_blit_bgra(state, x, y, MESH_MAP_TILE_SIZE, MESH_MAP_TILE_SIZE,
                                             pixels, FB_BASEMAP_TILE_STRIDE);
                        drew = true;
                    } else {
                        /* Evicted by its own child's claim: read again next frame. */
                        basemap->pending = true;
                    }
                    continue;
                }
                if (above == MESH_MAP_TILE_ABSENT) {
                    /* The ancestor was read and would not draw, so nothing enlarges it. */
                    mesh_map_tile_cache_note_absent(&basemap->cache, key);
                    continue;
                }
            }

            const int64_t dx = (int64_t)(x + MESH_MAP_TILE_SIZE / 2) - (body->x + body->w / 2);
            const int64_t dy = (int64_t)(y + MESH_MAP_TILE_SIZE / 2) - (body->y + body->h / 2);
            const int64_t distance = dx * dx + dy * dy;
            if (wanted == 0U || distance < nearest) {
                nearest = distance;
                next = pick;
                next_x = x;
                next_y = y;
            }
            ++wanted;
        }
    }

    /* The one this frame is about to fetch is not one the next frame will want, so what is left
       over is what asks for another frame. */
    basemap->pending = basemap->pending || wanted > 1U;
    if (basemap->pending) {
        /* And what the next frame has to redraw. Without this the frame after an animation
           would be clipped to the widget that was moving and the tile just decoded would not
           reach the panel until something else changed. */
        inkcell_fb_animation_damage(state, body->x, body->y, body->w, body->h);
    }
    if (wanted == 0U) {
        return drew;
    }

    /*
     * The read and the decode, after the frame has drawn what it already had - so a tile lands
     * on the frame that fetched it rather than on the one after, which halves how long a view
     * takes to fill for the cost of the blit being written twice in this function.
     */
    const uint64_t read_at = inkcell_latency_now_us();
    const int length =
        mesh_map_stack_read(&basemap->stack, &next, basemap->encoded, MESH_MAP_TILE_BYTES_MAX);
    const uint64_t decode_at = inkcell_latency_now_us();
    uint8_t *const slot = length > 0 ? mesh_map_tile_cache_claim(&basemap->cache, next.key) : NULL;
    const int decoded = slot == NULL ? -ENOENT
                                     : mesh_map_tile_decode(basemap->encoded, (size_t)length, slot,
                                                            MESH_MAP_TILE_CACHE_TILE_BYTES);
    /* The two halves separately, because they answer different questions: the read is the
       card's and the decode is the CPU's, and which of them a slow frame is made of is what
       the standalone tile benchmark measured apart and an integrated number would otherwise run
       together. */
    inkcell_latency_tile(decode_at - read_at, inkcell_latency_now_us() - decode_at);
    if (decoded == 0) {
        mesh_map_tile_cache_commit(&basemap->cache, next.key);
        if (next.key.zoom != span.zoom) {
            /* An ancestor, which is drawn by being enlarged into the tiles under it - the next
               frame's work, so that frame has to be asked for. */
            basemap->pending = true;
            inkcell_fb_animation_damage(state, body->x, body->y, body->w, body->h);
            return drew;
        }
        inkcell_fb_blit_bgra(state, next_x, next_y, MESH_MAP_TILE_SIZE, MESH_MAP_TILE_SIZE, slot,
                             FB_BASEMAP_TILE_STRIDE);
        return true;
    }

    /*
     * Anything else is a hole, whichever of the three it was - the pack answering differently
     * from its own index, a card that cannot be read, or bytes that are not a picture. None of
     * them is a tile that arrives by being asked again, and the frame's one read is the thing
     * being spent: a tile retried every frame is the fill loop stuck on it while the rest of the
     * view stays empty. A re-opened pack is what forgets it.
     */
    if (slot != NULL) {
        mesh_map_tile_cache_abandon(&basemap->cache, next.key);
    }
    mesh_map_tile_cache_note_absent(&basemap->cache, next.key);
    if (length != 0) {
        inkwell_log_warn("ui", "Map tile z%u/%" PRIu32 "/%" PRIu32 " will not draw: %s",
                         (unsigned)next.key.zoom, next.key.x, next.key.y,
                         strerror(length < 0 ? -length : -decoded));
    }
    return drew;
}

void fb_render_map(struct inkcell_draw_state *state, const struct mesh_ui_snapshot *snapshot,
                   struct inkcell_fb_layout *layout) {
    struct mesh_ui_store view_store;
    mesh_ui_store_view(snapshot, &view_store);
    struct mesh_ui_map_view view;
    mesh_ui_map_build(&view_store, &view);

    /* Nothing to place: the heading and a sentence, never an empty grid - a grid with no
       markers on it reads as a map panned into the ocean (mesh_ui_nav_map_clamp()). A view the
       nav has aimed is drawn even so, since the ground under it may be worth looking at. */
    if (view.count == 0U && !snapshot->nav.map_framed) {
        fb_draw_app_bar(
            state, layout,
            &(const struct inkcell_fb_app_bar){.title = inkcell_str(MESH_STR_MAP_TITLE)});
        inkcell_fb_draw_empty(state, layout, INKCELL_ICON_MAP, inkcell_str(MESH_STR_MAP_EMPTY));
        return;
    }

    /*
     * The heading over the picture rather than over the middle of it.
     *
     * The picture is drawn edge to edge (inkcell_fb_full_box() below) because a map is not
     * text, and on a window wider than the reading measure the heading used to stay in the
     * measure: the title, the link and the help button floated over the middle of a map that ran
     * to both edges, and the line under the map started at its leading edge while the title over
     * it did not. With the measure off, the heading, the picture, the line under it and the
     * action bar at the foot share one pair of edges; the frame puts the measure back once the
     * action bar is drawn (fb_render_snapshot()). An empty map is a heading and a sentence, which
     * is text, and returned above with the measure left on. On the Brick the frame is compact and
     * the measure never engages, so nothing moves.
     */
    (void)inkcell_fb_set_measured(state, false);

    /*
     * The nav's viewport is copied and resized to the body this backend actually has.
     *
     * A copy rather than the nav's own, because a backend is handed a `const` snapshot and has
     * nothing to write back through - which is exactly why the nav's box is a declared number
     * and not a measured one (MESH_UI_MAP_FIT_WIDTH). The centre and the zoom are the nav's and
     * are used as they come; only the box is this backend's business.
     */
    const int scale = layout->small;

    /*
     * The body box, measured before anything is drawn.
     *
     * The badge counts the markers on the panel, so it cannot be written until the panel has
     * been measured - and the panel cannot be measured until the app bar has taken its rows.
     * inkcell_fb_app_bar_height() is what breaks that circle: the bar's height is asked for rather
     * than discovered by drawing it, so the bar is drawn once, with the right number in it.
     *
     * One body row is also kept back for the line under the map that says what the crosshair is
     * on. It costs a row and is worth one - see fb_map_draw_selection().
     */
    const int top = layout->body_y + inkcell_fb_app_bar_height(state, layout, 0U);
    const int bottom = layout->footer_y - inkcell_fb_gutter(state);
    /*
     * Measured in whole body rows, the way every list on this panel is.
     *
     * The map is not a list, but the row it gives up at the bottom is a row of text like any
     * other - so taking it off the row *count* rather than off the pixel height is what keeps
     * that line sitting exactly where a list's last row would, instead of a few pixels into the
     * action bar. Two rows is the floor: one for the map and one for the line under it.
     */
    const uint32_t rows =
        (bottom > top && layout->line > 0) ? (uint32_t)((bottom - top) / layout->line) : 0U;
    if (rows < 2U) {
        return;
    }
    const int selection_y = top + (int)(rows - 1U) * layout->line;
    /* Edge to edge rather than in the reading column: a map is not text. The full box is the
       frame's region less its margins, so beside a rail it is the room the rail left. */
    const struct inkcell_box full = inkcell_fb_full_box(state, layout);
    const struct fb_map_box body = {
        .x = full.x,
        .y = top,
        .w = full.w,
        /* Clear of the line under it by the same step a list leaves between a row and its
           supporting line, so the map's edge and the text below it are not touching. */
        .h = selection_y - top - inkcell_fb_space(state, INKCELL_SPACE_SM),
    };

    struct mesh_map_viewport viewport = snapshot->nav.map_viewport;
    mesh_map_viewport_resize(&viewport, body.w > 0 ? body.w : 0, body.h > 0 ? body.h : 0);

    /*
     * The badge says only what the panel is not showing: how many of the markers are in view,
     * once the reader has panned or zoomed some of them off it. It used to be measured against
     * the whole roster - "4 of 22" - which read as eighteen markers hidden somewhere on a map
     * that simply has no fix for them; a node with no position is not something the map is
     * holding back. The list heading's rule, for the list heading's reason.
     */
    char badge[24];
    badge[0] = '\0';
    const uint32_t visible = mesh_ui_map_visible(&view, &viewport);
    if (visible < view.count) {
        inkcell_str_format(badge, sizeof badge, MESH_STR_MAP_BADGE_IN_VIEW, visible, view.count);
    }
    struct inkcell_fb_app_bar bar;
    memset(&bar, 0, sizeof bar);
    bar.title = inkcell_str(MESH_STR_MAP_TITLE);
    bar.badge = badge;
    /*
     * The primary rather than the warning family the badge was invented for. Markers off the
     * edge are a fact about the view, not a complaint about it.
     */
    bar.badge_family = INKCELL_FAMILY_PRIMARY;
    fb_draw_app_bar(state, layout, &bar);

    if (body.w <= 0 || body.h <= 0) {
        return;
    }

    /*
     * Everything from here to the pop is inside the map's own box. The app bar above is already
     * drawn and the line below it is drawn after, both deliberately outside - they are chrome
     * about the map rather than part of the picture.
     */
    struct fb_map_clip clip;
    fb_map_clip_push(state, &body, &clip);

    /* The ground the map is drawn on: the recessed surface, so the body reads as a panel the
       markers sit in rather than as the screen's own background with dots on it. */
    inkcell_fb_fill_rect(state, body.x, body.y, body.w, body.h,
                         inkcell_fb_color(state, INKCELL_COLOR_SURFACE_LOW));
    fb_map_draw_grid(state, &viewport, &body, inkcell_fb_color(state, INKCELL_COLOR_RULE));

    /*
     * The pictures, over the graticule rather than instead of it.
     *
     * Drawn in this order because a tile is opaque, so the grid survives exactly where there is
     * no tile - which is what a pack's edge, its holes and the seconds before a tile arrives all
     * look like, and is the one thing a map with nothing under it is entitled to draw. Nothing
     * has to decide whether to draw the grid: the tiles decide it, one square at a time.
     */
    const bool basemap = fb_map_draw_basemap(state, &viewport, &body);

    const int radius = fb_map_marker_radius(state);
    const double metres_per_pixel = mesh_map_viewport_metres_per_pixel(&viewport);

    /*
     * The footprints first, under everything.
     *
     * A sender that rounded its position is telling us the node is somewhere in a circle, and a
     * hard dot drawn for it would be the client claiming a precision it was never sent. Drawn
     * tinted rather than filled, so the map under the area - the thing a reader judges where
     * the node might be against - still shows through it.
     */
    for (uint32_t i = 0; i < view.count; ++i) {
        const uint32_t metres = mesh_ui_settings_precision_metres(view.markers[i].precision_bits);
        if (metres == 0U || metres_per_pixel <= 0.0) {
            continue;
        }
        struct mesh_map_placement placement;
        if (!mesh_map_viewport_place(&viewport, view.markers[i].latitude_i,
                                     view.markers[i].longitude_i, &placement) ||
            !placement.visible) {
            continue;
        }
        const int footprint = (int)((double)metres / metres_per_pixel);
        /* Smaller than the marker is a footprint the marker already covers; larger than the
           panel is a circle with no edge on screen, which reads as a change of background
           rather than as an area. Both draw nothing. */
        if (footprint <= radius || footprint > body.w) {
            continue;
        }
        const struct inkcell_paint paint = inkcell_fb_paint(
            state, fb_map_marker_family(&view.markers[i]), INKCELL_SLOT_BASE, INKCELL_STATE_REST);
        fb_map_footprint(state, body.x + placement.x, body.y + placement.y, footprint, paint.fill);
    }

    /*
     * Then the markers themselves, in build order - so our own radio ends up under everything
     * else, which is where a marker that is usually in the middle of the panel belongs.
     *
     * Markers and labels are two passes rather than one, and that is not tidiness: drawn
     * together, a marker placed later covers a label drawn earlier, so the names nearest the
     * crowded part of the panel are exactly the ones that come out with a dot through them.
     * Two passes also let a label be asked to stand down for a *marker* and not only for
     * another label, which is the commoner collision - four characters beside a dot reach
     * further than the dot does.
     */
    struct fb_map_box taken[FB_MAP_BOXES_MAX];
    size_t taken_count = 0U;
    const int cap = inkcell_font_cap(inkcell_fb_font(state), scale);
    const struct inkcell_rgb ground = inkcell_fb_color(state, INKCELL_COLOR_SURFACE_LOW);

    /*
     * The crosshair's own square, claimed before anything else is placed.
     *
     * It is drawn last and over everything, so it is the one thing on the panel that cannot be
     * asked to move - which means a name that lands under it comes out with a stroke through
     * its first letter. Reserving it is what stops that, and it is right that it wins: the
     * crosshair is where the reader is aiming, and the label it displaced belongs to whatever
     * it is aiming at, which the line under the map is already naming in full.
     */
    const int crosshair_reach = inkcell_font_cap(inkcell_fb_font(state), state->scale);
    taken[taken_count++] = (struct fb_map_box){
        .x = body.x + body.w / 2 - crosshair_reach,
        .y = body.y + body.h / 2 - crosshair_reach,
        .w = crosshair_reach * 2,
        .h = crosshair_reach * 2,
    };

    for (uint32_t i = 0; i < view.count; ++i) {
        const struct mesh_ui_map_marker *marker = &view.markers[i];
        struct mesh_map_placement placement;
        if (!mesh_map_viewport_place(&viewport, marker->latitude_i, marker->longitude_i,
                                     &placement) ||
            !placement.visible) {
            continue;
        }
        const int cx = body.x + placement.x;
        const int cy = body.y + placement.y;
        const struct inkcell_paint paint = inkcell_fb_paint(state, fb_map_marker_family(marker),
                                                            INKCELL_SLOT_BASE, INKCELL_STATE_REST);

        if (marker->kind == MESH_UI_MAP_MARKER_WAYPOINT) {
            /* A place wears the pin the Waypoints tab wears, for the reason icons.def gives:
               one id per job, and both are saying "somewhere on Earth". */
            const int box = inkcell_fb_icon_box(state, scale);
            inkcell_fb_draw_icon(state, cx - box / 2, cy + cap / 2, INKCELL_ICON_POSITION, scale,
                                 paint.fill, ground);
        } else {
            fb_map_disc(state, cx, cy, radius, paint.fill);
            if (marker->kind == MESH_UI_MAP_MARKER_SELF) {
                /* A hole in the middle, which is what tells our own radio apart from a node at a
                   glance without spending a second colour on it. */
                fb_map_disc(state, cx, cy, radius / 2, ground);
            }
        }

        if (taken_count < FB_MAP_BOXES_MAX) {
            taken[taken_count++] = (struct fb_map_box){
                .x = cx - radius, .y = cy - radius, .w = radius * 2, .h = radius * 2};
        }
    }

    /*
     * The names, over the markers and around each other.
     *
     * Greedy and in build order, so what survives a crowded corner is what the roster already
     * ranked highest - our own radio first, then the nodes in the order the list shows them.
     *
     * A name tries four places before it gives up: beside its marker to the right, then the
     * left, then above and below. One place was the whole of it once, and the marker that lost
     * was our own radio: it is first in the order, but every *marker* claims its box before any
     * name does, so a node standing a few pixels to its right took the only spot "HOME" had and
     * the map drew the one position the reader most wants to find without a name.
     *
     * A name that fits nowhere is not shortened - a truncated name is one the reader cannot
     * match against the list they came from - and it is not dropped silently either. It is
     * counted onto the nearest name that did find room, as "FXTR +1": a cluster the reader can
     * see is several positions, where a bare dot beside one name read as a map that had lost
     * track of the rest. The count is added only where it fits too; a count that would cover a
     * neighbour is the collision this pass exists to avoid.
     */
    struct fb_map_placed {
        struct fb_map_box box;
        const struct mesh_ui_map_marker *marker;
        int cx;
        int cy;
        uint32_t more;
        size_t taken_at; /* its own entry in `taken`, or FB_MAP_BOXES_MAX for none */
    };
    struct fb_map_placed placed[FB_MAP_LABELS_MAX];
    size_t placed_count = 0U;
    struct fb_map_box crowded[FB_MAP_BOXES_MAX]; /* where a name had no room: its marker's centre */
    size_t crowded_count = 0U;
    const int text_h = inkcell_scale_px((int)inkcell_fb_font(state)->height, scale);
    const int label_gap = inkcell_fb_space_at(state, INKCELL_SPACE_XS, scale);
    for (uint32_t i = 0; i < view.count && placed_count < FB_MAP_LABELS_MAX; ++i) {
        const struct mesh_ui_map_marker *marker = &view.markers[i];
        if (marker->label[0] == '\0') {
            continue;
        }
        struct mesh_map_placement placement;
        if (!mesh_map_viewport_place(&viewport, marker->latitude_i, marker->longitude_i,
                                     &placement) ||
            !placement.visible) {
            continue;
        }
        const int cx = body.x + placement.x;
        const int cy = body.y + placement.y;
        /*
         * The box is the one the text occupies, which is the cell's height and not the cap's.
         *
         * inkcell_fb_draw_text() places a run by the top of its cell (fb_draw_glyph_ramp()), so a
         * box measured in cap heights and a run drawn from the marker's middle were a name
         * reserving a rectangle a line above where it landed - collisions tested against nothing,
         * and once there was a halo to draw, a halo in the wrong place.
         */
        /* Measured: this width is what the bounds check drops the label on, and what the plate
           behind it is sized to. */
        const int w = inkcell_fb_text_width(state, marker->label, scale);
        const struct fb_map_box candidates[] = {
            {.x = cx + radius + label_gap, .y = cy - text_h / 2, .w = w, .h = text_h},
            {.x = cx - radius - label_gap - w, .y = cy - text_h / 2, .w = w, .h = text_h},
            {.x = cx - w / 2, .y = cy - radius - label_gap - text_h, .w = w, .h = text_h},
            {.x = cx - w / 2, .y = cy + radius + label_gap, .w = w, .h = text_h},
        };
        const struct fb_map_box *chosen = NULL;
        for (size_t c = 0; c < INKWELL_ARRAY_LEN(candidates) && chosen == NULL; ++c) {
            const struct fb_map_box *label = &candidates[c];
            if (label->x < body.x || label->x + label->w >= body.x + body.w || label->y < body.y ||
                label->y + label->h >= body.y + body.h) {
                continue;
            }
            bool clear = true;
            for (size_t j = 0; j < taken_count && clear; ++j) {
                clear = !fb_map_boxes_overlap(label, &taken[j]);
            }
            if (clear) {
                chosen = label;
            }
        }
        if (chosen == NULL) {
            if (crowded_count < FB_MAP_BOXES_MAX) {
                crowded[crowded_count++] = (struct fb_map_box){.x = cx, .y = cy};
            }
            continue;
        }
        size_t taken_at = FB_MAP_BOXES_MAX;
        if (taken_count < FB_MAP_BOXES_MAX) {
            taken_at = taken_count;
            taken[taken_count++] = *chosen;
        }
        placed[placed_count++] = (struct fb_map_placed){
            .box = *chosen, .marker = marker, .cx = cx, .cy = cy, .taken_at = taken_at};
    }

    /* Each crowded-out name goes to the nearest name that was placed, if one is near enough to
       read as the same cluster: a few lines of text in any direction. Farther than that, a count
       would be claiming a group the reader cannot see. */
    const int64_t cluster_reach = (int64_t)text_h * 3;
    for (size_t k = 0; k < crowded_count; ++k) {
        size_t nearest = placed_count;
        int64_t best = cluster_reach * cluster_reach + 1;
        for (size_t p = 0; p < placed_count; ++p) {
            const int64_t dx = (int64_t)placed[p].cx - crowded[k].x;
            const int64_t dy = (int64_t)placed[p].cy - crowded[k].y;
            if (dx * dx + dy * dy < best) {
                best = dx * dx + dy * dy;
                nearest = p;
            }
        }
        if (nearest < placed_count) {
            placed[nearest].more += 1U;
        }
    }

    for (size_t p = 0; p < placed_count; ++p) {
        const struct fb_map_placed *label = &placed[p];
        char text[MESH_UI_MAP_LABEL_MAX + 16];
        inkwell_str_copy(text, sizeof text, label->marker->label);
        int x = label->box.x;
        if (label->more > 0U) {
            char counted[sizeof text];
            inkcell_str_format(counted, sizeof counted, MESH_STR_MAP_LABEL_MORE,
                               label->marker->label, (unsigned)label->more);
            /* Grown away from its marker, so a name to the left of its dot keeps its right edge
               against the dot. */
            struct fb_map_box grown = label->box;
            grown.w = inkcell_fb_text_width(state, counted, scale);
            if (label->box.x + label->box.w <= label->cx) {
                grown.x = label->box.x + label->box.w - grown.w;
            }
            bool clear = grown.x >= body.x && grown.x + grown.w < body.x + body.w;
            for (size_t j = 0; j < taken_count && clear; ++j) {
                clear = j == label->taken_at || !fb_map_boxes_overlap(&grown, &taken[j]);
            }
            if (clear) {
                inkwell_str_copy(text, sizeof text, counted);
                x = grown.x;
                /* The grown box is the one on the panel now, so the next count is checked
                   against it: two neighbours each growing into the gap between them would
                   otherwise both find it clear and write over each other. */
                if (label->taken_at < FB_MAP_BOXES_MAX) {
                    taken[label->taken_at] = grown;
                }
            }
        }
        const struct inkcell_paint paint = inkcell_fb_paint(
            state, fb_map_marker_family(label->marker), INKCELL_SLOT_BASE, INKCELL_STATE_REST);
        fb_map_text(state, x, label->box.y, text, scale, paint.fill, ground, basemap);
    }

    uint32_t selected = 0U;
    const bool on_something = mesh_ui_map_selected(&view, &viewport, &selected);
    fb_map_draw_crosshair(state, &body, on_something);
    fb_map_draw_scale(state, &viewport, &body, snapshot->settings.units == 1U, basemap, scale);
    if (basemap) {
        fb_map_draw_attribution(
            state, &body, mesh_map_stack_attribution(&fb_app_of(state)->basemap->stack), scale);
    }
    fb_map_clip_pop(state, &clip);

    /* Outside the box, because it is what the map has to say rather than part of what it draws. */
    fb_map_draw_selection(state, snapshot, &view, &viewport, selection_y, scale);
}
