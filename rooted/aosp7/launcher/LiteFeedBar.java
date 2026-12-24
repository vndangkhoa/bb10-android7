package org.bb10.aosp7;

import android.view.View;
import android.view.ViewGroup;
import java.util.ArrayList;

/** Expands Lite's Home list into the two header rows after a vertical swipe. */
final class LiteFeedBar {
    private final int minSwipe;
    private final int headerHeight;
    private ViewGroup feed;
    private View list;
    private int normalTop;
    private int startX, startY;
    private boolean tracking, hidden;
    private int layoutLogs;
    private final ArrayList<View> headers = new ArrayList<>();

    LiteFeedBar(int dpi) {
        minSwipe = Math.round(32 * dpi / 160f);
        // Lite 539 Home has two 48dp rows. Single-row tabs (e.g. Reels) don't qualify.
        headerHeight = Math.round(96 * dpi / 160f);
    }

    // Use the actual touch target, so a modal, Story or other overlapping
    // screen cannot cause a swipe to resize the feed underneath it.
    void down(ViewGroup wrapper, View child, int x, int y) {
        tracking = false;
        if (wrapper == null || child == null || !(wrapper.getParent() instanceof ViewGroup)) return;
        if (wrapper != feed || child != list) {
            ViewGroup parent = (ViewGroup) wrapper.getParent();
            if (Math.abs(wrapper.getTop() - headerHeight) > headerHeight / 8
                    || wrapper.getWidth() != parent.getWidth()
                    || parent.getWidth() != parent.getRootView().getWidth()
                    || wrapper.getHeight() < parent.getRootView().getHeight() / 2
                    || child.getWidth() != wrapper.getWidth()
                    || (!child.canScrollVertically(1) && !child.canScrollVertically(-1))) return;
            restore();
            feed = wrapper;
            list = child;
            normalTop = wrapper.getTop();
        }
        startX = x;
        startY = y;
        tracking = true;
    }

    void up(int x, int y) {
        if (!tracking) return;
        tracking = false;
        int dy = startY - y;
        if (Math.abs(dy) < minSwipe || Math.abs(dy) <= Math.abs(x - startX)) return;
        // Resolve after ACTION_UP so the offset never changes under a finger.
        if (dy < 0) {
            restore();
        } else if (!hidden && valid() && list.canScrollVertically(-1)) {
            hidden = true;
        }
    }

    private boolean valid() {
        return feed.isAttachedToWindow() && feed.isShown() && list.getParent() == feed
                && list.isShown() && feed.getParent() instanceof ViewGroup
                && (feed.getTop() == normalTop || feed.getTop() == 0);
    }

    // Lite can reapply its original bounds as images load. Only remeasure
    // when those bounds change, and preserve any bottom inset.
    void beforeDraw(View decor) {
        if (feed == null) return;
        if (feed.getRootView() != decor || !valid() || (!tracking && !hidden)
                || (hidden && !list.canScrollVertically(-1))) {
            restore();
            return;
        }
        if (!hidden) return;
        if (feed.getTop() == 0 && feed.getHeight() == feed.getMeasuredHeight()) return;
        ViewGroup parent = (ViewGroup) feed.getParent();
        // Lite replaces individual header views while a hidden feed loads.
        // Don't retain detached views or their bitmaps until the next swipe.
        for (int i = headers.size() - 1; i >= 0; i--) {
            View old = headers.get(i);
            if (old.getParent() != parent || old.getBottom() > normalTop) {
                if (old.getTranslationY() == -normalTop) old.setTranslationY(0);
                headers.remove(i);
            }
        }
        for (int i = 0; i < parent.getChildCount(); i++) {
            View v = parent.getChildAt(i);
            if (v != feed && v.getVisibility() == View.VISIBLE && v.getTop() >= 0
                    && v.getBottom() <= normalTop && v.getTranslationY() == 0) {
                v.setTranslationY(-normalTop);
                if (!headers.contains(v)) headers.add(v);
            }
        }
        resize(0);
    }

    private void resize(int top) {
        int bottom = feed.getBottom();
        int width = feed.getWidth();
        feed.measure(View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(bottom - top, View.MeasureSpec.EXACTLY));
        feed.layout(feed.getLeft(), top, feed.getRight(), bottom);
        if (layoutLogs++ < 12) {
            System.out.println("FEED_BAR top=" + feed.getTop() + " bottom=" + bottom
                    + " listHeight=" + list.getHeight() + " headers=" + headers.size());
        }
    }

    private void restore() {
        for (View header : headers) {
            if (header.getTranslationY() == -normalTop) header.setTranslationY(0);
        }
        headers.clear();
        if (hidden && feed.getTop() == 0 && feed.getBottom() > normalTop
                && feed.isAttachedToWindow() && list.getParent() == feed) {
            resize(normalTop);
        }
        tracking = hidden = false;
        feed = null;
        list = null;
    }
}
