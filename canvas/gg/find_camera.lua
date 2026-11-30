-- find_camera.lua v4 — fix: no type on refine calls
-- Risultato: /sdcard/gg_camera.txt

local out = "/sdcard/gg_camera.txt"

local function say(msg, ms)
  gg.toast(">>> " .. msg .. " <<<")
  gg.sleep(ms or 3000)
end

-- solo heap del gioco, no GPU/anonymous
gg.setRanges(gg.REGION_C_HEAP | gg.REGION_C_ALLOC)

-------------------------------------------------------------------
-- FLOAT
-------------------------------------------------------------------
say("GUARDA DRITTO - FERMO!", 4000)

gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_FLOAT)  -- tipo SOLO qui
local n = gg.getResultsCount()
say(n .. " valori. GIRA A DESTRA!", 3000)

-- refine SENZA tipo = filtra risultati esistenti
gg.searchFuzzy("3")  -- 3 = changed
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")  -- 4 = unchanged
n = gg.getResultsCount()
say(n .. " rimasti. GIRA A SINISTRA!", 3000)

gg.searchFuzzy("3")
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")
n = gg.getResultsCount()
say(n .. " rimasti. GUARDATI DIETRO!", 3000)

gg.searchFuzzy("3")
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")
n = gg.getResultsCount()
say(n .. " rimasti. GUARDA IN ALTO!", 3000)

gg.searchFuzzy("3")
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")
n = gg.getResultsCount()
say(n .. " rimasti. GUARDA IN BASSO!", 3000)

gg.searchFuzzy("3")
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")
n = gg.getResultsCount()
say(n .. " rimasti. GIRO 360!", 4000)

gg.searchFuzzy("3")
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")
local nf = gg.getResultsCount()

-- salva
say("Salvo " .. nf .. " risultati...", 1000)

local f = io.open(out, "w")
f:write("=== GG Camera Scan v4 ===\n")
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
-- DOUBLE (stessa tecnica)
-------------------------------------------------------------------
say("Ora DOUBLE. GUARDA DRITTO - FERMO!", 4000)

gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_DOUBLE)

say("GIRA LA VISUALE!", 3000)
gg.searchFuzzy("3")

say("FERMO!", 2500)
gg.searchFuzzy("4")

say("GIRA DI NUOVO!", 3000)
gg.searchFuzzy("3")

say("FERMO!", 2500)
gg.searchFuzzy("4")

say("GUARDA IN ALTO!", 3000)
gg.searchFuzzy("3")

say("FERMO!", 2500)
gg.searchFuzzy("4")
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

say("FATTO! " .. nf .. " float, " .. nd .. " double", 5000)
say("Manda /sdcard/gg_camera.txt!", 3000)
