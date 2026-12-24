package org.bb10.aosp7;

import android.graphics.Bitmap;
import android.graphics.Rect;
import java.nio.ByteBuffer;

public final class QnxScreenBridge {
    static {
        System.loadLibrary("bb10screen_bridge");
    }

    public static final int SCREEN_EVENT_NONE = 0;
    public static final int SCREEN_EVENT_CLOSE = 3;
    public static final int SCREEN_EVENT_JOG = 5;
    public static final int SCREEN_EVENT_GESTURE = 18;
    public static final int SCREEN_EVENT_POINTER = 6;
    public static final int SCREEN_EVENT_KEYBOARD = 7;
    public static final int SCREEN_EVENT_MTOUCH_TOUCH = 100;
    public static final int SCREEN_EVENT_MTOUCH_MOVE = 101;
    public static final int SCREEN_EVENT_MTOUCH_RELEASE = 102;

    private long handle;
    private ByteBuffer directBufA;
    private ByteBuffer directBufB;
    private boolean useA = true;
    private final Object postLock = new Object();
    private ByteBuffer pendingBuf;
    private int pendingW;
    private int pendingH;
    private int pendingRx;
    private int pendingRy;
    private int pendingRw;
    private int pendingRh;
    private boolean postBusy;
    private Thread postThread;

    public QnxScreenBridge(int reqWidth, int reqHeight, String title) {
        this.handle = nativeCreateWindow(reqWidth, reqHeight, title);
    }

    public boolean isValid() {
        return handle != 0;
    }

    public int getWidth() {
        return handle != 0 ? nativeGetWidth(handle) : 0;
    }

    public int getHeight() {
        return handle != 0 ? nativeGetHeight(handle) : 0;
    }

    public void setSwapRb(boolean swapRb) {
        if (handle != 0) {
            nativeSetSwapRb(handle, swapRb);
        }
    }

    public long getGpuCanvasWrapper() {
        return handle != 0 ? nativeGetGpuCanvasWrapper(handle) : 0;
    }

    public boolean isGpuEnabled() {
        return getGpuCanvasWrapper() != 0;
    }

    static native int nativeHub(String id, String label, byte[] body, String uri);
    static native void nativeEnableVideo();
    private static native boolean nativeDrawVideo(long handle, Bitmap preview, int left,
            int top, int right, int bottom, long paint);

    boolean drawVideo(Bitmap preview, Rect dst, android.graphics.Paint paint) {
        return nativeDrawVideo(handle, preview, dst.left, dst.top, dst.right, dst.bottom,
                paint == null ? 0 : paint.getNativeInstance());
    }

    public int gpuSwap() {
        return handle != 0 ? nativeGpuSwap(handle) : -1;
    }

    public int present(Bitmap bmp) {
        return present(bmp, null);
    }

    public int present(Bitmap bmp, Rect dirtyRect) {
        if (handle == 0 || bmp == null) {
            return -1;
        }
        int w = bmp.getWidth();
        int h = bmp.getHeight();
        int needBytes = w * h * 4;
        ByteBuffer buf;
        if (useA) {
            if (directBufA == null || directBufA.capacity() < needBytes) {
                directBufA = ByteBuffer.allocateDirect(needBytes);
            }
            buf = directBufA;
        } else {
            if (directBufB == null || directBufB.capacity() < needBytes) {
                directBufB = ByteBuffer.allocateDirect(needBytes);
            }
            buf = directBufB;
        }
        useA = !useA;
        buf.rewind();
        bmp.copyPixelsToBuffer(buf);
        int nrx = 0, nry = 0, nrw = 0, nrh = 0;
        if (dirtyRect != null && dirtyRect.width() > 0 && dirtyRect.height() > 0) {
            nrx = dirtyRect.left;
            nry = dirtyRect.top;
            nrw = dirtyRect.width();
            nrh = dirtyRect.height();
        }
        synchronized (postLock) {
            if (postThread == null) {
                postThread = new Thread(() -> {
                    while (true) {
                        ByteBuffer work;
                        int ww, hh, rx, ry, rw, rh;
                        synchronized (postLock) {
                            while (pendingBuf == null && handle != 0) {
                                try { postLock.wait(); } catch (InterruptedException ignored) {}
                            }
                            if (handle == 0) return;
                            work = pendingBuf;
                            ww = pendingW;
                            hh = pendingH;
                            rx = pendingRx;
                            ry = pendingRy;
                            rw = pendingRw;
                            rh = pendingRh;
                            pendingBuf = null;
                            pendingRw = 0;
                            pendingRh = 0;
                            postBusy = true;
                        }
                        nativePostRgbaBufferRect(handle, work, ww, hh, rx, ry, rw, rh);
                        synchronized (postLock) {
                            postBusy = false;
                        }
                    }
                }, "QnxScreenPost");
                postThread.setDaemon(true);
                postThread.start();
            }
            if (pendingBuf != null) {
                if (pendingRw <= 0 || pendingRh <= 0 || nrw <= 0 || nrh <= 0) {
                    nrx = 0; nry = 0; nrw = 0; nrh = 0;
                } else {
                    int left = Math.min(pendingRx, nrx);
                    int top = Math.min(pendingRy, nry);
                    int right = Math.max(pendingRx + pendingRw, nrx + nrw);
                    int bottom = Math.max(pendingRy + pendingRh, nry + nrh);
                    nrx = left; nry = top; nrw = right - left; nrh = bottom - top;
                }
            }
            pendingBuf = buf;
            pendingW = w;
            pendingH = h;
            pendingRx = nrx;
            pendingRy = nry;
            pendingRw = nrw;
            pendingRh = nrh;
            postLock.notifyAll();
        }
        return 0;
    }

    public int pollEvent(int[] out5) {
        if (handle == 0) {
            return -1;
        }
        return nativePollEvent(handle, out5);
    }

    public int waitEvent(int[] out5, long timeoutMs) {
        if (handle == 0) {
            return -1;
        }
        return nativeWaitEvent(handle, out5, timeoutMs);
    }

    public void destroy() {
        if (handle != 0) {
            nativeDestroyWindow(handle);
            handle = 0;
        }
    }

    public static void setVirtualKeyboardVisible(boolean show) {
        nativeSetVirtualKeyboardVisible(show);
    }

    public static int openUrl(String url) {
        return (url == null || url.isEmpty()) ? -1 : nativeOpenUrl(url);
    }

    public static int[] getDisplaySize() {
        try {
            int[] out = new int[2];
            if (nativeGetDisplaySize(out) && out[0] > 0 && out[1] > 0) {
                return out;
            }
        } catch (Throwable ignored) {}
        return null;
    }

    public static void fastExit(int code) {
        nativeFastExit(code);
    }

    private static native boolean nativeGetDisplaySize(int[] out2);
    private static native long nativeCreateWindow(int reqWidth, int reqHeight, String title);
    private static native int nativeGetWidth(long handle);
    private static native int nativeGetHeight(long handle);
    private static native void nativeSetSwapRb(long handle, boolean swapRb);
    private static native int nativePostArgbPixels(long handle, int[] argbPixels, int width, int height);
    private static native int nativePostRgbaBuffer(long handle, ByteBuffer rgbaBuf, int width, int height);
    private static native int nativePostRgbaBufferRect(long handle, ByteBuffer rgbaBuf, int width, int height, int rx, int ry, int rw, int rh);
    private static native int nativePollEvent(long handle, int[] out5);
    private static native int nativeWaitEvent(long handle, int[] out5, long timeoutMs);
    private static native long nativeGetGpuCanvasWrapper(long handle);
    private static native int nativeGpuSwap(long handle);
    private static native void nativeDestroyWindow(long handle);
    private static native void nativeSetVirtualKeyboardVisible(boolean show);
    private static native int nativeOpenUrl(String url);
    private static native void nativeFastExit(int code);
}
