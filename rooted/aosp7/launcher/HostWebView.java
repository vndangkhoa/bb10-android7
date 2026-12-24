package org.bb10.aosp7;

import android.content.Context;
import android.content.ContextWrapper;
import android.content.pm.*;
import android.os.IBinder;
import android.webkit.*;
import dalvik.system.PathClassLoader;
import java.io.*;
import java.lang.reflect.Field;
import java.security.MessageDigest;
import java.util.Collections;
import java.util.Map;

/** Android 7's local WebView update service. No system_server or shared RELRO on QNX. */
final class HostWebView extends IWebViewUpdateService.Stub {
    // Adapted from Newdroid NdCWebView selection for the Android 7 host.
    private static final String PROBE = "org.bb10.webviewtest";
    private static final String PROVIDER = "com.android.webview";
    private static final String LIB = "libwebviewchromium.so";
    private final PackageInfo info;
    private final Context context;

    static boolean enabled(String packageName) {
        return PROBE.equals(packageName) || "com.google.android.gms".equals(packageName);
    }

    static int addResources(android.content.res.AssetManager assets, String packageName) {
        if (!enabled(packageName)) return 0;
        File apk = new File(System.getenv("ANDROID_ROOT"), "webview100/lineage.apk");
        if (!apk.isFile()) return 0;
        return assets.addAssetPathAsSharedLibrary(apk.getAbsolutePath());
    }

    static HostWebView install(Context host) {
        if (!enabled(host.getPackageName())) return null;
        try {
            HostWebView service = new HostWebView(host);
            Field field = Class.forName("android.os.ServiceManager").getDeclaredField("sCache");
            field.setAccessible(true);
            @SuppressWarnings("unchecked")
            Map<String, IBinder> services = (Map<String, IBinder>) field.get(null);
            services.put("webviewupdate", service);
            System.out.println("WEBVIEW_PROVIDER_READY version=" + service.info.versionName);
            return service;
        } catch (Exception | LinkageError e) {
            System.err.println("WEBVIEW_PROVIDER_ERROR " + e);
            e.printStackTrace();
            return null;
        }
    }

    private static void verify(File file, String expected) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (InputStream in = new FileInputStream(file)) {
            byte[] buffer = new byte[65536];
            for (int n; (n = in.read(buffer)) != -1;) digest.update(buffer, 0, n);
        }
        byte[] actual = digest.digest();
        for (int i = 0; i < actual.length; i++) {
            if ((actual[i] & 255) != Integer.parseInt(expected.substring(i*2, i*2+2), 16))
                throw new SecurityException("Wrong WebView file digest: " + file.getName());
        }
    }

    private HostWebView(Context host) throws Exception {
        File dir = new File(System.getenv("ANDROID_ROOT"), "webview100");
        File apk = new File(dir, "lineage.apk");
        verify(apk, "ef1ef7f8ab6dd08c61794cd2e76ae719f085362436b47908ce61aace0d99d464");
        verify(new File(dir, LIB), "f5e9c25f06245483062058292ae07d3a20b15e8666d80ad32d3d33f4661fc59a");
        System.out.println("WEBVIEW_DIGEST_OK");
        PackageParser.Package pkg = new PackageParser().parsePackage(apk, 0);
        PackageParser.collectCertificates(pkg, 0);
        info = PackageParser.generatePackageInfo(pkg, null,
                PackageManager.GET_SIGNATURES | PackageManager.GET_META_DATA |
                PackageManager.MATCH_DIRECT_BOOT_AWARE | PackageManager.MATCH_DIRECT_BOOT_UNAWARE,
                apk.lastModified(), apk.lastModified(), Collections.emptySet(), new PackageUserState());
        if (info == null || !PROVIDER.equals(info.packageName) || info.signatures == null ||
                info.signatures.length == 0 || !LIB.equals(WebViewFactory.getWebViewLibrary(info.applicationInfo)))
            throw new SecurityException("Invalid WebView provider");
        ApplicationInfo ai = info.applicationInfo;
        ai.publicSourceDir = ai.sourceDir = apk.getAbsolutePath();
        ai.nativeLibraryDir = dir.getAbsolutePath();
        ai.dataDir = host.getApplicationInfo().dataDir;
        ClassLoader loader = new PathClassLoader(ai.sourceDir, ai.nativeLibraryDir,
                HostWebView.class.getClassLoader());
        context = new ContextWrapper(host) {
            @Override public ClassLoader getClassLoader() { return loader; }
            @Override public ApplicationInfo getApplicationInfo() { return ai; }
            @Override public String getPackageName() { return PROVIDER; }
            @Override public String getPackageCodePath() { return ai.sourceDir; }
            @Override public String getPackageResourcePath() { return ai.publicSourceDir; }
        };
    }

    PackageInfo provider(String name) { return PROVIDER.equals(name) ? info : null; }
    Context forApplication(ApplicationInfo ai, Context fallback) {
        return ai != null && PROVIDER.equals(ai.packageName) ? context : fallback;
    }
    @Override public WebViewProviderResponse waitForAndGetProvider() {
        return new WebViewProviderResponse(info, WebViewFactory.LIBLOAD_SUCCESS);
    }
    @Override public WebViewProviderInfo[] getValidWebViewPackages() {
        return new WebViewProviderInfo[]{
            new WebViewProviderInfo(PROVIDER, "Android WebView", true, false, new String[0])
        };
    }
    @Override public WebViewProviderInfo[] getAllWebViewPackages() { return getValidWebViewPackages(); }
    @Override public String getCurrentWebViewPackageName() { return PROVIDER; }
    @Override public String changeProviderAndSetting(String name) { return PROVIDER; }
    @Override public boolean isFallbackPackage(String name) { return false; }
    @Override public void enableFallbackLogic(boolean enabled) {}
    @Override public void notifyRelroCreationCompleted() {}
}
