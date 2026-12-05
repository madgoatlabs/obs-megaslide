#!/usr/bin/env bash
# Install the built plugin into OBS on macOS.
#
# Why this exists: the project tree lives under Dropbox, whose file provider
# strips the code signature when the .plugin bundle is copied. OBS (hardened
# runtime) then refuses to dlopen it ("unsigned library"). So after copying we
# clear xattrs and re-sign ad-hoc at the destination (which is outside Dropbox).
# OBS ships with the com.apple.security.cs.disable-library-validation entitlement,
# so an ad-hoc signature is sufficient for local use.
set -euo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$HERE/build_macos/rundir/RelWithDebInfo/obs-megaslide.plugin"
DST="$HOME/Library/Application Support/obs-studio/plugins"

if [ ! -d "$SRC" ]; then
    echo "error: build first -- $SRC not found" >&2
    echo "  cmake --preset macos && cmake --build --preset macos" >&2
    exit 1
fi

mkdir -p "$DST"
rm -rf "$DST/obs-megaslide.plugin"
cp -R "$SRC" "$DST/"
xattr -cr "$DST/obs-megaslide.plugin"
codesign --force --deep --sign - "$DST/obs-megaslide.plugin"
codesign --verify --deep "$DST/obs-megaslide.plugin" && echo "installed + signed: $DST/obs-megaslide.plugin"
echo "Fully quit OBS (Cmd-Q) and relaunch to load it."
