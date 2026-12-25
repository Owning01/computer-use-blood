# computer-use-blood

Ultra-fast, single-binary Windows desktop automation **MCP server** written in **[Blood](https://github.com/anomalyco/blood) (`v0.0.23`)** with a zero-dependency C/C++ AVX2/Win32/COM/WinRT native engine.

- **Single binary:** `0.36 MB` (`377,856 bytes`) — **14.4× smaller** than the Rust baseline (`5.19 MB`).
- **Zero runtime deps:** no Node.js, no Python, no Tokio, no C++/WinRT header bloat.
- **12 compact tools** (+ backward-compatible `computer_*` aliases) with concurrent 8-thread Win32 worker pool dispatch.
- **Headless-first:** persistent Chrome DevTools Protocol (CDP) WebSocket pool (`0.7–2.7 ms` per call), persistent PowerShell worker (`~30 ms` warm), and `CreateDesktopW` isolated hidden desktop.

## Benchmarks (Windows 11 x64, 2560×1440)

Measured head-to-head against `computer-use2-rs` (`v0.17.0`, Rust + `x86-64-v3` + thin LTO):

| Metric | Rust `v0.17.0` | **Blood `v1.0.0`** | Speedup / Delta |
|---|---:|---:|---|
| **Binary size** | `5.19 MB` | **`0.36 MB`** | **14.4× smaller** |
| `tools/list` latency / size | `0.60 ms` (`5,995 B`) | **`0.30 ms` (`5,169 B`)** | **2.0× faster**, -826 B |
| `obs` UIA 0-RPC (p50, Chrome) | `155.50 ms` | **`86.00 ms`** | **1.8× faster** |
| `obs { diff: true }` (unchanged) | `0.31 ms` | **`0.10 ms`** | **3.1× faster** |
| `obs { img: true, w: 1280 }` | `154.06 ms` | **`122.69 ms`** | **1.26× faster** |
| `lock` acquire + release (Kernel SHM) | `0.48 ms` | **`0.26 ms`** | **1.85× faster** |
| `computer_ocr` (WinRT zero-copy) | `130.56 ms` | **`79.25 ms`** | **1.65× faster** |
| `parallel4ToolsMs` (`obs+shot+win+sh`) | `304.89 ms` | **`139.82 ms`** | **2.18× faster** |
| **Headless CDP `obs`** | `~21 ms` | **`0.70 ms`** | **~30× faster** |
| **Headless CDP `type` / `click` / `eval`** | `~15–28 ms` | **`1.43` / `2.72` / `1.30 ms`** | **~10–15× faster** |
| **Headless CDP `shot`** | `~55.66 ms` | **`37.68 ms`** | **1.48× faster** |
| **`sh` PowerShell (warm persistent)** | `~350 ms` (cold) | **`30.49 ms`** | **~11× faster** |
| `shotAuto1280` (p50) | `20.63 ms` (`wgc`) | `34.66 ms` (`print_window`) | Rust (WGC Live Ring pending) |

## Architecture

```text
src/
├── main.blood       # CLI (--version, --help, --doctor [--strict]), MCP JSON-RPC 2.0,
│                    # lazy prewarm after initialize, @export worker entrypoint, LockGuard
├── ffi.blood        # extern service CuNative + safe slot-pull UTF-8 helpers
├── schema.blood     # Pre-baked compact tools/list JSON (12 tools) + alias resolver
├── security.blood   # Password manager blocklist + lock planner
├── cdp.blood        # Headless Chrome/Edge CDP over persistent Winsock2 WS pool
└── cu_tests.blood   # Unit tests (aliases, security, CDP arg parsing)

native/
├── cu_common.h      # Shared ABI, growable CuBuf, JSON helpers, base64, UTF-8/UTF-16
├── cu_shim.c        # Blood Ffi C anchor
├── cu_sys.c         # 8-thread Win32 pool, Kernel Mutex + 64KB SHM lock, windows/input,
│                    # persistent PowerShell worker, CreateDesktopW, Winsock2 CDP WS pool
├── cu_capture.cpp   # Zero-copy DIBSection PrintWindow/GDI, AVX2 alpha fill, SSSE3
│                    # bgra_to_bgr + bilinear downscale, WIC 24bppBGR JPEG 4:2:0 / PNG,
│                    # AVX2 64×64 tile-diff, Set-of-Mark overlay
├── cu_uia.cpp       # SetWinEventHook 0%-CPU sentinel, UIA 0-RPC FindAllBuildCache,
│                    # O(1) LIVE_HANDLES cache, background patterns + PostMessageW
└── cu_ocr.cpp       # Cached MTA WinRT OcrEngine (pure COM ABI, zero-copy LockBuffer,
                     # auto-downscale >1280px, structured line bounding boxes)
```

## 12 MCP Tools

| Tool | Alias | Purpose |
|---|---|---|
| `obs` | `computer_observe` | UIA 0-RPC tree (`table`/`nano`/`json`), `diff`, `img`, `som`, auto-OCR, or headless `cdp` |
| `act` | `computer_act` | Click/type/set_value/toggle/expand/select by ID, coords, fuzzy EN/ES name, `bg:true`, or `cdp` |
| `shot` | `computer_screenshot` | Capture screen/window/crop/CDP tab (JPEG 4:2:0 / PNG, AVX2 tile-`diff`, `som`) |
| `key` | `computer_hotkey` | Send keyboard shortcuts (e.g. `ctrl+shift+s`) |
| `win` | `computer_window_action` | `list`, `focus`, `minimize`, `maximize`, `restore`, `close`, `move`, `resize`, `show_noactivate`, `snap_left`, `snap_right` |
| `form` | `computer_fill_form` | Multi-field form fill hook |
| `up` | `computer_upload_file` | Native `#32770` Open/Save dialog automation |
| `login` | `computer_login` | Launch Chrome/Edge profile or `--headless=new` with CDP readiness wait |
| `unblock` | `computer_pass_barrier` | Detect secure desktop / barrier handoff |
| `sh` | `computer_shell` | Run PowerShell via persistent worker, `bg:true`, or `isolated_desktop:true` (`CreateDesktopW`) |
| `wait` | `computer_wait` | Wait for `time`, `stable` (event-driven), or `download` |
| `lock` | `computer_lock` | Multi-agent Kernel Named Mutex + 64 KB Shared Memory lock (`status`/`acquire`/`release`/`extend`/`force_unlock`) |

## Build from Source (Windows 10/11 x86-64-v3)

Requirements:
- [Blood](https://github.com/anomalyco/blood) `0.0.23+` (in `PATH` or `%LOCALAPPDATA%\Programs\Blood\bin`)
- LLVM Clang / Clang++ 16+ (`BLOOD_CC` or `C:\Program Files\LLVM\bin`)
- Visual Studio Build Tools with C++ desktop workload & Windows 10/11 SDK

```powershell
powershell -ExecutionPolicy Bypass -File scripts\deploy.ps1
```

Self-check:

```powershell
.\bin\computer-use-blood.exe --doctor --strict
```

## MCP Client Configuration

```json
{
  "mcpServers": {
    "computer-use": {
      "command": "C:\\path\\to\\computer-use-blood.exe",
      "args": []
    }
  }
}
```

## Security

- Password managers (`1password`, `bitwarden`, `dashlane`, `lastpass`, `nordpass`, `proton pass`, `keepass`) are blocked by default.
- Password `Edit` fields are redacted as `[redacted]`.
- CDP connections are restricted to loopback (`127.0.0.1`).

## License

[MIT](LICENSE)
