#!/usr/bin/env bash
# Builds the Linux x86-64 game and diagnostics tool: the generator tool,
# the generated native code, the baked shaders and scoobymm. Windows builds
# use CMake directly (README.md).
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
[[ $(uname -s):$(uname -m) == Linux:x86_64 ]] || { echo 'This builder requires Linux x86-64.' >&2; exit 1; }
usage() {
    cat >&2 <<'EOF'
Usage: bash Build.sh [--local DIR] [--disc ISO] [--tools-only]
  --local DIR   Folder holding the verified default.xbe and its analysis/ maps
                (default $SCOOBYMM_LOCAL_DATA, else data/local). Read only.
  --disc ISO    The Scooby-Doo! Mystery Mayhem XISO the generator reads its
                modules from (default $SCOOBYMM_DISC, else the project's disc folder). Read only.
  --tools-only  Build native-recompiler without generating or building the game.
Environment: SCOOBYMM_BUILD_DIRECTORY (default build/linux), SCOOBYMM_BUILD_WORKERS (1..3).
EOF
    exit 1
}
local_data=${SCOOBYMM_LOCAL_DATA:-$root/data/local}
disc=${SCOOBYMM_DISC:-}
tools_only=0
while (( $# )); do
    case $1 in
        --local) (( $# > 1 )) || usage; local_data=$2; shift 2 ;;
        --disc) (( $# > 1 )) || usage; disc=$2; shift 2 ;;
        --tools-only) tools_only=1; shift ;;
        *) usage ;;
    esac
done
cd -- "$root"
export CC=clang CXX=clang++
for program in clang++ ld.lld cmake ninja perl patch flex bison make curl; do
    command -v "$program" >/dev/null || { printf 'Missing %s; see README.md.\n' "$program" >&2; exit 1; }
done
[[ -x $HOME/.cargo/bin/cargo ]] && export PATH="$HOME/.cargo/bin:$PATH"
# The audio processor (dsp56300) is Rust and needs 1.99 or newer.
command -v rustc >/dev/null && command -v cargo >/dev/null &&
    awk -v version="$(rustc --version | awk '{print $2}')" 'BEGIN {split(version,v,".");exit !(v[1]>1 || (v[1]==1 && v[2]>=99))}' ||
    { echo 'Rust 1.99 or newer (rustc and cargo) is required; install it with rustup. See README.md.' >&2; exit 1; }
scoobymm_sha256() { sha256sum -- "$1" | cut -d' ' -f1; }
# Compiler workers: up to three, one per CPU thread and per ~4 GiB of memory
# (the generated shards and the game link are the largest jobs).
# SCOOBYMM_BUILD_WORKERS=1..3 overrides the choice.
workers=${SCOOBYMM_BUILD_WORKERS:-}
if [[ -z $workers ]]; then
    memory_kib=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null || echo 0)
    workers=$(( memory_kib/(4*1024*1024) ))
    threads=$(nproc 2>/dev/null || echo 1)
    (( workers>threads )) && workers=$threads
    (( workers>3 )) && workers=3
    (( workers<1 )) && workers=1
fi
[[ $workers =~ ^[123]$ ]] || { echo 'SCOOBYMM_BUILD_WORKERS must be 1, 2 or 3.' >&2; exit 1; }
echo "Building with $workers worker(s)."
build_directory=${SCOOBYMM_BUILD_DIRECTORY:-"$root/build/linux"}
mkdir -p -- "$build_directory"
build_directory=$(cd -- "$build_directory" && pwd -P)
tools_directory="$build_directory/tools"
# The generator writes a new folder of its own; CMake keeps its generated headers in generated/.
generated="$build_directory/batch"
logs="$build_directory/logs"
mkdir -p -- "$logs"
cmake_version=$(cmake --version | awk 'NR==1 {print $3}')
awk -v version="$cmake_version" 'BEGIN {split(version,v,".");exit !(v[1]>3 || (v[1]==3 && v[2]>=24))}' ||
    { echo "CMake 3.24 or newer is required (found $cmake_version)." >&2; exit 1; }
source cmake/posix-dependencies.sh
cache_matches() { [[ -f $1/CMakeCache.txt ]] && grep -Fxq "$2" "$1/CMakeCache.txt"; }
if [[ ! -f $tools_directory/build.ninja ]] || ! cache_matches "$tools_directory" "SCOOBYMM_BUILD_WORKERS:STRING=$workers"; then
    cmake --preset linux-tools -B "$tools_directory" "-DSCOOBYMM_BUILD_WORKERS=$workers"
fi
cmake --build "$tools_directory" --parallel "$workers" --target native-recompiler
tool="$tools_directory/native-recompiler"
(( ! tools_only )) || exit 0

xbe="$local_data/default.xbe"
maps="$local_data/analysis"
[[ -f $xbe && -d $maps ]] || {
    printf 'Missing %s or its analysis/ folder. Pass --local DIR (see README.md).\n' "$xbe" >&2; exit 1;
}
if [[ -z $disc ]]; then
    disc="$root/Scooby-Doo! Mystery Mayhem/Scooby-Doo! Mystery Mayhem (USA, Europe) (En,Fr,De).xiso.iso"
fi
[[ -f $disc ]] || { printf 'Missing disc image %s. Pass --disc ISO.\n' "$disc" >&2; exit 1; }
xbe=$(realpath -e -- "$xbe"); maps=$(realpath -e -- "$maps"); disc=$(realpath -e -- "$disc")

# Regenerate only when the generator, the executable, its maps or the disc change.
fingerprint=$(
    scoobymm_sha256 "$tool"; scoobymm_sha256 "$xbe"
    find "$maps" -type f -print0 | sort -z | xargs -0 sha256sum --
    stat -c '%n %s' -- "$disc"
)
fingerprint=$(printf '%s' "$fingerprint" | sha256sum | cut -d' ' -f1)
stamp="$build_directory/generated.stamp"
if [[ ! -d $generated || ! -f $stamp || $(cat "$stamp") != "$fingerprint" ]]; then
    echo 'Generating native code from the verified executable and disc modules...'
    rm -rf -- "$generated" "$generated.tmp" "$stamp"
    "$tool" xbe "$xbe" "$maps" "$generated" --allow-partial --disc "$disc" | tee "$logs/generate.log"
    printf '%s\n' "$fingerprint" > "$stamp"
fi

if [[ ! -f $build_directory/build.ninja ]] || ! cache_matches "$build_directory" "XBOX_GENERATED_SOURCE:PATH=$generated" ||
    ! cache_matches "$build_directory" "XBOX_EXECUTABLE:FILEPATH=$xbe" ||
    ! cache_matches "$build_directory" "SCOOBYMM_BUILD_WORKERS:STRING=$workers"; then
    cmake --preset linux -B "$build_directory" "-DXBOX_GENERATED_SOURCE=$generated" "-DXBOX_EXECUTABLE=$xbe" \
        "-DSCOOBYMM_BUILD_WORKERS=$workers"
fi
cmake --build "$build_directory" --parallel "$workers" --target native-recompiler scoobymm
printf '\nBuilt successfully: %s/scoobymm\nImport your disc with: scoobymm --import-disc DISC.xiso\nor pass DEFAULT.xbe DISC.xiso as its first two arguments.\nbash tools/Package.sh --skip-build makes the AppImage from this build.\n' "$build_directory"
