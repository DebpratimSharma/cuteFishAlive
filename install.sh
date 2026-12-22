#!/usr/bin/env bash
set -euo pipefail

PREFIX="${PREFIX:-$HOME/.local}"
make all
make install PREFIX="$PREFIX"

# Stop any running daemon cleanly so the new binary takes over
if command -v python3 >/dev/null 2>&1; then
    python3 - <<'EOF' 2>/dev/null || true
import os, socket
p = os.path.join(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"), "cutefish-corners.sock")
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(0.5)
s.connect(p)
s.sendall(b"QUIT\n")
s.recv(64)
s.close()
EOF
    sleep 0.2
fi

if [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
    setsid -f "$PREFIX/bin/cutefish-cornersd" >/dev/null 2>&1 < /dev/null
fi

echo "Installed cutefish-corners and cutefish-cornersd to $PREFIX/bin"
echo "Autostart enabled at $HOME/.config/autostart/cutefish-cornersd.desktop"
