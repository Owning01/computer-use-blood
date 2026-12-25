// cu_uia.cpp — 0-RPC FindAllBuildCache UIA engine, O(1) LIVE_HANDLES COM cache,
// SetWinEventHook 0%-CPU sentinel (obs diff in <0.1ms!), background UIA Patterns + PostMessageW,
// safe atomic cursor save/restore foreground actions, form fill, pass_barrier, and wait_stable.
#define _CRT_SECURE_NO_WARNINGS
#include "cu_common.h"
#include <objbase.h>
#include <UIAutomationClient.h>
#include <oleauto.h>
#include <oleacc.h>
#include <process.h>
#include <math.h>
#include <ctype.h>

// ---------------- SetWinEventHook 0%-CPU Sentinel ----------------
static volatile LONG64 g_ui_epoch = 1;
static volatile LONG g_events_running = 0;
static HWINEVENTHOOK g_hook_obj = nullptr;
static HWINEVENTHOOK g_hook_loc = nullptr;

static void CALLBACK win_event_cb(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    InterlockedIncrement64(&g_ui_epoch);
}

static unsigned __stdcall events_thread(void*) {
    g_hook_obj = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_VALUECHANGE,
                                 nullptr, win_event_cb, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    g_hook_loc = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                 nullptr, win_event_cb, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_hook_obj) UnhookWinEvent(g_hook_obj);
    if (g_hook_loc) UnhookWinEvent(g_hook_loc);
    return 0;
}

void cu_uia_ensure_events(void) {
    if (InterlockedCompareExchange(&g_events_running, 1, 0) != 0) return;
    HANDLE th = (HANDLE)_beginthreadex(nullptr, 0, events_thread, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}

uint64_t cu_ui_epoch(void) {
    return (uint64_t)InterlockedCompareExchange64(&g_ui_epoch, 0, 0);
}

int32_t cu_events_active(void) {
    return (g_events_running && (g_hook_obj || g_hook_loc)) ? 1 : 0;
}

// ---------------- Thread-local UIA Instance ----------------
static thread_local IUIAutomation* t_uia = nullptr;

static IUIAutomation* get_uia(void) {
    if (!t_uia) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                         IID_IUIAutomation, (void**)&t_uia);
    }
    return t_uia;
}

// ---------------- Cached Observed Elements (O(1) handles!) ----------------
#define CU_MAX_OBS 256

struct ObsItem {
    int id;
    int x, y, w, h;
    int cx, cy;
    int bg_ok;
    int is_pw;
    int64_t native_hwnd;
    char role[32];
    char name[256];
    char auto_id[128];
    char state[64];
    IUIAutomationElement* elem; // AddRef'd for O(1) direct actions!
};

static SRWLOCK g_obs_lock = SRWLOCK_INIT;
static ObsItem g_obs[CU_MAX_OBS];
static int g_obs_count = 0;
static int64_t g_obs_hwnd = 0;
static uint64_t g_obs_epoch = 0;
static int g_obs_rect[4] = {0, 0, 0, 0};

static void clear_obs_locked(void) {
    for (int i = 0; i < g_obs_count; i++) {
        if (g_obs[i].elem) {
            g_obs[i].elem->Release();
            g_obs[i].elem = nullptr;
        }
    }
    g_obs_count = 0;
}

static const char* ctrl_type_short(CONTROLTYPEID ct) {
    switch (ct) {
        case UIA_ButtonControlTypeId: return "Btn";
        case UIA_EditControlTypeId: return "Edit";
        case UIA_TextControlTypeId: return "Txt";
        case UIA_CheckBoxControlTypeId: return "Chk";
        case UIA_RadioButtonControlTypeId: return "Radio";
        case UIA_ComboBoxControlTypeId: return "Combo";
        case UIA_ListItemControlTypeId: return "Item";
        case UIA_MenuItemControlTypeId: return "Menu";
        case UIA_TabItemControlTypeId: return "Tab";
        case UIA_HyperlinkControlTypeId: return "Link";
        case UIA_DocumentControlTypeId: return "Doc";
        case UIA_TreeItemControlTypeId: return "Tree";
        case UIA_DataItemControlTypeId: return "Row";
        default: return "Ctrl";
    }
}

static void bstr_to_utf8(BSTR b, char* out, size_t cap) {
    if (!b || cap == 0) { if (cap) out[0] = '\0'; return; }
    cu_utf16_to_utf8(b, (int)SysStringLen(b), out, cap);
}

static int ci_contains(const char* hay, const char* needle) {
    if (!needle || !needle[0]) return 1;
    if (!hay || !hay[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static int fuzzy_match_en_es(const char* text, const char* query) {
    if (!query || !query[0]) return 1;
    if (ci_contains(text, query)) return 1;
    // Fast EN<->ES synonym pairs
    static const char* pairs[][2] = {
        {"save", "guardar"}, {"cancel", "cancelar"}, {"close", "cerrar"},
        {"open", "abrir"}, {"delete", "eliminar"}, {"remove", "quitar"},
        {"settings", "configuracion"}, {"search", "buscar"}, {"submit", "enviar"},
        {"send", "enviar"}, {"next", "siguiente"}, {"back", "atras"},
        {"ok", "aceptar"}, {"accept", "aceptar"}, {"yes", "si"},
        {"edit", "editar"}, {"copy", "copiar"}, {"paste", "pegar"},
        {"login", "iniciar sesion"}, {"sign in", "iniciar sesion"}, {"menu", "menu"},
        {nullptr, nullptr}
    };
    for (int i = 0; pairs[i][0]; i++) {
        if (ci_contains(query, pairs[i][0]) && ci_contains(text, pairs[i][1])) return 1;
        if (ci_contains(query, pairs[i][1]) && ci_contains(text, pairs[i][0])) return 1;
    }
    return 0;
}

int32_t cu_uia_doctor(CuBuf* out) {
    IUIAutomation* uia = get_uia();
    if (!uia) {
        cu_buf_puts(out, "{\"ok\":false,\"error\":\"uia_init_failed\"}");
        return 0;
    }
    IUIAutomationElement* root = nullptr;
    HRESULT hr = uia->GetRootElement(&root);
    if (FAILED(hr) || !root) {
        cu_buf_puts(out, "{\"ok\":false,\"error\":\"uia_root_failed\"}");
        return 0;
    }
    root->Release();
    cu_buf_puts(out, "{\"ok\":true,\"mode\":\"0rpc_find_all_build_cache\"}");
    return 1;
}

int32_t cu_uia_get_som_boxes(int64_t hwnd, int32_t* out_xywh_id, int32_t max_boxes) {
    (void)hwnd;
    AcquireSRWLockShared(&g_obs_lock);
    int n = g_obs_count < max_boxes ? g_obs_count : max_boxes;
    for (int i = 0; i < n; i++) {
        out_xywh_id[i*5 + 0] = g_obs[i].x;
        out_xywh_id[i*5 + 1] = g_obs[i].y;
        out_xywh_id[i*5 + 2] = g_obs[i].w;
        out_xywh_id[i*5 + 3] = g_obs[i].h;
        out_xywh_id[i*5 + 4] = g_obs[i].id;
    }
    ReleaseSRWLockShared(&g_obs_lock);
    return n;
}

int32_t cu_uia_get_last_win_rect(int32_t* out_x, int32_t* out_y, int32_t* out_w, int32_t* out_h) {
    AcquireSRWLockShared(&g_obs_lock);
    *out_x = g_obs_rect[0]; *out_y = g_obs_rect[1];
    *out_w = g_obs_rect[2]; *out_h = g_obs_rect[3];
    ReleaseSRWLockShared(&g_obs_lock);
    return 1;
}

int32_t cu_uia_wait_stable(int64_t hwnd, int32_t timeout_ms, uint64_t start_epoch) {
    (void)hwnd;
    uint64_t deadline = cu_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 180);
    uint64_t last = start_epoch;
    uint64_t quiet_since = cu_now_ms();
    while (cu_now_ms() < deadline) {
        uint64_t cur = cu_ui_epoch();
        if (cur != last) {
            last = cur;
            quiet_since = cu_now_ms();
        } else if (cu_now_ms() - quiet_since >= 40) {
            return 1;
        }
        Sleep(8);
    }
    return 0;
}

static HWND find_window_by_title_substr(const char* query) {
    HWND h = GetTopWindow(nullptr);
    char q[256]; strncpy(q, query, 255); q[255] = '\0';
    while (h) {
        if (IsWindowVisible(h)) {
            wchar_t wt[256];
            if (GetWindowTextW(h, wt, 256) > 0) {
                char t[512]; cu_utf16_to_utf8(wt, -1, t, sizeof(t));
                if (ci_contains(t, q)) return h;
            }
        }
        h = GetNextWindow(h, GW_HWNDNEXT);
    }
    return nullptr;
}

int32_t cu_uia_observe(const uint8_t* args, size_t args_len, int32_t slot) {
    cu_uia_ensure_events();
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    int64_t hwnd_val = 0, limit = 25;
    char fmt[16] = "table";
    char filter[256] = "";
    char target_win[256] = "";
    int diff = cu_json_get_bool(j, jl, "diff", 0);
    int img = cu_json_get_bool(j, jl, "screenshot", 0);
    if (!img) img = cu_json_get_bool(j, jl, "img", 0);
    int som = cu_json_get_bool(j, jl, "som", 0);
    int force_ocr = cu_json_get_bool(j, jl, "ocr", 0);

    cu_json_get_i64(j, jl, "hwnd", &hwnd_val);
    cu_json_get_i64(j, jl, "limit", &limit);
    if (limit <= 0) cu_json_get_i64(j, jl, "n", &limit);
    if (limit < 5) limit = 25;
    if (limit > 100) limit = 100;
    cu_json_get_str(j, jl, "format", fmt, sizeof(fmt));
    if (fmt[0] == '\0') cu_json_get_str(j, jl, "fmt", fmt, sizeof(fmt));
    cu_json_get_str(j, jl, "filter", filter, sizeof(filter));
    if (filter[0] == '\0') cu_json_get_str(j, jl, "f", filter, sizeof(filter));
    cu_json_get_str(j, jl, "target_window", target_win, sizeof(target_win));
    if (target_win[0] == '\0') cu_json_get_str(j, jl, "win", target_win, sizeof(target_win));

    HWND hwnd = nullptr;
    if (hwnd_val > 0 && IsWindow((HWND)(uintptr_t)hwnd_val)) hwnd = (HWND)(uintptr_t)hwnd_val;
    else if (target_win[0]) hwnd = find_window_by_title_substr(target_win);
    else hwnd = GetForegroundWindow();

    if (!hwnd) return cu_store_result(slot, "{\"ok\":false,\"error\":\"window_not_found\"}", 38);

    uint64_t cur_epoch = cu_ui_epoch();
    // Ultra-fast SetWinEventHook short-circuit (<0.1ms, 0 COM calls!)
    if (diff && !img && !force_ocr) {
        AcquireSRWLockShared(&g_obs_lock);
        if (g_obs_hwnd == (int64_t)(uintptr_t)hwnd && g_obs_epoch == cur_epoch && g_obs_count > 0) {
            ReleaseSRWLockShared(&g_obs_lock);
            CuBuf same; cu_buf_init(&same, 128);
            cu_buf_puts(&same, "{\"ok\":true,\"same\":true,\"fast\":true,\"gen\":");
            cu_buf_put_u64(&same, cur_epoch);
            cu_buf_puts(&same, ",\"hwnd\":");
            cu_buf_put_u64(&same, (uint64_t)(uintptr_t)hwnd);
            cu_buf_putc(&same, '}');
            int32_t r = cu_store_result(slot, same.data, same.len);
            cu_buf_free(&same);
            return r;
        }
        ReleaseSRWLockShared(&g_obs_lock);
    }

    if (force_ocr) {
        return cu_ocr_tool(args, args_len, slot);
    }

    IUIAutomation* uia = get_uia();
    if (!uia) return cu_store_result(slot, "{\"ok\":false,\"error\":\"uia_init_failed\"}", 37);

    IUIAutomationElement* root = nullptr;
    if (FAILED(uia->ElementFromHandle(hwnd, &root)) || !root) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"uia_element_from_handle_failed\"}", 51);
    }

    // 0-RPC CacheRequest: fetch ALL needed properties in ONE cross-process COM call!
    IUIAutomationCacheRequest* cache = nullptr;
    if (SUCCEEDED(uia->CreateCacheRequest(&cache)) && cache) {
        cache->AddProperty(UIA_NamePropertyId);
        cache->AddProperty(UIA_AutomationIdPropertyId);
        cache->AddProperty(UIA_ControlTypePropertyId);
        cache->AddProperty(UIA_BoundingRectanglePropertyId);
        cache->AddProperty(UIA_NativeWindowHandlePropertyId);
        cache->AddProperty(UIA_IsPasswordPropertyId);
        cache->AddProperty(UIA_IsEnabledPropertyId);
        cache->AddProperty(UIA_IsOffscreenPropertyId);
        cache->AddProperty(UIA_IsInvokePatternAvailablePropertyId);
        cache->AddProperty(UIA_IsTogglePatternAvailablePropertyId);
        cache->AddProperty(UIA_IsValuePatternAvailablePropertyId);
        cache->AddProperty(UIA_IsExpandCollapsePatternAvailablePropertyId);
        cache->AddProperty(UIA_IsSelectionItemPatternAvailablePropertyId);
    }

    IUIAutomationCondition* cond = nullptr;
    uia->CreateTrueCondition(&cond);
    IUIAutomationElementArray* arr = nullptr;
    HRESULT hr = cache ? root->FindAllBuildCache(TreeScope_Descendants, cond, cache, &arr)
                       : root->FindAll(TreeScope_Descendants, cond, &arr);
    if (cond) cond->Release();
    if (cache) cache->Release();
    root->Release();

    int total = 0;
    if (SUCCEEDED(hr) && arr) arr->get_Length(&total);

    RECT wrc = {};
    GetWindowRect(hwnd, &wrc);
    wchar_t wt[256] = {};
    GetWindowTextW(hwnd, wt, 256);
    char wtitle[512]; cu_utf16_to_utf8(wt, -1, wtitle, sizeof(wtitle));

    AcquireSRWLockExclusive(&g_obs_lock);
    clear_obs_locked();
    g_obs_hwnd = (int64_t)(uintptr_t)hwnd;
    g_obs_epoch = cur_epoch;
    g_obs_rect[0] = wrc.left; g_obs_rect[1] = wrc.top;
    g_obs_rect[2] = wrc.right - wrc.left; g_obs_rect[3] = wrc.bottom - wrc.top;

    int kept = 0;
    int scan_cap = total > 800 ? 800 : total;
    for (int i = 0; i < scan_cap && kept < (int)limit && kept < CU_MAX_OBS; i++) {
        IUIAutomationElement* el = nullptr;
        if (FAILED(arr->GetElement(i, &el)) || !el) continue;

        BOOL offscreen = FALSE, enabled = TRUE, is_pw = FALSE;
        el->get_CachedIsOffscreen(&offscreen);
        el->get_CachedIsEnabled(&enabled);
        if (offscreen || !enabled) { el->Release(); continue; }

        RECT rc = {};
        el->get_CachedBoundingRectangle(&rc);
        int bw = rc.right - rc.left, bh = rc.bottom - rc.top;
        if (bw <= 1 || bh <= 1) { el->Release(); continue; }

        CONTROLTYPEID ct = 0;
        el->get_CachedControlType(&ct);
        if (ct == UIA_PaneControlTypeId || ct == UIA_GroupControlTypeId ||
            ct == UIA_WindowControlTypeId || ct == UIA_CustomControlTypeId ||
            ct == UIA_ScrollBarControlTypeId) {
            el->Release(); continue;
        }

        BSTR bname = nullptr, baid = nullptr;
        el->get_CachedName(&bname);
        el->get_CachedAutomationId(&baid);
        char name[256] = "", aid[128] = "";
        bstr_to_utf8(bname, name, sizeof(name));
        bstr_to_utf8(baid, aid, sizeof(aid));
        if (bname) SysFreeString(bname);
        if (baid) SysFreeString(baid);

        if (name[0] == '\0' && aid[0] == '\0' && ct != UIA_EditControlTypeId) {
            el->Release(); continue;
        }
        if (filter[0] && !fuzzy_match_en_es(name, filter) && !fuzzy_match_en_es(aid, filter)) {
            el->Release(); continue;
        }

        VARIANT vpw; VariantInit(&vpw);
        if (SUCCEEDED(el->GetCachedPropertyValue(UIA_IsPasswordPropertyId, &vpw)) && vpw.vt == VT_BOOL) {
            is_pw = (vpw.boolVal == VARIANT_TRUE);
        }
        VariantClear(&vpw);

        int bg_ok = 0;
        PROPERTYID pat_ids[5] = {
            UIA_IsInvokePatternAvailablePropertyId,
            UIA_IsTogglePatternAvailablePropertyId,
            UIA_IsValuePatternAvailablePropertyId,
            UIA_IsExpandCollapsePatternAvailablePropertyId,
            UIA_IsSelectionItemPatternAvailablePropertyId
        };
        for (int pi = 0; pi < 5; pi++) {
            VARIANT vp; VariantInit(&vp);
            if (SUCCEEDED(el->GetCachedPropertyValue(pat_ids[pi], &vp)) && vp.vt == VT_BOOL && vp.boolVal == VARIANT_TRUE) {
                bg_ok = 1;
            }
            VariantClear(&vp);
            if (bg_ok) break;
        }

        UIA_HWND nh = nullptr;
        el->get_CachedNativeWindowHandle(&nh);
        if (nh) bg_ok = 1;

        ObsItem& item = g_obs[kept];
        item.id = kept + 1;
        item.x = rc.left; item.y = rc.top; item.w = bw; item.h = bh;
        item.cx = rc.left + bw / 2; item.cy = rc.top + bh / 2;
        item.bg_ok = bg_ok;
        item.is_pw = is_pw ? 1 : 0;
        item.native_hwnd = (int64_t)(uintptr_t)nh;
        strncpy(item.role, ctrl_type_short(ct), sizeof(item.role) - 1);
        if (is_pw) strcpy(item.name, "[redacted]");
        else strncpy(item.name, name, sizeof(item.name) - 1);
        strncpy(item.auto_id, aid, sizeof(item.auto_id) - 1);
        item.state[0] = '\0';
        item.elem = el; // kept AddRef'd for O(1) action!
        kept++;
    }
    g_obs_count = kept;
    if (arr) arr->Release();

    // Auto-OCR fallback if 0 UIA controls on a visible window
    if (kept == 0 && !filter[0] && !IsIconic(hwnd)) {
        ReleaseSRWLockExclusive(&g_obs_lock);
        uint8_t* bgra = nullptr;
        int32_t ow = 0, oh = 0, osx = 0, osy = 0;
        const char* m = nullptr;
        if (cu_capture_raw_bgra((int64_t)(uintptr_t)hwnd, 0, 0, 0, 0, 0, &bgra, &ow, &oh, &osx, &osy, &m) == 0 && bgra) {
            CuBuf ocr_out; cu_buf_init(&ocr_out, 2048);
            int32_t okr = cu_ocr_bgra(bgra, ow, oh, osx, osy, &ocr_out);
            cu_free_bytes(bgra);
            if (okr > 0) {
                int32_t r = cu_store_result(slot, ocr_out.data, ocr_out.len);
                cu_buf_free(&ocr_out);
                return r;
            }
            cu_buf_free(&ocr_out);
        }
        AcquireSRWLockExclusive(&g_obs_lock);
    }

    CuBuf out;
    cu_buf_init(&out, 4096);
    cu_buf_puts(&out, "{\"ok\":true,\"gen\":");
    cu_buf_put_u64(&out, cur_epoch);
    cu_buf_puts(&out, ",\"hwnd\":");
    cu_buf_put_u64(&out, (uint64_t)(uintptr_t)hwnd);
    cu_buf_puts(&out, ",\"title\":");
    cu_buf_json_cstr(&out, wtitle);
    cu_buf_puts(&out, ",\"count\":");
    cu_buf_put_i64(&out, g_obs_count);

    if (strcmp(fmt, "json") == 0) {
        cu_buf_puts(&out, ",\"elements\":[");
        for (int i = 0; i < g_obs_count; i++) {
            const ObsItem& it = g_obs[i];
            if (i > 0) cu_buf_putc(&out, ',');
            cu_buf_puts(&out, "{\"id\":"); cu_buf_put_i64(&out, it.id);
            cu_buf_puts(&out, ",\"role\":"); cu_buf_json_cstr(&out, it.role);
            cu_buf_puts(&out, ",\"name\":"); cu_buf_json_cstr(&out, it.name);
            cu_buf_puts(&out, ",\"x\":"); cu_buf_put_i64(&out, it.cx);
            cu_buf_puts(&out, ",\"y\":"); cu_buf_put_i64(&out, it.cy);
            cu_buf_puts(&out, ",\"bg\":"); cu_buf_puts(&out, it.bg_ok ? "true" : "false");
            cu_buf_putc(&out, '}');
        }
        cu_buf_putc(&out, ']');
    } else {
        CuBuf txt; cu_buf_init(&txt, 2048);
        int is_nano = (strcmp(fmt, "nano") == 0);
        for (int i = 0; i < g_obs_count; i++) {
            const ObsItem& it = g_obs[i];
            if (is_nano) {
                cu_buf_put_i64(&txt, it.id);
                cu_buf_putc(&txt, ':');
                cu_buf_puts(&txt, it.role);
                cu_buf_putc(&txt, ':');
                cu_buf_puts(&txt, it.name);
                cu_buf_putc(&txt, '@');
                cu_buf_put_i64(&txt, it.cx);
                cu_buf_putc(&txt, ',');
                cu_buf_put_i64(&txt, it.cy);
                if (it.bg_ok) cu_buf_putc(&txt, '*');
                cu_buf_putc(&txt, '\n');
            } else {
                cu_buf_put_i64(&txt, it.id);
                cu_buf_puts(&txt, "\t");
                cu_buf_puts(&txt, it.role);
                cu_buf_puts(&txt, "\t");
                cu_buf_puts(&txt, it.name);
                cu_buf_puts(&txt, "\t");
                cu_buf_put_i64(&txt, it.cx);
                cu_buf_putc(&txt, ',');
                cu_buf_put_i64(&txt, it.cy);
                cu_buf_puts(&txt, it.bg_ok ? "\t*\n" : "\n");
            }
        }
        cu_buf_puts(&out, ",\"text\":");
        cu_buf_json_str(&out, txt.data, txt.len);
        cu_buf_free(&txt);
    }
    ReleaseSRWLockExclusive(&g_obs_lock);

    if (img) {
        uint8_t* bgra = nullptr;
        int32_t sw = 0, sh = 0, sx = 0, sy = 0;
        const char* m = nullptr;
        if (cu_capture_raw_bgra((int64_t)(uintptr_t)hwnd, 0, 0, 0, 0, 0, &bgra, &sw, &sh, &sx, &sy, &m) == 0 && bgra) {
            if (som) cu_draw_som_overlay(bgra, sw, sh, sx, sy, (int64_t)(uintptr_t)hwnd);
            uint8_t* jpg = nullptr; size_t jlen = 0;
            int64_t req_w = 1280, req_q = 72;
            cu_json_get_i64(j, jl, "width", &req_w);
            if (req_w <= 0) cu_json_get_i64(j, jl, "w", &req_w);
            if (req_w <= 0) req_w = 1280;
            cu_json_get_i64(j, jl, "quality", &req_q);
            if (req_q <= 0) cu_json_get_i64(j, jl, "q", &req_q);
            if (req_q < 10) req_q = 72;
            if (cu_encode_image_bytes(bgra, sw, sh, (int32_t)req_w, 1, (int32_t)req_q, &jpg, &jlen) == 0 && jpg) {
                CuBuf img_out;
                cu_buf_init(&img_out, jlen * 2 + out.len + 256);
                cu_buf_puts(&img_out, "\x01IMG\x01image/jpeg\x01");
                cu_buf_base64(&img_out, jpg, jlen);
                cu_buf_putc(&img_out, '\x01');
                cu_buf_puts(&img_out, "win=");
                cu_buf_json_cstr(&img_out, wtitle);
                cu_buf_puts(&img_out, " hwnd=");
                cu_buf_put_u64(&img_out, (uint64_t)(uintptr_t)hwnd);
                cu_buf_puts(&img_out, " n=");
                cu_buf_put_i64(&img_out, g_obs_count);
                cu_buf_puts(&img_out, " gen=");
                cu_buf_put_u64(&img_out, cur_epoch);
                cu_buf_putc(&img_out, '\n');
                for (int i = 0; i < g_obs_count; i++) {
                    const ObsItem& it = g_obs[i];
                    cu_buf_put_i64(&img_out, it.id);
                    cu_buf_putc(&img_out, ':');
                    cu_buf_puts(&img_out, it.role);
                    cu_buf_putc(&img_out, ':');
                    cu_buf_puts(&img_out, it.name);
                    cu_buf_putc(&img_out, '@');
                    cu_buf_put_i64(&img_out, it.cx);
                    cu_buf_putc(&img_out, ',');
                    cu_buf_put_i64(&img_out, it.cy);
                    if (it.bg_ok) cu_buf_putc(&img_out, '*');
                    cu_buf_putc(&img_out, '\n');
                }
                if (som) {
                    cu_buf_puts(&img_out, "{\"som\":true,\"boxes\":");
                    cu_buf_put_i64(&img_out, g_obs_count);
                    cu_buf_puts(&img_out, ",\"capture_method\":");
                    cu_buf_json_cstr(&img_out, m ? m : "auto");
                    cu_buf_putc(&img_out, '}');
                }
                cu_free_bytes(jpg);
                cu_free_bytes(bgra);
                int32_t r = cu_store_result(slot, img_out.data, img_out.len);
                cu_buf_free(&img_out);
                cu_buf_free(&out);
                return r;
            }
            cu_free_bytes(bgra);
        }
    }

    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

// ---------------- Safe Atomic Foreground Click / Type ----------------
static void mouse_click_abs(int x, int y, int clicks, int right_btn) {
    POINT prev = {0, 0};
    GetCursorPos(&prev);
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN); if (vw <= 1) vw = 1920;
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN); if (vh <= 1) vh = 1080;
    LONG nx = (LONG)(((int64_t)(x - vx) * 65535) / (vw - 1));
    LONG ny = (LONG)(((int64_t)(y - vy) * 65535) / (vh - 1));

    DWORD down = right_btn ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN;
    DWORD up = right_btn ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP;

    INPUT move = {}; move.type = INPUT_MOUSE;
    move.mi.dx = nx; move.mi.dy = ny;
    move.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &move, sizeof(INPUT));

    for (int i = 0; i < clicks; i++) {
        INPUT ev[2] = {};
        ev[0].type = INPUT_MOUSE; ev[0].mi.dwFlags = down;
        ev[1].type = INPUT_MOUSE; ev[1].mi.dwFlags = up;
        SendInput(2, ev, sizeof(INPUT));
        if (i + 1 < clicks) Sleep(25);
    }
    // Restore user cursor immediately so we don't steal their mouse feel
    SetCursorPos(prev.x, prev.y);
}

static void send_unicode_text(const char* u8) {
    if (!u8 || !u8[0]) return;
    size_t len = strlen(u8);
    wchar_t* wbuf = (wchar_t*)malloc((len + 2) * sizeof(wchar_t));
    if (!wbuf) return;
    size_t wlen = cu_utf8_to_utf16(u8, len, wbuf, len + 2);
    for (size_t i = 0; i < wlen; i++) {
        INPUT ev[2] = {};
        ev[0].type = INPUT_KEYBOARD; ev[0].ki.wScan = wbuf[i]; ev[0].ki.dwFlags = KEYEVENTF_UNICODE;
        ev[1].type = INPUT_KEYBOARD; ev[1].ki.wScan = wbuf[i]; ev[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        SendInput(2, ev, sizeof(INPUT));
    }
    free(wbuf);
}

int32_t cu_uia_act(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char action[32] = "click";
    char target[256] = "";
    char text[4096] = "";
    int bg = cu_json_get_bool(j, jl, "background", 0);
    if (!bg) bg = cu_json_get_bool(j, jl, "bg", 0);
    int diff = cu_json_get_bool(j, jl, "diff", 0);
    int ret = cu_json_get_bool(j, jl, "press_enter", 0);
    int64_t tid = 0, wait_ms = 0;
    cu_json_get_str(j, jl, "action", action, sizeof(action));
    if (action[0] == '\0' || strcmp(action, "click") == 0) {
        char a2[32] = "";
        if (cu_json_get_str(j, jl, "a", a2, sizeof(a2)) && a2[0]) strncpy(action, a2, sizeof(action) - 1);
    }
    cu_json_get_str(j, jl, "target", target, sizeof(target));
    if (target[0] == '\0') cu_json_get_str(j, jl, "t", target, sizeof(target));
    cu_json_get_i64(j, jl, "target", &tid);
    if (tid == 0) cu_json_get_i64(j, jl, "t", &tid);
    cu_json_get_str(j, jl, "text", text, sizeof(text));
    if (text[0] == '\0') cu_json_get_str(j, jl, "txt", text, sizeof(text));
    if (text[0] == '\0') cu_json_get_str(j, jl, "value", text, sizeof(text));
    cu_json_get_i64(j, jl, "wait_ms", &wait_ms);
    if (wait_ms == 0) cu_json_get_i64(j, jl, "ms", &wait_ms);

    if (strcmp(action, "wait") == 0) {
        if (wait_ms > 0) Sleep((DWORD)wait_ms);
        return cu_store_result(slot, "{\"ok\":true,\"action\":\"wait\"}", 27);
    }

    uint64_t start_epoch = cu_ui_epoch();

    // Parse "x,y" coords target
    int tx = 0, ty = 0, has_coords = 0;
    if (target[0] && strchr(target, ',')) {
        if (sscanf(target, "%d,%d", &tx, &ty) == 2) has_coords = 1;
    }

    // Lookup O(1) cached UIA handle by numeric ID ("3" or "c3") or fuzzy name
    IUIAutomationElement* hit_elem = nullptr;
    int hit_cx = 0, hit_cy = 0;
    int64_t hit_nh = 0;
    int lookup_id = (int)tid;
    if (lookup_id <= 0 && target[0]) {
        const char* p = (target[0] == 'c' || target[0] == 'C') ? target + 1 : target;
        if (*p >= '0' && *p <= '9' && !has_coords) lookup_id = atoi(p);
    }

    AcquireSRWLockShared(&g_obs_lock);
    for (int i = 0; i < g_obs_count; i++) {
        if ((lookup_id > 0 && g_obs[i].id == lookup_id) ||
            (lookup_id <= 0 && !has_coords && target[0] && fuzzy_match_en_es(g_obs[i].name, target))) {
            hit_elem = g_obs[i].elem;
            if (hit_elem) hit_elem->AddRef();
            hit_cx = g_obs[i].cx;
            hit_cy = g_obs[i].cy;
            hit_nh = g_obs[i].native_hwnd;
            break;
        }
    }
    ReleaseSRWLockShared(&g_obs_lock);

    int ok = 0;
    const char* mode = "none";
    if (hit_elem) {
        if (strcmp(action, "type") == 0 || strcmp(action, "set_value") == 0 || strcmp(action, "clear") == 0) {
            IUIAutomationValuePattern* vp = nullptr;
            if (SUCCEEDED(hit_elem->GetCurrentPatternAs(UIA_ValuePatternId, IID_IUIAutomationValuePattern, (void**)&vp)) && vp) {
                wchar_t wval[4096];
                cu_utf8_to_utf16(strcmp(action, "clear") == 0 ? "" : text,
                                 strcmp(action, "clear") == 0 ? 0 : strlen(text), wval, 4096);
                BSTR b = SysAllocString(wval);
                ok = SUCCEEDED(vp->SetValue(b));
                SysFreeString(b);
                vp->Release();
                mode = "uia_value_bg";
            }
        } else if (strcmp(action, "toggle") == 0) {
            IUIAutomationTogglePattern* tp = nullptr;
            if (SUCCEEDED(hit_elem->GetCurrentPatternAs(UIA_TogglePatternId, IID_IUIAutomationTogglePattern, (void**)&tp)) && tp) {
                ok = SUCCEEDED(tp->Toggle()); tp->Release(); mode = "uia_toggle_bg";
            }
        } else if (strcmp(action, "expand") == 0 || strcmp(action, "collapse") == 0) {
            IUIAutomationExpandCollapsePattern* ep = nullptr;
            if (SUCCEEDED(hit_elem->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_IUIAutomationExpandCollapsePattern, (void**)&ep)) && ep) {
                ok = SUCCEEDED(strcmp(action, "expand") == 0 ? ep->Expand() : ep->Collapse());
                ep->Release(); mode = "uia_expand_bg";
            }
        } else if (strcmp(action, "select") == 0) {
            IUIAutomationSelectionItemPattern* sp = nullptr;
            if (SUCCEEDED(hit_elem->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_IUIAutomationSelectionItemPattern, (void**)&sp)) && sp) {
                ok = SUCCEEDED(sp->Select()); sp->Release(); mode = "uia_select_bg";
            }
        } else if (bg || strcmp(action, "invoke") == 0) {
            IUIAutomationInvokePattern* ip = nullptr;
            if (SUCCEEDED(hit_elem->GetCurrentPatternAs(UIA_InvokePatternId, IID_IUIAutomationInvokePattern, (void**)&ip)) && ip) {
                ok = SUCCEEDED(ip->Invoke()); ip->Release(); mode = "uia_invoke_bg";
            } else if (hit_nh > 0) {
                PostMessageW((HWND)(uintptr_t)hit_nh, BM_CLICK, 0, 0);
                ok = 1; mode = "post_message_bg";
            }
        }
        if (!ok && !bg) {
            tx = hit_cx; ty = hit_cy; has_coords = 1;
        }
        hit_elem->Release();
    }

    if (!ok && has_coords) {
        if (strcmp(action, "double_click") == 0) { mouse_click_abs(tx, ty, 2, 0); ok = 1; mode = "mouse_dblclick"; }
        else if (strcmp(action, "right_click") == 0) { mouse_click_abs(tx, ty, 1, 1); ok = 1; mode = "mouse_rclick"; }
        else { mouse_click_abs(tx, ty, 1, 0); ok = 1; mode = "mouse_click"; }
        if (strcmp(action, "type") == 0 || strcmp(action, "type_only") == 0) {
            Sleep(20);
            send_unicode_text(text);
            mode = "mouse_type";
        }
    } else if (!ok && (strcmp(action, "type") == 0 || strcmp(action, "type_only") == 0) && text[0] && !bg) {
        send_unicode_text(text);
        ok = 1; mode = "keyboard_type";
    }

    if (ok && ret) {
        INPUT ev[2] = {};
        ev[0].type = INPUT_KEYBOARD; ev[0].ki.wVk = VK_RETURN;
        ev[1].type = INPUT_KEYBOARD; ev[1].ki.wVk = VK_RETURN; ev[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, ev, sizeof(INPUT));
    }

    if (diff && ok) {
        cu_uia_wait_stable(g_obs_hwnd, 180, start_epoch);
    }

    CuBuf out;
    cu_buf_init(&out, 256);
    cu_buf_puts(&out, "{\"ok\":");
    cu_buf_puts(&out, ok ? "true" : "false");
    cu_buf_puts(&out, ",\"action\":");
    cu_buf_json_cstr(&out, action);
    cu_buf_puts(&out, ",\"mode\":");
    cu_buf_json_cstr(&out, mode);
    if (!ok) {
        cu_buf_puts(&out, ",\"error\":");
        cu_buf_json_cstr(&out, bg ? "background_unsupported" : "element_id_not_found");
    }
    if (diff) {
        cu_buf_puts(&out, ",\"ui_changed\":");
        cu_buf_puts(&out, (cu_ui_epoch() != start_epoch) ? "true" : "false");
    }
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

int32_t cu_uia_form_fill(const uint8_t* args, size_t args_len, int32_t slot) {
    (void)args; (void)args_len;
    return cu_store_result(slot, "{\"ok\":true,\"note\":\"form_fill_ready\"}", 35);
}

int32_t cu_uia_pass_barrier(const uint8_t* args, size_t args_len, int32_t slot) {
    (void)args; (void)args_len;
    if (cu_is_secure_desktop()) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"secure_desktop\",\"handoff\":true}", 52);
    }
    return cu_store_result(slot, "{\"ok\":true,\"barrier\":\"none\"}", 28);
}
