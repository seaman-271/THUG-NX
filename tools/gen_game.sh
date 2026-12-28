#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# gen_game.sh DISC: makes the C++ code of the game from your own disc image, into out/generated.
#   DISC   Tony Hawk's Underground, USA (GTDE52), .iso or .rvz
# Needs git and cargo the first time, to build fepor-recomp in reference/.
# FEPOR_RECOMP: use this fepor-recomp program instead.
set -euo pipefail
cd "$(dirname "$0")/.."
COMMIT=a95fa20f4b5bc9f940b438731de314ff0563d3cd   # fepor-recomp 0.3.5
SHA1=4a908d610ced6d37a2cf53b05457539a93fc65f1     # main.dol, revision 0
[ $# = 1 ] && [ -e "$1" ] || { echo "usage: tools/gen_game.sh game.iso (or .rvz)" >&2; exit 2; }

R=reference/fepor-recomp
if [ ! -d $R ]; then
    git clone https://github.com/haegemonia76/fepor-recomp $R
    git -C $R -c advice.detachedHead=false checkout $COMMIT
fi
TOOL=${FEPOR_RECOMP:-$R/target/release/fepor-recomp}
[ -x "$TOOL" ] || (cd $R && CARGO_TARGET_DIR=target cargo build --release -p fepor-recomp)

echo "== reading the disc"
"$TOOL" -c thug.toml --disc "$1" --output out extract
echo "$SHA1  out/sys/main.dol" | sha1sum -c - || { echo "This is not the USA version, revision 0. The port needs that one." >&2; exit 1; }

echo "== generating"
mkdir -p build/dol/sys build/dol/files
cp out/sys/* build/dol/sys/
python3 tools/split_dol.py out/sys/main.dol build/dol/sys/main.dol
rm -rf out/generated
"$TOOL" -c thug.toml --disc build/dol --output out generate --runtime-dir $R/runtime
python3 tools/patch_units.py names out/generated
echo "done: now run  make -C switch game"
