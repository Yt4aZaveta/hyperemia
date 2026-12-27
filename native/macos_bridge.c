#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libproc.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

/* UI window hooks implemented in ui_window.c */
extern void bl_ui_set_live_engine(void *engine_ctx);
extern void bl_ui_open_window(void);
extern void bl_ui_notify_reloaded(void);
extern void bl_ui_on_recorded_key(uint16_t key_code, uint16_t mods);
extern void bl_ui_on_recorded_cancel(void);
extern void bl_ui_on_recorded_clear(void);

/* Exported from Blood (main.blood) */
extern int32_t bl_blood_reload_config(void *engine_state);

int32_t bl_notify_running_daemon(void) {
    pid_t self_pid = getpid();
    int buf_size = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (buf_size <= 0) return 0;
    pid_t *pids = (pid_t *)malloc((size_t)buf_size);
    if (!pids) return 0;
    int actual = proc_listpids(PROC_ALL_PIDS, 0, pids, buf_size);
    int count = actual / (int)sizeof(pid_t);
    int notified = 0;
    char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
    for (int i = 0; i < count; i++) {
        pid_t p = pids[i];
        if (p <= 0 || p == self_pid) continue;
        if (proc_pidpath(p, pathbuf, sizeof(pathbuf)) <= 0) continue;
        const char *slash = strrchr(pathbuf, '/');
        const char *base = slash ? slash + 1 : pathbuf;
        if (strcmp(base, "Hyperemia") == 0 || strcmp(base, "hyperemia") == 0) {
            if (kill(p, SIGUSR1) == 0) {
                notified++;
            }
        }
    }
    free(pids);
    return notified;
}

int32_t bl_find_running_daemon_pid(void) {
    pid_t self_pid = getpid();
    int buf_size = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (buf_size <= 0) return 0;
    pid_t *pids = (pid_t *)malloc((size_t)buf_size);
    if (!pids) return 0;
    int actual = proc_listpids(PROC_ALL_PIDS, 0, pids, buf_size);
    int count = actual / (int)sizeof(pid_t);
    int32_t found = 0;
    char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
    for (int i = 0; i < count; i++) {
        pid_t p = pids[i];
        if (p <= 0 || p == self_pid) continue;
        if (proc_pidpath(p, pathbuf, sizeof(pathbuf)) <= 0) continue;
        const char *slash = strrchr(pathbuf, '/');
        const char *base = slash ? slash + 1 : pathbuf;
        if (strcmp(base, "Hyperemia") == 0 || strcmp(base, "hyperemia") == 0) {
            found = (int32_t)p;
            break;
        }
    }
    free(pids);
    return found;
}

static volatile bool g_recording_shortcut = false;

void bl_set_recording(bool on) {
    g_recording_shortcut = on;
}

bool bl_is_recording(void) {
    return g_recording_shortcut;
}

/* Synthetic event tag ("BLDH") so the tap ignores its own generated events. */
#define BL_SYNTHETIC_TAG 0x424C4448LL

/* USB HID usage IDs (0x700000000 | usage). */
#define BL_HID_CAPSLOCK 0x700000039ULL
#define BL_HID_F18      0x70000006DULL

#define BL_MAX_APPS 128
#define BL_APP_NAME_MAX 512

/* ---------- File logger (~/Library/Logs/hyperemia.log) ---------- */

static FILE *g_log_file = NULL;

static void bl_log_open(void) {
    if (g_log_file) return;
    const char *home = getenv("HOME");
    if (!home) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/Library/Logs/hyperemia.log", home);
    g_log_file = fopen(path, "a");
    if (g_log_file) {
        setvbuf(g_log_file, NULL, _IOLBF, 0);
    }
}

static void bl_log(const char *fmt, ...) {
    bl_log_open();
    if (!g_log_file) return;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm_buf;
    localtime_r(&tv.tv_sec, &tm_buf);
    fprintf(g_log_file, "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
            tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
            tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
            (int)(tv.tv_usec / 1000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log_file, fmt, ap);
    va_end(ap);
    fputc('\n', g_log_file);
    fflush(g_log_file);
}

typedef struct {
    uint32_t event_type;    /* 1 = keyDown, 2 = keyUp, 3 = flagsChanged */
    uint16_t key_code;      /* Physical macOS CGKeyCode (layout-independent) */
    uint8_t  is_autorepeat; /* 1 if keyDown is autorepeat */
    uint8_t  _pad;
    uint64_t flags;         /* Raw CGEventFlags */
    uint64_t now_ms;        /* Monotonic-ish ms timestamp */
} BlEventInput;

typedef struct {
    uint8_t  action;           /* 0 = pass, 1 = suppress, 2 = rewrite */
    uint8_t  as_flags_changed; /* 1 to convert event type to flagsChanged */
    uint8_t  side_effect;      /* 0 = none, 1 = post escape, 2 = toggle capslock */
    uint8_t  _pad;
    uint16_t new_key_code;     /* New keycode when as_flags_changed == 1 */
    uint16_t _pad2;
    uint64_t new_flags;        /* Rewritten CGEventFlags */
    int32_t  launch_index;     /* >= 0 to launch/focus registered app, -1 = none */
    int32_t  _pad3;
} BlEventDecision;

typedef void (*BlEventCallback)(const BlEventInput *in, BlEventDecision *out, void *ctx);

/* Registered app targets (filled from Blood before entering the event loop). */
static char g_apps[BL_MAX_APPS][BL_APP_NAME_MAX];
static int32_t g_app_count = 0;

void bl_clear_apps(void) {
    g_app_count = 0;
    memset(g_apps, 0, sizeof(g_apps));
}

void bl_register_app(int32_t idx, const uint8_t *ptr, size_t len) {
    if (idx < 0 || idx >= BL_MAX_APPS || ptr == NULL) {
        return;
    }
    size_t copy_len = len < (BL_APP_NAME_MAX - 1) ? len : (BL_APP_NAME_MAX - 1);
    memcpy(g_apps[idx], ptr, copy_len);
    g_apps[idx][copy_len] = '\0';
    if (idx + 1 > g_app_count) {
        g_app_count = idx + 1;
    }
}

/* ---------- Accessibility check ---------- */

uint8_t bl_is_accessibility_trusted(uint8_t prompt) {
    if (!prompt) {
        return AXIsProcessTrusted() ? 1 : 0;
    }
    const void *keys[1] = { kAXTrustedCheckOptionPrompt };
    const void *vals[1] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    Boolean trusted = AXIsProcessTrustedWithOptions(opts);
    if (opts) CFRelease(opts);
    return trusted ? 1 : 0;
}

/* ---------- IOKit CapsLock LED/latch control ---------- */

static io_connect_t bl_open_hid_param_connect(void) {
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));
    if (service == IO_OBJECT_NULL) {
        return IO_OBJECT_NULL;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), kIOHIDParamConnectType, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) {
        return IO_OBJECT_NULL;
    }
    return conn;
}

static void bl_set_capslock_state(bool on) {
    io_connect_t conn = bl_open_hid_param_connect();
    if (conn == IO_OBJECT_NULL) return;
    IOHIDSetModifierLockState(conn, kIOHIDCapsLockState, on);
    IOServiceClose(conn);
}

int32_t bl_toggle_capslock(void) {
    io_connect_t conn = bl_open_hid_param_connect();
    if (conn == IO_OBJECT_NULL) return -1;
    bool state = false;
    kern_return_t kr = IOHIDGetModifierLockState(conn, kIOHIDCapsLockState, &state);
    if (kr == KERN_SUCCESS) {
        IOHIDSetModifierLockState(conn, kIOHIDCapsLockState, !state);
    }
    IOServiceClose(conn);
    return kr == KERN_SUCCESS ? 0 : -1;
}

/* ---------- Private IOKit HID UserKeyMapping SPI (same approach as tinycast) ---------- */

typedef void *(*FnCreateSimpleClient)(CFAllocatorRef);
typedef CFArrayRef (*FnCopyServices)(void *);
typedef boolean_t (*FnConformsTo)(void *, uint32_t, uint32_t);
typedef CFTypeRef (*FnCopyProperty)(void *, CFStringRef);
typedef Boolean (*FnSetProperty)(void *, CFStringRef, CFTypeRef);

typedef struct {
    FnCreateSimpleClient create_client;
    FnCopyServices copy_services;
    FnConformsTo conforms_to;
    FnCopyProperty copy_property;
    FnSetProperty set_property;
} HidSpi;

static bool bl_load_hid_spi(HidSpi *spi) {
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!h) return false;
    spi->create_client = (FnCreateSimpleClient)dlsym(h, "IOHIDEventSystemClientCreateSimpleClient");
    spi->copy_services = (FnCopyServices)dlsym(h, "IOHIDEventSystemClientCopyServices");
    spi->conforms_to   = (FnConformsTo)dlsym(h, "IOHIDServiceClientConformsTo");
    spi->copy_property = (FnCopyProperty)dlsym(h, "IOHIDServiceClientCopyProperty");
    spi->set_property  = (FnSetProperty)dlsym(h, "IOHIDServiceClientSetProperty");
    return spi->create_client && spi->copy_services && spi->conforms_to &&
           spi->copy_property && spi->set_property;
}

static bool bl_entry_matches(CFDictionaryRef dict, uint64_t expected_src, bool check_dst, uint64_t expected_dst) {
    CFNumberRef src_num = (CFNumberRef)CFDictionaryGetValue(dict, CFSTR("HIDKeyboardModifierMappingSrc"));
    CFNumberRef dst_num = (CFNumberRef)CFDictionaryGetValue(dict, CFSTR("HIDKeyboardModifierMappingDst"));
    if (!src_num || CFGetTypeID(src_num) != CFNumberGetTypeID()) return false;
    int64_t src = 0, dst = 0;
    CFNumberGetValue(src_num, kCFNumberSInt64Type, &src);
    if ((uint64_t)src != expected_src) return false;
    if (!check_dst) return true;
    if (!dst_num || CFGetTypeID(dst_num) != CFNumberGetTypeID()) return false;
    CFNumberGetValue(dst_num, kCFNumberSInt64Type, &dst);
    return (uint64_t)dst == expected_dst;
}

static CFDictionaryRef bl_make_mapping_entry(uint64_t src_val, uint64_t dst_val) {
    int64_t s = (int64_t)src_val;
    int64_t d = (int64_t)dst_val;
    CFNumberRef src_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &s);
    CFNumberRef dst_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &d);
    const void *keys[2] = { CFSTR("HIDKeyboardModifierMappingSrc"), CFSTR("HIDKeyboardModifierMappingDst") };
    const void *vals[2] = { src_num, dst_num };
    CFDictionaryRef dict = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (src_num) CFRelease(src_num);
    if (dst_num) CFRelease(dst_num);
    return dict;
}

static int32_t bl_apply_capslock_remap(bool enable) {
    HidSpi spi;
    if (!bl_load_hid_spi(&spi)) return -1;

    void *client = spi.create_client(kCFAllocatorDefault);
    if (!client) return -2;

    CFArrayRef services = spi.copy_services(client);
    if (!services) {
        CFRelease(client);
        return -3;
    }

    int32_t updated = 0;
    CFIndex count = CFArrayGetCount(services);
    for (CFIndex i = 0; i < count; i++) {
        void *svc = (void *)CFArrayGetValueAtIndex(services, i);
        if (!svc) continue;
        /* kHIDPage_GenericDesktop (0x01), kHIDUsage_GD_Keyboard (0x06) */
        if (!spi.conforms_to(svc, 0x01, 0x06)) continue;

        CFTypeRef existing = spi.copy_property(svc, CFSTR("UserKeyMapping"));
        CFMutableArrayRef next = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);

        bool already_mapped = false;
        if (existing && CFGetTypeID(existing) == CFArrayGetTypeID()) {
            CFArrayRef arr = (CFArrayRef)existing;
            CFIndex mcount = CFArrayGetCount(arr);
            for (CFIndex j = 0; j < mcount; j++) {
                CFTypeRef item = CFArrayGetValueAtIndex(arr, j);
                if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
                CFDictionaryRef dict = (CFDictionaryRef)item;
                if (enable) {
                    if (bl_entry_matches(dict, BL_HID_CAPSLOCK, true, BL_HID_F18)) {
                        already_mapped = true;
                        CFArrayAppendValue(next, dict);
                    } else if (!bl_entry_matches(dict, BL_HID_CAPSLOCK, false, 0)) {
                        CFArrayAppendValue(next, dict);
                    }
                } else {
                    /* Restore: remove only our CapsLock -> F18 entry, preserve everything else. */
                    if (!bl_entry_matches(dict, BL_HID_CAPSLOCK, true, BL_HID_F18)) {
                        CFArrayAppendValue(next, dict);
                    }
                }
            }
        }
        if (existing) CFRelease(existing);

        if (enable && !already_mapped) {
            CFDictionaryRef entry = bl_make_mapping_entry(BL_HID_CAPSLOCK, BL_HID_F18);
            CFArrayAppendValue(next, entry);
            CFRelease(entry);
        }

        if (spi.set_property(svc, CFSTR("UserKeyMapping"), next)) {
            updated++;
        }
        CFRelease(next);
    }

    CFRelease(services);
    CFRelease(client);

    if (enable) {
        bl_set_capslock_state(false);
    }
    return updated;
}

void bl_post_modifier_release(void);

static bool g_capslock_remapped = false;
static bool g_atexit_registered = false;

static void bl_atexit_cleanup(void) {
    if (g_capslock_remapped) {
        g_capslock_remapped = false;
        bl_apply_capslock_remap(false);
    }
    bl_post_modifier_release();
}

int32_t bl_enable_capslock_remap(void) {
    int32_t rc = bl_apply_capslock_remap(true);
    if (rc >= 0) {
        g_capslock_remapped = true;
        if (!g_atexit_registered) {
            g_atexit_registered = true;
            atexit(bl_atexit_cleanup);
        }
    }
    return rc;
}

int32_t bl_restore_capslock_remap(void) {
    g_capslock_remapped = false;
    return bl_apply_capslock_remap(false);
}

/* ---------- Synthetic key events ---------- */

void bl_post_modifier_release(void) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return;
    CGEventSetType(ev, kCGEventFlagsChanged);
    CGEventSetFlags(ev, 0);
    CGEventSetIntegerValueField(ev, kCGKeyboardEventKeycode, 55 /* kVK_Command */);
    CGEventSetIntegerValueField(ev, kCGEventSourceUserData, BL_SYNTHETIC_TAG);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

void bl_post_escape(void) {
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateCombinedSessionState);
    CGEventRef down = CGEventCreateKeyboardEvent(src, 53 /* kVK_Escape */, true);
    CGEventRef up   = CGEventCreateKeyboardEvent(src, 53 /* kVK_Escape */, false);
    if (down) {
        CGEventSetFlags(down, 0);
        CGEventSetIntegerValueField(down, kCGEventSourceUserData, BL_SYNTHETIC_TAG);
        CGEventPost(kCGHIDEventTap, down);
        CFRelease(down);
    }
    if (up) {
        CGEventSetFlags(up, 0);
        CGEventSetIntegerValueField(up, kCGEventSourceUserData, BL_SYNTHETIC_TAG);
        CGEventPost(kCGHIDEventTap, up);
        CFRelease(up);
    }
    if (src) CFRelease(src);
}

/* ---------- Launch or focus macOS app via NSWorkspace + open ---------- */

static const char *nsstring_utf8(id nsstr) {
    if (!nsstr) return NULL;
    return ((const char *(*)(id, SEL))objc_msgSend)(nsstr, sel_registerName("UTF8String"));
}

static bool target_matches_app(const char *target, const char *bundle_id, const char *loc_name, const char *bundle_path) {
    if (bundle_id && strcasecmp(target, bundle_id) == 0) return true;
    if (loc_name && strcasecmp(target, loc_name) == 0) return true;
    if (bundle_path) {
        if (strcasecmp(target, bundle_path) == 0) return true;
        const char *slash = strrchr(bundle_path, '/');
        const char *base = slash ? slash + 1 : bundle_path;
        if (strcasecmp(target, base) == 0) return true;
        size_t blen = strlen(base);
        if (blen > 4 && strcasecmp(base + blen - 4, ".app") == 0) {
            size_t tlen = strlen(target);
            if (tlen == blen - 4 && strncasecmp(target, base, tlen) == 0) return true;
        }
    }
    return false;
}

static void bl_spawn_open(const char *target) {
    bool is_path = (target[0] == '/' || target[0] == '~' ||
                    (strlen(target) > 4 && strcasecmp(target + strlen(target) - 4, ".app") == 0));
    bool is_bundle_id = (!is_path && strchr(target, '.') != NULL &&
                         strchr(target, ' ') == NULL && strchr(target, '/') == NULL);

    char expanded[1024];
    const char *arg = target;
    if (target[0] == '~' && (target[1] == '/' || target[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home) {
            snprintf(expanded, sizeof(expanded), "%s%s", home, target + 1);
            arg = expanded;
        }
    }

    pid_t pid = 0;
    if (is_path) {
        char *argv[] = { "/usr/bin/open", (char *)arg, NULL };
        posix_spawn(&pid, "/usr/bin/open", NULL, NULL, argv, environ);
    } else if (is_bundle_id) {
        char *argv[] = { "/usr/bin/open", "-b", (char *)arg, NULL };
        posix_spawn(&pid, "/usr/bin/open", NULL, NULL, argv, environ);
    } else {
        char *argv[] = { "/usr/bin/open", "-a", (char *)arg, NULL };
        posix_spawn(&pid, "/usr/bin/open", NULL, NULL, argv, environ);
    }
}

/* ---------- On-screen window check (used for Finder on current Space) ---------- */

static uint32_t bl_find_app_window_id(pid_t pid, CGWindowListOption list_opt) {
    CFArrayRef list = CGWindowListCopyWindowInfo(list_opt, kCGNullWindowID);
    if (!list) return 0;

    uint32_t found_wid = 0;
    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
        if (!info || CFGetTypeID(info) != CFDictionaryGetTypeID()) continue;

        CFNumberRef owner_pid_ref = (CFNumberRef)CFDictionaryGetValue(info, kCGWindowOwnerPID);
        CFNumberRef layer_ref = (CFNumberRef)CFDictionaryGetValue(info, kCGWindowLayer);
        CFNumberRef wid_ref = (CFNumberRef)CFDictionaryGetValue(info, kCGWindowNumber);
        CFDictionaryRef bounds_ref = (CFDictionaryRef)CFDictionaryGetValue(info, kCGWindowBounds);
        if (!owner_pid_ref || !layer_ref || !wid_ref || !bounds_ref) continue;

        int32_t owner_pid = 0, layer = -1;
        uint32_t wid = 0;
        CFNumberGetValue(owner_pid_ref, kCFNumberSInt32Type, &owner_pid);
        CFNumberGetValue(layer_ref, kCFNumberSInt32Type, &layer);
        CFNumberGetValue(wid_ref, kCFNumberSInt32Type, &wid);
        if ((pid_t)owner_pid != pid || layer != 0 || wid == 0) continue;

        CGRect rect = CGRectZero;
        if (!CGRectMakeWithDictionaryRepresentation(bounds_ref, &rect)) continue;
        if (rect.size.width < 50.0 || rect.size.height < 50.0) continue;

        found_wid = wid;
        break;
    }
    CFRelease(list);
    return found_wid;
}

static void bl_open_finder_window_here(id ws) {
    const char *home = getenv("HOME");
    if (!home || home[0] == '\0') home = "/";
    Class str_cls = objc_getClass("NSString");
    Class url_cls = objc_getClass("NSURL");
    id path_str = ((id (*)(id, SEL, const char *))objc_msgSend)(
        (id)str_cls, sel_registerName("stringWithUTF8String:"), home);
    id dir_url = path_str
        ? ((id (*)(id, SEL, id))objc_msgSend)((id)url_cls, sel_registerName("fileURLWithPath:"), path_str)
        : nil;
    if (dir_url) {
        bool ok = ((bool (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("openURL:"), dir_url);
        bl_log("finder: openURL('%s') ok=%d", home, ok ? 1 : 0);
    }
}

static void bl_open_app_url(id ws, id url, const char *label) {
    Class cfg_cls = objc_getClass("NSWorkspaceOpenConfiguration");
    id cfg = ((id (*)(id, SEL))objc_msgSend)((id)cfg_cls, sel_registerName("configuration"));
    if (cfg) {
        ((void (*)(id, SEL, bool))objc_msgSend)(cfg, sel_registerName("setActivates:"), true);
    }
    char *tag = strdup(label ? label : "unknown");
    ((void (*)(id, SEL, id, id, void (^)(id, id)))objc_msgSend)(
        ws,
        sel_registerName("openApplicationAtURL:configuration:completionHandler:"),
        url, cfg, ^(id launched_app, id err) {
            if (err) {
                id desc = ((id (*)(id, SEL))objc_msgSend)(err, sel_registerName("localizedDescription"));
                bl_log("openApplication(%s): ERROR %s", tag, nsstring_utf8(desc) ? nsstring_utf8(desc) : "?");
            } else {
                pid_t lpid = launched_app ? ((pid_t (*)(id, SEL))objc_msgSend)(launched_app, sel_registerName("processIdentifier")) : 0;
                bl_log("openApplication(%s): ok pid=%d", tag, (int)lpid);
            }
            free(tag);
        });
}

static void bl_launch_or_focus_cstr(const char *target) {
    if (!target || target[0] == '\0') return;
    bl_log("focus: request target='%s'", target);
    void *pool = objc_autoreleasePoolPush();

    Class ws_cls = objc_getClass("NSWorkspace");
    id ws = ((id (*)(id, SEL))objc_msgSend)((id)ws_cls, sel_registerName("sharedWorkspace"));
    id apps = ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("runningApplications"));
    unsigned long count = ((unsigned long (*)(id, SEL))objc_msgSend)(apps, sel_registerName("count"));

    bool handled = false;
    for (unsigned long i = 0; i < count; i++) {
        id app = ((id (*)(id, SEL, unsigned long))objc_msgSend)(apps, sel_registerName("objectAtIndex:"), i);
        if (!app) continue;

        id bid = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("bundleIdentifier"));
        id name = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("localizedName"));
        id url = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("bundleURL"));
        id path = url ? ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path")) : nil;

        const char *bid_s = nsstring_utf8(bid);
        const char *name_s = nsstring_utf8(name);
        const char *path_s = nsstring_utf8(path);

        if (target_matches_app(target, bid_s, name_s, path_s)) {
            bool hidden = ((bool (*)(id, SEL))objc_msgSend)(app, sel_registerName("isHidden"));
            bool active = ((bool (*)(id, SEL))objc_msgSend)(app, sel_registerName("isActive"));
            pid_t pid = ((pid_t (*)(id, SEL))objc_msgSend)(app, sel_registerName("processIdentifier"));
            uint32_t on_screen_wid = bl_find_app_window_id(
                pid, kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements);
            uint32_t any_space_wid = on_screen_wid
                ? on_screen_wid
                : bl_find_app_window_id(pid, kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements);

            bl_log("focus: matched bid='%s' name='%s' pid=%d active=%d hidden=%d on_screen_wid=%u any_space_wid=%u",
                   bid_s ? bid_s : "", name_s ? name_s : "", (int)pid,
                   active ? 1 : 0, hidden ? 1 : 0, on_screen_wid, any_space_wid);

            if (hidden) {
                ((void (*)(id, SEL))objc_msgSend)(app, sel_registerName("unhide"));
            }

            bool is_finder = (bid_s && strcasecmp(bid_s, "com.apple.finder") == 0);
            if (is_finder && on_screen_wid == 0) {
                bl_open_finder_window_here(ws);
            } else if (url) {
                bl_open_app_url(ws, url, target);
            } else {
                bool act_ok = ((bool (*)(id, SEL, unsigned long))objc_msgSend)(
                    app, sel_registerName("activateWithOptions:"), 3UL);
                bl_log("focus: activateWithOptions fallback ok=%d", act_ok ? 1 : 0);
            }
            handled = true;
            break;
        }
    }

    if (!handled) {
        bl_log("focus: '%s' not running, launching", target);
        Class str_cls = objc_getClass("NSString");
        id target_str = ((id (*)(id, SEL, const char *))objc_msgSend)(
            (id)str_cls, sel_registerName("stringWithUTF8String:"), target);
        id url = target_str
            ? ((id (*)(id, SEL, id))objc_msgSend)(
                ws, sel_registerName("URLForApplicationWithBundleIdentifier:"), target_str)
            : nil;
        if (url) {
            bl_open_app_url(ws, url, target);
        } else {
            bl_log("focus: spawning /usr/bin/open for '%s'", target);
            bl_spawn_open(target);
        }
    }

    objc_autoreleasePoolPop(pool);
}

int32_t bl_launch_or_focus(const uint8_t *ptr, size_t len) {
    if (!ptr || len == 0) return -1;
    char buf[BL_APP_NAME_MAX];
    size_t n = len < (sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
    memcpy(buf, ptr, n);
    buf[n] = '\0';
    bl_launch_or_focus_cstr(buf);
    return 0;
}

static void bl_dispatch_launch_index(int32_t idx) {
    if (idx < 0 || idx >= g_app_count) return;
    char *copy = strdup(g_apps[idx]);
    if (!copy) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        bl_launch_or_focus_cstr(copy);
        free(copy);
    });
}

/* ---------- CGEventTap loop ---------- */

typedef struct {
    CFMachPortRef tap;
    BlEventCallback cb;
    void *ctx;
} TapState;

static CFRunLoopRef g_active_loop = NULL;

static uint64_t bl_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static CGEventRef bl_tap_callback(
    CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *user_info
) {
    (void)proxy;
    TapState *st = (TapState *)user_info;
    if (!st) return event;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (st->tap) CGEventTapEnable(st->tap, true);
        return event;
    }

    if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == BL_SYNTHETIC_TAG) {
        return event;
    }

    uint32_t ev_type = 0;
    if (type == kCGEventKeyDown) ev_type = 1;
    else if (type == kCGEventKeyUp) ev_type = 2;
    else if (type == kCGEventFlagsChanged) ev_type = 3;
    else return event;

    BlEventInput in;
    memset(&in, 0, sizeof(in));
    in.event_type    = ev_type;
    in.key_code      = (uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    in.is_autorepeat = (uint8_t)(CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0 ? 1 : 0);
    in.flags         = (uint64_t)CGEventGetFlags(event);
    in.now_ms        = bl_now_ms();

    BlEventDecision dec;
    memset(&dec, 0, sizeof(dec));
    dec.launch_index = -1;

    /* Shortcut recorder mode: keep Hyper key tracking alive, capture next keyDown. */
    if (g_recording_shortcut) {
        uint8_t *raw_st = (uint8_t *)st->ctx;
        uint8_t hk_kind = raw_st ? raw_st[5] : 0;
        uint16_t hk_vk = (hk_kind == 1) ? 54 : (hk_kind == 2) ? 61 : (hk_kind == 3) ? 62 : (hk_kind == 4) ? 59 : (hk_kind == 5) ? 60 : 79;
        if ((hk_kind == 0 && in.key_code == 79) || (hk_kind != 0 && ev_type == 3 && in.key_code == hk_vk)) {
            st->cb(&in, &dec, st->ctx);
            if (dec.action == 1) return NULL;
            if (dec.action == 2) {
                if (dec.as_flags_changed) {
                    CGEventSetType(event, kCGEventFlagsChanged);
                    CGEventSetIntegerValueField(event, kCGKeyboardEventKeycode, (int64_t)dec.new_key_code);
                }
                CGEventSetFlags(event, (CGEventFlags)dec.new_flags);
            }
            return event;
        }
        if (ev_type == 1 /* keyDown */) {
            if (in.is_autorepeat) return NULL;
            bool hyper_enabled = raw_st && raw_st[0] != 0;
            bool include_shift = raw_st && raw_st[1] != 0;
            bool hyper_held = hyper_enabled && raw_st[3] != 0;
            if (hyper_held) {
                raw_st[4] = 1; /* mark hyper_used so quick-press Escape does not fire */
            }
            uint16_t mods = 0;
            if (hyper_held) {
                mods |= 16; /* MOD_HYPER */
                if (!include_shift && (in.flags & 0x20000ULL)) mods |= 4; /* MOD_SHIFT */
            } else {
                if (in.flags & 0x40000ULL) mods |= 1;  /* MOD_CTRL */
                if (in.flags & 0x80000ULL) mods |= 2;  /* MOD_ALT */
                if (in.flags & 0x20000ULL) mods |= 4;  /* MOD_SHIFT */
                if (in.flags & 0x100000ULL) mods |= 8; /* MOD_CMD */
            }

            if (mods == 0) {
                if (in.key_code == 53 /* Escape */) {
                    g_recording_shortcut = false;
                    dispatch_async(dispatch_get_main_queue(), ^{ bl_ui_on_recorded_cancel(); });
                } else if (in.key_code == 51 /* Delete/Backspace */) {
                    g_recording_shortcut = false;
                    dispatch_async(dispatch_get_main_queue(), ^{ bl_ui_on_recorded_clear(); });
                }
                return NULL;
            }

            uint16_t captured_key = in.key_code;
            uint16_t captured_mods = mods;
            g_recording_shortcut = false;
            dispatch_async(dispatch_get_main_queue(), ^{
                bl_ui_on_recorded_key(captured_key, captured_mods);
            });
            return NULL;
        }
        return event;
    }

    st->cb(&in, &dec, st->ctx);

    if (dec.side_effect == 1) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            bl_post_escape();
        });
    } else if (dec.side_effect == 2) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            bl_toggle_capslock();
        });
    }

    if (dec.launch_index >= 0) {
        bl_dispatch_launch_index(dec.launch_index);
    }

    if (dec.action == 1) {
        return NULL;
    }
    if (dec.action == 2) {
        if (dec.as_flags_changed) {
            CGEventSetType(event, kCGEventFlagsChanged);
            CGEventSetIntegerValueField(event, kCGKeyboardEventKeycode, (int64_t)dec.new_key_code);
        }
        CGEventSetFlags(event, (CGEventFlags)dec.new_flags);
    }
    return event;
}

static id nsstring_from_utf8(const char *s) {
    Class cls = objc_getClass("NSString");
    return ((id (*)(id, SEL, const char *))objc_msgSend)(
        (id)cls, sel_registerName("stringWithUTF8String:"), s);
}

static void bl_menu_open_settings(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    bl_ui_open_window();
}

static id bl_make_menu_target(void) {
    static Class cls = Nil;
    if (!cls) {
        cls = objc_allocateClassPair(objc_getClass("NSObject"), "BLMenuTarget", 0);
        class_addMethod(cls, sel_registerName("openSettings:"), (IMP)bl_menu_open_settings, "v@:@");
        objc_registerClassPair(cls);
    }
    id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
}

static id bl_setup_status_bar(id app) {
    Class bar_cls = objc_getClass("NSStatusBar");
    id bar = ((id (*)(id, SEL))objc_msgSend)((id)bar_cls, sel_registerName("systemStatusBar"));
    /* NSVariableStatusItemLength = -1.0 */
    id item = ((id (*)(id, SEL, double))objc_msgSend)(bar, sel_registerName("statusItemWithLength:"), -1.0);
    if (!item) return nil;

    id btn = ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("button"));
    if (btn) {
        Class bundle_cls = objc_getClass("NSBundle");
        id main_bundle = ((id (*)(id, SEL))objc_msgSend)((id)bundle_cls, sel_registerName("mainBundle"));
        id img = ((id (*)(id, SEL, id))objc_msgSend)(
            main_bundle, sel_registerName("imageForResource:"), nsstring_from_utf8("menubarTemplate"));
        if (img) {
            ((void (*)(id, SEL, bool))objc_msgSend)(img, sel_registerName("setTemplate:"), true);
            ((void (*)(id, SEL, id))objc_msgSend)(btn, sel_registerName("setImage:"), img);
        } else {
            ((void (*)(id, SEL, id))objc_msgSend)(btn, sel_registerName("setTitle:"), nsstring_from_utf8("\xE2\x9C\xA6"));
        }
    }

    Class menu_cls = objc_getClass("NSMenu");
    id menu = ((id (*)(id, SEL))objc_msgSend)((id)menu_cls, sel_registerName("alloc"));
    menu = ((id (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("initWithTitle:"), nsstring_from_utf8("Hyperemia"));

    Class item_cls = objc_getClass("NSMenuItem");
    id title_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    title_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        title_item, sel_registerName("initWithTitle:action:keyEquivalent:"),
        nsstring_from_utf8("Hyperemia"), NULL, nsstring_from_utf8(""));
    ((void (*)(id, SEL, bool))objc_msgSend)(title_item, sel_registerName("setEnabled:"), false);
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), title_item);

    id target = bl_make_menu_target();
    id cfg_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    cfg_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        cfg_item, sel_registerName("initWithTitle:action:keyEquivalent:"),
        nsstring_from_utf8("Configure Shortcuts\xE2\x80\xA6"), sel_registerName("openSettings:"), nsstring_from_utf8(","));
    ((void (*)(id, SEL, id))objc_msgSend)(cfg_item, sel_registerName("setTarget:"), target);
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), cfg_item);

    id sep = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("separatorItem"));
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), sep);

    id quit_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    quit_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        quit_item, sel_registerName("initWithTitle:action:keyEquivalent:"),
        nsstring_from_utf8("Quit Hyperemia"), sel_registerName("terminate:"), nsstring_from_utf8("q"));
    ((void (*)(id, SEL, id))objc_msgSend)(quit_item, sel_registerName("setTarget:"), app);
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), quit_item);

    ((void (*)(id, SEL, id))objc_msgSend)(item, sel_registerName("setMenu:"), menu);
    return item;
}

int32_t bl_run_event_loop(BlEventCallback cb, void *ctx, uint8_t head_insert) {
    /* Reap spawned `open` children automatically. */
    signal(SIGCHLD, SIG_IGN);

    void *pool = objc_autoreleasePoolPush();
    Class app_cls = objc_getClass("NSApplication");
    id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
    /* NSApplicationActivationPolicyAccessory = 1 (menu bar only, no Dock icon) */
    ((bool (*)(id, SEL, long))objc_msgSend)(app, sel_registerName("setActivationPolicy:"), 1L);
    id status_item = bl_setup_status_bar(app);
    (void)status_item;

    TapState st;
    memset(&st, 0, sizeof(st));
    st.cb = cb;
    st.ctx = ctx;
    bl_ui_set_live_engine(ctx);

    CGEventMask mask =
        CGEventMaskBit(kCGEventKeyDown) |
        CGEventMaskBit(kCGEventKeyUp) |
        CGEventMaskBit(kCGEventFlagsChanged);

    CGEventTapPlacement placement = head_insert ? kCGHeadInsertEventTap : kCGTailAppendEventTap;
    CFMachPortRef tap = CGEventTapCreate(
        kCGHIDEventTap,
        placement,
        kCGEventTapOptionDefault,
        mask,
        bl_tap_callback,
        &st);

    if (!tap) {
        bl_log("run_event_loop: CGEventTapCreate failed (check permissions)");
        objc_autoreleasePoolPop(pool);
        return -1;
    }
    st.tap = tap;
    bl_log("run_event_loop: started (head_insert=%u, registered_apps=%d)",
           (unsigned)head_insert, (int)g_app_count);

    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
    CFRunLoopRef loop = CFRunLoopGetMain();
    g_active_loop = loop;
    CFRunLoopAddSource(loop, source, kCFRunLoopCommonModes);
    CGEventTapEnable(tap, true);

    /* Stop cleanly on SIGINT / SIGTERM; reload config live on SIGUSR1. */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t sigint_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_t sigterm_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_t sigusr1_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(sigint_src, ^{
        ((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("terminate:"), nil);
    });
    dispatch_source_set_event_handler(sigterm_src, ^{
        ((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("terminate:"), nil);
    });
    dispatch_source_set_event_handler(sigusr1_src, ^{
        int32_t n = bl_blood_reload_config(ctx);
        bl_log("reload: SIGUSR1 reloaded config (shortcuts=%d)", (int)n);
        bl_ui_notify_reloaded();
    });
    dispatch_resume(sigint_src);
    dispatch_resume(sigterm_src);
    dispatch_resume(sigusr1_src);

    ((void (*)(id, SEL))objc_msgSend)(app, sel_registerName("run"));

    dispatch_source_cancel(sigint_src);
    dispatch_source_cancel(sigterm_src);
    dispatch_source_cancel(sigusr1_src);
    dispatch_release(sigint_src);
    dispatch_release(sigterm_src);
    dispatch_release(sigusr1_src);

    CGEventTapEnable(tap, false);
    CFRunLoopRemoveSource(loop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    CFRelease(tap);
    g_active_loop = NULL;

    bl_post_modifier_release();
    objc_autoreleasePoolPop(pool);
    return 0;
}
