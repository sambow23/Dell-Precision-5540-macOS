/*
 * goodix_daemon.c
 *
 * Background authentication agent for the Goodix HTK32 fingerprint sensor
 * (27c6:5395, 27c6:5385, 27c6:5335): idles until the screen locks or a macOS
 * authentication padlock appears, opens a GTLS session, captures a 108x88
 * touch frame, matches it on-host via goodix_match (CLAHE + DoG/SIFT + 2D
 * rigid geometric consensus) against enrolled templates on the encrypted
 * volume, and types the stored login password on a match.
 *
 * Follows the same LaunchAgent, padlock watcher, sleep/wake, client yield,
 * OpenCore version gate, and menu bar IPC architecture as
 * metallica/metallica_mis_agent.c and vfs5011/vfs5011_daemon.c.
 *
 * Build: scripts/build_goodix_daemon.sh (writes ./goodix_daemon).
 * Installed by goodix/goodix_agent_install.sh, run from Deploy [3].
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <time.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <ctype.h>
#include <dirent.h>
#include <libusb.h>
#include <libproc.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ApplicationServices/ApplicationServices.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

#include "supported_sensors.h"
#include "goodix_session.h"
#include "goodix_image.h"
#include "goodix_match.h"
#include "hack-touchid-menubar-ipc.h"

#ifndef HT_AGENT_VERSION
#define HT_AGENT_VERSION "unknown"
#endif

#define MAX_FAILED_TOUCHES      4
#define MAX_PAM_FAILED_TOUCHES  3
#define MAX_OPEN_FAILURES       3
#define GOODIX_PAM_SOCKET_PATH  "/var/run/goodix_pam.sock"
#define PASSWORD_FILENAME       "password.txt"
#define FINGERS_DIRNAME         "fingers"
#define MAX_PASSWORD_LEN        256
#define MAX_ENROLLED_FINGERS    8
#define MAX_TEMPLATES_PER_FING  16
#define MAX_GALLERY_TEMPLATES   (MAX_ENROLLED_FINGERS * MAX_TEMPLATES_PER_FING)
#define MOUNT_SCRIPT_NAME       "hack-touchid-volume-mount.sh"
#define UNMOUNT_SCRIPT_NAME     "hack-touchid-volume-unmount.sh"
#define FAILURE_SOUND_PATH      "/System/Library/Sounds/Basso.aiff"
#define SUCCESS_SOUND_PATH      "/System/Library/Sounds/Glass.aiff"

static atomic_int g_failed_touches = 0;

static void play_failure_sound(void) {
    int status = system("afplay " FAILURE_SOUND_PATH " > /dev/null 2>&1 &");
    (void)status;
}

static void play_success_sound(void) {
    int status = system("afplay " SUCCESS_SOUND_PATH " > /dev/null 2>&1 &");
    (void)status;
}

static char g_exec_dir[PATH_MAX];

static void init_exec_dir(const char *argv0) {
    char resolved[PATH_MAX];
    if (realpath(argv0, resolved) == NULL) {
        strncpy(resolved, argv0, sizeof(resolved) - 1);
        resolved[sizeof(resolved) - 1] = '\0';
    }
    char *dir = dirname(resolved);
    strncpy(g_exec_dir, dir, sizeof(g_exec_dir) - 1);
    g_exec_dir[sizeof(g_exec_dir) - 1] = '\0';
}

static const char *ht_vol_script(const char *name) {
    static char bufs[2][PATH_MAX];
    static int next;
    char *out = bufs[next++ & 1];
    snprintf(out, PATH_MAX, "%s/%s", g_exec_dir, name);
    if (access(out, F_OK) != 0)
        snprintf(out, PATH_MAX, "%s/vol/%s", g_exec_dir, name);
    return out;
}

static int mount_template_volume(char *out_path, size_t out_path_size) {
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "\"%s\"", ht_vol_script(MOUNT_SCRIPT_NAME));

    FILE *fp = popen(cmd, "r");
    if (!fp) {
        fprintf(stderr, "Failed to run volume mount script: %s\n", strerror(errno));
        return -1;
    }

    char line[PATH_MAX];
    char last_line[PATH_MAX] = {0};
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len > 0) {
            strncpy(last_line, line, sizeof(last_line) - 1);
            last_line[sizeof(last_line) - 1] = '\0';
            printf("  %s\n", line);
        }
    }
    int status = pclose(fp);

    if (status != 0 || last_line[0] != '/') {
        fprintf(stderr, "Volume mount failed (exit status %d).\n", status);
        return -1;
    }
    strncpy(out_path, last_line, out_path_size - 1);
    out_path[out_path_size - 1] = '\0';
    return 0;
}

static void unmount_template_volume(void) {
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "\"%s\"", ht_vol_script(UNMOUNT_SCRIPT_NAME));
    int status = system(cmd);
    if (status != 0) {
        fprintf(stderr, "Warning: volume unmount script exited with status %d.\n", status);
    }
}

/* ------------------------------------------------------------------ *
 * Daemon state, sleep/wake, yield
 * ------------------------------------------------------------------ */

typedef enum {
    STATE_IDLE,
    STATE_POLLING
} daemon_state_t;

typedef enum {
    TRIGGER_NONE,
    TRIGGER_LOCK_SCREEN,
    TRIGGER_PADLOCK,
    TRIGGER_PAM
} trigger_source_t;

static atomic_int g_state = STATE_IDLE;
static atomic_int g_running = 1;
static atomic_int g_trigger_source = TRIGGER_NONE;
static pid_t g_trigger_target_pid = 0;
static AXUIElementRef g_trigger_secure_field = NULL;

/* PAM socket state (for sudo authentication via pam_goodix.so). */
static pthread_mutex_t g_pam_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_pam_client_fd = -1;
static atomic_bool g_pam_abort = false;

/* Condition variable to wake the polling thread immediately (<1 ms) on
 * trigger, yield, or sleep/wake instead of sleeping 200 ms between polls. */
static pthread_mutex_t g_wake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake_cond = PTHREAD_COND_INITIALIZER;

static void wake_polling_thread(void) {
    pthread_mutex_lock(&g_wake_lock);
    pthread_cond_signal(&g_wake_cond);
    pthread_mutex_unlock(&g_wake_lock);
}

static void sleep_interruptible_ms(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_wake_lock);
    pthread_cond_timedwait(&g_wake_cond, &g_wake_lock, &ts);
    pthread_mutex_unlock(&g_wake_lock);
}

#define WAKE_SETTLE_MS     2500
#define WAKE_SETTLE_MIN_MS 1000
static atomic_bool g_sleeping = false;
static atomic_bool g_session_flush = false;
static atomic_bool g_session_held = false;
static atomic_llong g_wake_settle_until = 0;
static atomic_llong g_wake_floor_until = 0;

/* Episode secrets (password + enrolled Goodix templates), loaded once per
 * episode from the encrypted volume and wiped on unlock/idle. */
static pthread_mutex_t g_ep_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_cached_password[MAX_PASSWORD_LEN + 1];
static int g_cached_password_valid = 0;
static goodix_template_t g_gallery[MAX_GALLERY_TEMPLATES];
static char g_gallery_labels[MAX_GALLERY_TEMPLATES][64];
static int g_gallery_count = 0;
static atomic_bool g_episode_data_ready = false;

static void print_timestamp(void) {
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    CFDateFormatterRef fmt = CFDateFormatterCreate(NULL, CFLocaleCopyCurrent(),
                                                    kCFDateFormatterNoStyle,
                                                    kCFDateFormatterMediumStyle);
    CFDateRef date = CFDateCreate(NULL, now);
    CFStringRef str = CFDateFormatterCreateStringWithDate(NULL, fmt, date);
    char buf[64];
    CFStringGetCString(str, buf, sizeof(buf), kCFStringEncodingUTF8);
    printf("[%s] ", buf);
    CFRelease(str);
    CFRelease(date);
    CFRelease(fmt);
}

static long long monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static atomic_llong g_lock_screen_since_ms = 0;
#define LOCK_SCREEN_SETTLE_MS 1500

static void wait_for_lock_screen_settle(void) {
    long long since = atomic_load(&g_lock_screen_since_ms);
    if (since == 0) return;
    long long wait = LOCK_SCREEN_SETTLE_MS - (monotonic_ms() - since);
    if (wait > 0) {
        print_timestamp();
        printf("Lock screen just appeared, waiting %lld ms before typing.\n", wait);
        usleep((useconds_t)(wait * 1000));
    }
}

static void type_password_and_enter(const char *password) {
    size_t len = strlen(password);
    if (len == 0 || len > MAX_PASSWORD_LEN) {
        fprintf(stderr, "Refusing to type password: invalid length (%zu).\n", len);
        return;
    }

    UniChar unichars[MAX_PASSWORD_LEN];
    for (size_t i = 0; i < len; i++)
        unichars[i] = (UniChar)(unsigned char)password[i];

    CGEventRef key_down = CGEventCreateKeyboardEvent(NULL, 0, true);
    CGEventKeyboardSetUnicodeString(key_down, (UniCharCount)len, unichars);
    CGEventSetFlags(key_down, 0);
    CGEventPost(kCGSessionEventTap, key_down);
    CFRelease(key_down);

    CGEventRef key_up = CGEventCreateKeyboardEvent(NULL, 0, false);
    CGEventKeyboardSetUnicodeString(key_up, (UniCharCount)len, unichars);
    CGEventSetFlags(key_up, 0);
    CGEventPost(kCGSessionEventTap, key_up);
    CFRelease(key_up);

    usleep(150000);

    CGEventRef return_down = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)0x24, true);
    CGEventSetFlags(return_down, 0);
    CGEventPost(kCGSessionEventTap, return_down);
    CFRelease(return_down);

    CGEventRef return_up = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)0x24, false);
    CGEventSetFlags(return_up, 0);
    CGEventPost(kCGSessionEventTap, return_up);
    CFRelease(return_up);
}

static bool goodix_sensor_is_present(void) {
    libusb_context *probe_ctx = NULL;
    if (libusb_init(&probe_ctx) < 0) return true;
    libusb_set_option(probe_ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_NONE);
    libusb_device **list = NULL;
    ssize_t count = libusb_get_device_list(probe_ctx, &list);
    bool found = false;
    for (ssize_t i = 0; i < count && !found; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        for (size_t k = 0; k < HACK_TOUCHID_SENSOR_COUNT; k++) {
            const hack_touchid_sensor_t *s = &HACK_TOUCHID_SENSORS[k];
            if (strcmp(s->family, "goodix") == 0 &&
                desc.idVendor == s->vid && desc.idProduct == s->pid) {
                found = true;
                break;
            }
        }
    }
    if (list) libusb_free_device_list(list, 1);
    libusb_exit(probe_ctx);
    return found;
}

/* Client yield handshake (same notifications as VFS5011 / Metallica). */
#define YIELD_TIMEOUT_SEC 300
static atomic_bool g_yield_active = false;
static atomic_bool g_yield_ack_pending = false;
static _Atomic long long g_yield_deadline = 0;

static bool yield_is_active(void) {
    if (!atomic_load(&g_yield_active)) return false;
    if ((long long)time(NULL) < atomic_load(&g_yield_deadline)) return true;
    atomic_store(&g_yield_active, false);
    print_timestamp();
    printf("Sensor yield timed out, taking the sensor back.\n");
    return false;
}

static void on_yield_request(bool begin) {
    if (begin) {
        atomic_store(&g_yield_deadline, (long long)time(NULL) + YIELD_TIMEOUT_SEC);
        atomic_store(&g_yield_active, true);
        atomic_store(&g_yield_ack_pending, true);
        wake_polling_thread();
        print_timestamp();
        printf("Sensor yielded to the client.\n");
    } else {
        if (!atomic_exchange(&g_yield_active, false)) return;
        atomic_store(&g_yield_ack_pending, false);
        wake_polling_thread();
        print_timestamp();
        printf("Client finished, taking the sensor back.\n");
    }
}

static int abort_wait_cb(void) {
    return atomic_load(&g_state) != STATE_POLLING || yield_is_active() ||
           !atomic_load(&g_running) || atomic_load(&g_session_flush) ||
           atomic_load(&g_pam_abort);
}

/* Sends a line ("OK\n", "FAIL\n", "RETRY\n") to the active PAM client.
 * When close_after is true, closes the client fd and clears g_pam_client_fd. */
static void pam_notify_client(const char *msg, bool close_after) {
    pthread_mutex_lock(&g_pam_lock);
    if (g_pam_client_fd >= 0) {
        size_t len = strlen(msg);
        ssize_t r = write(g_pam_client_fd, msg, len);
        (void)r;
        if (close_after) {
            close(g_pam_client_fd);
            g_pam_client_fd = -1;
        }
    }
    pthread_mutex_unlock(&g_pam_lock);
}

static bool screen_is_locked_now(void) {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session) return false;
    const void *v = CFDictionaryGetValue(session, CFSTR("CGSSessionScreenIsLocked"));
    bool locked = (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID() &&
                   CFBooleanGetValue((CFBooleanRef)v));
    CFRelease(session);
    return locked;
}

/* ------------------------------------------------------------------ *
 * Accessibility padlock watcher (same logic as VFS5011 / Metallica)
 * ------------------------------------------------------------------ */

static int get_process_name(pid_t pid, char *out, size_t out_size) {
    char buf[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_name(pid, buf, sizeof(buf)) <= 0) return -1;
    strncpy(out, buf, out_size - 1);
    out[out_size - 1] = '\0';
    return 0;
}

static int get_process_path(pid_t pid, char *out, size_t out_size) {
    char buf[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(pid, buf, sizeof(buf)) <= 0) return -1;
    strncpy(out, buf, out_size - 1);
    out[out_size - 1] = '\0';
    return 0;
}

static pid_t get_frontmost_window_owner_pid(void) {
    CFArrayRef window_list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!window_list) return 0;

    pid_t result_pid = 0;
    CFIndex count = CFArrayGetCount(window_list);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(window_list, i);
        CFNumberRef layer_num = (CFNumberRef)CFDictionaryGetValue(entry, kCGWindowLayer);
        int layer = -1;
        if (layer_num) CFNumberGetValue(layer_num, kCFNumberIntType, &layer);
        if (layer != 0) continue;

        CFNumberRef pid_num = (CFNumberRef)CFDictionaryGetValue(entry, kCGWindowOwnerPID);
        if (!pid_num) continue;
        int pid_val = 0;
        CFNumberGetValue(pid_num, kCFNumberIntType, &pid_val);
        result_pid = (pid_t)pid_val;
        break;
    }
    CFRelease(window_list);
    return result_pid;
}

static int find_live_pids_under_path(const char *path_substring, pid_t *candidate_pids, int max_count) {
    int found = 0;
    int num_pids = proc_listallpids(NULL, 0);
    if (num_pids <= 0) return 0;
    pid_t *all_pids = malloc(sizeof(pid_t) * (size_t)(num_pids + 64));
    if (!all_pids) return 0;
    num_pids = proc_listallpids(all_pids, (int)(sizeof(pid_t) * (size_t)(num_pids + 64)));

    for (int i = 0; i < num_pids && found < max_count; i++) {
        char path_buf[1024];
        if (proc_pidpath(all_pids[i], path_buf, sizeof(path_buf)) <= 0) continue;
        if (strstr(path_buf, path_substring) != NULL)
            candidate_pids[found++] = all_pids[i];
    }
    free(all_pids);
    return found;
}

static int get_auth_candidate_pids(pid_t *candidate_pids, int max_count) {
    if (max_count < 1) return 0;
    int count = 0;

    pid_t frontmost = get_frontmost_window_owner_pid();
    if (frontmost != 0) {
        candidate_pids[count++] = frontmost;

        char name_buf[256];
        if (count < max_count && get_process_name(frontmost, name_buf, sizeof(name_buf)) == 0 &&
            (strcmp(name_buf, "System Settings") == 0 || strcmp(name_buf, "System Preferences") == 0)) {
            pid_t ext_pids[8];
            int ext_count = find_live_pids_under_path("System Settings.app/Contents/PlugIns/", ext_pids, 8);
            if (ext_count == 0)
                ext_count = find_live_pids_under_path("System Preferences.app/Contents/PlugIns/", ext_pids, 8);
            for (int i = 0; i < ext_count && count < max_count; i++)
                candidate_pids[count++] = ext_pids[i];
        }
    }

    if (count < max_count) {
        AXUIElementRef system_wide = AXUIElementCreateSystemWide();
        AXUIElementRef focused_app = NULL;
        AXError err = AXUIElementCopyAttributeValue(system_wide, kAXFocusedApplicationAttribute,
                                                    (CFTypeRef *)&focused_app);
        CFRelease(system_wide);

        if (err == kAXErrorSuccess && focused_app) {
            pid_t focused_pid = 0;
            AXUIElementGetPid(focused_app, &focused_pid);
            CFRelease(focused_app);

            if (focused_pid != 0) {
                bool already_listed = false;
                for (int i = 0; i < count; i++) {
                    if (candidate_pids[i] == focused_pid) { already_listed = true; break; }
                }
                if (!already_listed) candidate_pids[count++] = focused_pid;
            }
        }
    }
    return count;
}

static bool is_system_auth_process(const char *name, const char *path) {
    static const char *allowlist[] = {
        "SecurityAgent", "authorizationhost", "coreauthd",
        "System Settings", "System Preferences", "loginwindow",
        "Passwords", "coreautha"
    };
    for (size_t i = 0; i < sizeof(allowlist) / sizeof(allowlist[0]); i++) {
        if (strcmp(name, allowlist[i]) == 0) return true;
    }
    if (path && (strstr(path, "/System Settings.app/Contents/PlugIns/") != NULL ||
                 strstr(path, "/System Preferences.app/Contents/PlugIns/") != NULL)) {
        return true;
    }
    return false;
}

static AXUIElementRef find_secure_text_field(AXUIElementRef element, int depth, int *budget) {
    if (!element || depth <= 0 || *budget <= 0) return NULL;
    (*budget)--;

    CFStringRef subrole = NULL, role = NULL;
    AXUIElementCopyAttributeValue(element, kAXSubroleAttribute, (CFTypeRef *)&subrole);
    bool is_secure = subrole && CFStringCompare(subrole, CFSTR("AXSecureTextField"), 0) == kCFCompareEqualTo;
    if (subrole) CFRelease(subrole);
    if (!is_secure) {
        AXUIElementCopyAttributeValue(element, kAXRoleAttribute, (CFTypeRef *)&role);
        is_secure = role && CFStringCompare(role, CFSTR("AXSecureTextField"), 0) == kCFCompareEqualTo;
        if (role) CFRelease(role);
    }
    if (is_secure) {
        CFRetain(element);
        return element;
    }

    CFArrayRef children = NULL;
    if (AXUIElementCopyAttributeValue(element, kAXChildrenAttribute, (CFTypeRef *)&children) != kAXErrorSuccess || !children)
        return NULL;

    CFIndex count = CFArrayGetCount(children);
    AXUIElementRef found = NULL;
    for (CFIndex i = 0; i < count && !found && *budget > 0; i++) {
        AXUIElementRef child = (AXUIElementRef)CFArrayGetValueAtIndex(children, i);
        found = find_secure_text_field(child, depth - 1, budget);
    }
    CFRelease(children);
    return found;
}

static void get_focused_element_full(AXUIElementRef focused_app, bool allow_expensive_fallback,
                                     CFStringRef *out_role, CFStringRef *out_subrole,
                                     CFStringRef *out_value, AXUIElementRef *out_element) {
    *out_role = NULL;
    *out_subrole = NULL;
    *out_value = NULL;
    *out_element = NULL;
    if (!focused_app) return;

    AXUIElementRef focused_window = NULL;
    if (AXUIElementCopyAttributeValue(focused_app, kAXFocusedWindowAttribute,
                                      (CFTypeRef *)&focused_window) != kAXErrorSuccess || !focused_window)
        return;

    AXUIElementRef focused_element = NULL;
    AXError err = AXUIElementCopyAttributeValue(focused_window, kAXFocusedUIElementAttribute,
                                                (CFTypeRef *)&focused_element);

    if ((err != kAXErrorSuccess || !focused_element) && allow_expensive_fallback) {
        int budget = 500;
        focused_element = find_secure_text_field(focused_window, 8, &budget);
    }
    CFRelease(focused_window);
    if (!focused_element) return;

    AXUIElementCopyAttributeValue(focused_element, kAXRoleAttribute, (CFTypeRef *)out_role);
    AXUIElementCopyAttributeValue(focused_element, kAXSubroleAttribute, (CFTypeRef *)out_subrole);
    AXUIElementCopyAttributeValue(focused_element, kAXValueAttribute, (CFTypeRef *)out_value);
    *out_element = focused_element;
}

/* ------------------------------------------------------------------ *
 * Episode data loader: mounts encrypted volume once for password +
 * all enrolled Goodix templates (fingers directory .dat files).
 * ------------------------------------------------------------------ */

static void clear_episode_secrets(void) {
    pthread_mutex_lock(&g_ep_lock);
    memset(g_cached_password, 0, sizeof(g_cached_password));
    g_cached_password_valid = 0;
    memset(g_gallery, 0, sizeof(g_gallery));
    memset(g_gallery_labels, 0, sizeof(g_gallery_labels));
    g_gallery_count = 0;
    pthread_mutex_unlock(&g_ep_lock);
    atomic_store(&g_episode_data_ready, false);
}

static int load_episode_data(void) {
    char mount_path[PATH_MAX];
    if (mount_template_volume(mount_path, sizeof(mount_path)) != 0) {
        fprintf(stderr, "Could not mount template volume.\n");
        return -1;
    }

    char pw_buf[MAX_PASSWORD_LEN + 1];
    memset(pw_buf, 0, sizeof(pw_buf));
    int pw_valid = 0;

    char password_path[PATH_MAX];
    snprintf(password_path, sizeof(password_path), "%s/%s", mount_path, PASSWORD_FILENAME);
    FILE *pf = fopen(password_path, "r");
    if (pf) {
        size_t n = fread(pw_buf, 1, MAX_PASSWORD_LEN, pf);
        pw_buf[n] = '\0';
        fclose(pf);
        pw_valid = 1;
    } else {
        fprintf(stderr, "No stored password found (run hack-touchid-store-password.sh first).\n");
    }

    goodix_template_t *tmp_gal = (goodix_template_t *)calloc(MAX_GALLERY_TEMPLATES, sizeof(*tmp_gal));
    char (*tmp_lbl)[64] = calloc(MAX_GALLERY_TEMPLATES, sizeof(*tmp_lbl));
    int total = 0;

    if (tmp_gal && tmp_lbl) {
        char fingers_dir[PATH_MAX];
        snprintf(fingers_dir, sizeof(fingers_dir), "%s/%s", mount_path, FINGERS_DIRNAME);
        DIR *dir = opendir(fingers_dir);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL && total < MAX_GALLERY_TEMPLATES) {
                size_t namelen = strlen(ent->d_name);
                if (namelen < 5 || strcmp(ent->d_name + namelen - 4, ".dat") != 0)
                    continue;
                char fpath[PATH_MAX];
                snprintf(fpath, sizeof(fpath), "%s/%s", fingers_dir, ent->d_name);
                int space = MAX_GALLERY_TEMPLATES - total;
                if (space > MAX_TEMPLATES_PER_FING) space = MAX_TEMPLATES_PER_FING;
                int loaded = 0;
                if (goodix_match_load_templates(fpath, &tmp_gal[total], space, &loaded) == 0 && loaded > 0) {
                    char label[64];
                    size_t lbl_len = namelen - 4;
                    if (lbl_len >= sizeof(label)) lbl_len = sizeof(label) - 1;
                    memcpy(label, ent->d_name, lbl_len);
                    label[lbl_len] = '\0';
                    for (int k = 0; k < loaded; k++)
                        snprintf(tmp_lbl[total + k], sizeof(tmp_lbl[total + k]), "%s", label);
                    total += loaded;
                }
            }
            closedir(dir);
        }
    }

    unmount_template_volume();

    pthread_mutex_lock(&g_ep_lock);
    memcpy(g_cached_password, pw_buf, sizeof(g_cached_password));
    g_cached_password_valid = pw_valid;
    if (tmp_gal && tmp_lbl && total > 0) {
        memcpy(g_gallery, tmp_gal, (size_t)total * sizeof(goodix_template_t));
        memcpy(g_gallery_labels, tmp_lbl, (size_t)total * sizeof(g_gallery_labels[0]));
        g_gallery_count = total;
    } else {
        g_gallery_count = 0;
    }
    pthread_mutex_unlock(&g_ep_lock);

    memset(pw_buf, 0, sizeof(pw_buf));
    free(tmp_gal);
    free(tmp_lbl);

    print_timestamp();
    printf("Loaded %d Goodix template(s), password=%s.\n", total, pw_valid ? "ready" : "missing");
    return total > 0 ? 0 : -1;
}

static void *load_episode_thread_main(void *arg) {
    (void)arg;
    load_episode_data();
    atomic_store(&g_episode_data_ready, true);
    return NULL;
}

/* ------------------------------------------------------------------ *
 * Episode transitions & padlock poll callback
 * ------------------------------------------------------------------ */

static void arm_polling_for_trigger(trigger_source_t source, pid_t target_pid,
                                    AXUIElementRef secure_field, const char *label);

static void on_screen_locked(void) {
    if (atomic_load(&g_state) != STATE_IDLE) return;
    atomic_store(&g_lock_screen_since_ms, monotonic_ms());
    arm_polling_for_trigger(TRIGGER_LOCK_SCREEN, 0, NULL, "Screen lock");
}

static void on_screen_unlocked(void) {
    vfs5011_notify_swipe_cancelled();
    atomic_store(&g_state, STATE_IDLE);
    atomic_store(&g_trigger_source, TRIGGER_NONE);
    atomic_store(&g_lock_screen_since_ms, 0);
    atomic_store(&g_failed_touches, 0);
    if (g_trigger_secure_field) { CFRelease(g_trigger_secure_field); g_trigger_secure_field = NULL; }
    clear_episode_secrets();

    print_timestamp();
    printf("Screen UNLOCKED -> entering IDLE state.\n");
}

static void arm_polling_for_trigger(trigger_source_t source, pid_t target_pid,
                                    AXUIElementRef secure_field, const char *label) {
    if (!vfs5011_scanning_is_enabled()) {
        print_timestamp();
        printf("%s detected, but scanning is paused -- staying IDLE.\n", label);
        if (secure_field) CFRelease(secure_field);
        return;
    }
    if (yield_is_active()) {
        print_timestamp();
        printf("%s detected, but the client has the sensor -- staying IDLE.\n", label);
        if (secure_field) CFRelease(secure_field);
        return;
    }
    if (!goodix_sensor_is_present()) {
        print_timestamp();
        printf("%s detected, but no Goodix HTK32 sensor found -- staying IDLE.\n", label);
        if (secure_field) CFRelease(secure_field);
        return;
    }

    g_trigger_target_pid = target_pid;
    if (g_trigger_secure_field) { CFRelease(g_trigger_secure_field); g_trigger_secure_field = NULL; }
    g_trigger_secure_field = secure_field;
    atomic_store(&g_trigger_source, source);

    atomic_store(&g_episode_data_ready, false);
    atomic_store(&g_failed_touches, 0);
    atomic_store(&g_state, STATE_POLLING);
    wake_polling_thread();
    print_timestamp();
    printf("%s detected -> entering POLLING state, loading templates & password...\n", label);
    vfs5011_notify_swipe_requested();

    pthread_t loader_thread;
    if (pthread_create(&loader_thread, NULL, load_episode_thread_main, NULL) != 0) {
        print_timestamp();
        printf("Could not start episode loader thread -- staying IDLE.\n");
        atomic_store(&g_state, STATE_IDLE);
        atomic_store(&g_trigger_source, TRIGGER_NONE);
        if (g_trigger_secure_field) { CFRelease(g_trigger_secure_field); g_trigger_secure_field = NULL; }
        vfs5011_notify_swipe_cancelled();
        return;
    }
    pthread_detach(loader_thread);
}

static atomic_bool g_padlock_prompt_already_armed = false;

static void auth_prompt_poll_callback(CFRunLoopTimerRef timer, void *info) {
    (void)timer; (void)info;
    int st = atomic_load(&g_state);

    static int not_locked_ticks = 0;
    if (st == STATE_POLLING && atomic_load(&g_trigger_source) == TRIGGER_LOCK_SCREEN) {
        if (!screen_is_locked_now()) {
            if (++not_locked_ticks >= 10) {
                not_locked_ticks = 0;
                print_timestamp();
                printf("Lock-screen episode but screen is not locked -> treating as unlocked.\n");
                on_screen_unlocked();
            }
        } else {
            not_locked_ticks = 0;
        }
        return;
    }
    not_locked_ticks = 0;

    if (st != STATE_IDLE) return;

    pid_t candidates[8];
    int candidate_count = get_auth_candidate_pids(candidates, 8);
    if (candidate_count == 0) {
        atomic_store(&g_padlock_prompt_already_armed, false);
        return;
    }

    for (int i = 0; i < candidate_count; i++) {
        pid_t pid = candidates[i];
        char proc_name_buf[256];
        char proc_path_buf[1024];
        bool got_name = get_process_name(pid, proc_name_buf, sizeof(proc_name_buf)) == 0;
        bool got_path = get_process_path(pid, proc_path_buf, sizeof(proc_path_buf)) == 0;
        if (!got_name || !is_system_auth_process(proc_name_buf, got_path ? proc_path_buf : NULL))
            continue;

        AXUIElementRef app = AXUIElementCreateApplication(pid);
        CFStringRef role = NULL, subrole = NULL, value = NULL;
        AXUIElementRef focused_element = NULL;
        get_focused_element_full(app, true, &role, &subrole, &value, &focused_element);
        CFRelease(app);

        bool is_secure_field =
            (subrole && CFStringCompare(subrole, CFSTR("AXSecureTextField"), 0) == kCFCompareEqualTo) ||
            (role && CFStringCompare(role, CFSTR("AXSecureTextField"), 0) == kCFCompareEqualTo);

        if (role) CFRelease(role);
        if (subrole) CFRelease(subrole);
        if (value) CFRelease(value);

        if (!is_secure_field) {
            if (focused_element) CFRelease(focused_element);
            continue;
        }

        if (!atomic_load(&g_padlock_prompt_already_armed)) {
            atomic_store(&g_padlock_prompt_already_armed, true);
            arm_polling_for_trigger(TRIGGER_PADLOCK, pid, focused_element, "System auth padlock");
        } else if (focused_element) {
            CFRelease(focused_element);
        }
        return;
    }

    atomic_store(&g_padlock_prompt_already_armed, false);
}

static void notification_callback(CFNotificationCenterRef center,
                                  void *observer,
                                  CFStringRef name,
                                  const void *object,
                                  CFDictionaryRef userInfo) {
    (void)center; (void)observer; (void)object; (void)userInfo;
    if (CFStringCompare(name, CFSTR("com.apple.screenIsLocked"), 0) == kCFCompareEqualTo) {
        on_screen_locked();
    } else if (CFStringCompare(name, CFSTR("com.apple.screenIsUnlocked"), 0) == kCFCompareEqualTo) {
        on_screen_unlocked();
    }
}

/* ------------------------------------------------------------------ *
 * Polling thread
 * ------------------------------------------------------------------ */

static void abandon_episode(const char *why) {
    trigger_source_t src = atomic_load(&g_trigger_source);
    print_timestamp();
    printf("%s\n", why);
    if (src == TRIGGER_PAM)
        pam_notify_client("FAIL\n", true);
    atomic_store(&g_trigger_source, TRIGGER_NONE);
    atomic_store(&g_failed_touches, 0);
    if (g_trigger_secure_field) { CFRelease(g_trigger_secure_field); g_trigger_secure_field = NULL; }
    atomic_store(&g_state, STATE_IDLE);
    clear_episode_secrets();
    vfs5011_notify_swipe_cancelled();
}

static void handle_match(const char *label, int score) {
    trigger_source_t source = atomic_load(&g_trigger_source);

    /* PAM authentication: report verdict over socket, never type anything. */
    if (source == TRIGGER_PAM) {
        print_timestamp();
        printf("PAM MATCH (\"%s\", score=%d >= %d) -> granting sudo.\n",
               label, score, GOODIX_MATCH_DEFAULT_THRESHOLD);
        play_success_sound();
        vfs5011_episode_matched();
        vfs5011_notify_swipe_success();
        pam_notify_client("OK\n", true);
        atomic_store(&g_trigger_source, TRIGGER_NONE);
        atomic_store(&g_state, STATE_IDLE);
        clear_episode_secrets();
        return;
    }

    char password_snapshot[MAX_PASSWORD_LEN + 1];
    int password_valid_snapshot = 0;

    pthread_mutex_lock(&g_ep_lock);
    password_valid_snapshot = g_cached_password_valid;
    memcpy(password_snapshot, g_cached_password, sizeof(password_snapshot));
    pthread_mutex_unlock(&g_ep_lock);

    print_timestamp();
    printf("MATCH (\"%s\", score=%d >= %d) -- checking focus before typing...\n",
           label, score, GOODIX_MATCH_DEFAULT_THRESHOLD);

    bool ok_to_type = true;

    if (source == TRIGGER_PADLOCK) {
        AXUIElementRef target_app = AXUIElementCreateApplication(g_trigger_target_pid);
        CFStringRef role = NULL, subrole = NULL, value = NULL;
        AXUIElementRef elem = NULL;
        get_focused_element_full(target_app, true, &role, &subrole, &value, &elem);
        CFRelease(target_app);
        bool still_secure =
            (subrole && CFStringCompare(subrole, CFSTR("AXSecureTextField"), 0) == kCFCompareEqualTo) ||
            (role && CFStringCompare(role, CFSTR("AXSecureTextField"), 0) == kCFCompareEqualTo);
        if (role) CFRelease(role);
        if (subrole) CFRelease(subrole);
        if (value) CFRelease(value);
        if (elem) CFRelease(elem);

        if (!still_secure) {
            ok_to_type = false;
            print_timestamp();
            printf("ABORTED -- focus moved away from the padlock window. Not typing.\n");
        }
    }

    if (ok_to_type) play_success_sound();

    if (ok_to_type && source == TRIGGER_PADLOCK && g_trigger_secure_field) {
        AXUIElementSetAttributeValue(g_trigger_secure_field, kAXFocusedAttribute, kCFBooleanTrue);
        usleep(50000);
    }

    if (ok_to_type && password_valid_snapshot && source == TRIGGER_LOCK_SCREEN) {
        wait_for_lock_screen_settle();
        if (atomic_load(&g_state) != STATE_POLLING) ok_to_type = false;
    }

    if (ok_to_type && password_valid_snapshot) {
        vfs5011_episode_matched();
        type_password_and_enter(password_snapshot);
        print_timestamp();
        printf("Typed.\n");
        vfs5011_notify_swipe_success();
    } else if (ok_to_type) {
        print_timestamp();
        printf("Match succeeded but no stored password was available -- cannot auto-type.\n");
    }

    if (g_trigger_secure_field) { CFRelease(g_trigger_secure_field); g_trigger_secure_field = NULL; }
    atomic_store(&g_trigger_source, TRIGGER_NONE);
    atomic_store(&g_state, STATE_IDLE);
    clear_episode_secrets();
    memset(password_snapshot, 0, sizeof(password_snapshot));
}

static void handle_no_match(int score) {
    play_failure_sound();
    trigger_source_t source = atomic_load(&g_trigger_source);
    int limit = (source == TRIGGER_PAM) ? MAX_PAM_FAILED_TOUCHES : MAX_FAILED_TOUCHES;
    int fails = atomic_fetch_add(&g_failed_touches, 1) + 1;
    if (fails >= limit) {
        print_timestamp();
        printf("Touch failed %d times in a row (last score=%d) -> giving up, use password.\n",
               fails, score);
        if (source == TRIGGER_PAM)
            pam_notify_client("FAIL\n", true);
        if (g_trigger_secure_field) { CFRelease(g_trigger_secure_field); g_trigger_secure_field = NULL; }
        atomic_store(&g_trigger_source, TRIGGER_NONE);
        atomic_store(&g_failed_touches, 0);
        atomic_store(&g_state, STATE_IDLE);
        clear_episode_secrets();
        vfs5011_notify_swipe_lockout();
    } else {
        print_timestamp();
        printf("Touch not recognised (score=%d < %d; %d of %d).\n",
               score, GOODIX_MATCH_DEFAULT_THRESHOLD, fails, limit);
        if (source == TRIGGER_PAM)
            pam_notify_client("RETRY\n", false);
        vfs5011_notify_swipe_failed();
    }
}

static bool wake_settled(void) {
    long long now = monotonic_ms();
    if (now >= atomic_load(&g_wake_settle_until)) return true;
    if (now < atomic_load(&g_wake_floor_until)) return false;
    if (!goodix_sensor_is_present()) return false;
    atomic_store(&g_wake_settle_until, now);
    print_timestamp();
    printf("Goodix sensor is back on USB, opening session early.\n");
    return true;
}

static void *polling_thread_main(void *arg) {
    (void)arg;
    goodix_dev_t dev;
    memset(&dev, 0, sizeof(dev));
    bool session_open = false;
    int open_failures = 0;
    int error_streak = 0;
    int lock_retries = 0;
    long long warm_retry_after_ms = 0;

    while (atomic_load(&g_running)) {
        if (atomic_exchange(&g_session_flush, false) && session_open) {
            goodix_dev_close(&dev);
            session_open = false;
            print_timestamp();
            printf("Sensor session dropped because of sleep or wake.\n");
        }

        bool must_release = yield_is_active() || atomic_load(&g_sleeping) || !wake_settled();
        if (must_release && session_open) {
            goodix_dev_close(&dev);
            session_open = false;
        }
        atomic_store(&g_session_held, session_open);

        if (!session_open && atomic_exchange(&g_yield_ack_pending, false))
            vfs5011_notify_yield_ready();

        if (must_release) {
            open_failures = 0;
            error_streak = 0;
            lock_retries = 0;
            sleep_interruptible_ms(200);
            continue;
        }

        int st = atomic_load(&g_state);

        /* Keep a warm GTLS session while idle (sensor is in sleep mode with EC
         * powered off) so lock screen, padlock, and sudo can arm FDT immediately
         * without paying ~1.2 s for USB open + GTLS handshake + config upload. */
        if (!session_open && st == STATE_IDLE) {
            long long now = monotonic_ms();
            if (now >= warm_retry_after_ms && goodix_sensor_is_present()) {
                if (goodix_dev_open(&dev, 0) == 0 &&
                    goodix_handshake(&dev, 1) == 0 &&
                    goodix_init_sensor(&dev) == 0) {
                    goodix_dev_set_abort_cb(&dev, abort_wait_cb);
                    session_open = true;
                    atomic_store(&g_session_held, true);
                    print_timestamp();
                    printf("Warm Goodix GTLS session ready (sensor asleep).\n");
                } else {
                    goodix_dev_close(&dev);
                    warm_retry_after_ms = now + 5000;
                }
            }
            if (atomic_load(&g_state) == STATE_IDLE) {
                sleep_interruptible_ms(250);
                continue;
            }
            st = atomic_load(&g_state);
        }

        if (st != STATE_POLLING) {
            open_failures = 0;
            error_streak = 0;
            lock_retries = 0;
            sleep_interruptible_ms(250);
            continue;
        }

        if (!session_open) {
            if (goodix_dev_open(&dev, 0) == 0 &&
                goodix_handshake(&dev, 1) == 0 &&
                goodix_init_sensor(&dev) == 0) {
                goodix_dev_set_abort_cb(&dev, abort_wait_cb);
                session_open = true;
                atomic_store(&g_session_held, true);
                open_failures = 0;
                lock_retries = 0;
            } else {
                goodix_dev_close(&dev);
                if (atomic_load(&g_trigger_source) == TRIGGER_LOCK_SCREEN) {
                    lock_retries++;
                    if (lock_retries <= 3 || lock_retries % 15 == 0) {
                        print_timestamp();
                        printf("Could not open Goodix session for lock screen (attempt %d), retrying...\n",
                               lock_retries);
                    }
                    sleep_interruptible_ms(2000);
                } else if (++open_failures >= MAX_OPEN_FAILURES) {
                    abandon_episode("Could not open Goodix session several times in a row. Staying IDLE.");
                } else {
                    print_timestamp();
                    printf("Could not open Goodix session (attempt %d of %d), retrying...\n",
                           open_failures, MAX_OPEN_FAILURES);
                    sleep_interruptible_ms(1000);
                }
                continue;
            }
        }

        long long t_arm = monotonic_ms();
        uint8_t *img8 = NULL;
        double clipped = 0.0;
        /* wait_up=0: match and unlock immediately while the finger is still
         * down; only wait for lift if this touch does not match and we retry. */
        int r = goodix_agent_wait_capture(&dev, 30000, /*wait_up=*/0, &img8, &clipped);

        if (r == GOODIX_WAIT_CAPTURED && img8) {
            long long t_cap = monotonic_ms();
            error_streak = 0;

            /* Extract SIFT keypoints immediately so it overlaps with any
             * still-finishing background template volume mount. */
            goodix_template_t probe;
            int kp = goodix_match_extract(img8, GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT, &probe);
            free(img8);
            img8 = NULL;
            long long t_ext = monotonic_ms();

            /* Wait for background volume load if still running (10 ms poll). */
            for (int i = 0; i < 1000 && !atomic_load(&g_episode_data_ready) &&
                            atomic_load(&g_state) == STATE_POLLING; i++)
                usleep(10000);

            if (atomic_load(&g_state) != STATE_POLLING)
                continue;

            int best_score = 0;
            int best_idx = -1;
            int gal_count = 0;
            char best_label[64] = "unknown";

            pthread_mutex_lock(&g_ep_lock);
            gal_count = g_gallery_count;
            if (gal_count > 0 && kp > 0) {
                best_score = goodix_match_find(&probe, g_gallery, gal_count,
                                               GOODIX_MATCH_DEFAULT_THRESHOLD, &best_idx);
                if (best_idx >= 0 && best_idx < gal_count)
                    snprintf(best_label, sizeof(best_label), "%s", g_gallery_labels[best_idx]);
            }
            pthread_mutex_unlock(&g_ep_lock);
            long long t_match = monotonic_ms();

            print_timestamp();
            printf("Timing: wait+cap=%lldms extract=%lldms match=%lldms (kp=%d)\n",
                   t_cap - t_arm, t_ext - t_cap, t_match - t_ext, kp);

            if (gal_count == 0) {
                abandon_episode("No Goodix fingerprints enrolled -- enroll one with [1] Enroll first. Staying IDLE.");
                continue;
            }

            if (best_score >= GOODIX_MATCH_DEFAULT_THRESHOLD) {
                handle_match(best_label, best_score);
            } else {
                handle_no_match(best_score);
                if (atomic_load(&g_state) == STATE_POLLING)
                    goodix_agent_wait_lift(&dev, 10000);
            }
        } else if (r == GOODIX_WAIT_TIMEOUT) {
            error_streak = 0;
        } else if (r == GOODIX_WAIT_ABORTED) {
            /* Keep warm session if only the episode ended; drop on yield/sleep. */
            if (yield_is_active() || atomic_load(&g_sleeping) || atomic_load(&g_session_flush)) {
                goodix_dev_close(&dev);
                session_open = false;
                atomic_store(&g_session_held, false);
            }
        } else {
            goodix_dev_close(&dev);
            session_open = false;
            atomic_store(&g_session_held, false);
            if (++error_streak >= MAX_OPEN_FAILURES) {
                abandon_episode("Goodix sensor kept returning errors. Staying IDLE.");
                error_streak = 0;
            } else {
                sleep_interruptible_ms(500);
            }
        }
    }

    if (session_open) goodix_dev_close(&dev);
    return NULL;
}

/* ------------------------------------------------------------------ *
 * PAM Unix socket server (for sudo via /usr/local/lib/pam/pam_goodix.so)
 * ------------------------------------------------------------------ */

static bool pam_user_matches_console(const char *req_user) {
    if (!req_user || !req_user[0]) return false;
    struct stat st;
    if (stat("/dev/console", &st) != 0) return false;
    struct passwd *pw = getpwuid(st.st_uid);
    if (!pw || !pw->pw_name) return false;
    return strcmp(req_user, pw->pw_name) == 0;
}

static void *pam_server_thread_main(void *arg) {
    (void)arg;
    unlink(GOODIX_PAM_SOCKET_PATH);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        fprintf(stderr, "PAM server: socket() failed: %s\n", strerror(errno));
        return NULL;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", GOODIX_PAM_SOCKET_PATH);

    mode_t old_umask = umask(0177);
    int bind_rc = bind(srv, (struct sockaddr *)&addr, sizeof(addr));
    umask(old_umask);
    if (bind_rc != 0) {
        fprintf(stderr, "PAM server: bind(%s) failed: %s\n",
                GOODIX_PAM_SOCKET_PATH, strerror(errno));
        close(srv);
        return NULL;
    }
    chmod(GOODIX_PAM_SOCKET_PATH, 0600);

    if (listen(srv, 4) != 0) {
        fprintf(stderr, "PAM server: listen() failed: %s\n", strerror(errno));
        close(srv);
        unlink(GOODIX_PAM_SOCKET_PATH);
        return NULL;
    }

    printf("PAM socket ready (%s), sudo fingerprint auth available.\n",
           GOODIX_PAM_SOCKET_PATH);

    while (atomic_load(&g_running)) {
        struct pollfd pfd = { srv, POLLIN, 0 };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) continue;

        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;

        /* Require root peer (sudo/su run setuid root). */
        uid_t peer_uid = (uid_t)-1;
        gid_t peer_gid = (gid_t)-1;
        if (getpeereid(fd, &peer_uid, &peer_gid) != 0 || peer_uid != 0) {
            const char *msg = "FAIL\n";
            ssize_t w = write(fd, msg, strlen(msg));
            (void)w;
            close(fd);
            continue;
        }

        /* Read "AUTH <username>\n" within 2 s. */
        struct pollfd rfd = { fd, POLLIN, 0 };
        char req[128] = {0};
        if (poll(&rfd, 1, 2000) <= 0 ||
            read(fd, req, sizeof(req) - 1) <= 0 ||
            strncmp(req, "AUTH ", 5) != 0) {
            const char *msg = "FAIL\n";
            ssize_t w = write(fd, msg, strlen(msg));
            (void)w;
            close(fd);
            continue;
        }
        req[strcspn(req, "\r\n")] = '\0';
        const char *req_user = req + 5;

        if (!pam_user_matches_console(req_user)) {
            print_timestamp();
            printf("PAM request for \"%s\" rejected (does not match console user).\n", req_user);
            const char *msg = "FAIL\n";
            ssize_t w = write(fd, msg, strlen(msg));
            (void)w;
            close(fd);
            continue;
        }

        if (atomic_load(&g_state) != STATE_IDLE || screen_is_locked_now() ||
            yield_is_active() || !vfs5011_scanning_is_enabled() ||
            !goodix_sensor_is_present()) {
            const char *msg = "BUSY\n";
            ssize_t w = write(fd, msg, strlen(msg));
            (void)w;
            close(fd);
            continue;
        }

        pthread_mutex_lock(&g_pam_lock);
        g_pam_client_fd = fd;
        pthread_mutex_unlock(&g_pam_lock);
        atomic_store(&g_pam_abort, false);

        arm_polling_for_trigger(TRIGGER_PAM, 0, NULL, "PAM request (sudo)");
        if (atomic_load(&g_state) != STATE_POLLING) {
            pam_notify_client("FAIL\n", true);
            continue;
        }
        pam_notify_client("READY\n", false);

        /* Watch the client socket for Ctrl-C / timeout disconnect while the
         * polling thread handles capture + matching. */
        for (;;) {
            pthread_mutex_lock(&g_pam_lock);
            int cur_fd = g_pam_client_fd;
            pthread_mutex_unlock(&g_pam_lock);
            if (cur_fd < 0 || !atomic_load(&g_running)) break;

            struct pollfd cfd = { cur_fd, POLLIN, 0 };
            int cr = poll(&cfd, 1, 200);
            if (cr > 0 && (cfd.revents & (POLLHUP | POLLERR | POLLIN))) {
                char probe_buf[8];
                ssize_t n = recv(cur_fd, probe_buf, sizeof(probe_buf), MSG_PEEK | MSG_DONTWAIT);
                if (n <= 0) {
                    atomic_store(&g_pam_abort, true);
                    pthread_mutex_lock(&g_pam_lock);
                    if (g_pam_client_fd == cur_fd) {
                        close(g_pam_client_fd);
                        g_pam_client_fd = -1;
                    }
                    pthread_mutex_unlock(&g_pam_lock);
                    if (atomic_load(&g_trigger_source) == TRIGGER_PAM &&
                        atomic_load(&g_state) == STATE_POLLING) {
                        abandon_episode("PAM client disconnected (Ctrl-C or timeout) -> IDLE.");
                    }
                    break;
                }
            }
        }
        atomic_store(&g_pam_abort, false);
    }

    close(srv);
    unlink(GOODIX_PAM_SOCKET_PATH);
    return NULL;
}

/* ------------------------------------------------------------------ *
 * Sleep / wake notifications & OpenCore 1.0.6+ gate
 * ------------------------------------------------------------------ */

static io_connect_t g_pm_root_port = MACH_PORT_NULL;

static void power_callback(void *refcon, io_service_t service, natural_t msg, void *arg) {
    (void)refcon; (void)service;
    switch (msg) {
    case kIOMessageCanSystemSleep:
        IOAllowPowerChange(g_pm_root_port, (long)arg);
        break;
    case kIOMessageSystemWillSleep:
        atomic_store(&g_sleeping, true);
        atomic_store(&g_session_flush, true);
        wake_polling_thread();
        for (int i = 0; i < 30 && atomic_load(&g_session_held); i++) usleep(100000);
        print_timestamp();
        printf("System going to sleep (Goodix session %s).\n",
               atomic_load(&g_session_held) ? "still open" : "closed");
        IOAllowPowerChange(g_pm_root_port, (long)arg);
        break;
    case kIOMessageSystemHasPoweredOn:
        atomic_store(&g_session_flush, true);
        {
            long long woke_at = monotonic_ms();
            atomic_store(&g_wake_floor_until, woke_at + WAKE_SETTLE_MIN_MS);
            atomic_store(&g_wake_settle_until, woke_at + WAKE_SETTLE_MS);
        }
        atomic_store(&g_sleeping, false);
        wake_polling_thread();
        print_timestamp();
        printf("System woke up -> waiting %d to %d ms for Goodix sensor.\n",
               WAKE_SETTLE_MIN_MS, WAKE_SETTLE_MS);
        break;
    default:
        break;
    }
}

#define REQUIRED_OC_VERSION_CODE 106

static bool check_opencore_version_requirement(void) {
    io_registry_entry_t options = IORegistryEntryFromPath(kIOMasterPortDefault, "IODeviceTree:/options");
    if (options == MACH_PORT_NULL) {
        fprintf(stderr, "OpenCore version check FAILED: could not open IODeviceTree:/options. Refusing to run.\n");
        return false;
    }

    CFStringRef key = CFSTR("4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:opencore-version");
    CFTypeRef value = IORegistryEntryCreateCFProperty(options, key, kCFAllocatorDefault, 0);
    IOObjectRelease(options);

    if (!value) {
        fprintf(stderr, "OpenCore version check FAILED: \"opencore-version\" NVRAM variable not found.\n");
        return false;
    }

    char buf[128] = {0};
    bool got_string = false;
    if (CFGetTypeID(value) == CFDataGetTypeID()) {
        CFDataRef data = (CFDataRef)value;
        CFIndex len = CFDataGetLength(data);
        if (len > 0 && (size_t)len < sizeof(buf)) {
            CFDataGetBytes(data, CFRangeMake(0, len), (UInt8 *)buf);
            buf[len] = '\0';
            got_string = true;
        }
    } else if (CFGetTypeID(value) == CFStringGetTypeID()) {
        got_string = CFStringGetCString((CFStringRef)value, buf, sizeof(buf), kCFStringEncodingUTF8);
    }
    CFRelease(value);

    if (!got_string || buf[0] == '\0') {
        fprintf(stderr, "OpenCore version check FAILED: could not read \"opencore-version\".\n");
        return false;
    }

    int found_code = -1;
    size_t buf_len = strlen(buf);
    for (size_t i = 0; i + 4 <= buf_len; i++) {
        if (buf[i] == '-' && isdigit((unsigned char)buf[i + 1]) &&
            isdigit((unsigned char)buf[i + 2]) && isdigit((unsigned char)buf[i + 3]) &&
            (i + 4 == buf_len || buf[i + 4] == '-')) {
            found_code = (buf[i + 1] - '0') * 100 + (buf[i + 2] - '0') * 10 + (buf[i + 3] - '0');
            break;
        }
    }

    if (found_code < 0) {
        fprintf(stderr, "OpenCore version check FAILED: could not parse version from \"%s\".\n", buf);
        return false;
    }

    if (found_code < REQUIRED_OC_VERSION_CODE) {
        fprintf(stderr, "OpenCore v%d.%d.%d detected: Officially not supported, proceed at your own risk.\n",
                found_code / 100, (found_code / 10) % 10, found_code % 10);
        return true;
    }

    printf("OpenCore v%d.%d.%d detected: continue.\n",
           found_code / 100, (found_code / 10) % 10, found_code % 10);
    return true;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        printf("%s\n", HT_AGENT_VERSION);
        return 0;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);

    if (geteuid() != 0) {
        fprintf(stderr, "Root privileges are required to access the USB device -- requesting via sudo...\n");
        char *sudo_argv[3];
        sudo_argv[0] = "sudo";
        sudo_argv[1] = argv[0];
        sudo_argv[2] = NULL;
        execvp("sudo", sudo_argv);
        fprintf(stderr, "Failed to re-exec with sudo: %s\n", strerror(errno));
        return 1;
    }

    init_exec_dir(argv[0]);

    if (!check_opencore_version_requirement()) {
        return 1;
    }

    printf("Goodix HTK32 authentication agent running -- idle until the screen locks.\n");
    printf("Ctrl+C to quit.\n\n");

    if (!goodix_sensor_is_present()) {
        printf("WARNING: No Goodix HTK32 sensor detected on USB. Staying idle until present.\n\n");
    }

    pthread_t poll_thread;
    if (pthread_create(&poll_thread, NULL, polling_thread_main, NULL) != 0) {
        fprintf(stderr, "Failed to start polling thread: %s\n", strerror(errno));
        return 1;
    }

    pthread_t pam_thread;
    if (pthread_create(&pam_thread, NULL, pam_server_thread_main, NULL) != 0) {
        fprintf(stderr, "WARNING: Failed to start PAM socket thread: %s\n", strerror(errno));
    } else {
        pthread_detach(pam_thread);
    }

    CFNotificationCenterRef center = CFNotificationCenterGetDistributedCenter();
    CFNotificationCenterAddObserver(center, NULL, notification_callback,
                                    CFSTR("com.apple.screenIsLocked"), NULL,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);
    CFNotificationCenterAddObserver(center, NULL, notification_callback,
                                    CFSTR("com.apple.screenIsUnlocked"), NULL,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);

    CFRunLoopTimerRef auth_prompt_timer = CFRunLoopTimerCreate(
        NULL, CFAbsoluteTimeGetCurrent(), 0.3, 0, 0,
        auth_prompt_poll_callback, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), auth_prompt_timer, kCFRunLoopDefaultMode);
    printf("Auth-prompt watcher registered (padlock, polling every 300ms).\n");

    IONotificationPortRef pm_port = NULL;
    io_object_t pm_notifier = IO_OBJECT_NULL;
    g_pm_root_port = IORegisterForSystemPower(NULL, &pm_port, power_callback, &pm_notifier);
    if (g_pm_root_port != MACH_PORT_NULL && pm_port) {
        CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(pm_port),
                           kCFRunLoopCommonModes);
        printf("Sleep/wake notifications registered.\n");
    }

    vfs5011_set_yield_handler(on_yield_request);
    vfs5011_menubar_ipc_init();

    CFRunLoopRun();

    atomic_store(&g_running, 0);
    pthread_join(poll_thread, NULL);
    return 0;
}
