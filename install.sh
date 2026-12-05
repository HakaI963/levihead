#!/usr/bin/env bash
# LeviHead installer for an AI agent host / rooted Android chroot.
# Usage:
#   git clone https://github.com/HakaI963/levihead.git ~/levihead
#   cd ~/levihead && ./install.sh
# or:
#   curl -fsSL https://raw.githubusercontent.com/HakaI963/levihead/main/install.sh | bash
set -euo pipefail

REPO_URL="${LEVIHEAD_REPO:-https://github.com/HakaI963/levihead.git}"
DEST="${LEVIHEAD_DIR:-$HOME/levihead}"
SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd 2>/dev/null || pwd)"

if [ ! -f "$SRC_DIR/levihead.py" ]; then
  echo "==> fetching LeviHead into $DEST"
  rm -rf "$DEST"
  git clone --depth 1 "$REPO_URL" "$DEST"
  exec bash "$DEST/install.sh"
fi

echo "==> LeviHead install from $SRC_DIR"
python3 - <<'PY'
import sys
if sys.version_info < (3, 9):
    raise SystemExit("Python 3.9+ is required")
print("python", sys.version.split()[0])
PY

if ! python3 -c 'import PIL' >/dev/null 2>&1; then
  echo "==> installing Pillow (terminal live view)"
  python3 -m pip install --user --quiet pillow || \
    echo "    pillow install skipped; MCP/control still works"
fi

BIN="$HOME/.local/bin"
mkdir -p "$BIN"
cat > "$BIN/levihead" <<EOF
#!/bin/sh
exec python3 "$SRC_DIR/levihead.py" "\$@"
EOF
chmod +x "$BIN/levihead"
echo "==> installed $BIN/levihead"

# Skill + agent context for OpenCode / compatible agents.
mkdir -p "$HOME/.opencode/skills/levihead" "$HOME/.opencode/agents" "$HOME/.opencode/agent"
cp "$SRC_DIR/SKILL.md" "$HOME/.opencode/skills/levihead/SKILL.md"
cp "$SRC_DIR/agents/levihead.md" "$HOME/.opencode/agents/levihead.md"
cp "$SRC_DIR/agents/levihead.md" "$HOME/.opencode/agent/levihead.md"
if [ ! -f "$HOME/AGENTS.md" ]; then
  cp "$SRC_DIR/AGENTS.md" "$HOME/AGENTS.md"
else
  echo "==> $HOME/AGENTS.md exists; LeviHead context is in ~/.opencode/agents/levihead.md"
fi
echo "==> installed the levihead skill and agent"

# OpenCode MCP server registration (merge, never clobber other servers).
if [ -d "$HOME/.config/opencode" ] || command -v opencode >/dev/null 2>&1; then
  mkdir -p "$HOME/.config/opencode"
  python3 - "$SRC_DIR" <<'PY'
import json, os, shutil, sys, time
src = sys.argv[1]
p = os.path.expanduser("~/.config/opencode/opencode.json")
cfg = {}
if os.path.exists(p):
    shutil.copy2(p, p + ".bak-levihead-" + time.strftime("%Y%m%d-%H%M%S"))
    try:
        cfg = json.load(open(p))
    except Exception:
        cfg = {}
cfg.setdefault("$schema", "https://opencode.ai/config.json")
servers = cfg.setdefault("mcp", {}).setdefault("servers", {})
servers["levihead"] = {
    "type": "local",
    "command": ["python3", os.path.join(src, "levihead", "mcp_server.py")],
    "enabled": True,
}
with open(p, "w") as f:
    json.dump(cfg, f, indent=2)
    f.write("\n")
print("==> registered OpenCode MCP server: levihead")
PY
fi

# Generic MCP config for other clients.
mkdir -p "$HOME/.levihead"
cat > "$HOME/.levihead/mcp.json" <<EOF
{
  "mcpServers": {
    "levihead": {
      "command": "python3",
      "args": ["$SRC_DIR/levihead/mcp_server.py"]
    }
  }
}
EOF
echo "==> generic MCP config: $HOME/.levihead/mcp.json"

# Rooted Android side: install APK + LeviForge permanent native host.
if [ "${LEVIHEAD_SKIP_ANDROID:-0}" != "1" ] && [ -d /proc/1/root ] && command -v sudo >/dev/null 2>&1; then
  APK="$SRC_DIR/dist/LeviHead-v1.1.apk"
  PACK="$SRC_DIR/packs/LeviForge-2.0.0-arm64-v8a.levipack"
  if sudo -n true 2>/dev/null; then
    if [ -f "$APK" ]; then
      echo "==> installing LeviHead display APK"
      sudo -n cp "$APK" /proc/1/root/data/local/tmp/LeviHead.apk
      sudo -n chroot /proc/1/root /system/bin/sh -c \
        'pm install -r /data/local/tmp/LeviHead.apk' || \
        echo "    APK install skipped (already installed / signature mismatch)"
    fi
    if [ -f "$PACK" ]; then
      echo "==> installing LeviForge native host (only enabled mod)"
      sudo -n cp "$PACK" /proc/1/root/data/local/tmp/LeviForge.levipack
      sudo -n chroot /proc/1/root /system/bin/sh -c '
        M=/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods
        rm -rf "$M/LeviControl" "$M/LeviForge"; mkdir -p "$M/LeviForge/config"
        unzip -o -q /data/local/tmp/LeviForge.levipack -d /data/local/tmp/levihead-install
        cp -r /data/local/tmp/levihead-install/LeviForge/. "$M/LeviForge"/
        # Physically quarantine every other pack; never auto-enable them.
        mkdir -p "${M}_disabled"
        for d in "$M"/*; do
          [ -d "$d" ] || continue
          n=$(basename "$d")
          [ "$n" = "LeviForge" ] && continue
          rm -rf "${M}_disabled/$n"
          mv "$d" "${M}_disabled/$n" 2>/dev/null || true
        done
        printf "[{\"name\":\"LeviForge\",\"enabled\":true,\"order\":0}]\n" > "$M/mods_config.json"
        am start-foreground-service -n dev.levihead.terminal/.HeadlessService >/dev/null 2>&1 || true
      ' || echo "    LeviForge mod install skipped"
    fi
  fi
fi

cat <<EOF

LeviForge installed.

Try:
  levihead --mode world-enter --world "My World"
  python3 "$SRC_DIR/leviforge/mcp_server.py"   # stdio forge_* MCP
  python3 -m leviforge.preview convert my.jar out/
  python3 -m leviforge.export export project out.levipack

MCP config for any AI client:
  $(printf '%s' "$HOME/.levihead/mcp.json")
  "$SRC_DIR/leviforge/mcp.json.example"

OpenCode: levihead and leviforge MCP servers/skills are installed.
Use forge_* tools with exact schemas; verify with forge_status and screenshots.
EOF
