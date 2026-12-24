package org.bb10.aosp7;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.graphics.Color;
import android.view.*;
import android.widget.*;
import java.util.*;

final class HostPermissionPanel {
    private static final int DARK = 0xff202124;
    private static final Set<String> SENSITIVE = new HashSet<>(Arrays.asList(
            "android.permission.CAMERA",
            "android.permission.RECORD_AUDIO",
            "android.permission.ACCESS_FINE_LOCATION",
            "android.permission.ACCESS_COARSE_LOCATION",
            "android.permission.READ_CONTACTS",
            "android.permission.WRITE_CONTACTS",
            "android.permission.READ_PHONE_STATE",
            "android.permission.CALL_PHONE",
            "android.permission.READ_SMS",
            "android.permission.SEND_SMS"));
    static int check(Context ctx, String permission) {
        SharedPreferences prefs = ctx.getSharedPreferences("bb10_permissions", 0);
        if (prefs.contains(permission)) {
            return prefs.getBoolean(permission, true) ? 0 : -1;
        }
        if ("restricted".equals(System.getenv("AOSP7_PERMISSIONS")) && SENSITIVE.contains(permission)) {
            return -1;
        }
        return 0;
    }
    static void install(Activity activity, PackageInfo info) {
        ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
        if ("com.google.android.gms".equals(info.packageName) &&
                activity.getClass().getName().equals("org.microg.gms.ui.MainSettingsActivity")) {
            Button account = new Button(activity);
            account.setText("Google Account");
            account.setTextColor(Color.WHITE);
            account.setBackgroundColor(DARK);
            decor.addView(account, new FrameLayout.LayoutParams(260, 72, Gravity.BOTTOM | Gravity.LEFT));
            account.setOnClickListener(v -> {
                System.out.println("MICROG_ACCOUNT_BUTTON");
                try {
                    activity.getBaseContext().startActivity(new android.content.Intent()
                            .setClassName("com.google.android.gms", "org.microg.gms.auth.login.LoginActivity"));
                } catch (RuntimeException error) {
                    System.err.println("MICROG_ACCOUNT_START_ERROR " + error.getClass().getName());
                    signInUnavailable(activity);
                }
            });
        }
    }
    static void show(Activity activity, PackageInfo info, Runnable closed) {
        ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
        LinearLayout panel = new LinearLayout(activity);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setBackgroundColor(DARK);
        panel.setClickable(true);
        TextView title = new TextView(activity);
        title.setText("Android permissions");
        title.setTextSize(24);
        title.setTextColor(Color.WHITE);
        title.setPadding(24, 22, 24, 22);
        panel.addView(title);
        ScrollView scroll = new ScrollView(activity);
        panel.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));
        LinearLayout rows = new LinearLayout(activity);
        rows.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(rows);
        SharedPreferences prefs = activity.getSharedPreferences("bb10_permissions", 0);
        List<CheckBox> boxes = new ArrayList<>();
        List<String> names = new ArrayList<>();
        if (info.requestedPermissions != null) for (String permission : info.requestedPermissions) {
            if (!permission.startsWith("android.permission.")) continue;
            CheckBox box = new CheckBox(activity);
            box.setText(permission.substring("android.permission.".length()));
            box.setTextColor(Color.WHITE);
            box.setChecked(prefs.getBoolean(permission, true));
            rows.addView(box);
            boxes.add(box);
            names.add(permission);
        }
        LinearLayout actions = new LinearLayout(activity);
        panel.addView(actions);
        Button all = new Button(activity);
        all.setText("Grant all");
        actions.addView(all);
        all.setOnClickListener(v -> { for (CheckBox box : boxes) box.setChecked(true); });
        Button save = new Button(activity);
        save.setText("Save");
        actions.addView(save);
        save.setOnClickListener(v -> {
            SharedPreferences.Editor edit = prefs.edit();
            for (int i = 0; i < names.size(); i++) edit.putBoolean(names.get(i), boxes.get(i).isChecked());
            edit.apply();
            decor.removeView(panel);
            if (closed != null) closed.run();
        });
        decor.addView(panel, new FrameLayout.LayoutParams(-1, -1));
    }
    static void signInUnavailable(Activity activity) {
        ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
        LinearLayout panel = new LinearLayout(activity);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setGravity(Gravity.CENTER);
        panel.setBackgroundColor(DARK);
        panel.setClickable(true);
        TextView message = new TextView(activity);
        message.setText("Google sign-in needs a compatible WebView. No account was added.");
        message.setTextSize(19);
        message.setTextColor(Color.WHITE);
        message.setGravity(Gravity.CENTER);
        message.setPadding(36, 24, 36, 24);
        panel.addView(message);
        Button back = new Button(activity);
        back.setText("Back to microG");
        back.setOnClickListener(v -> decor.removeView(panel));
        panel.addView(back);
        decor.addView(panel, new FrameLayout.LayoutParams(-1, -1));
    }
    static void confirm(Activity activity, String name, Runnable yes, Runnable no) {
        ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
        LinearLayout panel = new LinearLayout(activity);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setBackgroundColor(DARK);
        panel.setClickable(true);
        panel.setGravity(Gravity.CENTER);
        TextView title = new TextView(activity);
        title.setText("Install " + name + "?");
        title.setTextColor(Color.WHITE);
        title.setTextSize(22);
        panel.addView(title);
        for (boolean accept : new boolean[]{false, true}) {
            Button b = new Button(activity);
            b.setText(accept ? "Install" : "Cancel");
            panel.addView(b);
            b.setOnClickListener(v -> { decor.removeView(panel); (accept ? yes : no).run(); });
        }
        decor.addView(panel, new FrameLayout.LayoutParams(-1, -1));
    }
}
