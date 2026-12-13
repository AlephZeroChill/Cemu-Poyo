#!/usr/bin/env bash
set -euo pipefail

# Sync pinned BrawlOnline.net vendored libraries into dependencies/brawlonline/ and dependencies/gekkonet/.
# Usage: ./dependencies/brawlonline/sync_from_brawlonline.sh /path/to/brawlonline.net

SRC="${1:?usage: $0 <path-to-brawlonline.net>}"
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

echo "Synced enet + picojson from $SRC ($BRANCH @ $COMMIT)"
echo "Remember to update dependencies/brawlonline/PINNED.json if bumping the pinned commit."
