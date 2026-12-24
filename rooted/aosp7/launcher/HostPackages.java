package org.bb10.aosp7;

import android.content.Context;
import android.content.pm.*;
import android.content.res.AssetManager;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.system.Os;
import android.system.StructStat;
import java.io.*;
import java.util.*;
import java.util.zip.*;

/** The BAR scans regular .apk files. Split sets keep a second link to the
 * base inside a hidden directory so PackageParser can open the set together. */
final class HostPackages {
    private static final File ROOT = new File(System.getenv("ANDROID_ROOT"), "apks");
    private static File parts(File base) {
        return new File(base.getParentFile(), "." + base.getName() + ".parts");
    }
    static File source(File base) throws Exception {
        File dir = parts(base);
        File link = new File(dir, "base.apk");
        if (!link.isFile()) return base;
        StructStat a = Os.stat(base.getPath()), b = Os.stat(link.getPath());
        return a.st_dev == b.st_dev && a.st_ino == b.st_ino ? dir : base;
    }
    static List<File> archives() {
        File[] files = ROOT.listFiles(f -> !f.getName().startsWith(".")
                && f.getName().endsWith(".apk") && f.isFile());
        return files == null ? Collections.emptyList() : Arrays.asList(files);
    }
    static List<PackageInfo> installed(PackageInfo self, String wanted, int flags) {
        List<PackageInfo> list = new ArrayList<>();
        if (wanted == null || wanted.equals(self.packageName)) list.add(self);
        for (File f : archives()) {
            if (f.getAbsolutePath().equals(self.applicationInfo.sourceDir)) continue;
            try {
                String pkg = PackageParser.parseApkLite(f, 0).packageName;
                if (self.packageName.equals(pkg) || (wanted != null && !wanted.equals(pkg))) continue;
                PackageParser.Package parsed = new PackageParser().parsePackage(source(f), 0);
                if ((flags & PackageManager.GET_SIGNATURES) != 0) PackageParser.collectCertificates(parsed, 0);
                PackageInfo info = PackageParser.generatePackageInfo(parsed, null, flags |
                        PackageManager.MATCH_DIRECT_BOOT_AWARE | PackageManager.MATCH_DIRECT_BOOT_UNAWARE,
                        f.lastModified(), f.lastModified(), Collections.emptySet(), new PackageUserState());
                if (info == null) continue;
                info.applicationInfo.publicSourceDir = info.applicationInfo.sourceDir = f.getAbsolutePath();
                info.applicationInfo.splitPublicSourceDirs = info.applicationInfo.splitSourceDirs = parsed.splitCodePaths;
                if ((flags & PackageManager.GET_SIGNATURES) != 0) MicroGIdentity.apply(info, f);
                list.add(info);
            } catch (Exception e) { System.err.println("APK_CATALOG " + f.getName() + " " + e); }
        }
        return list;
    }

    static Install validate(Context ctx, File dir, String expected) throws Exception {
        PackageParser.Package pkg = new PackageParser().parsePackage(dir, 0);
        if (!pkg.packageName.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+")
                || (expected != null && !pkg.packageName.equals(expected)))
            throw new IOException("Wrong package name");
        if (pkg.applicationInfo.minSdkVersion > 25) throw new IOException("Requires a newer Android version");
        PackageParser.collectCertificates(pkg, 0);
        if (pkg.mSignatures == null || pkg.mSignatures.length == 0) throw new IOException("No signer");
        boolean nativeCode = false, arm = false;
        for (File file : dir.listFiles()) {
            try (ZipFile zip = new ZipFile(file)) {
                Enumeration<? extends ZipEntry> entries = zip.entries();
                while (entries.hasMoreElements()) {
                    String name = entries.nextElement().getName();
                    if (!name.startsWith("lib/") || !name.endsWith(".so")) continue;
                    nativeCode = true;
                    if (name.startsWith("lib/armeabi-v7a/") || name.startsWith("lib/armeabi/")) arm = true;
                }
            }
        }
        if (nativeCode && !arm) throw new IOException("Missing 32-bit ARM libraries");
        File previous = null;
        long previousTime = 0, previousSize = 0;
        for (File file : archives()) {
            String existingName;
            try { existingName = PackageParser.parseApkLite(file, 0).packageName; }
            catch (PackageParser.PackageParserException e) { continue; }
            if (!pkg.packageName.equals(existingName)) continue;
            PackageParser.Package old = new PackageParser().parsePackage(source(file), 0);
            PackageParser.collectCertificates(old, 0);
            if (old.mSignatures == null || !new HashSet<>(Arrays.asList(old.mSignatures))
                    .equals(new HashSet<>(Arrays.asList(pkg.mSignatures))))
                throw new IOException("Update signature does not match");
            if (pkg.mVersionCode < old.mVersionCode) throw new IOException("Version downgrade not allowed");
            if ((old.splitCodePaths != null && old.splitCodePaths.length > 0) ||
                    (pkg.splitCodePaths != null && pkg.splitCodePaths.length > 0))
                throw new IOException("Split APK updates are not supported yet");
            previous = file;
            previousTime = file.lastModified();
            previousSize = file.length();
            break;
        }
        if (previous == null && archives().size() >= 32) throw new IOException("BB10 app list full");
        return new Install(ctx, pkg, previous, previousTime, previousSize);
    }

    static final class Install {
        final Context ctx;
        final PackageParser.Package pkg;
        final File previous;
        final long previousTime, previousSize;
        Install(Context ctx, PackageParser.Package pkg, File previous, long time, long size) {
            this.ctx = ctx; this.pkg = pkg; this.previous = previous;
            previousTime = time; previousSize = size;
        }

        void publish() throws Exception {
            File dest = previous != null ? previous : new File(ROOT, pkg.packageName + ".apk");
            File base = new File(pkg.baseCodePath);
            if (!base.setReadable(true, false)) throw new IOException("Cannot set APK permissions");
            if (previous != null) {
                if (!previous.isFile() || previous.length() != previousSize ||
                        previous.lastModified() != previousTime) throw new IOException("Installed APK changed");
                File next = new File(ROOT, "." + pkg.packageName + ".update-" + System.nanoTime());
                try {
                    Os.link(base.getPath(), next.getPath());
                    Os.rename(next.getPath(), dest.getPath());
                } finally { next.delete(); }
                try { cacheIcon(ctx, pkg, dest.getName()); }
                catch (Exception e) { System.err.println("APK_ICON " + e); }
                return;
            }
            File cluster = parts(dest);
            List<File> links = new ArrayList<>();
            try {
                if (pkg.splitCodePaths != null && pkg.splitCodePaths.length > 0) {
                    if (!cluster.mkdir()) throw new IOException("Cannot create split directory");
                    links.add(cluster);
                    File b = new File(cluster, "base.apk");
                    Os.link(base.getPath(), b.getPath());
                    links.add(b);
                    for (int i = 0; i < pkg.splitCodePaths.length; i++) {
                        File split = new File(cluster, "split" + i + ".apk");
                        new File(pkg.splitCodePaths[i]).setReadable(true, false);
                        Os.link(pkg.splitCodePaths[i], split.getPath());
                        links.add(split);
                    }
                }
                Os.link(base.getPath(), dest.getPath());
            } catch (Exception e) {
                for (int i = links.size() - 1; i >= 0; --i) links.get(i).delete();
                throw e;
            }
            try { cacheIcon(ctx, pkg, dest.getName()); }
            catch (Exception e) { System.err.println("APK_ICON " + e); }
        }
    }

    static void ensureIcon(Resources res, int iconId, String apkName) {
        if (iconId == 0) return;
        File shared = new File("/accounts/1000/shared/misc/bb10a7_icons", apkName + ".png");
        File fallback = new File(ROOT.getParentFile(), "data/icons/" + apkName + ".png");
        if (shared.isFile() || fallback.isFile()) return;
        for (File dest : new File[]{shared, fallback}) {
            File temp = null;
            Bitmap bitmap = null;
            try {
                File dir = dest.getParentFile();
                if (!dir.isDirectory() && !dir.mkdirs()) continue;
                Drawable icon = res.getDrawable(iconId, null);
                bitmap = Bitmap.createBitmap(192, 192, Bitmap.Config.ARGB_8888);
                icon.setBounds(0, 0, 192, 192);
                icon.draw(new Canvas(bitmap));
                temp = File.createTempFile("icon", ".tmp", dir);
                try (FileOutputStream out = new FileOutputStream(temp)) {
                    if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)) throw new IOException("PNG encoding failed");
                }
                if (!temp.setReadable(true, false) || !temp.renameTo(dest)) throw new IOException("Icon cache unavailable");
                return;
            } catch (Throwable e) { System.err.println("ICON_CACHE " + apkName + " " + e); }
            finally {
                if (temp != null) temp.delete();
                if (bitmap != null) bitmap.recycle();
            }
        }
    }

    // Render through API 25 Resources so the density and legacy alternatives
    // are resolved even when the APK uses obfuscated paths or adaptive icons.
    private static void cacheIcon(Context ctx, PackageParser.Package pkg, String name) throws Exception {
        if (pkg.applicationInfo.icon == 0) return;
        File dir = new File("/accounts/1000/shared/misc/bb10a7_icons");
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("Icon directory unavailable");
        AssetManager assets = new AssetManager();
        try {
            assets.addAssetPath(pkg.baseCodePath);
            if (pkg.splitCodePaths != null)
                for (String path : pkg.splitCodePaths) assets.addAssetPath(path);
            Resources host = ctx.getResources();
            Resources res = new Resources(assets, host.getDisplayMetrics(), host.getConfiguration());
            Drawable icon = res.getDrawable(pkg.applicationInfo.icon, null);
            Bitmap image = Bitmap.createBitmap(192, 192, Bitmap.Config.ARGB_8888);
            icon.setBounds(0, 0, 192, 192);
            icon.draw(new Canvas(image));
            File temp = File.createTempFile("icon", ".tmp", dir);
            try {
                try (FileOutputStream out = new FileOutputStream(temp)) {
                    if (!image.compress(Bitmap.CompressFormat.PNG, 100, out)) throw new IOException("PNG encoding failed");
                }
                if (!temp.renameTo(new File(dir, name + ".png"))) throw new IOException("PNG rename failed");
            } finally { temp.delete(); image.recycle(); }
        } finally { assets.close(); }
    }
}
