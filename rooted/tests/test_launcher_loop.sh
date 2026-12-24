#!/usr/bin/env bash
# Exercise the real launcher controllers on a host JVM without a QNX screen.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/android/"{view,os}

cat > "$tmp/android/view/View.java" <<'JAVA'
package android.view;

public class View {
    public static final int VISIBLE = 0;
    public static class MeasureSpec {
        public static final int EXACTLY = 1;
        public static int makeMeasureSpec(int size, int mode) { return size; }
    }
    int top, bottom, width;
    float dy;
    public boolean up, attached = true;
    public ViewGroup parent;
    public ViewGroup getParent() { return parent; }
    public View getRootView() { return parent == null ? this : parent.getRootView(); }
    public int getWidth() { return width; }
    public int getHeight() { return bottom - top; }
    public int getMeasuredHeight() { return getHeight(); }
    public int getLeft() { return 0; }
    public int getRight() { return width; }
    public int getTop() { return top; }
    public int getBottom() { return bottom; }
    public boolean canScrollVertically(int dir) { return dir > 0 || up; }
    public int getVisibility() { return VISIBLE; }
    public boolean isShown() { return attached; }
    public boolean isAttachedToWindow() { return attached; }
    public float getTranslationY() { return dy; }
    public void setTranslationY(float y) { dy = y; }
    public void measure(int w, int h) {}
    public void layout(int l, int t, int r, int b) { top = t; bottom = b; width = r - l; }
}
JAVA
cat > "$tmp/android/view/ViewGroup.java" <<'JAVA'
package android.view;
public class ViewGroup extends View {
    final View[] children;
    public ViewGroup(View... children) {
        this.children = children;
        for (View v : children) v.parent = this;
    }
    @Override public void layout(int l, int t, int r, int b) {
        super.layout(l, t, r, b);
        if (children.length == 1) children[0].layout(0, 0, r - l, b - t);
    }
    public int getChildCount() { return children.length; }
    public View getChildAt(int i) { return children[i]; }
}
JAVA
cat > "$tmp/android/os/SystemClock.java" <<'JAVA'
package android.os;
public class SystemClock {
    public static long now = 1000;
    public static long uptimeMillis() { return now; }
}
JAVA
cat > "$tmp/android/os/Message.java" <<'JAVA'
package android.os;
public class Message {
    public Message next;
    public int arg1;
    public boolean async, barrier, recycled;
    public long when;
    public long getWhen() { return when; }
    public Message getTarget() { return barrier ? null : this; }
    public boolean isAsynchronous() { return async; }
    public void dispatchMessage(Message msg) {
        assert next == null;
        SystemClock.now += 4;
    }
    private void recycleUnchecked() { assert !recycled; recycled = true; }
}
JAVA
cat > "$tmp/android/os/MessageQueue.java" <<'JAVA'
package android.os;
public class MessageQueue {
    private long mPtr = 1;
    public Message mMessages;
    private void nativePollOnce(long ptr, int timeout) { assert timeout == 0; }
    public void removeSyncBarrier(int token) {
        assert Thread.holdsLock(this) && mMessages.barrier;
        mMessages = mMessages.next;
    }
}
JAVA
cat > "$tmp/LauncherTest.java" <<'JAVA'
package org.bb10.aosp7;
import android.view.*;
import android.os.*;

public class LauncherTest {
    static void swipe(LiteFeedBar bar, ViewGroup feed, View list, int dx, int dy) {
        bar.down(feed, list, 100, 400);
        bar.beforeDraw(feed.getRootView());
        bar.up(100 + dx, 400 + dy);
        bar.beforeDraw(feed.getRootView());
    }
    static void testSwipe(int dpi, int width, int top, int bottom) {
        LiteFeedBar bar = new LiteFeedBar(dpi);
        View header = new View(), list = new View(), footer = new View();
        ViewGroup feed = new ViewGroup(list), root = new ViewGroup(header, feed, footer);
        root.layout(0, 0, width, width);
        header.layout(0, 0, width, top);
        feed.layout(0, top, width, bottom);
        list.layout(0, 0, width, bottom - top);
        footer.layout(0, bottom, width, width);
        swipe(bar, feed, list, 0, -200);
        assert feed.getTop() == top; // No actual scrolling
        list.up = true;
        swipe(bar, feed, list, 0, -10);
        swipe(bar, feed, list, 300, -120);
        assert feed.getTop() == top;
        swipe(bar, feed, list, 0, -200);
        assert feed.getTop() == 0 && feed.getHeight() == bottom && list.getHeight() == bottom;
        assert header.getTranslationY() == -top && footer.getTranslationY() == 0;
        feed.layout(0, top, width, bottom);
        bar.beforeDraw(root);
        assert feed.getTop() == 0;
        swipe(bar, feed, list, 0, 200);
        assert feed.getTop() == top && header.getTranslationY() == 0;
        swipe(bar, feed, list, 0, -200);
        list.up = false;
        bar.beforeDraw(root);
        assert feed.getTop() == top;
        list.up = true;
        swipe(bar, feed, list, 0, -200);
        feed.attached = false;
        bar.beforeDraw(root);
        assert header.getTranslationY() == 0;
        feed.attached = true;
        feed.layout(0, top / 2, width, bottom);
        swipe(bar, feed, list, 0, -200);
        assert feed.getTop() == top / 2; // Single-row tab
    }
    public static void main(String[] args) throws Exception {
        PassportGestures g = new PassportGestures();
        g.down(1400, 300, 1440);
        assert g.reserveMove(1300, 305);
        assert g.release(1120, 310) == -1;
        g.down(100, 300, 1440);
        assert g.reserveMove(190, 301);
        assert g.release(350, 310) == 1;
        g.down(10, 300, 1440);
        assert g.reserveMove(130, 309);
        assert g.release(110, 311) == PassportGestures.CANCEL;
        g.down(12, 400, 1440);
        assert !g.reserveMove(15, 401) && g.release(15, 401) == 0;
        g.down(13, 400, 1440);
        assert !g.reserveMove(30, 200) && g.release(320, 390) == 0;
        g.down(720, 400, 1440);
        assert !g.reserveMove(350, 400) && g.release(260, 400) == 0;
        g.padDown(20, 1580, 120);
        assert g.padMove(20, 1570, false) == 0;
        assert g.padMove(20, 1550, false) == 90;
        assert g.padMove(20, 1554, true) == -12;
        assert g.padMove(20, 1480, false) == 0;
        g.keyPressed(300);
        g.padDown(20, 1550, 320);
        assert g.padMove(20, 1480, true) == 0;
        g.padDown(20, 1550, 500);
        assert g.padMove(300, 1480, true) == 0;
        assert HeapPressure.level(0, 0) == 0;
        assert HeapPressure.level(55, 100) == 0;
        assert HeapPressure.level(56, 100) == 1;
        assert HeapPressure.level(68, 100) == 2;
        assert HeapPressure.level(207, 208) == 3;
        testSwipe(453, 1440, 272, 1368);
        testSwipe(227, 720, 133, 684);
        MessageQueue q = new MessageQueue();
        Message barrier = q.mMessages = new Message();
        barrier.barrier = true;
        barrier.when = SystemClock.now;
        Message sync = barrier.next = new Message();
        Message async = sync.next = new Message();
        async.async = true;
        Message future = async.next = new Message();
        future.when = SystemClock.now + 1000;
        assert !QnxMessagePump.drain(q, 6);
        assert !sync.recycled && async.recycled && sync.next == future;
        SystemClock.now += 501;
        assert !QnxMessagePump.drain(q, 6);
        assert sync.recycled && q.mMessages == future && !future.recycled;
        SystemClock.now += 1000;
        Message second = future.next = new Message();
        Message third = second.next = new Message();
        assert QnxMessagePump.drain(q, 6);
        assert future.recycled && second.recycled && q.mMessages == third;
        assert !QnxMessagePump.drain(q, 6) && third.recycled && q.mMessages == null;
        System.out.println("Feed layout, input, memory and nonblocking queue tests passed");
    }
}
JAVA
javac --release 8 -d "$tmp" "$tmp"/android/*/*.java "$tmp/LauncherTest.java" \
    rooted/aosp7/launcher/{LiteFeedBar,QnxMessagePump,PassportGestures,HeapPressure}.java
java -ea -cp "$tmp" org.bb10.aosp7.LauncherTest
