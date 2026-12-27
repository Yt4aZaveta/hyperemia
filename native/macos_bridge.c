#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

/* Exported from Blood (main.blood / macos.blood) */
extern int32_t bl_blood_reload_config(void *engine_state);
extern void bl_blood_post_escape(void);
extern void bl_blood_post_modifier_release(void);
extern int32_t bl_blood_spawn_open(const uint8_t *target, size_t len);
static void bl_log(const char *fmt, ...);

static pid_t g_ui_child_pid = 0;

static void bl_launch_ui_process(void) {
    /* If UI child is already running, just bring it to front via NSRunningApplication. */
    if (g_ui_child_pid > 0 && kill(g_ui_child_pid, 0) == 0) {
        Class cls = objc_getClass("NSRunningApplication");
        id app = ((id (*)(id, SEL, pid_t))objc_msgSend)(
            (id)cls, sel_registerName("runningApplicationWithProcessIdentifier:"), g_ui_child_pid);
        if (app) {
            ((bool (*)(id, SEL, unsigned long))objc_msgSend)(app, sel_registerName("activateWithOptions:"), 3UL);
            return;
        }
    }

    char exe_path[1024];
    uint32_t size = (uint32_t)sizeof(exe_path);
    if (_NSGetExecutablePath(exe_path, &size) != 0) {
        snprintf(exe_path, sizeof(exe_path), "/Applications/Hyperemia.app/Contents/MacOS/Hyperemia");
    }
    char *argv[] = { exe_path, "ui", NULL };
    pid_t child = 0;
    if (posix_spawn(&child, exe_path, NULL, NULL, argv, environ) == 0) {
        g_ui_child_pid = child;
        bl_log("ui: spawned Blood native UI process pid=%d", (int)child);
    }
}

/* ---------- Read CFBundleDisplayName + CFBundleIdentifier for one .app ---------- */

static id bl_nsstr(const char *s) {
    Class cls = objc_getClass("NSString");
    return ((id (*)(id, SEL, const char *))objc_msgSend)(
        (id)cls, sel_registerName("stringWithUTF8String:"), s ? s : "");
}

static const char *bl_nsstr_utf8(id s) {
    if (!s) return "";
    const char *p = ((const char *(*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String"));
    return p ? p : "";
}

int32_t bl_read_bundle_meta(const uint8_t *path_ptr, size_t path_len, uint8_t *out_buf, size_t out_len) {
    if (!path_ptr || path_len == 0 || !out_buf || out_len < 4) return 0;
    char pbuf[1024];
    size_t clen = path_len < (sizeof(pbuf) - 1) ? path_len : (sizeof(pbuf) - 1);
    memcpy(pbuf, path_ptr, clen);
    pbuf[clen] = '\0';

    void *pool = objc_autoreleasePoolPush();
    Class bcls = objc_getClass("NSBundle");
    id bundle = ((id (*)(id, SEL, id))objc_msgSend)((id)bcls, sel_registerName("bundleWithPath:"), bl_nsstr(pbuf));
    if (!bundle) {
        objc_autoreleasePoolPop(pool);
        return 0;
    }
    const char *bid = bl_nsstr_utf8(((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("bundleIdentifier")));
    if (!bid || bid[0] == '\0') {
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    id info = ((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("infoDictionary"));
    id name_ns = info ? ((id (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("objectForKey:"), bl_nsstr("CFBundleDisplayName")) : nil;
    if (!name_ns && info) {
        name_ns = ((id (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("objectForKey:"), bl_nsstr("CFBundleName"));
    }
    const char *name = bl_nsstr_utf8(name_ns);
    char fb[256];
    if (!name || name[0] == '\0') {
        const char *slash = strrchr(pbuf, '/');
        snprintf(fb, sizeof(fb), "%s", slash ? slash + 1 : pbuf);
        size_t l = strlen(fb);
        if (l > 4 && strcasecmp(fb + l - 4, ".app") == 0) fb[l - 4] = '\0';
        name = fb;
    }
    int w = snprintf((char *)out_buf, out_len, "%s\t%s", name, bid);
    objc_autoreleasePoolPop(pool);
    return (w > 0 && (size_t)w < out_len) ? (int32_t)w : 0;
}

int32_t bl_load_app_icon_rgba(const uint8_t *path_ptr, size_t path_len, uint32_t px, uint8_t *out_rgba, size_t out_len) {
    if (!path_ptr || path_len == 0 || px == 0 || !out_rgba) return 0;
    size_t needed = (size_t)px * (size_t)px * 4;
    if (out_len < needed) return 0;

    char pbuf[1024];
    size_t clen = path_len < (sizeof(pbuf) - 1) ? path_len : (sizeof(pbuf) - 1);
    memcpy(pbuf, path_ptr, clen);
    pbuf[clen] = '\0';

    void *pool = objc_autoreleasePoolPush();
    Class ws_cls = objc_getClass("NSWorkspace");
    id ws = ((id (*)(id, SEL))objc_msgSend)((id)ws_cls, sel_registerName("sharedWorkspace"));
    id icon = ((id (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("iconForFile:"), bl_nsstr(pbuf));
    if (!icon) {
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    CGRect rect = CGRectMake(0, 0, (CGFloat)px, (CGFloat)px);
    CGImageRef cg = ((CGImageRef (*)(id, SEL, CGRect *, id, id))objc_msgSend)(
        icon, sel_registerName("CGImageForProposedRect:context:hints:"), &rect, nil, nil);
    if (!cg) {
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    memset(out_rgba, 0, needed);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        out_rgba, px, px, 8, (size_t)px * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) {
        objc_autoreleasePoolPop(pool);
        return 0;
    }
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)px, (CGFloat)px), cg);
    CGContextRelease(ctx);
    objc_autoreleasePoolPop(pool);
    return (int32_t)needed;
}

void bl_apply_unified_titlebar(void) {
    void *pool = objc_autoreleasePoolPush();
    Class app_cls = objc_getClass("NSApplication");
    id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
    id wins = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("windows"));
    unsigned long n = wins ? ((unsigned long (*)(id, SEL))objc_msgSend)(wins, sel_registerName("count")) : 0;
    if (n > 0) {
        id win = ((id (*)(id, SEL, unsigned long))objc_msgSend)(wins, sel_registerName("objectAtIndex:"), 0UL);
        if (win) {
            Class tb_cls = objc_getClass("NSToolbar");
            id tb = ((id (*)(id, SEL))objc_msgSend)((id)tb_cls, sel_registerName("alloc"));
            tb = ((id (*)(id, SEL, id))objc_msgSend)(tb, sel_registerName("initWithIdentifier:"), bl_nsstr("HyperemiaToolbar"));
            ((void (*)(id, SEL, bool))objc_msgSend)(tb, sel_registerName("setShowsBaselineSeparator:"), false);
            ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("setToolbar:"), tb);
            /* NSWindowToolbarStyleUnified = 3 */
            ((void (*)(id, SEL, long))objc_msgSend)(win, sel_registerName("setToolbarStyle:"), 3L);
            ((void (*)(id, SEL, long))objc_msgSend)(win, sel_registerName("setTitleVisibility:"), 1L);
            ((void (*)(id, SEL, bool))objc_msgSend)(win, sel_registerName("setTitlebarAppearsTransparent:"), true);
        }
    }
    objc_autoreleasePoolPop(pool);
}

int32_t bl_pick_folder(uint8_t *out_buf, size_t out_len) {
    void *pool = objc_autoreleasePoolPush();
    Class panel_cls = objc_getClass("NSOpenPanel");
    id panel = ((id (*)(id, SEL))objc_msgSend)((id)panel_cls, sel_registerName("openPanel"));
    ((void (*)(id, SEL, bool))objc_msgSend)(panel, sel_registerName("setCanChooseFiles:"), false);
    ((void (*)(id, SEL, bool))objc_msgSend)(panel, sel_registerName("setCanChooseDirectories:"), true);
    ((void (*)(id, SEL, bool))objc_msgSend)(panel, sel_registerName("setAllowsMultipleSelection:"), false);
    ((void (*)(id, SEL, id))objc_msgSend)(panel, sel_registerName("setPrompt:"), bl_nsstr("Add Folder"));
    long resp = ((long (*)(id, SEL))objc_msgSend)(panel, sel_registerName("runModal"));
    int32_t written = 0;
    if (resp == 1L) {
        id url = ((id (*)(id, SEL))objc_msgSend)(panel, sel_registerName("URL"));
        id path_ns = url ? ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path")) : nil;
        const char *ps = bl_nsstr_utf8(path_ns);
        size_t n = strlen(ps);
        if (n > 0 && n < out_len) {
            memcpy(out_buf, ps, n);
            written = (int32_t)n;
        }
    }
    objc_autoreleasePoolPop(pool);
    return written;
}

/* ---------- Standalone shortcut capture tap for Blood UI process ---------- */

static pthread_mutex_t g_cap_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_cap_thread;
static bool g_cap_thread_running = false;
static CFRunLoopRef g_cap_loop = NULL;
static int32_t g_cap_status = 0; /* 0=waiting, 1=captured, 2=cancel, 3=clear */
static uint16_t g_cap_key = 0;
static uint16_t g_cap_mods = 0;
static uint8_t g_cap_hyper_enabled = 1;
static uint8_t g_cap_hyper_kind = 0;
static uint8_t g_cap_include_shift = 1;
static bool g_cap_hyper_held = false;

static CGEventRef bl_cap_cb(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *info) {
    (void)proxy;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        CFMachPortRef *tap_ptr = (CFMachPortRef *)info;
        if (tap_ptr && *tap_ptr) CGEventTapEnable(*tap_ptr, true);
        return event;
    }
    uint16_t kc = (uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    uint64_t flags = (uint64_t)CGEventGetFlags(event);

    if (g_cap_hyper_enabled) {
        if (g_cap_hyper_kind == 0 && kc == 79 /* F18 */) {
            if (type == kCGEventKeyDown) g_cap_hyper_held = true;
            else if (type == kCGEventKeyUp) g_cap_hyper_held = false;
            return NULL;
        }
        if (g_cap_hyper_kind != 0 && type == kCGEventFlagsChanged) {
            uint64_t mask = (g_cap_hyper_kind == 1) ? 0x10ULL : (g_cap_hyper_kind == 2) ? 0x40ULL :
                            (g_cap_hyper_kind == 3) ? 0x2000ULL : (g_cap_hyper_kind == 4) ? 0x01ULL : 0x04ULL;
            g_cap_hyper_held = (flags & mask) != 0;
            return event;
        }
    }

    if (type != kCGEventKeyDown) return event;
    if (CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0) return NULL;

    uint16_t mods = 0;
    if (g_cap_hyper_held) {
        mods |= 16; /* MOD_HYPER */
        if (!g_cap_include_shift && (flags & 0x20000ULL)) mods |= 4;
    } else {
        if (flags & 0x40000ULL) mods |= 1;
        if (flags & 0x80000ULL) mods |= 2;
        if (flags & 0x20000ULL) mods |= 4;
        if (flags & 0x100000ULL) mods |= 8;
    }

    pthread_mutex_lock(&g_cap_mu);
    if (mods == 0) {
        if (kc == 53 /* Esc */) {
            g_cap_status = 2;
            if (g_cap_loop) CFRunLoopStop(g_cap_loop);
        } else if (kc == 51 /* Backspace */) {
            g_cap_status = 3;
            if (g_cap_loop) CFRunLoopStop(g_cap_loop);
        }
    } else {
        g_cap_key = kc;
        g_cap_mods = mods;
        g_cap_status = 1;
        if (g_cap_loop) CFRunLoopStop(g_cap_loop);
    }
    pthread_mutex_unlock(&g_cap_mu);
    return NULL;
}

static void *bl_cap_thread_main(void *arg) {
    (void)arg;
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged);
    CFMachPortRef tap = NULL;
    tap = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault, mask, bl_cap_cb, &tap);
    if (!tap) {
        pthread_mutex_lock(&g_cap_mu);
        g_cap_status = 2;
        g_cap_thread_running = false;
        pthread_mutex_unlock(&g_cap_mu);
        return NULL;
    }
    CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
    CFRunLoopRef loop = CFRunLoopGetCurrent();
    pthread_mutex_lock(&g_cap_mu);
    g_cap_loop = loop;
    pthread_mutex_unlock(&g_cap_mu);
    CFRunLoopAddSource(loop, src, kCFRunLoopCommonModes);
    CGEventTapEnable(tap, true);
    CFRunLoopRun();
    CGEventTapEnable(tap, false);
    CFRunLoopRemoveSource(loop, src, kCFRunLoopCommonModes);
    CFRelease(src);
    CFRelease(tap);
    pthread_mutex_lock(&g_cap_mu);
    g_cap_loop = NULL;
    g_cap_thread_running = false;
    pthread_mutex_unlock(&g_cap_mu);
    return NULL;
}

void bl_stop_shortcut_capture(void) {
    pthread_mutex_lock(&g_cap_mu);
    bool was = g_cap_thread_running;
    if (g_cap_loop) CFRunLoopStop(g_cap_loop);
    pthread_mutex_unlock(&g_cap_mu);
    if (was) {
        pthread_join(g_cap_thread, NULL);
    }
}

int32_t bl_start_shortcut_capture(uint8_t hyper_enabled, uint8_t hyper_key_kind, uint8_t include_shift) {
    bl_stop_shortcut_capture();
    pthread_mutex_lock(&g_cap_mu);
    g_cap_status = 0;
    g_cap_key = 0;
    g_cap_mods = 0;
    g_cap_hyper_enabled = hyper_enabled;
    g_cap_hyper_kind = hyper_key_kind;
    g_cap_include_shift = include_shift;
    g_cap_hyper_held = false;
    g_cap_thread_running = true;
    pthread_mutex_unlock(&g_cap_mu);
    if (pthread_create(&g_cap_thread, NULL, bl_cap_thread_main, NULL) != 0) {
        pthread_mutex_lock(&g_cap_mu);
        g_cap_thread_running = false;
        pthread_mutex_unlock(&g_cap_mu);
        return -1;
    }
    return 0;
}

int32_t bl_poll_shortcut_capture(uint16_t *out_key, uint16_t *out_mods) {
    pthread_mutex_lock(&g_cap_mu);
    int32_t st = g_cap_status;
    if (st == 1) {
        if (out_key) *out_key = g_cap_key;
        if (out_mods) *out_mods = g_cap_mods;
    }
    pthread_mutex_unlock(&g_cap_mu);
    if (st != 0) {
        bl_stop_shortcut_capture();
    }
    return st;
}

static bool bl_daemon_pid_path(char *buf, size_t n) {
    const char *home = getenv("HOME");
    if (!home || home[0] == '\0') return false;
    snprintf(buf, n, "%s/.config/hyperemia/daemon.pid", home);
    return true;
}

static bool g_wrote_pid_file = false;

static void bl_write_daemon_pid(void) {
    const char *home = getenv("HOME");
    if (!home || home[0] == '\0') return;
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/.config", home);
    mkdir(dir, 0755);
    snprintf(dir, sizeof(dir), "%s/.config/hyperemia", home);
    mkdir(dir, 0755);

    char p[1024];
    if (!bl_daemon_pid_path(p, sizeof(p))) return;
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "%d\n", (int)getpid());
    fclose(f);
    g_wrote_pid_file = true;
}

static void bl_remove_daemon_pid(void) {
    if (!g_wrote_pid_file) return;
    g_wrote_pid_file = false;
    char p[1024];
    if (bl_daemon_pid_path(p, sizeof(p))) {
        unlink(p);
    }
}

int32_t bl_find_running_daemon_pid(void) {
    char p[1024];
    if (!bl_daemon_pid_path(p, sizeof(p))) return 0;
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    int pid_val = 0;
    bool ok = (fscanf(f, "%d", &pid_val) == 1 && pid_val > 0);
    fclose(f);
    if (!ok || (pid_t)pid_val == getpid()) return 0;
    if (kill((pid_t)pid_val, 0) != 0) return 0;
    char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath((pid_t)pid_val, pathbuf, sizeof(pathbuf)) <= 0) return 0;
    const char *slash = strrchr(pathbuf, '/');
    const char *base = slash ? slash + 1 : pathbuf;
    if (strcmp(base, "Hyperemia") != 0 && strcmp(base, "hyperemia") != 0) return 0;
    return (int32_t)pid_val;
}

int32_t bl_notify_running_daemon(void) {
    int32_t pid = bl_find_running_daemon_pid();
    if (pid <= 0) return 0;
    return (kill((pid_t)pid, SIGUSR1) == 0) ? 1 : 0;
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

static bool g_capslock_remapped = false;
static bool g_atexit_registered = false;

static void bl_atexit_cleanup(void) {
    if (g_capslock_remapped) {
        g_capslock_remapped = false;
        bl_apply_capslock_remap(false);
    }
    bl_remove_daemon_pid();
    bl_blood_post_modifier_release();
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

/* Synthetic key events (bl_blood_post_escape / bl_blood_post_modifier_release) live in macos.blood. */

/* ---------- Launch or focus macOS app via NSWorkspace + open ---------- */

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

/* /usr/bin/open fallback is implemented in macos.blood (bl_blood_spawn_open via std.sys.Process). */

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
                bl_log("openApplication(%s): ERROR %s", tag, bl_nsstr_utf8(desc));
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

        const char *bid_s = bl_nsstr_utf8(bid);
        const char *name_s = bl_nsstr_utf8(name);
        const char *path_s = bl_nsstr_utf8(path);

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
            bl_log("focus: spawning /usr/bin/open via Blood std.sys.Process for '%s'", target);
            char *tcopy = strdup(target);
            if (tcopy) {
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    bl_blood_spawn_open((const uint8_t *)tcopy, strlen(tcopy));
                    free(tcopy);
                });
            }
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

    st->cb(&in, &dec, st->ctx);

    if (dec.side_effect == 1) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            bl_blood_post_escape();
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

static void bl_menu_open_settings(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    bl_launch_ui_process();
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
            main_bundle, sel_registerName("imageForResource:"), bl_nsstr("menubarTemplate"));
        if (img) {
            ((void (*)(id, SEL, bool))objc_msgSend)(img, sel_registerName("setTemplate:"), true);
            ((void (*)(id, SEL, id))objc_msgSend)(btn, sel_registerName("setImage:"), img);
        } else {
            ((void (*)(id, SEL, id))objc_msgSend)(btn, sel_registerName("setTitle:"), bl_nsstr("\xE2\x9C\xA6"));
        }
    }

    Class menu_cls = objc_getClass("NSMenu");
    id menu = ((id (*)(id, SEL))objc_msgSend)((id)menu_cls, sel_registerName("alloc"));
    menu = ((id (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("initWithTitle:"), bl_nsstr("Hyperemia"));

    Class item_cls = objc_getClass("NSMenuItem");
    id title_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    title_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        title_item, sel_registerName("initWithTitle:action:keyEquivalent:"),
        bl_nsstr("Hyperemia"), NULL, bl_nsstr(""));
    ((void (*)(id, SEL, bool))objc_msgSend)(title_item, sel_registerName("setEnabled:"), false);
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), title_item);

    id target = bl_make_menu_target();
    id cfg_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    cfg_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        cfg_item, sel_registerName("initWithTitle:action:keyEquivalent:"),
        bl_nsstr("Configure Shortcuts\xE2\x80\xA6"), sel_registerName("openSettings:"), bl_nsstr(","));
    ((void (*)(id, SEL, id))objc_msgSend)(cfg_item, sel_registerName("setTarget:"), target);
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), cfg_item);

    id sep = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("separatorItem"));
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), sep);

    id quit_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    quit_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        quit_item, sel_registerName("initWithTitle:action:keyEquivalent:"),
        bl_nsstr("Quit Hyperemia"), sel_registerName("terminate:"), bl_nsstr("q"));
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
    bl_write_daemon_pid();
    if (!g_atexit_registered) {
        g_atexit_registered = true;
        atexit(bl_atexit_cleanup);
    }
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

    bl_blood_post_modifier_release();
    objc_autoreleasePoolPop(pool);
    return 0;
}
