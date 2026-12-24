package org.bb10.aosp7;

import android.app.ActivityManager;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.ContentProvider;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.IContentProvider;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.IntentSender;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.IPackageManager;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser;
import android.content.pm.ResolveInfo;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.database.DatabaseErrorHandler;
import android.database.sqlite.SQLiteDatabase;
import android.graphics.Bitmap;
import android.graphics.drawable.Drawable;
import android.hardware.display.DisplayManagerGlobal;
import android.hardware.display.IDisplayManager;
import android.net.Uri;
import android.net.NetworkRequest;
import android.net.NetworkCapabilities;
import android.net.ConnectivityManager;
import android.os.Message;
import android.os.Messenger;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.UserHandle;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.DisplayAdjustments;
import android.view.DisplayInfo;
import android.view.LayoutInflater;
import android.view.Surface;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.WindowManagerImpl;
import android.view.accessibility.AccessibilityManager;
import android.view.accessibility.IAccessibilityManager;
import android.view.inputmethod.InputMethodManager;
import com.android.internal.view.IInputMethodManager;

import com.android.internal.policy.PhoneLayoutInflater;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Real Context implementation backed by AOSP 7.1.2 AssetManager, Resources,
 * PackageParser metadata, SQLiteDatabase, file-backed SharedPreferences,
 * PhoneLayoutInflater, and a 1440x1440 BB10 Passport Display/WindowManager.
 */
public final class Aosp7HostContext extends Context {
    public interface ActivityStarter {
        void startActivity(Intent intent);
        boolean finishActivity(IBinder token);
    }

    private final PackageParser.Package mParsedPkg;
    private final ApplicationInfo mAppInfo;
    private final PackageInfo mPkgInfo;
    private final AssetManager mAssets;
    private final Resources mResources;
    private final ClassLoader mClassLoader;
    private final File mDataDir;
    private final File mFilesDir;
    private final File mCacheDir;
    private final File mDbDir;
    private final File mPrefsDir;
    private final Looper mMainLooper;
    private final Display mDefaultDisplay;
    private final WindowManager mWindowManager;
    private final ContentResolver mContentResolver;
    private final PackageManager mPackageManager;
    private final Map<String, SharedPreferences> mPrefsCache = new HashMap<>();
    private final Map<String, SQLiteDatabase> mDbCache = new HashMap<>();
    private final CopyOnWriteArrayList<DynamicReceiver> mDynamicReceivers = new CopyOnWriteArrayList<>();
    private final Map<String, android.app.Service> mRunningServices = new ConcurrentHashMap<>();
    private final Map<ServiceConnection, String> mBoundConns = new ConcurrentHashMap<>();
    private final Map<Object, ScheduledFuture<?>> mScheduledAlarms = new ConcurrentHashMap<>();
    private final AtomicInteger mNextStartId = new AtomicInteger(1);
    private final Handler mMainHandler;
    private ScheduledExecutorService mAlarmExec;
    private Context mApplicationContext;

    private LayoutInflater mInflater;
    private android.hardware.display.DisplayManager mDisplayManager;
    private ActivityManager mActivityManager;
    private android.os.PowerManager mPowerManager;
    private android.net.ConnectivityManager mConnectivityManager;
    private android.os.storage.StorageManager mStorageManager;
    private android.telephony.TelephonyManager mTelephonyManager;
    private android.media.AudioManager mAudioManager;
    private android.bluetooth.BluetoothManager mBluetoothManager;
    private android.view.accessibility.CaptioningManager mCaptioningManager;
    private android.content.ClipboardManager mClipboardManager;
    private android.net.wifi.WifiManager mWifiManager;
    private android.os.BatteryManager mBatteryManager;
    private android.app.NotificationManager mNotificationManager;
    private android.app.AlarmManager mAlarmManager;
    private android.telephony.SubscriptionManager mSubscriptionManager;
    private android.accounts.AccountManager mAccountManager;
    private android.app.job.JobScheduler mJobScheduler;
    private android.hardware.SensorManager mSensorManager;
    private android.appwidget.AppWidgetManager mAppWidgetManager;
    private android.os.UserManager mUserManager;
    private static volatile Aosp7HostContext current;
    private final HostPackageInstaller installer;
    void setInstallConfirmation(HostPackageInstaller.Confirmation c) { installer.confirmation = c; }
    private static int sWinW = 1440;
    private static int sWinH = 1440;

    public static void setWindowSize(int w, int h) {
        if (w > 0) sWinW = w;
        if (h > 0) sWinH = h;
    }

    private Resources.Theme mTheme;
    private int mThemeResId;
    private ActivityStarter mStarter;
    private final HostWebView webView;

    public Aosp7HostContext(
            PackageParser.Package parsedPkg,
            ApplicationInfo appInfo,
            PackageInfo pkgInfo,
            AssetManager assets,
            Resources resources,
            ClassLoader classLoader,
            File dataDir,
            Looper mainLooper,
            Display defaultDisplay) {
        mParsedPkg = parsedPkg;
        mAppInfo = appInfo;
        mPkgInfo = pkgInfo;
        mAssets = assets;
        mResources = resources;
        mClassLoader = classLoader;
        mDataDir = dataDir;
        mFilesDir = new File(dataDir, "files");
        mCacheDir = new File(dataDir, "cache");
        mDbDir = new File(dataDir, "databases");
        mPrefsDir = new File(dataDir, "shared_prefs");
        mFilesDir.mkdirs();
        mCacheDir.mkdirs();
        mDbDir.mkdirs();
        mPrefsDir.mkdirs();
        mMainLooper = mainLooper;
        mMainHandler = new Handler(mainLooper);
        mDefaultDisplay = defaultDisplay;
        mWindowManager = new WindowManagerImpl(this);
        mContentResolver = new HostContentResolver(this);
        current = this;
        installer = new HostPackageInstaller(this);
        mPackageManager = buildPackageManager();
        webView = HostWebView.install(this);
        getSystemService(NOTIFICATION_SERVICE);
        mThemeResId = (appInfo.theme != 0) ? appInfo.theme : com.android.internal.R.style.Theme_Material_Light;
    }

    public void setActivityStarter(ActivityStarter starter) {
        mStarter = starter;
    }

    public static void installHostSystemSingletons() {
        try {
            Class<?> iwsCls = Class.forName("android.view.IWindowSession");
            final java.util.WeakHashMap<Object, Integer> winVisMap = new java.util.WeakHashMap<>();
            final Object iwsProxy = Proxy.newProxyInstance(
                    iwsCls.getClassLoader(),
                    new Class<?>[]{ iwsCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String m = method.getName();
                            if ("addToDisplay".equals(m) || "addToDisplayWithoutInputChannel".equals(m)
                                    || "add".equals(m) || "addWithoutInputChannel".equals(m)) {
                                if (args != null) {
                                    for (int i = 0; i < args.length; i++) {
                                        if (args[i] instanceof android.graphics.Rect) {
                                            ((android.graphics.Rect) args[i]).set(0, 0, 0, 0);
                                        }
                                    }
                                }
                                return android.view.WindowManagerGlobal.ADD_OKAY
                                        | android.view.WindowManagerGlobal.ADD_FLAG_APP_VISIBLE;
                            }
                            if ("relayout".equals(m) && args != null) {
                                Object win = args.length > 0 ? args[0] : null;
                                int reqW = (args.length > 3 && args[3] instanceof Integer) ? (Integer) args[3] : 0;
                                int reqH = (args.length > 4 && args[4] instanceof Integer) ? (Integer) args[4] : 0;
                                int vis = (args.length > 5 && args[5] instanceof Integer) ? (Integer) args[5] : View.VISIBLE;
                                for (int i = 0; i < args.length; i++) {
                                    if (args[i] instanceof android.graphics.Rect) {
                                        if (i == 7) {
                                            ((android.graphics.Rect) args[i]).set(0, 0, reqW > 0 ? reqW : sWinW, reqH > 0 ? reqH : sWinH);
                                        } else {
                                            ((android.graphics.Rect) args[i]).set(0, 0, 0, 0);
                                        }
                                    }
                                }
                                Integer prevVis = (win != null) ? winVisMap.get(win) : null;
                                if (win != null) {
                                    winVisMap.put(win, vis);
                                }
                                if (prevVis == null) {
                                    return android.view.WindowManagerGlobal.RELAYOUT_RES_FIRST_TIME
                                            | android.view.WindowManagerGlobal.RELAYOUT_RES_SURFACE_CHANGED;
                                } else if (prevVis != View.VISIBLE && vis == View.VISIBLE) {
                                    return android.view.WindowManagerGlobal.RELAYOUT_RES_SURFACE_CHANGED;
                                } else {
                                    return 0;
                                }
                            }
                            if ("getDisplayFrame".equals(m) && args != null && args.length > 1
                                    && args[1] instanceof android.graphics.Rect) {
                                ((android.graphics.Rect) args[1]).set(0, 0, sWinW, sWinH);
                                return null;
                            }
                            if ("getInTouchMode".equals(m)) return Boolean.FALSE;
                            if ("outOfMemory".equals(m)) return Boolean.FALSE;
                            return defaultReturn(method.getReturnType());
                        }
                    });

            Class<?> iwmCls = Class.forName("android.view.IWindowManager");
            Object iwmProxy = Proxy.newProxyInstance(
                    iwmCls.getClassLoader(),
                    new Class<?>[]{ iwmCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("getCurrentAnimatorScale".equals(name)) return 1.0f;
                            if ("getAnimationScale".equals(name)) return 1.0f;
                            if ("hasNavigationBar".equals(name)) return Boolean.FALSE;
                            if ("getInitialDisplayDensity".equals(name) || "getBaseDisplayDensity".equals(name)) {
                                return 480;
                            }
                            if ("openSession".equals(name)) return iwsProxy;
                            return defaultReturn(method.getReturnType());
                        }
                    });

            Class<?> wmgCls = Class.forName("android.view.WindowManagerGlobal");
            Field fWms = wmgCls.getDeclaredField("sWindowManagerService");
            fWms.setAccessible(true);
            fWms.set(null, iwmProxy);
            Field fWs = wmgCls.getDeclaredField("sWindowSession");
            fWs.setAccessible(true);
            fWs.set(null, iwsProxy);
        } catch (Throwable t) {
            System.out.println("WARN installHostSystemSingletons WM: " + t);
        }

        try {
            Class<?> iamCls = Class.forName("android.app.IActivityManager");
            Object iamProxy = Proxy.newProxyInstance(
                    iamCls.getClassLoader(),
                    new Class<?>[]{ iamCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("finishActivity".equals(name) && current != null && current.mStarter != null) {
                                return current.mStarter.finishActivity((IBinder) args[0]);
                            }
                            if ("getIntentSender".equals(name) && current != null && args != null) {
                                if (args[5] == null) return null;
                                return current.new LocalSender(((Number) args[0]).intValue(), ((Intent[]) args[5])[0], ((Number) args[7]).intValue());
                            }
                            if ("sendIntentSender".equals(name) && args != null && args[0] instanceof LocalSender) {
                                LocalSender sender = (LocalSender) args[0];
                                sender.deliver(((Number) args[1]).intValue(), (Intent) args[2]);
                                return 0;
                            }
                            if ("setServiceForeground".equals(name) && current != null && args != null && args.length >= 5) {
                                try {
                                    int id = ((Number) args[2]).intValue();
                                    android.app.Notification n = (args[3] instanceof android.app.Notification)
                                            ? (android.app.Notification) args[3] : null;
                                    android.app.NotificationManager nm = (android.app.NotificationManager)
                                            current.getSystemService(NOTIFICATION_SERVICE);
                                    if (nm != null && id != 0) {
                                        if (n != null) {
                                            nm.notify(id, n);
                                        } else {
                                            nm.cancel(id);
                                        }
                                    }
                                } catch (Throwable t) {
                                    System.out.println("SVC_FG_WARN " + t);
                                }
                                return null;
                            }
                            if ("getMemoryInfo".equals(name) && args != null
                                    && args[0] instanceof ActivityManager.MemoryInfo) {
                                // The app can only allocate within its isolated ART heap.
                                // Reporting empty values leaves cache managers blind to pressure.
                                ActivityManager.MemoryInfo info = (ActivityManager.MemoryInfo) args[0];
                                Runtime rt = Runtime.getRuntime();
                                info.totalMem = rt.maxMemory();
                                info.availMem = Math.max(0L, info.totalMem - rt.totalMemory() + rt.freeMemory());
                                info.threshold = info.totalMem / 4;
                                info.lowMemory = info.availMem <= info.threshold;
                                return null;
                            }
                            if ("showSoftInput".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(true); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            if ("hideSoftInputFromWindow".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(false); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            if ("getDeviceConfigurationInfo".equals(name)) {
                                android.content.pm.ConfigurationInfo ci =
                                        new android.content.pm.ConfigurationInfo();
                                ci.reqGlEsVersion = 0x20000; // OpenGL ES 2.0 (Adreno 330)
                                ci.reqTouchScreen = 1;
                                return ci;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            Class<?> amnCls = Class.forName("android.app.ActivityManagerNative");
            Field fDef = amnCls.getDeclaredField("gDefault");
            fDef.setAccessible(true);
            Object singleton = fDef.get(null);
            Field fInst = Class.forName("android.util.Singleton").getDeclaredField("mInstance");
            fInst.setAccessible(true);
            fInst.set(singleton, iamProxy);
        } catch (Throwable t) {
            System.out.println("WARN installHostSystemSingletons AM: " + t);
        }

        try {
            final File sdDir = new File("/var/bb10-android7-root/aosp7/data/sdcard");
            sdDir.mkdirs();
            final android.os.storage.StorageVolume primaryVol = new android.os.storage.StorageVolume(
                    "emulated;0",
                    0x00010001,
                    sdDir,
                    "Internal Storage",
                    true,
                    false,
                    true,
                    0L,
                    false,
                    0L,
                    UserHandle.SYSTEM,
                    null,
                    android.os.Environment.MEDIA_MOUNTED);
            Class<?> imsCls = Class.forName("android.os.storage.IMountService");
            final Object imsProxy = Proxy.newProxyInstance(
                    imsCls.getClassLoader(),
                    new Class<?>[]{ imsCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String m = method.getName();
                            if ("getVolumeList".equals(m)) {
                                return new android.os.storage.StorageVolume[]{ primaryVol };
                            }
                            if ("getVolumeState".equals(m)) {
                                return android.os.Environment.MEDIA_MOUNTED;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            android.os.Binder mountBinder = new android.os.Binder() {
                @Override
                public android.os.IInterface queryLocalInterface(String descriptor) {
                    if ("IMountService".equals(descriptor) || "android.os.storage.IMountService".equals(descriptor)) {
                        return (android.os.IInterface) imsProxy;
                    }
                    return null;
                }
            };
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            try {
                Class<?> ismCls = Class.forName("android.os.IServiceManager");
                Object ismProxy = Proxy.newProxyInstance(
                        ismCls.getClassLoader(),
                        new Class<?>[]{ ismCls },
                        new InvocationHandler() {
                            @Override
                            public Object invoke(Object proxy, Method method, Object[] args) {
                                if ("listServices".equals(method.getName())) return new String[0];
                                return defaultReturn(method.getReturnType());
                            }
                        });
                Field fSm = smCls.getDeclaredField("sServiceManager");
                fSm.setAccessible(true);
                fSm.set(null, ismProxy);
            } catch (Throwable ignored) {}

            Class<?> inpCls = Class.forName("android.net.INetworkPolicyManager");
            final Object inpProxy = Proxy.newProxyInstance(
                    inpCls.getClassLoader(),
                    new Class<?>[]{ inpCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            if ("getRestrictBackgroundByCaller".equals(method.getName())) {
                                return 1; // RESTRICT_BACKGROUND_STATUS_DISABLED
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            android.os.Binder netPolicyBinder = new android.os.Binder() {
                @Override
                public android.os.IInterface queryLocalInterface(String descriptor) {
                    if ("android.net.INetworkPolicyManager".equals(descriptor)) {
                        return (android.os.IInterface) inpProxy;
                    }
                    return null;
                }
            };

            android.view.InputDevice virtualKbd = null;
            try {
                Constructor<android.view.KeyCharacterMap> kcmCtor =
                        android.view.KeyCharacterMap.class.getDeclaredConstructor(long.class);
                kcmCtor.setAccessible(true);
                android.view.KeyCharacterMap kcm = kcmCtor.newInstance(1L);
                Constructor<android.view.InputDevice> idCtor =
                        android.view.InputDevice.class.getDeclaredConstructor(
                                int.class, int.class, int.class, String.class,
                                int.class, int.class, String.class, boolean.class,
                                int.class, int.class, android.view.KeyCharacterMap.class,
                                boolean.class, boolean.class, boolean.class);
                idCtor.setAccessible(true);
                virtualKbd = idCtor.newInstance(
                        -1, 0, 0, "Virtual", 0, 0, "virtual-keyboard", false,
                        android.view.InputDevice.SOURCE_KEYBOARD,
                        android.view.InputDevice.KEYBOARD_TYPE_ALPHABETIC,
                        kcm, false, false, false);
            } catch (Throwable t) {
                System.out.println("WARN InputDevice init: " + t);
            }
            final android.view.InputDevice fVirtualKbd = virtualKbd;

            Class<?> iimCls = Class.forName("android.hardware.input.IInputManager");
            final Object iimProxy = Proxy.newProxyInstance(
                    iimCls.getClassLoader(),
                    new Class<?>[]{ iimCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String m = method.getName();
                            if ("getInputDeviceIds".equals(m)) return new int[]{ -1 };
                            if ("getInputDevice".equals(m)) return fVirtualKbd;
                            if ("hasKeys".equals(m)) {
                                if (args != null && args.length >= 4 && args[3] instanceof boolean[]) {
                                    boolean[] out = (boolean[]) args[3];
                                    for (int i = 0; i < out.length; i++) out[i] = true;
                                }
                                return Boolean.TRUE;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            android.os.Binder inputBinder = new android.os.Binder() {
                @Override
                public android.os.IInterface queryLocalInterface(String descriptor) {
                    if ("android.hardware.input.IInputManager".equals(descriptor)) {
                        return (android.os.IInterface) iimProxy;
                    }
                    return null;
                }
            };

            Class<?> icsCls = Class.forName("android.content.IContentService");
            final Object icsProxy = Proxy.newProxyInstance(
                    icsCls.getClassLoader(),
                    new Class<?>[]{ icsCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("showSoftInput".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(true); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            if ("hideSoftInputFromWindow".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(false); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            android.os.Binder contentBinder = new android.os.Binder() {
                @Override
                public android.os.IInterface queryLocalInterface(String descriptor) {
                    if ("android.content.IContentService".equals(descriptor)) {
                        return (android.os.IInterface) icsProxy;
                    }
                    return null;
                }
            };

            Class<?> iaosCls = Class.forName("com.android.internal.app.IAppOpsService");
            final Object iaosProxy = Proxy.newProxyInstance(
                    iaosCls.getClassLoader(),
                    new Class<?>[]{ iaosCls },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String m = method.getName();
                            if ("checkAudioOperation".equals(m) || "checkOperation".equals(m)
                                    || "noteOperation".equals(m) || "startOperation".equals(m)
                                    || "checkPackage".equals(m)) {
                                return 0; // AppOpsManager.MODE_ALLOWED
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            android.os.Binder appOpsBinder = new android.os.Binder() {
                @Override
                public android.os.IInterface queryLocalInterface(String descriptor) {
                    if ("com.android.internal.app.IAppOpsService".equals(descriptor)) {
                        return (android.os.IInterface) iaosProxy;
                    }
                    return null;
                }
            };

            Field fCache = smCls.getDeclaredField("sCache");
            fCache.setAccessible(true);
            @SuppressWarnings("unchecked")
            Map<String, IBinder> cache = (Map<String, IBinder>) fCache.get(null);
            if (cache != null) {
                cache.put("mount", mountBinder);
                cache.put(Context.NETWORK_POLICY_SERVICE, netPolicyBinder);
                cache.put(Context.INPUT_SERVICE, inputBinder);
                cache.put(Context.CLIPBOARD_SERVICE, new HostClipboard());
                cache.put(ContentResolver.CONTENT_SERVICE_NAME, contentBinder);
                cache.put(Context.APP_OPS_SERVICE, appOpsBinder);
            }
        } catch (Throwable t) {
            System.out.println("WARN installHostSystemSingletons Mount: " + t);
        }
    }

    public static void installAccessibilityAndImm(Context ctx, Looper looper) {
        try {
            IAccessibilityManager iamProxy = (IAccessibilityManager) Proxy.newProxyInstance(
                    IAccessibilityManager.class.getClassLoader(),
                    new Class<?>[]{ IAccessibilityManager.class },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("showSoftInput".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(true); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            if ("hideSoftInputFromWindow".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(false); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            AccessibilityManager am = new AccessibilityManager(ctx, iamProxy, 0);
            Field fAcc = AccessibilityManager.class.getDeclaredField("sInstance");
            fAcc.setAccessible(true);
            fAcc.set(null, am);
        } catch (Throwable t) {
            System.out.println("WARN installAccessibility: " + t);
        }

        try {
            IInputMethodManager immProxy = (IInputMethodManager) Proxy.newProxyInstance(
                    IInputMethodManager.class.getClassLoader(),
                    new Class<?>[]{ IInputMethodManager.class },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("showSoftInput".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(true); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            if ("hideSoftInputFromWindow".equals(name)) {
                                try { QnxScreenBridge.setVirtualKeyboardVisible(false); } catch (Throwable ignored) {}
                                return Boolean.TRUE;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
            Constructor<InputMethodManager> ctor = InputMethodManager.class.getDeclaredConstructor(
                    IInputMethodManager.class, Looper.class);
            ctor.setAccessible(true);
            InputMethodManager imm = ctor.newInstance(immProxy, looper);
            Field fImm = InputMethodManager.class.getDeclaredField("sInstance");
            fImm.setAccessible(true);
            fImm.set(null, imm);
        } catch (Throwable t) {
            System.out.println("WARN installImm: " + t);
        }
    }

    public static Display installPassportDisplay(int width, int height, int densityDpi) {
        try {
            final DisplayInfo info = new DisplayInfo();
            info.name = "BlackBerry Passport Built-in Screen";
            info.appWidth = width;
            info.appHeight = height;
            info.logicalWidth = width;
            info.logicalHeight = height;
            info.overscanLeft = 0;
            info.overscanTop = 0;
            info.overscanRight = 0;
            info.overscanBottom = 0;
            info.rotation = Surface.ROTATION_0;
            info.logicalDensityDpi = densityDpi;
            info.physicalXDpi = 453f;
            info.physicalYDpi = 453f;
            info.smallestNominalAppWidth = width;
            info.smallestNominalAppHeight = height;
            info.largestNominalAppWidth = width;
            info.largestNominalAppHeight = height;
            info.modeId = 0;
            info.defaultModeId = 0;
            info.supportedModes = new Display.Mode[] {
                    new Display.Mode(0, width, height, 60.0f)
            };
            info.state = Display.STATE_ON;

            IDisplayManager dmProxy = (IDisplayManager) Proxy.newProxyInstance(
                    IDisplayManager.class.getClassLoader(),
                    new Class<?>[]{ IDisplayManager.class },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("getDisplayInfo".equals(name)) {
                                return info;
                            }
                            if ("getDisplayIds".equals(name)) {
                                return new int[]{ Display.DEFAULT_DISPLAY };
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });

            Constructor<DisplayManagerGlobal> ctor = DisplayManagerGlobal.class.getDeclaredConstructor(IDisplayManager.class);
            ctor.setAccessible(true);
            DisplayManagerGlobal dmg = ctor.newInstance(dmProxy);
            Field sInst = DisplayManagerGlobal.class.getDeclaredField("sInstance");
            sInst.setAccessible(true);
            sInst.set(null, dmg);

            return new Display(dmg, Display.DEFAULT_DISPLAY, info, new DisplayAdjustments());
        } catch (Throwable t) {
            throw new RuntimeException("Failed to install Passport Display", t);
        }
    }

    private PackageManager buildPackageManager() {
        try {
            IPackageManager pmProxy = (IPackageManager) Proxy.newProxyInstance(
                    IPackageManager.class.getClassLoader(),
                    new Class<?>[]{ IPackageManager.class },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            String name = method.getName();
                            if ("getPackageInstaller".equals(name)) return installer;
                            if ("getPackageInfo".equals(name)) {
                                String pkg = (args != null && args.length > 0) ? String.valueOf(args[0]) : null;
                                if (webView != null && webView.provider(pkg) != null) return webView.provider(pkg);
                                if (mPkgInfo.packageName.equals(pkg)) {
                                    return mPkgInfo;
                                }
                                List<PackageInfo> found = HostPackages.installed(mPkgInfo, pkg, args != null && args.length > 1 ? ((Number) args[1]).intValue() : 0);
                                return found.isEmpty() ? null : found.get(0);
                            }
                            if ("getApplicationInfo".equals(name)) {
                                String pkg = (args != null && args.length > 0) ? String.valueOf(args[0]) : null;
                                if (webView != null && webView.provider(pkg) != null) return webView.provider(pkg).applicationInfo;
                                if (mAppInfo.packageName.equals(pkg)) {
                                    return mAppInfo;
                                }
                                List<PackageInfo> found = HostPackages.installed(mPkgInfo, pkg, 0);
                                return found.isEmpty() ? null : found.get(0).applicationInfo;
                            }
                            if ("getInstalledPackages".equals(name)) {
                                int flags = args == null || args.length == 0 ? 0 : ((Number) args[0]).intValue();
                                return new android.content.pm.ParceledListSlice<>(HostPackages.installed(mPkgInfo, null, flags));
                            }
                            if ("getInstalledApplications".equals(name)) {
                                int flags = args == null || args.length == 0 ? 0 : ((Number) args[0]).intValue();
                                List<ApplicationInfo> apps = new ArrayList<>();
                                for (PackageInfo info : HostPackages.installed(mPkgInfo, null, flags)) apps.add(info.applicationInfo);
                                return new android.content.pm.ParceledListSlice<>(apps);
                            }
                            if ("getActivityInfo".equals(name) && args != null && args.length > 0 && args[0] instanceof ComponentName) {
                                ComponentName cn = (ComponentName) args[0];
                                if (mParsedPkg != null) {
                                    for (PackageParser.Activity a : mParsedPkg.activities) {
                                        if (a.className.equals(cn.getClassName())) {
                                            return a.info;
                                        }
                                    }
                                }
                                ActivityInfo fallback = new ActivityInfo();
                                fallback.packageName = cn.getPackageName();
                                fallback.name = cn.getClassName();
                                fallback.applicationInfo = mAppInfo;
                                return fallback;
                            }
                            if ("hasSystemFeature".equals(name) && args != null && args.length > 0) {
                                String feat = String.valueOf(args[0]);
                                if (PackageManager.FEATURE_WEBVIEW.equals(feat)) return webView != null;
                                if (PackageManager.FEATURE_TOUCHSCREEN.equals(feat) ||
                                        PackageManager.FEATURE_SCREEN_PORTRAIT.equals(feat) ||
                                        PackageManager.FEATURE_WIFI.equals(feat)) {
                                    return Boolean.TRUE;
                                }
                                return Boolean.FALSE;
                            }
                            if ("checkPermission".equals(name) || "checkUidPermission".equals(name)) {
                                return args != null && args.length > 0 ? HostPermissionPanel.check(Aosp7HostContext.this, String.valueOf(args[0])) : PackageManager.PERMISSION_GRANTED;
                            }
                            if ("resolveIntent".equals(name) && args != null && args.length > 0 && args[0] instanceof Intent) {
                                Intent intent = (Intent) args[0];
                                int flags = args.length > 2 && args[2] instanceof Number ? ((Number) args[2]).intValue() : 0;
                                if (mParsedPkg != null) for (PackageParser.Activity a : mParsedPkg.activities) {
                                    if (!matchesActivity(a, intent, flags)) continue;
                                    ResolveInfo ri = new ResolveInfo();
                                    ri.activityInfo = a.info;
                                    return ri;
                                }
                                if (isExternalWebIntent(intent)) return chromeBerryResolveInfo();
                                return null;
                            }
                            if ("getServiceInfo".equals(name) && args != null && args.length > 0 && args[0] instanceof ComponentName) {
                                ComponentName cn = (ComponentName) args[0];
                                int flags = args.length > 1 && args[1] instanceof Number ? ((Number) args[1]).intValue() : 0;
                                if (mParsedPkg != null && getPackageName().equals(cn.getPackageName())) {
                                    for (PackageParser.Service service : mParsedPkg.services) {
                                        if (service.className.equals(cn.getClassName()))
                                            return PackageParser.generateServiceInfo(service, flags, new android.content.pm.PackageUserState(), 0);
                                    }
                                }
                                return null;
                            }
                            if ("getReceiverInfo".equals(name) && args != null && args.length > 0 && args[0] instanceof ComponentName) {
                                ComponentName cn = (ComponentName) args[0];
                                if (mParsedPkg != null) {
                                    for (PackageParser.Activity r : mParsedPkg.receivers) {
                                        if (r.className.equals(cn.getClassName())) return r.info;
                                    }
                                }
                                ActivityInfo ri = new ActivityInfo();
                                ri.packageName = cn.getPackageName();
                                ri.name = cn.getClassName();
                                ri.applicationInfo = mAppInfo;
                                return ri;
                            }
                            if ("getProviderInfo".equals(name) && args != null && args.length > 0 && args[0] instanceof ComponentName) {
                                ComponentName cn = (ComponentName) args[0];
                                if (mParsedPkg != null) {
                                    for (PackageParser.Provider p : mParsedPkg.providers) {
                                        if (p.className.equals(cn.getClassName())) return p.info;
                                    }
                                }
                                android.content.pm.ProviderInfo pi = new android.content.pm.ProviderInfo();
                                pi.packageName = cn.getPackageName();
                                pi.name = cn.getClassName();
                                pi.applicationInfo = mAppInfo;
                                return pi;
                            }
                            if ("queryIntentActivities".equals(name)
                                    || "queryIntentReceivers".equals(name)
                                    || "queryIntentServices".equals(name)
                                    || "queryIntentContentProviders".equals(name)) {
                                List<ResolveInfo> list = new ArrayList<>();
                                Intent intent = (args != null && args.length > 0 && args[0] instanceof Intent)
                                        ? (Intent) args[0] : null;
                                ComponentName cn = intent != null ? intent.getComponent() : null;
                                if ("queryIntentActivities".equals(name) && mParsedPkg != null) {
                                    for (PackageParser.Activity a : mParsedPkg.activities) {
                                        if (intent != null && matchesActivity(a, intent, args.length > 2 && args[2] instanceof Number ? ((Number) args[2]).intValue() : 0)) {
                                            ResolveInfo ri = new ResolveInfo();
                                            ri.activityInfo = a.info;
                                            list.add(ri);
                                        }
                                    }
                                    if (list.isEmpty() && isExternalWebIntent(intent)) {
                                        list.add(chromeBerryResolveInfo());
                                    }
                                } else if ("queryIntentServices".equals(name) && mParsedPkg != null) {
                                    for (PackageParser.Service s : mParsedPkg.services) {
                                        if (cn != null && cn.getClassName().equals(s.className)) {
                                            ResolveInfo ri = new ResolveInfo();
                                            ri.serviceInfo = s.info;
                                            list.add(ri);
                                        }
                                    }
                                }
                                return new android.content.pm.ParceledListSlice<>(list);
                            }
                            if ("getInstallerPackageName".equals(name)) {
                                return "com.android.vending";
                            }
                            if ("getPackagesForUid".equals(name)) {
                                return new String[]{ mAppInfo.packageName };
                            }
                            if ("getPackageUid".equals(name)) {
                                return 10001;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });

            try {
                Class<?> atCls = Class.forName("android.app.ActivityThread");
                Field fSpm = atCls.getDeclaredField("sPackageManager");
                fSpm.setAccessible(true);
                fSpm.set(null, pmProxy);
            } catch (Throwable ignored) {}

            Class<?> ctxImplCls = Class.forName("android.app.ContextImpl");
            Class<?> unsafeCls = Class.forName("sun.misc.Unsafe");
            Field fUnsafe = unsafeCls.getDeclaredField("theUnsafe");
            fUnsafe.setAccessible(true);
            Object unsafe = fUnsafe.get(null);
            Object ctxImpl = unsafeCls.getMethod("allocateInstance", Class.class).invoke(unsafe, ctxImplCls);
            setFieldIfPresent(ctxImplCls, ctxImpl, "mUser", UserHandle.SYSTEM);
            setFieldIfPresent(ctxImplCls, ctxImpl, "mBasePackageName", mAppInfo.packageName);
            setFieldIfPresent(ctxImplCls, ctxImpl, "mOpPackageName", mAppInfo.packageName);
            setFieldIfPresent(ctxImplCls, ctxImpl, "mResources", mResources);
            setFieldIfPresent(ctxImplCls, ctxImpl, "mOuterContext", this);
            setFieldIfPresent(ctxImplCls, ctxImpl, "mContentResolver", mContentResolver);

            Constructor<?> apmCtor = Class.forName("android.app.ApplicationPackageManager")
                    .getDeclaredConstructor(ctxImplCls, IPackageManager.class);
            apmCtor.setAccessible(true);
            return (PackageManager) apmCtor.newInstance(ctxImpl, pmProxy);
        } catch (Throwable t) {
            throw new RuntimeException("Failed to build Host PackageManager", t);
        }
    }

    private static void setFieldIfPresent(Class<?> cls, Object obj, String name, Object val) {
        try {
            Field f = cls.getDeclaredField(name);
            f.setAccessible(true);
            f.set(obj, val);
        } catch (Throwable ignored) {
        }
    }

    private static Object defaultReturn(Class<?> rt) {
        if (rt == Void.TYPE) return null;
        if (rt == Boolean.TYPE) return Boolean.FALSE;
        if (rt == Integer.TYPE) return 0;
        if (rt == Long.TYPE) return 0L;
        if (rt == Float.TYPE) return 0f;
        if (rt == Double.TYPE) return 0.0;
        if (rt == List.class) return Collections.emptyList();
        if (rt == Map.class) return Collections.emptyMap();
        return null;
    }

    @Override public AssetManager getAssets() { return mAssets; }
    @Override public Resources getResources() { return mResources; }
    @Override public PackageManager getPackageManager() { return mPackageManager; }
    @Override public ContentResolver getContentResolver() { return mContentResolver; }
    @Override public Looper getMainLooper() { return mMainLooper; }
    public void setApplicationContext(Context app) { mApplicationContext = app; }
    @Override public Context getApplicationContext() { return mApplicationContext != null ? mApplicationContext : this; }
    @Override public String getPackageName() { return mAppInfo.packageName; }
    @Override public String getBasePackageName() { return mAppInfo.packageName; }
    @Override public String getOpPackageName() { return mAppInfo.packageName; }
    @Override public ApplicationInfo getApplicationInfo() { return mAppInfo; }
    @Override public String getPackageResourcePath() { return mAppInfo.sourceDir; }
    @Override public String getPackageCodePath() { return mAppInfo.sourceDir; }
    @Override public ClassLoader getClassLoader() { return mClassLoader; }

    @Override
    public void setTheme(int resid) {
        if (mThemeResId != resid) {
            mThemeResId = resid;
            mTheme = null;
        }
    }

    @Override public int getThemeResId() { return mThemeResId; }

    @Override
    public Resources.Theme getTheme() {
        if (mTheme == null) {
            mTheme = mResources.newTheme();
            mTheme.applyStyle(mThemeResId != 0 ? mThemeResId : com.android.internal.R.style.Theme_Material_Light, true);
        }
        return mTheme;
    }

    @Override
    public SharedPreferences getSharedPreferences(String name, int mode) {
        File file = getSharedPreferencesPath(name);
        return getSharedPreferences(file, mode);
    }

    @Override
    public SharedPreferences getSharedPreferences(File file, int mode) {
        String key = file.getAbsolutePath();
        synchronized (mPrefsCache) {
            SharedPreferences sp = mPrefsCache.get(key);
            if (sp == null) {
                sp = new HostSharedPreferences(file);
                mPrefsCache.put(key, sp);
            }
            return sp;
        }
    }

    @Override
    public File getSharedPreferencesPath(String name) {
        return new File(mPrefsDir, name + ".xml");
    }

    @Override
    public FileInputStream openFileInput(String name) throws FileNotFoundException {
        return new FileInputStream(new File(mFilesDir, name));
    }

    @Override
    public FileOutputStream openFileOutput(String name, int mode) throws FileNotFoundException {
        boolean append = (mode & MODE_APPEND) != 0;
        return new FileOutputStream(new File(mFilesDir, name), append);
    }

    @Override public boolean deleteFile(String name) { return new File(mFilesDir, name).delete(); }
    @Override public File getFileStreamPath(String name) { return new File(mFilesDir, name); }
    @Override public File getDataDir() { return mDataDir; }
    @Override public File getFilesDir() { return mFilesDir; }
    @Override public File getNoBackupFilesDir() { return mFilesDir; }
    @Override public File getExternalFilesDir(String type) {
        File d = (type == null) ? new File(mDataDir, "ext_files") : new File(mDataDir, "ext_files/" + type);
        d.mkdirs();
        return d;
    }
    @Override public File[] getExternalFilesDirs(String type) { return new File[]{ getExternalFilesDir(type) }; }
    @Override public File getObbDir() { return mCacheDir; }
    @Override public File[] getObbDirs() { return new File[]{ mCacheDir }; }
    @Override public File getCacheDir() { return mCacheDir; }
    @Override public File getCodeCacheDir() { return mCacheDir; }
    @Override public File getExternalCacheDir() { return mCacheDir; }
    @Override public File[] getExternalCacheDirs() { return new File[]{ mCacheDir }; }
    @Override public File[] getExternalMediaDirs() { return new File[]{ mCacheDir }; }
    @Override public String[] fileList() {
        String[] list = mFilesDir.list();
        return list != null ? list : new String[0];
    }

    @Override
    public File getDir(String name, int mode) {
        File d = new File(mDataDir, "app_" + name);
        d.mkdirs();
        return d;
    }

    @Override
    public SQLiteDatabase openOrCreateDatabase(String name, int mode, SQLiteDatabase.CursorFactory factory) {
        return openOrCreateDatabase(name, mode, factory, null);
    }

    @Override
    public SQLiteDatabase openOrCreateDatabase(String name, int mode, SQLiteDatabase.CursorFactory factory,
                                               DatabaseErrorHandler errorHandler) {
        // qnx6 SQLite writes stall the BB10 sdmmc driver; reuse a cached in-memory DB per name.
        String key = (name != null) ? name : ":memory:";
        synchronized (mDbCache) {
            SQLiteDatabase db = mDbCache.get(key);
            if (db != null && db.isOpen()) {
                return db;
            }
            int flags = SQLiteDatabase.CREATE_IF_NECESSARY;
            db = SQLiteDatabase.openDatabase(":memory:", factory, flags, errorHandler);
            mDbCache.put(key, db);
            return db;
        }
    }

    @Override public boolean moveDatabaseFrom(Context src, String name) { return false; }
    @Override public boolean deleteDatabase(String name) {
        synchronized (mDbCache) {
            mDbCache.remove(name != null ? name : ":memory:");
        }
        return SQLiteDatabase.deleteDatabase(getDatabasePath(name));
    }
    @Override public File getDatabasePath(String name) { return name.startsWith("/") ? new File(name) : new File(mDbDir, name); }
    @Override public String[] databaseList() {
        String[] list = mDbDir.list();
        return list != null ? list : new String[0];
    }

    @Override public Drawable getWallpaper() { return null; }
    @Override public Drawable peekWallpaper() { return null; }
    @Override public int getWallpaperDesiredMinimumWidth() { return mDefaultDisplay.getWidth(); }
    @Override public int getWallpaperDesiredMinimumHeight() { return mDefaultDisplay.getHeight(); }
    @Override public void setWallpaper(Bitmap bitmap) {}
    @Override public void setWallpaper(InputStream data) {}
    @Override public void clearWallpaper() {}

    @Override public void startActivity(Intent intent) { startActivity(intent, null); }
    @Override
    public void startActivity(Intent intent, Bundle options) {
        if (mStarter != null) {
            mStarter.startActivity(intent);
        }
    }
    @Override public void startActivityAsUser(Intent intent, UserHandle user) { startActivity(intent); }
    @Override public void startActivityAsUser(Intent intent, Bundle options, UserHandle userId) { startActivity(intent); }
    @Override public void startActivityForResult(String who, Intent intent, int requestCode, Bundle options) { startActivity(intent); }
    @Override public boolean canStartActivityForResult() { return false; }
    @Override public void startActivities(Intent[] intents) { if (intents != null && intents.length > 0) startActivity(intents[0]); }
    @Override public void startActivities(Intent[] intents, Bundle options) { startActivities(intents); }
    @Override public void startIntentSender(IntentSender intent, Intent fillInIntent, int flagsMask, int flagsValues, int extraFlags) {}
    @Override public void startIntentSender(IntentSender intent, Intent fillInIntent, int flagsMask, int flagsValues, int extraFlags, Bundle options) {}
    static boolean isExternalWebIntent(Intent intent) {
        if (intent == null || !Intent.ACTION_VIEW.equals(intent.getAction())) return false;
        Uri data = intent.getData();
        if (data == null) return false;
        String scheme = data.getScheme();
        return "http".equalsIgnoreCase(scheme) || "https".equalsIgnoreCase(scheme);
    }

    private static ResolveInfo chromeBerryResolveInfo() {
        ResolveInfo ri = new ResolveInfo();
        ActivityInfo ai = new ActivityInfo();
        ApplicationInfo appInfo = new ApplicationInfo();
        appInfo.packageName = "io.github.zsavajji.chromeberry";
        ai.packageName = "io.github.zsavajji.chromeberry";
        ai.name = "io.github.zsavajji.chromeberry.Browser";
        ai.exported = true;
        ai.enabled = true;
        ai.applicationInfo = appInfo;
        ri.activityInfo = ai;
        return ri;
    }

    private boolean matchesActivity(PackageParser.Activity activity, Intent intent, int flags) {
        if (intent.getPackage() != null && !getPackageName().equals(intent.getPackage())) return false;
        ComponentName component = intent.getComponent();
        if (component != null)
            return getPackageName().equals(component.getPackageName()) && activity.className.equals(component.getClassName());
        if (activity.intents == null) return false;
        for (PackageParser.ActivityIntentInfo filter : activity.intents) {
            if ((flags & PackageManager.MATCH_DEFAULT_ONLY) != 0 && !filter.hasCategory(Intent.CATEGORY_DEFAULT)) continue;
            if (filter.match(getContentResolver(), intent, true, "BB10") >= 0) return true;
        }
        return false;
    }
    private final class LocalSender extends android.content.IIntentSender.Stub {
        final int type, flags;
        final Intent base;
        boolean used;
        LocalSender(int type, Intent intent, int flags) {
            this.type = type; this.base = new Intent(intent); this.flags = flags;
        }
        public void send(int code, Intent intent, String resolvedType,
                android.content.IIntentReceiver finished, String permission, Bundle options) {
            deliver(code, intent);
        }
        synchronized void deliver(int code, Intent fill) {
            if (used && (flags & android.app.PendingIntent.FLAG_ONE_SHOT) != 0) return;
            used = true;
            Intent result = new Intent(base);
            if (fill != null && (flags & android.app.PendingIntent.FLAG_IMMUTABLE) == 0)
                result.fillIn(fill, 0);
            mMainHandler.post(() -> {
                if (type == android.app.ActivityManager.INTENT_SENDER_BROADCAST) sendBroadcast(result);
                else if (type == android.app.ActivityManager.INTENT_SENDER_ACTIVITY) startActivity(result);
                else if (type == android.app.ActivityManager.INTENT_SENDER_SERVICE) startService(result);
            });
        }
    }

    private static final class DynamicReceiver {
        final BroadcastReceiver receiver;
        final IntentFilter filter;
        final Handler scheduler;
        DynamicReceiver(BroadcastReceiver receiver, IntentFilter filter, Handler scheduler) {
            this.receiver = receiver;
            this.filter = filter;
            this.scheduler = scheduler;
        }
    }

    private String resolveServiceClass(Intent intent) {
        if (intent == null || mParsedPkg == null) return null;
        ComponentName component = intent.getComponent();
        if (component != null) {
            if (!getPackageName().equals(component.getPackageName())) return null;
            return component.getClassName();
        }
        String pkg = intent.getPackage();
        if (pkg != null && !getPackageName().equals(pkg)) return null;
        if (mParsedPkg.services != null) {
            for (PackageParser.Service svc : mParsedPkg.services) {
                if (svc.intents == null) continue;
                for (PackageParser.ServiceIntentInfo filter : svc.intents) {
                    if (filter.match(getContentResolver(), intent, true, "BB10") >= 0) {
                        return svc.className;
                    }
                }
            }
        }
        return null;
    }

    private android.app.Service ensureService(String clsName) {
        android.app.Service existing = mRunningServices.get(clsName);
        if (existing != null) return existing;
        try {
            Class<?> cls = mClassLoader.loadClass(clsName);
            Object inst = cls.newInstance();
            if (!(inst instanceof android.app.Service)) {
                System.out.println("SVC_WARN not a Service: " + clsName);
                return null;
            }
            android.app.Service svc = (android.app.Service) inst;
            android.app.Application appObj = (mApplicationContext instanceof android.app.Application)
                    ? (android.app.Application) mApplicationContext : null;
            svc.attach(this,
                    android.app.ActivityThread.currentActivityThread(),
                    clsName,
                    new android.os.Binder(),
                    appObj,
                    android.app.ActivityManagerNative.getDefault());
            mRunningServices.put(clsName, svc);
            svc.onCreate();
            System.out.println("SVC_START class=" + clsName);
            return svc;
        } catch (Throwable t) {
            mRunningServices.remove(clsName);
            System.out.println("SVC_WARN class=" + clsName + " err=" + t);
            return null;
        }
    }

    private synchronized ScheduledExecutorService alarmExecutor() {
        if (mAlarmExec == null) {
            mAlarmExec = Executors.newSingleThreadScheduledExecutor(r -> {
                Thread t = new Thread(r, "HostAlarms");
                t.setDaemon(true);
                return t;
            });
        }
        return mAlarmExec;
    }

    @Override public void sendBroadcast(Intent intent) {
        if (intent == null) return;
        ComponentName component = intent.getComponent();
        if (component != null && !getPackageName().equals(component.getPackageName())) return;
        final Intent copy = new Intent(intent);
        for (DynamicReceiver dr : mDynamicReceivers) {
            if (dr.filter == null) continue;
            if (dr.filter.match(getContentResolver(), copy, true, "BB10") >= 0) {
                Handler h = dr.scheduler != null ? dr.scheduler : mMainHandler;
                h.post(() -> {
                    try {
                        dr.receiver.onReceive(this, new Intent(copy));
                    } catch (Throwable t) {
                        System.err.println("DYN_BROADCAST_WARN " + t);
                    }
                });
            }
        }
        if (mParsedPkg == null || mParsedPkg.receivers == null) return;
        for (PackageParser.Activity receiver : mParsedPkg.receivers) {
            boolean match = component != null && component.getClassName().equals(receiver.className);
            if (component == null && receiver.intents != null) {
                for (PackageParser.ActivityIntentInfo filter : receiver.intents) {
                    if (filter.match(getContentResolver(), copy, true, "BB10") >= 0) { match = true; break; }
                }
            }
            if (!match) continue;
            try {
                BroadcastReceiver instance = (BroadcastReceiver) mClassLoader.loadClass(receiver.className).newInstance();
                instance.onReceive(this, new Intent(copy));
            } catch (Throwable e) { System.err.println("BROADCAST_WARN " + e); }
        }
    }
    @Override public void sendBroadcast(Intent intent, String receiverPermission) { sendBroadcast(intent); }
    @Override public void sendBroadcastMultiplePermissions(Intent intent, String[] receiverPermissions) { sendBroadcast(intent); }
    @Override public void sendBroadcast(Intent intent, String receiverPermission, Bundle options) { sendBroadcast(intent); }
    @Override public void sendBroadcast(Intent intent, String receiverPermission, int appOp) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcast(Intent intent, String receiverPermission) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcast(Intent intent, String receiverPermission, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcast(Intent intent, String receiverPermission, Bundle options, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcast(Intent intent, String receiverPermission, int appOp, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void sendBroadcastAsUser(Intent intent, UserHandle user) { sendBroadcast(intent); }
    @Override public void sendBroadcastAsUser(Intent intent, UserHandle user, String receiverPermission) { sendBroadcast(intent); }
    @Override public void sendBroadcastAsUser(Intent intent, UserHandle user, String receiverPermission, int appOp) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcastAsUser(Intent intent, UserHandle user, String receiverPermission, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcastAsUser(Intent intent, UserHandle user, String receiverPermission, int appOp, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void sendOrderedBroadcastAsUser(Intent intent, UserHandle user, String receiverPermission, int appOp, Bundle options, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void sendStickyBroadcast(Intent intent) { sendBroadcast(intent); }
    @Override public void sendStickyOrderedBroadcast(Intent intent, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void removeStickyBroadcast(Intent intent) {}
    @Override public void sendStickyBroadcastAsUser(Intent intent, UserHandle user) { sendBroadcast(intent); }
    @Override public void sendStickyBroadcastAsUser(Intent intent, UserHandle user, Bundle options) { sendBroadcast(intent); }
    @Override public void sendStickyOrderedBroadcastAsUser(Intent intent, UserHandle user, BroadcastReceiver resultReceiver, Handler scheduler, int initialCode, String initialData, Bundle initialExtras) { sendBroadcast(intent); }
    @Override public void removeStickyBroadcastAsUser(Intent intent, UserHandle user) {}
    @Override public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter) {
        return registerReceiver(receiver, filter, null, null);
    }
    @Override public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter, String broadcastPermission, Handler scheduler) {
        if (receiver != null && filter != null) {
            for (DynamicReceiver dr : mDynamicReceivers) {
                if (dr.receiver == receiver && dr.filter == filter) return null;
            }
            mDynamicReceivers.add(new DynamicReceiver(receiver, filter, scheduler));
        }
        return null;
    }
    @Override public Intent registerReceiverAsUser(BroadcastReceiver receiver, UserHandle user, IntentFilter filter, String broadcastPermission, Handler scheduler) {
        return registerReceiver(receiver, filter, broadcastPermission, scheduler);
    }
    @Override public void unregisterReceiver(BroadcastReceiver receiver) {
        if (receiver == null) return;
        for (DynamicReceiver dr : mDynamicReceivers) {
            if (dr.receiver == receiver) mDynamicReceivers.remove(dr);
        }
    }
    @Override public ComponentName startService(Intent service) {
        String clsName = resolveServiceClass(service);
        if (clsName == null) return null;
        final Intent req = new Intent(service);
        final ComponentName cn = new ComponentName(getPackageName(), clsName);
        req.setComponent(cn);
        Runnable task = () -> {
            android.app.Service svc = ensureService(clsName);
            if (svc != null) {
                try {
                    svc.onStartCommand(req, 0, mNextStartId.getAndIncrement());
                } catch (Throwable t) {
                    System.out.println("SVC_CMD_WARN class=" + clsName + " err=" + t);
                }
            }
        };
        if (Looper.myLooper() == mMainLooper) task.run();
        else mMainHandler.post(task);
        return cn;
    }
    @Override public boolean stopService(Intent service) {
        String clsName = resolveServiceClass(service);
        if (clsName == null) return false;
        android.app.Service svc = mRunningServices.remove(clsName);
        if (svc == null) return false;
        Runnable task = () -> {
            try { svc.onDestroy(); } catch (Throwable t) { System.out.println("SVC_STOP_WARN class=" + clsName + " err=" + t); }
        };
        if (Looper.myLooper() == mMainLooper) task.run();
        else mMainHandler.post(task);
        return true;
    }
    @Override public ComponentName startServiceAsUser(Intent service, UserHandle user) { return startService(service); }
    @Override public boolean stopServiceAsUser(Intent service, UserHandle user) { return stopService(service); }
    @Override public boolean bindService(Intent service, ServiceConnection conn, int flags) {
        if (conn == null) return false;
        String clsName = resolveServiceClass(service);
        if (clsName == null) return false;
        final Intent req = new Intent(service);
        final ComponentName cn = new ComponentName(getPackageName(), clsName);
        req.setComponent(cn);
        mBoundConns.put(conn, clsName);
        mMainHandler.post(() -> {
            android.app.Service svc = ensureService(clsName);
            if (svc == null) return;
            try {
                IBinder binder = svc.onBind(req);
                if (binder != null) {
                    conn.onServiceConnected(cn, binder);
                }
            } catch (Throwable t) {
                System.out.println("SVC_BIND_WARN class=" + clsName + " err=" + t);
            }
        });
        return true;
    }
    @Override public void unbindService(ServiceConnection conn) {
        if (conn == null) return;
        String clsName = mBoundConns.remove(conn);
        if (clsName == null) return;
        android.app.Service svc = mRunningServices.get(clsName);
        if (svc != null) {
            mMainHandler.post(() -> {
                try { svc.onUnbind(new Intent()); } catch (Throwable t) { System.out.println("SVC_UNBIND_WARN class=" + clsName + " err=" + t); }
            });
        }
    }
    @Override public boolean startInstrumentation(ComponentName className, String profileFile, Bundle arguments) { return false; }

    @Override
    public Object getSystemService(String name) {
        if (INPUT_SERVICE.equals(name)) return android.hardware.input.InputManager.getInstance();
        if (VIBRATOR_SERVICE.equals(name)) return android.os.NullVibrator.getInstance();
        if (BLUETOOTH_SERVICE.equals(name)) {
            // Android's BluetoothManager returns a null adapter on a host without a radio service.
            if (mBluetoothManager == null) mBluetoothManager = new android.bluetooth.BluetoothManager(this);
            return mBluetoothManager;
        }
        if (CAPTIONING_SERVICE.equals(name)) {
            if (mCaptioningManager == null)
                mCaptioningManager = new android.view.accessibility.CaptioningManager(this);
            return mCaptioningManager;
        }
        if (CLIPBOARD_SERVICE.equals(name)) {
            if (mClipboardManager == null)
                mClipboardManager = new android.content.ClipboardManager(this, new Handler(mMainLooper));
            return mClipboardManager;
        }
        if (BATTERY_SERVICE.equals(name)) {
            if (mBatteryManager == null) mBatteryManager = new android.os.BatteryManager();
            return mBatteryManager;
        }
        if (WIFI_SERVICE.equals(name)) {
            if (mWifiManager == null) {
                Class<?> type = android.net.wifi.IWifiManager.class;
                android.net.wifi.IWifiManager service = (android.net.wifi.IWifiManager) Proxy.newProxyInstance(
                        type.getClassLoader(), new Class<?>[]{type}, (proxy, method, args) -> {
                            switch (method.getName()) {
                                case "getConnectionInfo": return new android.net.wifi.WifiInfo();
                                case "getWifiEnabledState": return android.net.wifi.WifiManager.WIFI_STATE_UNKNOWN;
                                case "getScanResults": return java.util.Collections.emptyList();
                                default: return defaultReturn(method.getReturnType());
                            }
                        });
                mWifiManager = new android.net.wifi.WifiManager(this, service, mMainLooper);
            }
            return mWifiManager;
        }
        if (WINDOW_SERVICE.equals(name)) {
            return mWindowManager;
        }
        if (LAYOUT_INFLATER_SERVICE.equals(name)) {
            if (mInflater == null) {
                mInflater = new PhoneLayoutInflater(this);
            }
            return mInflater;
        }
        if (ACCESSIBILITY_SERVICE.equals(name)) {
            return AccessibilityManager.getInstance(this);
        }
        if (INPUT_METHOD_SERVICE.equals(name)) {
            return InputMethodManager.peekInstance();
        }
        if (TEXT_SERVICES_MANAGER_SERVICE.equals(name)) {
            try {
                Class<?> tsmCls = Class.forName("android.view.textservice.TextServicesManager");
                Field fSrv = tsmCls.getDeclaredField("sService");
                fSrv.setAccessible(true);
                if (fSrv.get(null) == null) {
                    Class<?> itsmCls = Class.forName("com.android.internal.textservice.ITextServicesManager");
                    Object itsmProxy = Proxy.newProxyInstance(
                            itsmCls.getClassLoader(),
                            new Class<?>[]{ itsmCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    fSrv.set(null, itsmProxy);
                }
                return android.view.textservice.TextServicesManager.getInstance();
            } catch (Throwable t) {
                System.out.println("WARN TextServicesManager: " + t);
                return null;
            }
        }
        if (DISPLAY_SERVICE.equals(name)) {
            if (mDisplayManager == null) {
                mDisplayManager = new android.hardware.display.DisplayManager(this);
            }
            return mDisplayManager;
        }
        if (ACTIVITY_SERVICE.equals(name)) {
            if (mActivityManager == null) {
                try {
                    Constructor<ActivityManager> ctor = ActivityManager.class.getDeclaredConstructor(Context.class, Handler.class);
                    ctor.setAccessible(true);
                    mActivityManager = ctor.newInstance(this, new Handler(mMainLooper));
                } catch (Throwable ignored) {}
            }
            return mActivityManager;
        }
        if (POWER_SERVICE.equals(name)) {
            if (mPowerManager == null) {
                try {
                    Class<?> ipmCls = Class.forName("android.os.IPowerManager");
                    Object ipmProxy = Proxy.newProxyInstance(
                            ipmCls.getClassLoader(),
                            new Class<?>[]{ ipmCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    if ("isInteractive".equals(method.getName()) || "isScreenOn".equals(method.getName())) {
                                        return Boolean.TRUE;
                                    }
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    Constructor<android.os.PowerManager> ctor = android.os.PowerManager.class.getDeclaredConstructor(
                            Context.class, ipmCls, Handler.class);
                    ctor.setAccessible(true);
                    mPowerManager = ctor.newInstance(this, ipmProxy, new Handler(mMainLooper));
                    // BB10 owns suspension. There is no Android Doze controller.
                    Class<?> idle = Class.forName("android.os.IDeviceIdleController");
                    Object controller = Proxy.newProxyInstance(idle.getClassLoader(),
                            new Class<?>[]{idle}, (proxy, method, args) -> {
                                if ("isPowerSaveWhitelistApp".equals(method.getName())
                                        || "isPowerSaveWhitelistExceptIdleApp".equals(method.getName()))
                                    return getPackageName().equals(args[0]);
                                return defaultReturn(method.getReturnType());
                            });
                    setFieldIfPresent(android.os.PowerManager.class, mPowerManager,
                            "mIDeviceIdleController", controller);
                } catch (Throwable ignored) {}
            }
            return mPowerManager;
        }
        if (CONNECTIVITY_SERVICE.equals(name)) {
            if (mConnectivityManager == null) {
                try {
                    final android.net.NetworkInfo wifi = new android.net.NetworkInfo(
                            android.net.ConnectivityManager.TYPE_WIFI, 0, "WIFI", "");
                    wifi.setDetailedState(android.net.NetworkInfo.DetailedState.CONNECTED, null, null);
                    wifi.setIsAvailable(true);
                    final android.net.Network wifiNet = new android.net.Network(100);
                    final android.net.NetworkCapabilities wifiCaps = new android.net.NetworkCapabilities();
                    try {
                        wifiCaps.addTransportType(android.net.NetworkCapabilities.TRANSPORT_WIFI);
                        wifiCaps.addCapability(android.net.NetworkCapabilities.NET_CAPABILITY_INTERNET);
                        wifiCaps.addCapability(android.net.NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                        wifiCaps.addCapability(android.net.NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
                    } catch (Throwable ignored) {}
                    final android.net.LinkProperties wifiLinks = new android.net.LinkProperties();
                    Class<?> icmCls = Class.forName("android.net.IConnectivityManager");
                    Object icmProxy = Proxy.newProxyInstance(
                            icmCls.getClassLoader(),
                            new Class<?>[]{ icmCls },
                            new InvocationHandler() {
                                final java.util.concurrent.atomic.AtomicInteger nextRequest =
                                        new java.util.concurrent.atomic.AtomicInteger();
                                final Map<NetworkRequest, Messenger> listeners =
                                        new java.util.concurrent.ConcurrentHashMap<>();
                                private void notifyNetwork(NetworkRequest request, Messenger to, int event) {
                                    Message msg = Message.obtain();
                                    msg.what = event;
                                    msg.getData().putParcelable("NetworkRequest", request);
                                    msg.getData().putParcelable("Network", wifiNet);
                                    msg.getData().putParcelable("NetworkCapabilities", new NetworkCapabilities(wifiCaps));
                                    try { to.send(msg); }
                                    catch (android.os.RemoteException e) { listeners.remove(request); }
                                }
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    String m = method.getName();
                                    if ("listenForNetwork".equals(m) || "requestNetwork".equals(m)) {
                                        NetworkCapabilities need = (NetworkCapabilities) args[0];
                                        Messenger recipient = (Messenger) args[1];
                                        NetworkRequest request = new NetworkRequest(
                                                need == null ? new NetworkCapabilities() : new NetworkCapabilities(need),
                                                -1, nextRequest.incrementAndGet(),
                                                "listenForNetwork".equals(m) ? NetworkRequest.Type.LISTEN :
                                                need == null ? NetworkRequest.Type.TRACK_DEFAULT : NetworkRequest.Type.REQUEST);
                                        listeners.put(request, recipient);
                                        if (need == null || need.satisfiedByNetworkCapabilities(wifiCaps)) {
                                            notifyNetwork(request, recipient, ConnectivityManager.CALLBACK_AVAILABLE);
                                            notifyNetwork(request, recipient, ConnectivityManager.CALLBACK_CAP_CHANGED);
                                        }
                                        return request;
                                    }
                                    if ("releaseNetworkRequest".equals(m)) {
                                        NetworkRequest request = (NetworkRequest) args[0];
                                        Messenger recipient = listeners.remove(request);
                                        if (recipient != null) notifyNetwork(request, recipient,
                                                ConnectivityManager.CALLBACK_RELEASED);
                                        return null;
                                    }
                                    if ("getActiveNetworkInfo".equals(m) || "getNetworkInfo".equals(m)
                                            || "getActiveNetworkInfoForUid".equals(m)
                                            || "getNetworkInfoForUid".equals(m)
                                            || "getNetworkInfoForNetwork".equals(m)) {
                                        return wifi;
                                    }
                                    if ("getAllNetworkInfo".equals(m)) {
                                        return new android.net.NetworkInfo[]{ wifi };
                                    }
                                    if ("getActiveNetwork".equals(m) || "getActiveNetworkForUid".equals(m)) {
                                        return wifiNet;
                                    }
                                    if ("getAllNetworks".equals(m)) {
                                        return new android.net.Network[]{ wifiNet };
                                    }
                                    if ("getNetworkCapabilities".equals(m)) {
                                        return wifiCaps;
                                    }
                                    if ("getLinkProperties".equals(m) || "getActiveLinkProperties".equals(m)) {
                                        return wifiLinks;
                                    }
                                    if ("isActiveNetworkMetered".equals(m)) {
                                        return Boolean.FALSE;
                                    }
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    mConnectivityManager = (android.net.ConnectivityManager) Class.forName("android.net.ConnectivityManager")
                            .getDeclaredConstructor(Context.class, icmCls)
                            .newInstance(this, icmProxy);
                } catch (Throwable t) {
                    System.out.println("WARN ConnectivityManager: " + t);
                }
            }
            return mConnectivityManager;
        }
        if (STORAGE_SERVICE.equals(name)) {
            if (mStorageManager == null) {
                try {
                    mStorageManager = new android.os.storage.StorageManager(this, mMainLooper);
                } catch (Throwable t) {
                    System.out.println("WARN StorageManager: " + t);
                }
            }
            return mStorageManager;
        }
        if (TELEPHONY_SERVICE.equals(name)) {
            if (mTelephonyManager == null) {
                try {
                    mTelephonyManager = new android.telephony.TelephonyManager(this);
                } catch (Throwable t) {
                    System.out.println("WARN TelephonyManager: " + t);
                }
            }
            return mTelephonyManager;
        }
        if (AUDIO_SERVICE.equals(name)) {
            if (mAudioManager == null) {
                try {
                    Class<?> iaCls = Class.forName("android.media.IAudioService");
                    Object iaProxy = Proxy.newProxyInstance(
                            iaCls.getClassLoader(),
                            new Class<?>[]{ iaCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    String m = method.getName();
                                    if ("requestAudioFocus".equals(m) || "abandonAudioFocus".equals(m)) {
                                        return android.media.AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
                                    }
                                    if ("getRingerModeExternal".equals(m) || "getRingerModeInternal".equals(m)) {
                                        return android.media.AudioManager.RINGER_MODE_NORMAL;
                                    }
                                    if ("getStreamMaxVolume".equals(m)) return 15;
                                    if ("getStreamVolume".equals(m)) return 12;
                                    if ("isStreamMute".equals(m)) return Boolean.FALSE;
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    java.lang.reflect.Field f = android.media.AudioManager.class.getDeclaredField("sService");
                    f.setAccessible(true);
                    if (f.get(null) == null) f.set(null, iaProxy);
                    mAudioManager = new android.media.AudioManager(this);
                } catch (Throwable t) {
                    System.out.println("WARN AudioManager: " + t);
                }
            }
            return mAudioManager;
        }
        if (NOTIFICATION_SERVICE.equals(name)) {
            if (mNotificationManager == null) {
                try {
                    Class<?> inmCls = Class.forName("android.app.INotificationManager");
                    final HubNotifications hub = new HubNotifications(this, mMainLooper);
                    Object inmProxy = Proxy.newProxyInstance(
                            inmCls.getClassLoader(),
                            new Class<?>[]{ inmCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    String op = method.getName();
                                    if ("areNotificationsEnabled".equals(op)
                                            || "areNotificationsEnabledForPackage".equals(op)) return Boolean.TRUE;
                                    if ("getPackageImportance".equals(op)) return 3;
                                    if ("enqueueNotificationWithTag".equals(op)
                                            || "cancelNotificationWithTag".equals(op)
                                            || "cancelAllNotifications".equals(op)) {
                                        hub.onCall(op, args);
                                        return null;
                                    }
                                    if (android.content.pm.ParceledListSlice.class.equals(method.getReturnType())) {
                                        return new android.content.pm.ParceledListSlice(new ArrayList<Object>());
                                    }
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    Field f = android.app.NotificationManager.class.getDeclaredField("sService");
                    f.setAccessible(true);
                    f.set(null, inmProxy);
                    Constructor<android.app.NotificationManager> ctor =
                            android.app.NotificationManager.class.getDeclaredConstructor(Context.class, Handler.class);
                    ctor.setAccessible(true);
                    mNotificationManager = ctor.newInstance(this, new Handler(mMainLooper));
                } catch (Throwable t) {
                    System.out.println("WARN NotificationManager: " + t);
                }
            }
            return mNotificationManager;
        }
        if (ALARM_SERVICE.equals(name)) {
            if (mAlarmManager == null) {
                try {
                    Class<?> iamCls = Class.forName("android.app.IAlarmManager");
                    final Class<?> completeCls = Class.forName("android.app.IAlarmCompleteListener");
                    final Object completeStub = Proxy.newProxyInstance(
                            completeCls.getClassLoader(),
                            new Class<?>[]{ completeCls },
                            (p, m, a) -> defaultReturn(m.getReturnType()));
                    Object iamProxy = Proxy.newProxyInstance(
                            iamCls.getClassLoader(),
                            new Class<?>[]{ iamCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    String opName = method.getName();
                                    if ("set".equals(opName) && args != null && args.length >= 8) {
                                        int type = ((Number) args[1]).intValue();
                                        long triggerAt = ((Number) args[2]).longValue();
                                        long interval = ((Number) args[4]).longValue();
                                        final android.app.PendingIntent pi = (args[6] instanceof android.app.PendingIntent)
                                                ? (android.app.PendingIntent) args[6] : null;
                                        final Object listener = args[7];
                                        final Object key = pi != null ? (Object) pi : listener;
                                        if (key == null) return null;
                                        long now = (type == 2 || type == 3)
                                                ? android.os.SystemClock.elapsedRealtime()
                                                : System.currentTimeMillis();
                                        long delayMs = Math.max(0L, triggerAt - now);
                                        ScheduledFuture<?> prev = mScheduledAlarms.remove(key);
                                        if (prev != null) prev.cancel(false);
                                        Runnable fire = () -> {
                                            try {
                                                if (pi != null) {
                                                    pi.send();
                                                } else if (listener != null) {
                                                    Method doAlarm = listener.getClass().getMethod("doAlarm", completeCls);
                                                    doAlarm.invoke(listener, completeStub);
                                                }
                                            } catch (Throwable t) {
                                                System.out.println("ALARM_WARN " + t);
                                            }
                                        };
                                        ScheduledExecutorService exec = alarmExecutor();
                                        ScheduledFuture<?> fut = (interval > 0)
                                                ? exec.scheduleWithFixedDelay(fire, delayMs, Math.max(15000L, interval), TimeUnit.MILLISECONDS)
                                                : exec.schedule(fire, delayMs, TimeUnit.MILLISECONDS);
                                        mScheduledAlarms.put(key, fut);
                                        return null;
                                    }
                                    if ("remove".equals(opName) && args != null && args.length >= 2) {
                                        Object key = args[0] != null ? args[0] : args[1];
                                        if (key != null) {
                                            ScheduledFuture<?> prev = mScheduledAlarms.remove(key);
                                            if (prev != null) prev.cancel(false);
                                        }
                                        return null;
                                    }
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    Constructor<android.app.AlarmManager> ctor =
                            android.app.AlarmManager.class.getDeclaredConstructor(iamCls, Context.class);
                    ctor.setAccessible(true);
                    mAlarmManager = ctor.newInstance(iamProxy, this);
                } catch (Throwable t) {
                    System.out.println("WARN AlarmManager: " + t);
                }
            }
            return mAlarmManager;
        }
        if (TELEPHONY_SUBSCRIPTION_SERVICE.equals(name)) {
            if (mSubscriptionManager == null) {
                try {
                    Class<?> iSubCls = Class.forName("com.android.internal.telephony.ISub");
                    Object iSubProxy = Proxy.newProxyInstance(
                            iSubCls.getClassLoader(),
                            new Class<?>[]{ iSubCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    Class<?> rt = method.getReturnType();
                                    if (rt.isArray()) return java.lang.reflect.Array.newInstance(rt.getComponentType(), 0);
                                    return defaultReturn(rt);
                                }
                            });
                    android.os.Binder subBinder = new android.os.Binder() {
                        @Override
                        public android.os.IInterface queryLocalInterface(String descriptor) {
                            if ("com.android.internal.telephony.ISub".equals(descriptor)) {
                                return (android.os.IInterface) iSubProxy;
                            }
                            return null;
                        }
                    };
                    Class<?> smCls = Class.forName("android.os.ServiceManager");
                    Field fCache = smCls.getDeclaredField("sCache");
                    fCache.setAccessible(true);
                    @SuppressWarnings("unchecked")
                    Map<String, IBinder> cache = (Map<String, IBinder>) fCache.get(null);
                    if (cache != null) cache.put("isub", subBinder);
                    mSubscriptionManager = new android.telephony.SubscriptionManager(this);
                } catch (Throwable t) {
                    System.out.println("WARN SubscriptionManager: " + t);
                }
            }
            return mSubscriptionManager;
        }
        if (ACCOUNT_SERVICE.equals(name)) {
            if (mAccountManager == null) {
                try {
                    Class<?> iamCls = Class.forName("android.accounts.IAccountManager");
                    Object iamProxy = Proxy.newProxyInstance(
                            iamCls.getClassLoader(),
                            new Class<?>[]{ iamCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    Class<?> rt = method.getReturnType();
                                    if (rt.isArray()) {
                                        return java.lang.reflect.Array.newInstance(rt.getComponentType(), 0);
                                    }
                                    if (Bundle.class.equals(rt)) return new Bundle();
                                    return defaultReturn(rt);
                                }
                            });
                    Constructor<android.accounts.AccountManager> ctor =
                            android.accounts.AccountManager.class.getDeclaredConstructor(Context.class, iamCls);
                    ctor.setAccessible(true);
                    mAccountManager = ctor.newInstance(this, iamProxy);
                } catch (Throwable t) {
                    System.out.println("WARN AccountManager: " + t);
                }
            }
            return mAccountManager;
        }
        if (JOB_SCHEDULER_SERVICE.equals(name)) {
            if (mJobScheduler == null) {
                try {
                    Class<?> ijsCls = Class.forName("android.app.job.IJobScheduler");
                    Object ijsProxy = Proxy.newProxyInstance(
                            ijsCls.getClassLoader(),
                            new Class<?>[]{ ijsCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    if ("schedule".equals(method.getName())) return android.app.job.JobScheduler.RESULT_SUCCESS;
                                    if ("getAllPendingJobs".equals(method.getName())) return Collections.emptyList();
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    Class<?> jsiCls = Class.forName("android.app.JobSchedulerImpl");
                    Constructor<?> ctor = jsiCls.getDeclaredConstructor(ijsCls);
                    ctor.setAccessible(true);
                    mJobScheduler = (android.app.job.JobScheduler) ctor.newInstance(ijsProxy);
                } catch (Throwable t) {
                    System.out.println("WARN JobScheduler: " + t);
                }
            }
            return mJobScheduler;
        }
        if (SENSOR_SERVICE.equals(name)) {
            if (mSensorManager == null) {
                mSensorManager = new android.hardware.SensorManager() {
                    @Override protected List<android.hardware.Sensor> getFullSensorList() {
                        return Collections.emptyList();
                    }
                    @Override protected List<android.hardware.Sensor> getFullDynamicSensorList() {
                        return Collections.emptyList();
                    }
                    @Override protected void unregisterListenerImpl(
                            android.hardware.SensorEventListener listener,
                            android.hardware.Sensor sensor) {}
                    @Override protected boolean registerListenerImpl(
                            android.hardware.SensorEventListener listener,
                            android.hardware.Sensor sensor,
                            int delayUs, Handler handler,
                            int maxReportLatencyUs, int reservedFlags) {
                        return false;
                    }
                    @Override protected boolean flushImpl(android.hardware.SensorEventListener listener) {
                        return false;
                    }
                    @Override protected void registerDynamicSensorCallbackImpl(
                            android.hardware.SensorManager.DynamicSensorCallback callback,
                            Handler handler) {}
                    @Override protected void unregisterDynamicSensorCallbackImpl(
                            android.hardware.SensorManager.DynamicSensorCallback callback) {}
                    @Override protected boolean requestTriggerSensorImpl(
                            android.hardware.TriggerEventListener listener,
                            android.hardware.Sensor sensor) {
                        return false;
                    }
                    @Override protected boolean cancelTriggerSensorImpl(
                            android.hardware.TriggerEventListener listener,
                            android.hardware.Sensor sensor, boolean disable) {
                        return false;
                    }
                    @Override protected boolean initDataInjectionImpl(boolean enable) {
                        return false;
                    }
                    @Override protected boolean injectSensorDataImpl(
                            android.hardware.Sensor sensor, float[] values,
                            int accuracy, long timestamp) {
                        return false;
                    }
                };
            }
            return mSensorManager;
        }
        if (APPWIDGET_SERVICE.equals(name)) {
            if (mAppWidgetManager == null) {
                try {
                    Class<?> iawCls = Class.forName("com.android.internal.appwidget.IAppWidgetService");
                    Object iawProxy = Proxy.newProxyInstance(
                            iawCls.getClassLoader(),
                            new Class<?>[]{ iawCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    if (int[].class.equals(method.getReturnType())) return new int[0];
                                    if (android.content.pm.ParceledListSlice.class.equals(method.getReturnType())) {
                                        return new android.content.pm.ParceledListSlice<android.appwidget.AppWidgetProviderInfo>(
                                                new ArrayList<android.appwidget.AppWidgetProviderInfo>());
                                    }
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    mAppWidgetManager = new android.appwidget.AppWidgetManager(this,
                            (com.android.internal.appwidget.IAppWidgetService) iawProxy);
                } catch (Throwable t) {
                    System.out.println("WARN AppWidgetManager: " + t);
                }
            }
            return mAppWidgetManager;
        }
        if (INPUT_METHOD_SERVICE.equals(name)) {
            return InputMethodManager.peekInstance();
        }
        if (USER_SERVICE.equals(name)) {
            if (mUserManager == null) {
                try {
                    Class<?> iumCls = Class.forName("android.os.IUserManager");
                    Object iumProxy = Proxy.newProxyInstance(
                            iumCls.getClassLoader(),
                            new Class<?>[]{ iumCls },
                            new InvocationHandler() {
                                @Override
                                public Object invoke(Object proxy, Method method, Object[] args) {
                                    String m = method.getName();
                                    if ("getUserInfo".equals(m) || "getPrimaryUser".equals(m)) {
                                        return new android.content.pm.UserInfo(0, "Owner",
                                                android.content.pm.UserInfo.FLAG_PRIMARY
                                                        | android.content.pm.UserInfo.FLAG_ADMIN);
                                    }
                                    if ("isUserUnlocked".equals(m)) {
                                        return Boolean.TRUE;
                                    }
                                    if ("isRestricted".equals(m)
                                            || "canHaveRestrictedProfile".equals(m)
                                            || "isManagedProfile".equals(m)) {
                                        return Boolean.FALSE;
                                    }
                                    if ("getUserRestrictions".equals(m)
                                            || "getApplicationRestrictions".equals(m)
                                            || "getApplicationRestrictionsForUser".equals(m)
                                            || "getDefaultGuestRestrictions".equals(m)) {
                                        return new Bundle();
                                    }
                                    if ("getUsers".equals(m) || "getProfiles".equals(m)) {
                                        return new ArrayList<android.content.pm.UserInfo>();
                                    }
                                    return defaultReturn(method.getReturnType());
                                }
                            });
                    mUserManager = new android.os.UserManager(this,
                            (android.os.IUserManager) iumProxy);
                } catch (Throwable t) {
                    System.out.println("WARN UserManager: " + t);
                }
            }
            return mUserManager;
        }
        if ("1".equals(System.getenv("AOSP7_DEBUG_SERVICES"))) {
            System.out.println("HOST_NULL_SERVICE name=" + name);
        }
        return null;
    }

    @Override public String getSystemServiceName(Class<?> serviceClass) {
        if (android.hardware.input.InputManager.class.equals(serviceClass)) return INPUT_SERVICE;
        if (android.bluetooth.BluetoothManager.class.equals(serviceClass)) return BLUETOOTH_SERVICE;
        if (android.view.accessibility.CaptioningManager.class.equals(serviceClass)) return CAPTIONING_SERVICE;
        if (android.content.ClipboardManager.class.equals(serviceClass)) return CLIPBOARD_SERVICE;
        if (android.os.BatteryManager.class.equals(serviceClass)) return BATTERY_SERVICE;
        if (android.os.Vibrator.class.equals(serviceClass)) return VIBRATOR_SERVICE;
        if (android.net.wifi.WifiManager.class.equals(serviceClass)) return WIFI_SERVICE;
        if (WindowManager.class.equals(serviceClass)) return WINDOW_SERVICE;
        if (LayoutInflater.class.equals(serviceClass)) return LAYOUT_INFLATER_SERVICE;
        if (android.hardware.display.DisplayManager.class.equals(serviceClass)) return DISPLAY_SERVICE;
        if (ActivityManager.class.equals(serviceClass)) return ACTIVITY_SERVICE;
        if (android.os.PowerManager.class.equals(serviceClass)) return POWER_SERVICE;
        if (android.net.ConnectivityManager.class.equals(serviceClass)) return CONNECTIVITY_SERVICE;
        if (android.os.storage.StorageManager.class.equals(serviceClass)) return STORAGE_SERVICE;
        if (android.telephony.TelephonyManager.class.equals(serviceClass)) return TELEPHONY_SERVICE;
        if (android.media.AudioManager.class.equals(serviceClass)) return AUDIO_SERVICE;
        if (android.app.NotificationManager.class.equals(serviceClass)) return NOTIFICATION_SERVICE;
        if (android.app.AlarmManager.class.equals(serviceClass)) return ALARM_SERVICE;
        if (android.telephony.SubscriptionManager.class.equals(serviceClass)) return TELEPHONY_SUBSCRIPTION_SERVICE;
        if (android.accounts.AccountManager.class.equals(serviceClass)) return ACCOUNT_SERVICE;
        if (android.app.job.JobScheduler.class.equals(serviceClass)) return JOB_SCHEDULER_SERVICE;
        if (android.hardware.SensorManager.class.equals(serviceClass)) return SENSOR_SERVICE;
        if (android.appwidget.AppWidgetManager.class.equals(serviceClass)) return APPWIDGET_SERVICE;
        if (InputMethodManager.class.equals(serviceClass)) return INPUT_METHOD_SERVICE;
        if (android.os.UserManager.class.equals(serviceClass)) return USER_SERVICE;
        return null;
    }

    @Override public int checkPermission(String permission, int pid, int uid) { return HostPermissionPanel.check(this, permission); }
    @Override public int checkPermission(String permission, int pid, int uid, IBinder callerToken) { return HostPermissionPanel.check(this, permission); }
    @Override public int checkCallingPermission(String permission) { return HostPermissionPanel.check(this, permission); }
    @Override public int checkCallingOrSelfPermission(String permission) { return HostPermissionPanel.check(this, permission); }
    @Override public int checkSelfPermission(String permission) { return HostPermissionPanel.check(this, permission); }
    @Override public void enforcePermission(String permission, int pid, int uid, String message) {}
    @Override public void enforceCallingPermission(String permission, String message) {}
    @Override public void enforceCallingOrSelfPermission(String permission, String message) {}
    @Override public void grantUriPermission(String toPackage, Uri uri, int modeFlags) {}
    @Override public void revokeUriPermission(Uri uri, int modeFlags) {}
    @Override public int checkUriPermission(Uri uri, int pid, int uid, int modeFlags) { return PackageManager.PERMISSION_GRANTED; }
    @Override public int checkUriPermission(Uri uri, int pid, int uid, int modeFlags, IBinder callerToken) { return PackageManager.PERMISSION_GRANTED; }
    @Override public int checkCallingUriPermission(Uri uri, int modeFlags) { return PackageManager.PERMISSION_GRANTED; }
    @Override public int checkCallingOrSelfUriPermission(Uri uri, int modeFlags) { return PackageManager.PERMISSION_GRANTED; }
    @Override public int checkUriPermission(Uri uri, String readPermission, String writePermission, int pid, int uid, int modeFlags) { return PackageManager.PERMISSION_GRANTED; }
    @Override public void enforceUriPermission(Uri uri, int pid, int uid, int modeFlags, String message) {}
    @Override public void enforceCallingUriPermission(Uri uri, int modeFlags, String message) {}
    @Override public void enforceCallingOrSelfUriPermission(Uri uri, int modeFlags, String message) {}
    @Override public void enforceUriPermission(Uri uri, String readPermission, String writePermission, int pid, int uid, int modeFlags, String message) {}

    @Override public Context createPackageContext(String packageName, int flags) { return this; }
    @Override public Context createPackageContextAsUser(String packageName, int flags, UserHandle user) { return this; }
    @Override public Context createApplicationContext(ApplicationInfo application, int flags) {
        return webView == null ? this : webView.forApplication(application, this);
    }
    public Context createUserContext(UserHandle user) { return this; }
    @Override public int getUserId() { return 0; }
    @Override public Context createConfigurationContext(Configuration overrideConfiguration) { return this; }
    @Override public Context createDisplayContext(Display display) { return this; }
    @Override public Context createDeviceProtectedStorageContext() { return this; }
    @Override public Context createCredentialProtectedStorageContext() { return this; }
    @Override public DisplayAdjustments getDisplayAdjustments(int displayId) { return new DisplayAdjustments(); }
    @Override public Display getDisplay() { return mDefaultDisplay; }
    @Override public boolean isDeviceProtectedStorage() { return false; }
    @Override public boolean isCredentialProtectedStorage() { return false; }
    @Override public boolean moveSharedPreferencesFrom(Context sourceContext, String name) { return false; }
    @Override public boolean deleteSharedPreferences(String name) { return getSharedPreferencesPath(name).delete(); }

    private static final class HostContentResolver extends ContentResolver {
        private final IContentProvider mProviderProxy;
        private final Aosp7HostContext host;
        private final Map<String, IContentProvider> providers = new HashMap<>();
        HostContentResolver(Aosp7HostContext context) {
            super(context);
            host = context;
            mProviderProxy = (IContentProvider) Proxy.newProxyInstance(
                    IContentProvider.class.getClassLoader(),
                    new Class<?>[]{ IContentProvider.class },
                    new InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) {
                            if ("call".equals(method.getName())) {
                                return new Bundle();
                            }
                            if ("query".equals(method.getName()) && args != null && args.length > 3
                                    && args[3] instanceof String[]) {
                                // Aurora on API 25 gates session installs on
                                // Settings.Secure["install_non_market_apps"] == 1.
                                android.database.MatrixCursor cur =
                                        new android.database.MatrixCursor(new String[]{"name", "value"});
                                String[] sel = (String[]) args[3];
                                if (sel.length > 0 && "install_non_market_apps".equals(sel[0])) {
                                    cur.addRow(new Object[]{sel[0], "1"});
                                }
                                return cur;
                            }
                            return defaultReturn(method.getReturnType());
                        }
                    });
        }
        @Override protected synchronized IContentProvider acquireProvider(Context c, String name) {
            IContentProvider ready = providers.get(name);
            if (ready != null) return ready;
            if (host.mParsedPkg != null) for (PackageParser.Provider entry : host.mParsedPkg.providers) {
                if (entry.info.authority == null) continue;
                for (String authority : entry.info.authority.split(";")) {
                    if (!name.equals(authority)) continue;
                    try {
                        ContentProvider provider = (ContentProvider) host.mClassLoader.loadClass(entry.className).newInstance();
                        android.content.pm.ProviderInfo info = PackageParser.generateProviderInfo(
                                entry, PackageManager.GET_META_DATA, new android.content.pm.PackageUserState(), 0);
                        provider.attachInfo(host, info);
                        IContentProvider transport = provider.getIContentProvider();
                        for (String alias : entry.info.authority.split(";")) providers.put(alias, transport);
                        System.out.println("PROVIDER_READY " + name);
                        return transport;
                    } catch (Throwable error) { System.err.println("PROVIDER_WARN " + name + " " + error); }
                }
            }
            return mProviderProxy;
        }
        @Override public boolean releaseProvider(IContentProvider icp) { return true; }
        @Override protected IContentProvider acquireUnstableProvider(Context c, String name) { return acquireProvider(c, name); }
        @Override public boolean releaseUnstableProvider(IContentProvider icp) { return true; }
        @Override public void unstableProviderDied(IContentProvider icp) {}
    }

    private static final class HostSharedPreferences implements SharedPreferences {
        private static final java.util.concurrent.ScheduledExecutorService sSaveExec =
                java.util.concurrent.Executors.newSingleThreadScheduledExecutor(
                        new java.util.concurrent.ThreadFactory() {
                            @Override
                            public Thread newThread(Runnable r) {
                                Thread t = new Thread(r, "HostPrefsWriter");
                                t.setDaemon(true);
                                return t;
                            }
                        });
        private final File mFile;
        private final Map<String, Object> mMap = new HashMap<>();
        private final Set<OnSharedPreferenceChangeListener> mListeners = new HashSet<>();
        private volatile boolean mSavePending = false;

        HostSharedPreferences(File file) {
            mFile = file;
            load();
        }

        private synchronized void load() {
            if (!mFile.exists()) return;
            Properties p = new Properties();
            try (FileInputStream fis = new FileInputStream(mFile)) {
                p.load(fis);
                for (String k : p.stringPropertyNames()) {
                    String raw = p.getProperty(k);
                    if (raw == null || raw.length() < 2) continue;
                    char t = raw.charAt(0);
                    String v = raw.substring(2);
                    if (t == 'S') mMap.put(k, v);
                    else if (t == 'T') {
                        java.util.Set<String> set = new java.util.HashSet<>();
                        org.json.JSONArray arr = new org.json.JSONArray(v);
                        for (int i = 0; i < arr.length(); i++) set.add(arr.optString(i));
                        mMap.put(k, set);
                    }
                    else if (t == 'I') mMap.put(k, Integer.parseInt(v));
                    else if (t == 'L') mMap.put(k, Long.parseLong(v));
                    else if (t == 'F') mMap.put(k, Float.parseFloat(v));
                    else if (t == 'B') mMap.put(k, Boolean.parseBoolean(v));
                }
            } catch (Throwable ignored) {}
        }

        private void save() {
            Properties p = new Properties();
            synchronized (this) {
                mSavePending = false;
                for (Map.Entry<String, Object> e : mMap.entrySet()) {
                    Object val = e.getValue();
                    if (val instanceof String) p.setProperty(e.getKey(), "S:" + val);
                    else if (val instanceof java.util.Set) {
                        org.json.JSONArray arr = new org.json.JSONArray();
                        for (Object o : (java.util.Set<?>) val) arr.put(String.valueOf(o));
                        p.setProperty(e.getKey(), "T:" + arr.toString());
                    }
                    else if (val instanceof Integer) p.setProperty(e.getKey(), "I:" + val);
                    else if (val instanceof Long) p.setProperty(e.getKey(), "L:" + val);
                    else if (val instanceof Float) p.setProperty(e.getKey(), "F:" + val);
                    else if (val instanceof Boolean) p.setProperty(e.getKey(), "B:" + val);
                }
            }
            try (java.io.BufferedOutputStream bos = new java.io.BufferedOutputStream(new FileOutputStream(mFile))) {
                p.store(bos, "AOSP7 BB10 SharedPreferences");
            } catch (IOException ignored) {}
        }

        private synchronized void scheduleSave() {
            if (mSavePending) return;
            mSavePending = true;
            sSaveExec.schedule(new Runnable() {
                @Override
                public void run() {
                    save();
                }
            }, 250, java.util.concurrent.TimeUnit.MILLISECONDS);
        }

        @Override public synchronized Map<String, ?> getAll() { return new HashMap<>(mMap); }
        @Override public synchronized String getString(String key, String defValue) {
            Object v = mMap.get(key);
            return (v instanceof String) ? (String) v : defValue;
        }
        @Override @SuppressWarnings("unchecked")
        public synchronized Set<String> getStringSet(String key, Set<String> defValues) {
            Object v = mMap.get(key);
            return (v instanceof Set) ? (Set<String>) v : defValues;
        }
        @Override public synchronized int getInt(String key, int defValue) {
            Object v = mMap.get(key);
            return (v instanceof Integer) ? (Integer) v : defValue;
        }
        @Override public synchronized long getLong(String key, long defValue) {
            Object v = mMap.get(key);
            return (v instanceof Long) ? (Long) v : defValue;
        }
        @Override public synchronized float getFloat(String key, float defValue) {
            Object v = mMap.get(key);
            return (v instanceof Float) ? (Float) v : defValue;
        }
        @Override public synchronized boolean getBoolean(String key, boolean defValue) {
            Object v = mMap.get(key);
            return (v instanceof Boolean) ? (Boolean) v : defValue;
        }
        @Override public synchronized boolean contains(String key) { return mMap.containsKey(key); }
        @Override public Editor edit() { return new HostEditor(); }
        @Override public synchronized void registerOnSharedPreferenceChangeListener(OnSharedPreferenceChangeListener l) { if (l != null) mListeners.add(l); }
        @Override public synchronized void unregisterOnSharedPreferenceChangeListener(OnSharedPreferenceChangeListener l) { if (l != null) mListeners.remove(l); }

        private final class HostEditor implements Editor {
            private final Map<String, Object> mPending = new HashMap<>();
            private boolean mClear = false;

            @Override public Editor putString(String key, String value) { synchronized (this) { mPending.put(key, value); return this; } }
            @Override public Editor putStringSet(String key, Set<String> values) { synchronized (this) { mPending.put(key, values); return this; } }
            @Override public Editor putInt(String key, int value) { synchronized (this) { mPending.put(key, value); return this; } }
            @Override public Editor putLong(String key, long value) { synchronized (this) { mPending.put(key, value); return this; } }
            @Override public Editor putFloat(String key, float value) { synchronized (this) { mPending.put(key, value); return this; } }
            @Override public Editor putBoolean(String key, boolean value) { synchronized (this) { mPending.put(key, value); return this; } }
            @Override public Editor remove(String key) { synchronized (this) { mPending.put(key, this); return this; } }
            @Override public Editor clear() { synchronized (this) { mClear = true; return this; } }
            @Override public void apply() { commitInternal(false); }

            @Override
            public boolean commit() {
                return commitInternal(true);
            }

            private boolean commitInternal(boolean sync) {
                List<String> changed = new ArrayList<>();
                List<OnSharedPreferenceChangeListener> listeners;
                synchronized (HostSharedPreferences.this) {
                    if (mClear) {
                        mMap.clear();
                        mClear = false;
                    }
                    for (Map.Entry<String, Object> e : mPending.entrySet()) {
                        String k = e.getKey();
                        Object v = e.getValue();
                        if (v == this || v == null) {
                            mMap.remove(k);
                        } else {
                            mMap.put(k, v);
                        }
                        changed.add(k);
                    }
                    mPending.clear();
                    if (!sync) {
                        scheduleSave();
                    }
                    listeners = new ArrayList<>(mListeners);
                }
                if (sync) {
                    save();
                }
                for (int i = changed.size() - 1; i >= 0; --i) {
                    String k = changed.get(i);
                    for (OnSharedPreferenceChangeListener l : listeners) {
                        l.onSharedPreferenceChanged(HostSharedPreferences.this, k);
                    }
                }
                return true;
            }
        }
    }
}
