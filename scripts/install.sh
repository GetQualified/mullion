#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_DIR="$HOME/.local/bin"
LIB_DIR="$HOME/.local/lib/mullion"
UNIT_DIR="$HOME/.config/systemd/user"

echo "==> Building mullion (plugin + GTK4 overlay daemon)..."
cmake -B "$ROOT_DIR/build" -S "$ROOT_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT_DIR/build" -j

echo "==> Installing binaries to $BIN_DIR and $LIB_DIR..."
mkdir -p "$BIN_DIR" "$LIB_DIR" "$UNIT_DIR"
install -m 755 "$ROOT_DIR/build/mullion-overlay" "$BIN_DIR/mullion-overlay"
install -m 755 "$ROOT_DIR/build/mullion.so" "$LIB_DIR/mullion.so"

cat > "$BIN_DIR/mullion-load" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

LIB_DIR="$HOME/.local/lib/mullion"
SRC_SO="$LIB_DIR/mullion.so"
ACTIVE_FILE="$LIB_DIR/.active-so"

[[ -f "$SRC_SO" ]] || exit 1

if [[ -f "$ACTIVE_FILE" ]]; then
  prev="$(cat "$ACTIVE_FILE")"
  if [[ -n "$prev" ]] && hyprctl plugin list 2>/dev/null | grep -q "Plugin mullion"; then
    hyprctl plugin unload "$prev" >/dev/null 2>&1 || true
  fi
fi

hash="$(sha256sum "$SRC_SO" | cut -c1-12)"
runtime_so="$LIB_DIR/mullion.${hash}.so"
find "$LIB_DIR" -maxdepth 1 -name 'mullion.*.so' ! -name "mullion.${hash}.so" -delete 2>/dev/null || true
cp -f "$SRC_SO" "$runtime_so"
printf '%s\n' "$runtime_so" > "$ACTIVE_FILE"

hyprctl plugin load "$runtime_so" >/dev/null
EOF
chmod 755 "$BIN_DIR/mullion-load"

echo "==> Installing and starting mullion-overlay user service..."
install -m 644 "$ROOT_DIR/packaging/mullion-overlay.service" "$UNIT_DIR/mullion-overlay.service"
systemctl --user daemon-reload
systemctl --user enable --now mullion-overlay.service
systemctl --user restart mullion-overlay.service

echo "==> Configuring Hyprland autostart for reboot persistence..."
if [[ -f "$HOME/.config/hypr/autostart.lua" ]]; then
  AUTOSTART="$HOME/.config/hypr/autostart.lua"
  if ! grep -q "mullion:begin" "$AUTOSTART"; then
    cat >> "$AUTOSTART" <<'EOF'

-- mullion:begin
o.launch_on_start(os.getenv("HOME") .. "/.local/bin/mullion-load")
-- mullion:end
EOF
  fi
  echo "    Wired into $AUTOSTART"
elif [[ -f "$HOME/.config/hypr/hyprland.conf" ]]; then
  HYPRCONF="$HOME/.config/hypr/hyprland.conf"
  if ! grep -q "mullion:begin" "$HYPRCONF"; then
    cat >> "$HYPRCONF" <<'EOF'

# mullion:begin
exec-once = ~/.local/bin/mullion-load
# mullion:end
EOF
  fi
  echo "    Wired into $HYPRCONF"
else
  echo "    Note: Add 'exec-once = ~/.local/bin/mullion-load' to your Hyprland config for reboot persistence."
fi

echo "==> Loading mullion plugin into running Hyprland session..."
"$BIN_DIR/mullion-load"

echo ""
echo "mullion installed and active! Drag a window to any screen edge or top-center to snap."
