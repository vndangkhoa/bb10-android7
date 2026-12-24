package org.bb10.aosp7;

final class HeapPressure {
    static int level(long used, long max) {
        if (max <= 0) return 0;
        long percent = used * 100 / max;
        if (percent >= 80) return 3;
        if (percent >= 68) return 2;
        if (percent >= 56) return 1;
        return 0;
    }
}
