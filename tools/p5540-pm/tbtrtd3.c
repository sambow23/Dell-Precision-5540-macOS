// tbtrtd3 — userspace CLI for TbtRTD3.kext
// Usage: tbtrtd3 status | off | off-d0 | off-keep | on | rescan | test-notify | eval <METHOD> | autowake <0|1> | autoidle <sec>
#include <stdio.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

static void printProp(io_service_t svc, const char *key) {
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, k, kCFAllocatorDefault, 0);
    CFRelease(k);
    if (!v) { printf("(no %s property)\n", key); return; }
    if (CFGetTypeID(v) == CFArrayGetTypeID()) {
        CFIndex n = CFArrayGetCount(v);
        for (CFIndex i = 0; i < n; i++) {
            char buf[1024];
            if (CFStringGetCString(CFArrayGetValueAtIndex(v, i), buf, sizeof buf, kCFStringEncodingUTF8))
                printf("%s\n", buf);
        }
    } else if (CFGetTypeID(v) == CFStringGetTypeID()) {
        char buf[1024];
        if (CFStringGetCString(v, buf, sizeof buf, kCFStringEncodingUTF8))
            printf("%s\n", buf);
    }
    CFRelease(v);
}

static kern_return_t sendCmd(io_service_t svc, const char *cmd) {
    CFStringRef k = CFSTR("cmd");
    CFStringRef v = CFStringCreateWithCString(NULL, cmd, kCFStringEncodingUTF8);
    CFDictionaryRef d = CFDictionaryCreate(NULL, (const void **)&k, (const void **)&v, 1,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, d);
    CFRelease(d);
    CFRelease(v);
    return kr;
}

int main(int argc, char **argv) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("TbtRTD3"));
    if (!svc) {
        fprintf(stderr, "TbtRTD3.kext is not loaded\n");
        return 1;
    }

    const char *sub = (argc > 1) ? argv[1] : "status";
    char cmd[128];
    if (!strcmp(sub, "status") || !strcmp(sub, "audit") ||
        !strcmp(sub, "sat0-off") || !strcmp(sub, "peg0-d3") || !strcmp(sub, "peg0-ld") || !strcmp(sub, "peg0-d0") || !strcmp(sub, "nvme-l1ss") ||
        !strcmp(sub, "off") || !strcmp(sub, "off-d0") || !strcmp(sub, "off-keep") ||
        !strcmp(sub, "off-go2sx") || !strcmp(sub, "on") || !strcmp(sub, "rescan") || !strcmp(sub, "rescan-dsb1") ||
        !strcmp(sub, "probebus") || !strcmp(sub, "test-notify")) {
        strlcpy(cmd, sub, sizeof cmd);
    } else if (!strcmp(sub, "icm") && argc == 3) {
        snprintf(cmd, sizeof cmd, "icm %s", argv[2]);
    } else if (!strcmp(sub, "eval") && argc == 3) {
        snprintf(cmd, sizeof cmd, "eval %s", argv[2]);
    } else if (!strcmp(sub, "autowake") && argc == 3 && (!strcmp(argv[2], "0") || !strcmp(argv[2], "1"))) {
        snprintf(cmd, sizeof cmd, "autowake %s", argv[2]);
    } else if (!strcmp(sub, "autoidle") && argc == 3) {
        snprintf(cmd, sizeof cmd, "autoidle %s", argv[2]);
    } else {
        fprintf(stderr, "usage: tbtrtd3 status | audit | sat0-off | peg0-d3 | peg0-ld | peg0-d0 | nvme-l1ss | off | on | rescan | autowake <0|1> | autoidle <sec>\n");
        IOObjectRelease(svc);
        return 2;
    }

    kern_return_t kr = sendCmd(svc, cmd);
    if (!strcmp(sub, "audit")) {
        printf("== TbtRTD3 Audit (read-only) ==\n");
        printProp(svc, "audit");
    } else if (!strcmp(sub, "sat0-off") || !strcmp(sub, "peg0-d3") || !strcmp(sub, "peg0-ld") || !strcmp(sub, "peg0-d0") || !strcmp(sub, "nvme-l1ss")) {
        printf("Result: ");
        printProp(svc, "lastResult");
    } else {
        if (strcmp(sub, "status") != 0) {
            printf("Result: ");
            printProp(svc, "lastResult");
        }
        printf("== TbtRTD3 Status ==\n");
        printProp(svc, "status");
    }

    if (kr) fprintf(stderr, "IORegistryEntrySetCFProperties returned 0x%x\n", kr);
    IOObjectRelease(svc);
    return kr ? 1 : 0;
}
