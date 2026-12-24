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
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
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
import android.widget.ImageView;
import android.widget.TextView;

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
    private static final int CALLBACK_BUDGET_MS = 6;
    private static final int DEFAULT_WIDTH = 1440;
    private static final boolean DEBUG_VIEWS = "1".equals(System.getenv("AOSP7_DEBUG_VIEWS"));
    private static final int DEFAULT_HEIGHT = 1440;
    private static final int DEFAULT_DENSITY_DPI = 480;
    private static LiteFeedBar sFeedBar;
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
    private static boolean sVtoDrawWarned = false;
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

    private static boolean sSplashPaintsReady = false;
    private static Paint sSplashBgPaint = null;
    private static Paint sSplashRingTrackPaint = null;
    private static Paint sSplashRingArcPaint = null;
    private static Paint sSplashIconTilePaint = null;
    private static Paint sSplashIconBorderPaint = null;
    private static Paint sSplashMonoPaint = null;
    private static Paint sSplashTitlePaint = null;
    private static Paint sSplashSubPaint = null;
    private static Paint sSplashFootPaint = null;
    private static Paint sSplashBarTrackPaint = null;
    private static Paint sSplashBarFillPaint = null;
    private static Paint sSplashBmpPaint = null;
    private static final RectF sSplashRect = new RectF();
    private static final RectF sSplashIconRect = new RectF();
    private static Bitmap sSplashIconBmp = null;
    private static boolean sSplashIconLoaded = false;
    private static final String[] sSplashDots = new String[]{"", ".", "..", "..."};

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
        boolean openPermissions = "1".equals(System.getenv("AOSP7_OPEN_PERMISSIONS"));
        boolean testHubNotify = "1".equals(System.getenv("AOSP7_TEST_HUB_NOTIFY"));
        try {
            String ar = System.getenv("ANDROID_ROOT");
            if (ar != null && !ar.isEmpty()) {
                File trig = new File(new File(ar, "data"), ".test_hub_notify");
                if (trig.isFile()) {
                    trig.delete();
                    testHubNotify = true;
                }
            }
        } catch (Throwable ignored) {}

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
            } else if ("--test-hub-notify".equals(a)) {
                testHubNotify = true;
            } else if ("--permissions".equals(a)) {
                openPermissions = true;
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

        // 1. Auto-detect screen resolution (env -> QNX primary display -> default 1440x1440)
        QnxScreenBridge screen = null;
        int winW = DEFAULT_WIDTH;
        int winH = DEFAULT_HEIGHT;
        String envW = System.getenv("AOSP7_SCREEN_W");
        String envH = System.getenv("AOSP7_SCREEN_H");
        boolean sizeDetected = false;
        if (envW != null && envH != null) {
            try {
                int pw = Integer.parseInt(envW.trim());
                int ph = Integer.parseInt(envH.trim());
                if (pw > 0 && ph > 0) {
                    winW = pw;
                    winH = ph;
                    sizeDetected = true;
                }
            } catch (Throwable ignored) {}
        }
        if (!sizeDetected && useScreen) {
            int[] dsz = QnxScreenBridge.getDisplaySize();
            if (dsz != null && dsz.length >= 2 && dsz[0] > 0 && dsz[1] > 0) {
                winW = dsz[0];
                winH = dsz[1];
                sizeDetected = true;
            }
        }
        if (prewarm) {
            System.out.println("PREWARM_START apk=" + apkPath);
        } else if (useScreen) {
            screen = openScreenWindow(title, apkFile.getName());
            if (screen != null && screen.getWidth() > 0 && screen.getHeight() > 0) {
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
        int minDim = Math.min(winW, winH);
        int effDpi = Math.max(160, (int) Math.round(baseDpi * (minDim / 1440.0)));
        System.out.println("SCREEN_AUTO_DETECT size=" + winW + "x" + winH
                + " baseDpi=" + baseDpi + " effDpi=" + effDpi);

        String rootBaseEarly = System.getenv("ANDROID_ROOT");
        if (rootBaseEarly == null || rootBaseEarly.length() == 0) {
            rootBaseEarly = "/var/bb10-android7-root/aosp7";
        }
        final String displayTitle = (title != null && title.length() > 0) ? title : apkFile.getName();
        Bitmap frameBmp = null;
        Canvas cpuCanvas = null;
        Canvas activeCanvas = null;
        long splashStartMs = SystemClock.uptimeMillis();
        boolean coldSplash = (!prewarm && useScreen && screen != null && dumpPng == null);
        if (coldSplash) {
            loadSplashIcon(apkFile.getName(), rootBaseEarly);
            Canvas gpuEarly = createGpuCanvas(screen, effDpi);
            if (gpuEarly != null) {
                activeCanvas = gpuEarly;
            } else {
                frameBmp = Bitmap.createBitmap(winW, winH, Bitmap.Config.ARGB_8888);
                frameBmp.setHasAlpha(false);
                cpuCanvas = new Canvas(frameBmp);
                activeCanvas = cpuCanvas;
            }
            drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                    displayTitle, "Initializing runtime", 0.15f, splashStartMs);
        }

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
        dm.xdpi = effDpi;
        dm.ydpi = effDpi;
        parser.setSeparateProcesses(new String[0]);

        PackageParser.Package pkg = parser.parsePackage(HostPackages.source(apkFile), 0);
        if (pkg == null) {
            throw new IllegalStateException("PackageParser returned null for " + apkPath);
        }

        String pkgName = pkg.packageName;
        sFeedBar = "com.facebook.lite".equals(pkgName) ? new LiteFeedBar(effDpi) : null;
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
        appInfo.splitSourceDirs = appInfo.splitPublicSourceDirs = pkg.splitCodePaths;
        appInfo.dataDir = dataDir.getAbsolutePath();
        appInfo.nativeLibraryDir = nativeLibDir.getAbsolutePath();
        appInfo.processName = pkgName;
        if (appInfo.uid == 0) {
            appInfo.uid = 10000;
        }

        PackageInfo pkgInfo = PackageParser.generatePackageInfo(
                pkg, null, 0x0000108F /* GET_ACTIVITIES|RECEIVERS|SERVICES|PROVIDERS|META_DATA */,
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
        if (coldSplash) {
            drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                    displayTitle, "Loading resources", 0.42f, splashStartMs);
        }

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
        if (actInfo.targetActivity != null) {
            System.out.println("ACTIVITY_ALIAS " + activityClassName + " -> " + actInfo.targetActivity);
            activityClassName = actInfo.targetActivity;
        }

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
        int webViewCookie = HostWebView.addResources(assets, pkgName);
        if (HostWebView.enabled(pkgName) && webViewCookie == 0)
            System.err.println("WEBVIEW_RESOURCES_UNAVAILABLE");
        if (pkg.splitCodePaths != null) for (String split : pkg.splitCodePaths) assets.addAssetPath(split);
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

        HostPackages.ensureIcon(resources, appInfo.icon, apkFile.getName());

        // 5. ClassLoader for APK DEX (ART PathClassLoader supports multi-dex classes2.dex natively)
        String dexSearchPath = apkFile.getAbsolutePath();
        if (pkg.splitCodePaths != null) for (String split : pkg.splitCodePaths) dexSearchPath += File.pathSeparator + split;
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
        Instrumentation instrumentation = new HostInstrumentation(hostCtx, pkgInfo);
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
        if (coldSplash) {
            drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                    displayTitle, "Starting application", 0.62f, splashStartMs);
        }
        try {
            app.onCreate();
        } catch (Throwable t) {
            System.out.println("APP_ONCREATE_WARN err=" + t);
            t.printStackTrace(System.out);
        }
        System.out.println("STARTUP_TIMING phase=app ms=" + (System.currentTimeMillis() - tStart));

        // 7. Instantiate & attach Activity (support in-package activity hops)
        if (coldSplash) {
            drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                    displayTitle, "Preparing interface", 0.85f, splashStartMs);
        }
        final Activity[] activeAct = new Activity[]{
                startActivityInstance(
                        appClassLoader, activityClassName, hostCtx, instrumentation, app,
                        actInfo, pkgName, cfg, null)
        };
        System.out.println("STARTUP_TIMING phase=act ms=" + (System.currentTimeMillis() - tStart));
        final View[] activeDecor = new View[]{ activeAct[0].getWindow().getDecorView() };
        if (activeCanvas == null) {
            frameBmp = Bitmap.createBitmap(winW, winH, Bitmap.Config.ARGB_8888);
            frameBmp.setHasAlpha(false);
            cpuCanvas = new Canvas(frameBmp);
            activeCanvas = cpuCanvas;
            Canvas gpuInitCanvas = createGpuCanvas(screen, effDpi);
            if (gpuInitCanvas != null) {
                activeCanvas = gpuInitCanvas;
                if (dumpPng == null && frameBmp != null && !frameBmp.isRecycled()) {
                    frameBmp.recycle();
                    frameBmp = null;
                    cpuCanvas = null;
                }
            }
        }
        final PackageInfo finalPkgInfo = pkgInfo;
        final String finalPkgName = pkgName;
        final PackageParser.Package finalPkg = pkg;
        final ClassLoader finalAppLoader = appClassLoader;
        final Aosp7HostContext finalHostCtx = hostCtx;
        final Instrumentation finalInst = instrumentation;
        final Application finalApp = app;
        final Configuration finalCfg = cfg;
        final int activityWidth = winW, activityHeight = winH;
        final Handler activityHandler = new Handler(mainLooper);
        final java.util.ArrayDeque<Activity> parents = new java.util.ArrayDeque<>();

        hostCtx.setActivityStarter(new Aosp7HostContext.ActivityStarter() {
            @Override
            public void startActivity(Intent intent) {
                if (intent == null) return;
                Intent request = new Intent(intent);
                activityHandler.post(() -> open(request));
            }

            private void open(Intent intent) {
                if (Intent.ACTION_CHOOSER.equals(intent.getAction())) {
                    Intent target = intent.getParcelableExtra(Intent.EXTRA_INTENT);
                    if (target != null) intent = target;
                }
                ComponentName cn = intent.getComponent();
                if (cn == null) cn = intent.resolveActivity(finalHostCtx.getPackageManager());
                if (Aosp7HostContext.isExternalWebIntent(intent)
                        && (cn == null || !finalPkgName.equals(cn.getPackageName()))) {
                    android.net.Uri u = intent.getData();
                    int rc = QnxScreenBridge.openUrl(u.toString());
                    System.out.println("EXTERNAL_URL_HANDOFF scheme=" + u.getScheme()
                            + " host=" + u.getHost() + " rc=" + rc);
                    return;
                }
                if (cn == null || !finalPkgName.equals(cn.getPackageName())) return;
                String nextCls = cn.getClassName();
                if (parents.size() >= 4 || nextCls.equals(activeAct[0].getClass().getName())) return;
                // Sign-in intents may carry private query strings and account extras.
                System.out.println("ACTIVITY_START_REQUESTED cls=" + nextCls);
                ActivityInfo nextInfo = null;
                for (PackageParser.Activity a : finalPkg.activities) {
                    if (a.className.equals(nextCls)) {
                        nextInfo = a.info;
                        break;
                    }
                }
                if (nextInfo == null || !nextInfo.enabled) return;
                intent.setComponent(cn);
                intent.setExtrasClassLoader(finalAppLoader);
                Activity previous = activeAct[0];
                try {
                    String implementation = nextInfo.targetActivity != null ? nextInfo.targetActivity : nextCls;
                    Activity nextAct = startActivityInstance(
                            finalAppLoader, implementation, finalHostCtx, finalInst, finalApp,
                            nextInfo, finalPkgName, finalCfg, intent);
                    View nextDecor = nextAct.getWindow().getDecorView();
                    attachAndFocus(nextDecor, nextAct, mainLooper, activityWidth, activityHeight);
                    HostPermissionPanel.install(nextAct, finalPkgInfo);
                    parents.push(previous);
                    activeAct[0] = nextAct;
                    activeDecor[0] = nextDecor;
                    try {
                        previous.onWindowFocusChanged(false);
                        finalInst.callActivityOnPause(previous);
                    } catch (RuntimeException ignored) {}
                } catch (Throwable t) {
                    Throwable error = t;
                    while (error.getCause() != null && error.getCause() != error) error = error.getCause();
                    System.out.println("ACTIVITY_START_WARN cls=" + nextCls + " error=" + error.getClass().getName());
                    if ("org.microg.gms.auth.login.LoginActivity".equals(nextCls)) {
                        HostPermissionPanel.signInUnavailable(previous);
                    }
                }
            }

            @Override public boolean finishActivity(IBinder token) {
                if (Looper.myLooper() != mainLooper || parents.isEmpty()
                        || token != activeAct[0].getActivityToken()) return false;
                activityHandler.post(() -> {
                    if (parents.isEmpty() || token != activeAct[0].getActivityToken()) return;
                    Activity closing = activeAct[0];
                    Activity previous = parents.pop();
                    activeAct[0] = previous;
                    activeDecor[0] = previous.getWindow().getDecorView();
                    try {
                        finalInst.callActivityOnPause(closing);
                        finalInst.callActivityOnStop(closing);
                        finalInst.callActivityOnDestroy(closing);
                    } catch (RuntimeException ignored) {}
                    finalInst.callActivityOnResume(previous);
                    attachAndFocus(activeDecor[0], previous, mainLooper, activityWidth, activityHeight);
                    activeDecor[0].requestLayout();
                    activeDecor[0].invalidate();
                });
                return true;
            }
        });

        // 8. Measure, Layout & Draw DecorView via Skia into 1440x1440 ARGB_8888 Bitmap
        drainLooperOnce(mainLooper);
        pumpChoreographerOnce();
        attachAndFocus(activeDecor[0], activeAct[0], mainLooper, winW, winH);
        HostPermissionPanel.install(activeAct[0], pkgInfo);
        if (openPermissions) {
            HostPermissionPanel.show(activeAct[0], pkgInfo, null);
        }
        hostCtx.setInstallConfirmation((name, yes, no) -> HostPermissionPanel.confirm(activeAct[0], name, yes, no));
        if (testHubNotify) {
            try {
                android.app.NotificationManager nm = (android.app.NotificationManager)
                        hostCtx.getSystemService(Context.NOTIFICATION_SERVICE);
                android.app.Notification testNotif = new android.app.Notification.Builder(hostCtx)
                        .setSmallIcon(android.R.drawable.sym_def_app_icon)
                        .setContentTitle("BB10 Android 7")
                        .setContentText("Hub notification injection active")
                        .build();
                if (nm != null) nm.notify(777, testNotif);
            } catch (Throwable t) {
                System.out.println("HUB_TEST_WARN " + t);
            }
        }
        if (coldSplash) {
            int wSpec = View.MeasureSpec.makeMeasureSpec(winW, View.MeasureSpec.EXACTLY);
            int hSpec = View.MeasureSpec.makeMeasureSpec(winH, View.MeasureSpec.EXACTLY);
            activeDecor[0].measure(wSpec, hSpec);
            activeDecor[0].layout(0, 0, winW, winH);
            drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                    displayTitle, "Loading", -1f, splashStartMs);
        } else {
            renderFrame(activeDecor[0], activeCanvas, frameBmp, winW, winH, screen, dumpPng, "INITIAL");
        }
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
        PassportInput input = new PassportInput();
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
        boolean shiftLocked = false;
        boolean shiftUsed = false;
        boolean altDown = false;
        boolean altOneShot = false;
        boolean altLocked = false;
        boolean altUsed = false;
        int keyDiagCount = 0;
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
        boolean edgeCancelled = false;
        long lastFrameArrival = 0;
        Rect videoClipRect = new Rect();
        int[] videoLoc = new int[2];
        int inputDiagCount = 0;
        boolean prewarmLaunched = false;
        boolean launchPresentPending = false;
        boolean hadPreFetchedEvent = false;
        int idleStreak = 0;
        long idleSinceMs = SystemClock.uptimeMillis();
        long lastSlowLoopLog = 0;
        long lastTrimCheckMs = 0;
        long lastTrimSentMs = 0;
        int lastPressure = 0;
        byte[] navStateBuf = new byte[1024];
        boolean splashOverlayActive = coldSplash;
        long splashOverlayStartMs = splashStartMs;
        long lastSplashDrawMs = 0;
        while (!sCrashed && System.currentTimeMillis() < deadline) {
            if (prewarm && !prewarmLaunched) {
                boolean go;
                try { go = nativeLaunchRequested(); } catch (Throwable t) { go = true; }
                if (go) {
                    prewarmLaunched = true;
                    sPrewarmLaunchMs = System.currentTimeMillis();
                    if ("org.bb10.webviewtest".equals(pkgName)) {
                        try {
                            activeAct[0].getClass().getMethod("startOfflineTest").invoke(activeAct[0]);
                        } catch (Exception e) {
                            System.err.println("WEBVIEW_TEST start failed " + e.getClass().getName());
                        }
                    }
                    System.out.println("PREWARM_LAUNCH headlessMs=" + (sPrewarmLaunchMs - prewarmReadyMs));
                    if (useScreen) {
                        screen = openScreenWindow(title, apkFile.getName());
                        if (screen != null && screen.getWidth() > 0 && screen.getHeight() > 0) {
                            winW = screen.getWidth();
                            winH = screen.getHeight();
                            Aosp7HostContext.setWindowSize(winW, winH);
                        }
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
                        if (dumpPng == null && screen != null && !hasAppContentReady(activeDecor[0])) {
                            loadSplashIcon(apkFile.getName(), rootBaseEarly);
                            splashOverlayActive = true;
                            splashOverlayStartMs = SystemClock.uptimeMillis();
                            lastSplashDrawMs = splashOverlayStartMs;
                            drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                                    displayTitle, "Loading", -1f, splashOverlayStartMs);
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
            long loopStart = SystemClock.uptimeMillis();
            boolean queueBusy = drainLooper(mainLooper, CALLBACK_BUDGET_MS);
            long choreoNowMs = System.currentTimeMillis();
            if (choreographerDoFrame != null && (choreoNowMs - lastChoreoMs) >= 16) {
                lastChoreoMs = choreoNowMs;
                try { choreographerDoFrame.invoke(choreographer, System.nanoTime(), 0); }
                catch (Throwable ignored) {}
            }
            long callbacksDone = SystemClock.uptimeMillis();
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
                    try {
                        if (input.consume(decor, ev)) {
                            hadInput = dirty = true;
                            continue;
                        }
                    } catch (RuntimeException e) {
                        System.out.println("KEYPAD_WARN " + e);
                        continue;
                    }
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
                        edgeCancelled = false;
                        input.gestures.down(downX, downY, winW);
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
                        if (sFeedBar != null) trackFeedDown(decor, downX, downY);
                        sChainPending = DEBUG_VIEWS;
                        if ((DEBUG_VIEWS || "com.aurora.store".equals(pkgName)) && inputDiagCount < 150) {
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
                        if (input.gestures.reserveMove(mx, my)) {
                            pendingMove = false;
                            if (!edgeCancelled) {
                                edgeCancelled = true;
                                if (sFeedBar != null) sFeedBar.down(null, null, 0, 0);
                                try { input.cancelTouch(decor, activeDownTime, mx, my); }
                                catch (RuntimeException e) { System.out.println("EDGE_CANCEL_WARN " + e); }
                                dirty = true;
                            }
                            continue;
                        }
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
                        int direction = input.gestures.release(ev[2], ev[3]);
                        if (direction != 0) {
                            pendingMove = false;
                            if (sFeedBar != null) sFeedBar.down(null, null, 0, 0);
                            try {
                                if (!edgeCancelled) input.cancelTouch(decor, activeDownTime, ev[2], ev[3]);
                                if (direction != PassportGestures.CANCEL) input.navigate(decor, direction);
                            }
                            catch (RuntimeException e) { System.out.println("EDGE_NAV_WARN " + e); }
                            hadInput = dirty = immediateRender = true;
                            continue;
                        }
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
                        if (sFeedBar != null) sFeedBar.up(ev[2], ev[3]);
                        if (getRunQueueM != null && execActionsM != null) {
                            try {
                                Object rq = getRunQueueM.invoke(null);
                                if (rq != null) execActionsM.invoke(rq, mainHandler);
                            } catch (Throwable ignored) {}
                        }
                        queueBusy |= drainLooper(mainLooper, CALLBACK_BUDGET_MS);
                        View foc = decor.findFocus();
                        if (foc != null && (foc instanceof android.widget.TextView || foc.onCheckIsTextEditor())) {
                            QnxScreenBridge.setVirtualKeyboardVisible(true);
                        }
                        if ((DEBUG_VIEWS || "com.aurora.store".equals(pkgName)) && inputDiagCount < 150) {
                            inputDiagCount++;
                            System.out.println("INPUT_MTOUCH_UP x=" + ev[2] + " y=" + ev[3]
                                    + " focus=" + (foc != null ? (foc.getClass().getSimpleName() + "@" + Integer.toHexString(System.identityHashCode(foc))) : "null"));
                        }
                        if (DEBUG_VIEWS && Math.abs(ev[3] - downY) > 80 && sScrollDiag < 6) {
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
                        if (DEBUG_VIEWS && inputDiagCount < 40 && action != MotionEvent.ACTION_MOVE) {
                            inputDiagCount++;
                            System.out.println("INPUT_POINTER btns=" + ev[1] + " x=" + px + " y=" + py + " act=" + action);
                        }
                        if (action >= 0) {
                            MotionEvent me = MotionEvent.obtain(activeDownTime, now, action, px, py, 0);
                            try { decor.dispatchTouchEvent(me); } catch (Throwable t) {
                                System.out.println("PTR_DISPATCH_WARN err=" + t);
                            }
                            if (sFeedBar != null) {
                                if (action == MotionEvent.ACTION_DOWN) trackFeedDown(decor, (int) px, (int) py);
                                if (action == MotionEvent.ACTION_UP) sFeedBar.up((int) px, (int) py);
                            }
                            me.recycle();
                            dirty = true;
                        }
                    } else if (type == QnxScreenBridge.SCREEN_EVENT_KEYBOARD) {
                        hadInput = true;
                        int flags = ev[1] & 0xFFFF;
                        int mods = (ev[1] >>> 16) & 0xFFFF;
                        int keyAction = (flags & 1) != 0 ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP;
                        int sym = ev[4];
                        if (sym == 0 && ev[3] != 0) sym = ev[3];
                        if (sym >= 0xF0B0 && sym <= 0xF0B9) sym = '0' + (sym - 0xF0B0);
                        else if (sym == 0xF08D) sym = '\n';
                        if (sym == 0xF0E5) {
                            if (keyAction == KeyEvent.ACTION_DOWN) {
                                shiftLocked = !shiftLocked;
                                shiftOneShot = false;
                            }
                            continue;
                        }
                        if (sym == 0xF0E1 || sym == 0xF0E2) {
                            if (keyAction == KeyEvent.ACTION_DOWN) {
                                shiftDown = true;
                                shiftUsed = false;
                            } else {
                                shiftDown = false;
                                if (!shiftUsed) {
                                    if (shiftLocked) {
                                        shiftLocked = false;
                                        shiftOneShot = false;
                                    } else if (shiftOneShot) {
                                        shiftLocked = true;
                                        shiftOneShot = false;
                                    } else {
                                        shiftOneShot = true;
                                    }
                                }
                            }
                            continue;
                        }
                        if (sym == 0xF0E9 || sym == 0xF0EA || sym == 0xF07E || sym == 0xF0E6) {
                            if (keyAction == KeyEvent.ACTION_DOWN) {
                                altDown = true;
                                altUsed = false;
                            } else {
                                altDown = false;
                                if (!altUsed) {
                                    if (altLocked) {
                                        altLocked = false;
                                        altOneShot = false;
                                    } else if (altOneShot) {
                                        altLocked = true;
                                        altOneShot = false;
                                    } else {
                                        altOneShot = true;
                                    }
                                }
                            }
                            continue;
                        }
                        boolean qnxAlt = (mods & 0x0C0C) != 0;
                        boolean qnxShift = (mods & 0x0101) != 0;
                        boolean usedAlt = false;
                        boolean usedShift = false;
                        if (keyAction == KeyEvent.ACTION_DOWN) {
                            immediateRender = true;
                            if (altDown || altOneShot || altLocked || qnxAlt) {
                                altUsed = true;
                                usedAlt = true;
                                int mappedAlt = mapQ20AltChar(sym);
                                if (mappedAlt != 0) sym = mappedAlt;
                                if (!altDown && !altLocked) {
                                    altOneShot = false;
                                }
                            } else if (shiftDown || shiftOneShot || shiftLocked || qnxShift) {
                                shiftUsed = true;
                                usedShift = true;
                                if (sym >= 'a' && sym <= 'z') {
                                    sym = sym - 'a' + 'A';
                                }
                                if (!shiftDown && !shiftLocked) {
                                    shiftOneShot = false;
                                }
                            }
                        }
                        int keyCode = mapQnxKeySym(sym);
                        int meta = (sym >= 'A' && sym <= 'Z') || sym == '_' || sym == '+' || sym == '?' || sym == '"' || sym == ':'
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
                                System.out.println("KEY_DISPATCH_WARN " + t.getClass().getSimpleName());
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
                        if (keyAction == KeyEvent.ACTION_DOWN && foc != null && (!handled || (beforeLen >= 0 && sym >= 0x20 && sym <= 0x7E && !textChanged))) {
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
                        if (keyAction == KeyEvent.ACTION_DOWN && keyDiagCount < 25) {
                            keyDiagCount++;
                            boolean isDigit = (sym >= '0' && sym <= '9');
                            System.out.println("KEY_DIAG flags=0x" + Integer.toHexString(flags)
                                    + " mods=0x" + Integer.toHexString(mods)
                                    + " scan=" + ev[2]
                                    + " alt=" + usedAlt + " shift=" + usedShift
                                    + " isDigit=" + isDigit
                                    + " kc=" + keyCode
                                    + " handled=" + handled
                                    + " len=" + beforeLen + "->" + afterLen);
                        }
                    } else if (DEBUG_VIEWS && type != 2 && type != 12 && inputDiagCount < 150) {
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
            if (splashOverlayActive && screen != null) {
                long upNow = SystemClock.uptimeMillis();
                if (decor.isLayoutRequested() || decor.getWidth() != winW || decor.getHeight() != winH) {
                    int wSpec = View.MeasureSpec.makeMeasureSpec(winW, View.MeasureSpec.EXACTLY);
                    int hSpec = View.MeasureSpec.makeMeasureSpec(winH, View.MeasureSpec.EXACTLY);
                    decor.measure(wSpec, hSpec);
                    decor.layout(0, 0, winW, winH);
                }
                String dismissReason = null;
                if (hasAppContentReady(decor)) {
                    dismissReason = "content";
                } else if (hadInput) {
                    dismissReason = "input";
                } else if (upNow - splashOverlayStartMs >= 6500) {
                    dismissReason = "timeout";
                }
                if (dismissReason != null) {
                    splashOverlayActive = false;
                    recycleSplashIcon();
                    System.out.println("SPLASH_DISMISSED reason=" + dismissReason
                            + " ms=" + (upNow - splashOverlayStartMs));
                    dirty = true;
                    immediateRender = true;
                } else {
                    if (upNow - lastSplashDrawMs >= 40) {
                        lastSplashDrawMs = upNow;
                        drawLoadingSplash(activeCanvas, frameBmp, screen, winW, winH,
                                displayTitle, "Loading", -1f, splashOverlayStartMs);
                    }
                    idleStreak = 0;
                    Thread.sleep(16);
                    continue;
                }
            }
            if ((nowMs - lastTrimCheckMs) >= 2000) {
                lastTrimCheckMs = nowMs;
                Runtime rt = Runtime.getRuntime();
                long maxMem = rt.maxMemory();
                long totalMem = rt.totalMemory();
                long usedMem = totalMem - rt.freeMemory();
                int usedPct = (maxMem > 0) ? (int) ((usedMem * 100L) / maxMem) : 0;
                int heapLevel = (usedPct >= 88) ? 3 : (usedPct >= 80) ? 2 : (usedPct >= 72) ? 1 : 0;
                int navMemLevel = readNavigatorMemoryLevel(navStateBuf);
                int pressure = Math.max(heapLevel, Math.min(3, Math.max(0, navMemLevel)));
                // Escalate immediately during a burst. Don't repeatedly issue
                // low-memory callbacks while the process is doing a blocking GC.
                if (pressure > 0 && (pressure > lastPressure || nowMs - lastTrimSentMs >= 10000)) {
                    lastTrimSentMs = nowMs;
                    int level = pressure >= 3 ? android.content.ComponentCallbacks2.TRIM_MEMORY_COMPLETE
                            : pressure == 2 ? android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL
                            : android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW;
                    System.out.println("MEM_TRIM level=" + level
                            + " usedMB=" + (usedMem / (1024 * 1024))
                            + " totalMB=" + (totalMem / (1024 * 1024))
                            + " maxMB=" + (maxMem / (1024 * 1024))
                            + " navMem=" + navMemLevel);
                    try { finalApp.onTrimMemory(level); } catch (Throwable ignored) {}
                    try { activeAct[0].onTrimMemory(level); } catch (Throwable ignored) {}
                    if (pressure >= 3 || navMemLevel >= 2) {
                        try { finalApp.onLowMemory(); } catch (Throwable ignored) {}
                        try { activeAct[0].onLowMemory(); } catch (Throwable ignored) {}
                    }
                    if (navMemLevel >= 2 || usedPct >= 85) {
                        System.gc();
                        try { dalvik.system.VMRuntime.getRuntime().trimHeap(); } catch (Throwable ignored) {}
                    }
                }
                if (pressure >= 2 && "1".equals(System.getenv("AOSP7_HEAP_DIAG"))) {
                    HeapDiag.once(rootBaseEarly, appClassLoader, usedMem, maxMem);
                }
                lastPressure = pressure;
            }
            int curVideoFrameGen = android.view.Surface.sBb10VideoFrameGen;
            if (curVideoFrameGen != lastVideoFrameGen) {
                lastVideoFrameGen = curVideoFrameGen;
                lastFrameArrival = SystemClock.uptimeMillis();
                pendingVideoFrame = true;
            }
            boolean fullDraw = (dirty && (immediateRender || nowMs - lastDirtyRender >= 8))
                    || ((decor.isDirty() || decor.isLayoutRequested()) && nowMs - lastDirtyRender >= 16);
            boolean videoOnlyDraw = !fullDraw && pendingVideoFrame && (nowMs - lastDirtyRender >= 16);
            long renderStart = SystemClock.uptimeMillis();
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
                renderFrame(decor, activeCanvas, frameBmp, winW, winH, screen, null, null, clipToUse, true);
                dirty = false;
                pendingVideoFrame = false;
                lastDirtyRender = nowMs;
                didRender = true;
            }
            long loopEnd = SystemClock.uptimeMillis();
            if (screen != null && loopEnd - loopStart >= 250 && loopEnd - lastSlowLoopLog >= 2000) {
                lastSlowLoopLog = loopEnd;
                Runtime rt = Runtime.getRuntime();
                System.out.println("SLOW_LOOP callbacksMs=" + (callbacksDone - loopStart)
                        + " inputAndTrimMs=" + (renderStart - callbacksDone)
                        + " renderMs=" + (loopEnd - renderStart)
                        + " usedMB=" + ((rt.totalMemory() - rt.freeMemory()) / (1024 * 1024)));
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
            if (hadInput || didRender || queueBusy) {
                idleSinceMs = SystemClock.uptimeMillis();
                idleStreak = 0;
            } else {
                if (prewarm && screen == null) {
                    Thread.sleep(SystemClock.uptimeMillis() - idleSinceMs > 2000 ? 100 : 20);
                } else if (decor.isDirty() || decor.isLayoutRequested() || pendingVideoFrame) {
                    idleStreak = 0;
                    Thread.sleep(2);
                } else if (screen != null) {
                    idleStreak++;
                    // MediaCodec publishes frames without waking Screen. Poll promptly
                    // during playback, then return to the normal idle input wait.
                    long waitMs = SystemClock.uptimeMillis() - lastFrameArrival < 150
                            ? 6 : (SystemClock.uptimeMillis() - idleSinceMs > 2000 ? 64 : (idleStreak > 8 ? 32 : 16));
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

        recycleSplashIcon();
        if (frameBmp != null && !frameBmp.isRecycled()) {
            frameBmp.recycle();
        }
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
            Configuration cfg, Intent request) throws Exception {
        Class<?> actCls = appClassLoader.loadClass(activityClassName);
        Activity activity = (Activity) actCls.newInstance();
        IBinder token = new Binder();
        Intent launchIntent = request;
        if (launchIntent == null) {
            launchIntent = new Intent(Intent.ACTION_MAIN)
                    .addCategory(Intent.CATEGORY_LAUNCHER)
                    .setComponent(new ComponentName(pkgName, activityClassName));
        }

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
                ActivityThread.currentActivityThread(),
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
        if (DEBUG_VIEWS && sMoveDiagCount < 40) {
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

    private static View touchChild(ViewGroup group) throws ReflectiveOperationException {
        if (sFirstTouchTargetField == null) {
            sFirstTouchTargetField = ViewGroup.class.getDeclaredField("mFirstTouchTarget");
            sFirstTouchTargetField.setAccessible(true);
        }
        if (sTouchTargetChildField == null) {
            Class<?> ttCls = Class.forName("android.view.ViewGroup$TouchTarget");
            sTouchTargetChildField = ttCls.getDeclaredField("child");
            sTouchTargetChildField.setAccessible(true);
        }
        Object target = sFirstTouchTargetField.get(group);
        return target == null ? null : (View) sTouchTargetChildField.get(target);
    }

    private static void trackFeedDown(View root, int x, int y) {
        try {
            View v = root;
            while (v instanceof ViewGroup) {
                View child = touchChild((ViewGroup) v);
                if ("com.facebook.lite.ui.LiteSwipeRefreshLayout".equals(v.getClass().getName())) {
                    sFeedBar.down((ViewGroup) v, child, x, y);
                    return;
                }
                v = child;
            }
            sFeedBar.down(null, null, x, y);
        } catch (ReflectiveOperationException e) {
            System.out.println("FEED_BAR_UNAVAILABLE err=" + e);
            sFeedBar = null;
        }
    }

    private static void logTouchChain(View root) {
        try {
            View v = root;
            int depth = 0;
            int[] loc = new int[2];
            while (v instanceof ViewGroup && depth < 25) {
                View child = touchChild((ViewGroup) v);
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
            Canvas c = new PassportCanvas(screen, ptr, effDpi);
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
        int vw = vv.getWidth();
        int vh = vv.getHeight();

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
        if (DEBUG_VIEWS) {
            vv.getLocationInWindow(sGeomLoc);
            int vLocX = sGeomLoc[0];
            int vLocY = sGeomLoc[1];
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

    private static void limitDrawingLayers(View v) {
        if (v == null || v.getVisibility() == View.GONE) return;
        int lt = v.getLayerType();
        if (lt == View.LAYER_TYPE_NONE && v.isDrawingCacheEnabled()) {
            v.setDrawingCacheEnabled(false);
            v.destroyDrawingCache();
        }
        // Without RenderNode, Android falls back to an isolated bitmap for a
        // requested layer. Removing it makes CLEAR/DST_OUT punch black holes
        // through avatars and chat bubbles into the EGL framebuffer. Keep
        // small masks, but don't allocate full-window caches for feed photos.
        long pixels = (long) v.getWidth() * v.getHeight();
        if (lt != View.LAYER_TYPE_NONE && pixels > 256 * 1024L) {
            if (sStripLayerLogs < 20) {
                sStripLayerLogs++;
                System.out.println("STRIP_SW_LAYER cls=" + v.getClass().getSimpleName()
                        + " size=" + v.getWidth() + "x" + v.getHeight() + " layer=" + lt);
            }
            v.setLayerType(View.LAYER_TYPE_NONE, null);
            v.destroyDrawingCache();
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            int n = vg.getChildCount();
            for (int i = 0; i < n; i++) {
                limitDrawingLayers(vg.getChildAt(i));
            }
        }
    }

    private static void initSplashPaints() {
        if (sSplashPaintsReady) return;
        sSplashPaintsReady = true;
        sSplashBgPaint = new Paint();
        sSplashBgPaint.setColor(Color.BLACK);

        sSplashRingTrackPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashRingTrackPaint.setStyle(Paint.Style.STROKE);
        sSplashRingTrackPaint.setColor(0xFF1E262C);

        sSplashRingArcPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashRingArcPaint.setStyle(Paint.Style.STROKE);
        sSplashRingArcPaint.setStrokeCap(Paint.Cap.ROUND);
        sSplashRingArcPaint.setColor(0xFF00A8DF);

        sSplashIconTilePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashIconTilePaint.setColor(0xFF1D3342);

        sSplashIconBorderPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashIconBorderPaint.setStyle(Paint.Style.STROKE);
        sSplashIconBorderPaint.setColor(0xFF364654);

        sSplashMonoPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashMonoPaint.setColor(0xFFD8E6F0);
        sSplashMonoPaint.setTextAlign(Paint.Align.CENTER);
        sSplashMonoPaint.setTypeface(Typeface.DEFAULT_BOLD);

        sSplashTitlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashTitlePaint.setColor(0xFFF0F0F0);
        sSplashTitlePaint.setTextAlign(Paint.Align.CENTER);
        sSplashTitlePaint.setTypeface(Typeface.DEFAULT_BOLD);

        sSplashSubPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashSubPaint.setColor(0xFF969696);
        sSplashSubPaint.setTextAlign(Paint.Align.CENTER);

        sSplashFootPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashFootPaint.setColor(0xFF5A6570);
        sSplashFootPaint.setTextAlign(Paint.Align.CENTER);

        sSplashBarTrackPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashBarTrackPaint.setColor(0xFF191919);

        sSplashBarFillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        sSplashBarFillPaint.setColor(0xFF00A8DF);

        sSplashBmpPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    }

    private static void loadSplashIcon(String apkName, String rootBase) {
        if (sSplashIconLoaded) return;
        sSplashIconLoaded = true;
        String[] candidates = new String[]{
            "/accounts/1000/shared/misc/bb10a7_icons/" + apkName + ".png",
            rootBase + "/data/icons/" + apkName + ".png",
            "/apps/net.vndns.bb10android7.testDev_b10android7483c3a55/native/assets/icon.png"
        };
        for (int i = 0; i < candidates.length; i++) {
            try {
                File f = new File(candidates[i]);
                if (f.isFile() && f.length() > 0) {
                    Bitmap b = BitmapFactory.decodeFile(candidates[i]);
                    if (b != null) {
                        sSplashIconBmp = b;
                        return;
                    }
                }
            } catch (Throwable ignored) {}
        }
    }

    private static void recycleSplashIcon() {
        if (sSplashIconBmp != null && !sSplashIconBmp.isRecycled()) {
            sSplashIconBmp.recycle();
        }
        sSplashIconBmp = null;
    }

    private static void drawLoadingSplash(Canvas canvas, Bitmap frameBmp, QnxScreenBridge screen,
                                          int winW, int winH, String appTitle, String subtitle,
                                          float progressFrac, long startMs) {
        if (canvas == null || screen == null) return;
        initSplashPaints();

        float sf = winW / 1440.0f;
        float animT = Math.max(0L, SystemClock.uptimeMillis() - startMs) / 1000.0f;
        float cx = winW * 0.5f;
        float cy = 540.0f * sf;

        canvas.drawColor(Color.BLACK);

        // Centered icon / monogram tile
        float iconSz = Math.max(68.0f, 144.0f * sf);
        float halfIcon = iconSz * 0.5f;
        float iconRad = Math.max(14.0f, 30.0f * sf);
        sSplashIconRect.set(cx - halfIcon, cy - halfIcon, cx + halfIcon, cy + halfIcon);
        if (sSplashIconBmp != null && !sSplashIconBmp.isRecycled()) {
            canvas.drawBitmap(sSplashIconBmp, null, sSplashIconRect, sSplashBmpPaint);
        } else {
            canvas.drawRoundRect(sSplashIconRect, iconRad, iconRad, sSplashIconTilePaint);
            sSplashIconBorderPaint.setStrokeWidth(Math.max(1.5f, 2.0f * sf));
            canvas.drawRoundRect(sSplashIconRect, iconRad, iconRad, sSplashIconBorderPaint);
            String mono = "A";
            if (appTitle != null && appTitle.length() > 0) {
                char c0 = Character.toUpperCase(appTitle.charAt(0));
                int sp = appTitle.indexOf(' ');
                if (sp >= 0 && sp + 1 < appTitle.length()) {
                    mono = "" + c0 + Character.toUpperCase(appTitle.charAt(sp + 1));
                } else if (appTitle.length() > 1) {
                    mono = "" + c0 + Character.toUpperCase(appTitle.charAt(1));
                } else {
                    mono = "" + c0;
                }
            }
            sSplashMonoPaint.setTextSize(Math.max(24.0f, 52.0f * sf));
            canvas.drawText(mono, cx, cy + sSplashMonoPaint.getTextSize() * 0.35f, sSplashMonoPaint);
        }

        // Rotating cyan ring matching bb10_android7_bar.c
        float ringR = 104.0f * sf;
        float strokeW = Math.max(3.5f, 8.0f * sf);
        sSplashRingTrackPaint.setStrokeWidth(strokeW);
        sSplashRingArcPaint.setStrokeWidth(strokeW);
        sSplashRect.set(cx - ringR, cy - ringR, cx + ringR, cy + ringR);
        canvas.drawOval(sSplashRect, sSplashRingTrackPaint);
        float startDeg = (animT * 320.0f) % 360.0f;
        canvas.drawArc(sSplashRect, startDeg, 110.0f, false, sSplashRingArcPaint);

        // Title & animated subtitle
        String showTitle = (appTitle != null && appTitle.length() > 0) ? appTitle : "Android App";
        sSplashTitlePaint.setTextSize(Math.max(22.0f, 48.0f * sf));
        canvas.drawText(showTitle, cx, 742.0f * sf, sSplashTitlePaint);

        int dotIdx = ((int) (animT * 2.5f)) & 3;
        String showSub = ((subtitle != null && subtitle.length() > 0) ? subtitle : "Loading") + sSplashDots[dotIdx];
        sSplashSubPaint.setTextSize(Math.max(14.0f, 28.0f * sf));
        canvas.drawText(showSub, cx, 804.0f * sf, sSplashSubPaint);

        // Slim pill progress bar (determinate >= 0, indeterminate sliding < 0)
        float barW = 520.0f * sf;
        float barH = Math.max(6.0f, 10.0f * sf);
        float barX = cx - barW * 0.5f;
        float barY = 868.0f * sf;
        float barRad = barH * 0.5f;
        sSplashRect.set(barX, barY, barX + barW, barY + barH);
        canvas.drawRoundRect(sSplashRect, barRad, barRad, sSplashBarTrackPaint);

        if (progressFrac >= 0.0f) {
            float f = Math.min(1.0f, progressFrac);
            float fw = Math.max(barH, barW * f);
            sSplashRect.set(barX, barY, Math.min(barX + barW, barX + fw), barY + barH);
            canvas.drawRoundRect(sSplashRect, barRad, barRad, sSplashBarFillPaint);
        } else {
            float p = (animT * 0.7f) % 1.0f;
            float eased = 0.5f - 0.5f * (float) Math.cos(p * Math.PI);
            float segW = barW * 0.33f;
            float sx0 = barX - segW + eased * (barW + segW);
            float dx0 = Math.max(barX, sx0);
            float dx1 = Math.min(barX + barW, sx0 + segW);
            if (dx1 > dx0) {
                sSplashRect.set(dx0, barY, dx1, barY + barH);
                canvas.drawRoundRect(sSplashRect, barRad, barRad, sSplashBarFillPaint);
            }
        }

        // Subtle footer
        sSplashFootPaint.setTextSize(Math.max(12.0f, 24.0f * sf));
        canvas.drawText("BB10 Android 7  \u2022  Android 7.1.2", cx, 1368.0f * sf, sSplashFootPaint);

        if (screen.isGpuEnabled()) {
            screen.gpuSwap();
        } else if (frameBmp != null) {
            screen.present(frameBmp, null);
        }
    }

    private static boolean hasAppContentReady(View decor) {
        if (decor == null) return false;
        View content = decor.findViewById(android.R.id.content);
        if (content == null) content = decor;
        int[] stats = new int[]{0, 0}; // [0]=nodesVisited, [1]=visibleDescendants
        return hasContentRecursive(content, content, 0, stats) || stats[1] >= 4;
    }

    private static boolean hasContentRecursive(View v, View root, int depth, int[] stats) {
        if (v == null || depth > 10 || stats[0] >= 64) return false;
        stats[0]++;
        if (v != root) {
            if (v.getVisibility() != View.VISIBLE || v.getWidth() <= 0 || v.getHeight() <= 0) {
                return false;
            }
            stats[1]++;
            if (v instanceof TextView) {
                CharSequence t = ((TextView) v).getText();
                if (t != null && t.length() > 0) return true;
            } else if (v instanceof ImageView) {
                if (((ImageView) v).getDrawable() != null) return true;
            } else if (v instanceof android.view.SurfaceView) {
                android.view.SurfaceHolder h = ((android.view.SurfaceView) v).getHolder();
                if (h != null && android.view.Surface.bb10GetFrameBitmap(h.getSurface()) != null) {
                    return true;
                }
            } else if (v instanceof android.view.TextureView) {
                android.graphics.SurfaceTexture st = ((android.view.TextureView) v).getSurfaceTexture();
                if (st != null && android.view.Surface.bb10GetFrameBitmap(st) != null) {
                    return true;
                }
            }
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            int n = vg.getChildCount();
            for (int i = 0; i < n; i++) {
                if (hasContentRecursive(vg.getChildAt(i), root, depth + 1, stats)) {
                    return true;
                }
                if (stats[0] >= 64) break;
            }
        }
        return false;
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
        return renderFrame(decor, canvas, frameBmp, winW, winH, screen, savePngPath, label, clipRect, false);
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
            Rect clipRect,
            boolean videoOnly) throws Exception {
        if (clipRect == null && !videoOnly) {
            boolean didLayout = false;
            if (label != null || decor.isLayoutRequested()
                    || decor.getWidth() != winW || decor.getHeight() != winH) {
                int wSpec = View.MeasureSpec.makeMeasureSpec(winW, View.MeasureSpec.EXACTLY);
                int hSpec = View.MeasureSpec.makeMeasureSpec(winH, View.MeasureSpec.EXACTLY);
                decor.measure(wSpec, hSpec);
                decor.layout(0, 0, winW, winH);
                didLayout = true;
            }
            if (sFeedBar != null) sFeedBar.beforeDraw(decor);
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
            // ViewRootImpl.draw() always fires OnDrawListeners. Facebook Lite's RenderCore adds one
            // per attached item and removes it from onDraw; without this they leak (hprof: ~3.8k
            // listeners retaining ~190k layout nodes -> OOM).
            try {
                decor.getViewTreeObserver().dispatchOnDraw();
            } catch (Throwable t) {
                if (!sVtoDrawWarned) {
                    sVtoDrawWarned = true;
                    System.out.println("VTO_DRAW_WARN err=" + t);
                }
            }
        }

        boolean isGpu = (screen != null && screen.isGpuEnabled() && savePngPath == null && canvas != null);
        if (clipRect == null && !videoOnly) {
            centerReelsVideoIfNeeded(decor, winW, winH);
        }
        if (isGpu && !videoOnly) {
            limitDrawingLayers(decor);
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
        drainLooper(looper, 0);
    }

    private static boolean drainLooper(Looper looper, int budgetMs) {
        try {
            return QnxMessagePump.drain(looper.getQueue(), budgetMs);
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

    private static int mapQ20AltChar(int sym) {
        char c = (sym >= 'A' && sym <= 'Z') ? (char) (sym - 'A' + 'a') : (char) sym;
        switch (c) {
            case 'q': return '#';
            case 'w': return '1';
            case 'e': return '2';
            case 'r': return '3';
            case 't': return '(';
            case 'y': return ')';
            case 'u': return '_';
            case 'i': return '-';
            case 'o': return '+';
            case 'p': return '@';
            case 'a': return '*';
            case 's': return '4';
            case 'd': return '5';
            case 'f': return '6';
            case 'g': return '/';
            case 'h': return ':';
            case 'j': return ';';
            case 'k': return '\'';
            case 'l': return '"';
            case 'z': return '7';
            case 'x': return '8';
            case 'c': return '9';
            case 'v': return '?';
            case 'b': return '!';
            case 'n': return ',';
            case 'm': return '.';
            default: return 0;
        }
    }

    private static int mapQnxKeySym(int sym) {
        if (sym >= 'a' && sym <= 'z') return KeyEvent.KEYCODE_A + (sym - 'a');
        if (sym >= 'A' && sym <= 'Z') return KeyEvent.KEYCODE_A + (sym - 'A');
        if (sym >= '0' && sym <= '9') return KeyEvent.KEYCODE_0 + (sym - '0');
        if (sym == 0xF00D || sym == '\r' || sym == '\n') return KeyEvent.KEYCODE_ENTER;
        if (sym == 0xF008 || sym == '\b') return KeyEvent.KEYCODE_DEL;
        if (sym == 0xF009 || sym == '\t') return KeyEvent.KEYCODE_TAB;
        if (sym == 0xF051) return KeyEvent.KEYCODE_DPAD_LEFT;
        if (sym == 0xF052) return KeyEvent.KEYCODE_DPAD_UP;
        if (sym == 0xF053) return KeyEvent.KEYCODE_DPAD_RIGHT;
        if (sym == 0xF054) return KeyEvent.KEYCODE_DPAD_DOWN;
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

    private static final byte[] NAV_MEM_KEY = "memory_level:n:".getBytes();

    private static int readNavigatorMemoryLevel(byte[] buf) {
        java.io.FileInputStream fis = null;
        try {
            fis = new java.io.FileInputStream("/pps/services/navigator/state");
            int n = fis.read(buf, 0, buf.length);
            if (n <= NAV_MEM_KEY.length) return 0;
            outer:
            for (int i = 0; i <= n - NAV_MEM_KEY.length - 1; i++) {
                for (int j = 0; j < NAV_MEM_KEY.length; j++) {
                    if (buf[i + j] != NAV_MEM_KEY[j]) continue outer;
                }
                int idx = i + NAV_MEM_KEY.length;
                if (idx < n && buf[idx] >= '0' && buf[idx] <= '9') {
                    return buf[idx] - '0';
                }
                return 0;
            }
        } catch (Throwable ignored) {
        } finally {
            if (fis != null) {
                try { fis.close(); } catch (Throwable ignored) {}
            }
        }
        return 0;
    }
}
