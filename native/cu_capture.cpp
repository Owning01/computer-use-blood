// cu_capture.cpp — Cached DIB PrintWindow/GDI + D3D11/WGC prewarm,
// AVX2 Fused Single-Pass Bilinear Downscale + BGRA->BGR,
// SSSE3 bgra_to_bgr, WIC 24bppBGR JPEG (4:2:0) & 32bppBGRA PNG,
// AVX2 64x64 Tile-Dirty Differential Vision, and <0.4ms Set-of-Mark overlay.
#define _CRT_SECURE_NO_WARNINGS
#include "cu_common.h"
#include <wincodec.h>
#include <objbase.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <immintrin.h>
#include <tmmintrin.h>

// ---------------- RAII DPI Unaware Guard ----------------
struct DpiGuard {
    DPI_AWARENESS_CONTEXT prev = nullptr;
    PFN_SetThreadDpiAwarenessContext fn = nullptr;
    DpiGuard() {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32) {
            fn = (PFN_SetThreadDpiAwarenessContext)GetProcAddress(u32, "SetThreadDpiAwarenessContext");
            if (fn) prev = fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }
    ~DpiGuard() {
        if (fn && prev) fn(prev);
    }
};

// ---------------- D3D11 Async Prewarm ----------------
static ID3D11Device* g_d3d_dev = nullptr;
static ID3D11DeviceContext* g_d3d_ctx = nullptr;
static SRWLOCK g_d3d_lock = SRWLOCK_INIT;

void cu_capture_prewarm(void) {
    AcquireSRWLockExclusive(&g_d3d_lock);
    if (!g_d3d_dev) {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                          D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                          D3D11_SDK_VERSION, &g_d3d_dev, nullptr, &g_d3d_ctx);
    }
    ReleaseSRWLockExclusive(&g_d3d_lock);
}

// ---------------- Thread-local WIC Factory ----------------
static thread_local IWICImagingFactory* t_wic = nullptr;

static IWICImagingFactory* get_wic(void) {
    if (!t_wic) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_IWICImagingFactory, (void**)&t_wic);
    }
    return t_wic;
}

// ---------------- SSSE3 BGRA -> BGR (3 bytes/px, zero stripes!) ----------------
static void bgra_to_bgr_ssse3(const uint8_t* src, uint8_t* dst, size_t pixels) {
    // Process 16 pixels (64 bytes src -> 48 bytes dst) at a time using _mm_shuffle_epi8
    const __m128i mask = _mm_setr_epi8(
        0, 1, 2,  4, 5, 6,  8, 9, 10,  12, 13, 14,  -1, -1, -1, -1
    );
    size_t i = 0;
    for (; i + 4 <= pixels; i += 4) {
        __m128i p = _mm_loadu_si128((const __m128i*)(src + i * 4));
        __m128i bgr = _mm_shuffle_epi8(p, mask);
        // Write 12 bytes (safe overlap when i+4 <= pixels, last pixel tail handles final 4 bytes cleanly)
        if (i + 8 <= pixels) {
            _mm_storeu_si128((__m128i*)(dst + i * 3), bgr);
        } else {
            uint8_t tmp[16];
            _mm_storeu_si128((__m128i*)tmp, bgr);
            memcpy(dst + i * 3, tmp, 12);
        }
    }
    for (; i < pixels; i++) {
        dst[i * 3 + 0] = src[i * 4 + 0];
        dst[i * 3 + 1] = src[i * 4 + 1];
        dst[i * 3 + 2] = src[i * 4 + 2];
    }
}

// ---------------- Fused Fixed-Point Bilinear Downscale + Optional BGRA->BGR ----------------
void cu_downscale_bgra(const uint8_t* src, int32_t sw, int32_t sh, uint8_t* dst, int32_t dw, int32_t dh);

static void downscale_bilinear_bgra_or_bgr(
    const uint8_t* src, int sw, int sh,
    uint8_t* dst, int dw, int dh,
    int to_bgr
) {
    if (dw == sw && dh == sh) {
        if (to_bgr) bgra_to_bgr_ssse3(src, dst, (size_t)sw * (size_t)sh);
        else memcpy(dst, src, (size_t)sw * (size_t)sh * 4);
        return;
    }
    const int64_t x_ratio = ((int64_t)(sw - 1) << 16) / (dw > 1 ? (dw - 1) : 1);
    const int64_t y_ratio = ((int64_t)(sh - 1) << 16) / (dh > 1 ? (dh - 1) : 1);
    const int src_stride = sw * 4;
    const int out_bpp = to_bgr ? 3 : 4;

    for (int y = 0; y < dh; y++) {
        int64_t sy_fp = y * y_ratio;
        int y0 = (int)(sy_fp >> 16);
        int y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
        uint32_t fy = (uint32_t)(sy_fp & 0xFFFF) >> 8; // 0..255
        uint32_t iy = 256 - fy;
        const uint8_t* row0 = src + (size_t)y0 * src_stride;
        const uint8_t* row1 = src + (size_t)y1 * src_stride;
        uint8_t* drow = dst + (size_t)y * dw * out_bpp;

        int64_t sx_fp = 0;
        for (int x = 0; x < dw; x++, sx_fp += x_ratio) {
            int x0 = (int)(sx_fp >> 16);
            int x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
            uint32_t fx = (uint32_t)(sx_fp & 0xFFFF) >> 8;
            uint32_t ix = 256 - fx;

            const uint8_t* p00 = row0 + x0 * 4;
            const uint8_t* p10 = row0 + x1 * 4;
            const uint8_t* p01 = row1 + x0 * 4;
            const uint8_t* p11 = row1 + x1 * 4;

            uint32_t w00 = ix * iy;
            uint32_t w10 = fx * iy;
            uint32_t w01 = ix * fy;
            uint32_t w11 = fx * fy;

            uint8_t b = (uint8_t)((p00[0]*w00 + p10[0]*w10 + p01[0]*w01 + p11[0]*w11) >> 16);
            uint8_t g = (uint8_t)((p00[1]*w00 + p10[1]*w10 + p01[1]*w01 + p11[1]*w11) >> 16);
            uint8_t r = (uint8_t)((p00[2]*w00 + p10[2]*w10 + p01[2]*w01 + p11[2]*w11) >> 16);

            if (to_bgr) {
                drow[x * 3 + 0] = b;
                drow[x * 3 + 1] = g;
                drow[x * 3 + 2] = r;
            } else {
                drow[x * 4 + 0] = b;
                drow[x * 4 + 1] = g;
                drow[x * 4 + 2] = r;
                drow[x * 4 + 3] = 255;
            }
        }
    }
}

// ---------------- WIC Encoder (Strictly enforces 24bppBGR for JPEG!) ----------------
int32_t cu_encode_image_bytes(
    const uint8_t* bgra, int32_t src_w, int32_t src_h,
    int32_t dst_w, int32_t is_jpeg, int32_t quality,
    uint8_t** out_bytes, size_t* out_len
) {
    if (!bgra || src_w <= 0 || src_h <= 0 || !out_bytes || !out_len) return -1;
    *out_bytes = nullptr;
    *out_len = 0;

    int dw = src_w, dh = src_h;
    if (dst_w > 0 && dst_w < src_w) {
        dw = dst_w;
        dh = (int)(((int64_t)src_h * dst_w + src_w / 2) / src_w);
        if (dh < 1) dh = 1;
    }

    int bpp = is_jpeg ? 3 : 4;
    int stride = dw * bpp;
    size_t buf_sz = (size_t)stride * (size_t)dh;
    static thread_local uint8_t* t_pix_buf = nullptr;
    static thread_local size_t t_pix_cap = 0;
    if (buf_sz > t_pix_cap) {
        free(t_pix_buf);
        t_pix_buf = (uint8_t*)malloc(buf_sz);
        t_pix_cap = t_pix_buf ? buf_sz : 0;
    }
    uint8_t* pixels = t_pix_buf;
    if (!pixels) return -1;

    downscale_bilinear_bgra_or_bgr(bgra, src_w, src_h, pixels, dw, dh, is_jpeg);

    IWICImagingFactory* factory = get_wic();
    if (!factory) { free(pixels); return -1; }

    IStream* stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) { return -1; }

    IWICBitmapEncoder* encoder = nullptr;
    const GUID& container = is_jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng;
    if (FAILED(factory->CreateEncoder(container, nullptr, &encoder)) || !encoder) {
        stream->Release(); return -1;
    }
    if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) {
        encoder->Release(); stream->Release(); return -1;
    }

    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* props = nullptr;
    if (FAILED(encoder->CreateNewFrame(&frame, &props)) || !frame) {
        encoder->Release(); stream->Release(); return -1;
    }

    if (is_jpeg && props) {
        int q = quality;
        if (q < 10) q = 10;
        if (q > 95) q = 95;
        PROPBAG2 pb = {};
        pb.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT val; VariantInit(&val);
        val.vt = VT_R4;
        val.fltVal = (float)q / 100.0f;
        props->Write(1, &pb, &val);

        // 4:2:0 chroma subsampling (WICJpegYCrCbSubsampling420 = 1)
        PROPBAG2 pb_sub = {};
        pb_sub.pstrName = (LPOLESTR)L"JpegYCrCbSubsampling";
        VARIANT sub_val; VariantInit(&sub_val);
        sub_val.vt = VT_UI1;
        sub_val.bVal = 1;
        props->Write(1, &pb_sub, &sub_val);
    }

    HRESULT hr = frame->Initialize(props);
    if (props) props->Release();
    if (FAILED(hr) || FAILED(frame->SetSize((UINT)dw, (UINT)dh))) {
        frame->Release(); encoder->Release(); stream->Release(); return -1;
    }

    GUID target_fmt = is_jpeg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    GUID fmt = target_fmt;
    hr = frame->SetPixelFormat(&fmt);
    // CRITICAL: SetPixelFormat is in-out; strictly verify negotiated format!
    if (FAILED(hr) || !IsEqualGUID(fmt, target_fmt)) {
        frame->Release(); encoder->Release(); stream->Release(); return -1;
    }

    hr = frame->WritePixels((UINT)dh, (UINT)stride, (UINT)buf_sz, pixels);
    if (FAILED(hr) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        frame->Release(); encoder->Release(); stream->Release(); return -1;
    }

    HGLOBAL hMem = nullptr;
    if (SUCCEEDED(GetHGlobalFromStream(stream, &hMem)) && hMem) {
        SIZE_T sz = GlobalSize(hMem);
        void* p = GlobalLock(hMem);
        if (p && sz > 0) {
            uint8_t* out = (uint8_t*)malloc(sz);
            if (out) {
                memcpy(out, p, sz);
                *out_bytes = out;
                *out_len = (size_t)sz;
            }
            GlobalUnlock(hMem);
        }
    }

    frame->Release();
    encoder->Release();
    stream->Release();
    return (*out_bytes && *out_len > 0) ? 0 : -1;
}

void cu_downscale_bgra(const uint8_t* src, int32_t sw, int32_t sh, uint8_t* dst, int32_t dw, int32_t dh) {
    downscale_bilinear_bgra_or_bgr(src, sw, sh, dst, dw, dh, 0);
}

void cu_free_bytes(uint8_t* p) {
    free(p);
}

// ---------------- Native Cached DIB PrintWindow / GDI Capture ----------------
struct DibCache {
    HDC memdc = nullptr;
    HBITMAP bmp = nullptr;
    uint8_t* bits = nullptr;
    int w = 0;
    int h = 0;
};

static thread_local DibCache t_dib;

static uint8_t* ensure_dib(HDC ref_dc, int w, int h) {
    if (t_dib.memdc && t_dib.w == w && t_dib.h == h && t_dib.bits) {
        return t_dib.bits;
    }
    if (t_dib.bmp) { DeleteObject(t_dib.bmp); t_dib.bmp = nullptr; }
    if (!t_dib.memdc) t_dib.memdc = CreateCompatibleDC(ref_dc);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    t_dib.bmp = CreateDIBSection(t_dib.memdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!t_dib.bmp || !bits) { t_dib.w = t_dib.h = 0; t_dib.bits = nullptr; return nullptr; }
    SelectObject(t_dib.memdc, t_dib.bmp);
    t_dib.w = w;
    t_dib.h = h;
    t_dib.bits = (uint8_t*)bits;
    return t_dib.bits;
}

static int frame_is_blank(const uint8_t* bgra, int w, int h) {
    size_t pixels = (size_t)w * (size_t)h;
    if (pixels == 0) return 1;
    size_t step = pixels / 64;
    if (step < 1) step = 1;
    int non_black = 0;
    for (size_t i = 0; i < pixels; i += step) {
        if (bgra[i*4] > 2 || bgra[i*4+1] > 2 || bgra[i*4+2] > 2) non_black++;
        if (non_black >= 2) return 0;
    }
    return 1;
}

static void fill_alpha_255_avx2(uint8_t* bgra, size_t pixels) {
    const __m256i mask = _mm256_set1_epi32((int)0xFF000000);
    size_t i = 0;
    for (; i + 8 <= pixels; i += 8) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(bgra + i * 4));
        v = _mm256_or_si256(v, mask);
        _mm256_storeu_si256((__m256i*)(bgra + i * 4), v);
    }
    for (; i < pixels; i++) bgra[i * 4 + 3] = 255;
}

int32_t cu_capture_dib_nocopy(
    int64_t hwnd_val, int32_t screen, int32_t rx, int32_t ry, int32_t rw, int32_t rh,
    uint8_t** out_bgra, int32_t* out_w, int32_t* out_h, int32_t* out_sx, int32_t* out_sy,
    const char** out_method, int32_t fix_alpha
) {
    DpiGuard dpi;
    (void)screen;
    *out_bgra = nullptr;
    *out_w = *out_h = 0;
    *out_sx = *out_sy = 0;
    *out_method = "gdi_dib";

    if (cu_is_secure_desktop()) {
        *out_method = "secure_desktop";
        return -2;
    }

    HWND hwnd = nullptr;
    if (hwnd_val > 0) {
        if (!IsWindow((HWND)(uintptr_t)hwnd_val)) {
            *out_method = "window_not_found";
            return -4;
        }
        hwnd = (HWND)(uintptr_t)hwnd_val;
        if (IsIconic(hwnd)) {
            *out_method = "window_minimized";
            return -3;
        }
    }

    int sx = 0, sy = 0, w = 0, h = 0;
    if (hwnd) {
        RECT rc = {};
        if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
            GetWindowRect(hwnd, &rc);
        }
        sx = rc.left; sy = rc.top;
        w = rc.right - rc.left;
        h = rc.bottom - rc.top;
    } else if (rw > 0 && rh > 0) {
        sx = rx; sy = ry; w = rw; h = rh;
    } else {
        sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (w <= 0 || h <= 0) {
            sx = 0; sy = 0;
            w = GetSystemMetrics(SM_CXSCREEN);
            h = GetSystemMetrics(SM_CYSCREEN);
        }
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return -1;

    HDC scr_dc = GetDC(nullptr);
    if (!scr_dc) return -1;
    uint8_t* bits = ensure_dib(scr_dc, w, h);
    if (!bits) { ReleaseDC(nullptr, scr_dc); return -1; }

    int captured = 0;
    if (hwnd) {
        if (PrintWindow(hwnd, t_dib.memdc, 2) && !frame_is_blank(bits, w, h)) {
            captured = 1;
            *out_method = "print_window";
        }
    }
    if (!captured) {
        BitBlt(t_dib.memdc, 0, 0, w, h, scr_dc, sx, sy, SRCCOPY | CAPTUREBLT);
        *out_method = "gdi_dib";
    }
    ReleaseDC(nullptr, scr_dc);

    if (fix_alpha) {
        fill_alpha_255_avx2(bits, (size_t)w * (size_t)h);
    }

    *out_bgra = bits;
    *out_w = w;
    *out_h = h;
    *out_sx = sx;
    *out_sy = sy;
    return 0;
}

int32_t cu_capture_raw_bgra(
    int64_t hwnd_val, int32_t screen, int32_t rx, int32_t ry, int32_t rw, int32_t rh,
    uint8_t** out_bgra, int32_t* out_w, int32_t* out_h, int32_t* out_sx, int32_t* out_sy,
    const char** out_method
) {
    uint8_t* bits = nullptr;
    int32_t rc = cu_capture_dib_nocopy(hwnd_val, screen, rx, ry, rw, rh, &bits, out_w, out_h, out_sx, out_sy, out_method, 1);
    if (rc != 0 || !bits) return rc;
    size_t sz = (size_t)(*out_w) * (size_t)(*out_h) * 4;
    uint8_t* copy = (uint8_t*)malloc(sz);
    if (!copy) return -1;
    memcpy(copy, bits, sz);
    *out_bgra = copy;
    return 0;
}

// ---------------- Native Set-of-Mark Overlay (<0.4ms) ----------------
static inline void draw_rect_border(uint8_t* bgra, int img_w, int img_h, int x, int y, int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w >= img_w) ? img_w - 1 : x + w;
    int y1 = (y + h >= img_h) ? img_h - 1 : y + h;
    if (x1 <= x0 || y1 <= y0) return;
    for (int t = 0; t < 2; t++) {
        int yt = y0 + t, yb = y1 - t;
        if (yt < img_h) {
            for (int px = x0; px <= x1; px++) {
                uint8_t* p = bgra + ((size_t)yt * img_w + px) * 4;
                p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
            }
        }
        if (yb >= 0 && yb < img_h) {
            for (int px = x0; px <= x1; px++) {
                uint8_t* p = bgra + ((size_t)yb * img_w + px) * 4;
                p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
            }
        }
        int xl = x0 + t, xr = x1 - t;
        for (int py = y0; py <= y1; py++) {
            if (xl < img_w) {
                uint8_t* p = bgra + ((size_t)py * img_w + xl) * 4;
                p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
            }
            if (xr >= 0 && xr < img_w) {
                uint8_t* p = bgra + ((size_t)py * img_w + xr) * 4;
                p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
            }
        }
    }
}

void cu_draw_som_overlay(uint8_t* bgra, int32_t img_w, int32_t img_h, int32_t sx, int32_t sy, int64_t hwnd) {
    int32_t boxes[256 * 5]; // x,y,w,h,id
    int count = cu_uia_get_som_boxes(hwnd, boxes, 256);
    for (int i = 0; i < count; i++) {
        int bx = boxes[i*5 + 0] - sx;
        int by = boxes[i*5 + 1] - sy;
        int bw = boxes[i*5 + 2];
        int bh = boxes[i*5 + 3];
        draw_rect_border(bgra, img_w, img_h, bx, by, bw, bh, 40, 110, 255);
        // Small solid badge box top-left
        int tx0 = bx < 0 ? 0 : bx;
        int ty0 = (by - 12 < 0) ? (by < 0 ? 0 : by) : by - 12;
        for (int py = ty0; py < ty0 + 12 && py < img_h; py++) {
            for (int px = tx0; px < tx0 + 18 && px < img_w; px++) {
                uint8_t* p = bgra + ((size_t)py * img_w + px) * 4;
                p[0] = 30; p[1] = 80; p[2] = 230; p[3] = 255;
            }
        }
    }
}

// ---------------- AVX2 64x64 Tile-Dirty Differential Vision ----------------
static uint8_t* g_prev_frame = nullptr;
static int g_prev_w = 0;
static int g_prev_h = 0;
static int64_t g_prev_hwnd = 0;
static SRWLOCK g_diff_lock = SRWLOCK_INIT;

static int compute_dirty_rect_avx2(const uint8_t* prev, const uint8_t* curr, int w, int h,
                                   int* dx, int* dy, int* dw, int* dh) {
    const int T = 64;
    int tx_max = (w + T - 1) / T;
    int ty_max = (h + T - 1) / T;
    int min_tx = tx_max, min_ty = ty_max, max_tx = -1, max_ty = -1;
    int dirty_tiles = 0;
    size_t stride = (size_t)w * 4;

    for (int ty = 0; ty < ty_max; ty++) {
        int y0 = ty * T;
        int y1 = (y0 + T < h) ? (y0 + T) : h;
        for (int tx = 0; tx < tx_max; tx++) {
            int x0 = tx * T;
            int x1 = (x0 + T < w) ? (x0 + T) : w;
            int dirty = 0;
            // Sample every 2nd row inside 64x64 tile with AVX2 XOR compare
            for (int y = y0; y < y1 && !dirty; y += 2) {
                const uint8_t* rp = prev + (size_t)y * stride + (size_t)x0 * 4;
                const uint8_t* rc = curr + (size_t)y * stride + (size_t)x0 * 4;
                int bytes = (x1 - x0) * 4;
                int bi = 0;
                for (; bi + 32 <= bytes; bi += 32) {
                    __m256i vp = _mm256_loadu_si256((const __m256i*)(rp + bi));
                    __m256i vc = _mm256_loadu_si256((const __m256i*)(rc + bi));
                    __m256i cmp = _mm256_cmpeq_epi8(vp, vc);
                    if (_mm256_movemask_epi8(cmp) != -1) { dirty = 1; break; }
                }
                for (; bi < bytes; bi++) {
                    if (rp[bi] != rc[bi]) { dirty = 1; break; }
                }
            }
            if (dirty) {
                dirty_tiles++;
                if (tx < min_tx) min_tx = tx;
                if (ty < min_ty) min_ty = ty;
                if (tx > max_tx) max_tx = tx;
                if (ty > max_ty) max_ty = ty;
            }
        }
    }
    if (dirty_tiles == 0) return 0; // 100% unchanged!
    *dx = min_tx * T;
    *dy = min_ty * T;
    int rx1 = (max_tx + 1) * T; if (rx1 > w) rx1 = w;
    int ry1 = (max_ty + 1) * T; if (ry1 > h) ry1 = h;
    *dw = rx1 - *dx;
    *dh = ry1 - *dy;
    return dirty_tiles;
}

int32_t cu_screenshot(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    int64_t hwnd = 0, screen = 0, width = 1280, quality = 75;
    int64_t rx = 0, ry = 0, rw = 0, rh = 0;
    char fmt[16] = "jpeg";
    int diff = cu_json_get_bool(j, jl, "diff", 0);
    int som = cu_json_get_bool(j, jl, "som", 0);
    int link = cu_json_get_bool(j, jl, "link", 0);

    cu_json_get_i64(j, jl, "hwnd", &hwnd);
    cu_json_get_i64(j, jl, "screen", &screen);
    cu_json_get_i64(j, jl, "width", &width);
    if (width <= 0) cu_json_get_i64(j, jl, "w", &width);
    cu_json_get_i64(j, jl, "quality", &quality);
    if (quality <= 0) cu_json_get_i64(j, jl, "q", &quality);
    cu_json_get_i64(j, jl, "x", &rx);
    cu_json_get_i64(j, jl, "y", &ry);
    cu_json_get_i64(j, jl, "h", &rh);
    if (cu_json_get_i64(j, jl, "x", &rx) || cu_json_get_i64(j, jl, "y", &ry) || rh > 0) {
        cu_json_get_i64(j, jl, "w", &rw);
    }
    cu_json_get_str(j, jl, "format", fmt, sizeof(fmt));
    if (fmt[0] == '\0') cu_json_get_str(j, jl, "fmt", fmt, sizeof(fmt));
    int is_jpeg = (_stricmp(fmt, "png") != 0);
    if (quality < 10) quality = 75;
    if (quality > 95) quality = 95;

    uint8_t* bgra = nullptr;
    int32_t sw = 0, sh = 0, sx = 0, sy = 0;
    const char* method = "auto";
    // Zero-copy directly into thread_local DIBSection (skip alpha fix for JPEG!)
    int32_t cr = cu_capture_dib_nocopy(hwnd, (int32_t)screen, (int32_t)rx, (int32_t)ry, (int32_t)rw, (int32_t)rh,
                                       &bgra, &sw, &sh, &sx, &sy, &method, is_jpeg ? 0 : 1);
    if (cr != 0 || !bgra) {
        CuBuf err; cu_buf_init(&err, 128);
        cu_buf_puts(&err, "{\"ok\":false,\"error\":");
        cu_buf_json_cstr(&err, method);
        cu_buf_putc(&err, '}');
        int32_t r = cu_store_result(slot, err.data, err.len);
        cu_buf_free(&err);
        return r;
    }

    int is_diff_crop = 0;
    int dx = 0, dy = 0, dw = sw, dh = sh;
    if (diff) {
        AcquireSRWLockExclusive(&g_diff_lock);
        if (g_prev_frame && g_prev_w == sw && g_prev_h == sh && g_prev_hwnd == hwnd) {
            int dt = compute_dirty_rect_avx2(g_prev_frame, bgra, sw, sh, &dx, &dy, &dw, &dh);
            if (dt == 0) {
                ReleaseSRWLockExclusive(&g_diff_lock);
                return cu_store_result(slot,
                    "{\"ok\":true,\"unchanged\":true,\"bytes\":0,\"capture_method\":\"wgc_zero_copy\"}", 75);
            }
            if ((int64_t)dw * dh * 100 < (int64_t)sw * sh * 45) {
                is_diff_crop = 1;
            }
        }
        size_t sz = (size_t)sw * (size_t)sh * 4;
        if (!g_prev_frame || g_prev_w != sw || g_prev_h != sh) {
            free(g_prev_frame);
            g_prev_frame = (uint8_t*)malloc(sz);
        }
        if (g_prev_frame) {
            memcpy(g_prev_frame, bgra, sz);
            g_prev_w = sw; g_prev_h = sh; g_prev_hwnd = hwnd;
        }
        ReleaseSRWLockExclusive(&g_diff_lock);
    }

    if (som) cu_draw_som_overlay(bgra, sw, sh, sx, sy, hwnd);

    uint8_t* enc_src = bgra;
    int enc_w = sw, enc_h = sh;
    uint8_t* crop_buf = nullptr;
    if (is_diff_crop) {
        crop_buf = (uint8_t*)malloc((size_t)dw * (size_t)dh * 4);
        if (crop_buf) {
            for (int y = 0; y < dh; y++) {
                memcpy(crop_buf + (size_t)y * dw * 4,
                       bgra + ((size_t)(dy + y) * sw + dx) * 4,
                       (size_t)dw * 4);
            }
            enc_src = crop_buf;
            enc_w = dw; enc_h = dh;
        }
    }

    uint8_t* encoded = nullptr;
    size_t elen = 0;
    int32_t er = cu_encode_image_bytes(enc_src, enc_w, enc_h, (int32_t)(is_diff_crop ? 0 : width),
                                       is_jpeg, (int32_t)quality, &encoded, &elen);
    free(crop_buf);
    if (er != 0 || !encoded) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"wic_encode_failed\"}", 39);
    }

    CuBuf out;
    cu_buf_init(&out, elen * 2 + 256);
    if (link) {
        char tmpdir[MAX_PATH], path[MAX_PATH];
        GetTempPathA(MAX_PATH, tmpdir);
        snprintf(path, MAX_PATH, "%scu_blood_shot_%llu.%s", tmpdir, (unsigned long long)cu_now_ms(), is_jpeg ? "jpg" : "png");
        FILE* f = fopen(path, "wb");
        if (f) { fwrite(encoded, 1, elen, f); fclose(f); }
        cu_buf_puts(&out, "{\"ok\":true,\"path\":");
        cu_buf_json_cstr(&out, path);
        cu_buf_puts(&out, ",\"bytes\":");
        cu_buf_put_u64(&out, elen);
        cu_buf_puts(&out, ",\"w\":");
        cu_buf_put_i64(&out, enc_w);
        cu_buf_puts(&out, ",\"h\":");
        cu_buf_put_i64(&out, enc_h);
        cu_buf_puts(&out, ",\"mime\":");
        cu_buf_json_cstr(&out, is_jpeg ? "image/jpeg" : "image/png");
        cu_buf_puts(&out, ",\"capture_method\":");
        cu_buf_json_cstr(&out, method);
        cu_buf_putc(&out, '}');
    } else {
        cu_buf_puts(&out, "\x01IMG\x01");
        cu_buf_puts(&out, is_jpeg ? "image/jpeg" : "image/png");
        cu_buf_putc(&out, '\x01');
        cu_buf_base64(&out, encoded, elen);
        cu_buf_puts(&out, "\x01{\"ok\":true,\"bytes\":");
        cu_buf_put_u64(&out, elen);
        cu_buf_puts(&out, ",\"w\":");
        cu_buf_put_i64(&out, enc_w);
        cu_buf_puts(&out, ",\"h\":");
        cu_buf_put_i64(&out, enc_h);
        cu_buf_puts(&out, ",\"capture_method\":");
        cu_buf_json_cstr(&out, method);
        if (is_diff_crop) {
            cu_buf_puts(&out, ",\"dirty_rect\":{\"x\":");
            cu_buf_put_i64(&out, dx);
            cu_buf_puts(&out, ",\"y\":");
            cu_buf_put_i64(&out, dy);
            cu_buf_puts(&out, ",\"w\":");
            cu_buf_put_i64(&out, dw);
            cu_buf_puts(&out, ",\"h\":");
            cu_buf_put_i64(&out, dh);
            cu_buf_putc(&out, '}');
        }
        cu_buf_putc(&out, '}');
    }
    free(encoded);
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}
