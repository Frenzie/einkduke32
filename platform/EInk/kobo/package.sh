#!/usr/bin/env bash
# Cross-compiles EDuke32 for e-readers and packages it for Kobo:
#
#   $DIST/eduke32-<version>-kobo.zip
#
# The archive is extracted at the top of the reader's storage. It holds the game in
# .adds/eduke32/ and a NickelMenu entry in .adds/nm/eduke32.
#
# Usage: platform/EInk/kobo/package.sh [--skip-build] [make arguments]
#
# --skip-build packages the eduke32.eink that is already there. DIST is the top of the
# repository unless set, and the version "r" and the number of commits unless
# EDUKE32_VERSION is set. See platform/einkbuild.sh for the build itself.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
VERSION="${EDUKE32_VERSION:-r$(git -C "$ROOT" rev-list --count HEAD 2>/dev/null || echo 0)}"
DIST="${DIST:-$ROOT}"

if [ "${1:-}" = --skip-build ]; then
  shift
else
  "$ROOT/platform/einkbuild.sh" "$@"
fi

STAGE="$ROOT/.eink/package/kobo"
APP="$STAGE/.adds/eduke32"
rm -rf "$STAGE"
install -Dm755 "$ROOT/eduke32.eink" "$APP/eduke32"
install -Dm755 "$HERE/eduke32.sh" "$APP/eduke32.sh"
install -Dm644 "$HERE/nickelmenu" "$STAGE/.adds/nm/eduke32"
install -m644 "$HERE/../notes.txt" "$ROOT/package/common/buildlic.txt" "$ROOT/package/common/gpl-2.0.txt" "$APP"

mkdir -p "$DIST"
OUT="$DIST/eduke32-$VERSION-kobo.zip"
rm -f "$OUT"
(cd "$STAGE" && zip -qrX "$OUT" .adds)
echo "==> $OUT"
