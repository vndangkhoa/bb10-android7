package org.bb10.aosp7;

import android.content.ClipData;
import android.content.ClipDescription;
import android.content.IClipboard;
import android.content.IOnPrimaryClipChangedListener;
import android.os.RemoteException;
import java.util.concurrent.CopyOnWriteArrayList;

/** Local to the single guest app. Never reads or exports the BB10 clipboard. */
final class HostClipboard extends IClipboard.Stub {
    private volatile ClipData content;
    private final CopyOnWriteArrayList<IOnPrimaryClipChangedListener> listeners =
            new CopyOnWriteArrayList<>();

    @Override public void setPrimaryClip(ClipData clip, String pkg) {
        content = clip;
        for (IOnPrimaryClipChangedListener listener : listeners) {
            try { listener.dispatchPrimaryClipChanged(); }
            catch (RemoteException stale) { listeners.remove(listener); }
        }
    }
    @Override public ClipData getPrimaryClip(String pkg) { return content; }
    @Override public ClipDescription getPrimaryClipDescription(String pkg) {
        ClipData clip = content;
        return clip == null ? null : clip.getDescription();
    }
    @Override public boolean hasPrimaryClip(String pkg) { return content != null; }
    @Override public boolean hasClipboardText(String pkg) {
        ClipData clip = content;
        return clip != null && clip.getItemCount() > 0 &&
                !android.text.TextUtils.isEmpty(clip.getItemAt(0).getText());
    }
    @Override public void addPrimaryClipChangedListener(IOnPrimaryClipChangedListener listener, String pkg) {
        if (listener != null) listeners.addIfAbsent(listener);
    }
    @Override public void removePrimaryClipChangedListener(IOnPrimaryClipChangedListener listener) {
        listeners.remove(listener);
    }
}
