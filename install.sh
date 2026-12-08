#!/usr/bin/env bash
# LeviHead installer for an AI agent host / rooted Android chroot.
# Usage:
#   git clone https://github.com/HakaI963/levihead.git ~/levihead
#   cd ~/levihead && ./install.sh
# or:
#   curl -fsSL https://raw.githubusercontent.com/HakaI963/levihead/main/install.sh | bash
#
# Installs: CLI shim, agent skill/context, the levihead MCP server, and
# the display APK if dist/LeviHead-v1.1.apk is present (built by GitHub
# Actions — download it from the workflow artifact or a v* release).
# No mod is installed, removed or auto-enabled by this script.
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
print("python", sys.version.split()[0], "(core is standard-library only)")
PY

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

# Rooted Android side: install the display APK if one is present.
# The APK is built by GitHub Actions (workflow artifact / v* release);
# this repo commits no prebuilt APK. Existing mods are left untouched.
APK="$SRC_DIR/dist/LeviHead-v1.1.apk"
if [ "${LEVIHEAD_SKIP_ANDROID:-0}" != "1" ] && [ -d /proc/1/root ] && command -v sudo >/dev/null 2>&1; then
  if [ -f "$APK" ] && sudo -n true 2>/dev/null; then
    echo "==> installing LeviHead display APK"
    sudo -n cp "$APK" /proc/1/root/data/local/tmp/LeviHead.apk
    sudo -n chroot /proc/1/root /system/bin/sh -c \
      'pm install -r /data/local/tmp/LeviHead.apk;
       am start-foreground-service -n dev.levihead.terminal/.HeadlessService >/dev/null 2>&1 || true' || \
      echo "    APK install skipped (already installed / signature mismatch)"
  else
    echo "==> no dist/LeviHead-v1.1.apk — download it from the GitHub Actions"
    echo "    artifact or a v* release, put it in dist/, and re-run install.sh"
  fi
fi

cat <<EOF

LeviHead installed (virtual display + MCP only; no mod bundled).

Try:
  levihead --mode doctor
  levihead --mode world-enter --world "My World"
  python3 "$SRC_DIR/scripts/smoke_test.py"

MCP config for any AI client: $HOME/.levihead/mcp.json
EOF
