#!/usr/bin/env bash
# Builds the Linux release file and its checksum into dist/ (the self-updater looks for these names):
#   dist/AnyWheel-linux-x86_64  and  dist/AnyWheel-linux-x86_64.sha256
# Upload both to the GitHub release (tools/release.ps1 -Publish creates it), e.g.:
#   gh release upload vX.Y.Z dist/AnyWheel-linux-x86_64 dist/AnyWheel-linux-x86_64.sha256
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"
"$repo/linux/install.sh" --build-only
mkdir -p "$repo/dist"
cp "$repo/linux/build/AnyWheel" "$repo/dist/AnyWheel-linux-x86_64"
strip "$repo/dist/AnyWheel-linux-x86_64" 2>/dev/null || true
(cd "$repo/dist" && sha256sum AnyWheel-linux-x86_64 > AnyWheel-linux-x86_64.sha256)
ls -l "$repo/dist"/AnyWheel-linux-x86_64*
