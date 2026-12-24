package org.bb10.aosp7;

import android.app.*;
import android.content.*;
import android.content.pm.*;
import android.os.*;
import java.lang.reflect.Method;

final class HostInstrumentation extends Instrumentation {
    private final Aosp7HostContext host;
    private final PackageInfo info;
    HostInstrumentation(Aosp7HostContext host, PackageInfo info) {
        this.host = host;
        this.info = info;
    }
    @Override public ActivityResult execStartActivity(Context who, IBinder thread, IBinder token,
            Activity target, Intent intent, int code, Bundle options) {
        if (handleAccountChooser(who, intent, null, code)) return null;
        if (handle(who, intent, "@android:requestPermissions:", code)) return null;
        host.startActivity(intent);
        return null;
    }
    @Override public ActivityResult execStartActivity(Context who, IBinder thread, IBinder token,
            String target, Intent intent, int code, Bundle options) {
        if (handleAccountChooser(who, intent, target, code)) return null;
        if (handle(who, intent, target, code)) return null;
        host.startActivity(intent);
        return null;
    }
    private boolean handleAccountChooser(Context who, Intent intent, String target, int code) {
        if (!(who instanceof Activity) || intent == null || intent.getComponent() == null) return false;
        ComponentName component = intent.getComponent();
        if (!"android".equals(component.getPackageName()) ||
                !component.getClassName().contains("AccountActivity")) return false;
        Activity activity = (Activity) who;
        android.view.ViewGroup decor = (android.view.ViewGroup) activity.getWindow().getDecorView();
        android.widget.LinearLayout panel = new android.widget.LinearLayout(activity);
        panel.setOrientation(android.widget.LinearLayout.VERTICAL);
        panel.setGravity(android.view.Gravity.CENTER);
        panel.setBackgroundColor(0xff202124);
        panel.setClickable(true);
        android.widget.TextView label = new android.widget.TextView(activity);
        label.setText("No Google account service is available on this device.");
        label.setTextColor(0xffffffff);
        label.setTextSize(20);
        label.setPadding(24, 24, 24, 24);
        panel.addView(label);
        android.widget.Button back = new android.widget.Button(activity);
        back.setText("Back");
        panel.addView(back);
        back.setOnClickListener(v -> {
            decor.removeView(panel);
            try {
                Method dispatch = Activity.class.getDeclaredMethod("dispatchActivityResult",
                        String.class, int.class, int.class, Intent.class);
                dispatch.setAccessible(true);
                dispatch.invoke(activity, target, code, Activity.RESULT_CANCELED, null);
            } catch (Exception e) { System.err.println("ACCOUNT_RESULT " + e); }
        });
        decor.addView(panel, new android.widget.FrameLayout.LayoutParams(-1, -1));
        System.out.println("ACCOUNT_CHOOSER unavailable");
        return true;
    }
    private boolean handle(Context who, Intent intent, String target, int code) {
        if (!(who instanceof Activity) || intent == null ||
                !PackageManager.ACTION_REQUEST_PERMISSIONS.equals(intent.getAction())) return false;
        Activity activity = (Activity) who;
        String[] requested = intent.getStringArrayExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_NAMES);
        if (requested == null) requested = new String[0];
        final String[] names = requested;
        PackageInfo subset = new PackageInfo();
        subset.requestedPermissions = names;
        HostPermissionPanel.show(activity, subset, () -> {
            int[] results = new int[names.length];
            for (int i = 0; i < names.length; i++) results[i] = HostPermissionPanel.check(host, names[i]);
            Intent data = new Intent().putExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_NAMES, names)
                    .putExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_RESULTS, results);
            try {
                Method dispatch = Activity.class.getDeclaredMethod("dispatchActivityResult",
                        String.class, int.class, int.class, Intent.class);
                dispatch.setAccessible(true);
                dispatch.invoke(activity, target, code, Activity.RESULT_OK, data);
            } catch (Exception e) { System.err.println("PERMISSION_RESULT " + e); }
        });
        return true;
    }
}
