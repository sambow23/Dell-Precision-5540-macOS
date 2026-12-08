// p5540-pm-daemon — post-boot & post-wake PCIe/PCH power management helper for Dell Precision 5540,
// plus event-driven eGPU WindowServer unreadiness recovery safeguard.
// Talks directly to TbtRTD3.kext via IORegistryEntrySetCFProperties.
// Touch /etc/p5540-pm.disable to bypass all PM, or /etc/p5540-pm.no-ws-recover to disable WS recovery.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static io_connect_t gRootPort = IO_OBJECT_NULL;
static IONotificationPortRef gNotifyPort = NULL;
static io_object_t gNotifier = IO_OBJECT_NULL;
static CFRunLoopTimerRef gWakeTimer = NULL;

static IONotificationPortRef gEgpuPort = NULL;
static io_iterator_t gEgpuAddIter = IO_OBJECT_NULL;
static io_iterator_t gEgpuRemIter = IO_OBJECT_NULL;
static CFRunLoopTimerRef gWsCheckTimer = NULL;

#define MAX_TRACKED_EGPUS 8
static uint64_t gTrackedEgpuIDs[MAX_TRACKED_EGPUS];
static int gTrackedEgpuCount = 0;

static volatile sig_atomic_t gStopSig = 0;
static bool gSleeping = false;

static void logMsg(const char *fmt, ...) {
    time_t now = time(NULL);
    struct tm tmNow;
    localtime_r(&now, &tmNow);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tmNow);
    fprintf(stdout, "[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

static bool isDisabled(void) {
    return access("/etc/p5540-pm.disable", F_OK) == 0;
}

static bool isWsRecoverDisabled(void) {
    return isDisabled() || access("/etc/p5540-pm.no-ws-recover", F_OK) == 0;
}

static bool isRemovableAccelerator(io_service_t svc) {
    CFTypeRef rem = IORegistryEntryCreateCFProperty(svc, CFSTR("Removable"), kCFAllocatorDefault, 0);
    if (rem) {
        bool isTrue = (CFGetTypeID(rem) == CFBooleanGetTypeID()) && CFBooleanGetValue((CFBooleanRef)rem);
        CFRelease(rem);
        if (isTrue) return true;
    }
    CFTypeRef tun = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR("IOPCITunnelled"),
                                                    kCFAllocatorDefault,
                                                    kIORegistryIterateRecursively | kIORegistryIterateParents);
    if (tun) {
        bool isTrue = (CFGetTypeID(tun) == CFBooleanGetTypeID()) && CFBooleanGetValue((CFBooleanRef)tun);
        CFRelease(tun);
        if (isTrue) return true;
    }
    return false;
}

static void trackEgpuID(uint64_t regID) {
    for (int i = 0; i < gTrackedEgpuCount; i++) {
        if (gTrackedEgpuIDs[i] == regID) return;
    }
    if (gTrackedEgpuCount < MAX_TRACKED_EGPUS) {
        gTrackedEgpuIDs[gTrackedEgpuCount++] = regID;
    }
}

static bool untrackEgpuID(uint64_t regID) {
    for (int i = 0; i < gTrackedEgpuCount; i++) {
        if (gTrackedEgpuIDs[i] == regID) {
            gTrackedEgpuIDs[i] = gTrackedEgpuIDs[--gTrackedEgpuCount];
            return true;
        }
    }
    return false;
}

static void cancelWsCheckTimer(void) {
    if (gWsCheckTimer) {
        CFRunLoopTimerInvalidate(gWsCheckTimer);
        CFRelease(gWsCheckTimer);
        gWsCheckTimer = NULL;
    }
}

static void wsCheckTimerCallback(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    if (gWsCheckTimer) {
        CFRelease(gWsCheckTimer);
        gWsCheckTimer = NULL;
    }
    if (gStopSig || gSleeping || isWsRecoverDisabled()) {
        logMsg("eGPU WS check skipped (stop=%d sleep=%d disabled=%d)",
               (int)gStopSig, gSleeping ? 1 : 0, isWsRecoverDisabled() ? 1 : 0);
        return;
    }

    const char *cmd =
        "/usr/bin/log show --last 20s "
        "--predicate 'process == \"WindowServer\" AND eventMessage CONTAINS \"has become stuck\"' "
        "--style compact 2>/dev/null";
    FILE *fp = popen(cmd, "r");
    if (!fp) {
        logMsg("eGPU WS check: popen(/usr/bin/log) failed");
        return;
    }

    char line[512];
    char stuckLine[512] = "";
    while (fgets(line, sizeof line, fp)) {
        if (strstr(line, "has become stuck")) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
            snprintf(stuckLine, sizeof stuckLine, "%s", line);
            break;
        }
    }
    pclose(fp);

    if (stuckLine[0] == '\0') {
        logMsg("eGPU WS check: WindowServer healthy (no display unreadiness watchdog) -> no action needed");
        return;
    }

    logMsg("eGPU WS check: FREEZE DETECTED -> %s", stuckLine);
    logMsg("eGPU WS check: restarting WindowServer to recover to login screen...");
    int rc = system("/usr/bin/killall -9 WindowServer >/dev/null 2>&1");
    logMsg("eGPU WS check: killall -9 WindowServer exited rc=%d", rc);
}

static void scheduleWsCheck(double delaySec) {
    cancelWsCheckTimer();
    CFAbsoluteTime fireAt = CFAbsoluteTimeGetCurrent() + delaySec;
    gWsCheckTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, fireAt, 0, 0, 0, wsCheckTimerCallback, NULL);
    if (gWsCheckTimer) {
        CFRunLoopAddTimer(CFRunLoopGetCurrent(), gWsCheckTimer, kCFRunLoopCommonModes);
    }
}

static void egpuMatchedCallback(void *refCon, io_iterator_t iter) {
    (void)refCon;
    io_service_t svc;
    while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        if (isRemovableAccelerator(svc)) {
            uint64_t regID = 0;
            IORegistryEntryGetRegistryEntryID(svc, &regID);
            io_name_t name = "";
            IORegistryEntryGetName(svc, name);
            trackEgpuID(regID);
            cancelWsCheckTimer();
            logMsg("eGPU attached: %s (regID=0x%llx, tracked=%d)", name, (unsigned long long)regID, gTrackedEgpuCount);
        }
        IOObjectRelease(svc);
    }
}

static void egpuTerminatedCallback(void *refCon, io_iterator_t iter) {
    (void)refCon;
    io_service_t svc;
    bool triggered = false;
    while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        uint64_t regID = 0;
        IORegistryEntryGetRegistryEntryID(svc, &regID);
        bool wasTracked = untrackEgpuID(regID);
        if (wasTracked || isRemovableAccelerator(svc)) {
            io_name_t name = "";
            IORegistryEntryGetName(svc, name);
            logMsg("eGPU terminated: %s (regID=0x%llx, tracked=%u)", name, (unsigned long long)regID, wasTracked ? 1 : 0);
            triggered = true;
        }
        IOObjectRelease(svc);
    }
    if (triggered && !gStopSig && !gSleeping) {
        if (isWsRecoverDisabled()) {
            logMsg("eGPU WS recovery disabled; skipping check");
        } else {
            logMsg("scheduling WindowServer unreadiness check in 13s...");
            scheduleWsCheck(13.0);
        }
    }
}

static void setupEgpuWatcher(void) {
    gEgpuPort = IONotificationPortCreate(kIOMainPortDefault);
    if (!gEgpuPort) {
        logMsg("WARNING: IONotificationPortCreate for eGPU watcher failed");
        return;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(gEgpuPort), kCFRunLoopCommonModes);

    CFMutableDictionaryRef matchAdd = IOServiceMatching("IOAccelerator");
    kern_return_t krAdd = IOServiceAddMatchingNotification(gEgpuPort, kIOMatchedNotification, matchAdd,
                                                           egpuMatchedCallback, NULL, &gEgpuAddIter);
    if (krAdd == KERN_SUCCESS) {
        egpuMatchedCallback(NULL, gEgpuAddIter); // arm & capture any pre-attached eGPU
    } else {
        logMsg("WARNING: IOServiceAddMatchingNotification(matched) failed kr=0x%x", (unsigned)krAdd);
    }

    CFMutableDictionaryRef matchRem = IOServiceMatching("IOAccelerator");
    kern_return_t krRem = IOServiceAddMatchingNotification(gEgpuPort, kIOTerminatedNotification, matchRem,
                                                           egpuTerminatedCallback, NULL, &gEgpuRemIter);
    if (krRem == KERN_SUCCESS) {
        // Drain initial iterator without triggering recovery
        io_service_t s;
        while ((s = IOIteratorNext(gEgpuRemIter)) != IO_OBJECT_NULL) IOObjectRelease(s);
    } else {
        logMsg("WARNING: IOServiceAddMatchingNotification(terminated) failed kr=0x%x", (unsigned)krRem);
    }
    logMsg("eGPU WindowServer unreadiness safeguard armed (IOAccelerator event-driven, 0 polling)");
}

static io_service_t findTbtRTD3(void) {
    return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("TbtRTD3"));
}

static bool sendCmdAndLog(io_service_t svc, const char *cmd) {
    CFStringRef k = CFSTR("cmd");
    CFStringRef v = CFStringCreateWithCString(NULL, cmd, kCFStringEncodingUTF8);
    if (!v) return false;
    CFDictionaryRef d = CFDictionaryCreate(NULL, (const void **)&k, (const void **)&v, 1,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(v);
    if (!d) return false;

    kern_return_t kr = IORegistryEntrySetCFProperties(svc, d);
    CFRelease(d);

    char resBuf[512] = "(no lastResult)";
    CFTypeRef res = IORegistryEntryCreateCFProperty(svc, CFSTR("lastResult"), kCFAllocatorDefault, 0);
    if (res) {
        if (CFGetTypeID(res) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)res, resBuf, sizeof resBuf, kCFStringEncodingUTF8);
        }
        CFRelease(res);
    }
    logMsg("  cmd='%s' kr=0x%x -> %s", cmd, (unsigned)kr, resBuf);
    return kr == KERN_SUCCESS;
}

static void applyPM(const char *reason, bool setAutoIdle) {
    if (isDisabled()) {
        logMsg("applyPM(%s): skipped (/etc/p5540-pm.disable exists)", reason);
        return;
    }
    io_service_t svc = findTbtRTD3();
    if (!svc) {
        logMsg("applyPM(%s): TbtRTD3 service not found", reason);
        return;
    }

    logMsg("applyPM(%s): syncing & applying platform PM...", reason);
    sync();
    usleep(200000);

    sendCmdAndLog(svc, "sat0-off");
    sendCmdAndLog(svc, "peg0-d3");
    sendCmdAndLog(svc, "nvme-l1ss");
    if (setAutoIdle) {
        sendCmdAndLog(svc, "autowake 1");
        sendCmdAndLog(svc, "autoidle 30");
    }

    IOObjectRelease(svc);
    logMsg("applyPM(%s): done", reason);
}

static void wakeTimerCallback(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    if (gWakeTimer) {
        CFRelease(gWakeTimer);
        gWakeTimer = NULL;
    }
    applyPM("wake", false);
}

static void scheduleWakeApply(double delaySec) {
    if (gWakeTimer) {
        CFRunLoopTimerInvalidate(gWakeTimer);
        CFRelease(gWakeTimer);
        gWakeTimer = NULL;
    }
    CFAbsoluteTime fireAt = CFAbsoluteTimeGetCurrent() + delaySec;
    gWakeTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, fireAt, 0, 0, 0, wakeTimerCallback, NULL);
    if (gWakeTimer) {
        CFRunLoopAddTimer(CFRunLoopGetCurrent(), gWakeTimer, kCFRunLoopCommonModes);
    }
}

static void powerCallback(void *refCon, io_service_t service, natural_t messageType, void *messageArgument) {
    (void)refCon;
    (void)service;
    switch (messageType) {
        case kIOMessageCanSystemSleep:
            IOAllowPowerChange(gRootPort, (long)messageArgument);
            break;
        case kIOMessageSystemWillSleep:
            gSleeping = true;
            cancelWsCheckTimer();
            logMsg("systemWillSleep -> allowing sleep");
            IOAllowPowerChange(gRootPort, (long)messageArgument);
            break;
        case kIOMessageSystemHasPoweredOn:
            gSleeping = false;
            logMsg("systemHasPoweredOn -> scheduling PM restore in 5s");
            scheduleWakeApply(5.0);
            break;
        default:
            break;
    }
}

static void handleSignal(int sig) {
    gStopSig = sig;
    CFRunLoopStop(CFRunLoopGetMain());
}

int main(int argc, char **argv) {
    int bootDelaySec = 15;
    if (argc >= 2 && !strcmp(argv[1], "--now")) {
        bootDelaySec = 0;
    }

    signal(SIGTERM, handleSignal);
    signal(SIGINT, handleSignal);

    logMsg("p5540-pm-daemon starting (pid=%d, bootDelay=%ds)", getpid(), bootDelaySec);

    // Wait up to 60s for TbtRTD3 service to register
    io_service_t svc = IO_OBJECT_NULL;
    for (int i = 0; i < 60; i++) {
        svc = findTbtRTD3();
        if (svc) break;
        sleep(1);
    }
    if (!svc) {
        logMsg("ERROR: TbtRTD3.kext did not appear within 60s; staying resident for wake events");
    } else {
        IOObjectRelease(svc);
        if (bootDelaySec > 0) {
            logMsg("TbtRTD3 found; waiting %ds for boot I/O to settle...", bootDelaySec);
            sleep((unsigned)bootDelaySec);
        }
        applyPM("boot", true);
    }

    gRootPort = IORegisterForSystemPower(NULL, &gNotifyPort, powerCallback, &gNotifier);
    if (gRootPort == IO_OBJECT_NULL) {
        logMsg("ERROR: IORegisterForSystemPower failed");
        return 1;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(gNotifyPort), kCFRunLoopCommonModes);

    setupEgpuWatcher();

    logMsg("listening for sleep/wake and eGPU notifications...");
    CFRunLoopRun();

    if (gStopSig) {
        logMsg("received signal %d, exiting", (int)gStopSig);
    }
    cancelWsCheckTimer();
    if (gEgpuAddIter != IO_OBJECT_NULL) { IOObjectRelease(gEgpuAddIter); gEgpuAddIter = IO_OBJECT_NULL; }
    if (gEgpuRemIter != IO_OBJECT_NULL) { IOObjectRelease(gEgpuRemIter); gEgpuRemIter = IO_OBJECT_NULL; }
    if (gEgpuPort) { IONotificationPortDestroy(gEgpuPort); gEgpuPort = NULL; }
    if (gWakeTimer) {
        CFRunLoopTimerInvalidate(gWakeTimer);
        CFRelease(gWakeTimer);
        gWakeTimer = NULL;
    }
    IODeregisterForSystemPower(&gNotifier);
    IOServiceClose(gRootPort);
    IONotificationPortDestroy(gNotifyPort);
    logMsg("p5540-pm-daemon stopped cleanly");
    return 0;
}
