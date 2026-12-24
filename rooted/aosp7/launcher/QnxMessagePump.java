package org.bb10.aosp7;

import android.os.Message;
import android.os.MessageQueue;
import android.os.SystemClock;
import java.lang.reflect.Field;
import java.lang.reflect.Method;

/** Poll Android 7's queue without blocking the QNX input and render loop. */
final class QnxMessagePump {
    private static final Field HEAD, NEXT, PTR;
    private static final Method POLL, RECYCLE;
    static {
        try {
            HEAD = MessageQueue.class.getDeclaredField("mMessages");
            NEXT = Message.class.getDeclaredField("next");
            PTR = MessageQueue.class.getDeclaredField("mPtr");
            POLL = MessageQueue.class.getDeclaredMethod("nativePollOnce", long.class, int.class);
            RECYCLE = Message.class.getDeclaredMethod("recycleUnchecked");
            HEAD.setAccessible(true);
            NEXT.setAccessible(true);
            PTR.setAccessible(true);
            POLL.setAccessible(true);
            RECYCLE.setAccessible(true);
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    // Peek and unlink under the same lock. Calling MessageQueue.next() after
    // releasing it can sleep indefinitely if a worker cancels the last message.
    private static Message takeDue(MessageQueue q) throws IllegalAccessException {
        synchronized (q) {
            long now = SystemClock.uptimeMillis();
            for (;;) {
                Message head = (Message) HEAD.get(q);
                if (head == null || head.getWhen() > now) return null;
                Message prev = null;
                Message msg = head;
                if (head.getTarget() == null) {
                    // Only asynchronous messages may pass a sync barrier.
                    do {
                        prev = msg;
                        msg = (Message) NEXT.get(msg);
                    } while (msg != null && !msg.isAsynchronous());
                    if (msg == null || msg.getWhen() > now) {
                        // Keep the existing recovery for stale headless traversal barriers.
                        if (now - head.getWhen() <= 500) return null;
                        q.removeSyncBarrier(head.arg1);
                        continue;
                    }
                }
                // enqueueMessage already marked this message in use.
                if (prev == null) HEAD.set(q, NEXT.get(msg));
                else NEXT.set(prev, NEXT.get(msg));
                NEXT.set(msg, null);
                return msg;
            }
        }
    }

    // True means we yielded to input and should skip the idle wait this turn.
    static boolean drain(MessageQueue q, int budgetMs) throws ReflectiveOperationException {
        long ptr = PTR.getLong(q);
        if (ptr == 0) return false;
        long start = SystemClock.uptimeMillis();
        POLL.invoke(q, ptr, 0);
        for (int count = 0; count < 64; count++) {
            Message msg = takeDue(q);
            if (msg == null) return false;
            try {
                msg.getTarget().dispatchMessage(msg);
            } finally {
                RECYCLE.invoke(msg);
            }
            if (budgetMs > 0 && SystemClock.uptimeMillis() - start >= budgetMs) return true;
        }
        return true;
    }
}
