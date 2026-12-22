#!/usr/bin/env bash
set -euo pipefail

PREFIX="${PREFIX:-$HOME/.local}"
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
fi
if command -v cutefish-corners-patch >/dev/null 2>&1 || [[ -x "$PREFIX/bin/cutefish-corners-patch" ]]; then
    HELPER="${PREFIX}/bin/cutefish-corners-patch"
    [[ -x "$HELPER" ]] || HELPER="$(command -v cutefish-corners-patch)"
    if [[ "$("$HELPER" status 2>/dev/null || echo disabled)" != "disabled" ]]; then
        echo "Removing compositor Overview patch (requires authorization)..."
        pkexec "$HELPER" disable || true
    fi
fi

make uninstall PREFIX="$PREFIX"
echo "Uninstalled cutefish-corners and cutefish-cornersd."
