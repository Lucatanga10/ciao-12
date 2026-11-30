-- find_camera.lua v3 — ZERO tap, toast, API corretta
-- Risultato: /sdcard/gg_camera.txt

local out = "/sdcard/gg_camera.txt"

local function say(msg, ms)
  gg.toast(">>> " .. msg .. " <<<")
  gg.sleep(ms or 3000)
end

gg.setRanges(gg.REGION_C_ALLOC | gg.REGION_ANONYMOUS | gg.REGION_OTHER)

-------------------------------------------------------------------
-- FLOAT
-------------------------------------------------------------------
say("GUARDA DRITTO - FERMO!", 4000)

gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_FLOAT)
local n = gg.getResultsCount()

say(n .. " valori. GIRA A DESTRA!")
gg.searchFuzzy("3", gg.TYPE_FLOAT)  -- 3 = changed
n = gg.getResultsCount()

say(n .. " cambiati. FERMO!")
gg.searchFuzzy("4", gg.TYPE_FLOAT)  -- 4 = unchanged
n = gg.getResultsCount()

say(n .. " rimasti. GIRA A SINISTRA!")
gg.searchFuzzy("3", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " cambiati. FERMO!")
gg.searchFuzzy("4", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " rimasti. GUARDATI DIETRO!")
gg.searchFuzzy("3", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " cambiati. FERMO!")
gg.searchFuzzy("4", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " rimasti. GUARDA IN ALTO!")
gg.searchFuzzy("3", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " cambiati. FERMO!")
gg.searchFuzzy("4", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " rimasti. GUARDA IN BASSO!")
gg.searchFuzzy("3", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " cambiati. FERMO!")
gg.searchFuzzy("4", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " rimasti. GIRO 360 SENZA FERMARTI!", 4000)
gg.searchFuzzy("3", gg.TYPE_FLOAT)
n = gg.getResultsCount()

say(n .. " cambiati. FERMO!")
gg.searchFuzzy("4", gg.TYPE_FLOAT)
local nf = gg.getResultsCount()

-- salva
local f = io.open(out, "w")
f:write("=== GG Camera Scan v3 ===\n")
f:write("data: " .. os.date() .. "\n")
f:write("float finali: " .. nf .. "\n\n")

local cnt = math.min(nf, 500)
if cnt > 0 then
  local res = gg.getResults(cnt)
  for i, r in ipairs(res) do
    f:write(string.format("#%d  addr=0x%X  val=%.6f\n", i, r.address, r.value))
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

-------------------------------------------------------------------
-- DOUBLE
-------------------------------------------------------------------
say("Ora DOUBLE. GUARDA DRITTO - FERMO!", 4000)

gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_DOUBLE)
local nd0 = gg.getResultsCount()

say(nd0 .. " double. GIRA LA VISUALE!")
gg.searchFuzzy("3", gg.TYPE_DOUBLE)

say("FERMO!")
gg.searchFuzzy("4", gg.TYPE_DOUBLE)

say("GIRA DI NUOVO!")
gg.searchFuzzy("3", gg.TYPE_DOUBLE)

say("FERMO!")
gg.searchFuzzy("4", gg.TYPE_DOUBLE)

say("GUARDA IN ALTO!")
gg.searchFuzzy("3", gg.TYPE_DOUBLE)

say("FERMO!")
gg.searchFuzzy("4", gg.TYPE_DOUBLE)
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

say("FATTO! Manda /sdcard/gg_camera.txt", 5000)
