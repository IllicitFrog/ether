#!/usr/bin/env bash
# Pulls the draw.io webapp into external/drawio (gitignored shallow sparse
# clone at the upstream dev tip) and places the static editor + LICENSE into
# apps/web/dist/drawio, which etherd serves at /diagrams. Runs as part of the
# web build (npm run build); a fresh checkout fetches on first use.
#
#   scripts/sync-drawio.sh
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
src=$root/external/drawio
webapp=$src/src/main/webapp
dist=$root/apps/web/dist/drawio

if [ -d "$src/.git" ]; then
  git -C "$src" fetch --depth 1 origin dev
  git -C "$src" reset --hard FETCH_HEAD
else
  rm -rf "$src"
  git clone --depth 1 --filter=blob:none --sparse \
    https://github.com/jgraph/drawio.git "$src"
fi
# --no-cone: LICENSE is a single file and cone mode only takes directories
git -C "$src" sparse-checkout set --no-cone '/src/main/webapp/*' '/LICENSE'

rm -rf "$dist"
mkdir -p "$dist"
cp -R "$webapp"/. "$dist"/
cp "$src/LICENSE" "$dist/LICENSE"
echo "drawio webapp placed in $dist"
