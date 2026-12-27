#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

/* Hooks implemented in macos_bridge.c */
extern void bl_set_recording(bool on);
extern bool bl_is_recording(void);

/* Exported from Blood (main.blood) */
extern int32_t bl_blood_get_config_json(uint8_t *buf, size_t len);
extern int32_t bl_blood_get_app_dirs_nl(uint8_t *buf, size_t len);
extern int32_t bl_blood_set_shortcut(const uint8_t *app_ptr, size_t app_len, uint16_t key_code, uint16_t mods, void *engine_state);
extern int32_t bl_blood_set_hyper(uint8_t enabled, uint8_t key_kind, uint8_t include_shift, uint8_t quick_press, void *engine_state);
extern int32_t bl_blood_set_app_dirs(const uint8_t *dirs_ptr, size_t dirs_len);

static void *g_live_engine = NULL;
static id g_window = nil;
static id g_webview = nil;
static char *g_cached_apps_json = NULL;

void bl_ui_set_live_engine(void *engine_ctx) {
    g_live_engine = engine_ctx;
}

static id nsstr(const char *s) {
    Class cls = objc_getClass("NSString");
    return ((id (*)(id, SEL, const char *))objc_msgSend)(
        (id)cls, sel_registerName("stringWithUTF8String:"), s ? s : "");
}

static const char *nsstr_utf8(id s) {
    if (!s) return "";
    const char *p = ((const char *(*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String"));
    return p ? p : "";
}

static void bl_eval_js(const char *js) {
    if (!g_webview || !js) return;
    ((void (*)(id, SEL, id, id))objc_msgSend)(
        g_webview, sel_registerName("evaluateJavaScript:completionHandler:"), nsstr(js), nil);
}

/* ---------- Dynamic string buffer for JSON building ---------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb, size_t cap) {
    sb->data = (char *)malloc(cap);
    sb->len = 0;
    sb->cap = cap;
    if (sb->data) sb->data[0] = '\0';
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (!sb->data) return;
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t ncap = sb->cap * 2;
    while (ncap < sb->len + extra + 1) ncap *= 2;
    char *p = (char *)realloc(sb->data, ncap);
    if (!p) return;
    sb->data = p;
    sb->cap = ncap;
}

static void sb_append_n(StrBuf *sb, const char *s, size_t n) {
    if (!s || n == 0) return;
    sb_reserve(sb, n);
    if (!sb->data) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf *sb, const char *s) {
    if (s) sb_append_n(sb, s, strlen(s));
}

static void sb_append_json_str(StrBuf *sb, const char *s) {
    sb_append_n(sb, "\"", 1);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"') sb_append_n(sb, "\\\"", 2);
            else if (c == '\\') sb_append_n(sb, "\\\\", 2);
            else if (c == '\n') sb_append_n(sb, "\\n", 2);
            else if (c == '\r') sb_append_n(sb, "\\r", 2);
            else if (c == '\t') sb_append_n(sb, "\\t", 2);
            else if (c < 0x20) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", c);
                sb_append(sb, esc);
            } else {
                sb_append_n(sb, (const char *)p, 1);
            }
        }
    }
    sb_append_n(sb, "\"", 1);
}

/* ---------- App icon PNG -> base64 ---------- */

static void bl_append_app_icon_data_uri(StrBuf *sb, id ws, id path_ns) {
    id icon = ((id (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("iconForFile:"), path_ns);
    if (!icon) {
        sb_append(sb, "\"\"");
        return;
    }

    CGRect rect = CGRectMake(0, 0, 32, 32);
    CGImageRef cg = ((CGImageRef (*)(id, SEL, CGRect *, id, id))objc_msgSend)(
        icon, sel_registerName("CGImageForProposedRect:context:hints:"), &rect, nil, nil);
    if (!cg) {
        sb_append(sb, "\"\"");
        return;
    }

    Class rep_cls = objc_getClass("NSBitmapImageRep");
    id rep = ((id (*)(id, SEL))objc_msgSend)((id)rep_cls, sel_registerName("alloc"));
    rep = ((id (*)(id, SEL, CGImageRef))objc_msgSend)(rep, sel_registerName("initWithCGImage:"), cg);
    if (!rep) {
        sb_append(sb, "\"\"");
        return;
    }

    /* Resize/export directly as PNG (NSBitmapImageFileTypePNG = 4) */
    id png = ((id (*)(id, SEL, unsigned long, id))objc_msgSend)(
        rep, sel_registerName("representationUsingType:properties:"), 4UL, nil);
    ((void (*)(id, SEL))objc_msgSend)(rep, sel_registerName("release"));

    if (!png) {
        sb_append(sb, "\"\"");
        return;
    }
    id b64 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
        png, sel_registerName("base64EncodedStringWithOptions:"), 0UL);
    const char *b64_s = nsstr_utf8(b64);
    if (!b64_s || b64_s[0] == '\0') {
        sb_append(sb, "\"\"");
        return;
    }
    sb_append(sb, "\"data:image/png;base64,");
    sb_append(sb, b64_s);
    sb_append_n(sb, "\"", 1);
}

/* ---------- Installed macOS apps scanner ---------- */

typedef struct {
    char name[256];
    char bundle_id[256];
    char path[1024];
} ScannedApp;

static int cmp_scanned_app(const void *a, const void *b) {
    const ScannedApp *aa = (const ScannedApp *)a;
    const ScannedApp *bb = (const ScannedApp *)b;
    return strcasecmp(aa->name, bb->name);
}

static bool has_bundle_id(const ScannedApp *arr, size_t n, const char *bid) {
    for (size_t i = 0; i < n; i++) {
        if (strcasecmp(arr[i].bundle_id, bid) == 0) return true;
    }
    return false;
}

static void add_app_bundle(ScannedApp *arr, size_t *count, size_t max_count, const char *full_path) {
    if (*count >= max_count) return;
    Class bundle_cls = objc_getClass("NSBundle");
    id bundle = ((id (*)(id, SEL, id))objc_msgSend)(
        (id)bundle_cls, sel_registerName("bundleWithPath:"), nsstr(full_path));
    if (!bundle) return;

    id bid_ns = ((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("bundleIdentifier"));
    const char *bid = nsstr_utf8(bid_ns);
    if (!bid || bid[0] == '\0') return;
    if (strcasecmp(bid, "dev.blood.hyperemia") == 0) return;
    if (has_bundle_id(arr, *count, bid)) return;

    id info = ((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("infoDictionary"));
    id name_ns = nil;
    if (info) {
        name_ns = ((id (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("objectForKey:"), nsstr("CFBundleDisplayName"));
        if (!name_ns) {
            name_ns = ((id (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("objectForKey:"), nsstr("CFBundleName"));
        }
    }
    const char *name = nsstr_utf8(name_ns);
    char fallback_name[256];
    if (!name || name[0] == '\0') {
        const char *slash = strrchr(full_path, '/');
        const char *base = slash ? slash + 1 : full_path;
        snprintf(fallback_name, sizeof(fallback_name), "%s", base);
        size_t bl = strlen(fallback_name);
        if (bl > 4 && strcasecmp(fallback_name + bl - 4, ".app") == 0) {
            fallback_name[bl - 4] = '\0';
        }
        name = fallback_name;
    }

    ScannedApp *dst = &arr[*count];
    snprintf(dst->name, sizeof(dst->name), "%s", name);
    snprintf(dst->bundle_id, sizeof(dst->bundle_id), "%s", bid);
    snprintf(dst->path, sizeof(dst->path), "%s", full_path);
    (*count)++;
}

static void scan_dir_for_apps(ScannedApp *arr, size_t *count, size_t max_count, const char *dir_path) {
    Class fm_cls = objc_getClass("NSFileManager");
    id fm = ((id (*)(id, SEL))objc_msgSend)((id)fm_cls, sel_registerName("defaultManager"));
    id entries = ((id (*)(id, SEL, id, id *))objc_msgSend)(
        fm, sel_registerName("contentsOfDirectoryAtPath:error:"), nsstr(dir_path), NULL);
    if (!entries) return;

    unsigned long n = ((unsigned long (*)(id, SEL))objc_msgSend)(entries, sel_registerName("count"));
    for (unsigned long i = 0; i < n; i++) {
        id item = ((id (*)(id, SEL, unsigned long))objc_msgSend)(entries, sel_registerName("objectAtIndex:"), i);
        const char *entry = nsstr_utf8(item);
        size_t elen = strlen(entry);
        if (elen > 4 && strcasecmp(entry + elen - 4, ".app") == 0) {
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", dir_path, entry);
            add_app_bundle(arr, count, max_count, full);
        }
    }
}

static void bl_invalidate_apps_cache(void) {
    if (g_cached_apps_json) {
        free(g_cached_apps_json);
        g_cached_apps_json = NULL;
    }
}

static const char *bl_get_apps_json(void) {
    if (g_cached_apps_json) return g_cached_apps_json;

    void *pool = objc_autoreleasePoolPush();
    ScannedApp *apps = (ScannedApp *)calloc(512, sizeof(ScannedApp));
    size_t count = 0;

    add_app_bundle(apps, &count, 512, "/System/Library/CoreServices/Finder.app");

    uint8_t dirs_buf[16384];
    int32_t dn = bl_blood_get_app_dirs_nl(dirs_buf, sizeof(dirs_buf) - 1);
    const char *home = getenv("HOME");
    if (dn > 0) {
        dirs_buf[dn] = '\0';
        char *cursor = (char *)dirs_buf;
        while (cursor && *cursor) {
            char *nl = strchr(cursor, '\n');
            if (nl) *nl = '\0';
            if (cursor[0] != '\0') {
                char expanded[1024];
                const char *dir = cursor;
                if (cursor[0] == '~' && (cursor[1] == '/' || cursor[1] == '\0') && home) {
                    snprintf(expanded, sizeof(expanded), "%s%s", home, cursor + 1);
                    dir = expanded;
                }
                scan_dir_for_apps(apps, &count, 512, dir);
            }
            cursor = nl ? (nl + 1) : NULL;
        }
    } else {
        scan_dir_for_apps(apps, &count, 512, "/Applications");
        scan_dir_for_apps(apps, &count, 512, "/System/Applications");
        scan_dir_for_apps(apps, &count, 512, "/System/Applications/Utilities");
        if (home) {
            char user_apps[1024];
            snprintf(user_apps, sizeof(user_apps), "%s/Applications", home);
            scan_dir_for_apps(apps, &count, 512, user_apps);
        }
    }

    qsort(apps, count, sizeof(ScannedApp), cmp_scanned_app);

    Class ws_cls = objc_getClass("NSWorkspace");
    id ws = ((id (*)(id, SEL))objc_msgSend)((id)ws_cls, sel_registerName("sharedWorkspace"));

    StrBuf sb;
    sb_init(&sb, 65536);
    sb_append_n(&sb, "[", 1);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) sb_append_n(&sb, ",", 1);
        sb_append(&sb, "{\"name\":");
        sb_append_json_str(&sb, apps[i].name);
        sb_append(&sb, ",\"bundleId\":");
        sb_append_json_str(&sb, apps[i].bundle_id);
        sb_append(&sb, ",\"path\":");
        sb_append_json_str(&sb, apps[i].path);
        sb_append(&sb, ",\"icon\":");
        bl_append_app_icon_data_uri(&sb, ws, nsstr(apps[i].path));
        sb_append_n(&sb, "}", 1);
    }
    sb_append_n(&sb, "]", 1);

    free(apps);
    objc_autoreleasePoolPop(pool);

    g_cached_apps_json = sb.data;
    return g_cached_apps_json ? g_cached_apps_json : "[]";
}

/* ---------- Push config / events to JS ---------- */

static void bl_push_config_to_js(void) {
    uint8_t buf[65536];
    int32_t n = bl_blood_get_config_json(buf, sizeof(buf) - 1);
    if (n < 0) return;
    buf[n] = '\0';

    StrBuf js;
    sb_init(&js, (size_t)n + 64);
    sb_append(&js, "window.__blConfig && window.__blConfig(");
    sb_append_n(&js, (const char *)buf, (size_t)n);
    sb_append(&js, ");");
    bl_eval_js(js.data);
    free(js.data);
}

static void bl_push_init_to_js(void) {
    uint8_t buf[65536];
    int32_t n = bl_blood_get_config_json(buf, sizeof(buf) - 1);
    if (n < 0) {
        memcpy(buf, "{\"hyper\":{\"enabled\":true,\"include_shift\":true,\"quick_press\":\"none\"},\"shortcuts\":[]}", 83);
        n = 83;
    }
    buf[n] = '\0';

    const char *apps_json = bl_get_apps_json();
    StrBuf js;
    sb_init(&js, (size_t)n + strlen(apps_json) + 128);
    sb_append(&js, "window.__blInit && window.__blInit(");
    sb_append_n(&js, (const char *)buf, (size_t)n);
    sb_append_n(&js, ",", 1);
    sb_append(&js, apps_json);
    sb_append(&js, ");");
    bl_eval_js(js.data);
    free(js.data);
}

void bl_ui_notify_reloaded(void) {
    bl_invalidate_apps_cache();
    if (g_window && g_webview) {
        bl_push_init_to_js();
    }
}

void bl_ui_on_recorded_key(uint16_t key_code, uint16_t mods) {
    char js[128];
    snprintf(js, sizeof(js), "window.__blRecorded && window.__blRecorded(%u, %u);",
             (unsigned)key_code, (unsigned)mods);
    bl_eval_js(js);
}

void bl_ui_on_recorded_cancel(void) {
    bl_eval_js("window.__blRecordCancelled && window.__blRecordCancelled();");
}

void bl_ui_on_recorded_clear(void) {
    bl_eval_js("window.__blRecordCleared && window.__blRecordCleared();");
}

/* ---------- WKScriptMessageHandler & NSWindowDelegate ---------- */

static void bl_handle_js_message(id self, SEL _cmd, id controller, id message) {
    (void)self; (void)_cmd; (void)controller;
    id body = ((id (*)(id, SEL))objc_msgSend)(message, sel_registerName("body"));
    const char *raw = nsstr_utf8(body);
    if (!raw || raw[0] == '\0') return;

    if (strcmp(raw, "ready") == 0) {
        bl_push_init_to_js();
        return;
    }
    if (strcmp(raw, "startRecord") == 0) {
        bl_set_recording(true);
        return;
    }
    if (strcmp(raw, "stopRecord") == 0) {
        bl_set_recording(false);
        return;
    }
    if (strcmp(raw, "close") == 0) {
        bl_set_recording(false);
        if (g_window) {
            ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("orderOut:"), nil);
        }
        return;
    }
    if (strncmp(raw, "clear\t", 6) == 0 && g_live_engine) {
        const char *app = raw + 6;
        bl_blood_set_shortcut((const uint8_t *)app, strlen(app), 0, 0, g_live_engine);
        bl_push_config_to_js();
        return;
    }
    if (strncmp(raw, "set\t", 4) == 0 && g_live_engine) {
        const char *p1 = raw + 4;
        const char *t1 = strchr(p1, '\t');
        if (!t1) return;
        const char *p2 = t1 + 1;
        const char *t2 = strchr(p2, '\t');
        if (!t2) return;
        uint16_t key_code = (uint16_t)atoi(p2);
        uint16_t mods = (uint16_t)atoi(t2 + 1);
        bl_blood_set_shortcut((const uint8_t *)p1, (size_t)(t1 - p1), key_code, mods, g_live_engine);
        bl_push_config_to_js();
        return;
    }
    if (strcmp(raw, "dragWindow") == 0) {
        if (g_window) {
            Class app_cls = objc_getClass("NSApplication");
            id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
            id ev = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("currentEvent"));
            if (ev) {
                ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("performWindowDragWithEvent:"), ev);
            }
        }
        return;
    }
    if (strcmp(raw, "pickFolder") == 0) {
        Class panel_cls = objc_getClass("NSOpenPanel");
        id panel = ((id (*)(id, SEL))objc_msgSend)((id)panel_cls, sel_registerName("openPanel"));
        ((void (*)(id, SEL, bool))objc_msgSend)(panel, sel_registerName("setCanChooseFiles:"), false);
        ((void (*)(id, SEL, bool))objc_msgSend)(panel, sel_registerName("setCanChooseDirectories:"), true);
        ((void (*)(id, SEL, bool))objc_msgSend)(panel, sel_registerName("setAllowsMultipleSelection:"), false);
        ((void (*)(id, SEL, id))objc_msgSend)(panel, sel_registerName("setPrompt:"), nsstr("Add Folder"));
        long resp = ((long (*)(id, SEL))objc_msgSend)(panel, sel_registerName("runModal"));
        if (resp == 1L /* NSModalResponseOK */) {
            id url = ((id (*)(id, SEL))objc_msgSend)(panel, sel_registerName("URL"));
            id path_ns = url ? ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path")) : nil;
            const char *path_s = nsstr_utf8(path_ns);
            if (path_s && path_s[0] != '\0') {
                StrBuf js;
                sb_init(&js, strlen(path_s) + 64);
                sb_append(&js, "window.__blPickedFolder && window.__blPickedFolder(");
                sb_append_json_str(&js, path_s);
                sb_append(&js, ");");
                bl_eval_js(js.data);
                free(js.data);
            }
        }
        return;
    }
    if (strncmp(raw, "setDirs\t", 8) == 0) {
        const char *dirs = raw + 8;
        bl_blood_set_app_dirs((const uint8_t *)dirs, strlen(dirs));
        bl_invalidate_apps_cache();
        bl_push_init_to_js();
        return;
    }
    if (strncmp(raw, "hyper\t", 6) == 0 && g_live_engine) {
        int en = 1, kk = 0, sh = 1, qp = 0;
        if (sscanf(raw + 6, "%d\t%d\t%d\t%d", &en, &kk, &sh, &qp) == 4) {
            bl_blood_set_hyper((uint8_t)en, (uint8_t)kk, (uint8_t)sh, (uint8_t)qp, g_live_engine);
            bl_push_config_to_js();
        }
        return;
    }
}

static void bl_window_will_close(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd; (void)note;
    bl_set_recording(false);
}

static id bl_make_script_handler(void) {
    static Class cls = Nil;
    if (!cls) {
        cls = objc_allocateClassPair(objc_getClass("NSObject"), "BLScriptHandler", 0);
        class_addMethod(cls, sel_registerName("userContentController:didReceiveScriptMessage:"),
                        (IMP)bl_handle_js_message, "v@:@@");
        class_addMethod(cls, sel_registerName("windowWillClose:"),
                        (IMP)bl_window_will_close, "v@:@");
        objc_registerClassPair(cls);
    }
    id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
}

static id bl_resolve_ui_html_url(void) {
    Class bundle_cls = objc_getClass("NSBundle");
    id main_bundle = ((id (*)(id, SEL))objc_msgSend)((id)bundle_cls, sel_registerName("mainBundle"));
    id res_url = ((id (*)(id, SEL, id, id))objc_msgSend)(
        main_bundle, sel_registerName("URLForResource:withExtension:"), nsstr("ui"), nsstr("html"));
    if (res_url) return res_url;

    const char *home = getenv("HOME");
    if (home) {
        char fallback[1024];
        snprintf(fallback, sizeof(fallback), "%s/projects/hyperemia/ui/index.html", home);
        Class url_cls = objc_getClass("NSURL");
        return ((id (*)(id, SEL, id))objc_msgSend)(
            (id)url_cls, sel_registerName("fileURLWithPath:"), nsstr(fallback));
    }
    return nil;
}

static void bl_install_edit_menu(id app) {
    static bool installed = false;
    if (installed) return;
    installed = true;

    Class menu_cls = objc_getClass("NSMenu");
    Class item_cls = objc_getClass("NSMenuItem");

    id main_menu = ((id (*)(id, SEL))objc_msgSend)((id)menu_cls, sel_registerName("alloc"));
    main_menu = ((id (*)(id, SEL, id))objc_msgSend)(main_menu, sel_registerName("initWithTitle:"), nsstr(""));

    id edit_item = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
    edit_item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        edit_item, sel_registerName("initWithTitle:action:keyEquivalent:"), nsstr("Edit"), NULL, nsstr(""));

    id edit_menu = ((id (*)(id, SEL))objc_msgSend)((id)menu_cls, sel_registerName("alloc"));
    edit_menu = ((id (*)(id, SEL, id))objc_msgSend)(edit_menu, sel_registerName("initWithTitle:"), nsstr("Edit"));

    struct { const char *title; const char *sel; const char *key; unsigned long mods; } items[] = {
        { "Undo",       "undo:",       "z", 1UL << 20 },
        { "Redo",       "redo:",       "z", (1UL << 20) | (1UL << 17) },
        { "Cut",        "cut:",        "x", 1UL << 20 },
        { "Copy",       "copy:",       "c", 1UL << 20 },
        { "Paste",      "paste:",      "v", 1UL << 20 },
        { "Select All", "selectAll:",  "a", 1UL << 20 },
    };
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        id mi = ((id (*)(id, SEL))objc_msgSend)((id)item_cls, sel_registerName("alloc"));
        mi = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
            mi, sel_registerName("initWithTitle:action:keyEquivalent:"),
            nsstr(items[i].title), sel_registerName(items[i].sel), nsstr(items[i].key));
        ((void (*)(id, SEL, unsigned long))objc_msgSend)(
            mi, sel_registerName("setKeyEquivalentModifierMask:"), items[i].mods);
        ((void (*)(id, SEL, id))objc_msgSend)(edit_menu, sel_registerName("addItem:"), mi);
    }

    ((void (*)(id, SEL, id))objc_msgSend)(edit_item, sel_registerName("setSubmenu:"), edit_menu);
    ((void (*)(id, SEL, id))objc_msgSend)(main_menu, sel_registerName("addItem:"), edit_item);
    ((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("setMainMenu:"), main_menu);
}

void bl_ui_open_window(void) {
    void *pool = objc_autoreleasePoolPush();

    Class app_cls = objc_getClass("NSApplication");
    id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
    bl_install_edit_menu(app);

    if (!g_window) {
        CGRect frame = CGRectMake(0, 0, 780, 580);
        /* Titled (1) | Closable (2) | Resizable (8) | FullSizeContentView (32768) */
        unsigned long style = 1UL | 2UL | 8UL | 32768UL;
        Class win_cls = objc_getClass("NSWindow");
        g_window = ((id (*)(id, SEL))objc_msgSend)((id)win_cls, sel_registerName("alloc"));
        g_window = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long, bool))objc_msgSend)(
            g_window, sel_registerName("initWithContentRect:styleMask:backing:defer:"),
            frame, style, 2UL /* NSBackingStoreBuffered */, false);

        ((void (*)(id, SEL, bool))objc_msgSend)(g_window, sel_registerName("setReleasedWhenClosed:"), false);
        ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("setTitle:"), nsstr("Hyperemia"));
        /* NSWindowTitleHidden = 1 */
        ((void (*)(id, SEL, long))objc_msgSend)(g_window, sel_registerName("setTitleVisibility:"), 1L);
        ((void (*)(id, SEL, bool))objc_msgSend)(g_window, sel_registerName("setTitlebarAppearsTransparent:"), true);
        ((void (*)(id, SEL, bool))objc_msgSend)(g_window, sel_registerName("setMovableByWindowBackground:"), true);

        Class app_appear = objc_getClass("NSAppearance");
        id dark = ((id (*)(id, SEL, id))objc_msgSend)(
            (id)app_appear, sel_registerName("appearanceNamed:"), nsstr("NSAppearanceNameDarkAqua"));
        if (dark) {
            ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("setAppearance:"), dark);
        }

        Class color_cls = objc_getClass("NSColor");
        id bg = ((id (*)(id, SEL, double, double, double, double))objc_msgSend)(
            (id)color_cls, sel_registerName("colorWithSRGBRed:green:blue:alpha:"),
            10.0 / 255.0, 10.0 / 255.0, 10.0 / 255.0, 1.0);
        ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("setBackgroundColor:"), bg);

        id handler = bl_make_script_handler();
        ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("setDelegate:"), handler);

        Class cfg_cls = objc_getClass("WKWebViewConfiguration");
        id wcfg = ((id (*)(id, SEL))objc_msgSend)((id)cfg_cls, sel_registerName("alloc"));
        wcfg = ((id (*)(id, SEL))objc_msgSend)(wcfg, sel_registerName("init"));
        id ucc = ((id (*)(id, SEL))objc_msgSend)(wcfg, sel_registerName("userContentController"));
        ((void (*)(id, SEL, id, id))objc_msgSend)(
            ucc, sel_registerName("addScriptMessageHandler:name:"), handler, nsstr("blood"));

        id content = ((id (*)(id, SEL))objc_msgSend)(g_window, sel_registerName("contentView"));
        CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(content, sel_registerName("bounds"));
        Class wv_cls = objc_getClass("WKWebView");
        g_webview = ((id (*)(id, SEL))objc_msgSend)((id)wv_cls, sel_registerName("alloc"));
        g_webview = ((id (*)(id, SEL, CGRect, id))objc_msgSend)(
            g_webview, sel_registerName("initWithFrame:configuration:"), bounds, wcfg);

        /* NSViewWidthSizable (2) | NSViewHeightSizable (16) */
        ((void (*)(id, SEL, unsigned long))objc_msgSend)(
            g_webview, sel_registerName("setAutoresizingMask:"), 2UL | 16UL);

        Class num_cls = objc_getClass("NSNumber");
        id no_num = ((id (*)(id, SEL, bool))objc_msgSend)((id)num_cls, sel_registerName("numberWithBool:"), false);
        ((void (*)(id, SEL, id, id))objc_msgSend)(
            g_webview, sel_registerName("setValue:forKey:"), no_num, nsstr("drawsBackground"));

        ((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("addSubview:"), g_webview);

        id html_url = bl_resolve_ui_html_url();
        if (html_url) {
            id dir_url = ((id (*)(id, SEL))objc_msgSend)(html_url, sel_registerName("URLByDeletingLastPathComponent"));
            ((id (*)(id, SEL, id, id))objc_msgSend)(
                g_webview, sel_registerName("loadFileURL:allowingReadAccessToURL:"), html_url, dir_url);
        }

        ((void (*)(id, SEL))objc_msgSend)(g_window, sel_registerName("center"));
    } else {
        bl_push_config_to_js();
        bl_eval_js("window.__blFocusSearch && window.__blFocusSearch();");
    }

    ((void (*)(id, SEL, bool))objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), true);
    ((void (*)(id, SEL, id))objc_msgSend)(g_window, sel_registerName("makeKeyAndOrderFront:"), nil);

    objc_autoreleasePoolPop(pool);
}
