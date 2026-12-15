#include "android_framework_internal.h"
#include "../render/font_8x16.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Material / Android 7.1.2 Nougat Dark OLED Palette (0xAARRGGBB)
 * ========================================================================= */
#define COL_BG_OLED         0xFF0B0F14u
#define COL_STATUS_BG       0xFF05080Cu
#define COL_APPBAR_BG       0xFF00796Bu
#define COL_APPBAR_SUB      0xFFB2DFDBu
#define COL_NAV_BG          0xFF080C10u
#define COL_NAV_BORDER      0xFF1F2B38u
#define COL_NAV_PRESS       0xFF1A2836u

#define COL_CARD_BG         0xFF151D27u
#define COL_CARD_PRESS      0xFF1F2D3Du
#define COL_CARD_BORDER     0xFF283748u
#define COL_CARD_ACCENT     0xFF00BFA5u

#define COL_BTN_BG          0xFF009688u
#define COL_BTN_PRESS       0xFF00BFA5u
#define COL_BTN_TEXT        0xFFFFFFFFu

#define COL_EDIT_BG         0xFF1B2430u
#define COL_EDIT_BORDER     0xFF455A64u
#define COL_EDIT_FOCUS      0xFF00E5FFu

#define COL_TEXT_PRIMARY    0xFFECEFF1u
#define COL_TEXT_SECONDARY  0xFF90A4AEu
#define COL_TEXT_MUTED      0xFF607D8Bu

#define COL_BADGE_GREEN     0xFF00C853u
#define COL_BADGE_RED       0xFFE53935u
#define COL_BADGE_TEAL      0xFF00897Bu
#define COL_BADGE_BLUE      0xFF1E88E5u
#define COL_TOAST_BG        0xE6263238u

/* =========================================================================
 * View Creation, Hierarchy & Properties
 * ========================================================================= */

android_view_t *aview_create(android_view_kind_t kind) {
    android_view_t *v = (android_view_t *)calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->kind = kind;
    v->visibility = AVIEW_VISIBLE;
    v->orientation = AORIENT_VERTICAL;
    v->text_size_sp = 16.0f;
    return v;
}

android_view_t *aview_create_by_name(const char *type_name) {
    if (!type_name) return aview_create(AVIEW_BASE);
    if (strstr(type_name, "LinearLayout")) return aview_create(AVIEW_LINEAR_LAYOUT);
    if (strstr(type_name, "FrameLayout"))  return aview_create(AVIEW_FRAME_LAYOUT);
    if (strstr(type_name, "ScrollView"))   return aview_create(AVIEW_SCROLL_VIEW);
    if (strstr(type_name, "EditText"))     return aview_create(AVIEW_EDIT_TEXT);
    if (strstr(type_name, "Button"))       return aview_create(AVIEW_BUTTON);
    if (strstr(type_name, "TextView"))     return aview_create(AVIEW_TEXT_VIEW);
    if (strstr(type_name, "SurfaceView"))  return aview_create(AVIEW_SURFACE_VIEW);
    if (strstr(type_name, "WebView"))      return aview_create(AVIEW_WEB_VIEW);
    return aview_create(AVIEW_BASE);
}

void aview_free(android_view_t *v) {
    free(v);
}

void aview_add_child(android_view_t *parent, android_view_t *child) {
    if (!parent || !child || parent == child) return;
    if (parent->child_count >= ANDROID_MAX_VIEW_CHILDREN) return;
    /* Prevent duplicate insertion */
    for (size_t i = 0; i < parent->child_count; i++) {
        if (parent->children[i] == child) return;
    }
    child->parent = parent;
    parent->children[parent->child_count++] = child;
}

void aview_remove_all_children(android_view_t *parent) {
    if (!parent) return;
    for (size_t i = 0; i < parent->child_count; i++) {
        if (parent->children[i]) {
            parent->children[i]->parent = NULL;
        }
        parent->children[i] = NULL;
    }
    parent->child_count = 0;
}

android_view_t *aview_find_by_id(android_view_t *root, int32_t id) {
    if (!root || id == 0) return NULL;
    if (root->id == id) return root;
    for (size_t i = 0; i < root->child_count; i++) {
        android_view_t *found = aview_find_by_id(root->children[i], id);
        if (found) return found;
    }
    return NULL;
}

void aview_set_text(android_view_t *v, const char *text) {
    if (!v) return;
    if (!text) {
        v->text[0] = '\0';
        return;
    }
    snprintf(v->text, sizeof(v->text), "%s", text);
}

const char *aview_get_text(const android_view_t *v) {
    if (!v) return "";
    return v->text;
}

void aview_set_hint(android_view_t *v, const char *hint) {
    if (!v) return;
    if (!hint) {
        v->hint[0] = '\0';
        return;
    }
    snprintf(v->hint, sizeof(v->hint), "%s", hint);
}

/* =========================================================================
 * View Measurement & Layout Engine
 * ========================================================================= */

static int view_font_scale(const android_view_t *v, int ui_scale) {
    int s = ui_scale > 0 ? ui_scale : 1;
    float sp = v ? v->text_size_sp : 16.0f;
    if (sp <= 0.0f) sp = 16.0f;
    int base = 2;
    if (sp < 14.5f) base = 1;
    else if (sp >= 26.0f) base = 3;
    return base * s;
}

static int count_wrapped_lines(const char *text, int max_w, int scale) {
    if (!text || !*text) return 1;
    if (scale < 1) scale = 1;
    int char_w = FONT8X16_WIDTH * scale;
    int max_chars = max_w / char_w;
    if (max_chars < 1) max_chars = 1;

    int lines = 0;
    const char *p = text;
    while (*p) {
        int len = 0;
        int last_space = -1;
        while (p[len] && p[len] != '\n' && len < max_chars) {
            if (p[len] == ' ') last_space = len;
            len++;
        }
        int advance = len;
        if (p[len] == '\n') {
            advance = len + 1;
        } else if (p[len] != '\0' && last_space > 0) {
            advance = last_space + 1;
        }
        lines++;
        p += advance;
    }
    return lines > 0 ? lines : 1;
}

static void view_padding_px(const android_view_t *v, int ui_scale,
                            int *pl, int *pt, int *pr, int *pb) {
    int s = ui_scale > 0 ? ui_scale : 1;
    if (v->has_custom_padding) {
        /* Cap huge raw pixel paddings from apps targeting xxhdpi */
        int l = v->pad_l;
        int t = v->pad_t;
        int r = v->pad_r;
        int b = v->pad_b;
        if (l > 48) l = 48;
        if (t > 48) t = 48;
        if (r > 48) r = 48;
        if (b > 48) b = 48;
        *pl = l * s;
        *pt = t * s;
        *pr = r * s;
        *pb = b * s;
        return;
    }
    if (v->kind == AVIEW_LINEAR_LAYOUT || v->kind == AVIEW_FRAME_LAYOUT) {
        int def = (v->parent == NULL) ? (16 * s) : (6 * s);
        *pl = def; *pt = def; *pr = def; *pb = def;
    } else if (v->kind == AVIEW_TEXT_VIEW || v->kind == AVIEW_WEB_VIEW) {
        *pl = 8 * s; *pt = 6 * s; *pr = 8 * s; *pb = 6 * s;
    } else if (v->kind == AVIEW_BUTTON) {
        *pl = 16 * s; *pt = 10 * s; *pr = 16 * s; *pb = 10 * s;
    } else if (v->kind == AVIEW_EDIT_TEXT) {
        *pl = 14 * s; *pt = 10 * s; *pr = 14 * s; *pb = 10 * s;
    } else {
        *pl = 0; *pt = 0; *pr = 0; *pb = 0;
    }
}

static void aview_measure(android_view_t *v, int avail_w, int avail_h, int ui_scale) {
    if (!v) return;
    if (v->visibility == AVIEW_GONE) {
        v->measured_w = 0;
        v->measured_h = 0;
        return;
    }

    int s = ui_scale > 0 ? ui_scale : 1;
    int pl, pt, pr, pb;
    view_padding_px(v, s, &pl, &pt, &pr, &pb);
    int inner_w = avail_w - pl - pr;
    if (inner_w < 32 * s) inner_w = 32 * s;

    switch (v->kind) {
        case AVIEW_TEXT_VIEW:
        case AVIEW_WEB_VIEW: {
            int fscale = view_font_scale(v, s);
            int line_gap = 4 * s;
            int lines = count_wrapped_lines(v->text, inner_w, fscale);
            int line_h = FONT8X16_HEIGHT * fscale + line_gap;
            v->measured_w = avail_w;
            v->measured_h = pt + pb + lines * line_h;
            if (v->measured_h < 34 * s) v->measured_h = 34 * s;
            break;
        }
        case AVIEW_BUTTON: {
            int fscale = view_font_scale(v, s);
            int tw = 0, th = 0;
            canvas_measure_text(v->text[0] ? v->text : "Button", fscale, &tw, &th);
            v->measured_w = avail_w;
            v->measured_h = th + pt + pb;
            if (v->measured_h < 52 * s) v->measured_h = 52 * s;
            break;
        }
        case AVIEW_EDIT_TEXT: {
            int fscale = view_font_scale(v, s);
            int th = FONT8X16_HEIGHT * fscale;
            v->measured_w = avail_w;
            v->measured_h = th + pt + pb + 6 * s;
            if (v->measured_h < 56 * s) v->measured_h = 56 * s;
            break;
        }
        case AVIEW_SURFACE_VIEW: {
            v->measured_w = avail_w;
            v->measured_h = 200 * s;
            break;
        }
        case AVIEW_SCROLL_VIEW: {
            int content_h = pt + pb;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                aview_measure(ch, inner_w, avail_h, s);
                content_h += ch->measured_h;
            }
            v->content_h = content_h;
            v->measured_w = avail_w;
            v->measured_h = avail_h > 0 ? avail_h : content_h;
            break;
        }
        case AVIEW_FRAME_LAYOUT: {
            int max_h = 0;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                aview_measure(ch, inner_w, avail_h - pt - pb, s);
                if (ch->measured_h > max_h) max_h = ch->measured_h;
            }
            v->measured_w = avail_w;
            v->measured_h = pt + pb + max_h;
            if (v->parent == NULL && v->measured_h < avail_h) v->measured_h = avail_h;
            break;
        }
        case AVIEW_LINEAR_LAYOUT: {
            int gap = 12 * s;
            if (v->orientation == AORIENT_HORIZONTAL) {
                int vis_cnt = 0;
                for (size_t i = 0; i < v->child_count; i++) {
                    if (v->children[i] && v->children[i]->visibility != AVIEW_GONE) vis_cnt++;
                }
                int cell_w = vis_cnt > 0 ? (inner_w - gap * (vis_cnt - 1)) / vis_cnt : inner_w;
                if (cell_w < 32 * s) cell_w = 32 * s;
                int max_h = 0;
                for (size_t i = 0; i < v->child_count; i++) {
                    android_view_t *ch = v->children[i];
                    if (!ch || ch->visibility == AVIEW_GONE) continue;
                    aview_measure(ch, cell_w, avail_h - pt - pb, s);
                    if (ch->measured_h > max_h) max_h = ch->measured_h;
                }
                v->measured_w = avail_w;
                v->measured_h = pt + pb + max_h;
            } else {
                int total_h = pt + pb;
                int vis_idx = 0;
                for (size_t i = 0; i < v->child_count; i++) {
                    android_view_t *ch = v->children[i];
                    if (!ch || ch->visibility == AVIEW_GONE) continue;
                    if (vis_idx > 0) total_h += gap;
                    aview_measure(ch, inner_w, avail_h, s);
                    total_h += ch->measured_h;
                    vis_idx++;
                }
                v->content_h = total_h;
                v->measured_w = avail_w;
                v->measured_h = total_h;
                if (v->parent == NULL && v->measured_h < avail_h) v->measured_h = avail_h;
            }
            break;
        }
        case AVIEW_BASE:
        default: {
            v->measured_w = avail_w;
            v->measured_h = 32 * s;
            break;
        }
    }
}

static void aview_layout(android_view_t *v, int x, int y, int w, int h, int ui_scale) {
    if (!v) return;
    v->x = x;
    v->y = y;
    v->w = w;
    v->h = h;
    if (v->visibility == AVIEW_GONE) return;

    int s = ui_scale > 0 ? ui_scale : 1;
    int pl, pt, pr, pb;
    view_padding_px(v, s, &pl, &pt, &pr, &pb);
    int inner_x = x + pl;
    int inner_y = y + pt;
    int inner_w = w - pl - pr;
    int inner_h = h - pt - pb;
    if (inner_w < 0) inner_w = 0;
    if (inner_h < 0) inner_h = 0;

    if (v->kind == AVIEW_SCROLL_VIEW) {
        int max_scroll = v->content_h - h;
        if (max_scroll < 0) max_scroll = 0;
        if (v->scroll_y < 0) v->scroll_y = 0;
        if (v->scroll_y > max_scroll) v->scroll_y = max_scroll;
        int cy = inner_y - v->scroll_y;
        for (size_t i = 0; i < v->child_count; i++) {
            android_view_t *ch = v->children[i];
            if (!ch || ch->visibility == AVIEW_GONE) continue;
            aview_layout(ch, inner_x, cy, inner_w, ch->measured_h, s);
            cy += ch->measured_h;
        }
    } else if (v->kind == AVIEW_FRAME_LAYOUT) {
        for (size_t i = 0; i < v->child_count; i++) {
            android_view_t *ch = v->children[i];
            if (!ch || ch->visibility == AVIEW_GONE) continue;
            aview_layout(ch, inner_x, inner_y, inner_w,
                         ch->measured_h < inner_h ? ch->measured_h : inner_h, s);
        }
    } else if (v->kind == AVIEW_LINEAR_LAYOUT) {
        int gap = 12 * s;
        if (v->orientation == AORIENT_HORIZONTAL) {
            int vis_cnt = 0;
            for (size_t i = 0; i < v->child_count; i++) {
                if (v->children[i] && v->children[i]->visibility != AVIEW_GONE) vis_cnt++;
            }
            int cell_w = vis_cnt > 0 ? (inner_w - gap * (vis_cnt - 1)) / vis_cnt : inner_w;
            int cx = inner_x;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                aview_layout(ch, cx, inner_y, cell_w, ch->measured_h, s);
                cx += cell_w + gap;
            }
        } else {
            int max_scroll = v->content_h - h;
            if (max_scroll < 0) max_scroll = 0;
            if (v->scroll_y < 0) v->scroll_y = 0;
            if (v->scroll_y > max_scroll) v->scroll_y = max_scroll;
            int cy = inner_y - v->scroll_y;
            int vis_idx = 0;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                if (vis_idx > 0) cy += gap;
                aview_layout(ch, inner_x, cy, inner_w, ch->measured_h, s);
                cy += ch->measured_h;
                vis_idx++;
            }
        }
    }
}

void aview_layout_tree(android_view_t *root, int x, int y, int w, int h, int ui_scale) {
    if (!root) return;
    aview_measure(root, w, h, ui_scale);
    aview_layout(root, x, y, w, h, ui_scale);
}

/* =========================================================================
 * View Tree Rendering
 * ========================================================================= */

void aview_render_tree(canvas_t *c, const android_view_t *v, int ui_scale, unsigned int frame) {
    if (!c || !v || v->visibility != AVIEW_VISIBLE) return;
    int s = ui_scale > 0 ? ui_scale : 1;
    int pl, pt, pr, pb;
    view_padding_px(v, s, &pl, &pt, &pr, &pb);

    if (v->has_bg_color) {
        if (v->kind == AVIEW_BUTTON || v->kind == AVIEW_EDIT_TEXT) {
            canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 8 * s, v->bg_color);
        } else {
            canvas_fill_rect(c, v->x, v->y, v->w, v->h, v->bg_color);
        }
    }

    switch (v->kind) {
        case AVIEW_TEXT_VIEW:
        case AVIEW_WEB_VIEW: {
            if (!v->has_bg_color && v->kind == AVIEW_WEB_VIEW) {
                canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 8 * s, COL_CARD_BG);
                canvas_stroke_round_rect(c, v->x, v->y, v->w, v->h, 8 * s, s, COL_CARD_BORDER);
            }
            uint32_t col = v->has_text_color ? v->text_color : COL_TEXT_PRIMARY;
            int fscale = view_font_scale(v, s);
            const char *txt = v->text[0] ? v->text : "";
            canvas_draw_text_wrapped(c, v->x + pl, v->y + pt,
                                     v->w - pl - pr, v->h - pt - pb,
                                     txt, fscale, 4 * s, col);
            break;
        }
        case AVIEW_BUTTON: {
            uint32_t bg = v->has_bg_color ? v->bg_color : COL_BTN_BG;
            if (v->pressed) bg = COL_BTN_PRESS;
            /* Subtle drop shadow */
            canvas_fill_round_rect(c, v->x, v->y + 3 * s, v->w, v->h, 8 * s, 0x55000000u);
            canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 8 * s, bg);
            if (v->pressed) {
                canvas_stroke_round_rect(c, v->x, v->y, v->w, v->h, 8 * s, 2 * s, 0xFFFFFFFFu);
            }
            uint32_t fg = v->has_text_color ? v->text_color : COL_BTN_TEXT;
            int fscale = view_font_scale(v, s);
            const char *lbl = v->text[0] ? v->text : "BUTTON";
            int tw = 0, th = 0;
            canvas_measure_text(lbl, fscale, &tw, &th);
            int tx = v->x + (v->w - tw) / 2;
            int ty = v->y + (v->h - th) / 2;
            if (tx < v->x + pl) tx = v->x + pl;
            canvas_clip_push(c, v->x + 4 * s, v->y, v->w - 8 * s, v->h);
            canvas_draw_text(c, tx, ty, lbl, fscale, fg);
            canvas_clip_pop(c);
            break;
        }
        case AVIEW_EDIT_TEXT: {
            uint32_t bg = v->has_bg_color ? v->bg_color : COL_EDIT_BG;
            canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 6 * s, bg);
            uint32_t border = v->focused ? COL_EDIT_FOCUS : COL_EDIT_BORDER;
            canvas_stroke_round_rect(c, v->x, v->y, v->w, v->h, 6 * s, s, border);
            /* Material bottom accent bar */
            canvas_fill_rect(c, v->x + 4 * s, v->y + v->h - 3 * s, v->w - 8 * s, 3 * s, border);

            int fscale = view_font_scale(v, s);
            int th = FONT8X16_HEIGHT * fscale;
            int tx = v->x + pl;
            int ty = v->y + (v->h - th) / 2;

            canvas_clip_push(c, v->x + pl, v->y + 2 * s, v->w - pl - pr, v->h - 4 * s);
            if (v->text[0]) {
                uint32_t fg = v->has_text_color ? v->text_color : COL_TEXT_PRIMARY;
                /* Scroll text horizontally if longer than field */
                int tw = 0, mh = 0;
                canvas_measure_text(v->text, fscale, &tw, &mh);
                int avail = v->w - pl - pr - 8 * s;
                int draw_x = tx;
                if (tw > avail) draw_x = tx - (tw - avail);
                canvas_draw_text(c, draw_x, ty, v->text, fscale, fg);
                if (v->focused && ((frame / 25u) % 2u == 0u)) {
                    canvas_fill_rect(c, draw_x + tw + 2 * s, ty + 2 * s, 3 * s, th - 4 * s, COL_EDIT_FOCUS);
                }
            } else {
                const char *hint = v->hint[0] ? v->hint : "Type on Passport keyboard...";
                canvas_draw_text(c, tx, ty, hint, fscale, COL_TEXT_MUTED);
                if (v->focused && ((frame / 25u) % 2u == 0u)) {
                    canvas_fill_rect(c, tx, ty + 2 * s, 3 * s, th - 4 * s, COL_EDIT_FOCUS);
                }
            }
            canvas_clip_pop(c);
            break;
        }
        case AVIEW_SURFACE_VIEW: {
            if (!v->has_bg_color) {
                canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 6 * s, 0xFF101820u);
            }
            canvas_stroke_round_rect(c, v->x, v->y, v->w, v->h, 6 * s, s, COL_CARD_BORDER);
            if (v->surface_draw_fn) {
                canvas_clip_push(c, v->x, v->y, v->w, v->h);
                v->surface_draw_fn(c, v, v->surface_ud);
                canvas_clip_pop(c);
            } else {
                canvas_draw_text(c, v->x + 12 * s, v->y + 12 * s,
                                 "SurfaceView (GLES2/Canvas)", s, COL_TEXT_MUTED);
            }
            break;
        }
        case AVIEW_SCROLL_VIEW:
        case AVIEW_LINEAR_LAYOUT:
        case AVIEW_FRAME_LAYOUT:
        case AVIEW_BASE:
        default: {
            canvas_clip_push(c, v->x, v->y, v->w, v->h);
            for (size_t i = 0; i < v->child_count; i++) {
                aview_render_tree(c, v->children[i], s, frame);
            }
            /* Scrollbar indicator when scrollable */
            if ((v->kind == AVIEW_SCROLL_VIEW || v->kind == AVIEW_LINEAR_LAYOUT) &&
                v->content_h > v->h && v->h > 20 * s) {
                int bar_h = (v->h * v->h) / v->content_h;
                if (bar_h < 24 * s) bar_h = 24 * s;
                int max_scroll = v->content_h - v->h;
                int bar_y = v->y + (max_scroll > 0 ? (v->scroll_y * (v->h - bar_h)) / max_scroll : 0);
                canvas_fill_round_rect(c, v->x + v->w - 6 * s, bar_y, 4 * s, bar_h, 2 * s, 0x8890A4AEu);
            }
            canvas_clip_pop(c);
            break;
        }
    }
}

/* =========================================================================
 * View Hit-Testing & Keyboard Input
 * ========================================================================= */

static int rect_contains(int x, int y, int w, int h, int px, int py) {
    return px >= x && px < x + w && py >= y && py < y + h;
}

android_view_t *aview_hit_test(android_view_t *v, int px, int py) {
    if (!v || v->visibility != AVIEW_VISIBLE) return NULL;
    if (!rect_contains(v->x, v->y, v->w, v->h, px, py)) return NULL;

    /* Traverse children in reverse paint order (topmost first) */
    for (size_t i = v->child_count; i > 0; i--) {
        android_view_t *hit = aview_hit_test(v->children[i - 1], px, py);
        if (hit) return hit;
    }
    return v;
}

android_view_t *aview_find_scroll_ancestor(android_view_t *v) {
    while (v) {
        if ((v->kind == AVIEW_SCROLL_VIEW || v->kind == AVIEW_LINEAR_LAYOUT) &&
            v->content_h > v->h) {
            return v;
        }
        v = v->parent;
    }
    return NULL;
}

int aview_handle_key(android_view_t *focused, int flags, int sym) {
    if (!focused || focused->kind != AVIEW_EDIT_TEXT) return 0;
    if (!(flags & ANDROID_KEY_FLAG_DOWN)) return 1; /* swallow key-up while focused */

    size_t len = strlen(focused->text);

    /* Backspace: ASCII BS(0x08), DEL(0x7F), QNX/X11 BackSpace (0xF008 / 0xFF08) */
    if (sym == 0x08 || sym == 0x7F || sym == 0xF008 || sym == 0xFF08) {
        if (len > 0) {
            focused->text[len - 1] = '\0';
        }
        return 1;
    }

    /* Enter / Return: ASCII CR/LF, QNX/X11 Return (0xF00D / 0xFF0D) */
    if (sym == '\r' || sym == '\n' || sym == 0xF00D || sym == 0xFF0D) {
        if (len + 1 < sizeof(focused->text)) {
            /* Append space or newline? Single-line EditText triggers click/submit if set, else newline */
            if (focused->native_on_click || focused->click_listener_obj) {
                return 2; /* signal submit */
            }
            focused->text[len] = '\n';
            focused->text[len + 1] = '\0';
        }
        return 1;
    }

    /* Printable ASCII (Passport physical QWERTY keyboard) */
    if (sym >= 0x20 && sym <= 0x7E) {
        if (len + 1 < sizeof(focused->text)) {
            focused->text[len] = (char)sym;
            focused->text[len + 1] = '\0';
        }
        return 1;
    }

    return 0;
}

/* =========================================================================
 * Android 7.1.2 Chrome Geometry Helpers (Deterministic for 720p & 1440p)
 * ========================================================================= */

static int status_bar_h(const android_runtime_t *rt) {
    return 44 * rt->ui_scale;
}

static int app_bar_h(const android_runtime_t *rt) {
    return 52 * rt->ui_scale;
}

static int nav_bar_h(const android_runtime_t *rt) {
    return 56 * rt->ui_scale;
}

void aui_activity_viewport(const android_runtime_t *rt, canvas_rect_t *out) {
    if (!rt || !out) return;
    int top = status_bar_h(rt) + app_bar_h(rt);
    int bot = rt->height - nav_bar_h(rt);
    out->x = 0;
    out->y = top;
    out->w = rt->width;
    out->h = bot > top ? (bot - top) : 0;
}

int aui_launcher_card_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out) {
    if (!rt || !out) return -1;
    int s = rt->ui_scale;
    int margin = 20 * s;
    int gap = 16 * s;
    int grid_top = 192 * s - rt->launcher_scroll_y;
    int card_w = (rt->width - margin * 2 - gap) / 2;
    int card_h = 128 * s;

    int col = (int)(idx % 2u);
    int row = (int)(idx / 2u);
    out->x = margin + col * (card_w + gap);
    out->y = grid_top + row * (card_h + gap);
    out->w = card_w;
    out->h = card_h;
    return 0;
}

int aui_launcher_hit_card(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    int top_limit = status_bar_h(rt);
    int bot_limit = rt->height - nav_bar_h(rt);
    if (y < top_limit || y >= bot_limit) return -1;
    for (size_t i = 0; i < rt->package_count; i++) {
        canvas_rect_t r;
        aui_launcher_card_rect(rt, i, &r);
        if (rect_contains(r.x, r.y, r.w, r.h, x, y)) {
            return (int)i;
        }
    }
    return -1;
}

static canvas_rect_t launcher_rescan_btn_rect(const android_runtime_t *rt) {
    int s = rt->ui_scale;
    canvas_rect_t r;
    r.w = 132 * s;
    r.h = 34 * s;
    r.x = rt->width - 20 * s - r.w;
    r.y = 152 * s;
    return r;
}

int aui_launcher_hit_rescan(const android_runtime_t *rt, int x, int y) {
    if (!rt) return 0;
    canvas_rect_t r = launcher_rescan_btn_rect(rt);
    return rect_contains(r.x, r.y, r.w, r.h, x, y);
}

int aui_nav_bar_hit(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    int nh = nav_bar_h(rt);
    if (y < rt->height - nh || y >= rt->height) return -1;
    int third = rt->width / 3;
    if (x < third) return 0;      /* Back */
    if (x < third * 2) return 1;  /* Home */
    return 2;                     /* Info / Logs */
}

int aui_appbar_close_hit(const android_runtime_t *rt, int x, int y) {
    if (!rt) return 0;
    int s = rt->ui_scale;
    int top = status_bar_h(rt);
    int ah = app_bar_h(rt);
    return rect_contains(rt->width - 64 * s, top, 64 * s, ah, x, y);
}

/* =========================================================================
 * Chrome Renderers (Status Bar, Nav Bar, Launcher, Activity, Diagnostics)
 * ========================================================================= */

static void draw_status_bar(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int sh = status_bar_h(rt);

    canvas_fill_rect(c, 0, 0, rt->width, sh, COL_STATUS_BG);
    canvas_fill_rect(c, 0, sh - s, rt->width, s, 0xFF1A2530u);

    /* Green status indicator dot */
    uint32_t dot_col = rt->diag_m2a_ok ? COL_BADGE_GREEN : COL_BADGE_RED;
    canvas_fill_circle(c, 22 * s, sh / 2, 6 * s, dot_col);

    /* Left label */
    canvas_draw_text(c, 38 * s, (sh - 16 * s) / 2,
                     "Android 7.1.2  API 25", s, COL_TEXT_PRIMARY);

    /* Right badges: QNX + M2a/M2b + uptime/FPS indicator */
    char right_txt[96];
    unsigned int secs = rt->frame / 60u;
    snprintf(right_txt, sizeof(right_txt), "QNX  M2:%s  %02u:%02u",
             rt->diag_m2a_ok ? "OK" : "ERR", (secs / 60u) % 60u, secs % 60u);
    int tw = 0, th = 0;
    canvas_measure_text(right_txt, s, &tw, &th);
    canvas_draw_text(c, rt->width - tw - 16 * s, (sh - th) / 2,
                     right_txt, s, COL_TEXT_SECONDARY);
}

static void draw_nav_bar(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int nh = nav_bar_h(rt);
    int ny = rt->height - nh;
    int third = rt->width / 3;

    canvas_fill_rect(c, 0, ny, rt->width, nh, COL_NAV_BG);
    canvas_fill_rect(c, 0, ny, rt->width, s, COL_NAV_BORDER);

    for (int i = 0; i < 3; i++) {
        int bx = i * third;
        int bw = (i == 2) ? (rt->width - bx) : third;
        int active = (rt->nav_pressed_idx == i) ||
                     (i == 1 && rt->screen_mode == ASCREEN_LAUNCHER) ||
                     (i == 2 && rt->screen_mode == ASCREEN_DIAGNOSTICS);
        if (rt->nav_pressed_idx == i) {
            canvas_fill_rect(c, bx, ny + s, bw, nh - s, COL_NAV_PRESS);
        }
        uint32_t fg = active ? COL_CARD_ACCENT : COL_TEXT_SECONDARY;
        int cx = bx + bw / 2;
        int cy = ny + nh / 2;

        if (i == 0) {
            /* Back triangle + label */
            int ix = cx - 42 * s;
            canvas_draw_line(c, ix + 10 * s, cy - 8 * s, ix, cy, 2 * s, fg);
            canvas_draw_line(c, ix, cy, ix + 10 * s, cy + 8 * s, 2 * s, fg);
            canvas_draw_line(c, ix + 10 * s, cy - 8 * s, ix + 10 * s, cy + 8 * s, 2 * s, fg);
            canvas_draw_text(c, ix + 18 * s, cy - 8 * s, "BACK", s, fg);
        } else if (i == 1) {
            /* Home circle + label */
            int ix = cx - 36 * s;
            canvas_fill_circle(c, ix, cy, 8 * s, fg);
            canvas_fill_circle(c, ix, cy, 5 * s, COL_NAV_BG);
            canvas_draw_text(c, ix + 16 * s, cy - 8 * s, "HOME", s, fg);
        } else {
            /* Logs/Info square + label */
            int ix = cx - 40 * s;
            canvas_stroke_round_rect(c, ix - 7 * s, cy - 7 * s, 14 * s, 14 * s, 3 * s, 2 * s, fg);
            canvas_draw_text(c, ix + 15 * s, cy - 8 * s, "INFO", s, fg);
        }
    }
}

static void make_app_initials(const char *label, char out[3]) {
    out[0] = 'A'; out[1] = '7'; out[2] = '\0';
    if (!label || !*label) return;
    int n = 0;
    int word_start = 1;
    for (const char *p = label; *p && n < 2; p++) {
        if (*p == ' ' || *p == '.' || *p == '_' || *p == '-') {
            word_start = 1;
        } else if (word_start && isalnum((unsigned char)*p)) {
            out[n++] = (char)toupper((unsigned char)*p);
            word_start = 0;
        }
    }
    if (n == 1 && label[1] && isalnum((unsigned char)label[1])) {
        out[1] = (char)toupper((unsigned char)label[1]);
        n = 2;
    }
    out[n] = '\0';
}

static void draw_launcher(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = status_bar_h(rt);
    int bot = rt->height - nav_bar_h(rt);

    canvas_clip_push(c, 0, top, rt->width, bot - top);

    /* Hero Banner Card */
    int hx = 20 * s;
    int hy = 56 * s;
    int hw = rt->width - 40 * s;
    int hh = 86 * s;
    canvas_fill_round_rect(c, hx, hy, hw, hh, 12 * s, 0xFF10242Bu);
    canvas_stroke_round_rect(c, hx, hy, hw, hh, 12 * s, s, 0xFF1F4B54u);

    /* Left Android Accent Pill */
    canvas_fill_round_rect(c, hx + 16 * s, hy + 16 * s, 54 * s, 54 * s, 12 * s, COL_BTN_BG);
    canvas_draw_text(c, hx + 27 * s, hy + 27 * s, "N7", 2 * s, 0xFFFFFFFFu);

    canvas_draw_text(c, hx + 84 * s, hy + 16 * s, "BB10 Android 7.1.2", 2 * s, 0xFFFFFFFFu);
    canvas_draw_text(c, hx + 84 * s, hy + 52 * s,
                     "Nougat API 25 Userspace Runtime", s, COL_APPBAR_SUB);

    /* Right status pills */
    char badge1[32], badge2[32];
    snprintf(badge1, sizeof(badge1), "M2 %s", rt->diag_m2a_ok ? "PASS" : "FAIL");
    snprintf(badge2, sizeof(badge2), "%zu SHIMS", rt->diag_shim_count);
    int bw = 112 * s;
    int bx = hx + hw - bw - 14 * s;
    canvas_fill_round_rect(c, bx, hy + 14 * s, bw, 26 * s, 6 * s,
                           rt->diag_m2a_ok ? COL_BADGE_GREEN : COL_BADGE_RED);
    int tw = 0, th = 0;
    canvas_measure_text(badge1, s, &tw, &th);
    canvas_draw_text(c, bx + (bw - tw) / 2, hy + 14 * s + (26 * s - th) / 2,
                     badge1, s, 0xFF041208u);

    canvas_fill_round_rect(c, bx, hy + 46 * s, bw, 26 * s, 6 * s, 0xFF1D3440u);
    canvas_measure_text(badge2, s, &tw, &th);
    canvas_draw_text(c, bx + (bw - tw) / 2, hy + 46 * s + (26 * s - th) / 2,
                     badge2, s, COL_TEXT_PRIMARY);

    /* Section header + Rescan button */
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "ANDROID APPS (%zu)", rt->package_count);
    canvas_draw_text(c, 22 * s, 160 * s, hdr, s, COL_CARD_ACCENT);

    canvas_rect_t rbtn = launcher_rescan_btn_rect(rt);
    canvas_fill_round_rect(c, rbtn.x, rbtn.y, rbtn.w, rbtn.h, 8 * s, 0xFF1B2834u);
    canvas_stroke_round_rect(c, rbtn.x, rbtn.y, rbtn.w, rbtn.h, 8 * s, s, COL_CARD_BORDER);
    canvas_measure_text("RESCAN APK", s, &tw, &th);
    canvas_draw_text(c, rbtn.x + (rbtn.w - tw) / 2, rbtn.y + (rbtn.h - th) / 2,
                     "RESCAN APK", s, COL_TEXT_PRIMARY);

    /* App Grid Cards */
    if (rt->package_count == 0) {
        int ex = 20 * s, ey = 196 * s, ew = rt->width - 40 * s, eh = 136 * s;
        canvas_fill_round_rect(c, ex, ey, ew, eh, 12 * s, COL_CARD_BG);
        canvas_stroke_round_rect(c, ex, ey, ew, eh, 12 * s, s, COL_CARD_BORDER);
        canvas_draw_text(c, ex + 20 * s, ey + 24 * s,
                         "No .apk files found yet", 2 * s, COL_TEXT_PRIMARY);
        canvas_draw_text(c, ex + 20 * s, ey + 68 * s,
                         "Drop Android 7 APKs into /accounts/1000/shared/downloads/",
                         s, COL_TEXT_SECONDARY);
        canvas_draw_text(c, ex + 20 * s, ey + 94 * s,
                         "or app/native/assets/ and tap RESCAN APK.",
                         s, COL_TEXT_MUTED);
    } else {
        for (size_t i = 0; i < rt->package_count; i++) {
            const android_package_info_t *pkg = &rt->packages[i];
            canvas_rect_t r;
            aui_launcher_card_rect(rt, i, &r);
            if (r.y + r.h < top || r.y > bot) continue;

            int is_pressed = (rt->launcher_pressed_card == (int)i);
            canvas_fill_round_rect(c, r.x, r.y + 3 * s, r.w, r.h, 12 * s, 0x55000000u);
            canvas_fill_round_rect(c, r.x, r.y, r.w, r.h, 12 * s,
                                   is_pressed ? COL_CARD_PRESS : COL_CARD_BG);
            canvas_stroke_round_rect(c, r.x, r.y, r.w, r.h, 12 * s,
                                     is_pressed ? 2 * s : s,
                                     is_pressed ? COL_CARD_ACCENT : COL_CARD_BORDER);

            /* Colored App Icon Tile */
            int icon_sz = 64 * s;
            int ix = r.x + 14 * s;
            int iy = r.y + 18 * s;
            canvas_fill_round_rect(c, ix, iy, icon_sz, icon_sz, 14 * s, pkg->accent_color);
            char init[3];
            make_app_initials(pkg->label, init);
            canvas_measure_text(init, 2 * s, &tw, &th);
            canvas_draw_text(c, ix + (icon_sz - tw) / 2, iy + (icon_sz - th) / 2,
                             init, 2 * s, 0xFFFFFFFFu);

            /* App Name, Package Name, SDK Badge */
            int tx = ix + icon_sz + 12 * s;
            int max_tw = r.x + r.w - tx - 10 * s;
            const char *app_title = pkg->label[0] ? pkg->label : "Android App";
            int title_scale = 2 * s;
            canvas_measure_text(app_title, title_scale, &tw, &th);
            canvas_clip_push(c, tx, r.y + 10 * s, max_tw, r.h - 20 * s);
            if (tw <= max_tw) {
                canvas_draw_text(c, tx, r.y + 16 * s, app_title, title_scale, COL_TEXT_PRIMARY);
            } else if (s >= 2) {
                int mid_scale = 3;
                canvas_measure_text(app_title, mid_scale, &tw, &th);
                if (tw <= max_tw) {
                    canvas_draw_text(c, tx, r.y + 18 * s, app_title, mid_scale, COL_TEXT_PRIMARY);
                } else {
                    canvas_draw_text(c, tx, r.y + 22 * s, app_title, s, COL_TEXT_PRIMARY);
                    canvas_draw_text(c, tx + 1, r.y + 22 * s, app_title, s, COL_TEXT_PRIMARY);
                }
            } else {
                canvas_draw_text(c, tx, r.y + 22 * s, app_title, s, COL_TEXT_PRIMARY);
                canvas_draw_text(c, tx + 1, r.y + 22 * s, app_title, s, COL_TEXT_PRIMARY);
            }
            canvas_draw_text(c, tx, r.y + 54 * s,
                             pkg->package_name, s, COL_TEXT_SECONDARY);

            char sdk_txt[32];
            snprintf(sdk_txt, sizeof(sdk_txt), "API %d",
                     pkg->target_sdk > 0 ? pkg->target_sdk : 25);
            canvas_fill_round_rect(c, tx, r.y + 84 * s, 68 * s, 24 * s, 6 * s, COL_BADGE_TEAL);
            canvas_draw_text(c, tx + 10 * s, r.y + 88 * s, sdk_txt, s, 0xFFFFFFFFu);

            canvas_draw_text(c, tx + 80 * s, r.y + 88 * s, "LAUNCH >", s, COL_CARD_ACCENT);
            canvas_clip_pop(c);
        }
    }

    /* Footer Info Card (recent logs + drop path hint) */
    int rows = (int)((rt->package_count + 1u) / 2u);
    if (rows < 1) rows = 1;
    int foot_y = 192 * s + rows * (128 * s + 16 * s) + 8 * s - rt->launcher_scroll_y;
    if (foot_y < 476 * s) foot_y = 476 * s;
    int foot_h = bot - foot_y - 12 * s;
    if (foot_h >= 110 * s) {
        canvas_fill_round_rect(c, 20 * s, foot_y, rt->width - 40 * s, foot_h, 12 * s, 0xFF10161Eu);
        canvas_stroke_round_rect(c, 20 * s, foot_y, rt->width - 40 * s, foot_h, 12 * s, s, 0xFF1E2B38u);
        canvas_draw_text(c, 34 * s, foot_y + 12 * s,
                         "RUNTIME STATUS & DROP-IN APKS", s, COL_CARD_ACCENT);
        canvas_draw_text(c, 34 * s, foot_y + 34 * s,
                         "Scan dirs: /accounts/1000/shared/downloads | app/native/assets | data/apks",
                         s, COL_TEXT_SECONDARY);

        /* Show last 3 log lines */
        int ly = foot_y + 58 * s;
        size_t show = rt->log_count < 3 ? rt->log_count : 3;
        size_t start = rt->log_count - show;
        canvas_clip_push(c, 34 * s, ly, rt->width - 68 * s, foot_h - 64 * s);
        for (size_t i = 0; i < show; i++) {
            size_t idx = (rt->log_head + ANDROID_MAX_LOG_LINES - rt->log_count + start + i)
                         % ANDROID_MAX_LOG_LINES;
            canvas_draw_text(c, 34 * s, ly, rt->log_lines[idx], s, COL_TEXT_MUTED);
            ly += 20 * s;
        }
        canvas_clip_pop(c);
    }

    canvas_clip_pop(c);
}

static void draw_activity_screen(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = status_bar_h(rt);
    int ah = app_bar_h(rt);

    android_activity_t *act = afr_top_activity(rt);
    if (!act) {
        draw_launcher(rt);
        return;
    }

    /* Material Nougat App Bar */
    canvas_fill_rect(c, 0, top, rt->width, ah, COL_APPBAR_BG);
    canvas_fill_rect(c, 0, top + ah - 2 * s, rt->width, 2 * s, 0xFF004D40u);

    const char *title = act->title[0] ? act->title : act->package_name;
    canvas_draw_text(c, 18 * s, top + 10 * s, title, 2 * s, 0xFFFFFFFFu);

    /* Right Close (X) button in App Bar */
    int cx = rt->width - 36 * s;
    int cy = top + ah / 2;
    canvas_draw_line(c, cx - 8 * s, cy - 8 * s, cx + 8 * s, cy + 8 * s, 2 * s, 0xFFFFFFFFu);
    canvas_draw_line(c, cx + 8 * s, cy - 8 * s, cx - 8 * s, cy + 8 * s, 2 * s, 0xFFFFFFFFu);

    /* Activity Content Viewport */
    canvas_rect_t vp;
    aui_activity_viewport(rt, &vp);
    canvas_clip_push(c, vp.x, vp.y, vp.w, vp.h);

    if (act->root_view) {
        aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, s);
        aview_render_tree(c, act->root_view, s, rt->frame);
    } else {
        canvas_draw_text(c, vp.x + 24 * s, vp.y + 32 * s,
                         "Activity running (no contentView set)", 2 * s, COL_TEXT_SECONDARY);
    }

    canvas_clip_pop(c);
}

static void draw_diagnostics_screen(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = status_bar_h(rt);
    int ah = app_bar_h(rt);
    int bot = rt->height - nav_bar_h(rt);

    /* Header bar */
    canvas_fill_rect(c, 0, top, rt->width, ah, 0xFF1A237Eu);
    canvas_draw_text(c, 18 * s, top + 10 * s, "Runtime Info & Logs", 2 * s, 0xFFFFFFFFu);

    int cy = top + ah + 14 * s;
    int mx = 18 * s;
    int mw = rt->width - 36 * s;

    canvas_clip_push(c, 0, top + ah, rt->width, bot - (top + ah));

    /* System summary card */
    int card_h = 156 * s;
    canvas_fill_round_rect(c, mx, cy, mw, card_h, 10 * s, COL_CARD_BG);
    canvas_stroke_round_rect(c, mx, cy, mw, card_h, 10 * s, s, COL_CARD_BORDER);

    char line[320];
    snprintf(line, sizeof(line), "M2a Bionic ELF: %s   |   M2b Multi-DSO: %s   |   Shims: %zu",
             rt->diag_m2a_ok ? "PASS" : "FAIL",
             rt->diag_m2b_ok ? "OK" : "ACTIVE",
             rt->diag_shim_count);
    canvas_draw_text(c, mx + 14 * s, cy + 14 * s, line, s,
                     rt->diag_m2a_ok ? COL_BADGE_GREEN : COL_BADGE_RED);

    snprintf(line, sizeof(line), "Detail: %.240s",
             rt->diag_m2a_detail[0] ? rt->diag_m2a_detail : "Android 7.1.2 (API 25) Userspace");
    canvas_draw_text(c, mx + 14 * s, cy + 38 * s, line, s, COL_TEXT_PRIMARY);

    snprintf(line, sizeof(line), "Loaded DSOs (%zu): ", rt->loaded_dso_count);
    for (size_t i = 0; i < rt->loaded_dso_count && i < 4; i++) {
        size_t cur = strlen(line);
        snprintf(line + cur, sizeof(line) - cur, "%s%s", i ? ", " : "", rt->loaded_dsos[i]);
    }
    if (rt->loaded_dso_count == 0) {
        snprintf(line + strlen(line), sizeof(line) - strlen(line), "(libguest_android7.so)");
    }
    canvas_draw_text(c, mx + 14 * s, cy + 62 * s, line, s, COL_TEXT_SECONDARY);

    snprintf(line, sizeof(line), "Discovered APKs: %zu   |   Active Stack Depth: %zu   |   Canvas: %dx%d",
             rt->package_count, rt->activity_count, rt->width, rt->height);
    canvas_draw_text(c, mx + 14 * s, cy + 86 * s, line, s, COL_TEXT_SECONDARY);

    snprintf(line, sizeof(line), "M5 Audio: %s (%zu B)  |  HTTP reqs: %zu  |  microG GMS: SUCCESS(0)",
             rt->m5_audio_hw_available ? "QNX PCM" : "SilentFallback",
             rt->m5_audio_bytes_written, rt->m5_http_requests);
    canvas_draw_text(c, mx + 14 * s, cy + 110 * s, line, s, COL_CARD_ACCENT);

    snprintf(line, sizeof(line), "microG Account: %s", m5_gms_get_stub_account());
    canvas_draw_text(c, mx + 14 * s, cy + 132 * s, line, s, COL_TEXT_MUTED);

    /* Live Logs Card */
    int log_y = cy + card_h + 12 * s;
    int log_h = bot - log_y - 12 * s;
    if (log_h > 60 * s) {
        canvas_fill_round_rect(c, mx, log_y, mw, log_h, 10 * s, 0xFF0E1319u);
        canvas_stroke_round_rect(c, mx, log_y, mw, log_h, 10 * s, s, COL_CARD_BORDER);
        canvas_draw_text(c, mx + 14 * s, log_y + 10 * s, "LIVE RUNTIME LOGS", s, COL_CARD_ACCENT);

        int inner_y = log_y + 34 * s;
        int inner_h = log_h - 42 * s;
        int row_h = 20 * s;
        int max_rows = inner_h / row_h;
        if (max_rows < 1) max_rows = 1;

        size_t show = rt->log_count < (size_t)max_rows ? rt->log_count : (size_t)max_rows;
        size_t start = rt->log_count - show;
        canvas_clip_push(c, mx + 12 * s, inner_y, mw - 24 * s, inner_h);
        for (size_t i = 0; i < show; i++) {
            size_t idx = (rt->log_head + ANDROID_MAX_LOG_LINES - rt->log_count + start + i)
                         % ANDROID_MAX_LOG_LINES;
            const char *msg = rt->log_lines[idx];
            uint32_t col = COL_TEXT_SECONDARY;
            if (strstr(msg, "FAIL") || strstr(msg, "ERR")) col = COL_BADGE_RED;
            else if (strstr(msg, "PASS") || strstr(msg, "OK")) col = COL_BADGE_GREEN;
            else if (strstr(msg, "[ART]") || strstr(msg, "[JNI]")) col = COL_CARD_ACCENT;
            canvas_draw_text(c, mx + 14 * s, inner_y + (int)i * row_h, msg, s, col);
        }
        canvas_clip_pop(c);
    }

    canvas_clip_pop(c);
}

static void draw_toast_overlay(android_runtime_t *rt) {
    if (!rt->toast.active || !rt->toast.text[0]) return;
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int fscale = s;
    int tw = 0, th = 0;
    canvas_measure_text(rt->toast.text, fscale, &tw, &th);
    int pad_x = 22 * s;
    int pad_y = 12 * s;
    int box_w = tw + pad_x * 2;
    if (box_w > rt->width - 40 * s) box_w = rt->width - 40 * s;
    int box_h = th + pad_y * 2;
    int bx = (rt->width - box_w) / 2;
    int by = rt->height - nav_bar_h(rt) - box_h - 18 * s;

    canvas_fill_round_rect(c, bx, by, box_w, box_h, box_h / 2, COL_TOAST_BG);
    canvas_stroke_round_rect(c, bx, by, box_w, box_h, box_h / 2, s, COL_CARD_ACCENT);
    canvas_clip_push(c, bx + 10 * s, by, box_w - 20 * s, box_h);
    canvas_draw_text(c, bx + (box_w - tw) / 2, by + pad_y, rt->toast.text, fscale, 0xFFFFFFFFu);
    canvas_clip_pop(c);
}

void aui_render_frame(android_runtime_t *rt) {
    if (!rt) return;
    canvas_clip_reset(&rt->canvas);
    canvas_clear(&rt->canvas, COL_BG_OLED);

    switch (rt->screen_mode) {
        case ASCREEN_ACTIVITY:
            draw_activity_screen(rt);
            break;
        case ASCREEN_DIAGNOSTICS:
            draw_diagnostics_screen(rt);
            break;
        case ASCREEN_LAUNCHER:
        default:
            draw_launcher(rt);
            break;
    }

    draw_status_bar(rt);
    draw_nav_bar(rt);
    draw_toast_overlay(rt);
}
