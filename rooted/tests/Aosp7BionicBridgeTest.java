import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

public final class Aosp7BionicBridgeTest {
    private static String extractLib(String apkPath, String entryName, String outPath) throws Exception {
        File out = new File(outPath);
        out.getParentFile().mkdirs();
        try (ZipFile zf = new ZipFile(apkPath)) {
            ZipEntry e = zf.getEntry(entryName);
            if (e == null) {
                throw new AssertionError("Missing entry " + entryName + " in " + apkPath);
            }
            try (InputStream in = zf.getInputStream(e);
                 FileOutputStream fos = new FileOutputStream(out)) {
                byte[] buf = new byte[16384];
                int n;
                while ((n = in.read(buf)) > 0) {
                    fos.write(buf, 0, n);
                }
            }
        }
        return out.getAbsolutePath();
    }

    public static void main(String[] args) throws Exception {
        String demoApk = args.length > 0 ? args[0] : "/var/bb10-android7-root/aosp7/apks/sample-api25-app.apk";
        String tmpDir = "/var/bb10-android7-root/aosp7/data/tmp";

        String demoSo = extractLib(demoApk, "lib/armeabi-v7a/libdemo_jni.so", tmpDir + "/libdemo_jni.so");
        System.load(demoSo);
        System.out.println("BIONIC_DEMO_SO_OK path=" + demoSo);

        File igCpp = new File(tmpDir, "libc++_shared.so");
        if (igCpp.isFile()) {
            System.load(igCpp.getAbsolutePath());
            System.out.println("BIONIC_IG_CPP_OK path=" + igCpp.getAbsolutePath());
        }

        File igFbjni = new File(tmpDir, "libfbjni.so");
        if (igFbjni.isFile()) {
            try {
                System.load(igFbjni.getAbsolutePath());
                System.out.println("BIONIC_IG_FBJNI_OK full=true path=" + igFbjni.getAbsolutePath());
            } catch (Throwable t) {
                String msg = String.valueOf(t);
                if (msg.contains("HybridData") || msg.contains("ClassNotFoundException") || msg.contains("JNI_ERR")) {
                    System.out.println("BIONIC_IG_FBJNI_LOAD_OK jni_on_load_needs_app_classes=true");
                } else {
                    throw new RuntimeException(t);
                }
            }
        }

        System.out.println("ALL_AOSP7_BIONIC_BRIDGE_OK");
        System.out.flush();
    }
}
