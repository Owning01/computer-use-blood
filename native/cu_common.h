#pragma once
#ifndef CU_COMMON_H
#define CU_COMMON_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Growable UTF-8 byte buffer ----
typedef struct CuBuf {
    char* data;
    size_t len;
    size_t cap;
} CuBuf;

static inline void cu_buf_init(CuBuf* b, size_t initial_cap) {
    b->cap = initial_cap > 0 ? initial_cap : 256;
    b->data = (char*)malloc(b->cap);
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

static inline void cu_buf_free(CuBuf* b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static inline int cu_buf_reserve(CuBuf* b, size_t extra) {
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return 1;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < need) ncap *= 2;
    char* nd = (char*)realloc(b->data, ncap);
    if (!nd) return 0;
    b->data = nd;
    b->cap = ncap;
    return 1;
}

static inline void cu_buf_push(CuBuf* b, const char* s, size_t n) {
    if (!s || n == 0) return;
    if (!cu_buf_reserve(b, n)) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static inline void cu_buf_puts(CuBuf* b, const char* s) {
    if (s) cu_buf_push(b, s, strlen(s));
}

static inline void cu_buf_putc(CuBuf* b, char c) {
    if (!cu_buf_reserve(b, 1)) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static inline void cu_buf_put_i64(CuBuf* b, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    if (n > 0) cu_buf_push(b, tmp, (size_t)n);
}

static inline void cu_buf_put_u64(CuBuf* b, uint64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v);
    if (n > 0) cu_buf_push(b, tmp, (size_t)n);
}

static inline void cu_buf_json_str(CuBuf* b, const char* s, size_t n) {
    cu_buf_putc(b, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  cu_buf_push(b, "\\\"", 2); break;
            case '\\': cu_buf_push(b, "\\\\", 2); break;
            case '\b': cu_buf_push(b, "\\b", 2); break;
            case '\f': cu_buf_push(b, "\\f", 2); break;
            case '\n': cu_buf_push(b, "\\n", 2); break;
            case '\r': cu_buf_push(b, "\\r", 2); break;
            case '\t': cu_buf_push(b, "\\t", 2); break;
            default:
                if (c < 0x20) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                    cu_buf_push(b, esc, 6);
                } else {
                    cu_buf_putc(b, (char)c);
                }
                break;
        }
    }
    cu_buf_putc(b, '"');
}

static inline void cu_buf_json_cstr(CuBuf* b, const char* s) {
    if (!s) s = "";
    cu_buf_json_str(b, s, strlen(s));
}

static inline int cu_write_out_slice(const char* src, size_t src_len, uint8_t* out, size_t out_cap) {
    if (!out || out_cap == 0) return -(int)(src_len > 0 ? src_len : 1);
    if (src_len > out_cap) return -(int)src_len;
    if (src_len > 0) memcpy(out, src, src_len);
    return (int)src_len;
}

static inline size_t cu_utf16_to_utf8(const wchar_t* w, int wlen, char* out, size_t cap) {
    if (!w || cap == 0) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, wlen, out, (int)cap - 1, NULL, NULL);
    if (n < 0) n = 0;
    out[n] = '\0';
    return (size_t)n;
}

static inline size_t cu_utf8_to_utf16(const char* s, size_t slen, wchar_t* out, size_t wcap) {
    if (!s || wcap == 0) return 0;
    if (slen == 0) { out[0] = L'\0'; return 0; }
    int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)slen, out, (int)wcap - 1);
    if (n < 0) n = 0;
    out[n] = L'\0';
    return (size_t)n;
}

static inline uint64_t cu_now_ms(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (uint64_t)(u.QuadPart / 10000ULL - 11644473600000ULL);
}

static inline double cu_now_us(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart * 1000000.0 / (double)freq.QuadPart;
}

// Base64 encode directly into CuBuf
static inline void cu_buf_base64(CuBuf* b, const uint8_t* data, size_t len) {
    static const char tbl[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((len + 2) / 3) * 4;
    if (!cu_buf_reserve(b, out_len)) return;
    char* dst = b->data + b->len;
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i+1] << 8) | data[i+2];
        dst[0] = tbl[(v >> 18) & 63];
        dst[1] = tbl[(v >> 12) & 63];
        dst[2] = tbl[(v >> 6) & 63];
        dst[3] = tbl[v & 63];
        dst += 4;
        i += 3;
    }
    if (i < len) {
        uint32_t v = ((uint32_t)data[i] << 16) | (i + 1 < len ? ((uint32_t)data[i+1] << 8) : 0);
        dst[0] = tbl[(v >> 18) & 63];
        dst[1] = tbl[(v >> 12) & 63];
        dst[2] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        dst[3] = '=';
        dst += 4;
    }
    b->len = (size_t)(dst - b->data);
    b->data[b->len] = '\0';
}

// Shared JSON string getter for flat JSON objects sent across FFI
static inline int cu_json_get_str(const char* json, size_t jlen, const char* key, char* out, size_t ocap) {
    if (!json || !key || !out || ocap == 0) return 0;
    out[0] = '\0';
    char pat[128];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0) return 0;
    const char* p = json;
    const char* end = json + jlen;
    while (p < end) {
        const char* hit = (const char*)memchr(p, '"', (size_t)(end - p));
        if (!hit || (size_t)(end - hit) < (size_t)pn) return 0;
        if (memcmp(hit, pat, (size_t)pn) == 0) {
            const char* c = hit + pn;
            while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
            if (c < end && *c == ':') {
                c++;
                while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
                if (c < end && *c == '"') {
                    c++;
                    size_t oi = 0;
                    while (c < end && *c != '"') {
                        if (*c == '\\' && c + 1 < end) {
                            c++;
                            char ec = *c;
                            if (ec == 'n') ec = '\n';
                            else if (ec == 'r') ec = '\r';
                            else if (ec == 't') ec = '\t';
                            else if (ec == 'b') ec = '\b';
                            else if (ec == 'f') ec = '\f';
                            if (oi + 1 < ocap) out[oi++] = ec;
                        } else {
                            if (oi + 1 < ocap) out[oi++] = *c;
                        }
                        c++;
                    }
                    out[oi] = '\0';
                    return 1;
                }
                return 0;
            }
        }
        p = hit + 1;
    }
    return 0;
}

static inline int cu_json_get_i64(const char* json, size_t jlen, const char* key, int64_t* out) {
    if (!json || !key || !out) return 0;
    char pat[128];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0) return 0;
    const char* p = json;
    const char* end = json + jlen;
    while (p < end) {
        const char* hit = (const char*)memchr(p, '"', (size_t)(end - p));
        if (!hit || (size_t)(end - hit) < (size_t)pn) return 0;
        if (memcmp(hit, pat, (size_t)pn) == 0) {
            const char* c = hit + pn;
            while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
            if (c < end && *c == ':') {
                c++;
                while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
                if (c < end && ((*c >= '0' && *c <= '9') || *c == '-')) {
                    char num[32];
                    size_t ni = 0;
                    while (c < end && ni + 1 < sizeof(num) && ((*c >= '0' && *c <= '9') || *c == '-')) num[ni++] = *c++;
                    num[ni] = '\0';
                    *out = strtoll(num, NULL, 10);
                    return 1;
                }
                return 0;
            }
        }
        p = hit + 1;
    }
    return 0;
}

static inline int cu_json_get_bool(const char* json, size_t jlen, const char* key, int def_val) {
    if (!json || !key) return def_val;
    char pat[128];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0) return def_val;
    const char* p = json;
    const char* end = json + jlen;
    while (p < end) {
        const char* hit = (const char*)memchr(p, '"', (size_t)(end - p));
        if (!hit || (size_t)(end - hit) < (size_t)pn) return def_val;
        if (memcmp(hit, pat, (size_t)pn) == 0) {
            const char* c = hit + pn;
            while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
            if (c < end && *c == ':') {
                c++;
                while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
                if ((size_t)(end - c) >= 4 && memcmp(c, "true", 4) == 0) return 1;
                if ((size_t)(end - c) >= 5 && memcmp(c, "false", 5) == 0) return 0;
                return def_val;
            }
        }
        p = hit + 1;
    }
    return def_val;
}

// Shared DPI guard (for C callers)
typedef DPI_AWARENESS_CONTEXT (*PFN_SetThreadDpiAwarenessContext)(DPI_AWARENESS_CONTEXT);

// Shared dynamic result cache for Blood two-step pull (avoids fixed buffer limits!)
typedef struct CuSlot {
    char* data;
    size_t len;
} CuSlot;

int32_t cu_result_len(int32_t slot);
int32_t cu_result_copy(int32_t slot, uint8_t* out, size_t out_cap);
int32_t cu_store_result(int32_t slot, const char* data, size_t len);

// Core system / lifecycle
void cu_prewarm(void);
void cu_cleanup_old(void);
int32_t cu_is_secure_desktop(void);
int32_t cu_get_exe_path(uint8_t* out, size_t out_cap);
int32_t cu_foreground_hwnd(void);
uint64_t cu_ui_epoch(void);
int32_t cu_events_active(void);

// Lock (Kernel Named Mutex + 64KB Shared Memory)
int32_t cu_lock_op(const uint8_t* args, size_t args_len, int32_t slot);

// Windows & system
int32_t cu_list_windows(const uint8_t* filter, size_t filter_len, int32_t slot);
int32_t cu_window_action(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_screen_info(int32_t slot);
int32_t cu_active_window(int32_t slot);
int32_t cu_clipboard_op(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_hotkey(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_upload_file(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_login(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_wait_download(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_shell(const uint8_t* args, size_t args_len, int32_t slot);

// Capture / SIMD / WIC / Tile-Diff / SoM (cu_capture.cpp)
void cu_capture_prewarm(void);
int32_t cu_capture_raw_bgra(int64_t hwnd, int32_t screen, int32_t x, int32_t y, int32_t w, int32_t h,
                            uint8_t** out_bgra, int32_t* out_w, int32_t* out_h, int32_t* out_sx, int32_t* out_sy,
                            const char** out_method);
int32_t cu_capture_dib_nocopy(int64_t hwnd, int32_t screen, int32_t x, int32_t y, int32_t w, int32_t h,
                              uint8_t** out_bgra, int32_t* out_w, int32_t* out_h, int32_t* out_sx, int32_t* out_sy,
                              const char** out_method, int32_t fix_alpha);
int32_t cu_screenshot(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_encode_image_bytes(const uint8_t* bgra, int32_t src_w, int32_t src_h,
                              int32_t dst_w, int32_t is_jpeg, int32_t quality,
                              uint8_t** out_bytes, size_t* out_len);
void cu_downscale_bgra(const uint8_t* src, int32_t sw, int32_t sh, uint8_t* dst, int32_t dw, int32_t dh);
void cu_free_bytes(uint8_t* p);
void cu_draw_som_overlay(uint8_t* bgra, int32_t img_w, int32_t img_h, int32_t sx, int32_t sy, int64_t hwnd);

// UIA / SetWinEventHook / Background actions / Form / Barrier (cu_uia.cpp)
void cu_uia_ensure_events(void);
int32_t cu_uia_doctor(CuBuf* out);
int32_t cu_uia_observe(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_uia_act(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_uia_form_fill(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_uia_pass_barrier(const uint8_t* args, size_t args_len, int32_t slot);
int32_t cu_uia_wait_stable(int64_t hwnd, int32_t timeout_ms, uint64_t start_epoch);
int32_t cu_uia_get_som_boxes(int64_t hwnd, int32_t* out_xywh_id, int32_t max_boxes);
int32_t cu_uia_get_last_win_rect(int32_t* out_x, int32_t* out_y, int32_t* out_w, int32_t* out_h);

// Zero-encode WinRT OCR (cu_ocr.cpp)
int32_t cu_ocr_bgra(const uint8_t* bgra, int32_t w, int32_t h, int32_t sx, int32_t sy, CuBuf* out_json);
int32_t cu_ocr_tool(const uint8_t* args, size_t args_len, int32_t slot);

// Persistent Winsock2 CDP HTTP/WebSocket pool (cu_sys.c)
int32_t cu_cdp_http_get(int32_t port, const uint8_t* path, size_t path_len, int32_t slot);
int32_t cu_cdp_ws_send(int32_t port, const uint8_t* ws_url, size_t ws_len,
                       const uint8_t* payload, size_t payload_len, int32_t timeout_ms, int32_t slot);
int32_t cu_cdp_ws_call_port(int32_t port, const uint8_t* payload, size_t payload_len,
                            int32_t timeout_ms, int32_t slot);

// Doctor
int32_t cu_doctor(int32_t strict, int32_t slot);

// Stdin/Stdout helper (binary safe line read & locked write for concurrency)
int32_t cu_stdio_read_line(int32_t slot);
void cu_stdio_write_line(const uint8_t* data, size_t len);
void cu_sleep_ms(int32_t ms);
int32_t cu_pool_start(void);
void cu_pool_submit(int32_t slot);
void cu_pool_drain(void);
int64_t cu_now_ms_ffi(void);

#ifdef __cplusplus
}
#endif

#endif // CU_COMMON_H
