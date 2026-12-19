#include "android_framework_internal.h"
#include "../render/font_8x16.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Exact BlackBerry 10.3 Dark Neutral & Sky Blue (KvTheme) Palette
 * Spec: BB10-DESIGN-FUNDAMENTALS.md (SWD-20150323101558865 + BBTube)
 * ========================================================================= */
#define BB10_BG             0xFF000000u /* Pure OLED black root canvas */
#define BB10_CHROME         0xFF191919u /* Bottom ActionBar & header chrome */
#define BB10_CHROME_BTN     0xFF222222u /* Slanted ActionBar button resting fill */
#define BB10_TITLE_BAR      0xFF323232u /* Flat page TitleBar */
#define BB10_DRAWER         0xF5141414u /* Left Tab Sidebar & Right ActionSet Menu */
#define BB10_SCRIM          0x80000000u /* Translucent scrim behind open drawers */
#define BB10_SURFACE        0xFF282828u /* Secondary buttons, pills, status chips */
#define BB10_DIVIDER        0xFF2A2A2Au /* 1px structural hairlines */

#define BB10_TEXT           0xFFF0F0F0u /* Primary readable text */
#define BB10_TEXT_WHITE     0xFFFFFFFFu /* Active tab / button text */
#define BB10_MUTED          0xFF969696u /* Subtitles, package names, metadata */
#define BB10_TERTIARY       0xFF7D7D7Du /* Placeholders, hints, disabled icons */

#define BB10_PRIMARY        0xFF0092CCu /* BB10 Sky Blue accent */
#define BB10_PRIMARY_DARK   0xFF087099u /* Pressed button / active press */
#define BB10_FOCUS_BG       0xFF0B3547u /* Focused row / input fill */
#define BB10_HIGHLIGHT      0xFF00A8DFu /* Focused input border & highlight */

#define BB10_OK             0xFF00B800u /* Connected / PASS / OK */
#define BB10_ERR            0xFFD60000u /* Destructive menu items & errors */
#define BB10_WARN           0xFFE6B400u /* Warnings / Compat Inspector badge */

#define BB10_FLOATING_BG    0xE0191919u /* Translucent FloatingBackBtn */
#define BB10_TOAST_BG       0xE6191919u /* Compact dark BB10 toast pill */

/* =========================================================================
 * View Creation, Hierarchy & Properties
 * ========================================================================= */

android_view_t *aview_create(android_view_kind_t kind) {
    android_view_t *v = (android_view_t *)calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->kind = kind;
    v->visibility = AVIEW_VISIBLE;
    v->orientation = (kind == AVIEW_TABLE_ROW) ? AORIENT_HORIZONTAL : AORIENT_VERTICAL;
    v->text_size_sp = 16.0f;
    v->enabled = 1;
    return v;
}

android_view_t *aview_create_by_name(const char *type_name) {
    if (!type_name) return aview_create(AVIEW_BASE);
    if (strstr(type_name, "TableLayout"))    return aview_create(AVIEW_TABLE_LAYOUT);
    if (strstr(type_name, "TableRow"))       return aview_create(AVIEW_TABLE_ROW);
    if (strstr(type_name, "GridLayout"))     return aview_create(AVIEW_GRID_LAYOUT);
    if (strstr(type_name, "RelativeLayout") || strstr(type_name, "ConstraintLayout") ||
        strstr(type_name, "CoordinatorLayout")) return aview_create(AVIEW_RELATIVE_LAYOUT);
    if (strstr(type_name, "LinearLayout") || strstr(type_name, "RadioGroup") ||
        strstr(type_name, "TextInputLayout")) return aview_create(AVIEW_LINEAR_LAYOUT);
    if (strstr(type_name, "FrameLayout"))    return aview_create(AVIEW_FRAME_LAYOUT);
    if (strstr(type_name, "ScrollView"))     return aview_create(AVIEW_SCROLL_VIEW);
    if (strstr(type_name, "RadioButton"))    return aview_create(AVIEW_RADIO_BUTTON);
    if (strstr(type_name, "CheckBox"))       return aview_create(AVIEW_CHECK_BOX);
    if (strstr(type_name, "Switch") || strstr(type_name, "ToggleButton")) return aview_create(AVIEW_SWITCH);
    if (strstr(type_name, "EditText") || strstr(type_name, "AutoCompleteTextView")) return aview_create(AVIEW_EDIT_TEXT);
    if (strstr(type_name, "Button"))         return aview_create(AVIEW_BUTTON);
    if (strstr(type_name, "TextView"))       return aview_create(AVIEW_TEXT_VIEW);
    if (strstr(type_name, "ImageView"))      return aview_create(AVIEW_IMAGE_VIEW);
    if (strstr(type_name, "ProgressBar"))    return aview_create(AVIEW_PROGRESS_BAR);
    if (strstr(type_name, "Space"))          return aview_create(AVIEW_SPACE);
    if (strstr(type_name, "SurfaceView") || strstr(type_name, "TextureView") ||
        strstr(type_name, "RendererView"))   return aview_create(AVIEW_SURFACE_VIEW);
    if (strstr(type_name, "WebView"))        return aview_create(AVIEW_WEB_VIEW);
    return aview_create(AVIEW_BASE);
}

void aview_free(android_view_t *v) {
    if (!v) return;
    if (v->surface_canvas_ctx) {
        acanvas_destroy(v->surface_canvas_ctx);
        v->surface_canvas_ctx = NULL;
    }
    if (v->surface_initialized) {
        canvas_destroy(&v->surface_buf);
        v->surface_initialized = 0;
    }
    free(v);
}

void aview_add_child(android_view_t *parent, android_view_t *child) {
    if (!parent || !child || parent == child) return;
    if (parent->child_count >= ANDROID_MAX_VIEW_CHILDREN) return;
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
        const char *scan = p;
        const char *last_space = NULL;
        int cols = 0;
        while (*scan && *scan != '\n' && cols < max_chars) {
            const char *cur = scan;
            uint32_t cp = 0;
            (void)font8x16_next_glyph(&scan, &cp);
            if (cp == ' ') last_space = cur;
            cols++;
        }
        const char *next_p = scan;
        if (*scan == '\n') {
            next_p = scan + 1;
        } else if (*scan != '\0' && last_space != NULL && last_space > p) {
            next_p = last_space + 1;
        }
        lines++;
        p = next_p;
    }
    return lines > 0 ? lines : 1;
}

static int view_contains_surface(const android_view_t *v) {
    if (!v) return 0;
    if (v->kind == AVIEW_SURFACE_VIEW) return 1;
    for (size_t i = 0; i < v->child_count; i++) {
        if (view_contains_surface(v->children[i])) return 1;
    }
    return 0;
}

static void view_padding_px(const android_view_t *v, int ui_scale,
                            int *pl, int *pt, int *pr, int *pb) {
    int s = ui_scale > 0 ? ui_scale : 1;
    if (v->has_custom_padding) {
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
    if ((v->kind == AVIEW_FRAME_LAYOUT || v->kind == AVIEW_LINEAR_LAYOUT ||
         v->kind == AVIEW_RELATIVE_LAYOUT) && view_contains_surface(v)) {
        *pl = 0; *pt = 0; *pr = 0; *pb = 0;
        return;
    }
    if (v->kind == AVIEW_LINEAR_LAYOUT || v->kind == AVIEW_FRAME_LAYOUT ||
        v->kind == AVIEW_RELATIVE_LAYOUT || v->kind == AVIEW_TABLE_LAYOUT ||
        v->kind == AVIEW_GRID_LAYOUT) {
        int def = (v->parent == NULL) ? (16 * s) : (4 * s);
        *pl = def; *pt = def; *pr = def; *pb = def;
    } else if (v->kind == AVIEW_TABLE_ROW) {
        *pl = 2 * s; *pt = 2 * s; *pr = 2 * s; *pb = 2 * s;
    } else if (v->kind == AVIEW_TEXT_VIEW || v->kind == AVIEW_WEB_VIEW) {
        *pl = 8 * s; *pt = 6 * s; *pr = 8 * s; *pb = 6 * s;
    } else if (v->kind == AVIEW_BUTTON) {
        *pl = 16 * s; *pt = 10 * s; *pr = 16 * s; *pb = 10 * s;
    } else if (v->kind == AVIEW_RADIO_BUTTON || v->kind == AVIEW_CHECK_BOX ||
               v->kind == AVIEW_SWITCH) {
        *pl = 12 * s; *pt = 10 * s; *pr = 12 * s; *pb = 10 * s;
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
        case AVIEW_RADIO_BUTTON:
        case AVIEW_CHECK_BOX:
        case AVIEW_SWITCH: {
            int fscale = view_font_scale(v, s);
            int th = FONT8X16_HEIGHT * fscale;
            v->measured_w = avail_w;
            v->measured_h = th + pt + pb;
            if (v->measured_h < 48 * s) v->measured_h = 48 * s;
            break;
        }
        case AVIEW_IMAGE_VIEW: {
            v->measured_w = avail_w;
            if (v->image_bitmap && abitmap_get_width(v->image_bitmap) > 0 &&
                abitmap_get_height(v->image_bitmap) > 0) {
                int bw = abitmap_get_width(v->image_bitmap);
                int bh = abitmap_get_height(v->image_bitmap);
                int mh = (bw > avail_w && avail_w > 0) ? ((bh * avail_w) / bw) : bh;
                if (avail_h > 0 && mh > avail_h) mh = avail_h;
                v->measured_h = mh > 0 ? mh : (48 * s);
            } else {
                v->measured_h = 48 * s;
            }
            break;
        }
        case AVIEW_PROGRESS_BAR: {
            v->measured_w = avail_w;
            v->measured_h = 20 * s;
            break;
        }
        case AVIEW_SPACE: {
            v->measured_w = avail_w;
            v->measured_h = 12 * s;
            break;
        }
        case AVIEW_SURFACE_VIEW: {
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                aview_measure(ch, inner_w, avail_h - pt - pb, s);
            }
            v->measured_w = avail_w;
            v->measured_h = avail_h > 0 ? avail_h : (200 * s);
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
            if ((v->parent == NULL || view_contains_surface(v) || max_h == 0) &&
                avail_h > 0 && v->measured_h < avail_h) {
                v->measured_h = avail_h;
            }
            break;
        }
        case AVIEW_GRID_LAYOUT: {
            int gap = 8 * s;
            int vis_cnt = 0;
            for (size_t i = 0; i < v->child_count; i++) {
                if (v->children[i] && v->children[i]->visibility != AVIEW_GONE) vis_cnt++;
            }
            int cols = (vis_cnt <= 0) ? 1 : (vis_cnt < 4 ? vis_cnt : 4);
            int cell_w = (inner_w - gap * (cols - 1)) / cols;
            if (cell_w < 32 * s) cell_w = 32 * s;
            int total_h = pt + pb;
            int col = 0, row_h = 0, row_idx = 0;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                aview_measure(ch, cell_w, avail_h, s);
                if (ch->measured_h > row_h) row_h = ch->measured_h;
                col++;
                if (col >= cols) {
                    if (row_idx > 0) total_h += gap;
                    total_h += row_h;
                    col = 0; row_h = 0; row_idx++;
                }
            }
            if (col > 0) {
                if (row_idx > 0) total_h += gap;
                total_h += row_h;
            }
            v->content_h = total_h;
            v->measured_w = avail_w;
            v->measured_h = total_h;
            if (v->parent == NULL && v->measured_h < avail_h) v->measured_h = avail_h;
            break;
        }
        case AVIEW_TABLE_ROW:
        case AVIEW_TABLE_LAYOUT:
        case AVIEW_RELATIVE_LAYOUT:
        case AVIEW_LINEAR_LAYOUT: {
            int is_horiz = (v->kind == AVIEW_TABLE_ROW) ||
                           (v->kind == AVIEW_LINEAR_LAYOUT && v->orientation == AORIENT_HORIZONTAL);
            int gap = (v->kind == AVIEW_TABLE_ROW || v->kind == AVIEW_TABLE_LAYOUT) ? (6 * s) : (10 * s);
            if (is_horiz) {
                int vis_cnt = 0;
                float weight_sum = 0.0f;
                for (size_t i = 0; i < v->child_count; i++) {
                    android_view_t *ch = v->children[i];
                    if (ch && ch->visibility != AVIEW_GONE) {
                        vis_cnt++;
                        weight_sum += (ch->layout_weight > 0.0f) ? ch->layout_weight : 1.0f;
                    }
                }
                int avail_cells_w = inner_w - (vis_cnt > 1 ? gap * (vis_cnt - 1) : 0);
                if (avail_cells_w < 32 * s) avail_cells_w = 32 * s;
                int max_h = 0;
                for (size_t i = 0; i < v->child_count; i++) {
                    android_view_t *ch = v->children[i];
                    if (!ch || ch->visibility == AVIEW_GONE) continue;
                    float w = (ch->layout_weight > 0.0f) ? ch->layout_weight : 1.0f;
                    int cell_w = (weight_sum > 0.0f) ? (int)((float)avail_cells_w * (w / weight_sum)) : avail_cells_w;
                    if (cell_w < 24 * s) cell_w = 24 * s;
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
                if ((v->parent == NULL || view_contains_surface(v)) &&
                    avail_h > 0 && v->measured_h < avail_h) {
                    v->measured_h = avail_h;
                }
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

    if (v->kind == AVIEW_SURFACE_VIEW && w > 0 && h > 0) {
        (void)asurface_ensure_buffer(v, w, h);
    }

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
    } else if (v->kind == AVIEW_FRAME_LAYOUT || v->kind == AVIEW_SURFACE_VIEW) {
        for (size_t i = 0; i < v->child_count; i++) {
            android_view_t *ch = v->children[i];
            if (!ch || ch->visibility == AVIEW_GONE) continue;
            int is_fill_child = (ch->kind == AVIEW_SURFACE_VIEW ||
                                 ch->kind == AVIEW_FRAME_LAYOUT ||
                                 ch->kind == AVIEW_LINEAR_LAYOUT ||
                                 ch->kind == AVIEW_RELATIVE_LAYOUT ||
                                 ch->kind == AVIEW_SCROLL_VIEW);
            int ch_h = is_fill_child
                ? inner_h
                : ((ch->measured_h > 0 && ch->measured_h < inner_h) ? ch->measured_h : inner_h);
            aview_layout(ch, inner_x, inner_y, inner_w, ch_h, s);
        }
    } else if (v->kind == AVIEW_GRID_LAYOUT) {
        int gap = 8 * s;
        int vis_cnt = 0;
        for (size_t i = 0; i < v->child_count; i++) {
            if (v->children[i] && v->children[i]->visibility != AVIEW_GONE) vis_cnt++;
        }
        int cols = (vis_cnt <= 0) ? 1 : (vis_cnt < 4 ? vis_cnt : 4);
        int cell_w = (inner_w - gap * (cols - 1)) / cols;
        if (cell_w < 24 * s) cell_w = 24 * s;
        int col = 0, cy = inner_y, row_h = 0;
        for (size_t i = 0; i < v->child_count; i++) {
            android_view_t *ch = v->children[i];
            if (!ch || ch->visibility == AVIEW_GONE) continue;
            int cx = inner_x + col * (cell_w + gap);
            aview_layout(ch, cx, cy, cell_w, ch->measured_h, s);
            if (ch->measured_h > row_h) row_h = ch->measured_h;
            col++;
            if (col >= cols) {
                cy += row_h + gap;
                col = 0;
                row_h = 0;
            }
        }
    } else if (v->kind == AVIEW_LINEAR_LAYOUT || v->kind == AVIEW_RELATIVE_LAYOUT ||
               v->kind == AVIEW_TABLE_LAYOUT || v->kind == AVIEW_TABLE_ROW) {
        int is_horiz = (v->kind == AVIEW_TABLE_ROW) ||
                       (v->kind == AVIEW_LINEAR_LAYOUT && v->orientation == AORIENT_HORIZONTAL);
        int gap = (v->kind == AVIEW_TABLE_ROW || v->kind == AVIEW_TABLE_LAYOUT) ? (6 * s) : (10 * s);
        if (is_horiz) {
            int vis_cnt = 0;
            float weight_sum = 0.0f;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (ch && ch->visibility != AVIEW_GONE) {
                    vis_cnt++;
                    weight_sum += (ch->layout_weight > 0.0f) ? ch->layout_weight : 1.0f;
                }
            }
            int avail_cells_w = inner_w - (vis_cnt > 1 ? gap * (vis_cnt - 1) : 0);
            if (avail_cells_w < 24 * s) avail_cells_w = 24 * s;
            int cx = inner_x;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                float wt = (ch->layout_weight > 0.0f) ? ch->layout_weight : 1.0f;
                int cell_w = (weight_sum > 0.0f) ? (int)((float)avail_cells_w * (wt / weight_sum)) : avail_cells_w;
                if (cell_w < 24 * s) cell_w = 24 * s;
                aview_layout(ch, cx, inner_y, cell_w, ch->measured_h, s);
                cx += cell_w + gap;
            }
        } else {
            int max_scroll = v->content_h - h;
            if (max_scroll < 0) max_scroll = 0;
            if (v->scroll_y < 0) v->scroll_y = 0;
            if (v->scroll_y > max_scroll) v->scroll_y = max_scroll;
            int extra_h = (inner_h > v->content_h - pt - pb) ? (inner_h - (v->content_h - pt - pb)) : 0;
            float weight_sum = 0.0f;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (ch && ch->visibility != AVIEW_GONE && ch->layout_weight > 0.0f) {
                    weight_sum += ch->layout_weight;
                }
            }
            int cy = inner_y - v->scroll_y;
            int vis_idx = 0;
            for (size_t i = 0; i < v->child_count; i++) {
                android_view_t *ch = v->children[i];
                if (!ch || ch->visibility == AVIEW_GONE) continue;
                if (vis_idx > 0) cy += gap;
                int ch_h = ch->measured_h;
                if (extra_h > 0 && weight_sum > 0.0f && ch->layout_weight > 0.0f) {
                    ch_h += (int)((float)extra_h * (ch->layout_weight / weight_sum));
                }
                aview_layout(ch, inner_x, cy, inner_w, ch_h, s);
                cy += ch_h;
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
 * View Tree Rendering (Styled to BB10.3 Flat KvTheme)
 * ========================================================================= */

void aview_render_tree(canvas_t *c, const android_view_t *v, int ui_scale, unsigned int frame) {
    if (!c || !v || v->visibility != AVIEW_VISIBLE) return;
    int s = ui_scale > 0 ? ui_scale : 1;
    int pl, pt, pr, pb;
    view_padding_px(v, s, &pl, &pt, &pr, &pb);

    if (v->has_bg_color) {
        if (v->kind == AVIEW_BUTTON || v->kind == AVIEW_EDIT_TEXT) {
            canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 2 * s, v->bg_color);
        } else {
            canvas_fill_rect(c, v->x, v->y, v->w, v->h, v->bg_color);
        }
    }

    switch (v->kind) {
        case AVIEW_TEXT_VIEW:
        case AVIEW_WEB_VIEW: {
            if (!v->has_bg_color && v->kind == AVIEW_WEB_VIEW) {
                canvas_fill_rect(c, v->x, v->y, v->w, v->h, 0xFF0E0E0Eu);
                canvas_stroke_rect(c, v->x, v->y, v->w, v->h, s, BB10_DIVIDER);
            }
            uint32_t col = v->has_text_color ? v->text_color : BB10_TEXT;
            int fscale = view_font_scale(v, s);
            const char *txt = v->text[0] ? v->text : "";
            canvas_draw_text_wrapped(c, v->x + pl, v->y + pt,
                                     v->w - pl - pr, v->h - pt - pb,
                                     txt, fscale, 4 * s, col);
            break;
        }
        case AVIEW_BUTTON: {
            uint32_t bg = v->has_bg_color ? v->bg_color : BB10_PRIMARY;
            if (v->pressed) bg = BB10_PRIMARY_DARK;
            canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 2 * s, bg);
            if (v->pressed) {
                canvas_stroke_rect(c, v->x, v->y, v->w, v->h, 2 * s, BB10_HIGHLIGHT);
            }
            uint32_t fg = v->has_text_color ? v->text_color : BB10_TEXT_WHITE;
            int fscale = view_font_scale(v, s);
            const char *lbl = v->text[0] ? v->text : "BUTTON";
            int tw = 0, th = 0;
            canvas_measure_text(lbl, fscale, &tw, &th);
            int tx = v->x + (v->w - tw) / 2;
            int ty = v->y + (v->h - th) / 2;
            if (tx < v->x + pl) tx = v->x + pl;
            canvas_clip_push(c, v->x + 4 * s, v->y, v->w - 8 * s, v->h);
            canvas_draw_text_bold(c, tx, ty, lbl, fscale, fg);
            canvas_clip_pop(c);
            break;
        }
        case AVIEW_EDIT_TEXT: {
            uint32_t bg = v->has_bg_color ? v->bg_color :
                          (v->focused ? BB10_FOCUS_BG : 0xFF141414u);
            canvas_fill_rect(c, v->x, v->y, v->w, v->h, bg);
            uint32_t border = v->focused ? BB10_HIGHLIGHT : BB10_DIVIDER;
            canvas_stroke_rect(c, v->x, v->y, v->w, v->h, v->focused ? 2 * s : s, border);
            canvas_fill_rect(c, v->x, v->y + v->h - 2 * s, v->w, 2 * s,
                             v->focused ? BB10_PRIMARY : BB10_DIVIDER);

            int fscale = view_font_scale(v, s);
            int th = FONT8X16_HEIGHT * fscale;
            int tx = v->x + pl;
            int ty = v->y + (v->h - th) / 2;

            canvas_clip_push(c, v->x + pl, v->y + 2 * s, v->w - pl - pr, v->h - 4 * s);
            if (v->text[0]) {
                uint32_t fg = v->has_text_color ? v->text_color : BB10_TEXT;
                int tw = 0, mh = 0;
                canvas_measure_text(v->text, fscale, &tw, &mh);
                int avail = v->w - pl - pr - 8 * s;
                int draw_x = tx;
                if (tw > avail) draw_x = tx - (tw - avail);
                canvas_draw_text(c, draw_x, ty, v->text, fscale, fg);
                if (v->focused && ((frame / 25u) % 2u == 0u)) {
                    canvas_fill_rect(c, draw_x + tw + 2 * s, ty + 2 * s, 3 * s, th - 4 * s, BB10_HIGHLIGHT);
                }
            } else {
                const char *hint = v->hint[0] ? v->hint : "Type on Passport keyboard...";
                canvas_draw_text(c, tx, ty, hint, fscale, BB10_TERTIARY);
                if (v->focused && ((frame / 25u) % 2u == 0u)) {
                    canvas_fill_rect(c, tx, ty + 2 * s, 3 * s, th - 4 * s, BB10_HIGHLIGHT);
                }
            }
            canvas_clip_pop(c);
            break;
        }
        case AVIEW_RADIO_BUTTON:
        case AVIEW_CHECK_BOX:
        case AVIEW_SWITCH: {
            uint32_t bg = v->pressed ? BB10_FOCUS_BG :
                          (v->has_bg_color ? v->bg_color : (v->checked ? 0xFF0A2430u : 0xFF161616u));
            canvas_fill_round_rect(c, v->x, v->y, v->w, v->h, 4 * s, bg);
            canvas_stroke_rect(c, v->x, v->y, v->w, v->h, s, v->checked ? BB10_PRIMARY : BB10_DIVIDER);
            int cy = v->y + v->h / 2;
            int text_x = v->x + pl;
            if (v->kind == AVIEW_RADIO_BUTTON) {
                int r = 10 * s;
                int cx = v->x + pl + r;
                canvas_stroke_circle(c, cx, cy, r, 2 * s, v->checked ? BB10_PRIMARY : BB10_MUTED);
                if (v->checked) {
                    canvas_fill_circle(c, cx, cy, 5 * s, BB10_PRIMARY);
                }
                text_x = cx + r + 10 * s;
            } else if (v->kind == AVIEW_CHECK_BOX) {
                int sz = 20 * s;
                int bx = v->x + pl;
                int by = cy - sz / 2;
                if (v->checked) {
                    canvas_fill_round_rect(c, bx, by, sz, sz, 2 * s, BB10_PRIMARY);
                    canvas_draw_text_bold(c, bx + 4 * s, by + 2 * s, "X", s, BB10_TEXT_WHITE);
                } else {
                    canvas_stroke_rect(c, bx, by, sz, sz, 2 * s, BB10_MUTED);
                }
                text_x = bx + sz + 10 * s;
            } else {
                int pw = 40 * s, ph = 20 * s;
                int bx = v->x + pl;
                int by = cy - ph / 2;
                canvas_fill_round_rect(c, bx, by, pw, ph, ph / 2, v->checked ? BB10_PRIMARY : BB10_SURFACE);
                int kx = v->checked ? (bx + pw - ph / 2) : (bx + ph / 2);
                canvas_fill_circle(c, kx, cy, ph / 2 - 2 * s, BB10_TEXT_WHITE);
                text_x = bx + pw + 10 * s;
            }
            uint32_t fg = v->has_text_color ? v->text_color :
                          (v->checked ? BB10_TEXT_WHITE : BB10_TEXT);
            int fscale = view_font_scale(v, s);
            int th = FONT8X16_HEIGHT * fscale;
            const char *lbl = v->text[0] ? v->text : (v->kind == AVIEW_RADIO_BUTTON ? "Option" : "Toggle");
            canvas_clip_push(c, text_x, v->y, v->x + v->w - text_x - 4 * s, v->h);
            canvas_draw_text(c, text_x, v->y + (v->h - th) / 2, lbl, fscale, fg);
            canvas_clip_pop(c);
            break;
        }
        case AVIEW_IMAGE_VIEW: {
            const canvas_t *bmp_c = v->image_bitmap ? abitmap_get_canvas(v->image_bitmap) : NULL;
            if (bmp_c && bmp_c->width > 0 && bmp_c->height > 0) {
                canvas_clip_push(c, v->x, v->y, v->w, v->h);
                canvas_blit(c, bmp_c, 0, 0, bmp_c->width, bmp_c->height,
                            v->x, v->y, v->w, v->h, 255);
                canvas_clip_pop(c);
            } else if (v->has_bg_color) {
                canvas_stroke_rect(c, v->x, v->y, v->w, v->h, s, BB10_DIVIDER);
            }
            break;
        }
        case AVIEW_PROGRESS_BAR: {
            int bh = 6 * s;
            int by = v->y + (v->h - bh) / 2;
            canvas_fill_round_rect(c, v->x, by, v->w, bh, 3 * s, BB10_SURFACE);
            int seg_w = v->w / 3;
            int sx = v->x + (int)((frame * 4u) % (unsigned int)(v->w > 0 ? v->w : 1));
            if (sx + seg_w > v->x + v->w) seg_w = v->x + v->w - sx;
            if (seg_w > 0) {
                canvas_fill_round_rect(c, sx, by, seg_w, bh, 3 * s, BB10_PRIMARY);
            }
            break;
        }
        case AVIEW_SPACE: {
            break;
        }
        case AVIEW_SURFACE_VIEW: {
            canvas_clip_push(c, v->x, v->y, v->w, v->h);
            if (v->surface_has_content && v->surface_initialized && v->surface_buf.pixels) {
                canvas_blit(c, &v->surface_buf, 0, 0, v->surface_buf.width, v->surface_buf.height,
                            v->x, v->y, v->w, v->h, 255);
            } else if (v->surface_draw_fn) {
                v->surface_draw_fn(c, v, v->surface_ud);
            }
            for (size_t i = 0; i < v->child_count; i++) {
                aview_render_tree(c, v->children[i], s, frame);
            }
            canvas_clip_pop(c);
            break;
        }
        case AVIEW_SCROLL_VIEW:
        case AVIEW_LINEAR_LAYOUT:
        case AVIEW_RELATIVE_LAYOUT:
        case AVIEW_TABLE_LAYOUT:
        case AVIEW_TABLE_ROW:
        case AVIEW_GRID_LAYOUT:
        case AVIEW_FRAME_LAYOUT:
        case AVIEW_BASE:
        default: {
            canvas_clip_push(c, v->x, v->y, v->w, v->h);
            if (v->surface_has_content && v->surface_initialized && v->surface_buf.pixels) {
                canvas_blit(c, &v->surface_buf, 0, 0, v->surface_buf.width, v->surface_buf.height,
                            v->x, v->y, v->w, v->h, 255);
            }
            for (size_t i = 0; i < v->child_count; i++) {
                aview_render_tree(c, v->children[i], s, frame);
            }
            if ((v->kind == AVIEW_SCROLL_VIEW || v->kind == AVIEW_LINEAR_LAYOUT ||
                 v->kind == AVIEW_RELATIVE_LAYOUT || v->kind == AVIEW_TABLE_LAYOUT) &&
                v->content_h > v->h && v->h > 20 * s) {
                int bar_h = (v->h * v->h) / v->content_h;
                if (bar_h < 24 * s) bar_h = 24 * s;
                int max_scroll = v->content_h - v->h;
                int bar_y = v->y + (max_scroll > 0 ? (v->scroll_y * (v->h - bar_h)) / max_scroll : 0);
                canvas_fill_rect(c, v->x + v->w - 4 * s, bar_y, 3 * s, bar_h, 0xAA0092CCu);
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

static int view_is_interactive_or_drawn(const android_view_t *v) {
    if (!v) return 0;
    if (v->click_listener_obj || v->touch_listener_obj || v->native_on_click ||
        v->on_click_method[0]) {
        return 1;
    }
    if (v->kind == AVIEW_BUTTON || v->kind == AVIEW_EDIT_TEXT ||
        v->kind == AVIEW_CHECK_BOX || v->kind == AVIEW_RADIO_BUTTON ||
        v->kind == AVIEW_SWITCH) {
        return 1;
    }
    if (v->kind == AVIEW_SURFACE_VIEW && (v->surface_has_content || v->surface_callback_count > 0)) {
        return 1;
    }
    return 0;
}

android_view_t *aview_hit_test(android_view_t *v, int px, int py) {
    if (!v || v->visibility != AVIEW_VISIBLE) return NULL;
    if (!rect_contains(v->x, v->y, v->w, v->h, px, py)) return NULL;

    android_view_t *fallback = NULL;
    for (size_t i = v->child_count; i > 0; i--) {
        android_view_t *hit = aview_hit_test(v->children[i - 1], px, py);
        if (hit) {
            if (v->kind != AVIEW_FRAME_LAYOUT || view_is_interactive_or_drawn(hit)) {
                return hit;
            }
            if (!fallback) fallback = hit;
        }
    }
    return fallback ? fallback : v;
}

android_view_t *aview_find_scroll_ancestor(android_view_t *v) {
    while (v) {
        if ((v->kind == AVIEW_SCROLL_VIEW || v->kind == AVIEW_LINEAR_LAYOUT ||
             v->kind == AVIEW_RELATIVE_LAYOUT || v->kind == AVIEW_TABLE_LAYOUT) &&
            v->content_h > v->h) {
            return v;
        }
        v = v->parent;
    }
    return NULL;
}

int aview_handle_key(android_view_t *focused, int flags, int sym) {
    if (!focused || focused->kind != AVIEW_EDIT_TEXT) return 0;
    if (!(flags & ANDROID_KEY_FLAG_DOWN)) return 1;

    size_t len = strlen(focused->text);

    if (sym == 0x08 || sym == 0x7F || sym == 0xF008 || sym == 0xFF08) {
        if (len > 0) {
            focused->text[len - 1] = '\0';
        }
        return 1;
    }

    if (sym == '\r' || sym == '\n' || sym == 0xF00D || sym == 0xFF0D) {
        if (len + 1 < sizeof(focused->text)) {
            if (focused->native_on_click || focused->click_listener_obj) {
                return 2;
            }
            focused->text[len] = '\n';
            focused->text[len + 1] = '\0';
        }
        return 1;
    }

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
 * BB10 Cascades Shell Geometry Constants (Deterministic for 720p & 1440p)
 * ========================================================================= */

static int title_bar_h(const android_runtime_t *rt) {
    return 54 * rt->ui_scale;
}

static int action_bar_h(const android_runtime_t *rt) {
    return 64 * rt->ui_scale;
}

static int floating_btn_h(const android_runtime_t *rt) {
    return 58 * rt->ui_scale;
}

static int section_hdr_h(const android_runtime_t *rt) {
    return 34 * rt->ui_scale;
}

static int app_row_h(const android_runtime_t *rt) {
    return 84 * rt->ui_scale;
}

static int left_drawer_w(const android_runtime_t *rt) {
    return 256 * rt->ui_scale; /* 35.6% of 720*s */
}

static int right_drawer_w(const android_runtime_t *rt) {
    return 274 * rt->ui_scale; /* 38.1% of 720*s */
}

static int sig_btn_cx(const android_runtime_t *rt) {
    return rt->width / 2;
}

static int sig_btn_cy(const android_runtime_t *rt) {
    return rt->height - action_bar_h(rt) + 18 * rt->ui_scale;
}

static int sig_btn_outer_r(const android_runtime_t *rt) {
    return 40 * rt->ui_scale;
}

int aui_is_borderless_activity(const android_runtime_t *rt) {
    if (!rt || !rt->standalone_app_mode || rt->screen_mode != ASCREEN_ACTIVITY) return 0;
    if (rt->activity_count == 0) return 1;
    return !rt->activities[rt->activity_count - 1u].compat.is_compat_inspector;
}

static int aui_should_hide_chrome(const android_runtime_t *rt) {
    if (!aui_is_borderless_activity(rt)) return 0;
    if (rt->activity_count == 0) return 0;
    return rt->activities[rt->activity_count - 1u].root_view != NULL;
}

void aui_activity_viewport(const android_runtime_t *rt, canvas_rect_t *out) {
    if (!rt || !out) return;
    if (aui_is_borderless_activity(rt)) {
        out->x = 0;
        out->y = 0;
        out->w = rt->width;
        out->h = rt->height;
        return;
    }
    int s = rt->ui_scale;
    int top = title_bar_h(rt) + s;
    /* Reserve 78*s at bottom so controls stay clear of ActionBar & elevated Signature circle */
    int bot = rt->height - 78 * s;
    out->x = 0;
    out->y = top;
    out->w = rt->width;
    out->h = bot > top ? (bot - top) : 0;
}

/* Count installed vs downloaded packages */
static void count_package_groups(const android_runtime_t *rt,
                                 size_t *out_installed,
                                 size_t *out_downloads) {
    size_t inst = 0, dl = 0;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (rt->packages[i].from_downloads) dl++;
        else inst++;
    }
    if (out_installed) *out_installed = inst;
    if (out_downloads) *out_downloads = dl;
}

int aui_launcher_card_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out) {
    if (!rt || !out || idx >= rt->package_count) return -1;
    int s = rt->ui_scale;
    int sec_h = section_hdr_h(rt);
    int row_h = app_row_h(rt);
    int y = title_bar_h(rt) + 10 * s - rt->launcher_scroll_y;

    /* Section 1: INSTALLED ANDROID APPS */
    y += sec_h;
    size_t inst_cnt = 0;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (!rt->packages[i].from_downloads) {
            if (i == idx) {
                out->x = 0;
                out->y = y;
                out->w = rt->width;
                out->h = row_h;
                return 0;
            }
            y += row_h;
            inst_cnt++;
        }
    }
    if (inst_cnt == 0) {
        y += 64 * s; /* empty state helper row */
    }

    /* Gap + Section 2: DOWNLOADED APKS (/shared/downloads) */
    y += 12 * s + sec_h;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (rt->packages[i].from_downloads) {
            if (i == idx) {
                out->x = 0;
                out->y = y;
                out->w = rt->width;
                out->h = row_h;
                return 0;
            }
            y += row_h;
        }
    }
    return -1;
}

int aui_launcher_max_scroll(const android_runtime_t *rt) {
    if (!rt) return 0;
    int s = rt->ui_scale;
    size_t inst_cnt = 0, dl_cnt = 0;
    count_package_groups(rt, &inst_cnt, &dl_cnt);
    int content_h = 10 * s + section_hdr_h(rt) +
                    (inst_cnt > 0 ? (int)inst_cnt * app_row_h(rt) : 64 * s) +
                    12 * s + section_hdr_h(rt) +
                    (dl_cnt > 0 ? (int)dl_cnt * app_row_h(rt) : 64 * s) +
                    84 * s; /* bottom safe padding for overlaid ActionBar */
    int vis_h = rt->height - title_bar_h(rt);
    int max_sc = content_h - vis_h;
    return max_sc > 0 ? max_sc : 0;
}

int aui_launcher_hit_card(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    int top_limit = title_bar_h(rt);
    if (y < top_limit || y >= rt->height) return -1;
    if (aui_actionbar_hit(rt, x, y) >= 0) return -1;
    for (size_t i = 0; i < rt->package_count; i++) {
        canvas_rect_t r;
        if (aui_launcher_card_rect(rt, i, &r) == 0 &&
            rect_contains(r.x, r.y, r.w, r.h, x, y)) {
            return (int)i;
        }
    }
    return -1;
}

static void row_pin_pill_rect(const android_runtime_t *rt, const canvas_rect_t *row, canvas_rect_t *out) {
    int s = rt->ui_scale;
    int pill_w = 88 * s;
    int pill_h = 32 * s;
    int pill_x = rt->width - pill_w - 16 * s;
    int pin_w = 56 * s;
    int pin_x = pill_x - pin_w - 8 * s;
    int pin_y = row->y + (row->h - pill_h) / 2;
    out->x = pin_x;
    out->y = pin_y;
    out->w = pin_w;
    out->h = pill_h;
}

int aui_launcher_pin_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out) {
    if (!rt || !out || idx >= rt->package_count) return -1;
    if (rt->packages[idx].from_downloads) return -1;
    canvas_rect_t row;
    if (aui_launcher_card_rect(rt, idx, &row) != 0) return -1;
    row_pin_pill_rect(rt, &row, out);
    return 0;
}

int aui_launcher_hit_pin(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    if (y < title_bar_h(rt) || y >= rt->height) return -1;
    if (aui_actionbar_hit(rt, x, y) >= 0) return -1;
    for (size_t i = 0; i < rt->package_count; i++) {
        canvas_rect_t pr;
        if (aui_launcher_pin_rect(rt, i, &pr) == 0 &&
            rect_contains(pr.x, pr.y, pr.w, pr.h, x, y)) {
            return (int)i;
        }
    }
    return -1;
}

int aui_downloads_row_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out) {
    if (!rt || !out || idx >= rt->package_count) return -1;
    int s = rt->ui_scale;
    int sec_h = section_hdr_h(rt);
    int row_h = app_row_h(rt);
    int y = title_bar_h(rt) + 10 * s - rt->downloads_scroll_y;

    /* Section 1: DOWNLOADED APKS (/shared/downloads) */
    y += sec_h;
    size_t dl_cnt = 0;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (rt->packages[i].from_downloads) {
            if (i == idx) {
                out->x = 0;
                out->y = y;
                out->w = rt->width;
                out->h = row_h;
                return 0;
            }
            y += row_h;
            dl_cnt++;
        }
    }
    if (dl_cnt == 0) {
        y += 68 * s;
    }

    /* Section 2: BUNDLED / INSTALLED APKS */
    y += 12 * s + sec_h;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (!rt->packages[i].from_downloads) {
            if (i == idx) {
                out->x = 0;
                out->y = y;
                out->w = rt->width;
                out->h = row_h;
                return 0;
            }
            y += row_h;
        }
    }
    return -1;
}

int aui_downloads_max_scroll(const android_runtime_t *rt) {
    if (!rt) return 0;
    int s = rt->ui_scale;
    size_t inst_cnt = 0, dl_cnt = 0;
    count_package_groups(rt, &inst_cnt, &dl_cnt);
    int content_h = 10 * s + section_hdr_h(rt) +
                    (dl_cnt > 0 ? (int)dl_cnt * app_row_h(rt) : 68 * s) +
                    12 * s + section_hdr_h(rt) +
                    (inst_cnt > 0 ? (int)inst_cnt * app_row_h(rt) : 64 * s) +
                    84 * s;
    int vis_h = rt->height - title_bar_h(rt);
    int max_sc = content_h - vis_h;
    return max_sc > 0 ? max_sc : 0;
}

int aui_downloads_hit_row(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    if (y < title_bar_h(rt) || y >= rt->height) return -1;
    if (aui_actionbar_hit(rt, x, y) >= 0) return -1;
    for (size_t i = 0; i < rt->package_count; i++) {
        canvas_rect_t r;
        if (aui_downloads_row_rect(rt, i, &r) == 0 &&
            rect_contains(r.x, r.y, r.w, r.h, x, y)) {
            return (int)i;
        }
    }
    return -1;
}

int aui_downloads_pin_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out) {
    if (!rt || !out || idx >= rt->package_count) return -1;
    if (rt->packages[idx].from_downloads) return -1;
    canvas_rect_t row;
    if (aui_downloads_row_rect(rt, idx, &row) != 0) return -1;
    row_pin_pill_rect(rt, &row, out);
    return 0;
}

int aui_downloads_hit_pin(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    if (y < title_bar_h(rt) || y >= rt->height) return -1;
    if (aui_actionbar_hit(rt, x, y) >= 0) return -1;
    for (size_t i = 0; i < rt->package_count; i++) {
        canvas_rect_t pr;
        if (aui_downloads_pin_rect(rt, i, &pr) == 0 &&
            rect_contains(pr.x, pr.y, pr.w, pr.h, x, y)) {
            return (int)i;
        }
    }
    return -1;
}

int aui_compat_max_scroll(const android_runtime_t *rt) {
    if (!rt) return 0;
    int s = rt->ui_scale;
    int total_h = 760 * s;
    int vis_h = rt->height - title_bar_h(rt);
    int max_sc = total_h - vis_h;
    return max_sc > 0 ? max_sc : 0;
}

int aui_diag_max_scroll(const android_runtime_t *rt) {
    if (!rt) return 0;
    int s = rt->ui_scale;
    int total_h = 340 * s + (int)rt->log_count * 22 * s + 100 * s;
    int vis_h = rt->height - title_bar_h(rt);
    int max_sc = total_h - vis_h;
    return max_sc > 0 ? max_sc : 0;
}

int aui_actionbar_hit(const android_runtime_t *rt, int x, int y) {
    if (!rt) return ABAR_NONE;
    if (aui_should_hide_chrome(rt)) return ABAR_NONE;
    int s = rt->ui_scale;

    if (rt->actionbar_hidden) {
        int fh = floating_btn_h(rt);
        int fy = rt->height - fh;
        if (rect_contains(0, fy, 136 * s, fh, x, y)) {
            return ABAR_FLOATING_BACK;
        }
        return ABAR_NONE;
    }

    /* Check elevated circular Signature button first (protrudes above ActionBar top!) */
    int cx = sig_btn_cx(rt);
    int cy = sig_btn_cy(rt);
    int r = sig_btn_outer_r(rt) + 2 * s;
    int dx = x - cx;
    int dy = y - cy;
    if (dx * dx + dy * dy <= r * r) {
        return ABAR_SIGNATURE;
    }

    int bh = action_bar_h(rt);
    int by = rt->height - bh;
    if (y < by || y >= rt->height) return ABAR_NONE;

    if (x < 128 * s) return ABAR_LEFT_SLANT;
    if (x < 304 * s) return ABAR_RESCAN;
    if (x < 416 * s) return ABAR_SIGNATURE;
    if (x < 608 * s) return ABAR_LOGS;
    return ABAR_OVERFLOW;
}

int aui_left_drawer_hit(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    int s = rt->ui_scale;
    int dw = left_drawer_w(rt);
    if (x >= dw) return -2; /* scrim tap -> dismiss */
    int row_y0 = 56 * s;
    int row_h = 64 * s;
    for (int i = 0; i < 3; i++) {
        if (y >= row_y0 + i * row_h && y < row_y0 + (i + 1) * row_h) {
            return i;
        }
    }
    return -1;
}

int aui_right_drawer_hit(const android_runtime_t *rt, int x, int y) {
    if (!rt) return -1;
    int s = rt->ui_scale;
    int dw = right_drawer_w(rt);
    int dx = rt->width - dw;
    if (x < dx) return -2; /* scrim tap -> dismiss */

    /* Bottom-pinned destructive action */
    int dest_h = 68 * s;
    if (y >= rt->height - dest_h) {
        return 99; /* Clear Prefs & Cache */
    }

    int row_y0 = 56 * s;
    int row_h = 62 * s;
    int count = rt->activity_count > 0 ? 5 : 4;
    for (int i = 0; i < count; i++) {
        if (y >= row_y0 + i * row_h && y < row_y0 + (i + 1) * row_h) {
            return i;
        }
    }
    return -1;
}

/* =========================================================================
 * Typography & Icon Helpers
 * ========================================================================= */

static void draw_text_fit_bold(canvas_t *c, int x, int y, int max_w,
                               const char *text, int s, uint32_t col) {
    if (!text || !*text) return;
    int tw = 0, th = 0;
    int scale_big = 2 * s;
    canvas_measure_text(text, scale_big, &tw, &th);
    canvas_clip_push(c, x, y - 2 * s, max_w, 40 * s);
    if (tw <= max_w) {
        canvas_draw_text_bold(c, x, y, text, scale_big, col);
    } else if (s >= 2) {
        canvas_measure_text(text, 3, &tw, &th);
        if (tw <= max_w) {
            canvas_draw_text_bold(c, x, y + 4, text, 3, col);
        } else {
            canvas_draw_text_bold(c, x, y + 10, text, 2, col);
        }
    } else {
        canvas_draw_text_bold(c, x, y + 6, text, 1, col);
    }
    canvas_clip_pop(c);
}

static void make_app_badge_glyph(const android_package_info_t *pkg, char out[3]) {
    out[0] = 'A'; out[1] = '7'; out[2] = '\0';
    if (!pkg) return;
    if (strstr(pkg->package_name, "facebook") != NULL) {
        out[0] = 'f'; out[1] = '\0';
        return;
    }
    if (strstr(pkg->package_name, "instagram") != NULL) {
        out[0] = 'I'; out[1] = 'G'; out[2] = '\0';
        return;
    }
    if (strcmp(pkg->package_name, "com.bb10.android7.demo") == 0) {
        out[0] = 'N'; out[1] = '7'; out[2] = '\0';
        return;
    }
    const char *label = pkg->label[0] ? pkg->label : pkg->package_name;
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
    if (n > 0) out[n] = '\0';
}

/* Draw BB10 Section Header: Bold #F0F0F0 title over full-width 2dp #0092CC rule */
static void draw_section_header(canvas_t *c, int y, int w, int s, const char *title) {
    canvas_fill_rect(c, 0, y, w, 34 * s, BB10_BG);
    canvas_draw_text_bold(c, 16 * s, y + 8 * s, title, s, BB10_TEXT);
    canvas_fill_rect(c, 0, y + 32 * s, w, 2 * s, BB10_PRIMARY);
}

/* Draw crisp BB10 key-value flat row */
static int draw_kv_row(canvas_t *c, int y, int w, int s,
                       const char *key, const char *val, uint32_t val_col) {
    int h = 44 * s;
    canvas_fill_rect(c, 0, y, w, h, BB10_BG);
    canvas_draw_text(c, 16 * s, y + 14 * s, key, s, BB10_MUTED);
    int vx = 190 * s;
    int vw = w - vx - 16 * s;
    canvas_clip_push(c, vx, y + 4 * s, vw, h - 8 * s);
    canvas_draw_text_bold(c, vx, y + 14 * s, val && *val ? val : "-", s, val_col);
    canvas_clip_pop(c);
    canvas_fill_rect(c, 0, y + h - s, w, s, BB10_DIVIDER);
    return y + h;
}

/* Draw flat edge-to-edge BB10 App List Row */
static void draw_app_list_row(android_runtime_t *rt,
                              const android_package_info_t *pkg,
                              int row_idx,
                              int row_y,
                              int is_download_row) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int row_h = app_row_h(rt);
    int pressed = (rt->launcher_pressed_card == row_idx);

    /* Flat edge-to-edge resting #000000 or pressed #0B3547 */
    canvas_fill_rect(c, 0, row_y, rt->width, row_h, pressed ? BB10_FOCUS_BG : BB10_BG);
    if (pressed) {
        canvas_fill_rect(c, 0, row_y, 4 * s, row_h, BB10_PRIMARY);
    }

    /* Flat square app icon badge */
    int icon_sz = 56 * s;
    int ix = 16 * s;
    int iy = row_y + (row_h - icon_sz) / 2;
    canvas_fill_rect(c, ix, iy, icon_sz, icon_sz, pkg->accent_color);
    char glyph[3];
    make_app_badge_glyph(pkg, glyph);
    int tw = 0, th = 0;
    canvas_measure_text(glyph, 2 * s, &tw, &th);
    canvas_draw_text_bold(c, ix + (icon_sz - tw) / 2, iy + (icon_sz - th) / 2,
                          glyph, 2 * s, BB10_TEXT_WHITE);

    /* Right-aligned status/action pill (LAUNCH or INSTALL) */
    int pill_w = 88 * s;
    int pill_h = 32 * s;
    int pill_x = rt->width - pill_w - 16 * s;
    int pill_y = row_y + (row_h - pill_h) / 2;
    canvas_fill_rect(c, pill_x, pill_y, pill_w, pill_h,
                     pressed ? BB10_PRIMARY : BB10_SURFACE);
    canvas_stroke_rect(c, pill_x, pill_y, pill_w, pill_h, s,
                       pressed ? BB10_HIGHLIGHT : BB10_PRIMARY);
    const char *action_lbl = is_download_row ? "INSTALL" : "LAUNCH";
    canvas_measure_text(action_lbl, s, &tw, &th);
    canvas_draw_text_bold(c, pill_x + (pill_w - tw) / 2, pill_y + (pill_h - th) / 2,
                          action_lbl, s, pressed ? BB10_TEXT_WHITE : BB10_PRIMARY);

    /* Per-row "PIN" shortcut pill on installed apps (pins app to BB10 Home Screen) */
    int right_edge_x = pill_x;
    if (!is_download_row) {
        int pin_w = 56 * s;
        int pin_x = pill_x - pin_w - 8 * s;
        int pin_pressed = (rt->launcher_pressed_pin_card == row_idx);
        canvas_fill_rect(c, pin_x, pill_y, pin_w, pill_h,
                         pin_pressed ? BB10_PRIMARY : BB10_SURFACE);
        canvas_stroke_rect(c, pin_x, pill_y, pin_w, pill_h, s,
                           pin_pressed ? BB10_HIGHLIGHT : BB10_DIVIDER);
        canvas_measure_text("PIN", s, &tw, &th);
        canvas_draw_text_bold(c, pin_x + (pin_w - tw) / 2, pill_y + (pill_h - th) / 2,
                              "PIN", s, pin_pressed ? BB10_TEXT_WHITE : BB10_HIGHLIGHT);
        right_edge_x = pin_x;
    }

    /* Primary App Title (#F0F0F0 bold) + Single-line Metadata (#969696 with bullet •) */
    int tx = ix + icon_sz + 14 * s;
    int max_tw = right_edge_x - tx - 12 * s;
    const char *app_title = pkg->label[0] ? pkg->label : "Android App";
    draw_text_fit_bold(c, tx, row_y + 12 * s, max_tw, app_title, s, BB10_TEXT);

    char meta[384];
    int dex_n = pkg->dex_count > 0 ? pkg->dex_count : 1;
    const char *abi = pkg->abi_summary[0] ? pkg->abi_summary : "Pure DEX";
    if (is_download_row && pkg->file_size_kb >= 1024u) {
        snprintf(meta, sizeof(meta), "%s \xE2\x80\xA2 API %d \xE2\x80\xA2 %d DEX \xE2\x80\xA2 %s \xE2\x80\xA2 %.1fMB",
                 pkg->package_name, pkg->target_sdk > 0 ? pkg->target_sdk : 25,
                 dex_n, abi, (double)pkg->file_size_kb / 1024.0);
    } else {
        snprintf(meta, sizeof(meta), "%s \xE2\x80\xA2 API %d \xE2\x80\xA2 %d DEX \xE2\x80\xA2 %s",
                 pkg->package_name, pkg->target_sdk > 0 ? pkg->target_sdk : 25,
                 dex_n, abi);
    }
    canvas_clip_push(c, tx, row_y + 46 * s, max_tw, 26 * s);
    canvas_draw_text(c, tx, row_y + 52 * s, meta, s, BB10_MUTED);
    canvas_clip_pop(c);

    /* 1px #2A2A2A edge-to-edge hairline divider */
    canvas_fill_rect(c, 0, row_y + row_h - s, rt->width, s, BB10_DIVIDER);
}

/* =========================================================================
 * Chrome Renderers: TitleBar, 3dp Top Loading Bar, ActionBar, FloatingBackBtn
 * ========================================================================= */

static void draw_title_bar(android_runtime_t *rt, const char *title,
                           const char *badge_text, uint32_t badge_col) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int th_bar = title_bar_h(rt);

    /* Flat BB10 TitleBar (#323232) + 1px #2A2A2A divider */
    canvas_fill_rect(c, 0, 0, rt->width, th_bar, BB10_TITLE_BAR);
    canvas_fill_rect(c, 0, th_bar, rt->width, s, BB10_DIVIDER);

    /* Right status chip */
    int tw = 0, th = 0;
    canvas_measure_text(badge_text, s, &tw, &th);
    int chip_w = tw + 26 * s;
    int chip_h = 28 * s;
    int chip_x = rt->width - chip_w - 12 * s;
    int chip_y = (th_bar - chip_h) / 2;
    canvas_fill_rect(c, chip_x, chip_y, chip_w, chip_h, BB10_SURFACE);
    canvas_stroke_rect(c, chip_x, chip_y, chip_w, chip_h, s, BB10_DIVIDER);
    canvas_fill_circle(c, chip_x + 10 * s, chip_y + chip_h / 2, 4 * s, badge_col);
    canvas_draw_text_bold(c, chip_x + 19 * s, chip_y + (chip_h - th) / 2,
                          badge_text, s, badge_col);

    /* Left bold TitleBar text */
    int max_title_w = chip_x - 24 * s;
    draw_text_fit_bold(c, 16 * s, 11 * s, max_title_w,
                       title && *title ? title : "BB10 Android 7", s, BB10_TEXT);
}

static void draw_top_loading_bar(android_runtime_t *rt) {
    if (!rt || rt->loading_frames == 0) return;
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int bar_h = 4 * s; /* crisp 3dp non-blurring bar */
    canvas_fill_rect(c, 0, 0, rt->width, bar_h, 0xFF1A1A1Au);
    int seg_w = rt->width / 3;
    int span = rt->width + seg_w;
    int pos = (int)((rt->frame * 24u * (unsigned int)s) % (unsigned int)span) - seg_w;
    canvas_fill_rect(c, pos, 0, seg_w, bar_h, BB10_PRIMARY);
    /* Leading highlight edge */
    canvas_fill_rect(c, pos + seg_w - 16 * s, 0, 16 * s, bar_h, BB10_HIGHLIGHT);
}

static void draw_icon_hamburger(canvas_t *c, int x, int y, int s, uint32_t col) {
    canvas_fill_rect(c, x, y,          20 * s, 2 * s, col);
    canvas_fill_rect(c, x, y + 7 * s,  20 * s, 2 * s, col);
    canvas_fill_rect(c, x, y + 14 * s, 20 * s, 2 * s, col);
}

static void draw_icon_back_chevron(canvas_t *c, int x, int cy, int s, uint32_t col) {
    canvas_draw_line(c, x + 10 * s, cy - 8 * s, x, cy, 2 * s, col);
    canvas_draw_line(c, x, cy, x + 10 * s, cy + 8 * s, 2 * s, col);
}

static void draw_icon_rescan(canvas_t *c, int cx, int cy, int s, uint32_t col) {
    canvas_stroke_circle(c, cx, cy, 8 * s, 2 * s, col);
    /* Small cutout + arrowhead for refresh symbol */
    canvas_fill_rect(c, cx + 3 * s, cy - 9 * s, 7 * s, 6 * s, BB10_CHROME);
    canvas_draw_line(c, cx + 5 * s, cy - 8 * s, cx + 9 * s, cy - 4 * s, 2 * s, col);
    canvas_draw_line(c, cx + 5 * s, cy - 8 * s, cx + 1 * s, cy - 5 * s, 2 * s, col);
}

static void draw_icon_logs(canvas_t *c, int cx, int cy, int s, uint32_t col) {
    int x0 = cx - 9 * s;
    int y0 = cy - 7 * s;
    canvas_fill_rect(c, x0, y0,          18 * s, 2 * s, col);
    canvas_fill_rect(c, x0, y0 + 6 * s,  14 * s, 2 * s, col);
    canvas_fill_rect(c, x0, y0 + 12 * s, 18 * s, 2 * s, col);
}

static void draw_floating_back_btn(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int fh = floating_btn_h(rt);
    int fy = rt->height - fh;
    int pressed = (rt->nav_pressed_idx == ABAR_FLOATING_BACK);

    /* Compact translucent bottom-left trapezoid (< Back /) */
    canvas_fill_trapezoid(c, fy, fh, 0, 132 * s, 0, 118 * s,
                          pressed ? BB10_PRIMARY_DARK : BB10_FLOATING_BG);
    canvas_fill_rect(c, 0, fy, 132 * s, s, BB10_DIVIDER);
    canvas_draw_slanted_edge(c, fy, fh, 132 * s, 118 * s, 2 * s, BB10_PRIMARY);

    int cy = fy + fh / 2;
    draw_icon_back_chevron(c, 18 * s, cy, s, BB10_TEXT);
    canvas_draw_text_bold(c, 38 * s, cy - 8 * s, "Back", s, BB10_TEXT);
}

static void draw_action_bar(android_runtime_t *rt) {
    if (rt->actionbar_hidden && rt->drawer_mode == ADRAWER_NONE) {
        draw_floating_back_btn(rt);
        return;
    }

    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int bh = action_bar_h(rt);
    int by = rt->height - bh;

    /* Base ActionBar Chrome (#191919) + 1px #2A2A2A top hairline */
    canvas_fill_rect(c, 0, by, rt->width, bh, BB10_CHROME);
    canvas_fill_rect(c, 0, by, rt->width, s, BB10_DIVIDER);

    /* 1. Left Slanted Button: [ ≡ / ] on root tabs, [ < Back / ] in Activity */
    int left_pressed = (rt->nav_pressed_idx == ABAR_LEFT_SLANT);
    int left_active = (rt->drawer_mode == ADRAWER_LEFT);
    uint32_t left_bg = left_pressed ? BB10_PRIMARY_DARK :
                       (left_active ? BB10_FOCUS_BG : BB10_CHROME_BTN);
    canvas_fill_trapezoid(c, by + s, bh - s, 0, 128 * s, 0, 112 * s, left_bg);
    /* Iconic 2px #0092CC slanted `/` diagonal edge */
    canvas_draw_slanted_edge(c, by, bh, 128 * s, 112 * s, 2 * s, BB10_PRIMARY);

    int mid_y = by + bh / 2;
    uint32_t left_fg = (left_active || left_pressed) ? BB10_TEXT_WHITE : BB10_TEXT;
    if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count > 0) {
        draw_icon_back_chevron(c, 18 * s, mid_y, s, left_fg);
        canvas_draw_text_bold(c, 38 * s, mid_y - 8 * s, "Back", s, left_fg);
    } else {
        draw_icon_hamburger(c, 18 * s, mid_y - 8 * s, s, left_active ? BB10_PRIMARY : left_fg);
        canvas_draw_text_bold(c, 48 * s, mid_y - 8 * s, "Tabs", s, left_fg);
    }

    /* 2. Left On-Bar Action: Rescan */
    int rescan_pressed = (rt->nav_pressed_idx == ABAR_RESCAN);
    if (rescan_pressed) {
        canvas_fill_rect(c, 134 * s, by + s, 168 * s, bh - s, BB10_FOCUS_BG);
    }
    int rcx = 218 * s;
    uint32_t rescan_fg = rescan_pressed ? BB10_PRIMARY : BB10_TEXT;
    draw_icon_rescan(c, rcx, by + 22 * s, s, rescan_fg);
    int tw = 0, th = 0;
    canvas_measure_text("Rescan", s, &tw, &th);
    canvas_draw_text(c, rcx - tw / 2, by + 39 * s, "Rescan", s,
                     rescan_pressed ? BB10_TEXT_WHITE : BB10_MUTED);

    /* 3. Right On-Bar Action: Logs */
    int logs_pressed = (rt->nav_pressed_idx == ABAR_LOGS);
    int logs_active = (rt->screen_mode == ASCREEN_DIAGNOSTICS);
    if (logs_pressed) {
        canvas_fill_rect(c, 418 * s, by + s, 188 * s, bh - s, BB10_FOCUS_BG);
    }
    int lcx = 512 * s;
    uint32_t logs_fg = (logs_active || logs_pressed) ? BB10_PRIMARY : BB10_TEXT;
    draw_icon_logs(c, lcx, by + 22 * s, s, logs_fg);
    canvas_measure_text("Logs", s, &tw, &th);
    canvas_draw_text(c, lcx - tw / 2, by + 39 * s, "Logs", s,
                     logs_active ? BB10_PRIMARY : BB10_MUTED);

    /* 4. Right Overflow Button: [ ⋮ ] */
    int ov_pressed = (rt->nav_pressed_idx == ABAR_OVERFLOW);
    int ov_active = (rt->drawer_mode == ADRAWER_RIGHT);
    int ov_x = 608 * s;
    if (ov_pressed || ov_active) {
        canvas_fill_rect(c, ov_x, by + s, rt->width - ov_x, bh - s,
                         ov_pressed ? BB10_PRIMARY_DARK : BB10_FOCUS_BG);
    }
    canvas_fill_rect(c, ov_x, by + 10 * s, s, bh - 20 * s, BB10_DIVIDER);
    int ocx = ov_x + (rt->width - ov_x) / 2;
    uint32_t ov_fg = (ov_active || ov_pressed) ? BB10_PRIMARY : BB10_TEXT;
    canvas_fill_circle(c, ocx, mid_y - 12 * s, 3 * s, ov_fg);
    canvas_fill_circle(c, ocx, mid_y,          3 * s, ov_fg);
    canvas_fill_circle(c, ocx, mid_y + 12 * s, 3 * s, ov_fg);

    /* 5. Center Elevated Circular Signature Button (( N7 )) - UNCLIPPED protrusion */
    int scx = sig_btn_cx(rt);
    int scy = sig_btn_cy(rt);
    int out_r = sig_btn_outer_r(rt);
    int sig_pressed = (rt->nav_pressed_idx == ABAR_SIGNATURE);

    /* Dark recessed outer halo ring blending over ActionBar top edge */
    canvas_fill_circle(c, scx, scy, out_r, 0xFF0A0A0Au);
    canvas_stroke_circle(c, scx, scy, out_r, 2 * s, BB10_DIVIDER);
    canvas_fill_circle(c, scx, scy, out_r - 4 * s,
                       sig_pressed ? BB10_PRIMARY_DARK : BB10_PRIMARY);
    if (sig_pressed) {
        canvas_stroke_circle(c, scx, scy, out_r - 4 * s, 2 * s, BB10_HIGHLIGHT);
    }
    canvas_measure_text("N7", 2 * s, &tw, &th);
    canvas_draw_text_bold(c, scx - tw / 2, scy - th / 2, "N7", 2 * s, BB10_TEXT_WHITE);
}

/* =========================================================================
 * Overlays: Left Tab Sidebar & Right ActionSet Overflow Menu
 * ========================================================================= */

static void draw_left_sidebar(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int dw = left_drawer_w(rt);

    /* Translucent #80000000 scrim over viewport */
    canvas_fill_rect(c, 0, 0, rt->width, rt->height, BB10_SCRIM);

    /* Sidebar body (#F5141414) + 1px #2A2A2A right edge */
    canvas_fill_rect(c, 0, 0, dw, rt->height, BB10_DRAWER);
    canvas_fill_rect(c, dw, 0, s, rt->height, BB10_DIVIDER);

    /* Header: BB10 Android 7 + 2dp #0092CC rule */
    draw_text_fit_bold(c, 16 * s, 12 * s, dw - 28 * s, "BB10 Android 7", s, BB10_TEXT);
    canvas_fill_rect(c, 0, 54 * s, dw, 2 * s, BB10_PRIMARY);

    static const char *k_tabs[3] = {
        "Android Apps",
        "Downloads / APKs",
        "Diagnostics & Logs"
    };
    const android_screen_mode_t k_modes[3] = {
        ASCREEN_LAUNCHER,
        ASCREEN_DOWNLOADS,
        ASCREEN_DIAGNOSTICS
    };

    int y = 56 * s;
    int row_h = 64 * s;
    for (int i = 0; i < 3; i++) {
        int active = (rt->screen_mode == k_modes[i]);
        int pressed = (rt->drawer_pressed_item == i);
        if (active) {
            canvas_fill_rect(c, 0, y, dw, row_h, BB10_PRIMARY);
        } else if (pressed) {
            canvas_fill_rect(c, 0, y, dw, row_h, BB10_FOCUS_BG);
        }

        /* Small geometric tab glyph */
        uint32_t fg = active ? BB10_TEXT_WHITE : BB10_TEXT;
        uint32_t ic = active ? BB10_TEXT_WHITE : BB10_MUTED;
        int ix = 16 * s;
        int iy = y + row_h / 2;
        if (i == 0) {
            canvas_fill_rect(c, ix, iy - 7 * s, 6 * s, 6 * s, ic);
            canvas_fill_rect(c, ix + 9 * s, iy - 7 * s, 6 * s, 6 * s, ic);
            canvas_fill_rect(c, ix, iy + 2 * s, 6 * s, 6 * s, ic);
            canvas_fill_rect(c, ix + 9 * s, iy + 2 * s, 6 * s, 6 * s, ic);
        } else if (i == 1) {
            canvas_fill_rect(c, ix + 6 * s, iy - 8 * s, 3 * s, 11 * s, ic);
            canvas_draw_line(c, ix + 2 * s, iy, ix + 7 * s, iy + 5 * s, 2 * s, ic);
            canvas_draw_line(c, ix + 13 * s, iy, ix + 7 * s, iy + 5 * s, 2 * s, ic);
            canvas_fill_rect(c, ix, iy + 7 * s, 16 * s, 2 * s, ic);
        } else {
            draw_icon_logs(c, ix + 8 * s, iy, s, ic);
        }

        canvas_draw_text_bold(c, 44 * s, iy - 8 * s, k_tabs[i], s, fg);
        if (!active) {
            canvas_fill_rect(c, 0, y + row_h - s, dw, s, BB10_DIVIDER);
        }
        y += row_h;
    }

    /* Footer runtime info */
    int fy = rt->height - 64 * s;
    canvas_fill_rect(c, 0, fy, dw, s, BB10_DIVIDER);
    canvas_draw_text(c, 16 * s, fy + 14 * s, "BB10.3 Cascades UI", s, BB10_MUTED);
    char sub[64];
    snprintf(sub, sizeof(sub), "API 25 \xE2\x80\xA2 %zu APK(s)", rt->package_count);
    canvas_draw_text(c, 16 * s, fy + 36 * s, sub, s, BB10_TERTIARY);
}

static void draw_right_actionset(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int dw = right_drawer_w(rt);
    int dx = rt->width - dw;

    /* Translucent #80000000 scrim */
    canvas_fill_rect(c, 0, 0, rt->width, rt->height, BB10_SCRIM);

    /* Right ActionSet panel (#F5141414) + 1px #2A2A2A left edge */
    canvas_fill_rect(c, dx, 0, dw, rt->height, BB10_DRAWER);
    canvas_fill_rect(c, dx - s, 0, s, rt->height, BB10_DIVIDER);

    /* Header: Actions + 2dp #0092CC rule */
    draw_text_fit_bold(c, dx + 16 * s, 12 * s, dw - 28 * s, "Actions", s, BB10_TEXT);
    canvas_fill_rect(c, dx, 54 * s, dw, 2 * s, BB10_PRIMARY);

    static const char *k_actions[5] = {
        "Rescan APKs",
        "Install from Downloads",
        "Diagnostics & Logs",
        "Pin to Home Screen",
        "Close Active App"
    };
    int count = rt->activity_count > 0 ? 5 : 4;
    int y = 56 * s;
    int row_h = 62 * s;
    for (int i = 0; i < count; i++) {
        int pressed = (rt->drawer_pressed_item == i);
        if (pressed) {
            canvas_fill_rect(c, dx, y, dw, row_h, BB10_FOCUS_BG);
        }
        int mid_y = y + row_h / 2;
        uint32_t ic = pressed ? BB10_PRIMARY : (i == 3 ? BB10_HIGHLIGHT : BB10_MUTED);
        int ix = dx + 22 * s;
        if (i == 0) {
            canvas_stroke_circle(c, ix, mid_y, 7 * s, 2 * s, ic);
        } else if (i == 1) {
            canvas_fill_rect(c, ix - 2 * s, mid_y - 7 * s, 3 * s, 10 * s, ic);
            canvas_fill_rect(c, ix - 7 * s, mid_y + 5 * s, 14 * s, 2 * s, ic);
        } else if (i == 2) {
            draw_icon_logs(c, ix, mid_y, s, ic);
        } else if (i == 3) {
            /* Home Screen shortcut pin glyph */
            canvas_stroke_rect(c, ix - 7 * s, mid_y - 7 * s, 14 * s, 14 * s, 2 * s, ic);
            canvas_fill_rect(c, ix - 1 * s, mid_y - 4 * s, 2 * s, 8 * s, ic);
            canvas_fill_rect(c, ix - 4 * s, mid_y - 1 * s, 8 * s, 2 * s, ic);
        } else {
            canvas_draw_line(c, ix - 6 * s, mid_y - 6 * s, ix + 6 * s, mid_y + 6 * s, 2 * s, ic);
            canvas_draw_line(c, ix + 6 * s, mid_y - 6 * s, ix - 6 * s, mid_y + 6 * s, 2 * s, ic);
        }

        canvas_clip_push(c, dx + 42 * s, y + 6 * s, dw - 52 * s, row_h - 12 * s);
        canvas_draw_text_bold(c, dx + 42 * s, mid_y - 8 * s, k_actions[i], s, BB10_TEXT);
        canvas_clip_pop(c);
        canvas_fill_rect(c, dx, y + row_h - s, dw, s, BB10_DIVIDER);
        y += row_h;
    }

    /* Destructive Action PINNED TO BOTTOM separated by hairline divider in #D60000 bold */
    int dest_h = 68 * s;
    int dest_y = rt->height - dest_h;
    int dest_pressed = (rt->drawer_pressed_item == 99);
    if (dest_pressed) {
        canvas_fill_rect(c, dx, dest_y, dw, dest_h, 0xFF2A0808u);
    }
    canvas_fill_rect(c, dx, dest_y, dw, s, BB10_DIVIDER);
    int dmy = dest_y + dest_h / 2;
    int dix = dx + 22 * s;
    /* Crisp #D60000 trash/delete glyph */
    canvas_fill_rect(c, dix - 7 * s, dmy - 7 * s, 14 * s, 2 * s, BB10_ERR);
    canvas_stroke_rect(c, dix - 5 * s, dmy - 4 * s, 10 * s, 11 * s, 2 * s, BB10_ERR);
    canvas_draw_text_bold(c, dx + 42 * s, dmy - 8 * s, "Clear Prefs & Cache", s, BB10_ERR);
}

/* =========================================================================
 * Page Renderers: Launcher, Downloads, Diagnostics, Activity & Compat Inspector
 * ========================================================================= */

static void draw_launcher_screen(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = title_bar_h(rt) + s;

    char badge[32];
    snprintf(badge, sizeof(badge), "API 25 \xE2\x80\xA2 M2 %s", rt->diag_m2a_ok ? "OK" : "ERR");
    draw_title_bar(rt, "BB10 Android 7", badge, rt->diag_m2a_ok ? BB10_OK : BB10_ERR);

    /* Content scrolls cleanly underneath overlaid bottom ActionBar */
    canvas_clip_push(c, 0, top, rt->width, rt->height - top);

    size_t inst_cnt = 0, dl_cnt = 0;
    count_package_groups(rt, &inst_cnt, &dl_cnt);

    int y = title_bar_h(rt) + 10 * s - rt->launcher_scroll_y;
    char sec1[64];
    snprintf(sec1, sizeof(sec1), "INSTALLED ANDROID APPS (%zu)", inst_cnt);
    draw_section_header(c, y, rt->width, s, sec1);
    y += section_hdr_h(rt);

    if (inst_cnt == 0) {
        canvas_fill_rect(c, 0, y, rt->width, 64 * s, BB10_BG);
        canvas_draw_text(c, 16 * s, y + 14 * s, "No bundled apps found.", s, BB10_MUTED);
        canvas_draw_text(c, 16 * s, y + 36 * s, "Tap Rescan on the bottom ActionBar.", s, BB10_TERTIARY);
        canvas_fill_rect(c, 0, y + 63 * s, rt->width, s, BB10_DIVIDER);
        y += 64 * s;
    } else {
        for (size_t i = 0; i < rt->package_count; i++) {
            if (!rt->packages[i].from_downloads) {
                if (y + app_row_h(rt) >= top && y < rt->height) {
                    draw_app_list_row(rt, &rt->packages[i], (int)i, y, 0);
                }
                y += app_row_h(rt);
            }
        }
    }

    y += 12 * s;
    char sec2[80];
    snprintf(sec2, sizeof(sec2), "DOWNLOADED APKS (/shared/downloads) (%zu)", dl_cnt);
    draw_section_header(c, y, rt->width, s, sec2);
    y += section_hdr_h(rt);

    if (dl_cnt == 0) {
        canvas_fill_rect(c, 0, y, rt->width, 64 * s, BB10_BG);
        canvas_draw_text(c, 16 * s, y + 14 * s,
                         "No sideloaded APKs in /accounts/1000/shared/downloads",
                         s, BB10_MUTED);
        canvas_draw_text(c, 16 * s, y + 36 * s,
                         "Copy Android 7 .apk files there and tap Rescan.",
                         s, BB10_TERTIARY);
        canvas_fill_rect(c, 0, y + 63 * s, rt->width, s, BB10_DIVIDER);
    } else {
        for (size_t i = 0; i < rt->package_count; i++) {
            if (rt->packages[i].from_downloads) {
                if (y + app_row_h(rt) >= top && y < rt->height) {
                    draw_app_list_row(rt, &rt->packages[i], (int)i, y, 1);
                }
                y += app_row_h(rt);
            }
        }
    }

    canvas_clip_pop(c);
}

static void draw_downloads_screen(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = title_bar_h(rt) + s;

    char badge[32];
    snprintf(badge, sizeof(badge), "API 25 \xE2\x80\xA2 M2 %s", rt->diag_m2a_ok ? "OK" : "ERR");
    draw_title_bar(rt, "Downloads & Install", badge, rt->diag_m2a_ok ? BB10_OK : BB10_ERR);

    canvas_clip_push(c, 0, top, rt->width, rt->height - top);

    size_t inst_cnt = 0, dl_cnt = 0;
    count_package_groups(rt, &inst_cnt, &dl_cnt);

    int y = title_bar_h(rt) + 10 * s - rt->downloads_scroll_y;
    char sec1[80];
    snprintf(sec1, sizeof(sec1), "DOWNLOADED APKS (/shared/downloads) (%zu)", dl_cnt);
    draw_section_header(c, y, rt->width, s, sec1);
    y += section_hdr_h(rt);

    if (dl_cnt == 0) {
        canvas_fill_rect(c, 0, y, rt->width, 68 * s, BB10_BG);
        canvas_draw_text(c, 16 * s, y + 14 * s,
                         "Waiting for .apk files in /accounts/1000/shared/downloads",
                         s, BB10_MUTED);
        canvas_draw_text(c, 16 * s, y + 38 * s,
                         "Tap Rescan below or drop APKs via USB / SSH.",
                         s, BB10_TERTIARY);
        canvas_fill_rect(c, 0, y + 67 * s, rt->width, s, BB10_DIVIDER);
        y += 68 * s;
    } else {
        for (size_t i = 0; i < rt->package_count; i++) {
            if (rt->packages[i].from_downloads) {
                if (y + app_row_h(rt) >= top && y < rt->height) {
                    draw_app_list_row(rt, &rt->packages[i], (int)i, y, 1);
                }
                y += app_row_h(rt);
            }
        }
    }

    y += 12 * s;
    char sec2[64];
    snprintf(sec2, sizeof(sec2), "BUNDLED SYSTEM APKS (%zu)", inst_cnt);
    draw_section_header(c, y, rt->width, s, sec2);
    y += section_hdr_h(rt);

    for (size_t i = 0; i < rt->package_count; i++) {
        if (!rt->packages[i].from_downloads) {
            if (y + app_row_h(rt) >= top && y < rt->height) {
                draw_app_list_row(rt, &rt->packages[i], (int)i, y, 0);
            }
            y += app_row_h(rt);
        }
    }

    canvas_clip_pop(c);
}

static void draw_compat_inspector(android_runtime_t *rt, const android_activity_t *act) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = title_bar_h(rt) + s;

    const char *title = act->title[0] ? act->title : act->package_name;
    draw_title_bar(rt, title, "COMPAT INSPECTOR", BB10_WARN);

    canvas_clip_push(c, 0, top, rt->width, rt->height - top);

    int y = title_bar_h(rt) + 10 * s - act->compat.scroll_y;
    char buf[256];

    /* Section 1: APK MANIFEST & PACKAGE */
    draw_section_header(c, y, rt->width, s, "APK MANIFEST & PACKAGE");
    y += section_hdr_h(rt);

    y = draw_kv_row(c, y, rt->width, s, "Package", act->package_name, BB10_TEXT);

    snprintf(buf, sizeof(buf), "v%s (code %ld)",
             act->compat.version_name[0] ? act->compat.version_name : "1.0",
             (long)act->compat.version_code);
    y = draw_kv_row(c, y, rt->width, s, "Version", buf, BB10_TEXT);

    snprintf(buf, sizeof(buf), "minSdk %ld \xE2\x80\xA2 targetSdk %ld",
             (long)act->compat.min_sdk, (long)act->compat.target_sdk);
    y = draw_kv_row(c, y, rt->width, s, "Android SDK", buf, BB10_PRIMARY);

    y = draw_kv_row(c, y, rt->width, s, "Main Activity",
                    act->class_name[0] ? act->class_name : "(none declared)", BB10_TEXT);

    /* Section 2: RUNTIME & BINARY ANALYSIS */
    y += 10 * s;
    draw_section_header(c, y, rt->width, s, "RUNTIME & BINARY ANALYSIS");
    y += section_hdr_h(rt);

    size_t cls_total = act->compat.total_classes > 0 ? act->compat.total_classes : act->compat.loaded_classes;
    if (act->compat.instructions_executed > 0) {
        snprintf(buf, sizeof(buf), "%d DEX \xE2\x80\xA2 %zu cls \xE2\x80\xA2 %lu insns",
                 act->compat.dex_count, cls_total, (unsigned long)act->compat.instructions_executed);
    } else {
        snprintf(buf, sizeof(buf), "%d DEX file(s) \xE2\x80\xA2 %zu classes indexed",
                 act->compat.dex_count, cls_total);
    }
    y = draw_kv_row(c, y, rt->width, s, "Dalvik / ART", buf, BB10_TEXT);

    snprintf(buf, sizeof(buf), "%s (ARM:%d  x86:%d  ARM64:%d .so)",
             act->compat.abi_summary[0] ? act->compat.abi_summary : "Pure DEX",
             act->compat.so_count_arm, act->compat.so_count_x86, act->compat.so_count_arm64);
    y = draw_kv_row(c, y, rt->width, s, "Native ABIs", buf,
                    (act->compat.so_count_arm > 0 || act->compat.so_count_x86 > 0) ? BB10_OK : BB10_MUTED);

    snprintf(buf, sizeof(buf), "%d declared permission(s)", act->compat.permission_count);
    y = draw_kv_row(c, y, rt->width, s, "Permissions", buf, BB10_TEXT);

    y = draw_kv_row(c, y, rt->width, s, "Launch Stage",
                    act->compat.launch_stage[0] ? act->compat.launch_stage : "Activity.onCreate",
                    BB10_WARN);

    /* Section 3: COMPATIBILITY DIAGNOSTICS */
    y += 10 * s;
    draw_section_header(c, y, rt->width, s, "COMPATIBILITY DIAGNOSTICS");
    y += section_hdr_h(rt);

    int pad_x = 16 * s;
    int text_w = rt->width - 32 * s;
    y += 10 * s;
    const char *err_txt = act->compat.runtime_error[0]
        ? act->compat.runtime_error
        : "APK parsed cleanly; missing AOSP framework classes prevented view inflation.";
    int used = canvas_draw_text_wrapped(c, pad_x, y, text_w, 160 * s,
                                        err_txt, s, 6 * s, BB10_WARN);
    y += used + 10 * s;
    canvas_fill_rect(c, 0, y, rt->width, s, BB10_DIVIDER);
    y += 10 * s;

    if (act->compat.missing_details[0]) {
        canvas_draw_text_bold(c, pad_x, y, "ART / LOADER TRACE", s, BB10_PRIMARY);
        y += 22 * s;
        canvas_draw_text_wrapped(c, pad_x, y, text_w, 200 * s,
                                 act->compat.missing_details, s, 4 * s, BB10_MUTED);
    }

    canvas_clip_pop(c);
}

static void draw_activity_screen(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;

    android_activity_t *act = afr_top_activity(rt);
    if (!act) {
        draw_launcher_screen(rt);
        return;
    }

    if (act->compat.is_compat_inspector || !act->root_view) {
        draw_compat_inspector(rt, act);
        return;
    }

    if (!aui_should_hide_chrome(rt)) {
        const char *title = act->title[0] ? act->title : act->package_name;
        char badge[32];
        snprintf(badge, sizeof(badge), "API %ld \xE2\x80\xA2 LIVE",
                 (long)(act->compat.target_sdk > 0 ? act->compat.target_sdk : 25));
        draw_title_bar(rt, title, badge, BB10_OK);
    }

    canvas_rect_t vp;
    aui_activity_viewport(rt, &vp);
    canvas_clip_push(c, vp.x, vp.y, vp.w, vp.h);

    aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, s);
    aview_render_tree(c, act->root_view, s, rt->frame);

    canvas_clip_pop(c);
}

static void draw_diagnostics_screen(android_runtime_t *rt) {
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int top = title_bar_h(rt) + s;

    char badge[32];
    snprintf(badge, sizeof(badge), "API 25 \xE2\x80\xA2 M2 %s", rt->diag_m2a_ok ? "OK" : "ERR");
    draw_title_bar(rt, "Runtime Diagnostics", badge, rt->diag_m2a_ok ? BB10_OK : BB10_ERR);

    canvas_clip_push(c, 0, top, rt->width, rt->height - top);

    int y = title_bar_h(rt) + 10 * s - rt->diag_scroll_y;
    char line[320];

    /* Section 1: BIONIC & RUNTIME STATUS */
    draw_section_header(c, y, rt->width, s, "BIONIC LOADER & ART RUNTIME");
    y += section_hdr_h(rt);

    snprintf(line, sizeof(line), "M2a:%s \xE2\x80\xA2 M2b:%s \xE2\x80\xA2 %zu Shims",
             rt->diag_m2a_ok ? "PASS" : "FAIL",
             rt->diag_m2b_ok ? "OK" : "ACTIVE",
             rt->diag_shim_count);
    y = draw_kv_row(c, y, rt->width, s, "ELF / Shims", line,
                    rt->diag_m2a_ok ? BB10_OK : BB10_ERR);

    snprintf(line, sizeof(line), "%s",
             rt->diag_m2a_detail[0] ? rt->diag_m2a_detail : "Android 7.1.2 (API 25) Userspace");
    y = draw_kv_row(c, y, rt->width, s, "Self-Test", line, BB10_TEXT);

    snprintf(line, sizeof(line), "%zu DSO(s): ", rt->loaded_dso_count);
    for (size_t i = 0; i < rt->loaded_dso_count && i < 3; i++) {
        size_t cur = strlen(line);
        snprintf(line + cur, sizeof(line) - cur, "%s%s", i ? ", " : "", rt->loaded_dsos[i]);
    }
    if (rt->loaded_dso_count == 0) {
        snprintf(line + strlen(line), sizeof(line) - strlen(line), "libguest_android7.so");
    }
    y = draw_kv_row(c, y, rt->width, s, "Loaded DSOs", line, BB10_MUTED);

    snprintf(line, sizeof(line), "%zu APK(s) \xE2\x80\xA2 Stack %zu \xE2\x80\xA2 %dx%d",
             rt->package_count, rt->activity_count, rt->width, rt->height);
    y = draw_kv_row(c, y, rt->width, s, "Session", line, BB10_TEXT);

    snprintf(line, sizeof(line), "Audio:%s (%zuB) \xE2\x80\xA2 HTTP:%zu \xE2\x80\xA2 GMS:OK",
             rt->m5_audio_hw_available ? "QNX" : "Silent",
             rt->m5_audio_bytes_written, rt->m5_http_requests);
    y = draw_kv_row(c, y, rt->width, s, "M5 Bridges", line, BB10_PRIMARY);

    /* Section 2: LIVE RUNTIME LOGS */
    y += 10 * s;
    draw_section_header(c, y, rt->width, s, "LIVE RUNTIME LOGS");
    y += section_hdr_h(rt) + 8 * s;

    int row_h = 22 * s;
    size_t show = rt->log_count;
    if (show > 24u) show = 24u;
    size_t start = rt->log_count - show;
    for (size_t i = 0; i < show; i++) {
        size_t idx = (rt->log_head + ANDROID_MAX_LOG_LINES - rt->log_count + start + i)
                     % ANDROID_MAX_LOG_LINES;
        const char *msg = rt->log_lines[idx];
        uint32_t col = BB10_MUTED;
        if (strstr(msg, "FAIL") || strstr(msg, "ERR") || strstr(msg, "error")) col = BB10_ERR;
        else if (strstr(msg, "PASS") || strstr(msg, "OK")) col = BB10_OK;
        else if (strstr(msg, "[ART") || strstr(msg, "[Compat")) col = BB10_PRIMARY;
        else if (strstr(msg, "[BB10")) col = BB10_TEXT;
        if (y + row_h >= top && y < rt->height) {
            canvas_clip_push(c, 16 * s, y, rt->width - 32 * s, row_h);
            canvas_draw_text(c, 16 * s, y, msg, s, col);
            canvas_clip_pop(c);
        }
        y += row_h;
    }

    canvas_clip_pop(c);
}

static void draw_toast_overlay(android_runtime_t *rt) {
    if (!rt->toast.active || !rt->toast.text[0]) return;
    canvas_t *c = &rt->canvas;
    int s = rt->ui_scale;
    int tw = 0, th = 0;
    canvas_measure_text(rt->toast.text, s, &tw, &th);
    int pad_x = 20 * s;
    int pad_y = 10 * s;
    int box_w = tw + pad_x * 2;
    if (box_w > rt->width - 40 * s) box_w = rt->width - 40 * s;
    int box_h = th + pad_y * 2;
    int bx = (rt->width - box_w) / 2;
    int by = aui_should_hide_chrome(rt)
             ? (rt->height - box_h - 30 * s)
             : (rt->height - action_bar_h(rt) - box_h - 30 * s);

    canvas_fill_round_rect(c, bx, by, box_w, box_h, 4 * s, BB10_TOAST_BG);
    canvas_stroke_round_rect(c, bx, by, box_w, box_h, 4 * s, s, BB10_PRIMARY);
    canvas_clip_push(c, bx + 10 * s, by, box_w - 20 * s, box_h);
    canvas_draw_text_bold(c, bx + (box_w - tw) / 2, by + pad_y, rt->toast.text, s, BB10_TEXT);
    canvas_clip_pop(c);
}

/* =========================================================================
 * Root Shell Frame Composition (FrameLayout overlay pattern)
 * ========================================================================= */

void aui_render_frame(android_runtime_t *rt) {
    if (!rt) return;
    canvas_clip_reset(&rt->canvas);
    canvas_clear(&rt->canvas, BB10_BG);

    switch (rt->screen_mode) {
        case ASCREEN_ACTIVITY:
            draw_activity_screen(rt);
            break;
        case ASCREEN_DOWNLOADS:
            draw_downloads_screen(rt);
            break;
        case ASCREEN_DIAGNOSTICS:
            draw_diagnostics_screen(rt);
            break;
        case ASCREEN_LAUNCHER:
        default:
            draw_launcher_screen(rt);
            break;
    }

    /* Overlaid Bottom ActionBar (unclipped for protruding (( N7 )) Signature Circle) */
    canvas_clip_reset(&rt->canvas);
    if (!aui_should_hide_chrome(rt)) {
        draw_action_bar(rt);

        /* Non-blurring 3dp top indeterminate loading bar */
        draw_top_loading_bar(rt);
    }

    /* Modal Drawers (Left Tab Sidebar / Right ActionSet Menu) over scrim */
    if (rt->drawer_mode == ADRAWER_LEFT) {
        draw_left_sidebar(rt);
    } else if (rt->drawer_mode == ADRAWER_RIGHT) {
        draw_right_actionset(rt);
    }

    /* Compact Toast pill */
    draw_toast_overlay(rt);
}
