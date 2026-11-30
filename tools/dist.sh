#!/bin/bash
# Builds the ready-to-run amgi folder for an Apple Silicon Mac and zips it: make dist.
#
#   build/dist/amgi-macos-arm64/       amgi (build/dist/amgi: sqlite, OpenSSL and ICU linked in), the page,
#                                      the icons, the Anki add-ons and card files, the starter deck, the notices
#   build/dist/amgi-macos-arm64.zip    that folder, as people download it
#
# Signing and notarizing, so a download runs with no xattr step: set DIST_SIGN to a "Developer ID Application" identity
# (security find-identity -v -p codesigning), and ASC_KEY_ID and ASC_ISSUER_ID (the App Store Connect API key, its .p8
# at ASC_KEY_PATH or ~/.appstoreconnect/private_keys/AuthKey_<id>.p8) to have Apple notarize the signed binary.
# The values come from the environment only, never from this script or the repository.
#
# The binary finds the page beside itself (server/cli/amgi.c, find_self), so the folder runs from anywhere,
# and keeps its pid file, its log and an optional .env.local there too.
# It refuses a binary that loads anything but macOS's own libSystem and libc++: that is the whole point.
set -euo pipefail
cd "$(dirname "$0")/.."

name=amgi-macos-arm64
out=build/dist
stage=$out/$name

[ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ] || { echo "dist: builds on an Apple Silicon Mac" >&2; exit 1; }

make -s build
make -s -C server build/dist/amgi

loads=$(otool -L server/build/dist/amgi | tail -n +2 | awk '{print $1}')
for lib in $loads; do
    case $lib in
        /usr/lib/libSystem.B.dylib | /usr/lib/libc++.1.dylib) ;;
        *) echo "dist: server/build/dist/amgi loads $lib, which a Mac without Homebrew does not have" >&2; exit 1 ;;
    esac
done
macos=$(vtool -show-build server/build/dist/amgi | awk '$1 == "minos" {print $2}')

rm -rf "$stage" "$out/$name.zip"
mkdir -p "$stage/ui/out" "$stage/anki"
cp server/build/dist/amgi "$stage/amgi"
cp ui/out/index.html ui/out/app.wasm ui/out/app.css "$stage/ui/out/"
cp -R public "$stage/public"
for dir in addon notetype media starter; do
    cp -R "anki/$dir" "$stage/anki/$dir"
done
find "$stage" \( -name __pycache__ -o -name .DS_Store \) -prune -exec rm -rf {} +
cp LICENSE THIRD_PARTY_NOTICES.md "$stage/"

cat > "$stage/README.txt" <<EOF
amgi for an Apple Silicon Mac (macOS $macos or later)

1. Unzip this folder and open Terminal in it.
2. xattr -dr com.apple.quarantine .
3. ./amgi up
4. Open http://127.0.0.1:3000

Anki must be installed and opened once first, then closed while amgi writes to it.
To make your own cards, put GEMINI_API_KEY=your-key in a file named .env.local in this folder, then ./amgi down and ./amgi up.
Get a key at aistudio.google.com/apikey.
./amgi down stops it; ./amgi help lists everything else.
EOF

if [ -n "${DIST_SIGN:-}" ]; then
    # The hardened runtime and a secure timestamp are what notarization asks of a Developer ID binary.
    codesign --force --options runtime --timestamp --sign "$DIST_SIGN" "$stage/amgi"
    codesign --verify --strict "$stage/amgi"
    if [ -n "${ASC_KEY_ID:-}" ] && [ -n "${ASC_ISSUER_ID:-}" ]; then
        key=${ASC_KEY_PATH:-$HOME/.appstoreconnect/private_keys/AuthKey_$ASC_KEY_ID.p8}
        ditto -c -k "$stage/amgi" "$out/notarize.zip"
        # A bare binary cannot carry a stapled ticket; Gatekeeper looks the notarization up online on first run.
        xcrun notarytool submit "$out/notarize.zip" --key "$key" --key-id "$ASC_KEY_ID" --issuer "$ASC_ISSUER_ID" --wait \
            | tee "$out/notarize.log"
        rm -f "$out/notarize.zip"
        grep -q 'status: Accepted' "$out/notarize.log" || { echo "dist: notarization was not accepted ($out/notarize.log)" >&2; exit 1; }
    fi
    sed -i '' '/xattr -dr com.apple.quarantine/d; s/^3\. /2. /; s/^4\. /3. /' "$stage/README.txt"
fi

(cd "$out" && ditto -c -k --keepParent "$name" "$name.zip")
echo "dist: $out/$name.zip ($(du -h "$out/$name.zip" | cut -f1), macOS $macos or later)"
