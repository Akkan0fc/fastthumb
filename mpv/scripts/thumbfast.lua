-- thumbfast.lua (fastthumb drop-in replacement)
--
-- Cross-platform uosc/thumbfast-protocol-compatible thumbnailer backed by the
-- ultra-low-RAM `fastthumb` C daemon (~5.5 MiB PSS active, 0 MiB idle, 1 thread).
-- Works on Linux, macOS, and Windows.

local utils = require("mp.utils")
local mpopt = require("mp.options")

local options = {
    socket = "",
    thumbnail = "",
    max_height = 200,
    max_width = 200,
    scale_factor = 1,
    tone_mapping = "auto",
    overlay_id = 42,
    spawn_first = false,
    quit_after_inactivity = 15,
    network = false,
    audio = false,
    hwdec = false,
    direct_io = false,
    mpv_path = "mpv",
    fastthumb_path = "",
    cache_entries = 32,
}

mpopt.read_options(options, "thumbfast")

local is_windows = package.config:sub(1, 1) == "\\" or (mp.get_property("platform") == "windows")
local sep = is_windows and "\\" or "/"
local exe_name = is_windows and "fastthumb.exe" or "fastthumb"

local function exists_file(p)
    if not p or p == "" then return false end
    local info = utils.file_info(p)
    return info and info.is_file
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

local fastthumb_bin = resolve_fastthumb()

local function get_temp_dir()
    if is_windows then
        return os.getenv("TEMP") or os.getenv("TMP") or "."
    end
    return os.getenv("TMPDIR") or "/tmp"
end

-- Never keep a daemon immortal unless user sets a negative value explicitly
local idle_timeout = tonumber(options.quit_after_inactivity) or 15
if idle_timeout == 0 then
    idle_timeout = 15
elseif idle_timeout < 0 then
    idle_timeout = 0
end

local cache_entries = math.max(0, math.floor(tonumber(options.cache_entries) or 32))
local scale_factor = math.max(1, math.floor(tonumber(options.scale_factor) or 1))
local pid = utils.getpid()

local prefix = options.thumbnail ~= "" and options.thumbnail or (get_temp_dir() .. sep .. "fastthumb")
local cmd_path = prefix .. "." .. pid .. ".cmd"
local bgra_path = prefix .. "." .. pid .. ".bgra"
local meta_path = prefix .. "." .. pid .. ".meta"

local properties = {}
local disabled = false
local has_vid = 0
local last_has_vid = 0
local dirty = false

local effective_w, effective_h = options.max_width, options.max_height
local real_w, real_h = nil, nil
local last_real_w, last_real_h = nil, nil

local show_thumbnail = false
local overlay_active = false
local x, y, last_x, last_y = nil, nil, nil, nil
local script_name = nil

local daemon_running = false
local daemon_generation = 0
local seq = 0
local last_sent_seq = 0
local last_done_seq = 0
local last_seek_time = nil

local function remove_files()
    os.remove(cmd_path)
    os.remove(cmd_path .. ".tmp")
    os.remove(bgra_path)
    os.remove(bgra_path .. ".tmp")
    os.remove(meta_path)
    os.remove(meta_path .. ".tmp")
end

local function full_media_path()
    local path = properties["path"]
    if not path or path == "" then return nil end
    if path:match("^[a-zA-Z]+://") then return path end
    if is_windows then
        if path:match("^[a-zA-Z]:[\\/]") or path:sub(1, 2) == "\\\\" then return path end
    elseif path:sub(1, 1) == "/" then
        return path
    end
    local wd = mp.get_property("working-directory") or ""
    if wd ~= "" then return utils.join_path(wd, path) end
    return path
end

local function vf_flips()
    local hf, vf = 0, 0
    local vt = properties["vf"]
    if vt and #vt > 0 then
        for i = 1, #vt do
            if vt[i].enabled ~= false then
                if vt[i].name == "hflip" then hf = 1
                elseif vt[i].name == "vflip" then vf = 1 end
            end
        end
    end
    return hf, vf
end

local function should_tonemap()
    if options.tone_mapping == "no" then return 0 end
    local vp = properties["video-params"]
    if vp and vp.primaries == "bt.2020" then return 1 end
    return 0
end

local function calc_dimensions()
    local vp = properties["video-out-params"]
    if not vp or not vp.dw or not vp.dh or vp.dw <= 0 or vp.dh <= 0 then return end
    local scale = properties["display-hidpi-scale"] or 1
    local mw = options.max_width * scale
    local mh = options.max_height * scale
    if vp.dw / vp.dh > mw / mh then
        effective_w = math.floor(mw + 0.5)
        effective_h = math.floor(vp.dh / vp.dw * effective_w + 0.5)
    else
        effective_h = math.floor(mh + 0.5)
        effective_w = math.floor(vp.dw / vp.dh * effective_h + 0.5)
    end
end

local function send_info(w, h)
    local vt = properties["current-tracks/video"]
    local image = vt and vt.image
    local albumart = image and vt.albumart

    disabled = (w or 0) <= 0 or (h or 0) <= 0 or
        has_vid == 0 or
        (properties["demuxer-via-network"] and not options.network) or
        (albumart and not options.audio) or
        (image and not albumart)

    local json = utils.format_json({
        width = (w or 0) * scale_factor,
        height = (h or 0) * scale_factor,
        scale_factor = scale_factor,
        disabled = disabled,
        available = true,
        socket = cmd_path,
        thumbnail = bgra_path,
        overlay_id = options.overlay_id,
    })
    mp.command_native_async({ "script-message", "thumbfast-info", json }, function() end)
end

local win_move_atomic = nil
if is_windows then
    local ok, ffi = pcall(require, "ffi")
    if ok and ffi then
        pcall(ffi.cdef, [[
            int __stdcall MultiByteToWideChar(unsigned int CodePage, unsigned long dwFlags,
                const char *lpMultiByteStr, int cbMultiByte, wchar_t *lpWideCharStr, int cchWideChar);
            int __stdcall MoveFileExW(const wchar_t *lpExistingFileName,
                const wchar_t *lpNewFileName, unsigned long dwFlags);
            void __stdcall Sleep(unsigned long dwMilliseconds);
        ]])
        local function to_wide(s)
            local n = ffi.C.MultiByteToWideChar(65001, 0, s, -1, nil, 0)
            if n <= 0 then return nil end
            local buf = ffi.new("wchar_t[?]", n)
            ffi.C.MultiByteToWideChar(65001, 0, s, -1, buf, n)
            return buf
        end
        win_move_atomic = function(src, dst)
            local ws, wd = to_wide(src), to_wide(dst)
            if not ws or not wd then return false end
            -- MOVEFILE_REPLACE_EXISTING (0x1) | MOVEFILE_WRITE_THROUGH (0x8)
            for attempt = 1, 3 do
                if ffi.C.MoveFileExW(ws, wd, 9) ~= 0 then return true end
                if attempt < 3 then ffi.C.Sleep(2) end
            end
            return false
        end
    end
end

local function draw(w, h, script)
    if not w or not h or not show_thumbnail then return end
    if x ~= nil and y ~= nil then
        local sw = scale_factor ~= 1 and (w * scale_factor) or nil
        local sh = scale_factor ~= 1 and (h * scale_factor) or nil
        overlay_active = true
        mp.command_native_async({
            "overlay-add", options.overlay_id, x, y, bgra_path, 0, "bgra", w, h, 4 * w, sw, sh
        }, function() end)
    elseif script then
        if overlay_active then
            overlay_active = false
            mp.command_native_async({ "overlay-remove", options.overlay_id }, function() end)
        end
        local json = utils.format_json({
            width = w, height = h, scale_factor = scale_factor,
            x = x, y = y, socket = cmd_path, thumbnail = bgra_path,
            overlay_id = options.overlay_id,
        })
        mp.commandv("script-message-to", script, "thumbfast-render", json)
    end
end

local function write_cmd(line)
    if is_windows and not win_move_atomic then
        -- Non-LuaJIT fallback: overwrite in place rather than deleting cmd_path first
        local f = io.open(cmd_path, "wb")
        if not f then return false end
        f:write(line)
        f:close()
        return true
    end
    local tmp = cmd_path .. ".tmp"
    local f = io.open(tmp, "wb")
    if not f then return false end
    f:write(line)
    f:close()
    if is_windows then
        local ok = win_move_atomic(tmp, cmd_path)
        if not ok then os.remove(tmp) end
        return ok
    end
    return os.rename(tmp, cmd_path) == true
end

local function ensure_daemon()
    if daemon_running then return true end
    daemon_running = true
    daemon_generation = daemon_generation + 1
    local my_gen = daemon_generation

    mp.command_native_async({
        name = "subprocess",
        playback_only = false,
        args = {
            fastthumb_bin,
            "--daemon",
            tostring(pid),
            cmd_path,
            bgra_path,
            meta_path,
            tostring(idle_timeout),
            tostring(cache_entries),
        },
    }, function()
        if daemon_generation == my_gen then
            daemon_running = false
        end
    end)
    return true
end

local poll_timer = nil

local function check_meta()
    local f = io.open(meta_path, "rb")
    if not f then return false end
    local line = f:read("*l")
    f:close()
    if not line then return false end
    local w, h, rseq = line:match("^(%d+)%s+(%d+)%s+(%d+)")
    w, h, rseq = tonumber(w), tonumber(h), tonumber(rseq)
    if not w or not h or not rseq or rseq <= last_done_seq then return false end
    last_done_seq = rseq
    real_w, real_h = w, h
    if real_w ~= last_real_w or real_h ~= last_real_h then
        last_real_w, last_real_h = real_w, real_h
        send_info(real_w, real_h)
    end
    if show_thumbnail then
        draw(real_w, real_h, script_name)
    end
    if rseq >= last_sent_seq and poll_timer then
        poll_timer:kill()
    end
    return true
end

poll_timer = mp.add_periodic_timer(1 / 60, function()
    check_meta()
    if show_thumbnail and last_done_seq < last_sent_seq and not daemon_running then
        ensure_daemon()
    end
    if not show_thumbnail or last_done_seq >= last_sent_seq then
        poll_timer:kill()
    end
end)
poll_timer:kill()

local function clear()
    poll_timer:kill()
    last_seek_time = nil
    show_thumbnail = false
    last_x, last_y = nil, nil
    script_name = nil
    if overlay_active then
        overlay_active = false
        mp.command_native_async({ "overlay-remove", options.overlay_id }, function() end)
    end
end

local function thumb(time, r_x, r_y, script)
    if disabled then return end
    time = tonumber(time)
    if time == nil then return end
    if time < 0 then time = 0 end

    if r_x == "" or r_y == "" or r_x == nil or r_y == nil then
        x, y = nil, nil
    else
        x, y = math.floor(tonumber(r_x) + 0.5), math.floor(tonumber(r_y) + 0.5)
    end

    script_name = script
    if last_x ~= x or last_y ~= y or not show_thumbnail then
        show_thumbnail = true
        last_x, last_y = x, y
        if real_w and real_h then
            draw(real_w, real_h, script)
        end
    end

    if time == last_seek_time and last_done_seq >= last_sent_seq then return end
    last_seek_time = time

    local path = full_media_path()
    if not path then return end

    local rot = tonumber(properties["video-rotate"]) or 0
    if rot == 0 and properties["video-params"] and properties["video-params"].rotate then
        rot = tonumber(properties["video-params"].rotate) or 0
    end
    local hf, vf = vf_flips()
    local tm = should_tonemap()

    seq = seq + 1
    last_sent_seq = seq
    local cmd = string.format("THUMB %d %.3f %d %d %d %d %d %d %s\n",
        seq, time, effective_w, effective_h, rot, hf, vf, tm, path)
    if write_cmd(cmd) then
        ensure_daemon()
        if not poll_timer:is_enabled() then poll_timer:resume() end
    end
end

local function watch_changes()
    if not dirty or not properties["video-out-params"] then return end
    dirty = false

    local old_w, old_h = effective_w, effective_h
    calc_dimensions()
    if old_w ~= effective_w or old_h ~= effective_h or (last_has_vid ~= has_vid and has_vid ~= 0) then
        real_w, real_h = nil, nil
        last_real_w, last_real_h = nil, nil
        last_seek_time = nil
        send_info(effective_w, effective_h)
    end
    last_has_vid = has_vid
end

local function file_load()
    clear()
    real_w, real_h = nil, nil
    last_real_w, last_real_h = nil, nil
    last_seek_time = nil
    has_vid = (properties["vid"] and properties["vid"] ~= false and properties["vid"] ~= "no") and 1 or 0
    last_has_vid = has_vid
    calc_dimensions()
    send_info(effective_w, effective_h)
end

local function shutdown()
    poll_timer:kill()
    if daemon_running then write_cmd("QUIT\n") end
    remove_files()
end

mp.observe_property("current-tracks/video", "native", function(_, v) properties["current-tracks/video"] = v end)
mp.observe_property("display-hidpi-scale", "native", function(_, v) properties["display-hidpi-scale"] = v; dirty = true end)
mp.observe_property("video-out-params", "native", function(_, v) properties["video-out-params"] = v; dirty = true end)
mp.observe_property("video-params", "native", function(_, v) properties["video-params"] = v; dirty = true end)
mp.observe_property("vf", "native", function(_, v) properties["vf"] = v end)
mp.observe_property("video-rotate", "native", function(_, v) properties["video-rotate"] = v end)
mp.observe_property("demuxer-via-network", "native", function(_, v) properties["demuxer-via-network"] = v end)
mp.observe_property("path", "native", function(_, v) properties["path"] = v end)
mp.observe_property("vid", "native", function(_, v)
    properties["vid"] = v
    has_vid = (v ~= nil and v ~= false and v ~= "no") and 1 or 0
    dirty = true
    if has_vid == 0 then
        clear()
        send_info(effective_w, effective_h)
    end
end)

mp.register_script_message("thumb", thumb)
mp.register_script_message("clear", clear)
mp.register_event("file-loaded", file_load)
mp.register_event("shutdown", shutdown)
mp.register_idle(watch_changes)
