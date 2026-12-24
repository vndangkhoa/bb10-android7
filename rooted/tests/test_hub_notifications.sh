#!/usr/bin/env bash
# Exercise Android notification handling with an in-memory Hub. No device calls.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/android/"{app,content,os}
echo 'package android.os; public class Looper {}' > "$tmp/android/os/Looper.java"
cat > "$tmp/android/os/Handler.java" <<'JAVA'
package android.os;
public class Handler {
    public Handler(Looper l) {}
    public void post(Runnable r) { r.run(); }
}
JAVA
cat > "$tmp/android/os/Bundle.java" <<'JAVA'
package android.os;
public class Bundle extends java.util.HashMap<String,Object> {
    public CharSequence getCharSequence(String key) {
        Object v = get(key);
        return v instanceof CharSequence ? (CharSequence) v : null;
    }
    public CharSequence[] getCharSequenceArray(String key) {
        Object v = get(key);
        return v instanceof CharSequence[] ? (CharSequence[]) v : null;
    }
}
JAVA
cat > "$tmp/android/app/Notification.java" <<'JAVA'
package android.app;
public class Notification {
    public static final int VISIBILITY_SECRET = -1, VISIBILITY_PUBLIC = 1;
    public static final String EXTRA_TITLE = "title", EXTRA_TEXT = "text", EXTRA_BIG_TEXT = "big", EXTRA_TEXT_LINES = "lines", EXTRA_SUB_TEXT = "sub";
    public int visibility;
    public Notification publicVersion;
    public CharSequence tickerText;
    public android.os.Bundle extras = new android.os.Bundle();
}
JAVA
cat > "$tmp/android/content/Context.java" <<'JAVA'
package android.content;
public class Context {
    public static final int MODE_PRIVATE = 0;
    public String sourceDir = "/apps/Lite.apk";
    public Context getApplicationInfo() { return this; }
    public String getPackageName() { return "com.facebook.lite"; }
    public SharedPreferences getSharedPreferences(String name, int mode) { return new SharedPreferences(); }
}
JAVA
cat > "$tmp/android/content/SharedPreferences.java" <<'JAVA'
package android.content;
import java.util.*;
public class SharedPreferences {
    private final Map<String,Boolean> ids = new HashMap<>();
    public Map<String,Boolean> getAll() { return new HashMap<>(ids); }
    public boolean contains(String key) { return ids.containsKey(key); }
    public SharedPreferences edit() { return this; }
    public SharedPreferences remove(String key) { ids.remove(key); return this; }
    public SharedPreferences putBoolean(String key, boolean val) { ids.put(key, val); return this; }
    public void apply() {}
}
JAVA
cat > "$tmp/TestHub.java" <<'JAVA'
package org.bb10.aosp7;
import android.app.Notification;
import android.content.Context;
import java.util.*;
import java.nio.charset.StandardCharsets;

class QnxScreenBridge {
    static final Map<String,String> hub = new HashMap<>();
    static int nativeHub(String id, String label, byte[] body, String uri) {
        assert id.matches("apk_[a-f0-9]{32}");
        assert label.equals("Facebook Lite") && uri.equals("bb10a7://launch/Lite.apk");
        if (body == null) hub.remove(id);
        else {
            assert !hub.containsKey(id) && body[body.length-1] == 0;
            hub.put(id, new String(body, 0, body.length-1, StandardCharsets.UTF_8));
        }
        return 0;
    }
}

public class TestHub extends QnxScreenBridge {
    public static void main(String[] args) {
        Context context = new Context();
        String pkg = context.getPackageName(), op = "enqueueNotificationWithTag";
        HubNotifications bridge = new HubNotifications(context, null);
        String id = HubNotifications.itemId(pkg, null, 44);
        String other = HubNotifications.itemId("another.app", null, 44);
        assert !id.equals(other) && !id.equals(HubNotifications.itemId(pkg, "", 44));
        hub.put(other, "Other");
        Notification n = new Notification();
        n.extras.put("text", "private");
        int[] result = new int[1];
        Object[] post = {pkg, pkg, null, 44, n, result, 0};
        bridge.onCall(op, post);
        assert result[0] == 44 && "private".equals(hub.get(id));
        n.publicVersion = new Notification();
        n.publicVersion.extras.put("title", "Public");
        bridge.onCall(op, post);
        assert "Public".equals(hub.get(id));
        Notification lines = new Notification();
        lines.extras.put(Notification.EXTRA_TEXT_LINES, new CharSequence[]{"", "Line 1", "Line 2", "Line 3"});
        bridge.onCall(op, new Object[]{pkg, pkg, null, 44, lines, result, 0});
        assert "Line 1 · Line 2".equals(hub.get(id));
        Notification ticker = new Notification();
        ticker.tickerText = "Ticker msg";
        bridge.onCall(op, new Object[]{pkg, pkg, null, 44, ticker, result, 0});
        assert "Ticker msg".equals(hub.get(id));
        Notification empty = new Notification();
        bridge.onCall(op, new Object[]{pkg, pkg, null, 44, empty, result, 0});
        assert "New notification".equals(hub.get(id));
        n.visibility = Notification.VISIBILITY_SECRET;
        bridge.onCall(op, post);
        assert !hub.containsKey(id);
        n.visibility = Notification.VISIBILITY_PUBLIC;
        n.extras.put("text", "Xin chào");
        bridge.onCall(op, post);
        assert "Xin chào".equals(hub.get(id));
        bridge.onCall("cancelNotificationWithTag", new Object[]{pkg, null, 44, 0});
        assert !hub.containsKey(id);
        bridge.onCall(op, post);
        post[2] = "tag";
        bridge.onCall(op, post);
        bridge.onCall("cancelAllNotifications", new Object[]{"another.app", 0});
        assert hub.size() == 3;
        bridge.onCall("cancelAllNotifications", new Object[]{pkg, 0});
        assert hub.size() == 1 && hub.containsKey(other);
        System.out.println("Hub privacy, IDs, updates and cancellation tests passed");
    }
}
JAVA
javac --release 8 -d "$tmp" "$tmp"/android/*/*.java "$tmp/TestHub.java" rooted/aosp7/launcher/HubNotifications.java
java -ea -cp "$tmp" org.bb10.aosp7.TestHub
