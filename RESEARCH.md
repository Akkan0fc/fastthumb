# Research & Forensic Analysis: Why Long 60 fps MP4s Eat ~850–1,200 MiB RAM in `mpv` and VLC

## 1. Test Subject

- **OS:** Linux (Fedora/Nobara 44, x86_64), 23.15 GiB RAM, RTX 4060 (`nvidia 620.85.02`)
- **Software:** `mpv v0.41.0`, `ffmpeg 8.1.3`, `libdav1d 1.5.5` (API `0x70000`), `uosc`, upstream `thumbfast`
- **Video:** `1920x1080`, **AV1 Main**, `yuv420p`, **60 fps**, **42,218 s (11h 43m 38s)**, **4.850 GiB** (`5,207,832,558` bytes)
  - Video stream: **2,533,054** frames (`867 kbps`)
  - Audio stream: **Opus**, 48 kHz stereo, **2,110,879** packets (`108 kbps`)
  - Data stream: `bin_data`, 27 samples
  - Total indexed frames/packets: **4,643,960**

## 2. Initial Process Memory Snapshot (`/proc/<pid>/smaps_rollup`)

| App | Procs | RSS (sum) | PSS (true share) | USS (private) | GPU VRAM |
|---|---:|---:|---:|---:|---:|
| Helium | 17 | 3,697.7 MiB | 1,861.3 MiB | 1,515.4 MiB | 136 MiB |
| Ladybird | 15 | 2,157.2 MiB | 1,430.4 MiB | 1,279.8 MiB | 50 MiB |
| `mpv` (main, PID 20526) | 1 | 831.6 MiB | **626.1 MiB** | 593.2 MiB | 223 MiB |
| `mpv` (`thumbfast` child, PID 20631) | 1 | 365.2 MiB | **322.1 MiB** | 309.7 MiB | 0 MiB |
| **`mpv` combined** | **2** | **1,196.8 MiB** | **948.2 MiB** | **902.9 MiB** | **223 MiB** |

*(VLC also measured ~850 MiB on the same video, reported separately.)*

## 3. Root Cause #1 — The MP4 `moov` Atom & `AVIndexEntry` Explosion

Parsing the top-level MP4 boxes directly revealed:

```text
ftyp  offset=0         size=32 B
moov  offset=32        size=62,516,753 B  (59.62 MiB)
  trak #1 (video, AV1) 35.46 MiB:
    stts: 1 entry [(2,533,054, 256)]       16 B
    stss: 7,849 keyframes                  31.4 KiB  <-- tiny!
    stsc: 844,353 entries                  9.66 MiB
    stsz: 2,533,054 sample sizes           9.66 MiB
    co64: 2,110,878 64-bit chunk offsets  16.10 MiB
  trak #2 (audio, Opus) 24.16 MiB:
    stts: 2 entries                         24 B
    stsc: 1 entry                           20 B
    stsz: 2,110,879 sample sizes           8.05 MiB
    co64: 2,110,879 64-bit chunk offsets  16.10 MiB  <-- 1 packet per chunk!
mdat  offset=62,516,785  size=4,906.96 MiB
```

### Why FFmpeg / `mpv` / VLC burn ~316–372 MiB just opening it

Even with zero video decoding, no audio output, no UI, and no scripts:

| Command | Peak / VmRSS | `RssAnon` | Time |
|---|---:|---:|---:|
| `ffprobe -v error -show_format <file.mp4>` | **372.3 MiB** | — | 0.40 s |
| `mpv --no-config --vo=null --ao=null --no-audio --no-sub --pause` | **376.5 MiB** | **316.4 MiB** | — |
| `mpv --no-config --vo=null --ao=null --no-sub --pause` | **376.9 MiB** | **316.7 MiB** | — |
| `mpv --no-config --vo=null --ao=null --cache=no --pause` | **391.8 MiB** | **331.3 MiB** | — |
| `mpv --no-config --vo=null --ao=null --demuxer-max-bytes=128KiB --pause` | **392.3 MiB** | **331.9 MiB** | — |

In `/proc/<pid>/smaps`, **both** main `mpv` and `thumbfast`'s child `mpv` contained byte-identical anonymous `mmap` allocations produced by `libavformat/mov.c` when indexing the tracks:
- `66,539,520 B` (**63.46 MiB** virtual, ~59–60 MiB RSS) — matches `2,533,054 × sizeof(AVIndexEntry)` (`24 B` = 57.98 MiB) plus reallocation headroom.
- `56,213,504 B` (**53.61 MiB** virtual, ~29–31 MiB RSS) — matches the 2.11M Opus audio track (`2,110,879 × 24 B` = 48.31 MiB) plus headroom, allocated even when `--no-audio` is passed.
- Main `mpv` and the clean probe additionally held a second `66,539,520 B` (~49–50 MiB RSS) `mmap` block plus glibc arenas (`64 MiB`-aligned).

Notice that **`cache=no` does NOT help** — this memory is the container's sample index, not the stream read-ahead buffer.

## 4. Root Cause #2 — `thumbfast` Doubles the Index Cost Permanently

Upstream `thumbfast` spawns a second full `mpv` process (`ipc/thumbfast20`) pointing at the exact same file, plus `bash` and `tail -f` for IPC:
- 41 threads (including 2 `dav1d-worker` threads with `hwdec=no`)
- **365.2 MiB RSS / 322.1 MiB PSS / 309.7 MiB USS**
- With `quit_after_inactivity=0` (default), it remains resident indefinitely even when you never hover the seek bar again.

## 5. Comparing Against a Lossless MKV Remux

Remuxing the MP4 with `ffmpeg -i in.mp4 -map 0:v -map 0:a -c copy out.mkv`:
- **Elapsed time:** `16.27 s`
- **File size:** `4.850 GiB → 4.822 GiB` (**−29 MiB smaller** on disk because MKV drops the 59.6 MiB per-sample `moov` table and indexes keyframes via `Cues`).
- **`ffprobe` peak RSS:** `372.3 MiB → 63.3 MiB` (**5.9x lower**, `0.184 s`)
- **`mpv --no-config --vo=null --ao=null`:** `376.9 MiB RSS (316.7 MiB anon) → 146.8 MiB RSS (90.2 MiB anon)` (**−226.5 MiB**)

Applying that `-226.5 MiB` drop to the running `mpv` (`626.1 MiB PSS` with `gpu-hq` / `vo=gpu-next` / `deband` / NVIDIA driver `/dev/nvidiactl` 71.6 MiB):
- **Projected full `mpv` + `fastthumb` on MKV:** **~400–406 MiB PSS** (down from **948.2 MiB PSS** — **~545 MiB saved**).

## 6. Startup Latency Findings (`mpv v0.41.0`)

Measured opening time (3-run averages / single-run isolated probes, `--vo=null --ao=null --frames=1` on the 11h 43m MP4):

| Configuration | Open Time | Delta |
|---|---:|---:|
| `--no-config` | 796.8 ms | baseline |
| User config + `--osc=yes` | 2,159.3 ms | +1,362.5 ms |
| User config + `--osc=no` | 2,052.2 ms | **−107.1 ms** |
| User config + `--osc=no --load-scripts=no` | 1,240.3 ms | −811.9 ms |
| + `--hwdec=no` (no GPU context on `vo=null`) | 799.0 ms | −673 ms probing |
| + `uosc` only | 1,288.9 ms | +48.6 ms |
| + `thumbfast.lua` (`fastthumb` wrapper) | 1,312.9 ms | +72.6 ms |
| + `mpv_opt.lua` | 1,250.9 ms | +10.6 ms |
| + `/etc/mpv/scripts/mpris.so` | 2,017.7 ms | **+777.4 ms** |

Key takeaways:
- `uosc`, `thumbfast.lua`, and `mpv_opt.lua` are all cheap (~10–73 ms combined impact).
- Setting `osc=no` when using `uosc` saves **~107 ms**.
- System-installed `/etc/mpv/scripts/mpris.so` added **~777 ms** on open (optional: disable with `--no-mpris` if desktop media controls aren't needed).
- `hwdec=auto-safe` probes multiple hardware APIs when no GPU context is ready; explicitly naming your native API (`nvdec`, `vaapi`, `videotoolbox`, `d3d11va`) can reduce startup probing.

## 7. Architecture of `fastthumb`

```mermaid
flowchart LR
    UOSC["uosc / any thumbfast client"] -->|"script-message-to thumbfast thumb"| LUA["thumbfast.lua (drop-in wrapper)"]
    LUA -->|"atomic .cmd write"| WATCH["fastthumb daemon (inotify / kqueue / Win32 notify)"]
    WATCH --> MP4["Sparse MP4 reader (stss + 64 KiB checkpointed stsc)"]
    WATCH --> MKV["Sparse MKV/WebM reader (SeekHead + Cues)"]
    MP4 -->|"av01"| DAV["libdav1d (1 thread, no loop filters, no grain)"]
    MKV -->|"V_AV1"| DAV
    MP4 -->|"avc/hevc/vp9/vp8"| FFM["1-packet ffmpeg -threads 1 pipe"]
    MKV -->|"V_VP9/V_VP8"| FFM
    WATCH -->|"other formats"| FFMF["one-shot ffmpeg -threads 1 fallback"]
    DAV --> SC["Adaptive 1-4 tap box YUV->BGRA scaler"]
    SC --> LRU["32-entry LRU (~2.8 MiB cap)"]
    FFM --> LRU
    FFMF --> LRU
    LRU -->|"atomic .bgra + .meta"| LUA
    LUA -->|"overlay-add"| MPV["mpv OSD overlay"]
```

### Why `fastthumb` uses ~5.5 MiB PSS even on a 4.85 GiB MP4

1. **Keyframes only:** `stss` in the 11h 43m video is only **7,849 entries (`31.4 KiB`)** vs **4,643,960** full-index entries in FFmpeg.
2. **Disk-backed `stsc` checkpoints:** One checkpoint every 2,048 `stsc` entries = **~6.6 KiB** for 844,353 entries. Locating any keyframe scans at most 2,049 entries via `pread()` (~0.05 ms from page cache), then reads 1 `co64` offset + 1 `stsz` size.
3. **Minimal `libdav1d` context:** Loaded dynamically (`dlopen`/`LoadLibrary`, zero compile-time headers needed), `n_threads = 1`, `max_frame_delay = 1`, `apply_grain = 0`, `inloop_filters = 0`.
4. **Zero-copy packet handoff:** `dav1d_data_wrap` with a `free()` callback passes the keyframe directly without an extra buffer copy.
5. **Idle auto-exit:** Shuts down cleanly after `quit_after_inactivity` seconds (default `15s`) and terminates automatically if the parent `mpv` dies.

### Note on `libdav1d` Runtime ABI

`fastthumb` checks `(dav1d_version_api() >> 16) == 7` (dav1d 1.x API) before calling into `libdav1d`. If `libdav1d` is absent or has a different major API version, it logs a diagnostic warning and automatically falls back to `ffmpeg -threads 1` with zero crashes. Rebuild with `-DFASTTHUMB_SYSTEM_DAV1D=ON` / `make SYSTEM_DAV1D=1` (requires `dav1d` headers) for header-matched ABI safety across future major versions.

## 8. Long-Session Memory Growth Investigation (4h 49m → 6h 19m)

After running `mpv` (PID `84905`) for nearly 5 hours on the 11h 43m AV1 MP4, `RssAnon` grew from ~518 MiB (28m baseline) to **724.8 MiB** (`1,061 MiB` VmRSS, `870 MiB` PSS) at `04:49:11`, then **730.9 MiB** at `05:34:33`.

### What was verified clean
- **`fastthumb`:** **5.60 MiB PSS / 7.84 MiB RSS / 4.80 MiB Private Dirty / 1 thread** when hovering; auto-exits to **0 MiB** when idle (`lua/thumbfast` used only **0.96s CPU** across 4h 49m).
- **In-place MP4 → MKV swap (`Alt+m` at `18:41`):** freed all three MP4 `AVIndexEntry` `mmap` blocks (`59.4 + 50.1 + 31.0 = 140.4 MiB`) and dropped `RssAnon` from **730.9 MiB → 495.6 MiB (−235.3 MiB)**. However, **~360 MiB remained pinned** inside `0x7fde...` glibc arenas compared to **135.6 MiB** on a fresh `mpv` opening the same MKV.

### Controlled A/B Test Matrix (`mpv 0.41.0`, `ffmpeg 8.1.3`, `libplacebo 7.360.1`, `nvidia 620.85.02`)

| Test | Δ `RssAnon` | Verdict |
|---|---:|---|
| `vo=null` H.264 MKV, `hwdec=no`, `cache=no`, `seek=no` | **+4,716 kB / 36s** | Grows even with no GPU/scripts/audio |
| `gpu-next+vk+hwdec=nvdec` H.264 MKV | **+404 kB / 36s** | **11.7× lower** than `hwdec=no` |
| `gpu-next+vk+uosc(windowed)` vs `uosc(never)` | +2,144 vs +2,212 kB / 24s | **`uosc` ruled out** |
| `gpu-next+vk` default vs `__GL_4718a5=0` | +1,972 vs +2,348 kB / 24s | **NVIDIA profiler flag ruled out** |
| `gpu-next+vk` vs `gpu-next+opengl` | +1,972 vs **+10,804 kB / 24s** | **OpenGL 5.5× worse than Vulkan** |
| `gpu-next+vk` vs `vo=gpu+vk` (AV1 MP4) | +788 vs +1,140 kB / 36s | **`libplacebo` ruled out** |
| `MALLOC_ARENA_MAX=2` (full config, pipewire, MKV/MP4) | **+15.5 / +14.7 MiB / 60s** | **Ruled out** (still jumped with 1–2 arenas) |
| IPC `demuxer-cache-state` during `+19.1 MiB` jump | `fw-bytes` 95–350 KiB flat | **Demuxer cache ruled out** |
| `ffmpeg` pure Opus decode (60s / 600s / 3,600s) | 372.8 / 374.9 / 374.1 MiB | **FFmpeg Opus decode flat** |
| `mpv --no-audio` (AV1 MP4/MKV, all 3 runs) | **+244 to +284 kB** (flat after warmup) | **Audio-enabled playback triggers bursty jumps** |
| `mpv --no-video --ao=null --load-scripts=no --no-sub` | **+332–352 kB** (flat after t=34s) | Flat when both scripts & subs disabled |
| `mpv --no-video --ao=null` with `mpris.so` only | +340 kB (flat, **+123 MiB baseline**) | Flat, though `mpris.so` adds ~123 MiB & ~777 ms |

### What we fixed vs what remains upstream
- **Applied:** `mpv_opt.lua` now defaults to `relaunch_on_swap=yes` — when switching MP4 → MKV (`Alt+m` or `auto_switch`), it spawns a fresh `mpv` at the exact timestamp/state and quits the old process, reclaiming the ~360 MiB of fragmented arenas that `loadfile replace` leaves pinned inside glibc.
- **Not applied (disproved by A/B tests):** `MALLOC_ARENA_MAX=2`, `__GL_4718a5=0`, `gpu-api=opengl`, and disabling `uosc` `progress=windowed` did not stop the bursty growth.
- **Upstream caveat:** Bursty `+0.9–19.5 MiB` `RssAnon` jumps still occur sporadically in `mpv 0.41.0` during real-time playback with audio enabled (even with `--no-config --cache=no --demuxer-seekable-cache=no`), and were not reproduced in `ffmpeg` standalone. Keeping `hwdec=nvdec` (or platform equivalent) and relaunching on MKV swap are the highest-impact local mitigations.
