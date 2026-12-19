import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.opengl.EGL14;
import android.opengl.EGLDisplay;
import java.io.ByteArrayOutputStream;

public final class Aosp7GraphicsServicesTest {
    public static void main(String[] args) throws Exception {
        // 1. BITMAP_CANVAS_OK: 128x128 ARGB_8888 Bitmap + Canvas rect + circle + text
        Bitmap bmp = Bitmap.createBitmap(128, 128, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bmp);
        canvas.drawColor(Color.BLACK);

        Paint rectPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        rectPaint.setColor(0xFF11AA44);
        canvas.drawRect(8, 8, 60, 60, rectPaint);

        Paint circlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        circlePaint.setColor(0xFF2255EE);
        canvas.drawCircle(96, 40, 20, circlePaint);

        Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        textPaint.setColor(Color.WHITE);
        textPaint.setTextSize(22f);
        textPaint.setTypeface(Typeface.DEFAULT);
        canvas.drawText("BB10-N7", 12, 104, textPaint);

        int bgPx = bmp.getPixel(2, 2);
        int rectPx = bmp.getPixel(24, 24);
        int circlePx = bmp.getPixel(96, 40);
        int textNonBg = 0;
        for (int y = 80; y < 115; y++) {
            for (int x = 10; x < 118; x++) {
                if (bmp.getPixel(x, y) != Color.BLACK) {
                    textNonBg++;
                }
            }
        }
        if (bgPx != Color.BLACK || rectPx != 0xFF11AA44 || circlePx != 0xFF2255EE || textNonBg < 10) {
            throw new AssertionError("Canvas readback mismatch: bg=" + Integer.toHexString(bgPx)
                    + " rect=" + Integer.toHexString(rectPx)
                    + " circle=" + Integer.toHexString(circlePx)
                    + " textNonBg=" + textNonBg);
        }
        System.out.println("BITMAP_CANVAS_OK rect=0x" + Integer.toHexString(rectPx)
                + " circle=0x" + Integer.toHexString(circlePx) + " textPx=" + textNonBg);

        // 2. PNG_ROUNDTRIP_OK: Bitmap.compress(PNG) -> BitmapFactory.decodeByteArray
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        boolean compressed = bmp.compress(Bitmap.CompressFormat.PNG, 100, baos);
        byte[] pngBytes = baos.toByteArray();
        if (!compressed || pngBytes.length < 100) {
            throw new AssertionError("PNG compress failed: compressed=" + compressed + " len=" + pngBytes.length);
        }
        Bitmap decoded = BitmapFactory.decodeByteArray(pngBytes, 0, pngBytes.length);
        if (decoded == null || decoded.getWidth() != 128 || decoded.getHeight() != 128) {
            throw new AssertionError("PNG decode failed: " + decoded);
        }
        if (decoded.getPixel(24, 24) != 0xFF11AA44 || decoded.getPixel(96, 40) != 0xFF2255EE) {
            throw new AssertionError("Decoded pixel mismatch");
        }
        System.out.println("PNG_ROUNDTRIP_OK bytes=" + pngBytes.length + " dims="
                + decoded.getWidth() + "x" + decoded.getHeight());
        bmp.recycle();
        decoded.recycle();

        // 3. EGL_JNI_OK: EGL14 native linkage + eglGetDisplay probe
        EGLDisplay dpy = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        int eglErr = EGL14.eglGetError();
        System.out.println("EGL_JNI_OK dpy=" + dpy + " err=0x" + Integer.toHexString(eglErr));

        // 4. SERVICES_OK: Class.forName(SystemServer) + loadLibrary("android_servers")
        Class<?> srvCls = Class.forName("com.android.server.SystemServer");
        System.loadLibrary("android_servers");
        System.out.println("SERVICES_OK cls=" + srvCls.getName());

        String intHex = Integer.toHexString(0xFF11AA44);
        String longHex = Long.toHexString(0xCAFEBABE12345678L);
        if (!"ff11aa44".equals(intHex) || !"cafebabe12345678".equals(longHex)) {
            throw new AssertionError("HexString mismatch: intHex=" + intHex + " longHex=" + longHex);
        }
        System.out.println("HEX_OK int=" + intHex + " long=" + longHex);

        System.out.println("ALL_AOSP7_M4B2_OK");
        System.out.flush();
        System.exit(0);
    }
}
