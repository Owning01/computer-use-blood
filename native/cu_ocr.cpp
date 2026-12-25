// cu_ocr.cpp — Cached MTA WinRT OcrEngine using pure COM/WinRT C ABI
// Zero-copy LockBuffer + IMemoryBufferByteAccess + auto-downscale >1280px.
#define _CRT_SECURE_NO_WARNINGS
#include "cu_common.h"
#include <objbase.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.media.ocr.h>
#include <windows.graphics.imaging.h>
#include <windows.foundation.h>

// IMemoryBufferByteAccess IID: {5B0D3235-4DBA-4D44-865E-8F1D0E4FD04D}
MIDL_INTERFACE("5B0D3235-4DBA-4D44-865E-8F1D0E4FD04D")
IMemoryBufferByteAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetBuffer(BYTE** value, UINT32* capacity) = 0;
};

static thread_local int t_winrt_init = 0;
static thread_local ABI::Windows::Media::Ocr::IOcrEngine* t_ocr_engine = nullptr;
static thread_local ABI::Windows::Graphics::Imaging::ISoftwareBitmapFactory* t_sb_fac = nullptr;

static int ensure_ocr_engine(void) {
    if (!t_winrt_init) {
        RoInitialize(RO_INIT_MULTITHREADED);
        t_winrt_init = 1;
    }
    if (!t_ocr_engine) {
        HSTRING hOcrClass = nullptr;
        const wchar_t* ocr_name = L"Windows.Media.Ocr.OcrEngine";
        WindowsCreateString(ocr_name, (UINT32)wcslen(ocr_name), &hOcrClass);
        ABI::Windows::Media::Ocr::IOcrEngineStatics* ocr_stat = nullptr;
        HRESULT hr = RoGetActivationFactory(hOcrClass, __uuidof(ABI::Windows::Media::Ocr::IOcrEngineStatics), (void**)&ocr_stat);
        WindowsDeleteString(hOcrClass);
        if (FAILED(hr) || !ocr_stat) return 0;
        hr = ocr_stat->TryCreateFromUserProfileLanguages(&t_ocr_engine);
        ocr_stat->Release();
        if (FAILED(hr) || !t_ocr_engine) return 0;
    }
    if (!t_sb_fac) {
        HSTRING hSbClass = nullptr;
        const wchar_t* sb_name = L"Windows.Graphics.Imaging.SoftwareBitmap";
        WindowsCreateString(sb_name, (UINT32)wcslen(sb_name), &hSbClass);
        HRESULT hr = RoGetActivationFactory(hSbClass, __uuidof(ABI::Windows::Graphics::Imaging::ISoftwareBitmapFactory), (void**)&t_sb_fac);
        WindowsDeleteString(hSbClass);
        if (FAILED(hr) || !t_sb_fac) return 0;
    }
    return 1;
}

static int32_t ocr_bgra_impl(const uint8_t* bgra, int32_t w, int32_t h, int32_t sx, int32_t sy, int32_t max_results, CuBuf* out_json) {
    if (!bgra || w <= 0 || h <= 0 || !out_json) return 0;
    if (!ensure_ocr_engine()) return 0;

    // Auto-downscale > 1280px for ultra-fast WinRT OCR (scales coordinates back accurately)
    int32_t ow = w, oh = h;
    float scale = 1.0f;
    static thread_local uint8_t* t_scaled = nullptr;
    static thread_local size_t t_scaled_cap = 0;
    const uint8_t* src = bgra;
    if (w > 1280) {
        ow = 1280;
        oh = (int32_t)(((int64_t)h * 1280 + w / 2) / w);
        if (oh < 1) oh = 1;
        scale = (float)w / (float)ow;
        size_t need = (size_t)ow * (size_t)oh * 4;
        if (need > t_scaled_cap) {
            free(t_scaled);
            t_scaled = (uint8_t*)malloc(need);
            t_scaled_cap = t_scaled ? need : 0;
        }
        if (t_scaled) {
            cu_downscale_bgra(bgra, w, h, t_scaled, ow, oh);
            src = t_scaled;
        } else {
            ow = w; oh = h; scale = 1.0f;
        }
    }

    ABI::Windows::Graphics::Imaging::ISoftwareBitmap* bmp = nullptr;
    HRESULT hr = t_sb_fac->CreateWithAlpha(ABI::Windows::Graphics::Imaging::BitmapPixelFormat_Bgra8,
                                           ow, oh,
                                           ABI::Windows::Graphics::Imaging::BitmapAlphaMode_Ignore,
                                           &bmp);
    if (FAILED(hr) || !bmp) return 0;

    // Zero-copy direct write into SoftwareBitmap buffer (eliminates DataWriter + IBuffer!)
    ABI::Windows::Graphics::Imaging::IBitmapBuffer* bbuf = nullptr;
    hr = bmp->LockBuffer(ABI::Windows::Graphics::Imaging::BitmapBufferAccessMode_Write, &bbuf);
    if (FAILED(hr) || !bbuf) { bmp->Release(); return 0; }

    ABI::Windows::Foundation::IMemoryBuffer* mbuf = nullptr;
    hr = bbuf->QueryInterface(__uuidof(ABI::Windows::Foundation::IMemoryBuffer), (void**)&mbuf);
    if (SUCCEEDED(hr) && mbuf) {
        ABI::Windows::Foundation::IMemoryBufferReference* mref = nullptr;
        if (SUCCEEDED(mbuf->CreateReference(&mref)) && mref) {
            IMemoryBufferByteAccess* acc = nullptr;
            if (SUCCEEDED(mref->QueryInterface(__uuidof(IMemoryBufferByteAccess), (void**)&acc)) && acc) {
                BYTE* dst = nullptr;
                UINT32 cap = 0;
                if (SUCCEEDED(acc->GetBuffer(&dst, &cap)) && dst) {
                    size_t copy_n = (size_t)ow * (size_t)oh * 4;
                    if (copy_n <= cap) memcpy(dst, src, copy_n);
                }
                acc->Release();
            }
            mref->Release();
        }
        mbuf->Release();
    }
    bbuf->Release();

    ABI::Windows::Foundation::IAsyncOperation<ABI::Windows::Media::Ocr::OcrResult*>* op = nullptr;
    hr = t_ocr_engine->RecognizeAsync(bmp, &op);
    if (FAILED(hr) || !op) { bmp->Release(); return 0; }

    ABI::Windows::Foundation::IAsyncInfo* ai = nullptr;
    op->QueryInterface(__uuidof(ABI::Windows::Foundation::IAsyncInfo), (void**)&ai);
    AsyncStatus st = AsyncStatus::Started;
    uint64_t deadline = cu_now_ms() + 4000;
    int spin = 0;
    while (ai && cu_now_ms() < deadline) {
        if (FAILED(ai->get_Status(&st)) || st != AsyncStatus::Started) break;
        if (spin < 16) { spin++; SwitchToThread(); }
        else Sleep(1);
    }
    if (ai) ai->Release();

    int found_lines = 0;
    if (st == AsyncStatus::Completed) {
        ABI::Windows::Media::Ocr::IOcrResult* res = nullptr;
        if (SUCCEEDED(op->GetResults(&res)) && res) {
            HSTRING hText = nullptr;
            res->get_Text(&hText);
            UINT32 tlen = 0;
            const wchar_t* wt = hText ? WindowsGetStringRawBuffer(hText, &tlen) : L"";
            char u8[16384];
            size_t ulen = cu_utf16_to_utf8(wt, (int)tlen, u8, sizeof(u8));
            if (hText) WindowsDeleteString(hText);

            cu_buf_puts(out_json, "{\"ok\":true,\"backend\":\"winrt_zero_copy\",\"w\":");
            cu_buf_put_i64(out_json, w);
            cu_buf_puts(out_json, ",\"h\":");
            cu_buf_put_i64(out_json, h);
            cu_buf_puts(out_json, ",\"items\":[");

            ABI::Windows::Foundation::Collections::IVectorView<ABI::Windows::Media::Ocr::OcrLine*>* lines = nullptr;
            if (SUCCEEDED(res->get_Lines(&lines)) && lines) {
                UINT32 lcount = 0;
                lines->get_Size(&lcount);
                UINT32 cap_l = max_results > 0 ? (UINT32)max_results : 40;
                if (lcount > cap_l) lcount = cap_l;
                int emitted = 0;
                for (UINT32 li = 0; li < lcount; li++) {
                    ABI::Windows::Media::Ocr::IOcrLine* line = nullptr;
                    if (FAILED(lines->GetAt(li, &line)) || !line) continue;
                    HSTRING hl = nullptr;
                    line->get_Text(&hl);
                    UINT32 lslen = 0;
                    const wchar_t* wlt = hl ? WindowsGetStringRawBuffer(hl, &lslen) : L"";
                    char l8[1024];
                    size_t lulen = cu_utf16_to_utf8(wlt, (int)lslen, l8, sizeof(l8));
                    if (hl) WindowsDeleteString(hl);

                    int bx = sx, by = sy, bw = 0, bh = 0;
                    ABI::Windows::Foundation::Collections::IVectorView<ABI::Windows::Media::Ocr::OcrWord*>* words = nullptr;
                    if (SUCCEEDED(line->get_Words(&words)) && words) {
                        UINT32 wc = 0;
                        words->get_Size(&wc);
                        if (wc > 0) {
                            float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
                            for (UINT32 wi = 0; wi < wc; wi++) {
                                ABI::Windows::Media::Ocr::IOcrWord* word = nullptr;
                                if (SUCCEEDED(words->GetAt(wi, &word)) && word) {
                                    ABI::Windows::Foundation::Rect r = {};
                                    if (SUCCEEDED(word->get_BoundingRect(&r))) {
                                        if (r.X < minx) minx = r.X;
                                        if (r.Y < miny) miny = r.Y;
                                        if (r.X + r.Width > maxx) maxx = r.X + r.Width;
                                        if (r.Y + r.Height > maxy) maxy = r.Y + r.Height;
                                    }
                                    word->Release();
                                }
                            }
                            if (maxx > minx) {
                                bx = sx + (int)(minx * scale);
                                by = sy + (int)(miny * scale);
                                bw = (int)((maxx - minx) * scale);
                                bh = (int)((maxy - miny) * scale);
                            }
                        }
                        words->Release();
                    }
                    line->Release();
                    if (lulen > 0) {
                        if (emitted > 0) cu_buf_putc(out_json, ',');
                        cu_buf_puts(out_json, "{\"text\":");
                        cu_buf_json_str(out_json, l8, lulen);
                        cu_buf_puts(out_json, ",\"x\":"); cu_buf_put_i64(out_json, bx);
                        cu_buf_puts(out_json, ",\"y\":"); cu_buf_put_i64(out_json, by);
                        cu_buf_puts(out_json, ",\"w\":"); cu_buf_put_i64(out_json, bw);
                        cu_buf_puts(out_json, ",\"h\":"); cu_buf_put_i64(out_json, bh);
                        cu_buf_putc(out_json, '}');
                        emitted++;
                    }
                }
                lines->Release();
                found_lines = emitted;
            }
            cu_buf_puts(out_json, "],\"text\":");
            cu_buf_json_str(out_json, u8, ulen);
            cu_buf_putc(out_json, '}');
            res->Release();
        }
    }
    op->Release();
    bmp->Release();
    return found_lines;
}

int32_t cu_ocr_bgra(const uint8_t* bgra, int32_t w, int32_t h, int32_t sx, int32_t sy, CuBuf* out_json) {
    return ocr_bgra_impl(bgra, w, h, sx, sy, 40, out_json);
}

int32_t cu_ocr_tool(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    int64_t hwnd = 0, screen = 0, max_res = 40;
    cu_json_get_i64(j, jl, "hwnd", &hwnd);
    cu_json_get_i64(j, jl, "screen", &screen);
    cu_json_get_i64(j, jl, "max_results", &max_res);
    if (max_res <= 0) max_res = 40;

    uint8_t* bgra = nullptr;
    int32_t w = 0, h = 0, sx = 0, sy = 0;
    const char* m = nullptr;
    // Zero-copy directly from thread_local DIBSection!
    if (cu_capture_dib_nocopy(hwnd, (int32_t)screen, 0, 0, 0, 0, &bgra, &w, &h, &sx, &sy, &m, 0) != 0 || !bgra) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"ocr_capture_failed\"}", 40);
    }
    CuBuf out; cu_buf_init(&out, 4096);
    int32_t ok = ocr_bgra_impl(bgra, w, h, sx, sy, (int32_t)max_res, &out);
    if (!ok && out.len == 0) {
        cu_buf_free(&out);
        return cu_store_result(slot, "{\"ok\":true,\"backend\":\"winrt_zero_copy\",\"items\":[],\"text\":\"\"}", 60);
    }
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}
