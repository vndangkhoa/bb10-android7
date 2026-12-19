# Rooted BB10 Android 7.1.2 / 8.1+ Runtime Bring-Up Kit

Non-destructive `newdroid`-style tooling and QNX ARMv7 cross-compile foundation for **rooted BlackBerry 10** devices (Passport `SQW100-1`, Classic, Z30).

## Verified Architecture on Rooted Passport (`10.3.3.3216`, AutoRoot v4)

- Stock Android lives at `/apps/sys.android.gYABgKAOw1czN6neiAT72SGO.ns/native/system` (`ro`, never modified on disk).
- Staging lives on `qnx6` under `/var/bb10-android7-root/system` (`clone-stock`, `arm`, `disarm`).
- `bb10-pathmgr-link` uses QNX kernel `pathmgr_symlink()` to overlay `/apps/sys.android.*/native/system -> /var/bb10-android7-root/system` in memory, so BlackBerry's official `launch-android.sh` (`android_launcher`) boots the staged runtime cleanly with all native UIDs (`800`, `810`, `817`, `899`), `/dev/binder` (protocol v7), and `/dev/screen` GPU intact.
- Unsigned binaries and `.so` libraries on `qnx6` are registered via `/proc/boot/pathtrust`.
- `qnx-armv7-clang++.sh` compiles C++14 with host Clang 21 (`-fno-sized-deallocation`) against QNX GCC 4.8.3 headers and links via BBNDK `ntoarmv7-g++-4.8.3` against `/lib/libstdc++.so.6.0.19`.

## Build & Verify on Linux Host

```sh
./rooted/toolchain/verify-toolchain.sh
./rooted/scripts/build-rooted-bundle.sh
./rooted/tests/test_rooted_kit.sh
```

Output bundle: `dist/bb10-android7-root-armv7.tar.gz` (plus `dist/rooted/bb10-binder-probe-armv7` and `dist/rooted/bb10-pathmgr-link-armv7`).

## Live Usage on Rooted BB10 (`uid=0`)

```sh
sh /var/bb10-android7-root/bin/bb10-android-switch.sh clone-stock --mark-overlay
sh /var/bb10-android7-root/bin/bb10-android-switch.sh arm
sh /var/bb10-android7-root/bin/bb10-android-switch.sh status
sh /var/bb10-android7-root/bin/bb10-android-switch.sh disarm
```
