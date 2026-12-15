#include "android_framework_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef BB10_FRAMEWORK_STANDALONE

static const char *tag_simple_name(const char *tag) {
    if (!tag) return "View";
    const char *dot = strrchr(tag, '.');
    return dot ? (dot + 1) : tag;
}

static android_view_kind_t view_kind_for_tag(const char *tag) {
    if (!tag || !*tag) return AVIEW_BASE;
    const char *s = tag_simple_name(tag);

    if (strcmp(s, "TableLayout") == 0) return AVIEW_TABLE_LAYOUT;
    if (strcmp(s, "TableRow") == 0) return AVIEW_TABLE_ROW;
    if (strstr(s, "GridLayout")) return AVIEW_GRID_LAYOUT;
    if (strstr(s, "ScrollView")) return AVIEW_SCROLL_VIEW;
    if (strstr(s, "LinearLayout") || strcmp(s, "RadioGroup") == 0 ||
        strstr(s, "TextInputLayout") || strcmp(s, "Toolbar") == 0 ||
        strstr(s, "ActionBar") || strstr(s, "AppBarLayout")) {
        return AVIEW_LINEAR_LAYOUT;
    }
    if (strstr(s, "RelativeLayout") || strstr(s, "ConstraintLayout") ||
        strstr(s, "CoordinatorLayout") || strstr(s, "DrawerLayout")) {
        return AVIEW_RELATIVE_LAYOUT;
    }
    if (strstr(s, "FrameLayout") || strstr(s, "CardView") || strcmp(s, "merge") == 0) {
        return AVIEW_FRAME_LAYOUT;
    }
    if (strstr(s, "RadioButton")) return AVIEW_RADIO_BUTTON;
    if (strstr(s, "CheckBox") || strstr(s, "CheckedTextView")) return AVIEW_CHECK_BOX;
    if (strstr(s, "Switch") || strstr(s, "ToggleButton")) return AVIEW_SWITCH;
    if (strstr(s, "EditText") || strstr(s, "AutoCompleteTextView") ||
        strstr(s, "TextBox")) {
        return AVIEW_EDIT_TEXT;
    }
    if (strstr(s, "ImageButton")) return AVIEW_BUTTON;
    if (strstr(s, "Button") || strstr(s, "FloatingActionButton")) return AVIEW_BUTTON;
    if (strstr(s, "TextView") || strstr(s, "Chronometer") || strstr(s, "DigitalClock")) {
        return AVIEW_TEXT_VIEW;
    }
    if (strstr(s, "ImageView") || strstr(s, "PhotoView")) return AVIEW_IMAGE_VIEW;
    if (strstr(s, "ProgressBar") || strstr(s, "SeekBar")) return AVIEW_PROGRESS_BAR;
    if (strcmp(s, "Space") == 0) return AVIEW_SPACE;
    if (strstr(s, "WebView")) return AVIEW_WEB_VIEW;
    if (strstr(s, "SurfaceView") || strstr(s, "TextureView") || strstr(s, "RendererView")) {
        return AVIEW_SURFACE_VIEW;
    }
    return AVIEW_BASE;
}

static void java_class_for_tag(const char *tag, char *out, size_t out_sz) {
    if (!tag || !*tag) {
        snprintf(out, out_sz, "android.view.View");
        return;
    }
    if (strchr(tag, '.') != NULL) {
        snprintf(out, out_sz, "%s", tag);
        return;
    }
    if (strcmp(tag, "View") == 0 || strcmp(tag, "ViewGroup") == 0 ||
        strcmp(tag, "SurfaceView") == 0 || strcmp(tag, "TextureView") == 0 ||
        strcmp(tag, "ViewStub") == 0 || strcmp(tag, "merge") == 0) {
        snprintf(out, out_sz, "android.view.%s", strcmp(tag, "merge") == 0 ? "FrameLayout" : tag);
        return;
    }
    if (strcmp(tag, "WebView") == 0) {
        snprintf(out, out_sz, "android.webkit.WebView");
        return;
    }
    snprintf(out, out_sz, "android.widget.%s", tag);
}

static android_view_t *inflate_node_rec(android_runtime_t *rt,
                                        android_activity_t *act,
                                        art_vm_t *vm,
                                        art_object_t *activity_obj,
                                        const axml_node_t *node,
                                        art_object_t **out_java_obj) {
    if (!node) return NULL;

    android_view_kind_t kind = view_kind_for_tag(node->tag);
    android_view_t *v = aview_create(kind);
    if (!v) return NULL;
    if (act) {
        afr_track_activity_view(act, v);
    }

    /* Orientation defaults: TableRow is horizontal, RadioGroup/LinearLayout default vertical unless set */
    if (kind == AVIEW_TABLE_ROW) {
        v->orientation = AORIENT_HORIZONTAL;
    } else if (node->orientation >= 0) {
        v->orientation = (node->orientation == 0) ? AORIENT_HORIZONTAL : AORIENT_VERTICAL;
    } else if (kind == AVIEW_LINEAR_LAYOUT && strcmp(tag_simple_name(node->tag), "Toolbar") == 0) {
        v->orientation = AORIENT_HORIZONTAL;
    }

    v->id = node->id;
    if (node->has_visibility) v->visibility = node->visibility;
    if (node->has_text) aview_set_text(v, node->text);
    if (node->has_hint) aview_set_hint(v, node->hint);
    if (node->has_bg_color) {
        v->bg_color = node->bg_color;
        v->has_bg_color = 1;
    }
    if (node->has_text_color) {
        v->text_color = node->text_color;
        v->has_text_color = 1;
    }
    if (node->text_size_sp > 0.0f) {
        v->text_size_sp = node->text_size_sp;
    }
    if (node->has_padding) {
        v->pad_l = node->pad_l;
        v->pad_t = node->pad_t;
        v->pad_r = node->pad_r;
        v->pad_b = node->pad_b;
        v->has_custom_padding = 1;
    }
    if (node->layout_weight > 0.0f) {
        v->layout_weight = node->layout_weight;
    }
    if (node->has_checked) {
        v->checked = node->checked;
    }
    v->enabled = node->enabled;

    if (node->on_click[0] != '\0') {
        snprintf(v->on_click_method, sizeof(v->on_click_method), "%s", node->on_click);
        v->on_click_activity_obj = activity_obj;
    }

    art_object_t *jobj = NULL;
    if (vm) {
        char jcls[160];
        java_class_for_tag(node->tag, jcls, sizeof(jcls));
        jobj = art_vm_new_object(vm, jcls);
        if (jobj) {
            art_obj_set_peer(jobj, v);
            v->java_view_obj = jobj;
            v->click_view_obj = jobj;
            if (v->id != 0) art_obj_set_field(jobj, "__id", art_val_int(v->id));
            if (node->has_text) {
                art_obj_set_field(jobj, "__text", art_val_obj(art_vm_new_string(vm, v->text)));
            }
            if (node->has_hint) {
                art_obj_set_field(jobj, "__hint", art_val_obj(art_vm_new_string(vm, v->hint)));
            }
            art_obj_set_field(jobj, "__visibility", art_val_int(v->visibility));
            art_obj_set_field(jobj, "__checked", art_val_int(v->checked));
            art_obj_set_field(jobj, "__enabled", art_val_int(v->enabled));
            if (v->on_click_method[0]) {
                art_obj_set_field(jobj, "__onClickMethod",
                                  art_val_obj(art_vm_new_string(vm, v->on_click_method)));
            }
            if (v->kind != AVIEW_SURFACE_VIEW &&
                art_obj_is_instance_of(vm, jobj, "android.view.SurfaceView")) {
                v->kind = AVIEW_SURFACE_VIEW;
            }
            /* Run custom View constructor if declared in app DEX */
            if (strchr(node->tag, '.') != NULL && art_vm_has_class(vm, jcls)) {
                art_value_t cargs2[2] = { art_val_obj(activity_obj), art_val_obj(NULL) };
                art_value_t cret = art_val_void();
                if (art_vm_call_method(vm, jobj, "<init>",
                                       "(Landroid/content/Context;Landroid/util/AttributeSet;)V",
                                       cargs2, 2, &cret) != 0) {
                    art_vm_clear_exception(vm);
                    art_value_t carg1 = art_val_obj(activity_obj);
                    (void)art_vm_call_method(vm, jobj, "<init>",
                                             "(Landroid/content/Context;)V",
                                             &carg1, 1, &cret);
                    art_vm_clear_exception(vm);
                }
            }
        }
    }

    for (size_t i = 0; i < node->child_count; i++) {
        art_object_t *ch_jobj = NULL;
        android_view_t *ch = inflate_node_rec(rt, act, vm, activity_obj,
                                              node->children[i], &ch_jobj);
        if (ch) {
            aview_add_child(v, ch);
            /* Propagate TextInputLayout hint down to child EditText if child lacks one */
            if (strstr(node->tag, "TextInputLayout") && ch->kind == AVIEW_EDIT_TEXT) {
                if (v->hint[0] && !ch->hint[0]) {
                    aview_set_hint(ch, v->hint);
                }
            }
        }
    }

    if (out_java_obj) *out_java_obj = jobj;
    return v;
}

art_object_t *android_inflater_inflate(android_runtime_t *rt,
                                       art_vm_t *vm,
                                       art_object_t *activity_obj,
                                       int32_t layout_res_id) {
    if (!rt || !vm || layout_res_id == 0) return NULL;
    android_activity_t *act = afr_top_activity(rt);
    if (!act || !act->apk) return NULL;

    if (!act->resources) {
        act->resources = apk_open_resources(act->apk);
    }
    if (!act->resources) {
        android_runtime_log(rt, "[Inflater] No resources.arsc available for layout 0x%08x",
                            (uint32_t)layout_res_id);
        return NULL;
    }

    char err[256] = {0};
    axml_node_t *tree = apk_load_layout_by_id(act->apk, act->resources,
                                              (uint32_t)layout_res_id,
                                              err, sizeof(err));
    if (!tree) {
        android_runtime_log(rt, "[Inflater] Failed 0x%08x: %s", (uint32_t)layout_res_id, err);
        return NULL;
    }

    art_object_t *root_jobj = NULL;
    android_view_t *root_v = inflate_node_rec(rt, act, vm, activity_obj, tree, &root_jobj);
    const char *res_path = apk_resources_get_string(act->resources, (uint32_t)layout_res_id);
    android_runtime_log(rt, "[Inflater] Inflated 0x%08x (%s) -> <%s> (%zu owned views)",
                        (uint32_t)layout_res_id,
                        res_path ? res_path : "?",
                        tree->tag,
                        act->owned_count);
    apk_axml_node_free(tree);
    (void)root_v;
    return root_jobj;
}

android_view_t *android_inflater_inflate_native_only(android_runtime_t *rt,
                                                     const apk_archive_t *apk,
                                                     const apk_resources_t *res,
                                                     int32_t layout_res_id) {
    if (!apk || !res || layout_res_id == 0) return NULL;
    axml_node_t *tree = apk_load_layout_by_id(apk, res, (uint32_t)layout_res_id, NULL, 0);
    if (!tree) return NULL;
    android_activity_t *act = rt ? afr_top_activity(rt) : NULL;
    android_view_t *root = inflate_node_rec(rt, act, NULL, NULL, tree, NULL);
    apk_axml_node_free(tree);
    return root;
}

#else

art_object_t *android_inflater_inflate(android_runtime_t *rt,
                                       art_vm_t *vm,
                                       art_object_t *activity_obj,
                                       int32_t layout_res_id) {
    (void)rt; (void)vm; (void)activity_obj; (void)layout_res_id;
    return NULL;
}

android_view_t *android_inflater_inflate_native_only(android_runtime_t *rt,
                                                     const apk_archive_t *apk,
                                                     const apk_resources_t *res,
                                                     int32_t layout_res_id) {
    (void)rt; (void)apk; (void)res; (void)layout_res_id;
    return NULL;
}

#endif
