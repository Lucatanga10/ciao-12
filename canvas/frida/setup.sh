#!/data/data/com.termux/files/usr/bin/bash
set -e

echo "=== Setup Frida per ojbs ==="

# 1. Installa frida-tools in Termux
echo "[1/4] Installo frida-tools..."
pip install frida-tools 2>/dev/null || pip3 install frida-tools

# 2. Trova la versione di frida installata
FRIDA_VER=$(frida --version 2>/dev/null)
echo "Frida versione: $FRIDA_VER"

# 3. Scarica frida-server per arm64
ARCH="android-arm64"
URL="https://github.com/frida/frida/releases/download/${FRIDA_VER}/frida-server-${FRIDA_VER}-${ARCH}.xz"
echo "[2/4] Scarico frida-server da:"
echo "  $URL"

TMPDIR="/data/local/tmp/ojbs"
mkdir -p "$TMPDIR"
cd "$TMPDIR"

if [ -f "frida-server" ] && ./frida-server --version 2>/dev/null | grep -q "$FRIDA_VER"; then
    echo "  frida-server gia' presente e aggiornato"
else
    curl -L -o frida-server.xz "$URL"
    xz -d -f frida-server.xz
    chmod 755 frida-server
    echo "  scaricato e installato"
fi

# 4. Avvia frida-server come root
echo "[3/4] Avvio frida-server..."
su -c "killall frida-server 2>/dev/null || true"
su -c "$TMPDIR/frida-server -D &"
sleep 2

# 5. Test
echo "[4/4] Test connessione..."
if frida-ps -U | head -5 > /dev/null 2>&1; then
    echo "OK — frida-server funziona"
    echo ""
    echo "=== Pronto ==="
    echo "Ora apri Fortnite, entra in partita, e lancia:"
    echo ""
    echo "  frida -U -n com.epicgames.fortnite -l ~/ciao-12/canvas/frida/pawn_scan.js 2>&1 | tee $TMPDIR/frida_out.txt"
    echo ""
    echo "Poi mandami il file: $TMPDIR/frida_out.txt"
else
    echo "ERRORE — frida-server non risponde"
    echo "Prova manualmente:"
    echo "  su -c '$TMPDIR/frida-server -D &'"
    echo "  frida-ps -U"
fi
