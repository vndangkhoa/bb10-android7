package org.bb10.aosp7;

/** Pure gesture state. Positive navigation means Forward, negative means Back. */
final class PassportGestures {
    static final int CANCEL = 2;
    private boolean reserved;
    private int startX, startY, direction, distance;
    private int padX, padY, padLastY;
    private boolean padActive, padMoving;
    private long ignorePadUntil;

    void down(int x, int y, int width) {
        reserved = false;
        startX = x;
        startY = y;
        direction = x >= width * 9 / 10 ? -1 : x < width / 10 ? 1 : 0;
        distance = width / 6;
    }

    boolean reserveMove(int x, int y) {
        if (reserved) return true;
        if (direction == 0) return false;
        int dx = (x - startX) * direction;
        int dy = Math.abs(y - startY);
        if (dx < -distance / 8 || (dy > distance / 6 && dy * 2 > dx)) direction = 0;
        if (direction != 0 && dx > distance / 6 && dx > 2 * dy) reserved = true;
        return reserved;
    }

    int release(int x, int y) {
        int dx = (x - startX) * direction;
        int result = dx >= distance && dx > 2 * Math.abs(y - startY) ? direction : 0;
        if (result == 0 && reserved) result = CANCEL;
        direction = 0;
        reserved = false;
        return result;
    }

    void keyPressed(long now) {
        padActive = false;
        ignorePadUntil = now + 140;
    }

    void padDown(int x, int y, long now) {
        padX = x;
        padY = padLastY = y;
        padActive = now >= ignorePadUntil;
        padMoving = false;
    }

    int padMove(int x, int y, boolean release) {
        if (!padActive) return 0;
        if (release) padActive = false;
        int dy = padY - y;
        if (!padMoving && (Math.abs(dy) < 18 || Math.abs(dy) <= Math.abs(x - padX))) return 0;
        padMoving = true;
        int delta = padLastY - y;
        padLastY = y;
        return Math.max(-360, Math.min(360, delta * 3));
    }
}
