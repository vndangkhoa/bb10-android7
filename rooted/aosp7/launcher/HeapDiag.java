package org.bb10.aosp7;

import java.lang.reflect.Method;

/**
 * One-shot heap diagnostics: logs live instance counts for suspect classes after a full GC
 * and writes an hprof so the retained set can be analysed on the host.
 */
final class HeapDiag {
    private static boolean sDone = false;

    private static final String[] CLASSES = {
        "android.graphics.Bitmap", "[B", "[I", "[C", "java.lang.String",
        "android.view.View", "android.view.ViewRootImpl", "android.app.Activity",
        "android.view.Surface", "android.graphics.SurfaceTexture",
        "android.graphics.drawable.Drawable", "android.graphics.drawable.BitmapDrawable",
        "android.graphics.Canvas", "android.graphics.Paint", "android.graphics.Path",
        "android.text.StaticLayout", "android.text.DynamicLayout", "android.os.Message",
        "java.lang.Thread", "android.widget.ImageView", "android.widget.TextView",
        "android.graphics.Picture", "android.graphics.Matrix"
    };

    static void once(String root, ClassLoader appLoader, long used, long max) {
        if (sDone) return;
        sDone = true;
        try {
            System.out.println("HEAP_DIAG begin usedMB=" + (used >> 20) + " maxMB=" + (max >> 20));
            System.gc();
            Runtime rt = Runtime.getRuntime();
            System.out.println("HEAP_DIAG afterGC usedMB="
                    + ((rt.totalMemory() - rt.freeMemory()) >> 20));
            Method count = null;
            try {
                count = Class.forName("dalvik.system.VMDebug")
                        .getDeclaredMethod("countInstancesOfClass", Class.class, boolean.class);
                count.setAccessible(true);
            } catch (Throwable t) {
                System.out.println("HEAP_DIAG no countInstancesOfClass: " + t);
            }
            if (count != null) {
                for (String n : CLASSES) {
                    try {
                        Class<?> c = Class.forName(n, false, appLoader != null ? appLoader : HeapDiag.class.getClassLoader());
                        Object r = count.invoke(null, c, Boolean.FALSE);
                        System.out.println("HEAP_DIAG count " + n + " = " + r);
                    } catch (Throwable t) {
                        System.out.println("HEAP_DIAG count " + n + " failed " + t);
                    }
                }
            }
            String path = root + "/logs/heap.hprof";
            android.os.Debug.dumpHprofData(path);
            System.out.println("HEAP_DIAG hprof written " + path + " bytes=" + new java.io.File(path).length());
        } catch (Throwable t) {
            System.out.println("HEAP_DIAG failed " + t);
        }
    }
}
