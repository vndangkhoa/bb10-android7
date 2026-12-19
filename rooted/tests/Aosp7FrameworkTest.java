import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.ServiceManager;
import android.util.DisplayMetrics;
import android.util.TypedValue;

public final class Aosp7FrameworkTest {
    public static void main(String[] args) throws Exception {
        // 1. APP_PROCESS_OK
        if (Build.VERSION.SDK_INT != 25 || !"7.1.2".equals(Build.VERSION.RELEASE)) {
            throw new AssertionError("Unexpected Build: sdk=" + Build.VERSION.SDK_INT + " rel=" + Build.VERSION.RELEASE);
        }
        System.out.println("APP_PROCESS_OK sdk=" + Build.VERSION.SDK_INT + " rel=" + Build.VERSION.RELEASE);

        // 2. LOOPER_OK (Looper.prepare + Handler + epoll/eventfd + quit)
        Looper.prepare();
        final boolean[] handlerRan = new boolean[] { false };
        Handler h = new Handler(Looper.myLooper());
        h.postDelayed(new Runnable() {
            @Override
            public void run() {
                handlerRan[0] = true;
                Looper.myLooper().quit();
            }
        }, 25);
        Looper.loop();
        if (!handlerRan[0]) {
            throw new AssertionError("Handler task did not execute");
        }
        System.out.println("LOOPER_OK handled=true");

        // 3. BINDER_JAVA_OK (ServiceManager.listServices + Parcel round-trip)
        String[] services = ServiceManager.listServices();
        int count = services != null ? services.length : -1;
        if (count <= 0) {
            throw new AssertionError("Expected live Binder services, got " + count);
        }
        Parcel p = Parcel.obtain();
        p.writeString("BB10-AOSP7");
        p.writeInt(25);
        p.setDataPosition(0);
        String ps = p.readString();
        int pi = p.readInt();
        p.recycle();
        if (!"BB10-AOSP7".equals(ps) || pi != 25) {
            throw new AssertionError("Parcel round-trip mismatch");
        }
        System.out.println("BINDER_JAVA_OK services=" + count + " first=" + services[0]);

        // 4. ASSET_RES_OK (AssetManager + Resources against framework-res.apk)
        AssetManager am = new AssetManager();
        int cookie = am.addAssetPath("/var/bb10-android7-root/aosp7/framework/framework-res.apk");
        if (cookie == 0) {
            throw new AssertionError("addAssetPath failed");
        }
        TypedValue tv = new TypedValue();
        DisplayMetrics dm = new DisplayMetrics();
        dm.setToDefaults();
        Configuration cfg = new Configuration();
        cfg.setToDefaults();
        Resources res = new Resources(am, dm, cfg);
        res.getValue(android.R.string.ok, tv, true);
        String okStr = res.getString(android.R.string.ok);
        if (tv.string == null || okStr == null || okStr.isEmpty()) {
            throw new AssertionError("Resource lookup failed: tv=" + tv.string + " str=" + okStr);
        }
        System.out.println("ASSET_RES_OK cookie=" + cookie + " android.R.string.ok=" + okStr);

        // 5. SQLITE_OK (SQLiteDatabase in-memory + libsqlite.so)
        SQLiteDatabase db = SQLiteDatabase.create(null);
        db.execSQL("CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT)");
        db.execSQL("INSERT INTO items(id, name) VALUES(7, 'Passport-N7')");
        try (Cursor c = db.rawQuery("SELECT name FROM items WHERE id=7", null)) {
            if (!c.moveToFirst() || !"Passport-N7".equals(c.getString(0))) {
                throw new AssertionError("SQLite query mismatch");
            }
            System.out.println("SQLITE_OK row=" + c.getString(0));
        } finally {
            db.close();
        }

        System.out.println("ALL_AOSP7_M4B1_OK");
        System.out.flush();
        System.exit(0);
    }
}
