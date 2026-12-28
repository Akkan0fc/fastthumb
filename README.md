# fastthumb

An ultra-low-RAM, cross-platform thumbnail daemon and container/RAM optimizer for **mpv** (`uosc` / `thumbfast`-protocol compatible).

Built after diagnosing why playing an 11h 43m 1080p60 AV1 MP4 consumed **948 MiB PSS** (`1.17 GiB` RSS) in `mpv` and **~850 MiB** in VLC. See [RESEARCH.md](RESEARCH.md) for the full forensic breakdown.

## Highlights

- **~58x less RAM than upstream `thumbfast`:** **5.56 MiB PSS** active (MP4) / **5.39 MiB PSS** active (MKV) vs **322.1 MiB PSS** — and **0 MiB idle** (auto-exits after inactivity).
- **1 thread, zero shell wrappers:** no child `mpv`, no `bash`, no `tail -f`, no `socat`.
- **Sparse on-disk indexing:** reads MP4/MOV/M4V (`stss` + checkpointed `stts` & `stsc` + on-demand `stsz`/`stco`/`co64`) and MKV/WebM (`Info`/`Tracks`/`SeekHead`/`Cues`) via `pread`/`OVERLAPPED` — O(log N) seeks even on long VFR MP4s without loading millions of sample entries into RAM.
- **Direct `libdav1d` AV1 decoding:** uses runtime `dlopen`/`LoadLibrary` targeting API major 7 by default (zero `-devel` headers needed, logs a warning if missing or mismatched and falls back to `ffmpeg -threads 1`), **or** pass `-DFASTTHUMB_SYSTEM_DAV1D=ON` / `make SYSTEM_DAV1D=1` to link against system `<dav1d/dav1d.h>` headers for ABI safety across future `libdav1d` major versions (e.g. v8+).
- **All formats & codecs covered:**
  - MP4/MOV/M4V: `av01` (direct `libdav1d`), `avc1`/`avc3` (H.264), `hvc1`/`hev1` (HEVC), `vp09`, `vp08` (sparse single-keyframe extraction piped to `ffmpeg -threads 1`).
  - MKV/WebM: `V_AV1` (direct `libdav1d`), `V_VP9`/`V_VP8` (sparse Cluster keyframe piped to `ffmpeg -threads 1`), H.264/HEVC/other (passes parsed dimensions/PAR to `ffmpeg -threads 1`).
  - AVI/TS/FLV/WMV/OGV/GIF/etc.: one-shot `ffmpeg -threads 1 -skip_loop_filter all -hwaccel none` (0 MiB idle).
- **Drop-in `uosc` compatible:** keeps the `thumbfast` script name and `thumbfast-info` / `thumb` / `clear` IPC protocol.
- **Cross-platform:**
  - **Linux:** `inotify` (0% idle CPU), `prctl(PR_SET_PDEATHSIG)`, `pread`, `dlopen("libdav1d.so.7")`.
  - **macOS:** `kqueue`/`EVFILT_VNODE` (0% idle CPU), `pread`, `dlopen("libdav1d.7.dylib")` including Homebrew paths.
  - **Windows:** `FindFirstChangeNotificationW` (0% idle CPU), `OVERLAPPED` `ReadFile`, `CreateProcessW`, `LoadLibraryA("libdav1d-7.dll" / "dav1d-7.dll" / "dav1d.dll")`.
- **Bonus `mpv_opt.lua` extension:** detects heavy MP4 `moov` atoms in ~1.7 ms, hot-swaps to MKV losslessly (`-c copy`) with `Alt+m`, auto-switches when an optimized MKV already exists, and keeps local-file demuxer caches compact across all formats.

## Benchmarks (11h 43m 1080p60 AV1 + Opus, 4.85 GiB, Linux x86_64)

| Metric | Upstream `thumbfast` | `fastthumb` | Improvement |
|---|---:|---:|---:|
| Active PSS (true RAM) | 322.1 MiB | **5.56 MiB** (MP4) / **5.39 MiB** (MKV) | **~58x less** |
| Active RSS | 365.2 MiB | **8.23 MiB** (MP4) / **8.07 MiB** (MKV) | **~44x less** |
| Active USS (private) | 309.7 MiB | **5.20 MiB** (MP4) / **4.89 MiB** (MKV) | **~60x less** |
| Idle RAM (after 15s) | 322.1 MiB (never exits) | **0 MiB** | auto-exits |
| Threads | 41 (+ `bash` + `tail`) | **1** | **41x fewer** |
| Warm scrub latency | ~50–300 ms | **8.6–17.4 ms** (2.2 ms cache hit) | — |

Lossless MP4 → MKV remux (`Alt+m` / `mpv_opt.lua`):

| Metric | Original MP4 | Remuxed MKV | Change |
|---|---:|---:|---:|
| File size | 4.850 GiB | **4.822 GiB** | **-29 MiB** |
| Remux time | — | **16.3 s** | lossless `-c copy` |
| `ffprobe` peak RSS | 372.3 MiB | **63.3 MiB** | **5.9x less** |
| `mpv` (`vo=null`) RSS | 376.9 MiB (316.7 MiB anon) | **146.8 MiB** (90.2 MiB anon) | **-226.5 MiB** |

*(Projected full `mpv` with `gpu-next` + `high-quality` + `deband` + `fastthumb` on MKV: ~400–406 MiB PSS.)*

## Requirements

- **Build:** C11 compiler (`gcc`, `clang`, or MSVC) and optionally `cmake` (>= 3.16). Zero `-devel` codec headers required.
- **Runtime:**
  - `ffmpeg` on `PATH` (used for non-AV1 codecs, fallback containers, and `mpv_opt.lua` lossless remuxing).
  - `libdav1d` runtime library (optional, strongly recommended for instant ~5.5 MiB AV1 thumbnails):
    - Fedora/Nobara: `sudo dnf install dav1d`
    - Debian/Ubuntu: `sudo apt install libdav1d7`
    - Arch: `sudo pacman -S dav1d`
    - macOS: `brew install dav1d`
    - Windows: place `libdav1d-7.dll` (or `dav1d.dll`) alongside `fastthumb.exe` or on `PATH`.

## Install

### Linux / macOS

```bash
git clone https://github.com/Akkan0fc/fastthumb.git
cd fastthumb
./scripts/build.sh
```

Or with `make`:

```bash
make && make install-mpv
```

### Windows (PowerShell)

```powershell
git clone https://github.com/Akkan0fc/fastthumb.git
cd fastthumb
.\scripts\build.ps1
```

Both scripts install:
- Binary → `<mpv_config>/fastthumb/fastthumb` (or `.exe`) (and `~/.local/bin/fastthumb` on POSIX)
- Scripts → `<mpv_config>/scripts/thumbfast.lua` and `<mpv_config>/scripts/mpv_opt.lua`
- Configs (if missing) → `<mpv_config>/script-opts/thumbfast.conf` and `mpv_opt.conf`

`thumbfast.lua` and `mpv_opt.lua` auto-discover `fastthumb` in `~~/fastthumb/`, `~/.local/bin/`, and `PATH`.

## Configuration

### `script-opts/thumbfast.conf`
| Key | Default | Purpose |
|---|---|---|
| `max_width` / `max_height` | `200` | Max thumbnail bounding box (HiDPI-aware) |
| `quit_after_inactivity` | `15` | Auto-exit idle daemon after N seconds (`0` defaults to `15`; negative keeps alive) |
| `cache_entries` | `32` | Bounded in-memory LRU cache (~90 KiB/entry; `0` disables) |
| `tone_mapping` | `auto` | Set `no` to skip HDR tone-mapping in `ffmpeg` fallback |
| `network` / `audio` | `no` | Enable on remote streams or album art |
| `fastthumb_path` | *(empty)* | Override binary path |

### `script-opts/mpv_opt.conf`
| Key | Default | Purpose |
|---|---|---|
| `remux_threshold_mib` | `8` | Notify/remux MP4/MOV/M4V when `moov` ≥ threshold |
| `mode` | `sibling` | `sibling` (`<name>.mkv` next to source), `cache` (OS cache dir with LRU), or `replace` (verify duration, replace original) |
| `max_cache_gib` | `20` | LRU disk cap when `mode=cache` |
| `auto_switch` | `yes` | Automatically switch to existing optimized `.mkv` on load |
| `relaunch_on_swap` | `yes` | Spawn a fresh `mpv` when swapping MP4 → MKV so fragmented MP4 glibc arenas (~200–360 MiB) are returned to the OS |
| `auto_remux` | `no` | Automatically remux heavy MP4s in background (default prompts for `Alt+m`) |
| `local_demuxer_max_mib` / `local_demuxer_back_mib` | `24` / `8` | Compact demuxer cache caps for local files (network untouched) |
| `hotkey` | `Alt+m` | Hotkey to trigger lossless MKV remux & hot-swap |

## CLI Usage

```text
fastthumb --info
fastthumb --probe-moov <file>
fastthumb --oneshot <file> <sec> <max_w> <max_h> <out.bgra>
fastthumb --daemon <parent_pid> <cmd_file> <out.bgra> <out.meta> <idle_sec> [cache_entries]
```

## Portability Note

Cross-platform code paths are provided for Linux, macOS, and Windows and verified via GitHub Actions matrix builds (`.github/workflows/build.yml`). Local runtime benchmarks above were captured on Linux x86_64 (Fedora/Nobara, `mpv v0.41.0`, `ffmpeg 8.1.3`, `libdav1d 1.5.5`, RTX 4060).

## License

[MIT](LICENSE)
