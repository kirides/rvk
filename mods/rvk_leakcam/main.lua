-- Orbit the camera around the hero of a savegame (run.ps1 -QuickSave <file>), one picture per step:
--   .\scripts\run.ps1 -Mods rvk_leakcam -Scenario rvk_leakcam -QuickSave <save> -WaitForResult -Param 'steps=12','distance=250'
-- Parameters: steps (12: yaw steps over 360 degrees), distance (250), pitch (-8), height (150: target above the feet), start (0: first yaw),
--   settle (frames after each camera move, 40), name (leak), hero (1: the hero stays visible)
-- Pictures: <Risen>\bin\spass\screenshots\<name>_<yaw>_b0.png
local T = risen.test
local steps = tonumber(T.param("steps", "12")) or 12
local distance = tonumber(T.param("distance", "250")) or 250
local pitch = tonumber(T.param("pitch", "-8")) or -8
local height = tonumber(T.param("height", "150")) or 150
local start = tonumber(T.param("start", "0")) or 0
local settle = tonumber(T.param("settle", "40")) or 40
local name = T.param("name", "leak")
local hour = tonumber(T.param("hour", "-1")) or -1   -- >= 0: the game clock is pinned to it
local dps = tonumber(T.param("dps", "0")) or 0       -- > 0: a continuous turn instead of steps, with a picture burst (burst, interval)
local burst = tonumber(T.param("burst", "80")) or 80
local interval = tonumber(T.param("interval", "3")) or 3
local real = T.param("real", "0") ~= "0"            -- 1: no camera.set: the hero turns, the game's follow camera is used
local dwell = tonumber(T.param("dwell", "12")) or 12  -- real: seconds per yaw (the camera settles; > 10 s outlasts RtScene's 600 frame opaque memory)
local zoomout = tonumber(T.param("zoomout", "3")) or 3   -- real: seconds of the ZoomOut action first (the camera backs into walls)
local turn_s = tonumber(T.param("turn_s", "0.5")) or 0.5   -- real: seconds of TurnRight per step
local hero_pose = T.param("hero_pose", "")           -- real: "x;y;z" the hero stands there (default: where the save has him)
local still_times = T.param("still", "")            -- "0.5,2,5,10": no setup at all after the load, a picture at each of these seconds
local still = still_times ~= ""
local show_hero = T.param("hero", "1") ~= "0"
T.plan { "new game started", "savegame loaded", "done" }

local function wait_s(s)
    local t0 = T.elapsed()
    T.wait_until(function() return T.elapsed() - t0 >= s end, s + 30, "wait " .. s .. " s")
end

T.run(function()
    local started = T.wait_event("session.start", 300, function(m) return m == "new" end)
    T.eq("new game started", started, "new")
    wait_s(3)
    pcall(risen.gui.close, 26)
    wait_s(1)
    risen.world.quick_load()
    local m = T.wait_event("world.ready", 300, function(x) return x == "load" end)
    T.eq("savegame loaded", m, "load")
    if still then
        -- the player's view: nothing touched after the load, pictures at fixed times after world.ready (still=<seconds, comma separated>)
        local t0 = T.elapsed()
        for s in still_times:gmatch("[^,]+") do
            local at = tonumber(s)
            T.wait_until(function() return T.elapsed() - t0 >= at end, at + 30, "still " .. s)
            local tag = ("%s_t%03d"):format(name, math.floor(at * 10))
            risen.debug.screenshot(tag, { burst = 1, interval = 1, wait_frames = 1 })
            T.wait_until(function() return risen.debug.screenshot_status(tag) ~= "pending" end, 120, "screenshot " .. tag)
            local c = risen.camera.get()
            if c then risen.log.info(("rvk_leakcam: %s camera (%.0f %.0f %.0f) dir (%.2f %.2f %.2f)"):format(tag, c.x, c.y, c.z, c.dx or 0, c.dy or 0, c.dz or 0)) end
        end
        T.expect("done", true, "")
        T.finish("rvk_leakcam")
        return
    end
    wait_s(8)
    pcall(risen.debug.console, "god")
    risen.hud.set_visible(false)
    local p = risen.entity.player()
    if not show_hero then p:enable_rendering(false) end
    if hour >= 0 then
        risen.on("tick", function() risen.world.set_time(math.floor(hour), math.floor((hour % 1) * 60)) end)
        wait_s(2)
    end
    local pp = p:pose()
    risen.log.info(("rvk_leakcam: hero at %.0f %.0f %.0f yaw %s"):format(pp.x, pp.y, pp.z, tostring(pp.yaw)))
    if dps > 0 then
        -- a continuous turn: one camera.set per frame (dps degrees per second at 60 frames per second), a picture burst over it
        local frames_n = math.floor(360 / dps * 60)
        local tag = name .. "_turn"
        risen.camera.set { target = { pp.x, pp.y + height, pp.z }, yaw = start, pitch = pitch, distance = distance, instant = true }
        T.sleep_frames(settle)
        local sok, swhy = risen.debug.screenshot(tag, { burst = burst, interval = interval, wait_frames = 1 })
        risen.log.info(("rvk_leakcam: turn burst %d x %d: %s %s"):format(burst, interval, tostring(sok), tostring(swhy)))
        for f = 0, frames_n - 1 do
            risen.camera.set { target = { pp.x, pp.y + height, pp.z }, yaw = (start + f * dps / 60) % 360, pitch = pitch, distance = distance, instant = true }
            T.sleep_frames(1)
        end
        T.wait_until(function() return risen.debug.screenshot_status(tag) ~= "pending" end, 120, "screenshot " .. tag)
        steps = 0
    end
    local hx, hy, hz = pp.x, pp.y, pp.z
    if hero_pose ~= "" then
        hx, hy, hz = hero_pose:match("([%-%d%.]+);([%-%d%.]+);([%-%d%.]+)")
        hx, hy, hz = tonumber(hx), tonumber(hy), tonumber(hz)
    end
    for i = 0, steps - 1 do
        local yaw = (start + i * 360 / steps) % 360
        local ok, why
        if real then
            -- the game's own follow camera: the hero turns on the spot (yaw), the camera swings behind him (and into a wall behind)
            if i == 0 and zoomout > 0 then
                risen.input.simulate("ZoomOut", true); wait_s(zoomout); risen.input.simulate("ZoomOut", false)
            end
            risen.input.simulate("TurnRight", true); wait_s(turn_s); risen.input.simulate("TurnRight", false)
            wait_s(dwell)
            ok, why = true, "real camera"
        else
            ok, why = risen.camera.set { target = { pp.x, pp.y + height, pp.z }, yaw = yaw, pitch = pitch, distance = distance, instant = true }
            T.sleep_frames(settle)
        end
        local tag = ("%s_%03d"):format(name, math.floor(yaw + 0.5))
        local sok, swhy = risen.debug.screenshot(tag, { burst = 1, interval = 1, wait_frames = 1 })
        risen.log.info(("rvk_leakcam: yaw %.0f camera %s %s shot %s %s"):format(yaw, tostring(ok), tostring(why), tostring(sok), tostring(swhy)))
        T.wait_until(function() return risen.debug.screenshot_status(tag) ~= "pending" end, 120, "screenshot " .. tag)
    end
    T.expect("done", true, "")
    T.finish("rvk_leakcam")
end, "rvk_leakcam")
