-- Scripted test drive for PCSX-Redux. Started by tools/playtest.py, which sets CFG.
-- Logs the game state once per vsync and takes screenshots; a small bot drives the car.
local B = { START=3, UP=4, RIGHT=5, DOWN=6, LEFT=7, L1=10, R1=11, TRI=12, CIR=13, CROSS=14, SQ=15 }
local pad = PCSX.SIO0.slots[1].pads[1]
local ffi = require("ffi")
local held = {}
local vs, ready = 0, nil
local log = io.open(CFG.out .. "/log.csv", "wb")
log:write("vs,mode,frame,tick,node,s,lat,speed,slip,vl,gear,rpm,lap,rank,timer,damage,race,pkt,cd,banner,crash,skid,grass,laps\n")

local function hold(b, on)
    if on and not held[b] then pad.setOverride(b); held[b] = true
    elseif not on and held[b] then pad.clearOverride(b); held[b] = false end
end

local function shot(name)
    local ss = PCSX.GPU.takeScreenShot()
    if not ss then return end
    local f = io.open(string.format("%s/%s_%dx%d.raw", CFG.out, name, ss.width, ss.height), "wb")
    f:write(tostring(ss.data)); f:close()
end

local due = {}
for _, v in ipairs(CFG.shots) do due[v] = true end

-- keep EV global so that Lua never collects the listener
EV = PCSX.Events.createEventListener("GPU::Vsync", function()
    vs = vs + 1
    local ram = PCSX.getMemPtr()
    local g = ffi.cast("int32_t*", ram + CFG.g_game)
    if vs < 60 or g[6] <= 0 or g[6] > 100000 then
        if vs > 4000 then print("TIMEOUT loading"); PCSX.quit(2) end
        return
    end
    if not ready then ready = vs; print("READY at vsync " .. vs) end
    local t = vs - ready
    local mode = g[0]
    local pkt = ffi.cast("uint32_t*", ram + CFG.pkt)[0]
    log:write(string.format("%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", t, mode, g[5], g[6],
        bit.band(bit.rshift(g[34], 16), CFG.nodes - 1), g[34], g[35], g[36], g[38], g[37], g[49], g[50], g[58], g[15],
        g[9], g[45], g[10], bit.band(pkt, 0x1FFFFF), g[8], g[13], g[42], g[55], g[53], g[21]))
    if t == CFG.start then hold(B.START, true) elseif t == CFG.start + 6 then hold(B.START, false) end
    if CFG.cam > 0 and t > CFG.start + 20 then
        local k = t - CFG.start - 20
        if math.floor(k / 12) < CFG.cam then hold(B.TRI, k % 12 < 6) else hold(B.TRI, false) end
    end
    if CFG.bot == "demo" and mode == 2 then g[32] = 1 end
    if mode == 2 and t > CFG.start + 10 then
        local lat, vl, node = g[35] / 256, g[37] / 256, bit.band(bit.rshift(g[34], 16), CFG.nodes - 1)
        local err = lat - CFG.lane + vl * 20
        if CFG.bot == "drive" then
            hold(B.CROSS, true)
            hold(B.LEFT, err > 8); hold(B.RIGHT, err < -8)
        elseif CFG.bot == "nosteer" then hold(B.CROSS, true)
        elseif CFG.bot == "left" then hold(B.CROSS, true); hold(B.LEFT, true)
        elseif CFG.bot == "slide" then      -- brakes hard into every real bend while steering in
            local bend = (node > 10 and node < 32) or (node > 40 and node < 60) or (node > 94 and node < 110)
            local v = g[36] / 256
            if bend and v > 58 then SL = true end
            if not bend or v < 42 then SL = false end
            hold(B.SQ, SL); hold(B.CROSS, not SL)
            hold(B.LEFT, SL or err > 8); hold(B.RIGHT, not SL and err < -8)
        elseif CFG.bot == "crash" then      -- swerves flat out into the wall on the back straight
            local go = node > 66 and node < 92
            hold(B.CROSS, true)
            hold(B.RIGHT, go or err < -8); hold(B.LEFT, not go and err > 8)
        end
    elseif mode > 2 or mode == 0 and t > CFG.start + 10 then for b in pairs(held) do hold(b, false) end end
    for _, p in ipairs(CFG.pokes) do if t == p[1] then g[p[2]] = p[3] end end
    for _, p in ipairs(CFG.press) do if t == p[1] then hold(B[p[2]], true) elseif t == p[1] + 5 then hold(B[p[2]], false) end end
    if due[t] then
        shot(string.format("t%05d", t))
        for _, p in ipairs(CFG.peek) do print(string.format("PEEK %d %s = %d", t, p[1], ffi.cast("int32_t*", ram + p[2])[0])) end
    end
    if CFG.film and t >= CFG.film[1] and t < CFG.film[2] and (t - CFG.film[1]) % CFG.film[3] == 0 then shot(string.format("f%05d", t)) end
    if t >= CFG.stop then log:close(); print("DONE"); PCSX.quit(0) end
end)
