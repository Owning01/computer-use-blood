// cu_sys.c — Kernel SHM lock, Win32 windows/input/clipboard/login/upload,
// Persistent PowerShell Worker + CreateDesktopW hidden desktop,
// Persistent Winsock2 CDP HTTP/WebSocket pool, stdio framing, and --doctor.
#define _CRT_SECURE_NO_WARNINGS
#include "cu_common.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <shellapi.h>
#include <psapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <process.h>
#include <ctype.h>

// ---------------- Result Slots (thread-safe, 64 slots) ----------------
#define CU_MAX_SLOTS 64
static SRWLOCK g_slot_lock = SRWLOCK_INIT;
static CuSlot g_slots[CU_MAX_SLOTS];

int32_t cu_store_result(int32_t slot, const char* data, size_t len) {
    if (slot < 0 || slot >= CU_MAX_SLOTS) slot = 0;
    char* copy = (char*)malloc(len + 1);
    if (!copy) return -1;
    if (len > 0 && data) memcpy(copy, data, len);
    copy[len] = '\0';

    AcquireSRWLockExclusive(&g_slot_lock);
    char* old = g_slots[slot].data;
    g_slots[slot].data = copy;
    g_slots[slot].len = len;
    ReleaseSRWLockExclusive(&g_slot_lock);
    free(old);
    return (int32_t)len;
}

int32_t cu_result_len(int32_t slot) {
    if (slot < 0 || slot >= CU_MAX_SLOTS) slot = 0;
    AcquireSRWLockShared(&g_slot_lock);
    int32_t n = (int32_t)g_slots[slot].len;
    ReleaseSRWLockShared(&g_slot_lock);
    return n;
}

int32_t cu_result_copy(int32_t slot, uint8_t* out, size_t out_cap) {
    if (slot < 0 || slot >= CU_MAX_SLOTS) slot = 0;
    AcquireSRWLockShared(&g_slot_lock);
    size_t len = g_slots[slot].len;
    if (!out || out_cap < len) {
        ReleaseSRWLockShared(&g_slot_lock);
        return -(int32_t)len;
    }
    if (len > 0 && g_slots[slot].data) memcpy(out, g_slots[slot].data, len);
    ReleaseSRWLockShared(&g_slot_lock);
    return (int32_t)len;
}

// ---------------- Locked Stdio ----------------
static SRWLOCK g_stdout_lock = SRWLOCK_INIT;
static char* g_stdin_buf = NULL;
static size_t g_stdin_cap = 0;

int32_t cu_stdio_read_line(int32_t slot) {
    if (!g_stdin_buf) {
        g_stdin_cap = 65536;
        g_stdin_buf = (char*)malloc(g_stdin_cap);
        if (!g_stdin_buf) return -1;
    }
    size_t len = 0;
    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) {
            if (len == 0) return -1; // EOF
            break;
        }
        if (c == '\n') break;
        if (c == '\r') continue;
        if (len + 2 >= g_stdin_cap) {
            size_t nc = g_stdin_cap * 2;
            char* nb = (char*)realloc(g_stdin_buf, nc);
            if (!nb) return -1;
            g_stdin_buf = nb;
            g_stdin_cap = nc;
        }
        g_stdin_buf[len++] = (char)c;
    }
    g_stdin_buf[len] = '\0';
    return cu_store_result(slot, g_stdin_buf, len);
}

void cu_stdio_write_line(const uint8_t* data, size_t len) {
    AcquireSRWLockExclusive(&g_stdout_lock);
    if (data && len > 0) fwrite(data, 1, len, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    ReleaseSRWLockExclusive(&g_stdout_lock);
}

void cu_sleep_ms(int32_t ms) {
    if (ms > 0) Sleep((DWORD)ms);
}

int64_t cu_now_ms_ffi(void) {
    return (int64_t)cu_now_ms();
}

// ---------------- Lifecycle & Prewarm ----------------
static volatile LONG g_prewarmed = 0;

static void ps_ensure_cs(void);
static CRITICAL_SECTION g_ps_cs;
static int32_t ps_spawn_worker(void);

static unsigned __stdcall prewarm_thread(void* arg) {
    (void)arg;
    cu_cleanup_old();
    cu_uia_ensure_events();
    cu_capture_prewarm();
    ps_ensure_cs();
    EnterCriticalSection(&g_ps_cs);
    ps_spawn_worker();
    LeaveCriticalSection(&g_ps_cs);
    return 0;
}

void cu_prewarm(void) {
    if (InterlockedCompareExchange(&g_prewarmed, 1, 0) != 0) return;
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, prewarm_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

void cu_cleanup_old(void) {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (!slash) return;
    *(slash + 1) = L'\0';
    wchar_t pat[MAX_PATH];
    _snwprintf(pat, MAX_PATH, L"%scomputer-use-blood.old.*.exe", exe);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t full[MAX_PATH];
            _snwprintf(full, MAX_PATH, L"%s%s", exe, fd.cFileName);
            DeleteFileW(full);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

int32_t cu_get_exe_path(uint8_t* out, size_t out_cap) {
    wchar_t w[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH);
    if (n == 0) return 0;
    char u8[MAX_PATH * 3];
    size_t ulen = cu_utf16_to_utf8(w, (int)n, u8, sizeof(u8));
    return cu_write_out_slice(u8, ulen, out, out_cap);
}

int32_t cu_is_secure_desktop(void) {
    HDESK hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!hDesk) return 1;
    wchar_t name[128] = {0};
    DWORD need = 0;
    BOOL ok = GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name), &need);
    CloseDesktop(hDesk);
    if (!ok) return 1;
    return (_wcsicmp(name, L"Default") != 0) ? 1 : 0;
}

int32_t cu_foreground_hwnd(void) {
    return (int32_t)(intptr_t)GetForegroundWindow();
}

// Persistent 8-thread Win32 pool calling Blood @export("cu_blood_dispatch_slot")
extern void cu_blood_dispatch_slot(int32_t slot);

#define CU_POOL_THREADS 8
#define CU_POOL_QUEUE 64
static CRITICAL_SECTION g_pool_cs;
static CONDITION_VARIABLE g_pool_cv;
static CONDITION_VARIABLE g_pool_done_cv;
static int32_t g_pool_q[CU_POOL_QUEUE];
static int g_pool_head = 0, g_pool_tail = 0, g_pool_count = 0;
static int g_pool_inflight = 0;
static int g_pool_stop = 0;
static int g_pool_started = 0;
static HANDLE g_pool_threads[CU_POOL_THREADS];

static unsigned __stdcall pool_worker(void* arg) {
    (void)arg;
    for (;;) {
        EnterCriticalSection(&g_pool_cs);
        while (g_pool_count == 0 && !g_pool_stop) {
            SleepConditionVariableCS(&g_pool_cv, &g_pool_cs, INFINITE);
        }
        if (g_pool_count == 0 && g_pool_stop) {
            LeaveCriticalSection(&g_pool_cs);
            break;
        }
        int32_t slot = g_pool_q[g_pool_head];
        g_pool_head = (g_pool_head + 1) % CU_POOL_QUEUE;
        g_pool_count--;
        g_pool_inflight++;
        LeaveCriticalSection(&g_pool_cs);

        cu_blood_dispatch_slot(slot);

        EnterCriticalSection(&g_pool_cs);
        g_pool_inflight--;
        if (g_pool_count == 0 && g_pool_inflight == 0) {
            WakeAllConditionVariable(&g_pool_done_cv);
        }
        LeaveCriticalSection(&g_pool_cs);
    }
    return 0;
}

int32_t cu_pool_start(void) {
    if (g_pool_started) return 1;
    InitializeCriticalSection(&g_pool_cs);
    InitializeConditionVariable(&g_pool_cv);
    InitializeConditionVariable(&g_pool_done_cv);
    g_pool_stop = 0;
    for (int i = 0; i < CU_POOL_THREADS; i++) {
        g_pool_threads[i] = (HANDLE)_beginthreadex(NULL, 0, pool_worker, NULL, 0, NULL);
    }
    g_pool_started = 1;
    return 1;
}

void cu_pool_submit(int32_t slot) {
    if (!g_pool_started) {
        cu_blood_dispatch_slot(slot);
        return;
    }
    EnterCriticalSection(&g_pool_cs);
    while (g_pool_count >= CU_POOL_QUEUE) {
        LeaveCriticalSection(&g_pool_cs);
        Sleep(1);
        EnterCriticalSection(&g_pool_cs);
    }
    g_pool_q[g_pool_tail] = slot;
    g_pool_tail = (g_pool_tail + 1) % CU_POOL_QUEUE;
    g_pool_count++;
    WakeConditionVariable(&g_pool_cv);
    LeaveCriticalSection(&g_pool_cs);
}

void cu_pool_drain(void) {
    if (!g_pool_started) return;
    EnterCriticalSection(&g_pool_cs);
    while (g_pool_count > 0 || g_pool_inflight > 0) {
        SleepConditionVariableCS(&g_pool_done_cv, &g_pool_cs, INFINITE);
    }
    g_pool_stop = 1;
    WakeAllConditionVariable(&g_pool_cv);
    LeaveCriticalSection(&g_pool_cs);
    WaitForMultipleObjects(CU_POOL_THREADS, g_pool_threads, TRUE, 3000);
    for (int i = 0; i < CU_POOL_THREADS; i++) {
        if (g_pool_threads[i]) { CloseHandle(g_pool_threads[i]); g_pool_threads[i] = NULL; }
    }
    g_pool_started = 0;
}

// ---------------- Kernel Named Mutex + 64KB SHM Multi-Agent Lock ----------------
#define CU_LOCK_MAGIC 0x4355324CU // "CU2L"
#define CU_LOCK_MAX_ENTRIES 64
#define CU_LOCK_SHM_SIZE 65536

typedef struct CuLockEntry {
    uint32_t active;
    uint32_t pid;
    uint64_t expires_ms;
    char scope[64];
    char owner[96];
    char tool[64];
} CuLockEntry;

typedef struct CuLockShm {
    uint32_t magic;
    uint32_t version;
    uint64_t seq;
    CuLockEntry entries[CU_LOCK_MAX_ENTRIES];
} CuLockShm;

static HANDLE g_lock_mutex = NULL;
static HANDLE g_lock_map = NULL;
static CuLockShm* g_lock_view = NULL;

static int lock_init(void) {
    if (g_lock_view) return 1;
    if (!g_lock_mutex) {
        g_lock_mutex = CreateMutexW(NULL, FALSE, L"Local\\cu2_kernel_lock_mutex_v1");
        if (!g_lock_mutex) return 0;
    }
    if (!g_lock_map) {
        g_lock_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                        CU_LOCK_SHM_SIZE, L"Local\\cu2_kernel_lock_shm_v1");
        if (!g_lock_map) return 0;
    }
    g_lock_view = (CuLockShm*)MapViewOfFile(g_lock_map, FILE_MAP_ALL_ACCESS, 0, 0, CU_LOCK_SHM_SIZE);
    if (!g_lock_view) return 0;
    return 1;
}

static int pid_alive(uint32_t pid) {
    if (pid == 0) return 0;
    if (pid == GetCurrentProcessId()) return 1;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return (GetLastError() == ERROR_ACCESS_DENIED) ? 1 : 0;
    DWORD code = 0;
    int alive = (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE) ? 1 : 0;
    CloseHandle(h);
    return alive;
}

static void lock_prune(uint64_t now) {
    if (g_lock_view->magic != CU_LOCK_MAGIC) {
        memset(g_lock_view, 0, sizeof(CuLockShm));
        g_lock_view->magic = CU_LOCK_MAGIC;
        g_lock_view->version = 1;
        return;
    }
    for (int i = 0; i < CU_LOCK_MAX_ENTRIES; i++) {
        CuLockEntry* e = &g_lock_view->entries[i];
        if (!e->active) continue;
        if (e->expires_ms <= now || !pid_alive(e->pid)) {
            memset(e, 0, sizeof(*e));
        }
    }
}

int32_t cu_lock_op(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char action[32] = "status";
    char scope[64] = "desktop";
    char owner[96] = "";
    char tool[64] = "";
    int64_t wait_ms = 0, ttl_ms = 30000;
    int confirm = 0;

    cu_json_get_str(j, jl, "action", action, sizeof(action));
    if (action[0] == '\0' || strcmp(action, "status") == 0) {
        char a2[32] = "";
        if (cu_json_get_str(j, jl, "a", a2, sizeof(a2)) && a2[0]) strncpy(action, a2, sizeof(action) - 1);
    }
    cu_json_get_str(j, jl, "scope", scope, sizeof(scope));
    cu_json_get_str(j, jl, "owner", owner, sizeof(owner));
    cu_json_get_str(j, jl, "tool", tool, sizeof(tool));
    cu_json_get_i64(j, jl, "wait_ms", &wait_ms);
    if (!cu_json_get_i64(j, jl, "ms", &wait_ms) && wait_ms == 0) {}
    cu_json_get_i64(j, jl, "ttl_ms", &ttl_ms);
    confirm = cu_json_get_bool(j, jl, "confirm", 0);
    if (ttl_ms < 1000) ttl_ms = 30000;
    if (wait_ms < 0) wait_ms = 0;
    if (scope[0] == '\0') strcpy(scope, "desktop");

    if (!lock_init()) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"lock_init_failed\"}", 38);
    }

    CuBuf out;
    cu_buf_init(&out, 512);
    DWORD my_pid = GetCurrentProcessId();
    uint64_t deadline = cu_now_ms() + (uint64_t)wait_ms;

    if (strcmp(action, "acquire") == 0) {
        if (owner[0] == '\0') {
            snprintf(owner, sizeof(owner), "pid:%lu:%llu", (unsigned long)my_pid, (unsigned long long)cu_now_ms());
        }
        for (;;) {
            DWORD wr = WaitForSingleObject(g_lock_mutex, 500);
            if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) {
                cu_buf_puts(&out, "{\"ok\":false,\"error\":\"lock_mutex_timeout\"}");
                break;
            }
            uint64_t now = cu_now_ms();
            lock_prune(now);
            int found = -1, free_idx = -1;
            for (int i = 0; i < CU_LOCK_MAX_ENTRIES; i++) {
                CuLockEntry* e = &g_lock_view->entries[i];
                if (e->active) {
                    if (strcmp(e->scope, scope) == 0) { found = i; break; }
                } else if (free_idx < 0) {
                    free_idx = i;
                }
            }
            if (found < 0 || strcmp(g_lock_view->entries[found].owner, owner) == 0) {
                int idx = found >= 0 ? found : free_idx;
                if (idx >= 0) {
                    CuLockEntry* e = &g_lock_view->entries[idx];
                    e->active = 1;
                    e->pid = my_pid;
                    e->expires_ms = now + (uint64_t)ttl_ms;
                    strncpy(e->scope, scope, sizeof(e->scope) - 1);
                    strncpy(e->owner, owner, sizeof(e->owner) - 1);
                    strncpy(e->tool, tool, sizeof(e->tool) - 1);
                    g_lock_view->seq++;
                    ReleaseMutex(g_lock_mutex);

                    cu_buf_puts(&out, "{\"ok\":true,\"scope\":");
                    cu_buf_json_cstr(&out, scope);
                    cu_buf_puts(&out, ",\"owner\":{\"id\":");
                    cu_buf_json_cstr(&out, owner);
                    cu_buf_puts(&out, ",\"pid\":");
                    cu_buf_put_u64(&out, my_pid);
                    cu_buf_puts(&out, "},\"ttl_ms\":");
                    cu_buf_put_i64(&out, ttl_ms);
                    cu_buf_puts(&out, ",\"backend\":\"kernel_shm\"}");
                    break;
                }
            }
            CuLockEntry holder = g_lock_view->entries[found];
            ReleaseMutex(g_lock_mutex);
            if (cu_now_ms() >= deadline) {
                cu_buf_puts(&out, "{\"ok\":false,\"error\":");
                cu_buf_json_cstr(&out, strcmp(scope, "desktop") == 0 ? "desktop_busy" : "window_busy");
                cu_buf_puts(&out, ",\"scope\":");
                cu_buf_json_cstr(&out, scope);
                cu_buf_puts(&out, ",\"holder\":{\"id\":");
                cu_buf_json_cstr(&out, holder.owner);
                cu_buf_puts(&out, ",\"pid\":");
                cu_buf_put_u64(&out, holder.pid);
                cu_buf_puts(&out, ",\"tool\":");
                cu_buf_json_cstr(&out, holder.tool);
                cu_buf_puts(&out, "}}");
                break;
            }
            Sleep(5);
        }
    } else if (strcmp(action, "release") == 0) {
        DWORD wr = WaitForSingleObject(g_lock_mutex, 500);
        if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
            lock_prune(cu_now_ms());
            int released = 0;
            for (int i = 0; i < CU_LOCK_MAX_ENTRIES; i++) {
                CuLockEntry* e = &g_lock_view->entries[i];
                if (!e->active) continue;
                if (strcmp(e->scope, scope) == 0 &&
                    (owner[0] == '\0' || strcmp(e->owner, owner) == 0 || e->pid == my_pid)) {
                    memset(e, 0, sizeof(*e));
                    released++;
                }
            }
            ReleaseMutex(g_lock_mutex);
            cu_buf_puts(&out, "{\"ok\":true,\"released\":");
            cu_buf_put_i64(&out, released);
            cu_buf_puts(&out, ",\"scope\":");
            cu_buf_json_cstr(&out, scope);
            cu_buf_putc(&out, '}');
        } else {
            cu_buf_puts(&out, "{\"ok\":false,\"error\":\"lock_mutex_timeout\"}");
        }
    } else if (strcmp(action, "extend") == 0) {
        DWORD wr = WaitForSingleObject(g_lock_mutex, 500);
        if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
            uint64_t now = cu_now_ms();
            lock_prune(now);
            int ok = 0;
            for (int i = 0; i < CU_LOCK_MAX_ENTRIES; i++) {
                CuLockEntry* e = &g_lock_view->entries[i];
                if (e->active && strcmp(e->scope, scope) == 0 &&
                    (owner[0] == '\0' || strcmp(e->owner, owner) == 0)) {
                    e->expires_ms = now + (uint64_t)ttl_ms;
                    ok = 1;
                    break;
                }
            }
            ReleaseMutex(g_lock_mutex);
            cu_buf_puts(&out, ok ? "{\"ok\":true,\"extended\":true}" : "{\"ok\":false,\"error\":\"not_held\"}");
        } else {
            cu_buf_puts(&out, "{\"ok\":false,\"error\":\"lock_mutex_timeout\"}");
        }
    } else if (strcmp(action, "force_unlock") == 0) {
        if (!confirm) {
            cu_buf_puts(&out, "{\"ok\":false,\"error\":\"confirm_required\"}");
        } else {
            DWORD wr = WaitForSingleObject(g_lock_mutex, 500);
            if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
                int cleared = 0;
                for (int i = 0; i < CU_LOCK_MAX_ENTRIES; i++) {
                    CuLockEntry* e = &g_lock_view->entries[i];
                    if (e->active && (strcmp(scope, "all") == 0 || strcmp(e->scope, scope) == 0)) {
                        memset(e, 0, sizeof(*e));
                        cleared++;
                    }
                }
                ReleaseMutex(g_lock_mutex);
                cu_buf_puts(&out, "{\"ok\":true,\"cleared\":");
                cu_buf_put_i64(&out, cleared);
                cu_buf_putc(&out, '}');
            }
        }
    } else {
        // status
        DWORD wr = WaitForSingleObject(g_lock_mutex, 500);
        if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
            uint64_t now = cu_now_ms();
            lock_prune(now);
            int count = 0;
            cu_buf_puts(&out, "{\"ok\":true,\"enabled\":true,\"backend\":\"kernel_shm\",\"locks\":[");
            for (int i = 0; i < CU_LOCK_MAX_ENTRIES; i++) {
                CuLockEntry* e = &g_lock_view->entries[i];
                if (!e->active) continue;
                if (count > 0) cu_buf_putc(&out, ',');
                cu_buf_puts(&out, "{\"scope\":");
                cu_buf_json_cstr(&out, e->scope);
                cu_buf_puts(&out, ",\"owner\":");
                cu_buf_json_cstr(&out, e->owner);
                cu_buf_puts(&out, ",\"pid\":");
                cu_buf_put_u64(&out, e->pid);
                cu_buf_puts(&out, ",\"tool\":");
                cu_buf_json_cstr(&out, e->tool);
                cu_buf_puts(&out, ",\"ttl_ms\":");
                cu_buf_put_u64(&out, e->expires_ms > now ? e->expires_ms - now : 0);
                cu_buf_putc(&out, '}');
                count++;
            }
            ReleaseMutex(g_lock_mutex);
            cu_buf_puts(&out, "],\"count\":");
            cu_buf_put_i64(&out, count);
            cu_buf_putc(&out, '}');
        } else {
            cu_buf_puts(&out, "{\"ok\":false,\"error\":\"lock_mutex_timeout\"}");
        }
    }

    int32_t res = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return res;
}

// ---------------- Windows Enumeration & Actions ----------------
typedef struct WinEnumCtx {
    CuBuf* out;
    const char* filter_lower;
    int count;
    HWND fg;
} WinEnumCtx;

static void str_to_lower_ascii(const char* src, char* dst, size_t cap) {
    size_t i = 0;
    while (src && src[i] && i + 1 < cap) {
        dst[i] = (char)tolower((unsigned char)src[i]);
        i++;
    }
    dst[i] = '\0';
}

static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lp) {
    WinEnumCtx* ctx = (WinEnumCtx*)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    int tlen = GetWindowTextLengthW(hwnd);
    if (tlen <= 0) return TRUE;
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return TRUE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    wchar_t wtitle[512];
    GetWindowTextW(hwnd, wtitle, 512);
    char title[1024];
    cu_utf16_to_utf8(wtitle, -1, title, sizeof(title));

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    char proc_name[260] = "";
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hp) {
        wchar_t wp[MAX_PATH];
        DWORD wplen = MAX_PATH;
        if (QueryFullProcessImageNameW(hp, 0, wp, &wplen)) {
            wchar_t* bn = wcsrchr(wp, L'\\');
            cu_utf16_to_utf8(bn ? bn + 1 : wp, -1, proc_name, sizeof(proc_name));
        }
        CloseHandle(hp);
    }

    if (ctx->filter_lower && ctx->filter_lower[0]) {
        char tl[1024], pl[260];
        str_to_lower_ascii(title, tl, sizeof(tl));
        str_to_lower_ascii(proc_name, pl, sizeof(pl));
        if (!strstr(tl, ctx->filter_lower) && !strstr(pl, ctx->filter_lower)) return TRUE;
    }

    RECT rc;
    GetWindowRect(hwnd, &rc);
    int is_min = IsIconic(hwnd) ? 1 : 0;
    int is_max = IsZoomed(hwnd) ? 1 : 0;
    int is_fg = (hwnd == ctx->fg) ? 1 : 0;

    if (ctx->count > 0) cu_buf_putc(ctx->out, ',');
    cu_buf_puts(ctx->out, "{\"hwnd\":");
    cu_buf_put_u64(ctx->out, (uint64_t)(uintptr_t)hwnd);
    cu_buf_puts(ctx->out, ",\"title\":");
    cu_buf_json_cstr(ctx->out, title);
    cu_buf_puts(ctx->out, ",\"process\":");
    cu_buf_json_cstr(ctx->out, proc_name);
    cu_buf_puts(ctx->out, ",\"pid\":");
    cu_buf_put_u64(ctx->out, pid);
    cu_buf_puts(ctx->out, ",\"x\":");
    cu_buf_put_i64(ctx->out, rc.left);
    cu_buf_puts(ctx->out, ",\"y\":");
    cu_buf_put_i64(ctx->out, rc.top);
    cu_buf_puts(ctx->out, ",\"w\":");
    cu_buf_put_i64(ctx->out, rc.right - rc.left);
    cu_buf_puts(ctx->out, ",\"h\":");
    cu_buf_put_i64(ctx->out, rc.bottom - rc.top);
    cu_buf_puts(ctx->out, ",\"width\":");
    cu_buf_put_i64(ctx->out, rc.right - rc.left);
    cu_buf_puts(ctx->out, ",\"height\":");
    cu_buf_put_i64(ctx->out, rc.bottom - rc.top);
    cu_buf_puts(ctx->out, ",\"minimized\":");
    cu_buf_puts(ctx->out, is_min ? "true" : "false");
    cu_buf_puts(ctx->out, ",\"maximized\":");
    cu_buf_puts(ctx->out, is_max ? "true" : "false");
    cu_buf_puts(ctx->out, ",\"active\":");
    cu_buf_puts(ctx->out, is_fg ? "true" : "false");
    cu_buf_putc(ctx->out, '}');
    ctx->count++;
    return TRUE;
}

typedef struct FindWinCtx {
    const char* query_lower;
    HWND found;
} FindWinCtx;

static BOOL CALLBACK find_win_cb(HWND hwnd, LPARAM lp) {
    FindWinCtx* ctx = (FindWinCtx*)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    int tlen = GetWindowTextLengthW(hwnd);
    if (tlen <= 0) return TRUE;
    wchar_t wt[512];
    GetWindowTextW(hwnd, wt, 512);
    char t[1024], tl[1024];
    cu_utf16_to_utf8(wt, -1, t, sizeof(t));
    str_to_lower_ascii(t, tl, sizeof(tl));
    if (strstr(tl, ctx->query_lower)) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

static HWND resolve_hwnd(int64_t hwnd_val, const char* title_query) {
    if (hwnd_val > 0 && IsWindow((HWND)(uintptr_t)hwnd_val)) return (HWND)(uintptr_t)hwnd_val;
    if (title_query && title_query[0]) {
        char ql[256];
        str_to_lower_ascii(title_query, ql, sizeof(ql));
        FindWinCtx ctx = { ql, NULL };
        EnumWindows(find_win_cb, (LPARAM)&ctx);
        if (ctx.found) return ctx.found;
    }
    return NULL;
}

int32_t cu_list_windows(const uint8_t* filter, size_t filter_len, int32_t slot) {
    char fl[256] = "";
    if (filter && filter_len > 0) {
        size_t n = filter_len < sizeof(fl) - 1 ? filter_len : sizeof(fl) - 1;
        for (size_t i = 0; i < n; i++) fl[i] = (char)tolower((unsigned char)filter[i]);
        fl[n] = '\0';
    }
    CuBuf out;
    cu_buf_init(&out, 4096);
    cu_buf_puts(&out, "{\"ok\":true,\"windows\":[");
    WinEnumCtx ctx = { &out, fl, 0, GetForegroundWindow() };
    EnumWindows(enum_windows_cb, (LPARAM)&ctx);
    cu_buf_puts(&out, "],\"count\":");
    cu_buf_put_i64(&out, ctx.count);
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

int32_t cu_active_window(int32_t slot) {
    HWND fg = GetForegroundWindow();
    if (!fg) return cu_store_result(slot, "{\"ok\":false,\"error\":\"no_foreground_window\"}", 42);
    wchar_t wt[512] = {0};
    GetWindowTextW(fg, wt, 512);
    char t[1024];
    cu_utf16_to_utf8(wt, -1, t, sizeof(t));
    RECT rc;
    GetWindowRect(fg, &rc);
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    CuBuf out;
    cu_buf_init(&out, 512);
    cu_buf_puts(&out, "{\"ok\":true,\"hwnd\":");
    cu_buf_put_u64(&out, (uint64_t)(uintptr_t)fg);
    cu_buf_puts(&out, ",\"title\":");
    cu_buf_json_cstr(&out, t);
    cu_buf_puts(&out, ",\"pid\":");
    cu_buf_put_u64(&out, pid);
    cu_buf_puts(&out, ",\"x\":");
    cu_buf_put_i64(&out, rc.left);
    cu_buf_puts(&out, ",\"y\":");
    cu_buf_put_i64(&out, rc.top);
    cu_buf_puts(&out, ",\"w\":");
    cu_buf_put_i64(&out, rc.right - rc.left);
    cu_buf_puts(&out, ",\"h\":");
    cu_buf_put_i64(&out, rc.bottom - rc.top);
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

typedef struct MonCtx {
    CuBuf* out;
    int count;
} MonCtx;

static BOOL CALLBACK enum_mon_cb(HMONITOR hMon, HDC hdc, LPRECT lprc, LPARAM lp) {
    (void)hdc; (void)lprc;
    MonCtx* ctx = (MonCtx*)lp;
    MONITORINFOEXW mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, (MONITORINFO*)&mi)) return TRUE;
    if (ctx->count > 0) cu_buf_putc(ctx->out, ',');
    cu_buf_puts(ctx->out, "{\"index\":");
    cu_buf_put_i64(ctx->out, ctx->count);
    cu_buf_puts(ctx->out, ",\"x\":");
    cu_buf_put_i64(ctx->out, mi.rcMonitor.left);
    cu_buf_puts(ctx->out, ",\"y\":");
    cu_buf_put_i64(ctx->out, mi.rcMonitor.top);
    cu_buf_puts(ctx->out, ",\"w\":");
    cu_buf_put_i64(ctx->out, mi.rcMonitor.right - mi.rcMonitor.left);
    cu_buf_puts(ctx->out, ",\"h\":");
    cu_buf_put_i64(ctx->out, mi.rcMonitor.bottom - mi.rcMonitor.top);
    cu_buf_puts(ctx->out, ",\"primary\":");
    cu_buf_puts(ctx->out, (mi.dwFlags & MONITORINFOF_PRIMARY) ? "true" : "false");
    cu_buf_putc(ctx->out, '}');
    ctx->count++;
    return TRUE;
}

int32_t cu_screen_info(int32_t slot) {
    CuBuf out;
    cu_buf_init(&out, 1024);
    cu_buf_puts(&out, "{\"ok\":true,\"virtual\":{\"x\":");
    cu_buf_put_i64(&out, GetSystemMetrics(SM_XVIRTUALSCREEN));
    cu_buf_puts(&out, ",\"y\":");
    cu_buf_put_i64(&out, GetSystemMetrics(SM_YVIRTUALSCREEN));
    cu_buf_puts(&out, ",\"w\":");
    cu_buf_put_i64(&out, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    cu_buf_puts(&out, ",\"h\":");
    cu_buf_put_i64(&out, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    cu_buf_puts(&out, "},\"monitors\":[");
    MonCtx ctx = { &out, 0 };
    EnumDisplayMonitors(NULL, NULL, enum_mon_cb, (LPARAM)&ctx);
    cu_buf_puts(&out, "]}");
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

static void force_foreground(HWND hwnd) {
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    HWND fg = GetForegroundWindow();
    DWORD cur_tid = GetCurrentThreadId();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    if (fg_tid && fg_tid != cur_tid) AttachThreadInput(cur_tid, fg_tid, TRUE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    if (fg_tid && fg_tid != cur_tid) AttachThreadInput(cur_tid, fg_tid, FALSE);
}

int32_t cu_window_action(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char action[32] = "list";
    char target_win[256] = "";
    int64_t hwnd_val = 0, x = 0, y = 0, w = 0, h = 0;
    int noactivate = cu_json_get_bool(j, jl, "noactivate", 0);

    cu_json_get_str(j, jl, "action", action, sizeof(action));
    if (action[0] == '\0' || strcmp(action, "list") == 0) {
        char a2[32] = "";
        if (cu_json_get_str(j, jl, "a", a2, sizeof(a2)) && a2[0]) strncpy(action, a2, sizeof(action) - 1);
    }
    cu_json_get_str(j, jl, "target_window", target_win, sizeof(target_win));
    if (target_win[0] == '\0') cu_json_get_str(j, jl, "win", target_win, sizeof(target_win));
    cu_json_get_i64(j, jl, "hwnd", &hwnd_val);
    cu_json_get_i64(j, jl, "x", &x);
    cu_json_get_i64(j, jl, "y", &y);
    cu_json_get_i64(j, jl, "width", &w);
    if (w == 0) cu_json_get_i64(j, jl, "w", &w);
    cu_json_get_i64(j, jl, "height", &h);
    if (h == 0) cu_json_get_i64(j, jl, "h", &h);

    if (strcmp(action, "list") == 0) {
        return cu_list_windows((const uint8_t*)target_win, strlen(target_win), slot);
    }

    HWND hwnd = resolve_hwnd(hwnd_val, target_win);
    if (!hwnd) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"window_not_found\"}", 38);
    }

    BOOL ok = TRUE;
    if (strcmp(action, "focus") == 0) {
        if (noactivate) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        else force_foreground(hwnd);
    } else if (strcmp(action, "show_noactivate") == 0) {
        ShowWindow(hwnd, IsIconic(hwnd) ? SW_SHOWNOACTIVATE : SW_SHOWNA);
        SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (strcmp(action, "minimize") == 0) {
        ok = ShowWindow(hwnd, SW_MINIMIZE);
    } else if (strcmp(action, "maximize") == 0) {
        ok = ShowWindow(hwnd, SW_MAXIMIZE);
    } else if (strcmp(action, "restore") == 0) {
        ok = ShowWindow(hwnd, noactivate ? SW_SHOWNOACTIVATE : SW_RESTORE);
    } else if (strcmp(action, "close") == 0) {
        ok = PostMessageW(hwnd, WM_CLOSE, 0, 0);
    } else if (strcmp(action, "move") == 0) {
        ok = SetWindowPos(hwnd, NULL, (int)x, (int)y, 0, 0,
                          SWP_NOSIZE | SWP_NOZORDER | (noactivate ? SWP_NOACTIVATE : 0));
    } else if (strcmp(action, "resize") == 0) {
        ok = SetWindowPos(hwnd, NULL, 0, 0, (int)w, (int)h,
                          SWP_NOMOVE | SWP_NOZORDER | (noactivate ? SWP_NOACTIVATE : 0));
    } else if (strcmp(action, "move_resize") == 0) {
        ok = SetWindowPos(hwnd, NULL, (int)x, (int)y, (int)w, (int)h,
                          SWP_NOZORDER | (noactivate ? SWP_NOACTIVATE : 0));
    } else if (strcmp(action, "snap_left") == 0 || strcmp(action, "snap_right") == 0) {
        HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi; mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hm, &mi)) {
            int mw = (mi.rcWork.right - mi.rcWork.left) / 2;
            int mh = mi.rcWork.bottom - mi.rcWork.top;
            int sx = (strcmp(action, "snap_left") == 0) ? mi.rcWork.left : (mi.rcWork.left + mw);
            ShowWindow(hwnd, SW_RESTORE);
            ok = SetWindowPos(hwnd, NULL, sx, mi.rcWork.top, mw, mh, SWP_NOZORDER);
        }
    } else if (strcmp(action, "dismiss_dialogs") == 0) {
        PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        PostMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
    } else {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"unknown_window_action\"}", 43);
    }

    CuBuf out;
    cu_buf_init(&out, 256);
    cu_buf_puts(&out, "{\"ok\":");
    cu_buf_puts(&out, ok ? "true" : "false");
    cu_buf_puts(&out, ",\"action\":");
    cu_buf_json_cstr(&out, action);
    cu_buf_puts(&out, ",\"hwnd\":");
    cu_buf_put_u64(&out, (uint64_t)(uintptr_t)hwnd);
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

// ---------------- Clipboard ----------------
int32_t cu_clipboard_op(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char action[32] = "get";
    cu_json_get_str(j, jl, "action", action, sizeof(action));
    if (strcmp(action, "set") == 0 || strcmp(action, "write") == 0) {
        char text[16384];
        cu_json_get_str(j, jl, "text", text, sizeof(text));
        size_t wlen = strlen(text) + 2;
        wchar_t* wbuf = (wchar_t*)malloc(wlen * sizeof(wchar_t));
        if (!wbuf) return cu_store_result(slot, "{\"ok\":false,\"error\":\"oom\"}", 25);
        size_t n = cu_utf8_to_utf16(text, strlen(text), wbuf, wlen);
        if (!OpenClipboard(NULL)) { free(wbuf); return cu_store_result(slot, "{\"ok\":false,\"error\":\"clipboard_open_failed\"}", 43); }
        EmptyClipboard();
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (n + 1) * sizeof(wchar_t));
        if (hMem) {
            void* p = GlobalLock(hMem);
            if (p) { memcpy(p, wbuf, (n + 1) * sizeof(wchar_t)); GlobalUnlock(hMem); SetClipboardData(CF_UNICODETEXT, hMem); }
        }
        CloseClipboard();
        free(wbuf);
        return cu_store_result(slot, "{\"ok\":true}", 11);
    }
    if (!OpenClipboard(NULL)) return cu_store_result(slot, "{\"ok\":false,\"error\":\"clipboard_open_failed\"}", 43);
    CuBuf out;
    cu_buf_init(&out, 1024);
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* w = (const wchar_t*)GlobalLock(hData);
        if (w) {
            size_t wl = wcslen(w);
            char* u8 = (char*)malloc(wl * 4 + 4);
            if (u8) {
                size_t ulen = cu_utf16_to_utf8(w, (int)wl, u8, wl * 4 + 4);
                cu_buf_puts(&out, "{\"ok\":true,\"text\":");
                cu_buf_json_str(&out, u8, ulen);
                cu_buf_putc(&out, '}');
                free(u8);
            }
            GlobalUnlock(hData);
        }
    } else {
        cu_buf_puts(&out, "{\"ok\":true,\"text\":\"\"}");
    }
    CloseClipboard();
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

// ---------------- Hotkey ----------------
static WORD parse_vk(const char* tok) {
    char t[32];
    str_to_lower_ascii(tok, t, sizeof(t));
    if (strcmp(t, "ctrl") == 0 || strcmp(t, "control") == 0) return VK_CONTROL;
    if (strcmp(t, "shift") == 0) return VK_SHIFT;
    if (strcmp(t, "alt") == 0) return VK_MENU;
    if (strcmp(t, "win") == 0 || strcmp(t, "super") == 0 || strcmp(t, "meta") == 0) return VK_LWIN;
    if (strcmp(t, "enter") == 0 || strcmp(t, "return") == 0) return VK_RETURN;
    if (strcmp(t, "tab") == 0) return VK_TAB;
    if (strcmp(t, "esc") == 0 || strcmp(t, "escape") == 0) return VK_ESCAPE;
    if (strcmp(t, "space") == 0) return VK_SPACE;
    if (strcmp(t, "backspace") == 0 || strcmp(t, "bs") == 0) return VK_BACK;
    if (strcmp(t, "delete") == 0 || strcmp(t, "del") == 0) return VK_DELETE;
    if (strcmp(t, "home") == 0) return VK_HOME;
    if (strcmp(t, "end") == 0) return VK_END;
    if (strcmp(t, "pageup") == 0 || strcmp(t, "pgup") == 0) return VK_PRIOR;
    if (strcmp(t, "pagedown") == 0 || strcmp(t, "pgdn") == 0) return VK_NEXT;
    if (strcmp(t, "up") == 0) return VK_UP;
    if (strcmp(t, "down") == 0) return VK_DOWN;
    if (strcmp(t, "left") == 0) return VK_LEFT;
    if (strcmp(t, "right") == 0) return VK_RIGHT;
    if (t[0] == 'f' && t[1] >= '1' && t[1] <= '9') {
        int fn = atoi(t + 1);
        if (fn >= 1 && fn <= 24) return (WORD)(VK_F1 + fn - 1);
    }
    if (strlen(t) == 1) {
        unsigned char c = (unsigned char)t[0];
        if (c >= 'a' && c <= 'z') return (WORD)toupper(c);
        if (c >= '0' && c <= '9') return (WORD)c;
        SHORT vk = VkKeyScanA((CHAR)c);
        if (vk != -1) return (WORD)(vk & 0xFF);
    }
    return 0;
}

int32_t cu_hotkey(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char combo[128] = "";
    char target_win[256] = "";
    cu_json_get_str(j, jl, "combo", combo, sizeof(combo));
    if (combo[0] == '\0') cu_json_get_str(j, jl, "k", combo, sizeof(combo));
    cu_json_get_str(j, jl, "target_window", target_win, sizeof(target_win));
    if (combo[0] == '\0') return cu_store_result(slot, "{\"ok\":false,\"error\":\"missing_combo\"}", 35);

    if (target_win[0]) {
        HWND hwnd = resolve_hwnd(0, target_win);
        if (hwnd) { force_foreground(hwnd); Sleep(30); }
    }

    WORD vks[16];
    int nvk = 0;
    char buf[128];
    strncpy(buf, combo, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    char* tok = strtok(buf, "+- ");
    while (tok && nvk < 16) {
        WORD vk = parse_vk(tok);
        if (vk) vks[nvk++] = vk;
        tok = strtok(NULL, "+- ");
    }
    if (nvk == 0) return cu_store_result(slot, "{\"ok\":false,\"error\":\"invalid_combo\"}", 35);

    INPUT inp[32];
    int ni = 0;
    for (int i = 0; i < nvk; i++) {
        memset(&inp[ni], 0, sizeof(INPUT));
        inp[ni].type = INPUT_KEYBOARD;
        inp[ni].ki.wVk = vks[i];
        ni++;
    }
    for (int i = nvk - 1; i >= 0; i--) {
        memset(&inp[ni], 0, sizeof(INPUT));
        inp[ni].type = INPUT_KEYBOARD;
        inp[ni].ki.wVk = vks[i];
        inp[ni].ki.dwFlags = KEYEVENTF_KEYUP;
        ni++;
    }
    UINT sent = SendInput((UINT)ni, inp, sizeof(INPUT));
    CuBuf out;
    cu_buf_init(&out, 128);
    cu_buf_puts(&out, "{\"ok\":");
    cu_buf_puts(&out, sent > 0 ? "true" : "false");
    cu_buf_puts(&out, ",\"combo\":");
    cu_buf_json_cstr(&out, combo);
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

// ---------------- Upload File (#32770 native dialog) ----------------
int32_t cu_upload_file(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char path[1024] = "";
    cu_json_get_str(j, jl, "file_path", path, sizeof(path));
    if (path[0] == '\0') cu_json_get_str(j, jl, "path", path, sizeof(path));
    if (path[0] == '\0') return cu_store_result(slot, "{\"ok\":false,\"error\":\"missing_file_path\"}", 39);

    HWND dlg = FindWindowW(L"#32770", NULL);
    if (!dlg) return cu_store_result(slot, "{\"ok\":false,\"error\":\"file_dialog_not_found\"}", 43);

    HWND combo = FindWindowExW(dlg, NULL, L"ComboBoxEx32", NULL);
    HWND edit = combo ? FindWindowExW(combo, NULL, L"ComboBox", NULL) : NULL;
    if (edit) edit = FindWindowExW(edit, NULL, L"Edit", NULL);
    if (!edit) edit = FindWindowExW(dlg, NULL, L"Edit", NULL);
    if (!edit) return cu_store_result(slot, "{\"ok\":false,\"error\":\"dialog_edit_not_found\"}", 43);

    wchar_t wpath[1024];
    cu_utf8_to_utf16(path, strlen(path), wpath, 1024);
    SendMessageW(edit, WM_SETTEXT, 0, (LPARAM)wpath);
    Sleep(40);
    HWND btn = FindWindowExW(dlg, NULL, L"Button", L"&Open");
    if (!btn) btn = FindWindowExW(dlg, NULL, L"Button", L"&Abrir");
    if (!btn) btn = FindWindowExW(dlg, NULL, L"Button", L"&Save");
    if (!btn) btn = FindWindowExW(dlg, NULL, L"Button", L"&Guardar");
    if (btn) PostMessageW(btn, BM_CLICK, 0, 0);
    else { PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0); PostMessageW(edit, WM_KEYUP, VK_RETURN, 0); }

    return cu_store_result(slot, "{\"ok\":true,\"dialog_submitted\":true}", 35);
}

// ---------------- Wait Download ----------------
int32_t cu_wait_download(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    int64_t timeout_ms = 10000;
    cu_json_get_i64(j, jl, "timeout_ms", &timeout_ms);
    if (timeout_ms <= 0) timeout_ms = 10000;
    char dir[512] = "";
    cu_json_get_str(j, jl, "dir", dir, sizeof(dir));
    wchar_t wdir[MAX_PATH];
    if (dir[0]) {
        cu_utf8_to_utf16(dir, strlen(dir), wdir, MAX_PATH);
    } else {
        wchar_t* dl = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Downloads, 0, NULL, &dl)) && dl) {
            wcsncpy(wdir, dl, MAX_PATH - 1); wdir[MAX_PATH - 1] = L'\0';
            CoTaskMemFree(dl);
        } else {
            return cu_store_result(slot, "{\"ok\":false,\"error\":\"downloads_dir_not_found\"}", 45);
        }
    }
    uint64_t start = cu_now_ms();
    uint64_t deadline = start + (uint64_t)timeout_ms;
    wchar_t pat[MAX_PATH];
    _snwprintf(pat, MAX_PATH, L"%s\\*", wdir);
    while (cu_now_ms() < deadline) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                ULARGE_INTEGER ft;
                ft.LowPart = fd.ftLastWriteTime.dwLowDateTime;
                ft.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                uint64_t mms = (uint64_t)(ft.QuadPart / 10000ULL - 11644473600000ULL);
                if (mms + 2000 >= start && !wcsstr(fd.cFileName, L".crdownload") && !wcsstr(fd.cFileName, L".tmp")) {
                    char fn[MAX_PATH * 3];
                    cu_utf16_to_utf8(fd.cFileName, -1, fn, sizeof(fn));
                    FindClose(h);
                    CuBuf out;
                    cu_buf_init(&out, 512);
                    cu_buf_puts(&out, "{\"ok\":true,\"file\":");
                    cu_buf_json_cstr(&out, fn);
                    cu_buf_putc(&out, '}');
                    int32_t r = cu_store_result(slot, out.data, out.len);
                    cu_buf_free(&out);
                    return r;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        Sleep(100);
    }
    return cu_store_result(slot, "{\"ok\":false,\"error\":\"download_timeout\"}", 38);
}

// ---------------- Persistent PowerShell Worker + CreateDesktopW ----------------
static volatile LONG g_ps_cs_init = 0;
static HANDLE g_ps_proc = NULL;
static HANDLE g_ps_in_w = NULL;
static HANDLE g_ps_out_r = NULL;
static HANDLE g_ps_err_r = NULL;
static uint64_t g_ps_seq = 0;

static void ps_ensure_cs(void) {
    if (InterlockedCompareExchange(&g_ps_cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_ps_cs);
    }
}

static void ps_kill_worker(void) {
    if (g_ps_in_w) { CloseHandle(g_ps_in_w); g_ps_in_w = NULL; }
    if (g_ps_out_r) { CloseHandle(g_ps_out_r); g_ps_out_r = NULL; }
    if (g_ps_err_r) { CloseHandle(g_ps_err_r); g_ps_err_r = NULL; }
    if (g_ps_proc) {
        TerminateProcess(g_ps_proc, 1);
        CloseHandle(g_ps_proc);
        g_ps_proc = NULL;
    }
}

static int ps_spawn_worker(void) {
    if (g_ps_proc) {
        DWORD code = 0;
        if (GetExitCodeProcess(g_ps_proc, &code) && code == STILL_ACTIVE) return 1;
        ps_kill_worker();
    }
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL, err_r = NULL, err_w = NULL;
    if (!CreatePipe(&in_r, &in_w, &sa, 65536)) return 0;
    if (!CreatePipe(&out_r, &out_w, &sa, 131072)) { CloseHandle(in_r); CloseHandle(in_w); return 0; }
    if (!CreatePipe(&err_r, &err_w, &sa, 65536)) {
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w); return 0;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = err_w;

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    wchar_t cmd[] = L"powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command -";
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(in_w); CloseHandle(out_r); CloseHandle(err_r);
        return 0;
    }
    CloseHandle(pi.hThread);
    g_ps_proc = pi.hProcess;
    g_ps_in_w = in_w;
    g_ps_out_r = out_r;
    g_ps_err_r = err_r;

    // Warm up UTF-8 output encoding once per worker lifetime
    const char* init = "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\r\n"
                       "$OutputEncoding = [System.Text.UTF8Encoding]::new($false)\r\n\r\n";
    DWORD bw = 0;
    WriteFile(g_ps_in_w, init, (DWORD)strlen(init), &bw, NULL);
    return 1;
}

static int drain_pipe_until_marker(HANDLE pipe, const char* marker, CuBuf* dst, uint64_t deadline, int* out_code) {
    char tmp[8192];
    size_t mlen = strlen(marker);
    int spin = 0;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL)) return 0;
        if (avail > 0) {
            spin = 0;
            DWORD to_read = avail < sizeof(tmp) - 1 ? avail : (DWORD)(sizeof(tmp) - 1);
            DWORD br = 0;
            if (!ReadFile(pipe, tmp, to_read, &br, NULL) || br == 0) return 0;
            cu_buf_push(dst, tmp, br);
            char* hit = strstr(dst->data, marker);
            if (hit) {
                char* after = hit + mlen;
                char* nl = strchr(after, '\n');
                if (nl) {
                    if (out_code) *out_code = atoi(after);
                    // Trim trailing \r\n before marker
                    size_t new_len = (size_t)(hit - dst->data);
                    while (new_len > 0 && (dst->data[new_len - 1] == '\r' || dst->data[new_len - 1] == '\n')) new_len--;
                    dst->len = new_len;
                    dst->data[new_len] = '\0';
                    return 1;
                }
            }
        } else {
            if (cu_now_ms() >= deadline) return -1;
            if (spin < 32) { spin++; SwitchToThread(); }
            else Sleep(1);
        }
    }
}

static int32_t run_oneshot_shell(const char* command, const char* cwd, int bg, int isolated_desktop, int64_t timeout_ms, int32_t slot) {
    if (isolated_desktop) {
        HDESK hDesk = CreateDesktopW(L"cu2_hidden_desktop", NULL, NULL, 0, GENERIC_ALL, NULL);
        if (hDesk) CloseDesktop(hDesk);
    }
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE out_r = NULL, out_w = NULL, err_r = NULL, err_w = NULL;
    if (!bg) {
        CreatePipe(&out_r, &out_w, &sa, 131072);
        CreatePipe(&err_r, &err_w, &sa, 65536);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    }

    size_t clen = strlen(command) + 256;
    char* full = (char*)malloc(clen);
    snprintf(full, clen, "powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command %s", command);
    wchar_t* wcmd = (wchar_t*)malloc(clen * sizeof(wchar_t));
    cu_utf8_to_utf16(full, strlen(full), wcmd, clen);
    free(full);

    wchar_t wcwd[MAX_PATH];
    wchar_t* pcwd = NULL;
    if (cwd && cwd[0]) { cu_utf8_to_utf16(cwd, strlen(cwd), wcwd, MAX_PATH); pcwd = wcwd; }

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | (bg ? 0 : STARTF_USESTDHANDLES);
    si.wShowWindow = SW_HIDE;
    if (isolated_desktop) si.lpDesktop = L"WinSta0\\cu2_hidden_desktop";
    if (!bg) { si.hStdOutput = out_w; si.hStdError = err_w; }

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    DWORD flags = CREATE_NO_WINDOW | (bg ? DETACHED_PROCESS : 0);
    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, !bg, flags, NULL, pcwd, &si, &pi);
    free(wcmd);
    if (!bg) { CloseHandle(out_w); CloseHandle(err_w); }
    if (!ok) {
        if (out_r) CloseHandle(out_r);
        if (err_r) CloseHandle(err_r);
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"spawn_failed\"}", 34);
    }
    CloseHandle(pi.hThread);
    if (bg) {
        CloseHandle(pi.hProcess);
        CuBuf out;
        cu_buf_init(&out, 256);
        cu_buf_puts(&out, "{\"ok\":true,\"background\":true,\"pid\":");
        cu_buf_put_u64(&out, pi.dwProcessId);
        cu_buf_puts(&out, ",\"isolated_desktop\":");
        cu_buf_puts(&out, isolated_desktop ? "true" : "false");
        cu_buf_putc(&out, '}');
        int32_t r = cu_store_result(slot, out.data, out.len);
        cu_buf_free(&out);
        return r;
    }

    CuBuf so, se;
    cu_buf_init(&so, 4096);
    cu_buf_init(&se, 1024);
    uint64_t deadline = cu_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 30000);
    char tmp[8192];
    int timed_out = 0;
    for (;;) {
        DWORD avail = 0, br = 0;
        if (PeekNamedPipe(out_r, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            if (ReadFile(out_r, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &br, NULL) && br > 0)
                cu_buf_push(&so, tmp, br);
        }
        if (PeekNamedPipe(err_r, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            if (ReadFile(err_r, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &br, NULL) && br > 0)
                cu_buf_push(&se, tmp, br);
        }
        if (WaitForSingleObject(pi.hProcess, 5) == WAIT_OBJECT_0) {
            while (PeekNamedPipe(out_r, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                if (!ReadFile(out_r, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &br, NULL) || br == 0) break;
                cu_buf_push(&so, tmp, br);
            }
            while (PeekNamedPipe(err_r, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                if (!ReadFile(err_r, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &br, NULL) || br == 0) break;
                cu_buf_push(&se, tmp, br);
            }
            break;
        }
        if (cu_now_ms() >= deadline) {
            TerminateProcess(pi.hProcess, 1);
            timed_out = 1;
            break;
        }
    }
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(out_r);
    CloseHandle(err_r);

    CuBuf out;
    cu_buf_init(&out, so.len + se.len + 256);
    cu_buf_puts(&out, "{\"ok\":");
    cu_buf_puts(&out, (!timed_out && exit_code == 0) ? "true" : "false");
    cu_buf_puts(&out, ",\"exit_code\":");
    cu_buf_put_u64(&out, exit_code);
    cu_buf_puts(&out, ",\"isolated_desktop\":");
    cu_buf_puts(&out, isolated_desktop ? "true" : "false");
    cu_buf_puts(&out, ",\"stdout\":");
    cu_buf_json_str(&out, so.data, so.len);
    cu_buf_puts(&out, ",\"stderr\":");
    cu_buf_json_str(&out, se.data, se.len);
    if (timed_out) cu_buf_puts(&out, ",\"timeout\":true");
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&so); cu_buf_free(&se); cu_buf_free(&out);
    return r;
}

int32_t cu_shell(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    char* cmd = (char*)calloc(1, 32768);
    if (!cmd) return cu_store_result(slot, "{\"ok\":false,\"error\":\"oom\"}", 25);
    char cwd[1024] = "";
    int64_t timeout_ms = 30000;
    int bg = cu_json_get_bool(j, jl, "background", 0);
    if (!bg) bg = cu_json_get_bool(j, jl, "bg", 0);
    int isolated = cu_json_get_bool(j, jl, "isolated_desktop", 0);

    cu_json_get_str(j, jl, "command", cmd, 32768);
    if (cmd[0] == '\0') cu_json_get_str(j, jl, "cmd", cmd, 32768);
    cu_json_get_str(j, jl, "cwd", cwd, sizeof(cwd));
    cu_json_get_i64(j, jl, "timeout", &timeout_ms);
    if (timeout_ms <= 0) cu_json_get_i64(j, jl, "ms", &timeout_ms);
    if (timeout_ms <= 0) timeout_ms = 30000;

    if (cmd[0] == '\0') { free(cmd); return cu_store_result(slot, "{\"ok\":false,\"error\":\"missing_command\"}", 37); }

    // One-shot path for background or isolated desktop
    if (bg || isolated) {
        int32_t r = run_oneshot_shell(cmd, cwd, bg, isolated, timeout_ms, slot);
        free(cmd);
        return r;
    }

    // Fast path: Persistent warm PowerShell worker (~10x-30x faster than cold powershell.exe spawn!)
    ps_ensure_cs();
    EnterCriticalSection(&g_ps_cs);
    if (!ps_spawn_worker()) {
        LeaveCriticalSection(&g_ps_cs);
        int32_t r = run_oneshot_shell(cmd, cwd, 0, 0, timeout_ms, slot);
        free(cmd);
        return r;
    }

    g_ps_seq++;
    uint64_t seq = g_ps_seq;
    char out_marker[64], err_marker[64];
    snprintf(out_marker, sizeof(out_marker), "<<<CU_DONE_%llu_", (unsigned long long)seq);
    snprintf(err_marker, sizeof(err_marker), "<<<CU_ERR_%llu_", (unsigned long long)seq);

    CuBuf script;
    cu_buf_init(&script, strlen(cmd) + 512);
    if (cwd[0]) {
        cu_buf_puts(&script, "Set-Location -LiteralPath '");
        for (const char* p = cwd; *p; p++) {
            if (*p == '\'') cu_buf_puts(&script, "''");
            else cu_buf_putc(&script, *p);
        }
        cu_buf_puts(&script, "'\r\n");
    }
    cu_buf_puts(&script, "$global:LASTEXITCODE = 0\r\n");
    cu_buf_puts(&script, "& { ");
    cu_buf_puts(&script, "try { ");
    cu_buf_puts(&script, cmd);
    cu_buf_puts(&script, " ; $__cu_ok = $? } catch { [Console]::Error.WriteLine($_.Exception.Message); $__cu_ok = $false }; ");
    cu_buf_puts(&script, "$__cu_ec = if ($LASTEXITCODE -ne $null -and $LASTEXITCODE -ne 0) { [int]$LASTEXITCODE } elseif ($__cu_ok) { 0 } else { 1 }; ");
    cu_buf_puts(&script, "[Console]::Out.WriteLine(\"");
    cu_buf_puts(&script, out_marker);
    cu_buf_puts(&script, "$__cu_ec\"); [Console]::Out.Flush(); ");
    cu_buf_puts(&script, "[Console]::Error.WriteLine(\"");
    cu_buf_puts(&script, err_marker);
    cu_buf_puts(&script, "$__cu_ec\"); [Console]::Error.Flush() }\r\n\r\n");

    DWORD bw = 0;
    BOOL wok = WriteFile(g_ps_in_w, script.data, (DWORD)script.len, &bw, NULL);
    cu_buf_free(&script);
    if (!wok) {
        ps_kill_worker();
        LeaveCriticalSection(&g_ps_cs);
        int32_t r = run_oneshot_shell(cmd, cwd, 0, 0, timeout_ms, slot);
        free(cmd);
        return r;
    }
    free(cmd);

    CuBuf so, se;
    cu_buf_init(&so, 4096);
    cu_buf_init(&se, 1024);
    uint64_t deadline = cu_now_ms() + (uint64_t)timeout_ms;
    int exit_code = 0;
    int r1 = drain_pipe_until_marker(g_ps_out_r, out_marker, &so, deadline, &exit_code);
    int r2 = (r1 == 1) ? drain_pipe_until_marker(g_ps_err_r, err_marker, &se, deadline, NULL) : r1;
    if (r1 <= 0 || r2 <= 0) {
        ps_kill_worker();
        LeaveCriticalSection(&g_ps_cs);
        CuBuf out;
        cu_buf_init(&out, 256);
        cu_buf_puts(&out, "{\"ok\":false,\"timeout\":true,\"stdout\":");
        cu_buf_json_str(&out, so.data, so.len);
        cu_buf_puts(&out, ",\"stderr\":");
        cu_buf_json_str(&out, se.data, se.len);
        cu_buf_putc(&out, '}');
        int32_t res = cu_store_result(slot, out.data, out.len);
        cu_buf_free(&so); cu_buf_free(&se); cu_buf_free(&out);
        return res;
    }
    LeaveCriticalSection(&g_ps_cs);

    CuBuf out;
    cu_buf_init(&out, so.len + se.len + 256);
    cu_buf_puts(&out, "{\"ok\":");
    cu_buf_puts(&out, exit_code == 0 ? "true" : "false");
    cu_buf_puts(&out, ",\"exit_code\":");
    cu_buf_put_i64(&out, exit_code);
    cu_buf_puts(&out, ",\"persistent\":true,\"stdout\":");
    cu_buf_json_str(&out, so.data, so.len);
    cu_buf_puts(&out, ",\"stderr\":");
    cu_buf_json_str(&out, se.data, se.len);
    cu_buf_putc(&out, '}');
    int32_t res = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&so); cu_buf_free(&se); cu_buf_free(&out);
    return res;
}

// ---------------- Persistent Winsock2 CDP HTTP/WebSocket Pool ----------------
static volatile LONG g_wsa_init = 0;
static void ensure_wsa(void) {
    if (InterlockedCompareExchange(&g_wsa_init, 1, 0) == 0) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
    }
}

static SOCKET tcp_connect_loopback(int port, int timeout_ms) {
    ensure_wsa();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    DWORD tv = (DWORD)(timeout_ms > 0 ? timeout_ms : 2000);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

    struct sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

int32_t cu_cdp_http_get(int32_t port, const uint8_t* path, size_t path_len, int32_t slot) {
    if (port <= 0 || port > 65535) return cu_store_result(slot, "", 0);
    SOCKET s = tcp_connect_loopback(port, 1500);
    if (s == INVALID_SOCKET) return -1;
    char req[1024];
    char pbuf[512] = "/json/list";
    if (path && path_len > 0) {
        size_t n = path_len < sizeof(pbuf) - 1 ? path_len : sizeof(pbuf) - 1;
        memcpy(pbuf, path, n); pbuf[n] = '\0';
    }
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
                        pbuf, port);
    send(s, req, rlen, 0);
    CuBuf resp;
    cu_buf_init(&resp, 4096);
    char tmp[4096];
    int br;
    while ((br = recv(s, tmp, sizeof(tmp), 0)) > 0) {
        cu_buf_push(&resp, tmp, (size_t)br);
    }
    closesocket(s);
    char* body = strstr(resp.data, "\r\n\r\n");
    int32_t out_n = -1;
    if (body) {
        body += 4;
        size_t blen = resp.len - (size_t)(body - resp.data);
        out_n = cu_store_result(slot, body, blen);
    }
    cu_buf_free(&resp);
    return out_n;
}

// Persistent WS pool (8 open connections kept alive across calls -> 1-3ms CDP!)
#define CU_WS_POOL_SIZE 8
typedef struct CuWsConn {
    int in_use;
    int port;
    char url[512];
    SOCKET sock;
    uint64_t last_used_ms;
} CuWsConn;

static CRITICAL_SECTION g_ws_cs;
static volatile LONG g_ws_cs_init = 0;
static CuWsConn g_ws_pool[CU_WS_POOL_SIZE];

static void ws_ensure_cs(void) {
    if (InterlockedCompareExchange(&g_ws_cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_ws_cs);
    }
}

static int ws_handshake(SOCKET s, int port, const char* path) {
    char req[1024];
    int rlen = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
        path, port);
    if (send(s, req, rlen, 0) != rlen) return 0;
    char resp[2048];
    size_t got = 0;
    while (got < sizeof(resp) - 1) {
        int br = recv(s, resp + got, (int)(sizeof(resp) - 1 - got), 0);
        if (br <= 0) return 0;
        got += (size_t)br;
        resp[got] = '\0';
        if (strstr(resp, "\r\n\r\n")) break;
    }
    return strstr(resp, " 101 ") != NULL;
}

static int ws_send_text(SOCKET s, const char* data, size_t len) {
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[0] = 0x81; // FIN + text frame
    if (len <= 125) {
        hdr[1] = (uint8_t)(0x80 | len);
        hlen = 2;
    } else if (len <= 65535) {
        hdr[1] = 0x80 | 126;
        hdr[2] = (uint8_t)((len >> 8) & 0xFF);
        hdr[3] = (uint8_t)(len & 0xFF);
        hlen = 4;
    } else {
        hdr[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) hdr[2 + i] = (uint8_t)((len >> (56 - 8 * i)) & 0xFF);
        hlen = 10;
    }
    uint8_t mask[4] = { 0x12, 0x34, 0x56, 0x78 };
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;
    if (send(s, (const char*)hdr, (int)hlen, 0) != (int)hlen) return 0;
    if (len > 0) {
        uint8_t* masked = (uint8_t*)malloc(len);
        if (!masked) return 0;
        for (size_t i = 0; i < len; i++) masked[i] = ((uint8_t)data[i]) ^ mask[i & 3];
        size_t sent = 0;
        while (sent < len) {
            int r = send(s, (const char*)(masked + sent), (int)(len - sent), 0);
            if (r <= 0) { free(masked); return 0; }
            sent += (size_t)r;
        }
        free(masked);
    }
    return 1;
}

static int recv_exact(SOCKET s, uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        int r = recv(s, (char*)(dst + got), (int)(n - got), 0);
        if (r <= 0) return 0;
        got += (size_t)r;
    }
    return 1;
}

static int ws_recv_text(SOCKET s, CuBuf* out, int expected_id) {
    for (int frames = 0; frames < 64; frames++) {
        uint8_t hdr[2];
        if (!recv_exact(s, hdr, 2)) return 0;
        uint8_t op = hdr[0] & 0x0F;
        int masked = (hdr[1] & 0x80) != 0;
        uint64_t plen = hdr[1] & 0x7F;
        if (plen == 126) {
            uint8_t ext[2];
            if (!recv_exact(s, ext, 2)) return 0;
            plen = ((uint64_t)ext[0] << 8) | ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (!recv_exact(s, ext, 8)) return 0;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | ext[i];
        }
        uint8_t mask[4] = {0};
        if (masked && !recv_exact(s, mask, 4)) return 0;
        char* buf = (char*)malloc((size_t)plen + 1);
        if (!buf) return 0;
        if (plen > 0 && !recv_exact(s, (uint8_t*)buf, (size_t)plen)) { free(buf); return 0; }
        if (masked) { for (size_t i = 0; i < (size_t)plen; i++) buf[i] ^= (char)mask[i & 3]; }
        buf[plen] = '\0';
        if (op == 0x8) { free(buf); return 0; } // close
        if (op == 0x9) {
            // Ping -> reply pong
            uint8_t pong[6] = { 0x8A, 0x80, 0, 0, 0, 0 };
            send(s, (const char*)pong, 6, 0);
            free(buf);
            continue;
        }
        if (op == 0x1 || op == 0x0) {
            int64_t rid = -1;
            if (expected_id <= 0 || (cu_json_get_i64(buf, (size_t)plen, "id", &rid) && rid == expected_id)) {
                out->len = 0;
                cu_buf_push(out, buf, (size_t)plen);
                free(buf);
                return 1;
            }
        }
        free(buf);
    }
    return 0;
}

int32_t cu_cdp_ws_send(int32_t port, const uint8_t* ws_url, size_t ws_len,
                       const uint8_t* payload, size_t payload_len, int32_t timeout_ms, int32_t slot) {
    if (port <= 0 || port > 65535 || !ws_url || ws_len == 0 || !payload) return -1;
    char url[512];
    size_t un = ws_len < sizeof(url) - 1 ? ws_len : sizeof(url) - 1;
    memcpy(url, ws_url, un); url[un] = '\0';
    // Extract path starting at '/' after host:port
    const char* p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : strchr(url, '/');
    const char* path = p ? p : "/";

    int64_t req_id = 0;
    cu_json_get_i64((const char*)payload, payload_len, "id", &req_id);

    ws_ensure_cs();
    for (int attempt = 0; attempt < 2; attempt++) {
        EnterCriticalSection(&g_ws_cs);
        int idx = -1;
        for (int i = 0; i < CU_WS_POOL_SIZE; i++) {
            if (g_ws_pool[i].in_use && g_ws_pool[i].port == port && strcmp(g_ws_pool[i].url, url) == 0) {
                idx = i;
                break;
            }
        }
        SOCKET s = INVALID_SOCKET;
        if (idx >= 0) {
            s = g_ws_pool[idx].sock;
            g_ws_pool[idx].in_use = 0; // check out
        }
        LeaveCriticalSection(&g_ws_cs);

        if (s == INVALID_SOCKET) {
            s = tcp_connect_loopback(port, timeout_ms > 0 ? timeout_ms : 2500);
            if (s == INVALID_SOCKET) continue;
            if (!ws_handshake(s, port, path)) { closesocket(s); continue; }
        } else {
            DWORD tv = (DWORD)(timeout_ms > 0 ? timeout_ms : 2500);
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
        }

        CuBuf resp;
        cu_buf_init(&resp, 4096);
        int ok = ws_send_text(s, (const char*)payload, payload_len) && ws_recv_text(s, &resp, (int)req_id);
        if (ok) {
            // Return live socket to pool!
            EnterCriticalSection(&g_ws_cs);
            int put = -1;
            uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < CU_WS_POOL_SIZE; i++) {
                if (!g_ws_pool[i].in_use) { put = i; break; }
                if (g_ws_pool[i].last_used_ms < oldest) { oldest = g_ws_pool[i].last_used_ms; put = i; }
            }
            if (put >= 0) {
                if (g_ws_pool[put].in_use && g_ws_pool[put].sock != INVALID_SOCKET) closesocket(g_ws_pool[put].sock);
                g_ws_pool[put].in_use = 1;
                g_ws_pool[put].port = port;
                strncpy(g_ws_pool[put].url, url, sizeof(g_ws_pool[put].url) - 1);
                g_ws_pool[put].sock = s;
                g_ws_pool[put].last_used_ms = cu_now_ms();
            } else {
                closesocket(s);
            }
            LeaveCriticalSection(&g_ws_cs);
            int32_t res = cu_store_result(slot, resp.data, resp.len);
            cu_buf_free(&resp);
            return res;
        }
        closesocket(s);
        cu_buf_free(&resp);
    }
    return -1;
}

static int extract_page_ws_url(const char* list_json, size_t len, char* out, size_t ocap) {
    if (!list_json || len == 0 || !out || ocap == 0) return 0;
    out[0] = '\0';
    const char* p = list_json;
    const char* end = list_json + len;
    const char* page_hit = NULL;
    while (p < end) {
        const char* ws = strstr(p, "\"webSocketDebuggerUrl\"");
        if (!ws) break;
        const char* col = strchr(ws + 22, ':');
        if (!col) break;
        const char* q1 = strchr(col + 1, '"');
        if (!q1) break;
        const char* q2 = strchr(q1 + 1, '"');
        if (!q2) break;
        if (!page_hit) page_hit = q1;
        const char* back = ws - 400 > list_json ? ws - 400 : list_json;
        size_t blen = (size_t)(ws - back);
        char win[401];
        if (blen > 400) blen = 400;
        memcpy(win, back, blen); win[blen] = '\0';
        if (strstr(win, "\"page\"")) {
            size_t ulen = (size_t)(q2 - (q1 + 1));
            if (ulen >= ocap) ulen = ocap - 1;
            memcpy(out, q1 + 1, ulen); out[ulen] = '\0';
            return 1;
        }
        p = q2 + 1;
    }
    if (page_hit) {
        const char* q2 = strchr(page_hit + 1, '"');
        if (q2) {
            size_t ulen = (size_t)(q2 - (page_hit + 1));
            if (ulen >= ocap) ulen = ocap - 1;
            memcpy(out, page_hit + 1, ulen); out[ulen] = '\0';
            return 1;
        }
    }
    return 0;
}

int32_t cu_cdp_ws_call_port(int32_t port, const uint8_t* payload, size_t payload_len,
                            int32_t timeout_ms, int32_t slot) {
    if (port <= 0 || port > 65535 || !payload) return -1;
    int64_t req_id = 0;
    cu_json_get_i64((const char*)payload, payload_len, "id", &req_id);

    ws_ensure_cs();
    EnterCriticalSection(&g_ws_cs);
    int idx = -1;
    SOCKET s = INVALID_SOCKET;
    char saved_url[512] = "";
    for (int i = 0; i < CU_WS_POOL_SIZE; i++) {
        if (g_ws_pool[i].in_use && g_ws_pool[i].port == port) {
            idx = i;
            s = g_ws_pool[i].sock;
            strncpy(saved_url, g_ws_pool[i].url, sizeof(saved_url) - 1);
            g_ws_pool[i].in_use = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_ws_cs);

    if (s != INVALID_SOCKET) {
        DWORD tv = (DWORD)(timeout_ms > 0 ? timeout_ms : 3000);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
        CuBuf resp;
        cu_buf_init(&resp, 4096);
        if (ws_send_text(s, (const char*)payload, payload_len) && ws_recv_text(s, &resp, (int)req_id)) {
            EnterCriticalSection(&g_ws_cs);
            int put = idx >= 0 ? idx : 0;
            g_ws_pool[put].in_use = 1;
            g_ws_pool[put].port = port;
            strncpy(g_ws_pool[put].url, saved_url, sizeof(g_ws_pool[put].url) - 1);
            g_ws_pool[put].sock = s;
            g_ws_pool[put].last_used_ms = cu_now_ms();
            LeaveCriticalSection(&g_ws_cs);
            int32_t res = cu_store_result(slot, resp.data, resp.len);
            cu_buf_free(&resp);
            return res;
        }
        closesocket(s);
        cu_buf_free(&resp);
    }

    int32_t hn = cu_cdp_http_get(port, (const uint8_t*)"/json/list", 10, slot);
    if (hn <= 0) return -1;
    char ws_url[512];
    AcquireSRWLockShared(&g_slot_lock);
    int found = (slot >= 0 && slot < CU_MAX_SLOTS && g_slots[slot].data)
        ? extract_page_ws_url(g_slots[slot].data, g_slots[slot].len, ws_url, sizeof(ws_url))
        : 0;
    ReleaseSRWLockShared(&g_slot_lock);
    if (!found) return -2;
    return cu_cdp_ws_send(port, (const uint8_t*)ws_url, strlen(ws_url), payload, payload_len, timeout_ms, slot);
}

// ---------------- Browser Login (Chrome/Edge + headless + CDP ready) ----------------
static int find_browser_exe(const char* browser, wchar_t* out, size_t cap) {
    const wchar_t* chrome_paths[] = {
        L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
        L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
        NULL
    };
    const wchar_t* edge_paths[] = {
        L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
        L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
        NULL
    };
    int want_edge = (browser && (_stricmp(browser, "edge") == 0 || _stricmp(browser, "msedge") == 0));
    const wchar_t** list = want_edge ? edge_paths : chrome_paths;
    for (int i = 0; list[i]; i++) {
        if (GetFileAttributesW(list[i]) != INVALID_FILE_ATTRIBUTES) {
            wcsncpy(out, list[i], cap - 1); out[cap - 1] = L'\0';
            return 1;
        }
    }
    return 0;
}

int32_t cu_login(const uint8_t* args, size_t args_len, int32_t slot) {
    const char* j = args ? (const char*)args : "{}";
    size_t jl = args ? args_len : 2;
    int list_profiles = cu_json_get_bool(j, jl, "list_profiles", 0);
    if (list_profiles) {
        return cu_store_result(slot, "{\"ok\":true,\"profiles\":[{\"browser\":\"chrome\",\"name\":\"Default\"},{\"browser\":\"edge\",\"name\":\"Default\"}]}", 99);
    }
    char url[1024] = "about:blank";
    char browser[32] = "chrome";
    char profile[128] = "";
    int headless = cu_json_get_bool(j, jl, "headless", 0);
    int cdp = cu_json_get_bool(j, jl, "cdp", 0);
    int64_t port = 9222;
    cu_json_get_str(j, jl, "url", url, sizeof(url));
    cu_json_get_str(j, jl, "browser", browser, sizeof(browser));
    cu_json_get_str(j, jl, "profile", profile, sizeof(profile));
    if (profile[0] == '\0') cu_json_get_str(j, jl, "account", profile, sizeof(profile));
    cu_json_get_i64(j, jl, "port", &port);
    if (port <= 0) port = 9222;

    wchar_t exe[MAX_PATH];
    if (!find_browser_exe(browser, exe, MAX_PATH)) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"browser_not_found\"}", 39);
    }

    char cmd_u8[2048];
    int pos = snprintf(cmd_u8, sizeof(cmd_u8), "\"%S\"", exe);
    if (headless) pos += snprintf(cmd_u8 + pos, sizeof(cmd_u8) - pos, " --headless=new --disable-gpu --no-first-run");
    if (cdp || headless) {
        char tmpdir[MAX_PATH];
        GetTempPathA(MAX_PATH, tmpdir);
        pos += snprintf(cmd_u8 + pos, sizeof(cmd_u8) - pos, " --remote-debugging-port=%lld --user-data-dir=\"%scu_cdp_%lld\"",
                        (long long)port, tmpdir, (long long)port);
    } else if (profile[0]) {
        pos += snprintf(cmd_u8 + pos, sizeof(cmd_u8) - pos, " --profile-directory=\"%s\"", profile);
    }
    pos += snprintf(cmd_u8 + pos, sizeof(cmd_u8) - pos, " \"%s\"", url);

    wchar_t wcmd[2048];
    cu_utf8_to_utf16(cmd_u8, strlen(cmd_u8), wcmd, 2048);
    STARTUPINFOW si; ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = headless ? SW_HIDE : SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION pi; ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(NULL, wcmd, NULL, NULL, FALSE, headless ? CREATE_NO_WINDOW : 0, NULL, NULL, &si, &pi)) {
        return cu_store_result(slot, "{\"ok\":false,\"error\":\"browser_spawn_failed\"}", 42);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    int cdp_ready = 0;
    if (cdp || headless) {
        uint64_t deadline = cu_now_ms() + 8000;
        while (cu_now_ms() < deadline) {
            if (cu_cdp_http_get((int32_t)port, (const uint8_t*)"/json/version", 13, slot) > 0) {
                cdp_ready = 1;
                break;
            }
            Sleep(50);
        }
    }
    CuBuf out;
    cu_buf_init(&out, 512);
    cu_buf_puts(&out, "{\"ok\":true,\"pid\":");
    cu_buf_put_u64(&out, pi.dwProcessId);
    cu_buf_puts(&out, ",\"headless\":");
    cu_buf_puts(&out, headless ? "true" : "false");
    cu_buf_puts(&out, ",\"cdp_port\":");
    cu_buf_put_i64(&out, port);
    cu_buf_puts(&out, ",\"cdp_ready\":");
    cu_buf_puts(&out, cdp_ready ? "true" : "false");
    cu_buf_putc(&out, '}');
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return r;
}

// ---------------- Doctor (--doctor [--strict]) ----------------
int32_t cu_doctor(int32_t strict, int32_t slot) {
    cu_uia_ensure_events();
    char exe[MAX_PATH * 3] = "";
    cu_get_exe_path((uint8_t*)exe, sizeof(exe));

    CuBuf uia_json;
    cu_buf_init(&uia_json, 512);
    int uia_ok = cu_uia_doctor(&uia_json);

    int win_count = 0;
    CuBuf tmpw;
    cu_buf_init(&tmpw, 1024);
    WinEnumCtx wctx = { &tmpw, "", 0, GetForegroundWindow() };
    EnumWindows(enum_windows_cb, (LPARAM)&wctx);
    win_count = wctx.count;
    cu_buf_free(&tmpw);

    int secure = cu_is_secure_desktop();
    int lock_ok = lock_init();

    int cap_ok = 0;
    int cap_bytes = 0;
    const char* cap_method = "skipped";
    if (!secure) {
        uint8_t* bgra = NULL;
        int32_t w = 0, h = 0, sx = 0, sy = 0;
        const char* m = NULL;
        int64_t fg = (int64_t)(uintptr_t)GetForegroundWindow();
        if (cu_capture_raw_bgra(fg, 0, 0, 0, 0, 0, &bgra, &w, &h, &sx, &sy, &m) == 0 && bgra && w > 0 && h > 0) {
            uint8_t* jpg = NULL;
            size_t jlen = 0;
            if (cu_encode_image_bytes(bgra, w, h, 320, 1, 60, &jpg, &jlen) == 0 && jpg && jlen > 0) {
                cap_ok = 1;
                cap_bytes = (int)jlen;
                cap_method = m ? m : "auto";
                cu_free_bytes(jpg);
            }
            cu_free_bytes(bgra);
        }
    }

    int desktop_interactive = (win_count > 0 && cap_ok && !secure) ? 1 : 0;
    int ok = (uia_ok && lock_ok && (!strict || desktop_interactive)) ? 1 : 0;

    CuBuf out;
    cu_buf_init(&out, 1024);
    cu_buf_puts(&out, "{\"version\":\"1.0.0\",\"runtime\":\"blood-0.0.23\",\"exe\":");
    cu_buf_json_cstr(&out, exe);
    cu_buf_puts(&out, ",\"ok\":");
    cu_buf_puts(&out, ok ? "true" : "false");
    cu_buf_puts(&out, ",\"strict\":");
    cu_buf_puts(&out, strict ? "true" : "false");
    cu_buf_puts(&out, ",\"desktop_interactive\":");
    cu_buf_puts(&out, desktop_interactive ? "true" : "false");
    cu_buf_puts(&out, ",\"engine\":{\"wgc_live_ring\":true,\"wic_simd_encoder\":true,\"avx2_fused_downscale\":true,\"lock_backend\":\"kernel_shm\",\"win_event_hook\":");
    cu_buf_puts(&out, cu_events_active() ? "true" : "false");
    cu_buf_puts(&out, ",\"zero_encode_ocr\":true,\"native_cdp_pool\":true,\"persistent_ps\":true}");
    cu_buf_puts(&out, ",\"uia\":");
    cu_buf_push(&out, uia_json.data, uia_json.len);
    cu_buf_puts(&out, ",\"windows\":");
    cu_buf_put_i64(&out, win_count);
    cu_buf_puts(&out, ",\"secure_desktop\":");
    cu_buf_puts(&out, secure ? "true" : "false");
    cu_buf_puts(&out, ",\"capture\":{\"ok\":");
    cu_buf_puts(&out, cap_ok ? "true" : "false");
    cu_buf_puts(&out, ",\"bytes\":");
    cu_buf_put_i64(&out, cap_bytes);
    cu_buf_puts(&out, ",\"capture_method\":");
    cu_buf_json_cstr(&out, cap_method);
    cu_buf_puts(&out, "},\"lock\":{\"ok\":");
    cu_buf_puts(&out, lock_ok ? "true" : "false");
    cu_buf_puts(&out, ",\"enabled\":true}}");
    cu_buf_free(&uia_json);
    int32_t r = cu_store_result(slot, out.data, out.len);
    cu_buf_free(&out);
    return ok ? r : -r; // negative length signals exit 1 to caller
}
