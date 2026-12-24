package org.bb10.aosp7;

import android.os.SystemClock;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;

final class PassportInput {
    final PassportGestures gestures = new PassportGestures();
    private int padLogs, navLogs;
    private final int[] loc = new int[2];

    // QNX uses separate events for off-display keyboard touches, relative
    // wheel motion, and recognized swipes. Never turn a key touch into a tap.
    boolean consume(View root, int[] e) {
        int type = e[0];
        int delta;
        if (type == QnxScreenBridge.SCREEN_EVENT_KEYBOARD) {
            if ((e[1] & 1) != 0) gestures.keyPressed(SystemClock.uptimeMillis());
            return false;
        } else if (type >= 100 && type <= 102 && e[4] == 1) {
            if (type == QnxScreenBridge.SCREEN_EVENT_MTOUCH_TOUCH) {
                gestures.padDown(e[2], e[3], SystemClock.uptimeMillis());
                return true;
            }
            delta = gestures.padMove(e[2], e[3], type == QnxScreenBridge.SCREEN_EVENT_MTOUCH_RELEASE);
        } else if (type == QnxScreenBridge.SCREEN_EVENT_POINTER && e[4] != 0) {
            delta = Math.max(-4, Math.min(4, e[4])) * root.getHeight() / 12;
        } else if (type == QnxScreenBridge.SCREEN_EVENT_JOG) {
            delta = Math.max(-24, Math.min(24, e[3])) * 12;
        } else if (type == QnxScreenBridge.SCREEN_EVENT_GESTURE && (e[4] == 0x51 || e[4] == 0x52)) {
            delta = (e[4] == 0x52 ? 1 : -1) * root.getHeight() / 4;
        } else return false;
        if (delta == 0) return true;
        View target = findList(root, root.getWidth(), root.getHeight(), delta);
        if (padLogs++ < 6) System.out.println("KEYPAD_SCROLL type=" + type + " list=" + (target != null));
        if (target != null) target.scrollBy(0, delta);
        else wheel(root, delta);
        return true;
    }

    private View findList(View v, int width, int height, int dy) {
        if (v.getVisibility() != View.VISIBLE || v.getWidth() < width / 2
                || v.getHeight() < height / 3 || v.getAlpha() == 0) return null;
        v.getLocationInWindow(loc);
        if (loc[0] >= width || loc[1] >= height || loc[0] + v.getWidth() <= 0
                || loc[1] + v.getHeight() <= 0) return null;
        if (v.canScrollVertically(dy > 0 ? 1 : -1)) return v;
        if (v instanceof ViewGroup) {
            ViewGroup parent = (ViewGroup) v;
            for (int i = parent.getChildCount() - 1; i >= 0; i--) {
                View child = findList(parent.getChildAt(i), width, height, dy);
                if (child != null) return child;
            }
        }
        return null;
    }

    private void wheel(View root, int delta) {
        MotionEvent.PointerCoords coords = new MotionEvent.PointerCoords();
        coords.x = root.getWidth() / 2f;
        coords.y = root.getHeight() / 2f;
        coords.setAxisValue(MotionEvent.AXIS_VSCROLL, -delta / 100f);
        MotionEvent.PointerProperties props = new MotionEvent.PointerProperties();
        props.id = 0;
        props.toolType = MotionEvent.TOOL_TYPE_MOUSE;
        long now = SystemClock.uptimeMillis();
        MotionEvent event = MotionEvent.obtain(now, now, MotionEvent.ACTION_SCROLL, 1,
                new MotionEvent.PointerProperties[]{props}, new MotionEvent.PointerCoords[]{coords},
                0, 0, 1, 1, 0, 0, InputDevice.SOURCE_MOUSE, 0);
        try { root.dispatchGenericMotionEvent(event); }
        finally { event.recycle(); }
    }

    void cancelTouch(View root, long downTime, int x, int y) {
        long now = SystemClock.uptimeMillis();
        MotionEvent cancel = MotionEvent.obtain(downTime, now, MotionEvent.ACTION_CANCEL, x, y, 0);
        cancel.setSource(InputDevice.SOURCE_TOUCHSCREEN);
        try { root.dispatchTouchEvent(cancel); }
        finally { cancel.recycle(); }
    }

    void navigate(View root, int direction) {
        long now = SystemClock.uptimeMillis();
        int key = direction < 0 ? KeyEvent.KEYCODE_BACK : KeyEvent.KEYCODE_FORWARD;
        boolean handled = root.dispatchKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_DOWN, key, 0));
        handled |= root.dispatchKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_UP, key, 0));
        if (navLogs++ < 8) System.out.println("EDGE_NAV key=" + key + " handled=" + handled);
    }
}
