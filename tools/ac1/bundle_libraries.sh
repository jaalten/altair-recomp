#!/bin/bash
# Copies the Homebrew libraries an app uses (FFmpeg and what it needs) into its
# Contents/Frameworks and points the app at them, so that the app keeps working
# after a `brew upgrade` or without Homebrew. Signs the app again (ad hoc).
#
#   tools/ac1/bundle_libraries.sh PATH/Game.app
set -euo pipefail
app=$1
frameworks="$app/Contents/Frameworks"
exe=$(ls "$app"/Contents/MacOS/*)
mkdir -p "$frameworks"

# The libraries FILE names that are not the system's.
outside() { otool -L "$1" | tail -n +2 | awk '{print $1}' | grep -vE '^(/usr/lib/|/System/)' || true; }

# The file on disk for the name NAME in a library that came from folder FROM.
locate() {
    case "$1" in
        @rpath/*|@loader_path/*) echo "$2/${1#*/}" ;;
        *) echo "$1" ;;
    esac
}

fix() { # FILE FROM PREFIX: bundles what FILE uses, and names it PREFIX/<library>
    local name source base
    outside "$1" | while read -r name; do
        base=$(basename "$name")
        source=$(locate "$name" "$2")
        [ "$base" = "$(basename "$1")" ] && continue
        if [ ! -f "$frameworks/$base" ]; then
            [ -f "$source" ] || { echo "cannot find $name, used by $(basename "$1")" >&2; exit 1; }
            source=$(realpath "$source")
            cp "$source" "$frameworks/$base"
            chmod u+w "$frameworks/$base"
            install_name_tool -id "@rpath/$base" "$frameworks/$base" 2>/dev/null
            fix "$frameworks/$base" "$(dirname "$source")" "@loader_path"
        fi
        install_name_tool -change "$name" "$3/$base" "$1" 2>/dev/null
    done
}

fix "$exe" "$(dirname "$exe")" "@executable_path/../Frameworks"
for f in "$frameworks"/*.dylib; do codesign --force --sign - "$f" 2>/dev/null; done
codesign --force --sign - "$app" 2>/dev/null
codesign --verify --strict --deep "$app"
for f in "$exe" "$frameworks"/*.dylib; do
    if otool -L "$f" | tail -n +2 | grep -qE '/opt/homebrew|/usr/local'; then
        echo "$f still uses a library outside the app" >&2; exit 1
    fi
done
