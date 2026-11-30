-- find_camera.lua v2 — ZERO tap, solo toast in basso
-- Lancia lo script e segui le scritte. Non devi toccare niente.
-- Risultato: /sdcard/gg_camera.txt

local out = "/sdcard/gg_camera.txt"
local T_MOVE = 3000   -- 3 sec per muovere
local T_STILL = 2000  -- 2 sec fermo

local function say(msg, ms)
  gg.toast(">>> " .. msg .. " <<<")
  gg.sleep(ms or T_MOVE)
end

-- seleziona regioni di memoria
gg.setRanges(gg.REGION_C_ALLOC | gg.REGION_ANONYMOUS | gg.REGION_OTHER)

-------------------------------------------------------------------
-- FLOAT SCAN
-------------------------------------------------------------------
say("GUARDA DRITTO DAVANTI A TE - FERMO", 4000)

gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_FLOAT)
local n = gg.getResultsCount()
say("OK preso! " .. n .. " valori. GIRA A DESTRA!", T_MOVE)

-- gira destra -> changed
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", T_STILL)

-- fermo -> unchanged
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
say(n .. " rimasti. GIRA A SINISTRA!", T_MOVE)

-- gira sinistra -> changed
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", T_STILL)

-- fermo -> unchanged
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
say(n .. " rimasti. GUARDATI DIETRO!", T_MOVE)

-- dietro -> changed
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", T_STILL)

-- fermo -> unchanged
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
say(n .. " rimasti. GUARDA IN ALTO!", T_MOVE)

-- alto -> changed
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", T_STILL)

-- fermo -> unchanged
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
say(n .. " rimasti. GUARDA IN BASSO!", T_MOVE)

-- basso -> changed
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", T_STILL)

-- fermo -> unchanged
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
say(n .. " rimasti. GIRO 360 SENZA FERMARTI!", 4000)

-- 360 -> changed
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", T_STILL)

-- fermo finale -> unchanged
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
local nf = gg.getResultsCount()

-- salva float
local f = io.open(out, "w")
f:write("=== GG Camera Scan v2 ===\n")
f:write("data: " .. os.date() .. "\n")
f:write("float finali: " .. nf .. "\n\n")

local maxd = 500
local cnt = math.min(nf, maxd)
if cnt > 0 then
  local res = gg.getResults(cnt)
  for i, r in ipairs(res) do
    f:write(string.format("#%d  addr=0x%X  val=%.6f\n", i, r.address, r.value))
    -- contesto: 6 float prima e dopo
    local nb = {}
    for off = -24, 24, 4 do
      nb[#nb + 1] = {address = r.address + off, flags = gg.TYPE_FLOAT}
    end
    local vs = gg.getValues(nb)
    local line = "  ctx:"
    for _, v in ipairs(vs) do
      if v.address == r.address then
        line = line .. string.format(" [%.2f]", v.value)
      else
        line = line .. string.format(" %.2f", v.value)
      end
    end
    f:write(line .. "\n")
  end
end

say("Float salvati! Ora DOUBLE scan...", 1000)

-------------------------------------------------------------------
-- DOUBLE SCAN (piu veloce, 3 round)
-------------------------------------------------------------------
gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_DOUBLE)
local nd0 = gg.getResultsCount()
say(nd0 .. " double. GIRA LA VISUALE!", T_MOVE)

gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_NOT_EQUAL)
say("FERMO!", T_STILL)

gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_EQUAL)
say("GIRA DI NUOVO!", T_MOVE)

gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_NOT_EQUAL)
say("FERMO!", T_STILL)

gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_EQUAL)
say("GUARDA IN ALTO!", T_MOVE)

gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_NOT_EQUAL)
say("FERMO!", T_STILL)

gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_EQUAL)
local nd = gg.getResultsCount()

f:write("\n=== DOUBLE RISULTATI: " .. nd .. " ===\n\n")
local dcnt = math.min(nd, 200)
if dcnt > 0 then
  local dr = gg.getResults(dcnt)
  for i, r in ipairs(dr) do
    f:write(string.format("#%d  addr=0x%X  val=%.6f\n", i, r.address, r.value))
  end
end

f:write("\n=== FINE ===\n")
f:close()

say("FATTO! File salvato: /sdcard/gg_camera.txt", 5000)
gg.toast("Manda il file gg_camera.txt!")
