package org.bb10.aosp7;

import android.content.Context;
import android.content.Intent;
import android.content.IntentSender;
import android.content.pm.*;
import android.content.pm.PackageInstaller.SessionInfo;
import android.content.pm.PackageInstaller.SessionParams;
import android.graphics.Bitmap;
import android.os.*;
import android.system.ErrnoException;
import android.system.Os;
import android.util.ExceptionUtils;
import java.io.*;
import java.util.*;
import java.util.concurrent.CopyOnWriteArrayList;
import static android.system.OsConstants.*;

/** Local API 25 installer. FileBridge supplies the framed socket expected by Session.openWrite. */
final class HostPackageInstaller extends IPackageInstaller.Stub {
    private final Context context;
    private final Handler main;
    private final List<IPackageInstallerCallback> callbacks = new CopyOnWriteArrayList<>();
    private final Map<Integer, Session> sessions = new HashMap<>();
    private int nextId = (int)(System.currentTimeMillis() & 0x3fffffff);
    interface Confirmation { void ask(String name, Runnable yes, Runnable no); }
    Confirmation confirmation;

    HostPackageInstaller(Context context) {
        this.context = context;
        main = new Handler(context.getMainLooper());
    }
    public void registerCallback(IPackageInstallerCallback cb, int user) {
        if (cb != null) callbacks.add(cb);
        System.out.println("INSTALL_CALLBACK registered");
    }
    public void unregisterCallback(IPackageInstallerCallback cb) { callbacks.remove(cb); }
    private interface Event { void post(IPackageInstallerCallback cb) throws RemoteException; }
    private void notifyListeners(Event event) {
        for (IPackageInstallerCallback cb : callbacks) {
            try { event.post(cb); }
            catch (RemoteException | RuntimeException e) { callbacks.remove(cb); }
        }
    }

    public void uninstall(String pkg, String caller, int flags, IntentSender result, int user) {
        throw new UnsupportedOperationException("Remove apps from BB10 Android 7");
    }
    public void setPermissionsResult(int id, boolean accepted) { throw new SecurityException(); }
    public ParceledListSlice<SessionInfo> getMySessions(String owner, int user) { return getAllSessions(user); }
    public synchronized ParceledListSlice<SessionInfo> getAllSessions(int user) {
        List<SessionInfo> list = new ArrayList<>();
        for (Session s : sessions.values()) list.add(s.info);
        return new ParceledListSlice<>(list);
    }
    public synchronized int createSession(SessionParams p, String owner, int user) {
        if (!"com.aurora.store".equals(context.getPackageName())) throw new SecurityException();
        if (p.mode != SessionParams.MODE_FULL_INSTALL || sessions.size() >= 8)
            throw ExceptionUtils.wrap(new IOException("Only full installs are supported"));
        int id = ++nextId;
        File dir = new File(context.getCacheDir(), "install-" + id);
        if (!dir.mkdir()) throw ExceptionUtils.wrap(new IOException("Cannot create APK staging directory"));
        sessions.put(id, new Session(id, dir, p));
        notifyListeners(c -> c.onSessionCreated(id));
        return id;
    }
    public synchronized SessionInfo getSessionInfo(int id) {
        Session s = sessions.get(id);
        return s == null ? null : s.info;
    }
    private synchronized Session session(int id) {
        Session s = sessions.get(id);
        if (s == null) throw new IllegalArgumentException("Unknown install session");
        return s;
    }
    public IPackageInstallerSession openSession(int id) {
        Session s = session(id);
        s.active(true);
        return s;
    }
    public void abandonSession(int id) { session(id).abandon(); }
    public void updateSessionAppLabel(int id, String label) {
        session(id).info.appLabel = label;
        notifyListeners(c -> c.onSessionBadgingChanged(id));
    }
    public void updateSessionAppIcon(int id, Bitmap icon) {
        session(id).info.appIcon = icon;
        notifyListeners(c -> c.onSessionBadgingChanged(id));
    }

    private final class Session extends IPackageInstallerSession.Stub {
        final SessionInfo info = new SessionInfo();
        final File dir;
        final int id;
        final Map<String, File> files = new LinkedHashMap<>();
        final Map<String, FileBridge> bridges = new HashMap<>();
        final Map<String, Long> lengths = new HashMap<>();
        private IntentSender receiver;
        private boolean finished;

        Session(int id, File dir, SessionParams p) {
            this.id = info.sessionId = id;
            this.dir = dir;
            info.installerPackageName = context.getPackageName();
            info.mode = p.mode;
            info.appPackageName = p.appPackageName;
            info.appLabel = p.appLabel;
            info.appIcon = p.appIcon;
            info.sizeBytes = p.sizeBytes;
        }
        private void writable() {
            if (info.sealed || finished) throw new IllegalStateException("Session closed");
        }
        synchronized void active(boolean active) {
            if (finished || info.active == active) return;
            info.active = active;
            notifyListeners(c -> c.onSessionActiveChanged(id, active));
        }
        public synchronized void setClientProgress(float value) {
            info.progress = Math.min(1f, Math.max(0f, value));
            notifyListeners(c -> c.onSessionProgressChanged(id, info.progress));
        }
        public synchronized void addClientProgress(float value) { setClientProgress(info.progress + value); }
        public synchronized String[] getNames() { return files.keySet().toArray(new String[0]); }
        public synchronized ParcelFileDescriptor openWrite(String name, long offset, long length) {
            writable();
            if (name == null || name.isEmpty() || offset < 0 || length < -1)
                throw new IllegalArgumentException("Invalid APK stream");
            FileBridge old = bridges.get(name);
            if (old != null && !old.isClosed()) throw new IllegalStateException("Stream already open");
            File file = files.get(name);
            if (file == null) file = new File(dir, files.size() + ".apk");
            if (offset > file.length()) throw new IllegalArgumentException("Invalid resume offset");
            FileBridge bridge = new FileBridge();
            try {
                FileDescriptor fd = Os.open(file.getPath(), O_WRONLY | O_CREAT | O_NOFOLLOW |
                        (offset == 0 ? O_TRUNC : 0), 0600);
                bridge.setTargetFile(fd);
                if (offset > 0) Os.lseek(fd, offset, SEEK_SET);
                ParcelFileDescriptor client = ParcelFileDescriptor.dup(bridge.getClientSocket());
                files.put(name, file);
                lengths.put(name, length);
                bridges.put(name, bridge);
                bridge.start();
                return client;
            } catch (ErrnoException | IOException e) {
                bridge.forceClose();
                throw ExceptionUtils.wrap(new IOException(e));
            }
        }
        public synchronized ParcelFileDescriptor openRead(String name) {
            writable();
            File file = files.get(name);
            if (file == null) throw ExceptionUtils.wrap(new FileNotFoundException());
            try { return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY); }
            catch (IOException e) { throw ExceptionUtils.wrap(e); }
        }
        public void removeSplit(String split) { throw new UnsupportedOperationException(); }
        public void close() { active(false); }
        public synchronized void abandon() {
            writable();
            finish(PackageInstaller.STATUS_FAILURE_ABORTED, "Cancelled");
        }
        public synchronized void commit(IntentSender sender) {
            writable();
            for (FileBridge b : bridges.values())
                if (!b.isClosed()) throw new SecurityException("APK stream still open");
            receiver = sender;
            info.sealed = true;
            new Thread(this::prepare, "APK validation").start();
        }
        private void prepare() {
            try {
                for (String key : files.keySet()) {
                    long length = lengths.get(key);
                    if (length >= 0 && files.get(key).length() != length)
                        throw new IOException("Incomplete APK");
                }
                HostPackages.Install install = HostPackages.validate(context, dir, info.appPackageName);
                info.appPackageName = install.pkg.packageName;
                main.post(() -> {
                    Runnable cancel = () -> finish(PackageInstaller.STATUS_FAILURE_ABORTED, "Cancelled");
                    if (confirmation == null) { cancel.run(); return; }
                    confirmation.ask(info.appPackageName, () -> new Thread(() -> {
                        try {
                            install.publish();
                            setClientProgress(1f);
                            finish(PackageInstaller.STATUS_SUCCESS, "Installed");
                        } catch (Exception e) { fail(e); }
                    }, "APK publish").start(), cancel);
                });
            } catch (Exception e) { fail(e); }
        }
        private void fail(Exception e) {
            System.err.println("INSTALL_ERROR " + e);
            finish(PackageInstaller.STATUS_FAILURE, e.getMessage());
        }
        private synchronized void finish(int status, String message) {
            if (finished) return;
            finished = true;
            synchronized (HostPackageInstaller.this) { sessions.remove(id); }
            for (FileBridge b : bridges.values()) if (!b.isClosed()) b.forceClose();
            for (File f : files.values()) f.delete();
            dir.delete();
            System.out.println("INSTALL_FINISHED id=" + id + " status=" + status);
            notifyListeners(c -> c.onSessionFinished(id, status == PackageInstaller.STATUS_SUCCESS));
            if (receiver == null) return;
            Intent result = new Intent().putExtra(PackageInstaller.EXTRA_STATUS, status)
                    .putExtra(PackageInstaller.EXTRA_SESSION_ID, id)
                    .putExtra(PackageInstaller.EXTRA_PACKAGE_NAME, info.appPackageName)
                    .putExtra(PackageInstaller.EXTRA_STATUS_MESSAGE, message);
            try { receiver.sendIntent(context, 0, result, null, null); }
            catch (IntentSender.SendIntentException e) { System.err.println("INSTALL_RESULT " + e); }
        }
    }
}
