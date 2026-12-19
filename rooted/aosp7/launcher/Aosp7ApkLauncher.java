package org.bb10.aosp7;

import android.app.Activity;
import android.app.ActivityThread;
import android.app.Application;
import android.app.Instrumentation;
import android.content.ComponentName;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageParser;
import android.content.pm.PackageUserState;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Rect;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.MessageQueue;
import android.os.SystemClock;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.view.ViewRootImpl;
import android.view.ViewTreeObserver;
import android.view.Window;
import android.view.WindowManager;

import dalvik.system.PathClassLoader;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Launches a real Android APK directly on AOSP 7.1.2 (ART + Framework + Skia) on BB10 Passport
 * and renders/interacts live via QnxScreenBridge (/usr/lib/libscreen.so.1).
 */
public final class Aosp7ApkLauncher {
    private static final int DEFAULT_WIDTH = 1440;
    private static final boolean DEBUG_VIEWS = "1".equals(System.getenv("AOSP7_DEBUG_VIEWS"));
    private static final int DEFAULT_HEIGHT = 1440;
    private static final int DEFAULT_DENSITY_DPI = 480;
    private static QnxScreenBridge sScreen = null;
    private static volatile boolean sCrashed = false;
    private static int sTimingLogs = 0;
    private static int sVideoTimingLogs = 0;
    private static int sFrameLogCounter = 0;
    private static int sFpsFrames = 0;
    private static long sFpsWindowStartMs = 0;
    private static double sLastFps = 0.0;
    private static Object sAttachInfo = null;
    private static Object sViewRoot = null;
    private static Field sViewScrollChangedField = null;
    private static Method sVtoDispatchScrollChanged = null;
    private static boolean sVtoLayoutWarned = false;
    private static boolean sVtoPreDrawWarned = false;
    private static int sMoveDiagCount = 0;
    private static int sScrollDiag = 0;
    private static int sChainDiag = 0;
    private static boolean sChainPending = false;
    private static Field sFirstTouchTargetField = null;
    private static Field sTouchTargetChildField = null;
    private static boolean sChainWarned = false;
    private static long sPrewarmLaunchMs = 0;
    private static String sLastVideoGeomKey = "";
    private static final int[] sGeomLoc = new int[2];
    private static int sStripLayerLogs = 0;

    private static native boolean nativeLaunchRequested();
    private static native void nativeSetHostState(int s);

    private static QnxScreenBridge openScreenWindow(String title, String fallbackName) {
        QnxScreenBridge s = new QnxScreenBridge(0, 0, title != null ? title : fallbackName);
        if (s.isValid()) {
            sScreen = s;
            System.out.println("SCREEN_WINDOW_OK size=" + s.getWidth() + "x" + s.getHeight());
            return s;
        }
        System.out.println("SCREEN_WINDOW_WARN handle=0 (continuing headless)");
        return null;
    }

    public static void main(String[] args) throws Exception {
        final long tStart = System.currentTimeMillis();
        String apkPath = null;
        String overrideActivity = null;
        String dumpPng = null;
        String tapDumpPng = null;
        String tapArg = null;
        String title = null;
        int durationMs = 2500;
        int captureMs = 0;
        boolean useScreen = true;
        boolean prewarm = false;

        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if ("--activity".equals(a) && i + 1 < args.length) {
                overrideActivity = args[++i];
            } else if ("--apk".equals(a) && i + 1 < args.length) {
                apkPath = args[++i];
            } else if (("--dump-png".equals(a) || "--screenshot".equals(a)) && i + 1 < args.length) {
                dumpPng = args[++i];
            } else if ("--tap-dump-png".equals(a) && i + 1 < args.length) {
                tapDumpPng = args[++i];
            } else if ("--tap".equals(a) && i + 1 < args.length) {
                tapArg = args[++i];
            } else if (("--duration".equals(a) || "--wait-ms".equals(a)) && i + 1 < args.length) {
                durationMs = Integer.parseInt(args[++i]);
            } else if ("--capture-ms".equals(a) && i + 1 < args.length) {
                captureMs = Integer.parseInt(args[++i]);
            } else if ("--title".equals(a) && i + 1 < args.length) {
                title = args[++i];
            } else if ("--no-screen".equals(a)) {
                useScreen = false;
            } else if ("--prewarm".equals(a)) {
                prewarm = true;
            } else if (!a.startsWith("--") && apkPath == null) {
                apkPath = a;
            }
        }
        if (dumpPng != null && captureMs == 0 && durationMs >= 3000) {
            captureMs = 1500;
        }
        try {
            android.os.SystemProperties.set("debug.choreographer.vsync", "false");
        } catch (Throwable ignored) {}

        if (apkPath == null) {
            System.err.println("Usage: aosp7-launch <apk-path> [--activity <cls>] [--dump-png <path>] [--tap x,y] [--tap-dump-png <path>] [--duration ms] [--no-screen]");
            System.exit(2);
        }

        File apkFile = new File(apkPath);
        if (!apkFile.isFile()) {
            System.err.println("ERROR: APK not found: " + apkPath);
            System.exit(2);
        }

        if (Looper.getMainLooper() == null) {
            Looper.prepareMainLooper();
        }
        final Looper mainLooper = Looper.myLooper();

        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            @Override
            public void uncaughtException(Thread t, Throwable e) {
                System.err.println("UNCAUGHT in " + t.getName() + ": " + e);
                e.printStackTrace(System.err);
                System.err.flush();
                // Let the main thread tear down the QNX screen window cleanly;
                // destroying/exiting from a worker thread can wedge the device.
                sCrashed = true;
            }
        });

        Aosp7HostContext.installHostSystemSingletons();

        // 1. Open QNX Screen window (or headless 1440x1440)
        QnxScreenBridge screen = null;
        int winW = DEFAULT_WIDTH;
        int winH = DEFAULT_HEIGHT;
        if (prewarm) {
            System.out.println("PREWARM_START apk=" + apkPath);
        } else if (useScreen) {
            screen = openScreenWindow(title, apkFile.getName());
            if (screen != null) {
                winW = screen.getWidth();
                winH = screen.getHeight();
            }
        }

        // 2. Parse APK manifest with AOSP 7.1.2 PackageParser
        Aosp7HostContext.setWindowSize(winW, winH);
        int baseDpi = DEFAULT_DENSITY_DPI;
        String envDpi = System.getenv("AOSP7_DPI");
        if (envDpi != null && envDpi.length() > 0) {
            try { baseDpi = Integer.parseInt(envDpi.trim()); } catch (Throwable ignored) {}
        }
        int effDpi = Math.max(160, (int) Math.round(baseDpi * (winW / 1440.0)));
        PackageParser parser = new PackageParser();
        DisplayMetrics dm = new DisplayMetrics();
        dm.widthPixels = winW;
        dm.heightPixels = winH;
        dm.noncompatWidthPixels = winW;
        dm.noncompatHeightPixels = winH;
        dm.densityDpi = effDpi;
        dm.noncompatDensityDpi = effDpi;
        dm.density = effDpi / 160f;
        dm.noncompatDensity = dm.density;
        dm.scaledDensity = dm.density;
        dm.noncompatScaledDensity = dm.density;
        dm.xdpi = 453f;
        dm.ydpi = 453f;
        parser.setSeparateProcesses(new String[0]);

        PackageParser.Package pkg = parser.parsePackage(apkFile, 0);
        if (pkg == null) {
            throw new IllegalStateException("PackageParser returned null for " + apkPath);
        }

        String pkgName = pkg.packageName;
        String rootBase = System.getenv("ANDROID_ROOT");
        if (rootBase == null || rootBase.length() == 0) {
            rootBase = "/var/bb10-android7-root/aosp7";
        }
        File dataDir = new File(rootBase + "/data/apps/" + pkgName);
        File nativeLibDir = new File(dataDir, "lib");
        dataDir.mkdirs();
        nativeLibDir.mkdirs();

        ApplicationInfo appInfo = pkg.applicationInfo;
        appInfo.sourceDir = apkFile.getAbsolutePath();
        appInfo.publicSourceDir = apkFile.getAbsolutePath();
        appInfo.dataDir = dataDir.getAbsolutePath();
        appInfo.nativeLibraryDir = nativeLibDir.getAbsolutePath();
        appInfo.processName = pkgName;
        if (appInfo.uid == 0) {
            appInfo.uid = 10000;
        }

        PackageInfo pkgInfo = PackageParser.generatePackageInfo(
                pkg, null, 0x0000008F /* GET_ACTIVITIES|RECEIVERS|SERVICES|PROVIDERS|META_DATA */,
                System.currentTimeMillis(), System.currentTimeMillis(),
                Collections.<String>emptySet(), new PackageUserState());
        if (pkgInfo == null) {
            pkgInfo = new PackageInfo();
            pkgInfo.packageName = pkgName;
            pkgInfo.applicationInfo = appInfo;
            pkgInfo.versionName = pkg.mVersionName;
            pkgInfo.versionCode = pkg.mVersionCode;
        }

        int extractedLibs = extractNativeLibs(apkFile, nativeLibDir);

        // 3. Pick launcher Activity
        PackageParser.Activity targetActParsed = pickActivity(pkg, overrideActivity);
        String activityClassName = (overrideActivity != null)
                ? overrideActivity
                : (targetActParsed != null ? targetActParsed.className : null);
        if (activityClassName == null) {
            throw new IllegalStateException("No launchable Activity found in " + apkPath);
        }

        ActivityInfo actInfo = (targetActParsed != null && targetActParsed.info != null)
                ? targetActParsed.info
                : new ActivityInfo();
        actInfo.packageName = pkgName;
        actInfo.name = activityClassName;
        actInfo.applicationInfo = appInfo;

        System.out.println("APK_PARSED pkg=" + pkgName
                + " sdk=" + Build.VERSION.SDK_INT
                + " minSdk=" + appInfo.minSdkVersion
                + " targetSdk=" + appInfo.targetSdkVersion
                + " activity=" + activityClassName
                + " nativeLibs=" + extractedLibs);
        System.out.println("STARTUP_TIMING phase=pkg ms=" + (System.currentTimeMillis() - tStart));

        // 4. AssetManager + Resources + Display
        AssetManager assets = new AssetManager();
        int cookie = assets.addAssetPath(apkFile.getAbsolutePath());
        if (cookie == 0) {
            throw new IllegalStateException("AssetManager.addAssetPath failed for " + apkPath);
        }
        Configuration cfg = new Configuration();
        cfg.setToDefaults();
        cfg.setLocale(Locale.US);
        cfg.densityDpi = effDpi;
        cfg.screenWidthDp = (int) (winW / dm.density);
        cfg.screenHeightDp = (int) (winH / dm.density);
        cfg.smallestScreenWidthDp = Math.min(cfg.screenWidthDp, cfg.screenHeightDp);

        Resources resources = new Resources(assets, dm, cfg);
        // GMS common aborts when the host manifest omits this tag; synthesize it
        // from the app's own bundled google_play_services_version resource.
        int gmsResId = resources.getIdentifier("google_play_services_version", "integer", pkgName);
        if (gmsResId != 0) {
            if (appInfo.metaData == null) appInfo.metaData = new android.os.Bundle();
            if (!appInfo.metaData.containsKey("com.google.android.gms.version")) {
                appInfo.metaData.putInt("com.google.android.gms.version",
                        resources.getInteger(gmsResId));
            }
        }
        Display display = Aosp7HostContext.installPassportDisplay(winW, winH, effDpi);

        // 5. ClassLoader for APK DEX (ART PathClassLoader supports multi-dex classes2.dex natively)
        String dexSearchPath = apkFile.getAbsolutePath();
        ClassLoader baseParent = Aosp7ApkLauncher.class.getClassLoader();
        PathClassLoader appClassLoader = new PathClassLoader(
                dexSearchPath, nativeLibDir.getAbsolutePath(), baseParent);

        Aosp7HostContext hostCtx = new Aosp7HostContext(
                pkg, appInfo, pkgInfo, assets, resources, appClassLoader,
                dataDir, mainLooper, display);
        Aosp7HostContext.installAccessibilityAndImm(hostCtx, mainLooper);

        // Apply Activity/App theme
        int themeRes = actInfo.getThemeResource();
        if (themeRes != 0) {
            hostCtx.setTheme(themeRes);
        } else if (appInfo.theme != 0) {
            hostCtx.setTheme(appInfo.theme);
        }

        // 6. Initialize Application
        Instrumentation instrumentation = new Instrumentation();
        Application app;
        if (appInfo.className != null && appInfo.className.length() > 0) {
            try {
                Class<?> appCls = appClassLoader.loadClass(appInfo.className);
                app = (Application) appCls.newInstance();
            } catch (Throwable t) {
                System.out.println("APP_CUSTOM_WARN cls=" + appInfo.className + " err=" + t);
                app = new Application();
            }
        } else {
            app = new Application();
        }
        Method appAttach = ContextWrapper.class.getDeclaredMethod("attachBaseContext", Context.class);
        appAttach.setAccessible(true);
        appAttach.invoke(app, hostCtx);
        hostCtx.setApplicationContext(app);
        try {
            Class<ActivityThread> atCls = ActivityThread.class;
            Constructor<ActivityThread> atCtor = atCls.getDeclaredConstructor();
            atCtor.setAccessible(true);
            ActivityThread at = atCtor.newInstance();
            Class<?> abdCls = Class.forName("android.app.ActivityThread$AppBindData");
            Constructor<?> abdCtor = abdCls.getDeclaredConstructor();
            abdCtor.setAccessible(true);
            Object abd = abdCtor.newInstance();
            String procName = (appInfo.processName != null) ? appInfo.processName : pkgName;
            Field fProc = abdCls.getDeclaredField("processName");
            fProc.setAccessible(true);
            fProc.set(abd, procName);
            Field fAbdAppInfo = abdCls.getDeclaredField("appInfo");
            fAbdAppInfo.setAccessible(true);
            fAbdAppInfo.set(abd, appInfo);
            Field fAbdCfg = abdCls.getDeclaredField("config");
            fAbdCfg.setAccessible(true);
            fAbdCfg.set(abd, cfg);
            Field fAbdProv = abdCls.getDeclaredField("providers");
            fAbdProv.setAccessible(true);
            fAbdProv.set(abd, Collections.emptyList());
            Field fBound = atCls.getDeclaredField("mBoundApplication");
            fBound.setAccessible(true);
            fBound.set(at, abd);
            Field fInitApp = atCls.getDeclaredField("mInitialApplication");
            fInitApp.setAccessible(true);
            fInitApp.set(at, app);
            try {
                Field fAllApps = atCls.getDeclaredField("mAllApplications");
                fAllApps.setAccessible(true);
                Object allAppsObj = fAllApps.get(at);
                if (allAppsObj instanceof java.util.List) {
                    @SuppressWarnings("unchecked")
                    java.util.List<Application> allApps = (java.util.List<Application>) allAppsObj;
                    allApps.add(app);
                }
            } catch (Throwable ignored) {}
            Field fInst = atCls.getDeclaredField("mInstrumentation");
            fInst.setAccessible(true);
            fInst.set(at, instrumentation);
            Field fCur = atCls.getDeclaredField("sCurrentActivityThread");
            fCur.setAccessible(true);
            fCur.set(null, at);
        } catch (Throwable t) {
            System.out.println("WARN ActivityThread init: " + t);
        }
        try {
            app.onCreate();
        } catch (Throwable t) {
            System.out.println("APP_ONCREATE_WARN err=" + t);
            t.printStackTrace(System.out);
        }
        System.out.println("STARTUP_TIMING phase=app ms=" + (System.currentTimeMillis() - tStart));

        // 7. Instantiate & attach Activity (support in-package activity hops)
        final Activity[] activeAct = new Activity[]{
                startActivityInstance(
                        appClassLoader, activityClassName, hostCtx, instrumentation, app,
                        actInfo, pkgName, cfg)
        };
        System.out.println("STARTUP_TIMING phase=act ms=" + (System.currentTimeMillis() - tStart));
        final View[] activeDecor = new View[]{ activeAct[0].getWindow().getDecorView() };
        Bitmap frameBmp = Bitmap.createBitmap(winW, winH, Bitmap.Config.ARGB_8888);
        frameBmp.setHasAlpha(false);
        Canvas cpuCanvas = new Canvas(frameBmp);
        Canvas activeCanvas = cpuCanvas;
        Canvas gpuInitCanvas = createGpuCanvas(screen, effDpi);
        if (gpuInitCanvas != null) {
            activeCanvas = gpuInitCanvas;
            if (dumpPng == null && frameBmp != null && !frameBmp.isRecycled()) {
                frameBmp.recycle();
                frameBmp = null;
                cpuCanvas = null;
            }
        }
        final String finalPkgName = pkgName;
        final PackageParser.Package finalPkg = pkg;
        final ClassLoader finalAppLoader = appClassLoader;
        final Aosp7HostContext finalHostCtx = hostCtx;
        final Instrumentation finalInst = instrumentation;
        final Application finalApp = app;
        final Configuration finalCfg = cfg;
        final int[] actHops = new int[]{0};

        hostCtx.setActivityStarter(new Aosp7HostContext.ActivityStarter() {
            @Override
            public void startActivity(Intent intent) {
                System.out.println("ACTIVITY_START_REQUESTED intent=" + intent);
                if (intent == null || actHops[0] >= 4) return;
                ComponentName cn = intent.getComponent();
                String nextCls = (cn != null && finalPkgName.equals(cn.getPackageName()))
                        ? cn.getClassName() : null;
                if (nextCls == null || nextCls.equals(activeAct[0].getClass().getName())) return;
                try {
                    actHops[0]++;
                    ActivityInfo nextInfo = new ActivityInfo();
                    nextInfo.packageName = finalPkgName;
                    nextInfo.name = nextCls;
                    nextInfo.applicationInfo = finalHostCtx.getApplicationInfo();
                    for (PackageParser.Activity a : finalPkg.activities) {
                        if (a.className.equals(nextCls) && a.info != null) {
                            nextInfo = a.info;
                            break;
                        }
                    }
                    Activity nextAct = startActivityInstance(
                            finalAppLoader, nextCls, finalHostCtx, finalInst, finalApp,
                            nextInfo, finalPkgName, finalCfg);
                    activeAct[0] = nextAct;
                    activeDecor[0] = nextAct.getWindow().getDecorView();
                } catch (Throwable t) {
                    System.out.println("ACTIVITY_START_WARN cls=" + nextCls + " err=" + t);
                    t.printStackTrace(System.out);
                }
            }
        });

        // 8. Measure, Layout & Draw DecorView via Skia into 1440x1440 ARGB_8888 Bitmap
        drainLooperOnce(mainLooper);
        pumpChoreographerOnce();
        attachAndFocus(activeDecor[0], activeAct[0], mainLooper, winW, winH);
        renderFrame(activeDecor[0], activeCanvas, frameBmp, winW, winH, screen, dumpPng, "INITIAL");
        System.out.println("STARTUP_TIMING phase=first_draw ms=" + (System.currentTimeMillis() - tStart));
        long prewarmReadyMs = 0;
        if (prewarm) {
            try {
                System.loadLibrary("bb10_apphost");
            } catch (Throwable t) {
                System.out.println("PREWARM_WARN loadLibrary " + t);
            }
            try { nativeSetHostState(1); } catch (Throwable ignored) {}
            prewarmReadyMs = System.currentTimeMillis();
            System.out.println("PREWARM_READY ms=" + (prewarmReadyMs - tStart));
        }

        // 9. Synthetic tap test if requested
        if (tapArg != null && tapArg.contains(",")) {
            String[] parts = tapArg.split(",");
            float tx = Float.parseFloat(parts[0].trim());
            float ty = Float.parseFloat(parts[1].trim());
            long downTime = SystemClock.uptimeMillis();
            MotionEvent down = MotionEvent.obtain(downTime, downTime, MotionEvent.ACTION_DOWN, tx, ty, 0);
            boolean dHandled = activeDecor[0].dispatchTouchEvent(down);
            down.recycle();
            drainLooperOnce(mainLooper);

            Thread.sleep(40);
            long upTime = SystemClock.uptimeMillis();
            MotionEvent up = MotionEvent.obtain(downTime, upTime, MotionEvent.ACTION_UP, tx, ty, 0);
            boolean uHandled = activeDecor[0].dispatchTouchEvent(up);
            up.recycle();

            long waitEnd = SystemClock.uptimeMillis() + 250;
            while (SystemClock.uptimeMillis() < waitEnd) {
                drainLooperOnce(mainLooper);
                Thread.sleep(20);
            }
            System.out.println("TAP_DISPATCHED x=" + (int) tx + " y=" + (int) ty
                    + " downHandled=" + dHandled + " upHandled=" + uHandled);
            String afterTapPng = (tapDumpPng != null) ? tapDumpPng : dumpPng;
            renderFrame(activeDecor[0], activeCanvas, frameBmp, winW, winH, screen, afterTapPng, "AFTER_TAP");
        }

        // 10. Event loop (touch / keyboard / frame refresh)
        // Choreographer's nativeScheduleVsync is a no-op on QNX; pump doFrame so animations/traversals run.
        Object choreographer = null;
        Method choreographerDoFrame = null;
        try {
            Class<?> choCls = Class.forName("android.view.Choreographer");
            choreographer = choCls.getDeclaredMethod("getInstance").invoke(null);
            choreographerDoFrame = choCls.getDeclaredMethod("doFrame", long.class, int.class);
            choreographerDoFrame.setAccessible(true);
        } catch (Throwable ignored) {}
        int[] ev = new int[5];
        long activeDownTime = 0;
        int downX = 0;
        int downY = 0;
        int lastMoveX = 0;
        int lastMoveY = 0;
        boolean crossedSlop = false;
        int moveCountInGesture = 0;
        long lastEventTime = 0;
        boolean pointerDown = false;
        boolean shiftDown = false;
        boolean shiftOneShot = false;
        boolean shiftUsed = false;
        Handler mainHandler = new Handler(mainLooper);
        Method getRunQueueM = null;
        Method execActionsM = null;
        try {
            getRunQueueM = android.view.ViewRootImpl.class.getDeclaredMethod("getRunQueue");
            getRunQueueM.setAccessible(true);
            execActionsM = Class.forName("android.view.HandlerActionQueue").getDeclaredMethod("executeActions", Handler.class);
            execActionsM.setAccessible(true);
        } catch (Throwable ignored) {}
        long deadline = (durationMs > 0) ? (System.currentTimeMillis() + durationMs) : Long.MAX_VALUE;
        long captureAt = (captureMs > 0) ? (System.currentTimeMillis() + captureMs) : 0;
        int captureCount = 0;
        long lastDirtyRender = 0;
        long lastChoreoMs = 0;
        int lastMaxColors = 0;
        boolean dirty = false;
        int lastVideoFrameGen = android.view.Surface.sBb10VideoFrameGen;
        boolean pendingVideoFrame = false;
        Rect videoClipRect = new Rect();
        int[] videoLoc = new int[2];
        int inputDiagCount = 0;
        boolean prewarmLaunched = false;
        boolean launchPresentPending = false;
        boolean hadPreFetchedEvent = false;
        int idleStreak = 0;
        long lastTrimCheckMs = 0;
        long lastTrimSentMs = 0;
        while (!sCrashed && System.currentTimeMillis() < deadline) {
            if (prewarm && !prewarmLaunched) {
                boolean go;
                try { go = nativeLaunchRequested(); } catch (Throwable t) { go = true; }
                if (go) {
                    prewarmLaunched = true;
                    sPrewarmLaunchMs = System.currentTimeMillis();
                    System.out.println("PREWARM_LAUNCH headlessMs=" + (sPrewarmLaunchMs - prewarmReadyMs));
                    if (useScreen) {
                        screen = openScreenWindow(title, apkFile.getName());
                        Canvas gpu = createGpuCanvas(screen, effDpi);
                        if (gpu != null) {
                            activeCanvas = gpu;
                            if (dumpPng == null && frameBmp != null && !frameBmp.isRecycled()) {
                                frameBmp.recycle();
                                frameBmp = null;
                                cpuCanvas = null;
                            }
                        } else if (frameBmp == null) {
                            frameBmp = Bitmap.createBitmap(winW, winH, Bitmap.Config.ARGB_8888);
                            frameBmp.setHasAlpha(false);
                            cpuCanvas = new Canvas(frameBmp);
                            activeCanvas = cpuCanvas;
                        }
                    }
                    try { nativeSetHostState(2); } catch (Throwable ignored) {}
                    dirty = true;
                    lastDirtyRender = 0;
                    launchPresentPending = true;
                }
            }
            if (getRunQueueM != null && execActionsM != null) {
                try {
                    Object rq = getRunQueueM.invoke(null);
                    if (rq != null) execActionsM.invoke(rq, mainHandler);
                } catch (Throwable ignored) {}
            }
            drainLooperOnce(mainLooper);
            long choreoNowMs = System.currentTimeMillis();
            if (choreographerDoFrame != null && (choreoNowMs - lastChoreoMs) >= 16) {
                lastChoreoMs = choreoNowMs;
                try { choreographerDoFrame.invoke(choreographer, System.nanoTime(), 0); }
                catch (Throwable ignored) {}
            }
            View decor = activeDecor[0];
            boolean hadInput = false;
            boolean immediateRender = false;
            if (screen != null) {
                boolean pendingMove = false;
                int moveX = 0;
                int moveY = 0;
                int r;
                boolean firstEv = true;
                while ((r = (firstEv && hadPreFetchedEvent ? 1 : screen.pollEvent(ev))) > 0) {
                    firstEv = false;
                    hadPreFetchedEvent = false;
                    int type = ev[0];
                    if (type == QnxScreenBridge.SCREEN_EVENT_CLOSE) {
                        deadline = 0;
                        break;
                    } else if (type == QnxScreenBridge.SCREEN_EVENT_MTOUCH_TOUCH) {
                        if (pendingMove) {
                            lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                            dispatchMove(decor, activeDownTime, lastEventTime, moveX, moveY, downY);
                            pendingMove = false;
                        }
                        hadInput = true;
                        activeDownTime = SystemClock.uptimeMillis();
                        lastEventTime = activeDownTime;
                        downX = ev[2];
                        downY = ev[3];
                        lastMoveX = ev[2];
                        lastMoveY = ev[3];
                        crossedSlop = false;
                        moveCountInGesture = 0;
                        MotionEvent me = MotionEvent.obtain(activeDownTime, activeDownTime,
                                MotionEvent.ACTION_DOWN, ev[2], ev[3], 0);
                        me.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
                        boolean handled = false;
                        try { handled = decor.dispatchTouchEvent(me); } catch (Throwable t) {
                            System.out.println("TOUCH_DISPATCH_WARN err=" + t);
                        }
                        sChainPending = true;
                        if (inputDiagCount < 150) {
                            inputDiagCount++;
                            View foc = decor.findFocus();
                            System.out.println("INPUT_MTOUCH_DOWN x=" + ev[2] + " y=" + ev[3]
                                    + " handled=" + handled + " hasWinFocus=" + decor.hasWindowFocus()
                                    + " focus=" + (foc != null ? (foc.getClass().getSimpleName() + "@" + Integer.toHexString(System.identityHashCode(foc))) : "null"));
                        }
                        me.recycle();
                        dirty = true;
                    } else if (type == QnxScreenBridge.SCREEN_EVENT_MTOUCH_MOVE) {
                        hadInput = true;
                        int mx = ev[2];
                        int my = ev[3];
                        if (!crossedSlop && (Math.abs(mx - downX) > 28 || Math.abs(my - downY) > 28)) {
                            crossedSlop = true;
                            lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                            dispatchMove(decor, activeDownTime, lastEventTime, mx, my, downY);
                            lastMoveX = mx;
                            lastMoveY = my;
                            moveCountInGesture++;
                            pendingMove = false;
                        } else if (crossedSlop && (Math.abs(mx - lastMoveX) >= 48 || Math.abs(my - lastMoveY) >= 48)) {
                            lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                            dispatchMove(decor, activeDownTime, lastEventTime, mx, my, downY);
                            lastMoveX = mx;
                            lastMoveY = my;
                            moveCountInGesture++;
                            pendingMove = false;
                        } else {
                            pendingMove = true;
                            moveX = mx;
                            moveY = my;
                        }
                        dirty = true;
                    } else if (type == QnxScreenBridge.SCREEN_EVENT_MTOUCH_RELEASE) {
                        if (pendingMove) {
                            lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                            dispatchMove(decor, activeDownTime, lastEventTime, moveX, moveY, downY);
                            pendingMove = false;
                            moveCountInGesture++;
                        }
                        if (crossedSlop && moveCountInGesture == 1) {
                            lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                            dispatchMove(decor, activeDownTime, lastEventTime, ev[2], ev[3], downY);
                            moveCountInGesture++;
                        }
                        hadInput = true;
                        immediateRender = true;
                        lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                        MotionEvent me = MotionEvent.obtain(activeDownTime, lastEventTime,
                                MotionEvent.ACTION_UP, ev[2], ev[3], 0);
                        me.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
                        try { decor.dispatchTouchEvent(me); } catch (Throwable t) {
                            System.out.println("TOUCH_DISPATCH_WARN err=" + t);
                        }
                        if (getRunQueueM != null && execActionsM != null) {
                            try {
                                Object rq = getRunQueueM.invoke(null);
                                if (rq != null) execActionsM.invoke(rq, mainHandler);
                            } catch (Throwable ignored) {}
                        }
                        drainLooperOnce(mainLooper);
                        View foc = decor.findFocus();
                        if (foc != null && (foc instanceof android.widget.TextView || foc.onCheckIsTextEditor())) {
                            QnxScreenBridge.setVirtualKeyboardVisible(true);
                        }
                        if (inputDiagCount < 150) {
                            inputDiagCount++;
                            System.out.println("INPUT_MTOUCH_UP x=" + ev[2] + " y=" + ev[3]
                                    + " focus=" + (foc != null ? (foc.getClass().getSimpleName() + "@" + Integer.toHexString(System.identityHashCode(foc))) : "null"));
                        }
                        if (Math.abs(ev[3] - downY) > 80 && sScrollDiag < 6) {
                            sScrollDiag++;
                            dumpScrollables(decor);
                        }
                        me.recycle();
                        dirty = true;
                    } else if (type == QnxScreenBridge.SCREEN_EVENT_POINTER) {
                        hadInput = true;
                        boolean isDown = ev[1] != 0;
                        long now = SystemClock.uptimeMillis();
                        float px = Math.max(0, Math.min(winW - 1, ev[2]));
                        float py = Math.max(0, Math.min(winH - 1, ev[3]));
                        int action = -1;
                        if (isDown && !pointerDown) {
                            activeDownTime = now;
                            action = MotionEvent.ACTION_DOWN;
                            pointerDown = true;
                            immediateRender = true;
                        } else if (isDown) {
                            action = MotionEvent.ACTION_MOVE;
                        } else if (pointerDown) {
                            action = MotionEvent.ACTION_UP;
                            pointerDown = false;
                            immediateRender = true;
                        }
                        if (inputDiagCount < 40 && action != MotionEvent.ACTION_MOVE) {
                            inputDiagCount++;
                            System.out.println("INPUT_POINTER btns=" + ev[1] + " x=" + px + " y=" + py + " act=" + action);
                        }
                        if (action >= 0) {
                            MotionEvent me = MotionEvent.obtain(activeDownTime, now, action, px, py, 0);
                            try { decor.dispatchTouchEvent(me); } catch (Throwable t) {
                                System.out.println("PTR_DISPATCH_WARN err=" + t);
                            }
                            me.recycle();
                            dirty = true;
                        }
                    } else if (type == QnxScreenBridge.SCREEN_EVENT_KEYBOARD) {
                        hadInput = true;
                        int keyAction = (ev[1] & 1) != 0 ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP;
                        int sym = ev[4];
                        if (sym == 0 && ev[3] != 0) sym = ev[3];
                        if (sym == 0xF0E1 || sym == 0xF0E2) {
                            if (keyAction == KeyEvent.ACTION_DOWN) {
                                shiftDown = true;
                                shiftUsed = false;
                            } else {
                                shiftDown = false;
                                if (!shiftUsed) {
                                    shiftOneShot = !shiftOneShot;
                                }
                            }
                            continue;
                        }
                        if (keyAction == KeyEvent.ACTION_DOWN) {
                            immediateRender = true;
                            if (shiftDown || shiftOneShot) {
                                shiftUsed = true;
                                if (sym >= 'a' && sym <= 'z') {
                                    sym = sym - 'a' + 'A';
                                }
                                if (!shiftDown) {
                                    shiftOneShot = false;
                                }
                            }
                        }
                        int keyCode = mapQnxKeySym(sym);
                        int meta = (sym >= 'A' && sym <= 'Z') || sym == '_' || sym == '+' || sym == '?' || sym == '"' || sym == ':' || shiftDown
                                ? KeyEvent.META_SHIFT_ON : 0;
                        boolean handled = false;
                        View foc = decor.findFocus();
                        int beforeLen = (foc instanceof android.widget.TextView)
                                ? ((android.widget.TextView) foc).getText().length() : -1;
                        if (keyCode != KeyEvent.KEYCODE_UNKNOWN) {
                            long now = SystemClock.uptimeMillis();
                            KeyEvent ke = new KeyEvent(now, now, keyAction, keyCode, 0, meta,
                                    android.view.KeyCharacterMap.VIRTUAL_KEYBOARD, ev[2]);
                            try { handled = decor.dispatchKeyEvent(ke); } catch (Throwable t) {
                                System.out.println("KEY_DISPATCH_WARN code=" + keyCode + " err=" + t);
                            }
                            if (keyAction == KeyEvent.ACTION_DOWN) dirty = true;
                        } else if (keyAction == KeyEvent.ACTION_DOWN && sym >= 0x20 && sym <= 0x7E) {
                            KeyEvent ke = new KeyEvent(SystemClock.uptimeMillis(),
                                    String.valueOf((char) sym),
                                    android.view.KeyCharacterMap.VIRTUAL_KEYBOARD, 0);
                            try { handled = decor.dispatchKeyEvent(ke); } catch (Throwable t) {
                                System.out.println("KEY_CHAR_WARN err=" + t);
                            }
                            dirty = true;
                        }
                        int afterLen = (foc instanceof android.widget.TextView)
                                ? ((android.widget.TextView) foc).getText().length() : -1;
                        boolean textChanged = (beforeLen >= 0 && afterLen != beforeLen);
                        if (keyAction == KeyEvent.ACTION_DOWN && foc != null && (!handled || (sym >= 0x20 && sym <= 0x7E && !textChanged))) {
                            try {
                                android.view.inputmethod.EditorInfo ei = new android.view.inputmethod.EditorInfo();
                                android.view.inputmethod.InputConnection ic = foc.onCreateInputConnection(ei);
                                if (ic != null) {
                                    if (sym >= 0x20 && sym <= 0x7E) {
                                        handled = ic.commitText(String.valueOf((char) sym), 1);
                                        dirty = true;
                                    } else if (keyCode == KeyEvent.KEYCODE_DEL) {
                                        handled = ic.deleteSurroundingText(1, 0);
                                        dirty = true;
                                    }
                                }
                            } catch (Throwable t) {
                                System.out.println("KEY_IC_WARN err=" + t);
                            }
                        }
                        if (inputDiagCount < 150) {
                            inputDiagCount++;
                            String kcLabel = ((keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z)
                                    || (keyCode >= KeyEvent.KEYCODE_0 && keyCode <= KeyEvent.KEYCODE_9)
                                    || (sym >= 0x20 && sym <= 0x7E))
                                    ? "<printable>" : String.valueOf(keyCode);
                            System.out.println("INPUT_KEY kc=" + kcLabel
                                    + " handled=" + handled + " textLen=" + beforeLen + "->" + afterLen
                                    + " focus=" + (foc != null ? (foc.getClass().getSimpleName() + "@" + Integer.toHexString(System.identityHashCode(foc))) : "null"));
                        }
                    } else if (type != 2 && type != 12 && inputDiagCount < 150) {
                        inputDiagCount++;
                        System.out.println("INPUT_OTHER type=" + type + " e1=" + ev[1] + " e2=" + ev[2] + " e3=" + ev[3] + " e4=" + ev[4]);
                    }
                }
                if (pendingMove) {
                    lastEventTime = Math.max(lastEventTime + 8, SystemClock.uptimeMillis());
                    dispatchMove(decor, activeDownTime, lastEventTime, moveX, moveY, downY);
                    lastMoveX = moveX;
                    lastMoveY = moveY;
                    moveCountInGesture++;
                    pendingMove = false;
                }
            }
            long nowMs = System.currentTimeMillis();
            if ((nowMs - lastTrimCheckMs) >= 1500) {
                lastTrimCheckMs = nowMs;
                Runtime rt = Runtime.getRuntime();
                long maxMem = rt.maxMemory();
                long usedMem = rt.totalMemory() - rt.freeMemory();
                if (maxMem > 0 && (nowMs - lastTrimSentMs) >= 4000) {
                    int level = 0;
                    String lvlName = null;
                    boolean sendLow = false;
                    if (usedMem * 100 >= maxMem * 75) {
                        level = android.content.ComponentCallbacks2.TRIM_MEMORY_COMPLETE;
                        lvlName = "COMPLETE";
                        sendLow = true;
                    } else if (usedMem * 100 >= maxMem * 62) {
                        level = android.content.ComponentCallbacks2.TRIM_MEMORY_MODERATE;
                        lvlName = "MODERATE";
                    }
                    if (level != 0) {
                        lastTrimSentMs = nowMs;
                        System.out.println("MEM_TRIM level=" + lvlName
                                + " usedMB=" + (usedMem / (1024 * 1024))
                                + " maxMB=" + (maxMem / (1024 * 1024)));
                        try { finalApp.onTrimMemory(level); } catch (Throwable ignored) {}
                        if (sendLow) {
                            try { finalApp.onLowMemory(); } catch (Throwable ignored) {}
                        }
                        try {
                            if (activeAct[0] != null) activeAct[0].onTrimMemory(level);
                        } catch (Throwable ignored) {}
                    }
                }
            }
            int curVideoFrameGen = android.view.Surface.sBb10VideoFrameGen;
            if (curVideoFrameGen != lastVideoFrameGen) {
                lastVideoFrameGen = curVideoFrameGen;
                pendingVideoFrame = true;
            }
            boolean fullDraw = (dirty && (immediateRender || nowMs - lastDirtyRender >= 8))
                    || ((decor.isDirty() || decor.isLayoutRequested()) && nowMs - lastDirtyRender >= 16);
            boolean videoOnlyDraw = !fullDraw && pendingVideoFrame && (nowMs - lastDirtyRender >= 16);
            boolean didRender = false;
            if (fullDraw) {
                renderFrame(decor, activeCanvas, frameBmp, winW, winH, screen, null, null, null);
                if (launchPresentPending && screen != null) {
                    launchPresentPending = false;
                    System.out.println("STARTUP_TIMING phase=launch_to_first_draw ms=" + (System.currentTimeMillis() - sPrewarmLaunchMs));
                }
                dirty = false;
                pendingVideoFrame = false;
                lastDirtyRender = nowMs;
                didRender = true;
            } else if (videoOnlyDraw) {
                Rect clipToUse = null;
                if (!(screen != null && screen.isGpuEnabled())) {
                    View vv = android.view.Surface.sBb10LastVideoView;
                    if (vv != null && vv.isAttachedToWindow() && vv.getVisibility() == View.VISIBLE
                            && vv.getWidth() > 0 && vv.getHeight() > 0) {
                        vv.getLocationInWindow(videoLoc);
                        videoClipRect.set(videoLoc[0], videoLoc[1],
                                videoLoc[0] + vv.getWidth(), videoLoc[1] + vv.getHeight());
                        if (videoClipRect.intersect(0, 0, winW, winH)) {
                            clipToUse = videoClipRect;
                        }
                    }
                }
                renderFrame(decor, activeCanvas, frameBmp, winW, winH, screen, null, null, clipToUse);
                dirty = false;
                pendingVideoFrame = false;
                lastDirtyRender = nowMs;
                didRender = true;
            }
            if (captureAt != 0 && System.currentTimeMillis() >= captureAt) {
                Canvas capCanvas = (dumpPng != null) ? cpuCanvas : activeCanvas;
                int distinctCount = renderFrame(decor, capCanvas, frameBmp, winW, winH, screen, dumpPng,
                        captureCount == 0 ? "LIVE" : "TICK");
                if (distinctCount > lastMaxColors) {
                    lastMaxColors = distinctCount;
                    if (captureCount > 0 && DEBUG_VIEWS) {
                        System.out.println("VIEW_TREE root=" + decor.getClass().getName()
                                + " size=" + decor.getWidth() + "x" + decor.getHeight()
                                + " children=" + (decor instanceof ViewGroup ? ((ViewGroup) decor).getChildCount() : -1));
                        dumpView(decor, 0, new int[]{0});
                    }
                }
                captureCount++;
                captureAt = System.currentTimeMillis() + captureMs;
            }
            if (hadInput || didRender) {
                idleStreak = 0;
            } else {
                if (prewarm && screen == null) {
                    Thread.sleep(20);
                } else if (decor.isDirty() || decor.isLayoutRequested() || pendingVideoFrame) {
                    idleStreak = 0;
                    Thread.sleep(2);
                } else if (screen != null) {
                    idleStreak++;
                    long waitMs = (idleStreak > 8) ? 32 : 16;
                    int wr = screen.waitEvent(ev, waitMs);
                    if (wr > 0) {
                        hadPreFetchedEvent = true;
                        idleStreak = 0;
                    }
                } else {
                    Thread.sleep(16);
                }
            }
        }
        if (!sCrashed && captureMs > 0) {
            View finalDecor = activeDecor[0];
            Canvas capCanvas = (dumpPng != null) ? cpuCanvas : activeCanvas;
            renderFrame(finalDecor, capCanvas, frameBmp, winW, winH, screen, dumpPng, "FINAL");
            if (DEBUG_VIEWS) {
                System.out.println("VIEW_TREE root=" + finalDecor.getClass().getName()
                        + " size=" + finalDecor.getWidth() + "x" + finalDecor.getHeight()
                        + " children=" + (finalDecor instanceof ViewGroup ? ((ViewGroup) finalDecor).getChildCount() : -1));
                dumpView(finalDecor, 0, new int[]{0});
            }
        }

        // 11. Clean lifecycle shutdown
        try {
            Activity activity = activeAct[0];
            Method mPause = Activity.class.getDeclaredMethod("performPause");
            mPause.setAccessible(true);
            mPause.invoke(activity);
            Method mStop = Activity.class.getDeclaredMethod("performStop", boolean.class);
            mStop.setAccessible(true);
            mStop.invoke(activity, false);
            Method mDestroy = Activity.class.getDeclaredMethod("performDestroy");
            mDestroy.setAccessible(true);
            mDestroy.invoke(activity);
        } catch (Throwable ignored) {}

        frameBmp.recycle();
        if (screen != null) {
            screen.destroy();
            sScreen = null;
        }
        if (sCrashed) {
            System.out.println("APK_LAUNCH_FAILED pkg=" + pkgName + " reason=worker_crash");
        } else {
            System.out.println("APK_LAUNCH_OK pkg=" + pkgName);
        }
        System.out.flush();
        QnxScreenBridge.fastExit(sCrashed ? 1 : 0);
    }

    private static Activity startActivityInstance(
            ClassLoader appClassLoader,
            String activityClassName,
            Aosp7HostContext hostCtx,
            Instrumentation instrumentation,
            Application app,
            ActivityInfo actInfo,
            String pkgName,
            Configuration cfg) throws Exception {
        Class<?> actCls = appClassLoader.loadClass(activityClassName);
        Activity activity = (Activity) actCls.newInstance();
        IBinder token = new Binder();
        Intent launchIntent = new Intent(Intent.ACTION_MAIN);
        launchIntent.addCategory(Intent.CATEGORY_LAUNCHER);
        launchIntent.setComponent(new ComponentName(pkgName, activityClassName));

        Method attachMethod = Activity.class.getDeclaredMethod(
                "attach",
                Context.class,
                ActivityThread.class,
                Instrumentation.class,
                IBinder.class,
                int.class,
                Application.class,
                Intent.class,
                ActivityInfo.class,
                CharSequence.class,
                Activity.class,
                String.class,
                Class.forName("android.app.Activity$NonConfigurationInstances"),
                Configuration.class,
                String.class,
                Class.forName("com.android.internal.app.IVoiceInteractor"),
                Window.class);
        attachMethod.setAccessible(true);
        attachMethod.invoke(
                activity,
                hostCtx,
                null, // ActivityThread (stubbed)
                instrumentation,
                token,
                0,
                app,
                launchIntent,
                actInfo,
                actInfo.nonLocalizedLabel != null ? actInfo.nonLocalizedLabel : pkgName,
                null,
                null,
                null,
                cfg,
                null,
                null,
                null);

        Method performCreate = Activity.class.getDeclaredMethod("performCreate", Bundle.class);
        performCreate.setAccessible(true);
        performCreate.invoke(activity, new Object[]{ null });

        try {
            Method onPostCreate = Activity.class.getDeclaredMethod("onPostCreate", Bundle.class);
            onPostCreate.setAccessible(true);
            onPostCreate.invoke(activity, new Object[]{ null });
        } catch (Throwable ignored) {}

        Method performStart = Activity.class.getDeclaredMethod("performStart");
        performStart.setAccessible(true);
        performStart.invoke(activity);

        Method performResume = Activity.class.getDeclaredMethod("performResume");
        performResume.setAccessible(true);
        performResume.invoke(activity);

        try {
            activity.onWindowFocusChanged(true);
        } catch (Throwable ignored) {}

        return activity;
    }

    private static void pumpChoreographerOnce() {
        try {
            Class<?> choCls = Class.forName("android.view.Choreographer");
            Object cho = choCls.getDeclaredMethod("getInstance").invoke(null);
            Method doFrame = choCls.getDeclaredMethod("doFrame", long.class, int.class);
            doFrame.setAccessible(true);
            doFrame.invoke(cho, System.nanoTime(), 0);
        } catch (Throwable ignored) {}
    }

    private static void dispatchMove(View decor, long downTime, long eventTime, int x, int y, int downY) {
        MotionEvent mme = MotionEvent.obtain(downTime, eventTime, MotionEvent.ACTION_MOVE, x, y, 0);
        mme.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
        boolean handled = false;
        try {
            handled = decor.dispatchTouchEvent(mme);
        } catch (Throwable t) {
            System.out.println("TOUCH_DISPATCH_WARN err=" + t);
        }
        if (sChainPending && sChainDiag < 8 && Math.abs(y - downY) > 120) {
            sChainPending = false;
            sChainDiag++;
            logTouchChain(decor);
        }
        if (sMoveDiagCount < 40) {
            sMoveDiagCount++;
            System.out.println("INPUT_MTOUCH_MOVE x=" + x + " y=" + y + " handled=" + handled);
        }
        mme.recycle();
    }

    private static void dumpScrollables(View root) {
        int[] stats = new int[3];
        dumpScrollablesDfs(root, stats);
        System.out.println("SCROLL_DIAG_SUM visited=" + stats[0] + " scrollables=" + stats[1]);
    }

    private static void dumpScrollablesDfs(View v, int[] stats) {
        if (v == null || stats[0] >= 600) return;
        stats[0]++;
        boolean down = v.canScrollVertically(1);
        boolean up = v.canScrollVertically(-1);
        if (down || up) {
            stats[1]++;
            if (stats[2] < 15) {
                stats[2]++;
                int[] loc = new int[2];
                v.getLocationOnScreen(loc);
                System.out.println("SCROLL_DIAG cls=" + v.getClass().getName()
                        + " w=" + v.getWidth() + " h=" + v.getHeight()
                        + " attached=" + v.isAttachedToWindow()
                        + " shown=" + v.isShown()
                        + " scrollY=" + v.getScrollY()
                        + " up=" + up + " down=" + down
                        + " loc=" + loc[0] + "," + loc[1] + " " + rvInfo(v));
            }
        }
        if (v instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) v;
            for (int i = 0; i < g.getChildCount(); i++) {
                if (stats[0] >= 600) break;
                dumpScrollablesDfs(g.getChildAt(i), stats);
            }
        }
    }

    private static void logTouchChain(View root) {
        try {
            if (sFirstTouchTargetField == null) {
                sFirstTouchTargetField = ViewGroup.class.getDeclaredField("mFirstTouchTarget");
                sFirstTouchTargetField.setAccessible(true);
            }
            if (sTouchTargetChildField == null) {
                Class<?> ttCls = Class.forName("android.view.ViewGroup$TouchTarget");
                sTouchTargetChildField = ttCls.getDeclaredField("child");
                sTouchTargetChildField.setAccessible(true);
            }
            View v = root;
            int depth = 0;
            int[] loc = new int[2];
            while (v instanceof ViewGroup && depth < 25) {
                Object target = sFirstTouchTargetField.get(v);
                if (target == null) break;
                View child = (View) sTouchTargetChildField.get(target);
                if (child == null) break;
                child.getLocationOnScreen(loc);
                System.out.println("TOUCH_CHAIN depth=" + depth
                        + " cls=" + child.getClass().getName()
                        + " x=" + loc[0] + " y=" + loc[1]
                        + " w=" + child.getWidth() + " h=" + child.getHeight()
                        + " rv=" + rvInfo(child));
                v = child;
                depth++;
            }
        } catch (Throwable t) {
            if (!sChainWarned) {
                sChainWarned = true;
                System.out.println("TOUCH_CHAIN_WARN err=" + t);
            }
        }
    }

    private static String rvInfo(View v) {
        Class<?> c = v.getClass();
        boolean isRv = false;
        while (c != null) {
            if ("androidx.recyclerview.widget.RecyclerView".equals(c.getName())) {
                isRv = true;
                break;
            }
            c = c.getSuperclass();
        }
        if (!isRv) return "";
        int c0Top = (v instanceof ViewGroup && ((ViewGroup) v).getChildCount() > 0)
                ? ((ViewGroup) v).getChildAt(0).getTop() : -1;
        return "state=" + invokeIntGetter(v, "getScrollState")
                + " off=" + invokeIntGetter(v, "computeVerticalScrollOffset")
                + " range=" + invokeIntGetter(v, "computeVerticalScrollRange")
                + " ext=" + invokeIntGetter(v, "computeVerticalScrollExtent")
                + " c0=" + c0Top;
    }

    private static String invokeIntGetter(View v, String name) {
        try {
            Object res = v.getClass().getMethod(name).invoke(v);
            return String.valueOf(res);
        } catch (Throwable ignored) {
            return "?";
        }
    }

    private static void attachAndFocus(View decor, Activity activity, Looper mainLooper, int winW, int winH) {
        if (decor == null) return;
        try {
            if (!decor.isAttachedToWindow()) {
                Class<?> aiCls = Class.forName("android.view.View$AttachInfo");
                Class<?> sessCls = Class.forName("android.view.IWindowSession");
                Class<?> iwinCls = Class.forName("android.view.IWindow");
                Class<?> cbCls = Class.forName("android.view.View$AttachInfo$Callbacks");
                final IBinder winToken = new Binder();
                Object sessProxy = java.lang.reflect.Proxy.newProxyInstance(
                        sessCls.getClassLoader(), new Class<?>[]{ sessCls },
                        (proxy, method, args) -> defaultProxyReturn(method.getReturnType()));
                Display disp = null;
                try {
                    WindowManager wm = (WindowManager) decor.getContext().getSystemService(Context.WINDOW_SERVICE);
                    if (wm != null) disp = wm.getDefaultDisplay();
                } catch (Throwable ignored) {}

                boolean attachedViaRoot = false;
                try {
                    Field fSess = Class.forName("android.view.WindowManagerGlobal").getDeclaredField("sWindowSession");
                    fSess.setAccessible(true);
                    if (fSess.get(null) == null) {
                        fSess.set(null, sessProxy);
                    }
                    Constructor<?> vrCtor = ViewRootImpl.class.getDeclaredConstructor(Context.class, Display.class);
                    vrCtor.setAccessible(true);
                    ViewRootImpl root = (ViewRootImpl) vrCtor.newInstance(decor.getContext(), disp);
                    Field fTrav = ViewRootImpl.class.getDeclaredField("mTraversalScheduled");
                    fTrav.setAccessible(true);
                    fTrav.setBoolean(root, true);
                    Field fView = ViewRootImpl.class.getDeclaredField("mView");
                    fView.setAccessible(true);
                    fView.set(root, decor);
                    Field fW = ViewRootImpl.class.getDeclaredField("mWidth");
                    fW.setAccessible(true);
                    fW.setInt(root, winW);
                    Field fH = ViewRootImpl.class.getDeclaredField("mHeight");
                    fH.setAccessible(true);
                    fH.setInt(root, winH);
                    Field fVVis = ViewRootImpl.class.getDeclaredField("mViewVisibility");
                    fVVis.setAccessible(true);
                    fVVis.setInt(root, View.VISIBLE);
                    Field fFrame = ViewRootImpl.class.getDeclaredField("mWinFrame");
                    fFrame.setAccessible(true);
                    Object frameObj = fFrame.get(root);
                    if (frameObj instanceof Rect) {
                        ((Rect) frameObj).set(0, 0, winW, winH);
                    }
                    Field fAi = ViewRootImpl.class.getDeclaredField("mAttachInfo");
                    fAi.setAccessible(true);
                    Object ai = fAi.get(root);
                    try { Field f = aiCls.getDeclaredField("mWindowVisibility"); f.setAccessible(true); f.setInt(ai, View.VISIBLE); } catch (Throwable ignored) {}
                    try { Field f = aiCls.getDeclaredField("mHasWindowFocus"); f.setAccessible(true); f.setBoolean(ai, true); } catch (Throwable ignored) {}
                    try { Field f = aiCls.getDeclaredField("mRootView"); f.setAccessible(true); f.set(ai, decor); } catch (Throwable ignored) {}
                    try { Field f = aiCls.getDeclaredField("mApplicationScale"); f.setAccessible(true); f.setFloat(ai, 1.0f); } catch (Throwable ignored) {}
                    try { Field f = aiCls.getDeclaredField("mDisplayState"); f.setAccessible(true); f.setInt(ai, Display.STATE_ON); } catch (Throwable ignored) {}
                    Method mAssign = View.class.getDeclaredMethod("assignParent", ViewParent.class);
                    mAssign.setAccessible(true);
                    mAssign.invoke(decor, root);
                    try {
                        Method mAttach = View.class.getDeclaredMethod("dispatchAttachedToWindow", aiCls, int.class);
                        mAttach.setAccessible(true);
                        mAttach.invoke(decor, ai, View.VISIBLE);
                    } catch (Throwable dt) {
                        Throwable dcause = (dt.getCause() != null) ? dt.getCause() : dt;
                        System.out.println("ATTACH_DISPATCH_WARN err=" + dcause);
                        dcause.printStackTrace(System.out);
                    }
                    sAttachInfo = ai;
                    sViewRoot = root;
                    attachedViaRoot = true;
                } catch (Throwable vt) {
                    Throwable vcause = (vt.getCause() != null) ? vt.getCause() : vt;
                    System.out.println("VIEWROOT_WARN err=" + vcause);
                }

                if (!attachedViaRoot) {
                    Object iwinProxy = java.lang.reflect.Proxy.newProxyInstance(
                            iwinCls.getClassLoader(), new Class<?>[]{ iwinCls },
                            (proxy, method, args) -> "asBinder".equals(method.getName()) ? winToken : defaultProxyReturn(method.getReturnType()));
                    Object cbProxy = java.lang.reflect.Proxy.newProxyInstance(
                            cbCls.getClassLoader(), new Class<?>[]{ cbCls },
                            (proxy, method, args) -> defaultProxyReturn(method.getReturnType()));
                    Constructor<?> aiCtor = aiCls.getDeclaredConstructor(
                            sessCls, iwinCls, Display.class,
                            android.view.ViewRootImpl.class, Handler.class, cbCls);
                    aiCtor.setAccessible(true);
                    Object attachInfo = aiCtor.newInstance(sessProxy, iwinProxy, disp, null, new Handler(mainLooper), cbProxy);
                    Field fVis = aiCls.getDeclaredField("mWindowVisibility");
                    fVis.setAccessible(true);
                    fVis.setInt(attachInfo, View.VISIBLE);
                    Field fFocus = aiCls.getDeclaredField("mHasWindowFocus");
                    fFocus.setAccessible(true);
                    fFocus.setBoolean(attachInfo, true);
                    Method mAttach = View.class.getDeclaredMethod("dispatchAttachedToWindow", aiCls, int.class);
                    mAttach.setAccessible(true);
                    mAttach.invoke(decor, attachInfo, View.VISIBLE);
                }
            }
            android.view.ViewRootImpl root = decor.getViewRootImpl();
            if (root != null) {
                Field fAttach = android.view.ViewRootImpl.class.getDeclaredField("mAttachInfo");
                fAttach.setAccessible(true);
                Object attachInfo = fAttach.get(root);
                if (attachInfo != null) {
                    Class<?> aiCls = attachInfo.getClass();
                    Field fVis = aiCls.getDeclaredField("mWindowVisibility");
                    fVis.setAccessible(true);
                    fVis.setInt(attachInfo, View.VISIBLE);
                    Field fFocus = aiCls.getDeclaredField("mHasWindowFocus");
                    fFocus.setAccessible(true);
                    fFocus.setBoolean(attachInfo, true);
                }
            }
        } catch (Throwable t) {
            Throwable cause = (t.getCause() != null) ? t.getCause() : t;
            System.out.println("ATTACH_FOCUS_WARN err=" + cause);
            cause.printStackTrace(System.out);
        }
        try {
            decor.dispatchWindowFocusChanged(true);
        } catch (Throwable ignored) {}
        if (activity != null) {
            try {
                activity.onWindowFocusChanged(true);
            } catch (Throwable ignored) {}
        }
        drainLooperOnce(mainLooper);
        System.out.println("ATTACH_STATE attached=" + decor.isAttachedToWindow()
                + " hasWinFocus=" + decor.hasWindowFocus()
                + " hasRoot=" + (decor.getViewRootImpl() != null));
    }

    private static Object defaultProxyReturn(Class<?> rt) {
        if (rt == void.class) return null;
        if (rt == boolean.class) return Boolean.FALSE;
        if (rt == int.class) return 0;
        if (rt == long.class) return 0L;
        if (rt == float.class) return 0f;
        if (rt == double.class) return 0d;
        return null;
    }

    private static Canvas createGpuCanvas(QnxScreenBridge screen, int effDpi) {
        if (screen == null) return null;
        long ptr = screen.getGpuCanvasWrapper();
        if (ptr == 0) return null;
        try {
            Canvas c = new Canvas();
            Field f = Canvas.class.getDeclaredField("mNativeCanvasWrapper");
            f.setAccessible(true);
            f.setLong(c, ptr);
            c.setDensity(effDpi);
            System.out.println("GPU_CANVAS_READY wrapper=0x" + Long.toHexString(ptr) + " dpi=" + effDpi);
            return c;
        } catch (Throwable t) {
            System.out.println("GPU_CANVAS_WARN err=" + t);
            return null;
        }
    }

    private static void centerReelsVideoIfNeeded(View decor, int winW, int winH) {
        View vv = android.view.Surface.sBb10LastVideoView;
        if (vv == null || !vv.isAttachedToWindow() || vv.getWidth() <= 0 || vv.getHeight() <= 0) {
            return;
        }
        vv.getLocationInWindow(sGeomLoc);
        int vw = vv.getWidth();
        int vh = vv.getHeight();
        int vLocX = sGeomLoc[0];
        int vLocY = sGeomLoc[1];

        View oversizedParent = null;
        View target = null;
        View cur = vv;
        for (int depth = 0; depth < 6 && cur != null; depth++) {
            android.view.ViewParent p = cur.getParent();
            if (!(p instanceof View)) break;
            View pv = (View) p;
            if (pv.getHeight() > winH + 100) {
                oversizedParent = pv;
                target = cur;
                break;
            }
            cur = pv;
        }

        int bigParentH = (oversizedParent != null) ? oversizedParent.getHeight() : 0;
        int bigParentY = 0;
        if (oversizedParent != null) {
            oversizedParent.getLocationInWindow(sGeomLoc);
            bigParentY = sGeomLoc[1];
        }
        int targetH = (target != null) ? target.getHeight() : 0;
        String key = System.identityHashCode(vv) + ":" + vw + "x" + vh
                + "@" + vLocX + "," + vLocY + ":l" + vv.getLeft() + ",t" + vv.getTop()
                + ":th" + targetH + ":p" + bigParentH + "," + bigParentY;
        if (!key.equals(sLastVideoGeomKey)) {
            sLastVideoGeomKey = key;
            System.out.println("VIDEO_GEOM vv=" + vw + "x" + vh
                    + " loc=" + vLocX + "," + vLocY
                    + " lt=" + vv.getLeft() + "," + vv.getTop()
                    + " sx=" + vv.getScaleX()
                    + " tx=" + vv.getTranslationX()
                    + " ty=" + vv.getTranslationY()
                    + " target=" + targetH
                    + " bigParent=" + bigParentH
                    + " bigParentLocY=" + bigParentY);
        }

        if (vh > winH + 100) {
            int availH = winH;
            if (oversizedParent != null) {
                int vpCenterY = bigParentY + (bigParentH / 2);
                if (vpCenterY > (winH / 2) + 20 && vpCenterY < winH - 200) {
                    availH = Math.max(winH / 2, (winH - vpCenterY) * 2);
                }
            }
            float s = Math.min(1.0f, (float) availH / (float) vh);
            if (Math.abs(vv.getPivotX() - vw * 0.5f) > 1.5f) vv.setPivotX(vw * 0.5f);
            if (Math.abs(vv.getPivotY() - vh * 0.5f) > 1.5f) vv.setPivotY(vh * 0.5f);
            if (Math.abs(vv.getScaleX() - s) > 0.005f) vv.setScaleX(s);
            if (Math.abs(vv.getScaleY() - s) > 0.005f) vv.setScaleY(s);
            if (oversizedParent != null && target != null && targetH >= winH - 32
                    && Math.abs(target.getTranslationY()) > 1.5f) {
                target.setTranslationY(0f);
            } else if (oversizedParent == null) {
                float newTy = ((winH - vh) / 2.0f) - vv.getTop();
                if (Math.abs(vv.getTranslationY() - newTy) > 1.5f) {
                    vv.setTranslationY(newTy);
                }
            }
        } else {
            if (Math.abs(vv.getScaleX() - 1.0f) > 0.005f) vv.setScaleX(1.0f);
            if (Math.abs(vv.getScaleY() - 1.0f) > 0.005f) vv.setScaleY(1.0f);
            if (oversizedParent != null && target != null) {
                if (target.getWidth() >= winW - 16 && targetH > 0 && targetH < winH - 32) {
                    float newTy = ((bigParentH - targetH) / 2.0f) - target.getTop();
                    if (Math.abs(target.getTranslationY() - newTy) > 1.5f) {
                        target.setTranslationY(newTy);
                    }
                } else if (targetH >= winH - 32 && Math.abs(target.getTranslationY()) > 1.5f) {
                    target.setTranslationY(0f);
                }
            }
        }

        if (vw > 0 && vw < winW - 32 && vh >= winH - 16) {
            View wideParent = null;
            View hTarget = vv;
            View c2 = vv;
            for (int depth = 0; depth < 4 && c2 != null; depth++) {
                android.view.ViewParent p = c2.getParent();
                if (!(p instanceof View)) break;
                View pv = (View) p;
                if (pv.getWidth() > vw + 32) {
                    wideParent = pv;
                    hTarget = c2;
                    break;
                }
                c2 = pv;
            }
            if (wideParent != null) {
                float newTx = ((wideParent.getWidth() - hTarget.getWidth()) / 2.0f) - hTarget.getLeft();
                if (Math.abs(hTarget.getTranslationX() - newTx) > 1.5f) {
                    hTarget.setTranslationX(newTx);
                }
            }
        } else if (vw >= winW - 16 && Math.abs(vv.getTranslationX()) > 1.5f) {
            vv.setTranslationX(0f);
        }
    }

    private static void stripSoftwareLayers(View v) {
        if (v == null || v.getVisibility() == View.GONE) return;
        if (v.isDrawingCacheEnabled()) {
            v.setDrawingCacheEnabled(false);
        }
        int lt = v.getLayerType();
        if (lt == View.LAYER_TYPE_HARDWARE
                || (lt == View.LAYER_TYPE_SOFTWARE && ((long) v.getWidth() * v.getHeight()) > 65536L)) {
            if (sStripLayerLogs < 20) {
                sStripLayerLogs++;
                System.out.println("STRIP_SW_LAYER cls=" + v.getClass().getSimpleName()
                        + " size=" + v.getWidth() + "x" + v.getHeight() + " layer=" + lt);
            }
            v.setLayerType(View.LAYER_TYPE_NONE, null);
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            int n = vg.getChildCount();
            for (int i = 0; i < n; i++) {
                stripSoftwareLayers(vg.getChildAt(i));
            }
        }
    }

    private static int renderFrame(
            View decor,
            Canvas canvas,
            Bitmap frameBmp,
            int winW,
            int winH,
            QnxScreenBridge screen,
            String savePngPath,
            String label) throws Exception {
        return renderFrame(decor, canvas, frameBmp, winW, winH, screen, savePngPath, label, null);
    }

    private static int renderFrame(
            View decor,
            Canvas canvas,
            Bitmap frameBmp,
            int winW,
            int winH,
            QnxScreenBridge screen,
            String savePngPath,
            String label,
            Rect clipRect) throws Exception {
        if (clipRect == null) {
            boolean didLayout = false;
            if (label != null || decor.isLayoutRequested()
                    || decor.getWidth() != winW || decor.getHeight() != winH) {
                int wSpec = View.MeasureSpec.makeMeasureSpec(winW, View.MeasureSpec.EXACTLY);
                int hSpec = View.MeasureSpec.makeMeasureSpec(winH, View.MeasureSpec.EXACTLY);
                decor.measure(wSpec, hSpec);
                decor.layout(0, 0, winW, winH);
                didLayout = true;
            }
            if (didLayout && decor.isAttachedToWindow()) {
                try {
                    decor.getViewTreeObserver().dispatchOnGlobalLayout();
                } catch (Throwable t) {
                    if (!sVtoLayoutWarned) {
                        sVtoLayoutWarned = true;
                        System.out.println("VTO_LAYOUT_WARN err=" + t);
                    }
                }
            }

            if (sAttachInfo != null) {
                try {
                    if (sViewScrollChangedField == null) {
                        sViewScrollChangedField = sAttachInfo.getClass().getDeclaredField("mViewScrollChanged");
                        sViewScrollChangedField.setAccessible(true);
                    }
                    if (sViewScrollChangedField.getBoolean(sAttachInfo)) {
                        sViewScrollChangedField.setBoolean(sAttachInfo, false);
                        if (sVtoDispatchScrollChanged == null) {
                            sVtoDispatchScrollChanged = ViewTreeObserver.class.getDeclaredMethod("dispatchOnScrollChanged");
                            sVtoDispatchScrollChanged.setAccessible(true);
                        }
                        sVtoDispatchScrollChanged.invoke(decor.getViewTreeObserver());
                    }
                } catch (Throwable ignored) {}
            }
            try {
                decor.getViewTreeObserver().dispatchOnPreDraw();
            } catch (Throwable t) {
                if (!sVtoPreDrawWarned) {
                    sVtoPreDrawWarned = true;
                    System.out.println("VTO_PREDRAW_WARN err=" + t);
                }
            }
        }

        boolean isGpu = (screen != null && screen.isGpuEnabled() && savePngPath == null && canvas != null);
        if (clipRect == null) {
            centerReelsVideoIfNeeded(decor, winW, winH);
        }
        if (isGpu) {
            stripSoftwareLayers(decor);
        }
        long t0 = System.currentTimeMillis();
        if (isGpu || label != null) canvas.drawColor(Color.BLACK);
        if (!isGpu && clipRect != null) {
            int saveCount = canvas.save();
            canvas.clipRect(clipRect);
            decor.draw(canvas);
            canvas.restoreToCount(saveCount);
        } else {
            decor.draw(canvas);
        }
        long t1 = System.currentTimeMillis();

        if (DEBUG_VIEWS && ("INITIAL".equals(label) || "LIVE".equals(label))) {
            System.out.println("VIEW_TREE root=" + decor.getClass().getName()
                    + " size=" + decor.getWidth() + "x" + decor.getHeight()
                    + " children=" + (decor instanceof ViewGroup ? ((ViewGroup) decor).getChildCount() : -1));
            dumpView(decor, 0, new int[]{0});
        }

        int postRc = (screen != null) ? (isGpu ? screen.gpuSwap() : screen.present(frameBmp, clipRect)) : 0;
        long t2 = System.currentTimeMillis();
        if (sFpsWindowStartMs == 0) {
            sFpsWindowStartMs = t2;
        }
        sFpsFrames++;
        long fpsElapsed = t2 - sFpsWindowStartMs;
        if (fpsElapsed >= 1000) {
            sLastFps = (sFpsFrames * 1000.0) / fpsElapsed;
            sFpsFrames = 0;
            sFpsWindowStartMs = t2;
        }
        if (label == null && (sTimingLogs < 10
                || ((++sFrameLogCounter % 60) == 0)
                || (android.view.Surface.sBb10VideoFrameGen > 0 && ((++sVideoTimingLogs % 60) == 1)))) {
            sTimingLogs++;
            System.out.println("RENDER_TIMING drawMs=" + (t1 - t0) + " presentMs=" + (t2 - t1)
                    + " gpu=" + isGpu
                    + " clip=" + (!isGpu && clipRect != null)
                    + String.format(java.util.Locale.US, " fps=%.1f", sLastFps));
        }

        if (savePngPath != null) {
            File out = new File(savePngPath);
            if (out.getParentFile() != null) {
                out.getParentFile().mkdirs();
            }
            try (FileOutputStream fos = new FileOutputStream(out)) {
                frameBmp.compress(Bitmap.CompressFormat.PNG, 100, fos);
            }
        }

        if (label != null) {
            Set<Integer> distinct = new HashSet<>();
            if (!isGpu) {
                int stepX = Math.max(1, winW / 32);
                int stepY = Math.max(1, winH / 32);
                for (int y = 0; y < winH; y += stepY) {
                    for (int x = 0; x < winW; x += stepX) {
                        distinct.add(frameBmp.getPixel(x, y));
                    }
                }
            }
            System.out.println("FRAME_RENDER_OK tag=" + label
                    + " size=" + winW + "x" + winH
                    + " gpu=" + isGpu
                    + " distinctSampleColors=" + distinct.size()
                    + " screenPostRc=" + postRc
                    + (savePngPath != null ? (" png=" + savePngPath) : ""));
            return distinct.size();
        }
        return -1;
    }

    private static void dumpView(View v, int depth, int[] budget) {
        if (budget[0] >= 48) return;
        budget[0]++;
        StringBuilder sb = new StringBuilder("VIEW ");
        for (int i = 0; i < depth; i++) sb.append(' ');
        sb.append(v.getClass().getName())
          .append(" w=").append(v.getMeasuredWidth())
          .append(" h=").append(v.getMeasuredHeight())
          .append(" vis=").append(v.getVisibility())
          .append(" bg=").append(v.getBackground() != null);
        if (v instanceof android.widget.TextView) {
            CharSequence t = ((android.widget.TextView) v).getText();
            if (t != null && t.length() > 0) {
                String s = t.toString().replace('\n', ' ');
                sb.append(" text=").append(s.length() > 80 ? s.substring(0, 80) : s);
            }
        }
        System.out.println(sb);
        if (v instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) v;
            for (int i = 0; i < g.getChildCount(); i++) {
                dumpView(g.getChildAt(i), depth + 1, budget);
            }
        }
    }

    private static void drainLooperOnce(Looper looper) {
        try {
            MessageQueue q = looper.getQueue();
            Method nextM = MessageQueue.class.getDeclaredMethod("next");
            nextM.setAccessible(true);
            // MessageQueue.next marks messages in use. Match Android 7's Looper.loop.
            Method recycle = android.os.Message.class.getDeclaredMethod("recycleUnchecked");
            recycle.setAccessible(true);
            Field msgsF = MessageQueue.class.getDeclaredField("mMessages");
            msgsF.setAccessible(true);
            Field whenF = android.os.Message.class.getDeclaredField("when");
            whenF.setAccessible(true);
            Field targetF = android.os.Message.class.getDeclaredField("target");
            targetF.setAccessible(true);
            Field nextMsgF = android.os.Message.class.getDeclaredField("next");
            nextMsgF.setAccessible(true);
            int count = 0;
            while (count < 64) {
                long now = SystemClock.uptimeMillis();
                android.os.Message head;
                android.os.Message ready = null;
                synchronized (q) {
                    head = (android.os.Message) msgsF.get(q);
                    if (head != null) {
                        if (targetF.get(head) != null) {
                            if (whenF.getLong(head) <= now) ready = head;
                        } else {
                            // Sync barrier present: MessageQueue.next() blocks forever unless an async message is due.
                            android.os.Message cur = (android.os.Message) nextMsgF.get(head);
                            while (cur != null && !cur.isAsynchronous()) {
                                cur = (android.os.Message) nextMsgF.get(cur);
                            }
                            if (cur != null && whenF.getLong(cur) <= now) {
                                ready = cur;
                            } else if (whenF.getLong(head) + 500 < now) {
                                // Clear stale barrier posted by headless Choreographer/ViewRootImpl
                                q.removeSyncBarrier(head.arg1);
                                continue;
                            }
                        }
                    }
                }
                if (ready == null) break;
                android.os.Message m = (android.os.Message) nextM.invoke(q);
                if (m == null) break;
                try {
                    m.getTarget().dispatchMessage(m);
                } finally {
                    recycle.invoke(m);
                }
                count++;
            }
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Failed to drain Android message queue", e);
        }
    }

    private static PackageParser.Activity pickActivity(PackageParser.Package pkg, String override) {
        if (pkg.activities == null || pkg.activities.isEmpty()) {
            return null;
        }
        if (override != null) {
            for (PackageParser.Activity a : pkg.activities) {
                if (override.equals(a.className) || a.className.endsWith("." + override)) {
                    return a;
                }
            }
        }
        for (PackageParser.Activity a : pkg.activities) {
            if (a.intents != null) {
                for (PackageParser.ActivityIntentInfo ii : a.intents) {
                    if (ii.hasAction(Intent.ACTION_MAIN) && ii.hasCategory(Intent.CATEGORY_LAUNCHER)) {
                        return a;
                    }
                }
            }
        }
        return pkg.activities.get(0);
    }

    private static int extractNativeLibs(File apkFile, File nativeLibDir) {
        String expectedStamp = apkFile.length() + ":" + apkFile.lastModified();
        File stampFile = new File(nativeLibDir, ".libs_stamp");
        if (stampFile.isFile()) {
            try (FileInputStream fis = new FileInputStream(stampFile)) {
                byte[] sb = new byte[128];
                int sn = fis.read(sb);
                if (sn > 0 && expectedStamp.equals(new String(sb, 0, sn, "UTF-8").trim())) {
                    return 0;
                }
            } catch (IOException ignored) {}
        }
        int count = 0;
        byte[] buf = new byte[16384];
        try (ZipFile zf = new ZipFile(apkFile)) {
            Enumeration<? extends ZipEntry> en = zf.entries();
            while (en.hasMoreElements()) {
                ZipEntry ze = en.nextElement();
                String name = ze.getName();
                if (!ze.isDirectory() && name.endsWith(".so") &&
                        (name.startsWith("lib/armeabi-v7a/") || name.startsWith("lib/armeabi/"))) {
                    String base = new File(name).getName();
                    File dst = new File(nativeLibDir, base);
                    if (name.startsWith("lib/armeabi-v7a/") || !dst.exists()) {
                        try (InputStream is = zf.getInputStream(ze);
                             FileOutputStream fos = new FileOutputStream(dst)) {
                            int n;
                            while ((n = is.read(buf)) > 0) {
                                fos.write(buf, 0, n);
                            }
                        }
                        dst.setExecutable(true, false);
                        count++;
                    }
                }
            }
            try (FileOutputStream sfos = new FileOutputStream(stampFile)) {
                sfos.write(expectedStamp.getBytes("UTF-8"));
            } catch (IOException ignored) {}
        } catch (IOException ignored) {}
        return count;
    }

    private static int mapQnxKeySym(int sym) {
        if (sym >= 'a' && sym <= 'z') return KeyEvent.KEYCODE_A + (sym - 'a');
        if (sym >= 'A' && sym <= 'Z') return KeyEvent.KEYCODE_A + (sym - 'A');
        if (sym >= '0' && sym <= '9') return KeyEvent.KEYCODE_0 + (sym - '0');
        if (sym == 0xF00D || sym == '\r' || sym == '\n') return KeyEvent.KEYCODE_ENTER;
        if (sym == 0xF008 || sym == '\b') return KeyEvent.KEYCODE_DEL;
        if (sym == 0xF009 || sym == '\t') return KeyEvent.KEYCODE_TAB;
        if (sym == 0xF01B) return KeyEvent.KEYCODE_BACK;
        if (sym == 0xF0E1) return KeyEvent.KEYCODE_SHIFT_LEFT;
        if (sym == 0xF0E2) return KeyEvent.KEYCODE_SHIFT_RIGHT;
        if (sym == ' ') return KeyEvent.KEYCODE_SPACE;
        if (sym == '.') return KeyEvent.KEYCODE_PERIOD;
        if (sym == ',') return KeyEvent.KEYCODE_COMMA;
        if (sym == '@') return KeyEvent.KEYCODE_AT;
        if (sym == '-' || sym == '_') return KeyEvent.KEYCODE_MINUS;
        if (sym == '=' || sym == '+') return KeyEvent.KEYCODE_EQUALS;
        if (sym == '/' || sym == '?') return KeyEvent.KEYCODE_SLASH;
        if (sym == '\'' || sym == '"') return KeyEvent.KEYCODE_APOSTROPHE;
        if (sym == ';' || sym == ':') return KeyEvent.KEYCODE_SEMICOLON;
        if (sym == '#') return KeyEvent.KEYCODE_POUND;
        if (sym == '*') return KeyEvent.KEYCODE_STAR;
        return KeyEvent.KEYCODE_UNKNOWN;
    }
}
