#!/bin/bash
# Builds Assassin's Creed for this Mac from your own copy of the game and puts
# it in /Applications. Run it again after a `git pull` to update: the app is
# replaced only once the new one works, and your saves are left alone.
#
#   ./install.sh                  the game is in Application Support already
#   ./install.sh "/path/to/game"  copies the game there first
#   ./install.sh --test           a test build next to the installed game: an app
#                                 of its own, with a copy of your saves
#
# Settings of your own go in local.env (not in the repository), as shell lines:
#   ALTAIR_BUILD_DIR=...   where to build (default ~/Library/Caches/altair-recomp)
#   ALTAIR_PROFILE=...     a speed profile you recorded, instead of the shared one
#   ALTAIR_JOBS=...        compilers at a time (default: this Mac's cores)
#   ALTAIR_APPS_DIR=...    where the app goes (default /Applications)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)

step() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
die() { printf '\n\033[31mStopped:\033[0m %s\n' "$*" >&2; exit 1; }

test_build=
game_from=
for a in "$@"; do
    case "$a" in
        --test) test_build=1 ;;
        -h|--help) sed -n '2,17s/^# \{0,1\}//p' "$0"; exit 0 ;;
        -*) die "unknown option $a" ;;
        *) game_from=$a ;;
    esac
done
[ -f "$here/local.env" ] && . "$here/local.env"

support="$HOME/Library/Application Support/Altair Recomp"
game="$support/game"
exe_name=AssassinsCreed_Dx9.exe
exe_sha1=a9ea476e70f076709cca59a802e26ec894432120  # Steam's Director's Cut, 1.02
build=${ALTAIR_BUILD_DIR:-$HOME/Library/Caches/altair-recomp}
profile=${ALTAIR_PROFILE:-$here/games/ac1/profile.proftext}
jobs=${ALTAIR_JOBS:-$(sysctl -n hw.ncpu)}
if [ -n "$test_build" ]; then
    title="Assassin's Creed (test)" name="Altair Recomp Test" id=io.github.jaalten.altair-recomp.test
    app="$build/$title.app"
else
    title="Assassin's Creed" name="Altair Recomp" id=io.github.jaalten.altair-recomp
    app="${ALTAIR_APPS_DIR:-/Applications}/$title.app"
fi
data="$HOME/Library/Application Support/$name"

# ---- What this Mac needs ----
[ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ] || die "this needs a Mac with Apple silicon (M1 or newer)."
[ "$(sw_vers -productVersion | cut -d. -f1)" -ge 15 ] || die "this needs macOS 15 or newer."
case "$build" in *" "*) die "the build folder cannot have a space in its path: set ALTAIR_BUILD_DIR in local.env." ;; esac
xcrun --find swiftc >/dev/null 2>&1 || die "install Apple's Command Line Tools first: xcode-select --install"
command -v brew >/dev/null || die "install Homebrew first: https://brew.sh"
missing=
for p in cmake zydis ffmpeg pkgconf; do brew list --versions "$p" >/dev/null 2>&1 || missing="$missing $p"; done
if [ -n "$missing" ]; then
    step "Build tools:$missing"
    brew install $missing
fi
[ -f "$profile" ] || die "no speed profile at $profile"

is_running() { pgrep -f "^$(printf %s "$app/Contents/MacOS/" | sed 's/[().]/\\&/g')" >/dev/null; }
! is_running || die "$title is running. Quit it and try again."

# ---- The game ----
check_version() {
    [ "$(shasum "$1" | cut -d' ' -f1)" = "$exe_sha1" ] ||
        die "$exe_name is another version than the one this was made for (Steam's Director's Cut Edition)."
}
if [ -n "$game_from" ]; then
    [ -f "$game_from/$exe_name" ] || die "no $exe_name in $game_from"
    check_version "$game_from/$exe_name"
    [ ! -e "$game" ] || die "there already is a game in $game. Run ./install.sh without a folder, or move that one away first."
    step "Copying the game to Application Support"
    mkdir -p "$support"
    rm -rf "$game.partial"
    cp -cR "$game_from" "$game.partial" 2>/dev/null || { rm -rf "$game.partial"; cp -R "$game_from" "$game.partial"; }
    mv "$game.partial" "$game"
fi
[ -f "$game/$exe_name" ] || die "the game is not there yet: download it to
  $game
(see the README), or give its folder: ./install.sh \"/path/to/game\""
check_version "$game/$exe_name"

# ---- The build ----
mkdir -p "$build"
free=$(df -g "$build" | awk 'NR==2 {print $4}')
[ -d "$build/cmake" ] || [ "$free" -ge 5 ] || die "building needs about 5 GB of free space, and there is $free GB."
version=$(git -C "$here" log -1 --format=%cd --date=format:%Y.%m.%d 2>/dev/null || date +%Y.%m.%d)
xcrun llvm-profdata merge "$profile" -o "$build/new.profdata"
cmp -s "$build/new.profdata" "$build/ac1.profdata" || mv "$build/new.profdata" "$build/ac1.profdata"
# Link-time optimization and the profile, for the game's code and the port's.
speed="-O2 -flto=thin -fprofile-instr-use=$build/ac1.profdata -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled"
# CMake refuses a build folder that belongs to another copy of the project.
built_from=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$build/cmake/CMakeCache.txt" 2>/dev/null || true)
if [ -n "$built_from" ] && [ ! "$built_from" -ef "$here" ]; then rm -rf "$build/cmake"; fi
step "Building $title $version (5 to 20 minutes the first time)"
cmake -S "$here" -B "$build/cmake" -DCMAKE_BUILD_TYPE= \
    -DSCIMITAR_FULL_IMAGE=ON -DSCIMITAR_GAMES=ac1 "-DAC1_EXE=$game/$exe_name" \
    "-DCMAKE_CXX_FLAGS=$speed" "-DCMAKE_OBJCXX_FLAGS=$speed" "-DSCIMITAR_AC1_GEN_OPT=$speed" \
    "-DCMAKE_EXE_LINKER_FLAGS=-flto=thin -Wl,-cache_path_lto,$build/lto-cache" \
    "-DSCIMITAR_ac1_TITLE=$title" "-DSCIMITAR_ac1_NAME=$name" \
    "-DSCIMITAR_ac1_BUNDLE_ID=$id" "-DSCIMITAR_ac1_VERSION=$version" > "$build/build.log" 2>&1 ||
    die "preparing the build failed; see $build/build.log"
cmake --build "$build/cmake" --target ac1 -j "$jobs" 2>&1 | tee -a "$build/build.log" |
    { grep --line-buffered -E '^\[|error:' || true; } ||
    die "the build failed; see $build/build.log"
new="$build/cmake/AC1.app"
"$here/tools/ac1/bundle_libraries.sh" "$new"

# ---- A short run, without a window or sound, before anything is replaced ----
step "Trying the new build"
trial="$build/trial"
rm -rf "$trial"
mkdir -p "$trial"
env SCIMITAR_HIDDEN=1 SCIMITAR_MUTE=1 SCIMITAR_SUPPORT_DIR="$trial/saves" SCIMITAR_FPS_LOG="$trial/frames.txt" \
    AC1_EXE="$game/$exe_name" "$new/Contents/MacOS/ac1" > "$trial/log.txt" 2>&1 &
pid=$!
trap 'kill $pid 2>/dev/null || true' EXIT
for _ in $(seq 90); do
    [ "$(cat "$trial/frames.txt" 2>/dev/null | wc -l)" -ge 2 ] && break
    kill -0 $pid 2>/dev/null || break
    sleep 1
done
frames=$(tail -1 "$trial/frames.txt" 2>/dev/null | cut -d' ' -f2)
kill $pid 2>/dev/null || true
wait $pid 2>/dev/null || true
trap - EXIT
[ "${frames:-0}" -ge 300 ] || die "the new build does not draw the game (see $trial/log.txt). Nothing was changed."

# ---- Saves: only ever added, never replaced ----
if [ ! -e "$data/saves" ]; then
    old="$HOME/Library/Application Support/scimitar-recomp/ac1"
    [ -n "$test_build" ] && [ -e "$support/saves" ] && old="$support/saves"
    if [ -d "$old" ]; then
        step "Copying your saves (the originals stay where they are)"
        mkdir -p "$data"
        cp -R "$old" "$data/saves.partial"
        mv "$data/saves.partial" "$data/saves"
    fi
fi

# ---- The app ----
step "Installing"
! is_running || die "$title was started meanwhile. Quit it and run this again."
# Under another name, and without .app, only outside Applications: Spotlight and
# Raycast would remember a temporary name there.
mkdir -p "$data"
rm -rf "$data/new version"
ditto "$new" "$data/new version"
if [ -e "$app" ] && [ -z "$test_build" ]; then
    # Without .app, so that Spotlight and the Finder do not offer it as well.
    rm -rf "$support/previous version"
    mv "$app" "$support/previous version"
fi
rm -rf "$app"
mv "$data/new version" "$app"
codesign --verify --strict --deep "$app" || die "the installed app is damaged; run this again."

step "Done"
cat <<EOF
Open $title: $app
Game:  $game
Saves: $data/saves
Log:   ~/Library/Logs/$name.log
EOF
