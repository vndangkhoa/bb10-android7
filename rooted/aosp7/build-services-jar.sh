#!/usr/bin/env bash
set -euo pipefail

# build-services-jar.sh - Build AOSP 7.1.2 services.jar using host aidl, javac (-source 1.8), and d8.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
FB="$AOSP/frameworks/base"
SRV="$FB/services"
OUT="$REPO_ROOT/build/aosp7-out"
CLS="$OUT/classes"
GEN="$OUT/gen"
FW="$OUT/framework"
EXT_AIDL="$OUT/ext-aidl"

SDK_BT="${HOME}/Android/Sdk/build-tools/36.0.0"
AIDL_BIN="$SDK_BT/aidl"
D8_BIN="$SDK_BT/d8"

for tool in "$AIDL_BIN" "$D8_BIN"; do
    if [ ! -x "$tool" ]; then
        echo "ERROR: Missing Android SDK tool $tool" >&2
        exit 1
    fi
done

for req in "$CLS/core-oj" "$CLS/core-libart" "$CLS/ext-classes.jar" "$CLS/framework" "$SRV/Android.mk"; do
    if [ ! -e "$req" ]; then
        echo "ERROR: Missing $req" >&2
        exit 1
    fi
done

mkdir -p "$GEN/services-aidl" "$GEN/services-logtags" "$GEN/services-deps" "$CLS" "$FW"
JAVAC_FLAGS=(-J-Xmx4g -source 1.8 -target 1.8 -encoding UTF-8 -XDignore.symbol.file -nowarn)

echo "=== [1/4] Generating services EventLogTags + support classes ==="
rm -rf "$GEN/services-logtags"/* "$GEN/services-deps"/*
python3 - "$SRV" "$GEN/services-logtags" "$GEN/services-deps" <<'PY'
import os, re, sys

SRV, LOG_OUT, DEPS_OUT = sys.argv[1:4]

logtags_files = [
    ("core/java/com/android/server/EventLogTags.logtags", "EventLogTags"),
    ("core/java/com/android/server/am/EventLogTags.logtags", "EventLogTags"),
]

type_map = {"1": "int", "2": "long", "3": "String", "4": "Object[]", "5": "float"}

def camel(name):
    return "".join(p[:1].upper() + p[1:] for p in name.split("_") if p)

JAVA_KEYWORDS = {
    "abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class",
    "const", "continue", "default", "do", "double", "else", "enum", "extends", "final",
    "finally", "float", "for", "goto", "if", "implements", "import", "instanceof", "int",
    "interface", "long", "native", "new", "package", "private", "protected", "public",
    "return", "short", "static", "strictfp", "super", "switch", "synchronized", "this",
    "throw", "throws", "transient", "try", "void", "volatile", "while", "true", "false", "null",
}

def java_ident(s):
    s = re.sub(r"[^A-Za-z0-9_]", "_", s.strip())
    if s and s[0].isdigit():
        s = "_" + s
    if not s or s in JAVA_KEYWORDS:
        s = (s or "arg") + "_"
    return s

for rel, cls_name in logtags_files:
    pkg = None
    entries = []
    with open(os.path.join(SRV, rel), "r") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            m = re.match(r"^option\s+java_package\s+([A-Za-z0-9_.]+)\s*;?$", line)
            if m:
                pkg = m.group(1)
                continue
            m = re.match(r"^(\d+)\s+([A-Za-z0-9_]+)\s*(.*)$", line)
            if m:
                tag_id = int(m.group(1))
                tag_name = m.group(2)
                rest = m.group(3).strip()
                params = []
                if rest:
                    for pm in re.finditer(r"\(([^)]+)\)", rest):
                        parts = [x.strip() for x in pm.group(1).split("|")]
                        pname = java_ident(parts[0].lower().replace(" ", "_"))
                        ptype = type_map.get(parts[1] if len(parts) > 1 else "3", "String")
                        base_n = pname
                        k = 2
                        while any(p[1] == pname for p in params):
                            pname = f"{base_n}{k}"
                            k += 1
                        params.append((ptype, pname))
                entries.append((tag_id, tag_name, params))
    out_dir = os.path.join(LOG_OUT, pkg.replace(".", "/"))
    os.makedirs(out_dir, exist_ok=True)
    out_java = os.path.join(out_dir, f"{cls_name}.java")
    with open(out_java, "w") as out:
        out.write(f"package {pkg};\n\n")
        out.write(f"public class {cls_name} {{\n")
        out.write(f"    private {cls_name}() {{}}\n\n")
        for tag_id, tag_name, params in entries:
            const_name = tag_name.upper()
            out.write(f"    public static final int {const_name} = {tag_id};\n")
            sig = ", ".join(f"{t} {n}" for t, n in params)
            args = ", ".join([const_name] + [n for _, n in params])
            out.write(f"    public static void write{camel(tag_name)}({sig}) {{\n")
            if params:
                out.write(f"        android.util.EventLog.writeEvent({args});\n")
            else:
                out.write(f"        android.util.EventLog.writeEvent({const_name});\n")
            out.write("    }\n\n")
        out.write("}\n")
    print(f"Generated {out_java} ({len(entries)} tags)")

def write_file(rel, content):
    p = os.path.join(DEPS_OUT, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(content)

# Minimal telephony-common helper symbols referenced by TelephonyRegistry.java
write_file("com/android/internal/telephony/ServiceStateTracker.java", """package com.android.internal.telephony;
public class ServiceStateTracker {
    public static final int OTASP_UNINITIALIZED = 0;
    public static final int OTASP_UNKNOWN = 1;
    public static final int OTASP_NEEDED = 2;
    public static final int OTASP_NOT_NEEDED = 3;
}
""")

write_file("com/android/internal/telephony/DefaultPhoneNotifier.java", """package com.android.internal.telephony;
import android.telephony.TelephonyManager;
public class DefaultPhoneNotifier {
    public static PhoneConstants.State convertCallState(int state) {
        switch (state) {
            case TelephonyManager.CALL_STATE_RINGING: return PhoneConstants.State.RINGING;
            case TelephonyManager.CALL_STATE_OFFHOOK: return PhoneConstants.State.OFFHOOK;
            default: return PhoneConstants.State.IDLE;
        }
    }
    public static PhoneConstants.DataState convertDataState(int state) {
        switch (state) {
            case TelephonyManager.DATA_CONNECTING: return PhoneConstants.DataState.CONNECTING;
            case TelephonyManager.DATA_CONNECTED: return PhoneConstants.DataState.CONNECTED;
            case TelephonyManager.DATA_SUSPENDED: return PhoneConstants.DataState.SUSPENDED;
            default: return PhoneConstants.DataState.DISCONNECTED;
        }
    }
}
""")

write_file("com/android/internal/telephony/SmsApplication.java", """package com.android.internal.telephony;
import android.content.ComponentName;
import android.content.Context;
public class SmsApplication {
    public static ComponentName getDefaultSmsApplication(Context context, boolean updateIfNeeded) {
        return null;
    }
    public static ComponentName getDefaultMmsApplication(Context context, boolean updateIfNeeded) {
        return null;
    }
}
""")

write_file("android/telephony/SmsManager.java", """package android.telephony;
public final class SmsManager {
    public static final int MMS_ERROR_UNSPECIFIED = 1;
}
""")

write_file("android/telephony/SmsMessage.java", """package android.telephony;
public class SmsMessage {
    public Object mWrappedSmsMessage;
    public byte[] getUserData() {
        return null;
    }
}
""")

write_file("android/provider/Telephony.java", """package android.provider;
import android.content.Intent;
import android.net.Uri;
import android.telephony.SmsMessage;
public final class Telephony {
    public static final class Carriers implements BaseColumns {
        public static final Uri CONTENT_URI = Uri.parse("content://telephony/carriers");
        public static final String DEFAULT_SORT_ORDER = "name ASC";
        public static final String PROTOCOL = "protocol";
    }
    public static final class Sms {
        public static final class Intents {
            public static final String SMS_CB_RECEIVED_ACTION = "android.provider.Telephony.SMS_CB_RECEIVED";
            public static final String SMS_CARRIER_PROVISION_ACTION = "android.provider.Telephony.SMS_CARRIER_PROVISION";
            public static final String DATA_SMS_RECEIVED_ACTION = "android.intent.action.DATA_SMS_RECEIVED";
            public static final String WAP_PUSH_RECEIVED_ACTION = "android.provider.Telephony.WAP_PUSH_RECEIVED";
            public static SmsMessage[] getMessagesFromIntent(Intent intent) {
                return new SmsMessage[0];
            }
        }
    }
}
""")

# IpConnectivityLogClass (matches services/core/proto/ipconnectivity.proto)
write_file("com/android/server/connectivity/metrics/IpConnectivityLogClass.java", """package com.android.server.connectivity.metrics;

public interface IpConnectivityLogClass {
    int UNKNOWN = 0;
    int BLUETOOTH = 1;
    int CELLULAR = 2;
    int ETHERNET = 3;
    int WIFI = 4;

    final class NetworkId {
        public int networkId = 0;
    }

    final class Pair {
        public int key = 0;
        public int value = 0;
    }

    final class DefaultNetworkEvent {
        public static final int NONE = 0;
        public static final int IPV4 = 1;
        public static final int IPV6 = 2;
        public static final int DUAL = 3;
        public NetworkId networkId;
        public NetworkId previousNetworkId;
        public int previousNetworkIpSupport = NONE;
        public int[] transportTypes = new int[0];
    }

    final class IpReachabilityEvent {
        public String ifName = "";
        public int eventType = 0;
    }

    final class NetworkEvent {
        public NetworkId networkId;
        public int eventType = 0;
        public int latencyMs = 0;
    }

    final class ValidationProbeEvent {
        public NetworkId networkId;
        public int latencyMs = 0;
        public int probeType = 0;
        public int probeResult = 0;
    }

    final class DNSLookupBatch {
        public NetworkId networkId;
        public int[] eventTypes = new int[0];
        public int[] returnCodes = new int[0];
        public int[] latenciesMs = new int[0];
    }

    final class DNSLatencies {
        public int type = 0;
        public int returnCode = 0;
        public int queryCount = 0;
        public int aCount = 0;
        public int aaaaCount = 0;
        public int[] latenciesMs = new int[0];
    }

    final class ConnectStatistics {
        public int connectCount = 0;
        public int ipv6AddrCount = 0;
        public int[] latenciesMs = new int[0];
        public Pair[] errnosCounters = new Pair[0];
    }

    final class DHCPEvent {
        public String ifName = "";
        public String stateTransition = "";
        public int errorCode = 0;
        public int durationMs = 0;
    }

    final class ApfProgramEvent {
        public long lifetime = 0;
        public int filteredRas = 0;
        public int currentRas = 0;
        public int programLength = 0;
        public boolean dropMulticast = false;
        public boolean hasIpv4Addr = false;
    }

    final class ApfStatistics {
        public long durationMs = 0;
        public int receivedRas = 0;
        public int matchingRas = 0;
        public int droppedRas = 0;
        public int zeroLifetimeRas = 0;
        public int parseErrors = 0;
        public int programUpdates = 0;
        public int maxProgramSize = 0;
    }

    final class RaEvent {
        public long routerLifetime = -1;
        public long prefixValidLifetime = -1;
        public long prefixPreferredLifetime = -1;
        public long routeInfoLifetime = -1;
        public long rdnssLifetime = -1;
        public long dnsslLifetime = -1;
    }

    final class IpConnectivityEvent {
        public long timeMs = 0;
        public int transport = UNKNOWN;
        public DefaultNetworkEvent defaultNetworkEvent;
        public IpReachabilityEvent ipReachabilityEvent;
        public NetworkEvent networkEvent;
        public DNSLookupBatch dnsLookupBatch;
        public DNSLatencies dnsLatencies;
        public ConnectStatistics connectStatistics;
        public DHCPEvent dhcpEvent;
        public IpProvisioningEvent ipProvisioningEvent;
        public ValidationProbeEvent validationProbeEvent;
        public ApfProgramEvent apfProgramEvent;
        public ApfStatistics apfStatistics;
        public RaEvent raEvent;
    }

    final class IpProvisioningEvent {
        public String ifName = "";
        public int eventType = 0;
        public int latencyMs = 0;
    }

    final class IpConnectivityLog {
        public IpConnectivityEvent[] events = new IpConnectivityEvent[0];
        public int droppedEvents = 0;
        public int version = 0;

        public static byte[] toByteArray(IpConnectivityLog msg) {
            return new byte[0];
        }
    }
}
""")
PY

echo "=== [2/4] Generating AIDL Java stubs for services ==="
rm -rf "$GEN/services-aidl"/*
AIDL_INCLUDES=(
    "-I$FB/core/java"
    "-I$FB/packages/services/PacProcessor"
    "-I$FB/packages/services/Proxy"
    "-I$EXT_AIDL/system_netd_binder"
)
AIDL_INPUTS=(
    "$EXT_AIDL/system_netd_binder/android/net/INetd.aidl"
    "$EXT_AIDL/system_netd_binder/android/net/metrics/INetdEventListener.aidl"
    "$FB/packages/services/PacProcessor/com/android/net/IProxyService.aidl"
    "$FB/packages/services/Proxy/com/android/net/IProxyCallback.aidl"
    "$FB/packages/services/Proxy/com/android/net/IProxyPortListener.aidl"
)
for f in "${AIDL_INPUTS[@]}"; do
    "$AIDL_BIN" "${AIDL_INCLUDES[@]}" -o"$GEN/services-aidl" "$f"
done

echo "=== [3/4] Collecting services Java sources and compiling with javac -source 1.8 ==="
SERVICES_DIRS=(
    java
    core/java
    accessibility/java
    appwidget/java
    backup/java
    devicepolicy/java
    midi/java
    net/java
    print/java
    restrictions/java
    retaildemo/java
    usage/java
    usb/java
    voiceinteraction/java
)
SRV_LIST="$CLS/services.list"
: > "$SRV_LIST"
for sd in "${SERVICES_DIRS[@]}"; do
    find "$SRV/$sd" -name '*.java' >> "$SRV_LIST"
done
find "$GEN/services-logtags" "$GEN/services-deps" "$GEN/services-aidl" "$AOSP/libcore/tzdata/update/src/main" -name '*.java' >> "$SRV_LIST"
sort -u -o "$SRV_LIST" "$SRV_LIST"
echo "services source count: $(wc -l < "$SRV_LIST")"

rm -rf "$CLS/services" && mkdir -p "$CLS/services"
BCP="$CLS/core-oj:$CLS/core-libart:$CLS/conscrypt:$CLS/okhttp:$CLS/bouncycastle:$CLS/apache-xml:$CLS/ext-classes.jar:$CLS/framework:$CLS/javac-invoke-stub"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$BCP" -d "$CLS/services" @"$SRV_LIST"

rm -f "$CLS/services-classes.jar"
jar cf "$CLS/services-classes.jar" -C "$CLS/services" .

echo "=== [4/4] Converting services-classes.jar -> DEX services.jar with d8 ==="
rm -f "$FW/services.jar"
"$D8_BIN" --min-api 25 \
    --lib "$CLS/core-oj" \
    --lib "$CLS/core-libart" \
    --lib "$CLS/ext-classes.jar" \
    --lib "$CLS/framework" \
    --output "$FW/services.jar" "$CLS/services-classes.jar"
unzip -l "$FW/services.jar"
ls -lh "$FW/services.jar"
