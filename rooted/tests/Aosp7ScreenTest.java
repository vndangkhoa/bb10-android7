import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.os.Build;
import java.io.FileOutputStream;
import org.bb10.aosp7.QnxScreenBridge;

public final class Aosp7ScreenTest {
    public static void main(String[] args) throws Exception {
        String outPng = "/var/bb10-android7-root/aosp7/logs/screen_test.png";
        int holdMs = 2000;
        if (args.length > 0 && args[0].length() > 0) {
            outPng = args[0];
        }
        if (args.length > 1) {
            holdMs = Integer.parseInt(args[1]);
        }

        QnxScreenBridge screen = new QnxScreenBridge(0, 0, "BB10-AOSP7-ScreenTest");
        if (!screen.isValid()) {
            throw new AssertionError("QnxScreenBridge window creation failed (handle=0)");
        }
        int w = screen.getWidth();
        int h = screen.getHeight();
        System.out.println("SCREEN_WINDOW_OK size=" + w + "x" + h);

        Bitmap bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(bmp);

        Paint bg = new Paint(Paint.ANTI_ALIAS_FLAG);
        bg.setShader(new LinearGradient(0, 0, 0, h,
                0xFF0D1B2A, 0xFF1B263B, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, w, h, bg);

        Paint card = new Paint(Paint.ANTI_ALIAS_FLAG);
        card.setColor(0xFF1F2D42);
        c.drawRoundRect(new RectF(96, 180, w - 96, h - 180), 48, 48, card);

        Paint border = new Paint(Paint.ANTI_ALIAS_FLAG);
        border.setStyle(Paint.Style.STROKE);
        border.setStrokeWidth(6f);
        border.setColor(0xFF38BDF8);
        c.drawRoundRect(new RectF(96, 180, w - 96, h - 180), 48, 48, border);

        // Color calibration swatches: Pure Red, Pure Green, Pure Blue
        Paint sw = new Paint(Paint.ANTI_ALIAS_FLAG);
        sw.setColor(0xFFEF4444);
        c.drawRoundRect(new RectF(160, 260, 440, 360), 20, 20, sw);
        sw.setColor(0xFF22C55E);
        c.drawRoundRect(new RectF(480, 260, 760, 360), 20, 20, sw);
        sw.setColor(0xFF3B82F6);
        c.drawRoundRect(new RectF(800, 260, 1080, 360), 20, 20, sw);

        Paint title = new Paint(Paint.ANTI_ALIAS_FLAG);
        title.setColor(Color.WHITE);
        title.setTextSize(76f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        c.drawText("Android " + Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + ")", 160, 520, title);

        Paint sub = new Paint(Paint.ANTI_ALIAS_FLAG);
        sub.setColor(0xFF93C5FD);
        sub.setTextSize(50f);
        c.drawText("BlackBerry Passport QNX Screen Bridge", 160, 620, sub);

        Paint info = new Paint(Paint.ANTI_ALIAS_FLAG);
        info.setColor(0xFFE2E8F0);
        info.setTextSize(42f);
        c.drawText("Skia + HarfBuzz + FreeType + Minikin -> libscreen.so.1", 160, 760, info);
        c.drawText("Window: " + w + "x" + h + "   VM: " + System.getProperty("java.vm.name")
                + " " + System.getProperty("java.vm.version"), 160, 840, info);
        c.drawText("Brand: " + Build.BRAND + " / " + Build.MODEL, 160, 920, info);

        FileOutputStream fos = new FileOutputStream(outPng);
        bmp.compress(Bitmap.CompressFormat.PNG, 100, fos);
        fos.close();

        int postRc = screen.present(bmp);
        if (postRc != 0) {
            screen.destroy();
            throw new AssertionError("screen.present failed rc=" + postRc);
        }
        System.out.println("SCREEN_POST_OK rc=" + postRc + " png=" + outPng);

        int[] ev = new int[5];
        long deadline = System.currentTimeMillis() + holdMs;
        int evCount = 0;
        while (System.currentTimeMillis() < deadline) {
            int r = screen.pollEvent(ev);
            if (r > 0) {
                evCount++;
                if (ev[0] == QnxScreenBridge.SCREEN_EVENT_CLOSE) {
                    break;
                }
            }
            Thread.sleep(50);
        }
        System.out.println("SCREEN_EVENTS_POLLED count=" + evCount);
        screen.destroy();
        bmp.recycle();
        System.out.println("ALL_AOSP7_SCREEN_OK");
        System.out.flush();
        System.exit(0);
    }
}
