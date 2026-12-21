#!/usr/bin/env bash
set -euo pipefail

# Sync pinned BrawlOnline.net vendored libraries into dependencies/brawlonline/.
# Usage: ./dependencies/brawlonline/sync_from_brawlonline.sh /path/to/brawlonline.net [--with-core]

SRC="${1:?usage: $0 <path-to-brawlonline.net> [--with-core]}"
WITH_CORE="${2:-}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
DST="$ROOT/dependencies/brawlonline"

if [[ ! -d "$SRC/dolphin/Externals/enet" ]]; then
  echo "error: $SRC does not look like a brawlonline.net checkout" >&2
  exit 1
fi

COMMIT="$(git -C "$SRC" rev-parse HEAD)"
BRANCH="$(git -C "$SRC" rev-parse --abbrev-ref HEAD)"

rm -rf "$DST/enet" "$DST/picojson"
cp -a "$SRC/dolphin/Externals/enet" "$DST/enet"
cp -a "$SRC/dolphin/Externals/picojson" "$DST/picojson"
rm -rf "$DST/enet/.git" "$DST/enet/enet/.git" "$DST/picojson/.git"

if [[ "$WITH_CORE" == "--with-core" && -d "$SRC/core/standalone" ]]; then
  rm -rf "$DST/core_vendor"
  mkdir -p "$DST/core_vendor/dolphin"
  cp -a "$SRC/core" "$DST/core_vendor/core"
  cp -a "$SRC/dolphin/Source" "$DST/core_vendor/dolphin/Source"
  cp -a "$SRC/dolphin/Externals" "$DST/core_vendor/dolphin/Externals"
  find "$DST/core_vendor" -name ".git" -exec rm -rf {} + 2>/dev/null || true
  echo "Synced enet + picojson + core_vendor from $SRC ($BRANCH @ $COMMIT)"
else
  echo "Synced enet + picojson from $SRC ($BRANCH @ $COMMIT)"
fi
echo "Remember to update dependencies/brawlonline/PINNED.json if bumping the pinned commit."
