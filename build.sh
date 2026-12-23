#!/bin/sh
# Builds Folix.app, bundles Qt into it, signs it locally and installs it into /Applications.
set -e
cd "$(dirname "$0")"

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/opt/homebrew
cmake --build build

rm -rf dist
mkdir -p dist
cp -R build/Folix.app dist/
/opt/homebrew/opt/qtbase/bin/macdeployqt dist/Folix.app -always-overwrite
# SVG icon engine is not used and its QtSvg dependency lives outside qtbase
rm -rf dist/Folix.app/Contents/PlugIns/iconengines

# Hardened runtime: macOS refuses DYLD_* injection, so other programs cant borrow Folix permissions
# A local certificate (made by Snifix's build.sh) for the copy that goes to GitHub: no personal data in it.
IDENTITY=$(security find-identity -p codesigning 2>/dev/null | awk 'index($0, "\"Snifix Local Signing\"") { print $2; exit }')
# Only the program itself needs it: macOS checks libraries signed this way twice as long on the first launch.
codesign --force --deep --options runtime --entitlements Folix.entitlements --sign - dist/Folix.app
codesign --force --options runtime --entitlements Folix.entitlements --sign "${IDENTITY:--}" dist/Folix.app
rm -rf /Applications/Folix.app
cp -R dist/Folix.app /Applications/
xattr -dr com.apple.quarantine /Applications/Folix.app 2>/dev/null || true
# The copy on this Mac is signed with the developer's Apple certificate: the Keychain ties access to the Apple
# team, so no new build asks for a password. Any other signature is tied to one build and asks after each.
# The certificate holds the developer's name, so this copy must never be published.
DEVELOPER=$(security find-identity -v -p codesigning 2>/dev/null | awk '/"Apple Development/ { print $2; exit }')
[ -z "$DEVELOPER" ] || codesign --force --options runtime --entitlements Folix.entitlements --sign "$DEVELOPER" /Applications/Folix.app
echo "Installed /Applications/Folix.app"

# Disk image for GitHub Releases: Folix.app plus a shortcut to Applications
VERSION=$(sed -n 's/^project(Folix VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
rm -rf dist/dmg "dist/Folix-$VERSION.dmg"
mkdir -p dist/dmg
cp -R dist/Folix.app dist/dmg/
ln -s /Applications dist/dmg/Applications
hdiutil create -quiet -volname "Folix $VERSION" -srcfolder dist/dmg -ov -format UDZO "dist/Folix-$VERSION.dmg"
rm -rf dist/dmg
echo "Disk image dist/Folix-$VERSION.dmg"
