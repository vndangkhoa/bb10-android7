package org.bb10.aosp7;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;

/** Keep video in the normal View draw order, including clips, overlays and transforms. */
final class PassportCanvas extends Canvas {
    private final QnxScreenBridge screen;
    private boolean video;

    PassportCanvas(QnxScreenBridge screen, long wrapper, int dpi) {
        // The bridge owns this wrapper. Canvas(long) would register a second finalizer.
        mNativeCanvasWrapper = wrapper;
        setDensity(dpi);
        this.screen = screen;
        try {
            QnxScreenBridge.nativeEnableVideo();
            video = true;
        } catch (UnsatisfiedLinkError oldBridge) {
            System.out.println("BB10_YUV using CPU bridge");
        }
    }

    @Override public void drawBitmap(Bitmap b, Rect src, Rect dst, Paint paint) {
        // 96 is kPreviewEdge in qnx_yuv.h. Native code checks bitmap identity.
        if (video && src == null && (b.getWidth() == 96 || b.getHeight() == 96)
                && screen.drawVideo(b, dst, paint)) return;
        super.drawBitmap(b, src, dst, paint);
    }
}
