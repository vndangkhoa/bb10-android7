#include <android-base/stringprintf.h>
#include <binder/IServiceManager.h>
#include <cutils/properties.h>
#include <nativehelper/JNIHelp.h>
#include <utils/Looper.h>
#include <utils/String16.h>
#include <utils/String8.h>
#include <ziparchive/zip_archive.h>

#include <stdio.h>
#include <string.h>
#include <vector>

using namespace android;

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // 1. libbase + libutils String8/String16
    std::string msg = android::base::StringPrintf("AOSP7-QNX-%d.%d.%d", 7, 1, 2);
    String8 s8(msg.c_str());
    String16 s16(s8);
    printf("BASE_OK msg=%s len16=%zu\n", s8.string(), s16.size());

    // 2. libcutils -> BB10 libbionic.so properties
    char rel[PROPERTY_VALUE_MAX] = {0};
    char abi[PROPERTY_VALUE_MAX] = {0};
    property_get("ro.build.version.release", rel, "unset");
    property_get("ro.product.cpu.abi", abi, "unset");
    printf("PROP_OK release=%s abi=%s\n", rel, abi);

    // 3. libziparchive -> BB10 libz.so
    if (argc >= 2) {
        ZipArchiveHandle handle = nullptr;
        int32_t rc = OpenArchive(argv[1], &handle);
        if (rc != 0 || !handle) {
            fprintf(stderr, "ZIP_FAIL OpenArchive(%s) rc=%d (%s)\n", argv[1], rc, ErrorCodeString(rc));
            return 3;
        }
        ZipEntry entry;
        rc = FindEntry(handle, ZipString("classes.dex"), &entry);
        if (rc != 0) {
            fprintf(stderr, "ZIP_FAIL FindEntry rc=%d (%s)\n", rc, ErrorCodeString(rc));
            CloseArchive(handle);
            return 3;
        }
        std::vector<uint8_t> buf(entry.uncompressed_length);
        rc = ExtractToMemory(handle, &entry, buf.data(), entry.uncompressed_length);
        CloseArchive(handle);
        if (rc != 0 || buf.size() < 8 || memcmp(buf.data(), "dex\n037\0", 8) != 0) {
            fprintf(stderr, "ZIP_FAIL ExtractToMemory rc=%d len=%zu\n", rc, buf.size());
            return 3;
        }
        printf("ZIP_OK entry=classes.dex bytes=%u magic=dex037\n", entry.uncompressed_length);
    }

    // 4. libutils Looper -> BB10 epoll + eventfd
    sp<Looper> looper = Looper::prepare(0);
    if (looper == nullptr) {
        fprintf(stderr, "LOOPER_FAIL prepare returned null\n");
        return 4;
    }
    looper->wake();
    int poll_rc = looper->pollOnce(50);
    printf("LOOPER_OK pollOnce=%d\n", poll_rc);
    if (poll_rc != Looper::POLL_WAKE) {
        fprintf(stderr, "LOOPER_FAIL expected POLL_WAKE(%d) got %d\n", Looper::POLL_WAKE, poll_rc);
        return 4;
    }

    // 5. libbinder -> live BB10 /dev/binder (protocol v7) + servicemanager
    sp<IServiceManager> sm = defaultServiceManager();
    if (sm == nullptr) {
        fprintf(stderr, "BINDER_FAIL defaultServiceManager() null\n");
        return 5;
    }
    Vector<String16> services = sm->listServices();
    printf("BINDER_OK services=%zu\n", services.size());
    size_t limit = services.size() < 12 ? services.size() : 12;
    for (size_t i = 0; i < limit; ++i) {
        String8 name(services[i]);
        printf("  svc[%zu]=%s\n", i, name.string());
    }
    if (services.size() == 0) {
        fprintf(stderr, "BINDER_FAIL zero services listed\n");
        return 5;
    }

    printf("ALL_AOSP7_CORE_SMOKE_OK\n");
    return 0;
}
