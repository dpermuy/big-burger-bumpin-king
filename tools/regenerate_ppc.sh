#!/bin/sh
# Regenerates private/ppc (git-ignored) from private/default.xex.
#
# Everything the build needs on top of plain XenonRecomp output is applied
# here, so nothing has to be edited by hand in private/ppc:
#   - jump tables XenonAnalyse misses  (tools/find_unbounded_switches.cpp)
#   - our changes to the PPC runtime header (patches/ppc_context.patch)
#   - instructions XenonRecomp skips    (tools/patch_recompiled.py)
#
# Only the files whose content changed are rewritten, so an unchanged input does
# not trigger a rebuild.
set -eu

cd "$(dirname "$0")/.."
BUILD=${BUILD_DIR:-build}
RECOMP=$BUILD/thirdparty/XenonRecomp
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

cmake -S . -B "$BUILD" > /dev/null
cmake --build "$BUILD" --target XenonAnalyse XenonRecomp FindUnboundedSwitches

"$RECOMP/XenonAnalyse/XenonAnalyse" private/default.xex private/switch_tables.toml
"$BUILD/tools/FindUnboundedSwitches" private/default.xex private/switch_tables.toml

cp thirdparty/XenonRecomp/XenonUtils/ppc_context.h "$TMP/ppc_context.h"
patch -s "$TMP/ppc_context.h" patches/ppc_context.patch

# Config paths are relative to the config file, so generate next to private/ppc.
RAW=private/ppc_raw
CONFIG=config/.regenerate.toml
trap 'rm -rf "$TMP" "$RAW" "$CONFIG"' EXIT
mkdir -p "$RAW"
sed 's#"../private/ppc"#"../private/ppc_raw"#' config/BigBumpin.toml > "$CONFIG"
"$RECOMP/XenonRecomp/XenonRecomp" "$CONFIG" "$TMP/ppc_context.h" > private/recompile.log

echo "Switch cases outside their function: $(grep -c 'Switch case at' private/recompile.log || true)"
python3 tools/patch_recompiled.py "$RAW" private/ppc private/recompile.log
