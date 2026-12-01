-- ESC menu a few frames after the world shows (the pause menu's first present does a synchronous 128x128 read-back = a
-- mid-frame submit; the 2026-12-01 device loss, docs/research/shadows.md 10.6). Two forms:
--   first world = the savegame (run.ps1 -Start load -QuickSave <save>): param first=1, ESC <delay> s after session.start
--   in a running session (new game, then quick loads): the default, waits=<s after world.ready>,...
--   .\scripts\run.ps1 -Mode wrapper -Start load -QuickSave <save> -Mods rvk_reloadfast -Scenario rvk_reloadfast -Param first=1,delay=5.6 -WaitForResult
local T = risen.test
local first = T.param("first", "0") == "1"
local delay = tonumber(T.param("delay", "5.6")) or 5.6
T.plan { "session started", "done" }

local frames = 0
risen.on("ui.frame", function() frames = frames + 1 end)

local function wait_s(s)
    local t0 = T.elapsed()
    T.wait_until(function() return T.elapsed() - t0 >= s end, s + 30, "wait " .. s .. " s")
end

local function esc()
    risen.log.info("rvk_reloadfast: ESC")
    risen.gui.key(0x1B)
    wait_s(tonumber(T.param("menu_s", "2")) or 2)
    risen.gui.key(0x1B)
    wait_s(1)
end

T.run(function()
    if first then
        -- world.ready fires while the loading screen still runs; the world shows ~2.5-3 s later: ESC <delay> s after it
        T.wait_event("world.ready", 300, function(m) return m == "load" end)
        T.expect("session started", true, "")
        wait_s(delay)
        -- every ESC menu opening = a synchronous 128x128 read-back (the savegame thumbnail): loops = how many times (a loss is rare per read-back)
        for i = 1, tonumber(T.param("loops", "1")) or 1 do
            esc()
            wait_s(tonumber(T.param("gap", "1.5")) or 1.5)
        end
        wait_s(6)
    else
        local started = T.wait_event("session.start", 300, function(m) return m == "new" end)
        T.expect("session started", started == "new", tostring(started))
        wait_s(3)
        pcall(risen.gui.close, 26)
        wait_s(1)
        for w in T.param("waits", "2.7,3.1"):gmatch("[^,]+") do
            risen.world.quick_load()
            T.wait_event("world.ready", 300, function(m) return m == "load" end)
            wait_s(tonumber(w))
            esc()
        end
        wait_s(6)
    end
    T.expect("done", true, "")
    T.finish("rvk_reloadfast")
end, "rvk_reloadfast")
