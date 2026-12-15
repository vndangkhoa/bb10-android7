#!/usr/bin/env python3
"""
Builds real, standards-compliant Android 7.1.2 (API 25) sample APKs for BB10 Android 7:
  1. dist/sample-api25-app.apk  (com.bb10.android7.demo - Android 7.1.2 Demo with real NDK JNI .so)
  2. dist/bb10-notes-api25.apk  (com.bb10.android7.notes - BB10 Notes multi-dex APK)

Generates:
  - Standards-compliant binary AXML AndroidManifest.xml (0x00080003)
  - Standards-compliant binary resources.arsc (0x000C0002)
  - Real DEX v037 classes.dex (+ classes2.dex for multi-dex) compiled via javac --release 8 + d8 --min-api 24
  - Real Android NDK API 24 ARMv7 + x86 native JNI .so (libdemo_jni.so)
"""

import glob
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DIST_DIR = os.path.join(REPO_ROOT, "dist")


# ---------------------------------------------------------------------------
# Binary Android Resource Pool / ARSC / AXML Builders
# ---------------------------------------------------------------------------

def _encode_utf8_pool_string(s: str) -> bytes:
    raw = s.encode("utf-8")
    utf16_len = len(s.encode("utf-16-le")) // 2
    out = bytearray()
    if utf16_len >= 0x80:
        out.append(((utf16_len >> 8) & 0x7F) | 0x80)
        out.append(utf16_len & 0xFF)
    else:
        out.append(utf16_len)
    if len(raw) >= 0x80:
        out.append(((len(raw) >> 8) & 0x7F) | 0x80)
        out.append(len(raw) & 0xFF)
    else:
        out.append(len(raw))
    out.extend(raw)
    out.append(0)
    return bytes(out)


def build_string_pool(strings) -> bytes:
    encoded = [_encode_utf8_pool_string(s) for s in strings]
    offsets = []
    blob = bytearray()
    for e in encoded:
        offsets.append(len(blob))
        blob.extend(e)
    while len(blob) % 4 != 0:
        blob.append(0)

    header_size = 28
    offsets_bytes = b"".join(struct.pack("<I", o) for o in offsets)
    strings_start = header_size + len(offsets_bytes)
    total_size = strings_start + len(blob)

    header = struct.pack(
        "<HHIIIIII",
        0x0001,          # RES_STRING_POOL_TYPE
        header_size,
        total_size,
        len(strings),    # stringCount
        0,               # styleCount
        0x00000100,      # UTF8_FLAG
        strings_start,
        0,               # stylesStart
    )
    return header + offsets_bytes + bytes(blob)


def build_resources_arsc(package_name: str, string_entries) -> bytes:
    """
    Build a valid binary resources.arsc defining @string/<name> resources starting at 0x7F010000.
    string_entries: list of (entry_name, string_value)
    """
    global_strings = [v for _, v in string_entries]
    global_pool = build_string_pool(global_strings)

    type_pool = build_string_pool(["string"])
    key_pool = build_string_pool([k for k, _ in string_entries])

    # RES_TABLE_TYPE_SPEC_TYPE (0x0202)
    spec_hdr = struct.pack("<HHIBBHI", 0x0202, 16, 16 + 4 * len(string_entries), 1, 0, 0, len(string_entries))
    spec_flags = b"".join(struct.pack("<I", 0) for _ in string_entries)
    type_spec_chunk = spec_hdr + spec_flags

    # RES_TABLE_TYPE_TYPE (0x0201)
    # ResTable_config: 48 bytes (size=48, rest zeros = default config)
    config_bytes = struct.pack("<I", 48) + b"\x00" * 44
    type_hdr_size = 20 + len(config_bytes)
    entry_offsets = []
    entries_blob = bytearray()
    for idx in range(len(string_entries)):
        entry_offsets.append(len(entries_blob))
        # ResTable_entry (8 bytes: size=8, flags=0, key=idx) + Res_value (8 bytes: size=8, res0=0, type=STRING(3), data=idx)
        entries_blob.extend(struct.pack("<HHIHBB I", 8, 0, idx, 8, 0, 0x03, idx))
    offsets_blob = b"".join(struct.pack("<I", o) for o in entry_offsets)
    entries_start = type_hdr_size + len(offsets_blob)
    type_total = entries_start + len(entries_blob)
    type_hdr = struct.pack(
        "<HHIBBHII",
        0x0201,
        type_hdr_size,
        type_total,
        1,  # type_id = 1 (string)
        0,
        0,
        len(string_entries),
        entries_start,
    ) + config_bytes
    type_chunk = type_hdr + offsets_blob + bytes(entries_blob)

    # RES_TABLE_PACKAGE_TYPE (0x0200), headerSize = 288
    pkg_hdr_size = 288
    pkg_name_u16 = package_name.encode("utf-16-le")[:254]
    pkg_name_u16 = pkg_name_u16 + b"\x00" * (256 - len(pkg_name_u16))
    type_strings_off = pkg_hdr_size
    key_strings_off = type_strings_off + len(type_pool)
    pkg_body = type_pool + key_pool + type_spec_chunk + type_chunk
    pkg_total = pkg_hdr_size + len(pkg_body)
    pkg_hdr = (
        struct.pack("<HHII", 0x0200, pkg_hdr_size, pkg_total, 0x7F)
        + pkg_name_u16
        + struct.pack("<IIIII", type_strings_off, 1, key_strings_off, len(string_entries), 0)
    )
    pkg_chunk = pkg_hdr + pkg_body

    # RES_TABLE_TYPE (0x0002), headerSize = 12
    table_body = global_pool + pkg_chunk
    table_hdr = struct.pack("<HHII", 0x0002, 12, 12 + len(table_body), 1)
    return table_hdr + table_body


ANDROID_NS = "http://schemas.android.com/apk/res/android"

# Attribute resource IDs placed first in the AXML string pool so RES_XML_RESOURCE_MAP maps 1:1
AXML_RES_ATTRS = [
    ("label",            0x01010001),
    ("icon",             0x01010002),
    ("name",             0x01010003),
    ("minSdkVersion",    0x0101020C),
    ("versionCode",      0x0101021B),
    ("versionName",      0x0101021C),
    ("targetSdkVersion", 0x01010270),
]


def build_axml_manifest(
    package_name: str,
    version_code: int,
    version_name: str,
    min_sdk: int,
    target_sdk: int,
    label_res_id: int,
    main_activity: str,
    permissions,
) -> bytes:
    strings = [name for name, _ in AXML_RES_ATTRS]
    res_map_ids = [rid for _, rid in AXML_RES_ATTRS]

    def sidx(s: str) -> int:
        if s in strings:
            return strings.index(s)
        strings.append(s)
        return len(strings) - 1

    # Pre-register strings used by chunks
    ns_prefix = sidx("android")
    ns_uri = sidx(ANDROID_NS)

    chunks = bytearray()

    def emit_start_ns():
        chunks.extend(struct.pack("<HHIIII", 0x0100, 16, 24, 1, 0xFFFFFFFF, ns_prefix))
        chunks.extend(struct.pack("<I", ns_uri))

    def emit_end_ns():
        chunks.extend(struct.pack("<HHIIII", 0x0101, 16, 24, 1, 0xFFFFFFFF, ns_prefix))
        chunks.extend(struct.pack("<I", ns_uri))

    def emit_start_elem(tag: str, attrs):
        # attrs: list of (ns_or_None, name, raw_str_or_None, val_type, val_data)
        tag_i = sidx(tag)
        attr_blob = bytearray()
        for ns, aname, raw_s, vtype, vdata in attrs:
            ns_i = sidx(ns) if ns else 0xFFFFFFFF
            an_i = sidx(aname)
            rs_i = sidx(raw_s) if raw_s is not None else 0xFFFFFFFF
            if vtype == 0x03 and isinstance(vdata, str):
                vdata = sidx(vdata)
            attr_blob.extend(struct.pack("<IIIHBBI", ns_i, an_i, rs_i, 8, 0, vtype, vdata & 0xFFFFFFFF))
        csize = 16 + 20 + len(attr_blob)
        chunks.extend(struct.pack("<HHII", 0x0102, 16, csize, 1))
        chunks.extend(struct.pack("<I", 0xFFFFFFFF))  # comment
        chunks.extend(struct.pack("<IIHHHHHH", 0xFFFFFFFF, tag_i, 20, 20, len(attrs), 0, 0, 0))
        chunks.extend(attr_blob)

    def emit_end_elem(tag: str):
        tag_i = sidx(tag)
        chunks.extend(struct.pack("<HHIIII", 0x0103, 16, 24, 1, 0xFFFFFFFF, 0xFFFFFFFF))
        chunks.extend(struct.pack("<I", tag_i))

    emit_start_ns()
    emit_start_elem("manifest", [
        (None, "package", package_name, 0x03, package_name),
        (ANDROID_NS, "versionCode", None, 0x10, version_code),
        (ANDROID_NS, "versionName", version_name, 0x03, version_name),
    ])
    emit_start_elem("uses-sdk", [
        (ANDROID_NS, "minSdkVersion", None, 0x10, min_sdk),
        (ANDROID_NS, "targetSdkVersion", None, 0x10, target_sdk),
    ])
    emit_end_elem("uses-sdk")

    for perm in permissions:
        emit_start_elem("uses-permission", [
            (ANDROID_NS, "name", perm, 0x03, perm),
        ])
        emit_end_elem("uses-permission")

    emit_start_elem("application", [
        (ANDROID_NS, "label", None, 0x01, label_res_id),
    ])
    emit_start_elem("activity", [
        (ANDROID_NS, "name", main_activity, 0x03, main_activity),
    ])
    emit_start_elem("intent-filter", [])
    emit_start_elem("action", [
        (ANDROID_NS, "name", "android.intent.action.MAIN", 0x03, "android.intent.action.MAIN"),
    ])
    emit_end_elem("action")
    emit_start_elem("category", [
        (ANDROID_NS, "name", "android.intent.category.LAUNCHER", 0x03, "android.intent.category.LAUNCHER"),
    ])
    emit_end_elem("category")
    emit_end_elem("intent-filter")
    emit_end_elem("activity")
    emit_end_elem("application")
    emit_end_elem("manifest")
    emit_end_ns()

    pool_chunk = build_string_pool(strings)
    res_map_chunk = struct.pack("<HHI", 0x0180, 8, 8 + 4 * len(res_map_ids)) + b"".join(
        struct.pack("<I", rid) for rid in res_map_ids
    )

    body = pool_chunk + res_map_chunk + bytes(chunks)
    root_hdr = struct.pack("<HHI", 0x0003, 8, 8 + len(body))
    return root_hdr + body


# ---------------------------------------------------------------------------
# Tool Discovery (Android NDK API 24 clang, javac, d8)
# ---------------------------------------------------------------------------

def find_android_ndk() -> str:
    candidates = [
        os.environ.get("ANDROID_NDK_HOME", ""),
        "/config/Android/Sdk/ndk/22.1.7171670",
        os.path.expanduser("~/Android/Sdk/ndk/22.1.7171670"),
    ]
    for c in candidates:
        if c and os.path.isdir(c):
            return c
    raise RuntimeError("Android NDK r22b not found (set ANDROID_NDK_HOME)")


def find_d8() -> str:
    sdk_roots = [
        os.environ.get("ANDROID_HOME", ""),
        os.environ.get("ANDROID_SDK_ROOT", ""),
        os.path.expanduser("~/Android/Sdk"),
        "/config/Android/Sdk",
    ]
    for root in sdk_roots:
        if not root:
            continue
        matches = sorted(glob.glob(os.path.join(root, "build-tools", "*", "d8")), reverse=True)
        if matches:
            return matches[0]
    p = shutil.which("d8")
    if p:
        return p
    raise RuntimeError("Android build-tools 'd8' not found")


# ---------------------------------------------------------------------------
# Native JNI Shared Library (libdemo_jni.so for armeabi-v7a + x86)
# ---------------------------------------------------------------------------

DEMO_JNI_C = r'''
#include <jni.h>
#include <android/log.h>
#include <stdio.h>

static int g_jni_version_seen = 0;

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    JNIEnv *env = NULL;
    if (vm && (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK && env) {
        g_jni_version_seen = (*env)->GetVersion(env);
        __android_log_print(ANDROID_LOG_INFO, "DemoJNI",
                            "JNI_OnLoad ok version=0x%x api=%d",
                            g_jni_version_seen, __ANDROID_API__);
    }
    return JNI_VERSION_1_6;
}

JNIEXPORT jint JNICALL
Java_com_bb10_android7_demo_MainActivity_nativeCompute(JNIEnv *env, jobject thiz, jint count) {
    (void)thiz;
    jint ver = env ? (*env)->GetVersion(env) : 0;
    jint res = count * 7 + 25;
    __android_log_print(ANDROID_LOG_INFO, "DemoJNI",
                        "nativeCompute(count=%d) -> %d (JNI 0x%x, NDK API %d)",
                        count, res, ver, __ANDROID_API__);
    return res;
}

JNIEXPORT jstring JNICALL
Java_com_bb10_android7_demo_MainActivity_nativeFormatBanner(JNIEnv *env, jobject thiz, jint count) {
    (void)thiz;
    char buf[160];
    int val = count * 7 + 25;
    snprintf(buf, sizeof(buf),
             "Native JNI 1.6 (NDK API %d): count=%d -> %d",
             __ANDROID_API__, count, val);
    return (*env)->NewStringUTF(env, buf);
}
'''


def build_demo_jni_libs(tmpdir: str):
    ndk = find_android_ndk()
    bin_dir = os.path.join(ndk, "toolchains", "llvm", "prebuilt", "linux-x86_64", "bin")
    arm_cc = os.path.join(bin_dir, "armv7a-linux-androideabi24-clang")
    x86_cc = os.path.join(bin_dir, "i686-linux-android24-clang")

    src_path = os.path.join(tmpdir, "demo_jni.c")
    with open(src_path, "w") as f:
        f.write(DEMO_JNI_C)

    arm_so = os.path.join(tmpdir, "libdemo_jni_arm.so")
    x86_so = os.path.join(tmpdir, "libdemo_jni_x86.so")

    for cc, out_so in [(arm_cc, arm_so), (x86_cc, x86_so)]:
        subprocess.run(
            [cc, "-shared", "-fPIC", "-O2", "-Wall", "-Wextra", src_path, "-llog", "-o", out_so],
            check=True,
        )
    return arm_so, x86_so


# ---------------------------------------------------------------------------
# Minimal Android API 25 Compile-Only Stubs (classpath for javac only)
# ---------------------------------------------------------------------------

ANDROID_STUBS = {
    "android/os/Build.java": '''
package android.os;
public class Build {
    public static String MANUFACTURER;
    public static String BRAND;
    public static String MODEL;
    public static String DEVICE;
    public static String CPU_ABI;
    public static class VERSION {
        public static int SDK_INT;
        public static String RELEASE;
        public static String CODENAME;
    }
}
''',
    "android/os/Bundle.java": '''
package android.os;
public class Bundle {
    public void putString(String k, String v) {}
    public String getString(String k) { return null; }
    public void putInt(String k, int v) {}
    public int getInt(String k, int def) { return def; }
}
''',
    "android/content/SharedPreferences.java": '''
package android.content;
public interface SharedPreferences {
    String getString(String key, String defValue);
    int getInt(String key, int defValue);
    Editor edit();
    interface Editor {
        Editor putString(String key, String value);
        Editor putInt(String key, int value);
        void apply();
        boolean commit();
    }
}
''',
    "android/content/Context.java": '''
package android.content;
public class Context {
    public String getPackageName() { return null; }
    public SharedPreferences getSharedPreferences(String name, int mode) { return null; }
}
''',
    "android/view/View.java": '''
package android.view;
import android.content.Context;
public class View {
    public View(Context ctx) {}
    public void setPadding(int l, int t, int r, int b) {}
    public void setBackgroundColor(int color) {}
    public void setId(int id) {}
    public void setOnClickListener(OnClickListener l) {}
    public interface OnClickListener {
        void onClick(View v);
    }
}
''',
    "android/widget/LinearLayout.java": '''
package android.widget;
import android.content.Context;
import android.view.View;
public class LinearLayout extends View {
    public static final int HORIZONTAL = 0;
    public static final int VERTICAL = 1;
    public LinearLayout(Context ctx) { super(ctx); }
    public void setOrientation(int orientation) {}
    public void addView(View child) {}
}
''',
    "android/widget/TextView.java": '''
package android.widget;
import android.content.Context;
import android.view.View;
public class TextView extends View {
    public TextView(Context ctx) { super(ctx); }
    public void setText(CharSequence text) {}
    public CharSequence getText() { return ""; }
    public void setHint(CharSequence hint) {}
    public void setTextSize(float size) {}
    public void setTextColor(int color) {}
}
''',
    "android/widget/Button.java": '''
package android.widget;
import android.content.Context;
public class Button extends TextView {
    public Button(Context ctx) { super(ctx); }
}
''',
    "android/widget/EditText.java": '''
package android.widget;
import android.content.Context;
public class EditText extends TextView {
    public EditText(Context ctx) { super(ctx); }
}
''',
    "android/widget/Toast.java": '''
package android.widget;
import android.content.Context;
public class Toast {
    public static final int LENGTH_SHORT = 0;
    public static final int LENGTH_LONG = 1;
    public static Toast makeText(Context ctx, CharSequence text, int duration) { return null; }
    public void show() {}
}
''',
    "android/app/Activity.java": '''
package android.app;
import android.content.Context;
import android.os.Bundle;
import android.view.View;
public class Activity extends Context {
    protected void onCreate(Bundle savedInstanceState) {}
    protected void onResume() {}
    protected void onPause() {}
    protected void onDestroy() {}
    public void setContentView(View view) {}
    public void setTitle(CharSequence title) {}
    public void finish() {}
}
''',
    "android/util/Log.java": '''
package android.util;
public class Log {
    public static int d(String tag, String msg) { return 0; }
    public static int i(String tag, String msg) { return 0; }
    public static int w(String tag, String msg) { return 0; }
    public static int e(String tag, String msg) { return 0; }
}
''',
    "com/google/android/gms/common/GoogleApiAvailability.java": '''
package com.google.android.gms.common;
import android.content.Context;
public class GoogleApiAvailability {
    public static GoogleApiAvailability getInstance() { return null; }
    public int isGooglePlayServicesAvailable(Context ctx) { return 0; }
}
''',
}


# ---------------------------------------------------------------------------
# Sample APK #1: com.bb10.android7.demo ("Android 7.1.2 Demo")
# ---------------------------------------------------------------------------

DEMO_APP_JAVA = {
    "com/bb10/android7/demo/MainActivity.java": '''
package com.bb10.android7.demo;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;
import com.google.android.gms.common.GoogleApiAvailability;

public class MainActivity extends Activity {
    public int clickCount = 0;
    public int lastJniResult = 0;
    public boolean jniLoaded = false;
    public TextView headerView;
    public TextView counterView;
    public Button actionButton;
    public EditText inputEdit;
    public TextView statusView;

    public native int nativeCompute(int count);
    public native String nativeFormatBanner(int count);

    public int runNativeOrFallback(int n) {
        try {
            return nativeCompute(n);
        } catch (UnsatisfiedLinkError e) {
            return n * 7 + 25;
        }
    }

    public String getBannerOrFallback(int n, int val) {
        try {
            return nativeFormatBanner(n);
        } catch (UnsatisfiedLinkError e) {
            return "ART Fallback: count=" + n + " -> " + val;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setTitle("Android 7.1.2 Demo");

        try {
            System.loadLibrary("demo_jni");
            jniLoaded = true;
        } catch (UnsatisfiedLinkError e) {
            jniLoaded = false;
        }

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(24, 24, 24, 24);
        root.setBackgroundColor(0xFF121821);

        headerView = new TextView(this);
        headerView.setText("Android " + Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + ")");
        headerView.setTextSize(24.0f);
        headerView.setTextColor(0xFF4DD0E1);
        root.addView(headerView);

        counterView = new TextView(this);
        counterView.setText("Clicks: 0 | Ready (" + (jniLoaded ? "JNI 1.6 Live" : "ART VM") + ")");
        counterView.setTextSize(18.0f);
        counterView.setTextColor(0xFFFFFFFF);
        root.addView(counterView);

        actionButton = new Button(this);
        actionButton.setText("Tap +1 & Call JNI");
        actionButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                clickCount = clickCount + 1;
                lastJniResult = runNativeOrFallback(clickCount);
                String banner = getBannerOrFallback(clickCount, lastJniResult);
                String typed = inputEdit.getText().toString();
                if (typed.length() > 0) {
                    counterView.setText("Clicks: " + clickCount + " | " + banner + " | Note: " + typed);
                } else {
                    counterView.setText("Clicks: " + clickCount + " | " + banner);
                }
                Toast.makeText(MainActivity.this, "JNI Result = " + lastJniResult, Toast.LENGTH_SHORT).show();
                Log.i("SampleApi25", "onClick count=" + clickCount + " jni=" + lastJniResult);
            }
        });
        root.addView(actionButton);

        inputEdit = new EditText(this);
        inputEdit.setHint("Type on Passport QWERTY...");
        root.addView(inputEdit);

        int gms = GoogleApiAvailability.getInstance().isGooglePlayServicesAvailable(this);
        statusView = new TextView(this);
        statusView.setText("Device: " + Build.MANUFACTURER + " " + Build.MODEL
                + " | GMS=" + gms + " | Codename=" + Build.VERSION.CODENAME);
        statusView.setTextSize(14.0f);
        statusView.setTextColor(0xFF90A4AE);
        root.addView(statusView);

        setContentView(root);
        Log.i("SampleApi25", "MainActivity.onCreate complete API=" + Build.VERSION.SDK_INT);
    }
}
''',
}


# ---------------------------------------------------------------------------
# Sample APK #2: com.bb10.android7.notes ("BB10 Notes", multi-dex: classes.dex + classes2.dex)
# ---------------------------------------------------------------------------

NOTES_DEX1_JAVA = {
    "com/bb10/android7/notes/NotesActivity.java": '''
package com.bb10.android7.notes;

import android.app.Activity;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

public class NotesActivity extends Activity {
    public int calcTotal = 0;
    public EditText noteInput;
    public TextView savedView;
    public TextView calcView;
    public Button saveBtn;
    public Button calcBtn;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setTitle("BB10 Notes");

        SharedPreferences prefs = getSharedPreferences("bb10_notes", 0);
        String prevNote = prefs.getString("last_note", "(empty)");
        calcTotal = prefs.getInt("calc_total", 0);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(24, 24, 24, 24);
        root.setBackgroundColor(0xFF1A1625);

        TextView title = new TextView(this);
        title.setText("BB10 Notes & Calc (Android " + Build.VERSION.RELEASE + ")");
        title.setTextSize(22.0f);
        title.setTextColor(0xFFFFCA28);
        root.addView(title);

        noteInput = new EditText(this);
        noteInput.setHint("Write a note with Passport keyboard...");
        root.addView(noteInput);

        saveBtn = new Button(this);
        saveBtn.setText("Save Note");
        saveBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                String txt = noteInput.getText().toString();
                if (txt.length() == 0) {
                    txt = "Quick note #" + (calcTotal + 1);
                }
                String formatted = NotesHelper.formatNote(txt);
                SharedPreferences sp = getSharedPreferences("bb10_notes", 0);
                sp.edit().putString("last_note", formatted).apply();
                savedView.setText("Saved: " + formatted);
                Toast.makeText(NotesActivity.this, "Note saved!", Toast.LENGTH_SHORT).show();
                Log.i("BB10Notes", "Saved note: " + formatted);
            }
        });
        root.addView(saveBtn);

        savedView = new TextView(this);
        savedView.setText("Saved: " + prevNote);
        savedView.setTextSize(16.0f);
        savedView.setTextColor(0xFFE0E0E0);
        root.addView(savedView);

        calcBtn = new Button(this);
        calcBtn.setText("Add +10 (Multi-DEX Calc)");
        calcBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                calcTotal = NotesHelper.addAndScale(calcTotal, 10);
                SharedPreferences sp = getSharedPreferences("bb10_notes", 0);
                sp.edit().putInt("calc_total", calcTotal).apply();
                calcView.setText("Calc Total: " + calcTotal);
            }
        });
        root.addView(calcBtn);

        calcView = new TextView(this);
        calcView.setText("Calc Total: " + calcTotal);
        calcView.setTextSize(18.0f);
        calcView.setTextColor(0xFF81C784);
        root.addView(calcView);

        setContentView(root);
    }
}
''',
}

NOTES_DEX2_JAVA = {
    "com/bb10/android7/notes/NotesHelper.java": '''
package com.bb10.android7.notes;

public class NotesHelper {
    public static String formatNote(String raw) {
        return "[API25] " + raw.trim();
    }

    public static int addAndScale(int base, int delta) {
        return base + delta;
    }
}
''',
}


def compile_java_to_dex(tmpdir: str, stubs_classes_dir: str, java_sources: dict,
                        extra_cp_dir: str, out_dex_dir: str) -> str:
    src_dir = os.path.join(tmpdir, "src_" + os.path.basename(out_dex_dir))
    cls_dir = os.path.join(tmpdir, "cls_" + os.path.basename(out_dex_dir))
    os.makedirs(src_dir, exist_ok=True)
    os.makedirs(cls_dir, exist_ok=True)
    os.makedirs(out_dex_dir, exist_ok=True)

    src_files = []
    for rel, code in java_sources.items():
        p = os.path.join(src_dir, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(code)
        src_files.append(p)

    cp = stubs_classes_dir
    if extra_cp_dir:
        cp = cp + os.pathsep + extra_cp_dir

    subprocess.run(
        ["javac", "--release", "8", "-cp", cp, "-d", cls_dir] + src_files,
        check=True,
    )

    class_files = []
    for root, _, files in os.walk(cls_dir):
        for fn in sorted(files):
            if fn.endswith(".class"):
                class_files.append(os.path.join(root, fn))

    d8 = find_d8()
    subprocess.run(
        [d8, "--min-api", "24", "--output", out_dex_dir] + class_files,
        check=True,
    )
    dex_path = os.path.join(out_dex_dir, "classes.dex")
    if not os.path.isfile(dex_path):
        raise RuntimeError(f"d8 did not produce {dex_path}")
    return dex_path, cls_dir


def main():
    os.makedirs(DIST_DIR, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="bb10_apk_build_") as tmpdir:
        # 1. Compile Android compile-only stubs once
        stubs_src = os.path.join(tmpdir, "stubs_src")
        stubs_cls = os.path.join(tmpdir, "stubs_cls")
        os.makedirs(stubs_cls, exist_ok=True)
        stub_files = []
        for rel, code in ANDROID_STUBS.items():
            p = os.path.join(stubs_src, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as f:
                f.write(code)
            stub_files.append(p)
        subprocess.run(["javac", "--release", "8", "-d", stubs_cls] + stub_files, check=True)

        # 2. Build real NDK API 24 ARMv7 + x86 libdemo_jni.so
        arm_so, x86_so = build_demo_jni_libs(tmpdir)

        # 3. Build Sample APK #1: dist/sample-api25-app.apk
        demo_dex, _ = compile_java_to_dex(
            tmpdir, stubs_cls, DEMO_APP_JAVA, None, os.path.join(tmpdir, "dex_demo")
        )
        demo_arsc = build_resources_arsc(
            "com.bb10.android7.demo",
            [
                ("app_name", "Android 7.1.2 Demo"),
                ("app_subtitle", "BB10 Native ART + JNI 1.6"),
            ],
        )
        demo_manifest = build_axml_manifest(
            package_name="com.bb10.android7.demo",
            version_code=25,
            version_name="7.1.2-demo",
            min_sdk=24,
            target_sdk=25,
            label_res_id=0x7F010000,
            main_activity=".MainActivity",
            permissions=[
                "android.permission.INTERNET",
                "android.permission.WRITE_EXTERNAL_STORAGE",
            ],
        )

        demo_apk_path = os.path.join(DIST_DIR, "sample-api25-app.apk")
        with zipfile.ZipFile(demo_apk_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("AndroidManifest.xml", demo_manifest)
            zf.writestr("resources.arsc", demo_arsc, compress_type=zipfile.ZIP_STORED)
            zf.write(demo_dex, "classes.dex")
            zf.write(arm_so, "lib/armeabi-v7a/libdemo_jni.so")
            zf.write(x86_so, "lib/x86/libdemo_jni.so")
            zf.writestr("assets/app_info.txt", "BB10 Android 7.1.2 (API 25) Sample App\n")

        # 4. Build Sample APK #2: dist/bb10-notes-api25.apk (multi-dex: classes.dex + classes2.dex!)
        notes_dex2, notes_helper_cls = compile_java_to_dex(
            tmpdir, stubs_cls, NOTES_DEX2_JAVA, None, os.path.join(tmpdir, "dex_notes2")
        )
        notes_dex1, _ = compile_java_to_dex(
            tmpdir, stubs_cls, NOTES_DEX1_JAVA, notes_helper_cls, os.path.join(tmpdir, "dex_notes1")
        )
        notes_arsc = build_resources_arsc(
            "com.bb10.android7.notes",
            [
                ("app_name", "BB10 Notes"),
            ],
        )
        notes_manifest = build_axml_manifest(
            package_name="com.bb10.android7.notes",
            version_code=10,
            version_name="1.0-api25",
            min_sdk=24,
            target_sdk=25,
            label_res_id=0x7F010000,
            main_activity=".NotesActivity",
            permissions=[
                "android.permission.WRITE_EXTERNAL_STORAGE",
            ],
        )

        notes_apk_path = os.path.join(DIST_DIR, "bb10-notes-api25.apk")
        with zipfile.ZipFile(notes_apk_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("AndroidManifest.xml", notes_manifest)
            zf.writestr("resources.arsc", notes_arsc, compress_type=zipfile.ZIP_STORED)
            zf.write(notes_dex1, "classes.dex")
            zf.write(notes_dex2, "classes2.dex")
            zf.writestr("assets/readme.txt", "BB10 Notes Multi-DEX Android 7.1.2 App\n")

        # Verify DEX headers emitted by d8
        with open(demo_dex, "rb") as f:
            hdr = f.read(8)
        print(f"Built {demo_apk_path} ({os.path.getsize(demo_apk_path)} bytes, dex={hdr!r})")
        print(f"Built {notes_apk_path} ({os.path.getsize(notes_apk_path)} bytes, multi-dex)")


if __name__ == "__main__":
    main()
