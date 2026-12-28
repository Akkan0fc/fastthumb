-- mpv_opt.lua
--
-- Cross-platform container & RAM optimizer for mpv across all formats
-- (Linux, macOS, Windows):
--   1. Probes MP4/MOV/M4V `moov` size in ~1-2 ms via `fastthumb --probe-moov`.
--      Huge 60fps MP4s store millions of sample entries in `moov`, forcing
--      FFmpeg/mpv/VLC to allocate 200-400+ MiB RAM on open.
--   2. Automatically switches to an existing optimized MKV (sibling or cache) if present.
--   3. Press Alt+m (or `script-message optimize-mkv`, or set auto_remux=yes) to losslessly
--      remux the file to MKV (`-c copy`, zero re-encoding, preserves chapters/metadata/subs)
--      and seamlessly hot-swap playback at the exact same timestamp & state.
--   4. Caps local-file demuxer caches across all formats while leaving network streams untouched.

local utils = require("mp.utils")
local mpopt = require("mp.options")

local options = {
    enabled = true,
    fastthumb_path = "",
    remux_threshold_mib = 8,
    mode = "sibling",          -- sibling | cache | replace
    cache_dir = "",            -- auto per-OS if empty
    max_cache_gib = 20,
    auto_switch = true,
    auto_remux = false,
    relaunch_on_swap = true,   -- spawn a fresh mpv on MKV swap to release fragmented MP4 arenas
    local_demuxer_max_mib = 24,
    local_demuxer_back_mib = 8,
    hotkey = "Alt+m",
    notify = true,
}

mpopt.read_options(options, "mpv_opt")

local is_windows = package.config:sub(1, 1) == "\\" or (mp.get_property("platform") == "windows")
local sep = is_windows and "\\" or "/"
local exe_name = is_windows and "fastthumb.exe" or "fastthumb"

local function exists_file(p)
    if not p or p == "" then return false end
    local info = utils.file_info(p)
    return info and info.is_file and info.size > 0
end

local function resolve_fastthumb()
    if options.fastthumb_path ~= "" and exists_file(options.fastthumb_path) then
        return options.fastthumb_path
    end
    local cfg_bin = mp.command_native({ "expand-path", "~~/fastthumb/" .. exe_name })
    if exists_file(cfg_bin) then return cfg_bin end
    local home = os.getenv("HOME") or os.getenv("USERPROFILE") or ""
    if home ~= "" then
        local local_bin = home .. sep .. ".local" .. sep .. "bin" .. sep .. exe_name
        if exists_file(local_bin) then return local_bin end
    end
    return exe_name
end

local function resolve_cache_dir()
    if options.cache_dir ~= "" then return options.cache_dir end
    if is_windows then
        local base = os.getenv("LOCALAPPDATA") or os.getenv("TEMP") or "."
        return base .. "\\mpv-mkv-cache"
    end
    local plat = mp.get_property("platform") or ""
    local home = os.getenv("HOME") or ""
    if plat == "darwin" and home ~= "" then
        return home .. "/Library/Caches/mpv-mkv-cache"
    end
    local xdg = os.getenv("XDG_CACHE_HOME")
    if xdg and xdg ~= "" then return xdg .. "/mpv-mkv-cache" end
    return (home ~= "" and home or "/tmp") .. "/.cache/mpv-mkv-cache"
end

local fastthumb_bin = resolve_fastthumb()
local cache_dir = resolve_cache_dir()
local remux_in_progress = {}
local last_probed_path = nil

local function osd(msg, secs)
    if options.notify then mp.osd_message(msg, secs or 3.5) end
end

local function full_path()
    local p = mp.get_property("path")
    if not p or p == "" or p:match("^[a-zA-Z]+://") then return nil end
    if is_windows then
        if p:match("^[a-zA-Z]:[\\/]") or p:sub(1, 2) == "\\\\" then return p end
    elseif p:sub(1, 1) == "/" then
        return p
    end
    local wd = mp.get_property("working-directory") or ""
    if wd ~= "" then return utils.join_path(wd, p) end
    return p
end

local function path_hash(s)
    local h1, h2 = 2166136261, 16777619
    for i = 1, #s do
        local c = s:byte(i)
        h1 = ((h1 * 16777619) + c) % 4294967296
        h2 = ((h2 * 65599) + c + i) % 4294967296
    end
    return string.format("%08x%08x", h1, h2)
end

local function split_path(p)
    local dir, name = utils.split_path(p)
    local stem = name:match("^(.*)%.[^%.]+$") or name
    local ext = (name:match("%.([^%.]+)$") or ""):lower()
    return dir, name, stem, ext
end

local function ensure_dir(d)
    if is_windows then
        mp.command_native({ name = "subprocess", playback_only = false, args = { "cmd", "/c", "if not exist \"" .. d .. "\" mkdir \"" .. d .. "\"" } })
    else
        mp.command_native({ name = "subprocess", playback_only = false, args = { "mkdir", "-p", d } })
    end
end

local function prune_cache()
    if options.mode ~= "cache" or (options.max_cache_gib or 0) <= 0 then return end
    local files = utils.readdir(cache_dir, "files")
    if not files then return end
    local entries, total = {}, 0
    for _, fn in ipairs(files) do
        if fn:match("%.mkv$") then
            local fp = utils.join_path(cache_dir, fn)
            local fi = utils.file_info(fp)
            if fi and fi.is_file then
                total = total + fi.size
                entries[#entries + 1] = { path = fp, size = fi.size, mtime = fi.mtime or 0 }
            end
        end
    end
    local cap = options.max_cache_gib * 1024 * 1024 * 1024
    if total <= cap then return end
    table.sort(entries, function(a, b) return a.mtime < b.mtime end)
    for _, e in ipairs(entries) do
        if total <= cap then break end
        os.remove(e.path)
        total = total - e.size
    end
end

local function target_mkv_path(src)
    local dir, _, stem = split_path(src)
    if options.mode == "cache" then
        ensure_dir(cache_dir)
        local safe = stem:gsub("[^%w%._%-]", "_")
        if #safe > 64 then safe = safe:sub(1, 64) end
        return utils.join_path(cache_dir, path_hash(src) .. "-" .. safe .. ".mkv")
    end
    return utils.join_path(dir, stem .. ".mkv")
end

local function resolve_mpv_bin()
    local fe = mp.get_property_native("user-data/frontend/process-path")
    if fe and fe ~= "" and exists_file(fe) then return fe end
    return is_windows and "mpv.exe" or "mpv"
end

local function swap_to_mkv(src, dst)
    if full_path() ~= src then return end
    local pos = mp.get_property_number("time-pos", 0) or 0
    local paused = mp.get_property_bool("pause", false)
    local speed = mp.get_property_number("speed", 1) or 1
    local vol = mp.get_property_number("volume", 100) or 100
    local aid = mp.get_property("aid", "auto")
    local sid = mp.get_property("sid", "auto")

    if options.relaunch_on_swap then
        local args = {
            resolve_mpv_bin(),
            string.format("--start=%.3f", pos),
            paused and "--pause=yes" or "--pause=no",
            string.format("--speed=%.3f", speed),
            string.format("--volume=%.2f", vol),
            "--aid=" .. tostring(aid),
            "--sid=" .. tostring(sid),
            dst,
        }
        local ok, res = pcall(mp.command_native, {
            name = "subprocess",
            playback_only = false,
            detach = true,
            args = args,
        })
        if ok and res and (res.error_string == nil or res.error_string == "") then
            osd("Relaunching fresh mpv on MKV (reclaiming MP4 arenas)...", 2)
            mp.add_timeout(0.15, function() mp.commandv("quit") end)
            return
        end
    end

    mp.commandv("loadfile", dst, "replace", -1,
        string.format("start=%.3f,pause=%s,speed=%.3f,volume=%.2f,aid=%s,sid=%s",
            pos, paused and "yes" or "no", speed, vol, tostring(aid), tostring(sid)))
    osd("Switched to MKV (low-RAM index)", 3)
end

local function probe_duration(path)
    local r = mp.command_native({
        name = "subprocess",
        playback_only = false,
        capture_stdout = true,
        args = { "ffprobe", "-v", "error", "-show_entries", "format=duration", "-of", "csv=p=0", path },
    })
    if r and r.status == 0 and r.stdout then
        return tonumber(r.stdout:match("([%d%.]+)"))
    end
    return nil
end

local function run_remux(src)
    if remux_in_progress[src] then osd("MKV remux already running...", 2); return end
    local _, _, _, ext = split_path(src)
    if ext == "mkv" then osd("Already an MKV file", 2); return end

    local dst = target_mkv_path(src)
    if exists_file(dst) then swap_to_mkv(src, dst); return end

    local part = dst .. ".part"
    remux_in_progress[src] = true
    local src_info = utils.file_info(src)
    local src_size = src_info and src_info.size or 0
    local src_dur = mp.get_property_number("duration", 0) or 0
    local t0 = mp.get_time()
    osd("Remuxing to MKV (lossless copy)...", 4)

    local function finish(ok, err_msg)
        remux_in_progress[src] = nil
        if not ok then
            os.remove(part)
            osd("MKV remux failed: " .. (err_msg or "unknown error"), 5)
            return
        end
        local pi = utils.file_info(part)
        if not pi or pi.size <= 0 then
            os.remove(part)
            osd("MKV remux produced empty file", 5)
            return
        end
        if options.mode == "replace" then
            local dst_dur = probe_duration(part)
            if src_dur > 5 and (not dst_dur or math.abs(dst_dur - src_dur) > 2.5) then
                os.remove(part)
                osd("MKV verification failed (duration mismatch); original kept", 5)
                return
            end
        end
        os.remove(dst)
        local ren_ok, ren_err = os.rename(part, dst)
        if not ren_ok then
            os.remove(part)
            osd("MKV rename failed: " .. tostring(ren_err), 5)
            return
        end
        local dt = mp.get_time() - t0
        local delta_mib = (pi.size - src_size) / (1024 * 1024)
        if options.mode == "replace" then
            os.remove(src)
        elseif options.mode == "cache" then
            prune_cache()
        end
        if full_path() == src then
            swap_to_mkv(src, dst)
        end
        osd(string.format("MKV ready in %.1fs (%+.1f MiB disk)", dt, delta_mib), 4)
    end

    local function launch(convert_subs)
        local args = {
            "ffmpeg", "-y", "-v", "error",
            "-i", src,
            "-map", "0:v", "-map", "0:a?", "-map", "0:s?",
            "-map_chapters", "0", "-map_metadata", "0",
            "-c", "copy",
        }
        if convert_subs then
            args[#args + 1] = "-c:s"
            args[#args + 1] = "srt"
        end
        args[#args + 1] = "-f"
        args[#args + 1] = "matroska"
        args[#args + 1] = part

        mp.command_native_async({
            name = "subprocess",
            playback_only = false,
            capture_stderr = true,
            args = args,
        }, function(success, result, err)
            if success and result and result.status == 0 then
                finish(true)
            elseif not convert_subs then
                launch(true)
            else
                local msg = (result and result.stderr and result.stderr ~= "" and result.stderr:sub(1, 140)) or err
                finish(false, msg)
            end
        end)
    end

    launch(false)
end

local function on_file_loaded()
    if not options.enabled then return end
    local path = full_path()
    if not path then return end

    if not mp.get_property_bool("demuxer-via-network", false) then
        mp.set_property_number("file-local-options/demuxer-max-bytes", options.local_demuxer_max_mib * 1024 * 1024)
        mp.set_property_number("file-local-options/demuxer-max-back-bytes", options.local_demuxer_back_mib * 1024 * 1024)
    end

    if path == last_probed_path then return end
    last_probed_path = path

    local _, _, _, ext = split_path(path)
    if ext ~= "mp4" and ext ~= "mov" and ext ~= "m4v" then return end

    local dst = target_mkv_path(path)
    if options.auto_switch and exists_file(dst) then
        local src_info, dst_info = utils.file_info(path), utils.file_info(dst)
        if dst_info and src_info and dst_info.mtime >= src_info.mtime then
            swap_to_mkv(path, dst)
            return
        end
    end

    mp.command_native_async({
        name = "subprocess",
        playback_only = false,
        capture_stdout = true,
        args = { fastthumb_bin, "--probe-moov", path },
    }, function(success, result)
        if not success or not result or result.status ~= 0 or not result.stdout then return end
        local is_mp4 = result.stdout:match("is_mp4=(%d+)")
        local moov_b = tonumber(result.stdout:match("moov_bytes=(%d+)")) or 0
        if is_mp4 ~= "1" then return end
        local moov_mib = moov_b / (1024 * 1024)
        if moov_mib >= options.remux_threshold_mib then
            if options.auto_remux then
                run_remux(path)
            else
                osd(string.format("Heavy MP4 index (%.1f MiB moov) — press %s to remux to MKV",
                    moov_mib, options.hotkey), 5)
            end
        end
    end)
end

local function optimize_now()
    local path = full_path()
    if not path then osd("No local video loaded", 2); return end
    run_remux(path)
end

mp.register_event("file-loaded", on_file_loaded)
if options.hotkey and options.hotkey ~= "" then
    mp.add_key_binding(options.hotkey, "optimize-mkv", optimize_now)
end
mp.register_script_message("optimize-mkv", optimize_now)
