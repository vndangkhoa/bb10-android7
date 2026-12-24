package org.bb10.aosp7;

import android.app.Notification;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import java.io.File;
import java.nio.charset.StandardCharsets;

// BPS owns the Hub item. Use one ID per Android package/tag/id and delete
// only that package's items on cancelAll (all APKs share the host BAR).
final class HubNotifications {
    private final String pkg, label, uri;
    private final SharedPreferences items;
    private final Handler handler;

    HubNotifications(Context context, Looper main) {
        pkg = context.getPackageName();
        String apk = new File(context.getApplicationInfo().sourceDir).getName();
        label = "com.facebook.lite".equals(pkg) ? "Facebook Lite" : apk.replaceFirst("(?i)\\.apk$", "");
        uri = "bb10a7://launch/" + apk;
        items = context.getSharedPreferences("bb10_hub_items", Context.MODE_PRIVATE);
        handler = new Handler(main);
        System.out.println("HUB_INIT package=" + pkg + " label=" + label);
    }

    static String itemId(String pkg, String tag, int id) {
        // BPS accepts only letters, digits and underscores. Encode the entire
        // tag identity into a fixed-length identifier, keeping user text out.
        String identity = pkg + ":" + id + ":" + (tag == null ? "-" : "+" + tag);
        return "apk_" + java.util.UUID.nameUUIDFromBytes(identity.getBytes(StandardCharsets.UTF_8))
                .toString().replace("-", "");
    }

    private static String text(CharSequence chars) {
        if (chars == null) return "";
        int n = Math.min(chars.length(), 180);
        return chars.subSequence(0, n).toString().replace('\0', ' ').trim();
    }

    void onCall(String method, Object[] args) {
        if (args == null || args.length == 0 || !pkg.equals(args[0])) return;
        if ("cancelAllNotifications".equals(method)) {
            handler.post(() -> {
                for (String id : items.getAll().keySet()) delete(id);
            });
        } else if ("cancelNotificationWithTag".equals(method)) {
            String id = itemId(pkg, (String) args[1], (Integer) args[2]);
            handler.post(() -> delete(id));
        } else if ("enqueueNotificationWithTag".equals(method)) {
            int number = (Integer) args[3];
            int[] result = (int[]) args[5];
            if (result != null && result.length > 0) result[0] = number;
            String id = itemId(pkg, (String) args[2], number);
            Notification n = (Notification) args[4];
            if (n == null) return;
            if (n.visibility == Notification.VISIBILITY_SECRET) {
                handler.post(() -> delete(id));
                return;
            }
            // Hub can surface on the lock screen. Use publicVersion when provided;
            // otherwise keep default VISIBILITY_PRIVATE content so normal app
            // notifications (e.g. Facebook Lite) are not silently dropped.
            if (n.visibility != Notification.VISIBILITY_PUBLIC && n.publicVersion != null) {
                n = n.publicVersion;
            }
            Bundle extras = n == null ? null : n.extras;
            String title = extras == null ? "" : text(extras.getCharSequence(Notification.EXTRA_TITLE));
            String body = extras == null ? "" : text(extras.getCharSequence(Notification.EXTRA_TEXT));
            if (body.isEmpty() && extras != null) body = text(extras.getCharSequence(Notification.EXTRA_BIG_TEXT));
            if (body.isEmpty() && extras != null) {
                CharSequence[] lines = extras.getCharSequenceArray(Notification.EXTRA_TEXT_LINES);
                if (lines != null) {
                    StringBuilder sb = new StringBuilder();
                    int added = 0;
                    for (CharSequence line : lines) {
                        String s = text(line);
                        if (!s.isEmpty()) {
                            if (sb.length() > 0) sb.append(" · ");
                            sb.append(s);
                            if (++added >= 2) break;
                        }
                    }
                    body = text(sb);
                }
            }
            if (body.isEmpty() && extras != null) body = text(extras.getCharSequence(Notification.EXTRA_SUB_TEXT));
            if (title.isEmpty() && body.isEmpty() && n != null) body = text(n.tickerText);
            String detail = title.isEmpty() ? body : body.isEmpty() ? title : title + " — " + body;
            handler.post(() -> {
                // BB10 rejects a second notify with the same active item ID.
                if (items.contains(id)) delete(id);
                if (send(id, detail.isEmpty() ? "New notification" : detail)) {
                    items.edit().putBoolean(id, true).apply();
                }
            });
        }
    }

    private void delete(String id) {
        if (id != null && id.matches("apk_[0-9a-f]{32}") && send(id, null)) items.edit().remove(id).apply();
    }

    private boolean send(String id, String body) {
        try {
            int rc = QnxScreenBridge.nativeHub(id, label, body == null ? null :
                    (body + '\0').getBytes(StandardCharsets.UTF_8), uri);
            if (rc == 0) {
                if (body != null) {
                    System.out.println("HUB_SENT package=" + pkg + " id=" + id);
                }
                return true;
            }
            System.out.println("HUB_WARN package=" + pkg + " rc=" + rc);
        } catch (LinkageError e) {
            System.out.println("HUB_UNAVAILABLE " + e);
        }
        return false;
    }
}
