#!/usr/bin/env bash
set -euo pipefail

BIN_DIR="$HOME/.local/bin"
LIB_DIR="$HOME/.local/lib/mullion"
UNIT_DIR="$HOME/.config/systemd/user"

echo "==> Unloading mullion plugin from Hyprland..."
if [[ -f "$LIB_DIR/.active-so" ]]; then
  prev="$(cat "$LIB_DIR/.active-so")"
  if [[ -n "$prev" ]] && hyprctl plugin list 2>/dev/null | grep -q "Plugin mullion"; then
    hyprctl plugin unload "$prev" >/dev/null 2>&1 || true
  fi
fi
if hyprctl plugin list 2>/dev/null | grep -q "Plugin mullion"; then
  hyprctl plugin unload "$LIB_DIR/mullion.so" >/dev/null 2>&1 || true
fi

echo "==> Stopping and removing mullion-overlay user service..."
systemctl --user disable --now mullion-overlay.service >/dev/null 2>&1 || true
rm -f "$UNIT_DIR/mullion-overlay.service"
systemctl --user daemon-reload >/dev/null 2>&1 || true

echo "==> Removing installed binaries..."
rm -f "$BIN_DIR/mullion-overlay" "$BIN_DIR/mullion-load"
rm -rf "$LIB_DIR"

echo "==> Cleaning Hyprland autostart hook..."
if [[ -f "$HOME/.config/hypr/autostart.lua" ]]; then
  sed -i '/^-- mullion:begin$/,/^-- mullion:end$/d' "$HOME/.config/hypr/autostart.lua"
fi
if [[ -f "$HOME/.config/hypr/hyprland.conf" ]]; then
  sed -i '/^# mullion:begin$/,/^# mullion:end$/d' "$HOME/.config/hypr/hyprland.conf"
fi

echo "mullion cleanly uninstalled."
