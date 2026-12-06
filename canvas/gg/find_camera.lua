-- find_camera.lua v5 — salva indirizzi per il daemon
-- Risultato: /sdcard/gg_camera.txt + /data/local/tmp/ojbs/gg_addrs.txt

local out = "/sdcard/gg_camera.txt"
local daemon_out = "/data/local/tmp/ojbs/gg_addrs.txt"

local function say(msg, ms)
  gg.toast(">>> " .. msg .. " <<<")
  gg.sleep(ms or 3000)
end

gg.setRanges(gg.REGION_C_HEAP | gg.REGION_C_ALLOC)

say("GUARDA DRITTO - FERMO!", 4000)

gg.clearResults()
gg.searchFuzzy("0", gg.TYPE_FLOAT)
local n = gg.getResultsCount()
say(n .. " valori. GIRA A DESTRA!", 3000)

gg.searchFuzzy("3")
n = gg.getResultsCount()
say(n .. " cambiati. FERMO!", 2500)

gg.searchFuzzy("4")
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
local nf = gg.getResultsCount()

-- salva per analisi
say("Salvo " .. nf .. " risultati...", 1000)

local f = io.open(out, "w")
f:write("=== GG Camera Scan v5 ===\n")
f:write("data: " .. os.date() .. "\n")
f:write("float finali: " .. nf .. "\n\n")

-- salva per il daemon
local fd = io.open(daemon_out, "w")

local cnt = math.min(nf, 100)
if cnt > 0 then
  local res = gg.getResults(cnt)
  for i, r in ipairs(res) do
    f:write(string.format("#%d  addr=0x%X  val=%.6f\n", i, r.address, r.value))
    if fd then
      fd:write(string.format("0x%X\n", r.address))
    end
    -- contesto: 10 float intorno
    local nb = {}
    for off = -20, 20, 4 do
      nb[#nb + 1] = {address = r.address + off, flags = gg.TYPE_FLOAT}
    end
    local vs = gg.getValues(nb)
    local line = "  ctx:"
    for _, v in ipairs(vs) do
      if v.address == r.address then
        line = line .. string.format(" [%.4f]", v.value)
      else
        line = line .. string.format(" %.4f", v.value)
      end
    end
    f:write(line .. "\n")
  end
end

if fd then fd:close() end
f:write("\n=== FINE ===\n")
f:close()

say("FATTO! " .. nf .. " risultati. Lancia il daemon!", 5000)
