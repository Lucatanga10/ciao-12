-- find_camera.lua — Game Guardian script per trovare la camera rotation
-- Fortnite Android — salva i risultati in /sdcard/gg_camera.txt
--
-- ISTRUZIONI:
-- 1. Apri Fortnite, entra in partita
-- 2. Apri Game Guardian, seleziona processo Fortnite
-- 3. Premi play su questo script
-- 4. Segui le istruzioni a schermo
-- 5. Alla fine trovi /sdcard/gg_camera.txt da mandare

local out = "/sdcard/gg_camera.txt"
local f = io.open(out, "w")
f:write("=== GG Camera Scan ===\n")
f:write("data: " .. os.date() .. "\n\n")

-- helper: search wrapper
local function searchNumber(val, typ, sign, start, stop)
  gg.clearResults()
  gg.setRanges(gg.REGION_C_ALLOC | gg.REGION_ANONYMOUS | gg.REGION_OTHER)
  if val == nil then
    gg.searchFuzzy(nil, typ, start, stop)
  else
    gg.searchNumber(val, typ, false, sign, start, stop)
  end
  return gg.getResultsCount()
end

local function refineChanged()
  gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
  return gg.getResultsCount()
end

local function refineUnchanged()
  gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
  return gg.getResultsCount()
end

gg.toast("STEP 1: GUARDA DRITTO e STAI FERMO")
gg.alert("GUARDA DRITTO davanti a te.\nNON toccare la visuale.\nPremi OK quando sei pronto.")

-- prima ricerca: tutti i float
gg.clearResults()
gg.setRanges(gg.REGION_C_ALLOC | gg.REGION_ANONYMOUS | gg.REGION_OTHER)
gg.searchFuzzy("0", gg.TYPE_FLOAT)
local n = gg.getResultsCount()
f:write("ricerca iniziale: " .. n .. " float\n")
gg.toast(n .. " valori trovati")

-- round 1: gira a destra
gg.alert("Adesso GIRA LA VISUALE A DESTRA.\nPoi premi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
f:write("dopo gira destra (changed): " .. n .. "\n")
gg.toast(n .. " cambiati")

-- round 2: stai fermo
gg.alert("STAI FERMO, non toccare niente.\nPremi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
f:write("dopo stai fermo (unchanged): " .. n .. "\n")
gg.toast(n .. " rimasti")

-- round 3: gira a sinistra
gg.alert("Adesso GIRA LA VISUALE A SINISTRA.\nPoi premi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
f:write("dopo gira sinistra (changed): " .. n .. "\n")
gg.toast(n .. " cambiati")

-- round 4: stai fermo
gg.alert("STAI FERMO di nuovo.\nPremi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
f:write("dopo stai fermo 2 (unchanged): " .. n .. "\n")
gg.toast(n .. " rimasti")

-- round 5: gira a destra
gg.alert("GIRA A DESTRA di nuovo.\nPoi premi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
f:write("dopo gira destra 2 (changed): " .. n .. "\n")
gg.toast(n .. " cambiati")

-- round 6: stai fermo
gg.alert("STAI FERMO.\nPremi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
f:write("dopo stai fermo 3 (unchanged): " .. n .. "\n")
gg.toast(n .. " rimasti")

-- round 7: gira su (guarda in alto)
gg.alert("Adesso GUARDA IN ALTO (pitch).\nPoi premi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_NOT_EQUAL)
n = gg.getResultsCount()
f:write("dopo guarda alto (changed): " .. n .. "\n")
gg.toast(n .. " cambiati")

-- round 8: stai fermo
gg.alert("STAI FERMO.\nPremi OK.")
gg.refineNumber(nil, gg.TYPE_FLOAT, false, gg.SIGN_FUZZY_EQUAL)
n = gg.getResultsCount()
f:write("dopo stai fermo 4 (unchanged): " .. n .. "\n")
gg.toast(n .. " rimasti")

-- dump risultati finali
f:write("\n=== RISULTATI FINALI: " .. n .. " valori ===\n\n")

local maxdump = 500
if n > maxdump then
  f:write("(mostro solo i primi " .. maxdump .. ")\n\n")
end

local count = math.min(n, maxdump)
if count > 0 then
  local results = gg.getResults(count)
  for i, r in ipairs(results) do
    -- leggi anche i 48 byte vicini per vedere il contesto
    local addr = r.address
    local val = r.value

    f:write(string.format("#%d  addr=0x%X  value=%.6f  flags=%d\n",
            i, addr, val, r.flags))

    -- leggi 6 float prima e 6 dopo per contesto
    local nearby = {}
    for off = -24, 24, 4 do
      local t = {}
      t.address = addr + off
      t.flags = gg.TYPE_FLOAT
      nearby[#nearby + 1] = t
    end
    local vals = gg.getValues(nearby)
    local line = "  ctx:"
    for j, v in ipairs(vals) do
      if v.address == addr then
        line = line .. string.format(" [%.2f]", v.value)
      else
        line = line .. string.format(" %.2f", v.value)
      end
    end
    f:write(line .. "\n")
  end
end

-- anche una ricerca rapida double per sicurezza
f:write("\n=== DOUBLE SCAN ===\n")
gg.clearResults()
gg.setRanges(gg.REGION_C_ALLOC | gg.REGION_ANONYMOUS | gg.REGION_OTHER)
gg.searchFuzzy("0", gg.TYPE_DOUBLE)
local nd = gg.getResultsCount()
f:write("double iniziali: " .. nd .. "\n")

gg.alert("GIRA LA VISUALE (qualsiasi direzione).\nPoi premi OK.")
gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_NOT_EQUAL)
nd = gg.getResultsCount()
f:write("double changed: " .. nd .. "\n")

gg.alert("STAI FERMO.\nPremi OK.")
gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_EQUAL)
nd = gg.getResultsCount()
f:write("double unchanged: " .. nd .. "\n")

gg.alert("GIRA di nuovo.\nPoi premi OK.")
gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_NOT_EQUAL)
nd = gg.getResultsCount()
f:write("double changed 2: " .. nd .. "\n")

gg.alert("STAI FERMO.\nPremi OK.")
gg.refineNumber(nil, gg.TYPE_DOUBLE, false, gg.SIGN_FUZZY_EQUAL)
nd = gg.getResultsCount()
f:write("double unchanged 2: " .. nd .. "\n")

if nd > 0 then
  f:write("\n=== DOUBLE RISULTATI: " .. nd .. " ===\n\n")
  local dcount = math.min(nd, 200)
  local dresults = gg.getResults(dcount)
  for i, r in ipairs(dresults) do
    f:write(string.format("#%d  addr=0x%X  value=%.6f\n", i, r.address, r.value))
  end
end

f:write("\n=== FINE ===\n")
f:close()

gg.alert("FATTO!\n\nRisultati salvati in:\n" .. out ..
         "\n\nFloat trovati: " .. n ..
         "\nDouble trovati: " .. nd ..
         "\n\nMandami il file!")
gg.toast("Scan completato!")
