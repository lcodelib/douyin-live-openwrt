#include "sign.h"
#include "sign_embed.h"

#include "quickjs.h"

#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static JSRuntime *g_rt;
static JSContext *g_ctx;
static char *g_loaded;

static JSValue js_console_log(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)ctx;
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_UNDEFINED;
}

static void md5_hex(const char *s, char out[33]) {
    unsigned char dig[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    static const char hex[] = "0123456789abcdef";
    unsigned int i;
    EVP_Digest(s, strlen(s), dig, &len, EVP_md5(), NULL);
    for (i = 0; i < len && i < 16; i++) {
        out[i * 2] = hex[dig[i] >> 4];
        out[i * 2 + 1] = hex[dig[i] & 0xf];
    }
    out[len * 2] = '\0';
}

static char *copy_embed(size_t *len) {
    char *buf = malloc(sign_embed_len + 1);
    if (!buf) {
        return NULL;
    }
    memcpy(buf, sign_embed, sign_embed_len);
    buf[sign_embed_len] = '\0';
    *len = sign_embed_len;
    return buf;
}

static char *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    n = ftell(f);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[n] = '\0';
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static void report_exception(JSContext *ctx, const char *what) {
    JSValue exc = JS_GetException(ctx);
    const char *s = JS_ToCString(ctx, exc);
    fprintf(stderr, "%s: %s\n", what, s ? s : "unknown");
    if (s) {
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, exc);
}

static void engine_free(void) {
    free(g_loaded);
    g_loaded = NULL;
    if (g_ctx) {
        JS_FreeContext(g_ctx);
        g_ctx = NULL;
    }
    if (g_rt) {
        JS_FreeRuntime(g_rt);
        g_rt = NULL;
    }
}

static int engine_init(const char *path) {
    size_t len = 0;
    char *src;
    JSValue global;
    JSValue console;
    JSValue ret;
    if (g_ctx && g_loaded && strcmp(g_loaded, path) == 0) {
        return 0;
    }
    engine_free();
    src = (path && path[0]) ? read_all(path, &len) : NULL;
    if (!src) {
        src = copy_embed(&len);
        if (!src) {
            fprintf(stderr, "无法读取签名脚本 %s\n", path ? path : "");
            return -1;
        }
        fprintf(stderr, "未找到 %s，改用内置签名脚本\n", (path && path[0]) ? path : "sign.js");
    }
    g_rt = JS_NewRuntime();
    if (!g_rt) {
        free(src);
        fprintf(stderr, "无法创建 QuickJS 运行时\n");
        return -1;
    }
    JS_SetMaxStackSize(g_rt, 8 * 1024 * 1024);
    g_ctx = JS_NewContext(g_rt);
    if (!g_ctx) {
        free(src);
        engine_free();
        fprintf(stderr, "无法创建 QuickJS 上下文\n");
        return -1;
    }
    global = JS_GetGlobalObject(g_ctx);
    console = JS_NewObject(g_ctx);
    JS_SetPropertyStr(g_ctx, console, "log", JS_NewCFunction(g_ctx, js_console_log, "log", 1));
    JS_SetPropertyStr(g_ctx, global, "console", console);
    JS_FreeValue(g_ctx, global);
    ret = JS_Eval(g_ctx, src, len, path, JS_EVAL_TYPE_GLOBAL);
    free(src);
    if (JS_IsException(ret)) {
        report_exception(g_ctx, "签名脚本加载失败");
        engine_free();
        return -1;
    }
    JS_FreeValue(g_ctx, ret);
    g_loaded = strdup(path);
    if (!g_loaded) {
        engine_free();
        return -1;
    }
    return 0;
}

int sign_xbogus(const char *sign_js, const char *room_id, const char *user_unique_id, char **out) {
    char stub_src[512];
    char stub[33];
    JSValue global;
    JSValue fn;
    JSValue arg;
    JSValue result;
    JSValue xb;
    const char *s;
    *out = NULL;
    snprintf(stub_src, sizeof stub_src,
             "live_id=1,aid=2079,version_code=2.2.9,webcast_sdk_version=1520,"
             "room_id=%s,sub_room_id=,sub_channel_id=,did_rule=3,user_unique_id=%s,"
             "device_platform=windows,device_type=,ac=,identity=audience",
             room_id, user_unique_id);
    md5_hex(stub_src, stub);
    if (engine_init(sign_js) != 0) {
        return -1;
    }
    global = JS_GetGlobalObject(g_ctx);
    fn = JS_GetPropertyStr(g_ctx, global, "get_signature");
    JS_FreeValue(g_ctx, global);
    if (JS_IsException(fn) || !JS_IsFunction(g_ctx, fn)) {
        fprintf(stderr, "签名脚本里没有 get_signature\n");
        JS_FreeValue(g_ctx, fn);
        return -1;
    }
    arg = JS_NewString(g_ctx, stub);
    result = JS_Call(g_ctx, fn, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(g_ctx, arg);
    JS_FreeValue(g_ctx, fn);
    if (JS_IsException(result)) {
        report_exception(g_ctx, "签名计算失败");
        return -1;
    }
    xb = JS_GetPropertyStr(g_ctx, result, "X-Bogus");
    JS_FreeValue(g_ctx, result);
    if (JS_IsException(xb) || !JS_IsString(xb)) {
        if (JS_IsException(xb)) {
            report_exception(g_ctx, "读取 X-Bogus 失败");
        } else {
            fprintf(stderr, "签名结果里没有 X-Bogus\n");
            JS_FreeValue(g_ctx, xb);
        }
        return -1;
    }
    s = JS_ToCString(g_ctx, xb);
    if (s && s[0]) {
        *out = strdup(s);
    }
    if (s) {
        JS_FreeCString(g_ctx, s);
    }
    JS_FreeValue(g_ctx, xb);
    return *out ? 0 : -1;
}
