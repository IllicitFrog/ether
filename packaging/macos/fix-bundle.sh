#!/usr/bin/env bash
# Copy the non-Qt Homebrew dylibs the tray links (openssl, zstd, boost_json
# and any other libboost_* it pulls in) into the app bundle's Frameworks and
# rewrite every absolute /opt/homebrew reference to @rpath — macdeployqt only
# knows Qt's own binaries. Run AFTER macdeployqt, BEFORE codesigning:
#   fix-bundle.sh "Ether Tray.app"
set -euo pipefail

app=$1
bin="$app/Contents/MacOS/ether_tray"
frameworks="$app/Contents/Frameworks"
mkdir -p "$frameworks"

# Every Homebrew dylib reachable from the main binary (direct or via the
# copies below); Qt and system frameworks are macdeployqt's job.
collect() {
  local target=$1
  otool -L "$target" | awk '/^\t/ {print $1}' | while read -r dep; do
    case $dep in
      /opt/homebrew/*|/usr/local/*)
        name=${dep##*/}
        if [[ ! -f "$frameworks/$name" ]]; then
          cp "$dep" "$frameworks/$name"
          chmod 644 "$frameworks/$name"
        fi
        install_name_tool -change "$dep" "@rpath/$name" "$target"
        collect "$frameworks/$name" # follow the copy's own brew references
        ;;
    esac
  done
}

collect "$bin"

# The copies must reference each other via @rpath too (install_name_tool above
# fixed the references FROM the binary chain, not inside the copied files).
for lib in "$frameworks"/*.dylib; do
  install_name_tool -id "@rpath/${lib##*/}" "$lib"
  otool -L "$lib" | awk '/^\t/ {print $1}' | while read -r dep; do
    case $dep in
      /opt/homebrew/*|/usr/local/*)
        name=${dep##*/}
        [[ -f "$frameworks/$name" ]] && \
          install_name_tool -change "$dep" "@rpath/$name" "$lib" || true
        ;;
    esac
  done
done

# Ad-hoc signature so the bundle launches locally; a Developer ID sign for
# notarization replaces this in a future release pipeline.
codesign --force --deep --sign - "$app"
