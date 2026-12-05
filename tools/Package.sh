#!/usr/bin/env bash
# Builds the Linux x86-64 AppImage: scoobymm with SDL3 and DXVK Native, AppRun
# and the desktop entry. The scripts in this repository have no executable
# bit, so run it as: bash tools/Package.sh
set -euo pipefail
export LC_ALL=C
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
usage() {
    cat >&2 <<'EOF'
Usage: bash tools/Package.sh [--skip-build] [--local DIR] [--disc ISO] [--output DIR]
  --skip-build  Package the game already built by Build.sh (SCOOBYMM_BUILD_DIRECTORY, default build/linux).
  --local DIR   Passed to Build.sh: the folder with the verified default.xbe and analysis/.
  --disc ISO    Passed to Build.sh: the disc image the generator reads its modules from.
  --output DIR  Where the AppImage and its .sha256 go (default build/release).
The AppImage never contains disc media, default.xbe, settings or saves.
EOF
    exit 1
}
[[ $(uname -s):$(uname -m) == Linux:x86_64 ]] || { echo 'Linux packaging requires Linux x86-64.' >&2; exit 1; }
skip_build=0 output="$root/build/release"
build_arguments=()
while (( $# )); do
    case $1 in
        --skip-build) skip_build=1 ;;
        --output) (( $# > 1 )) || usage; output=$2; shift ;;
        --local|--disc) (( $# > 1 )) || usage; build_arguments+=("$1" "$2"); shift ;;
        *) usage ;;
    esac
    shift
done
for program in cmake sha256sum ldd objdump readelf strip perl mksquashfs curl realpath dd; do
    command -v "$program" >/dev/null || { echo "Missing $program; see README.md." >&2; exit 1; }
done
if (( !skip_build )); then bash "$root/Build.sh" "${build_arguments[@]}"; fi
cd -- "$root"
scoobymm_sha256() { sha256sum -- "$1" | cut -d' ' -f1; }
workers=${SCOOBYMM_BUILD_WORKERS:-$(( $(nproc) < 3 ? $(nproc) : 3 ))}
[[ $workers =~ ^[123]$ ]] || { echo 'SCOOBYMM_BUILD_WORKERS must be 1, 2 or 3.' >&2; exit 1; }
build_directory=${SCOOBYMM_BUILD_DIRECTORY:-"$root/build/linux"}
[[ -x $build_directory/scoobymm ]] || { echo 'Build the game first with Build.sh, or omit --skip-build.' >&2; exit 1; }
build_directory=$(realpath -e -- "$build_directory")
package="$build_directory/package"
mkdir -p -- "$package" "$output"
output=$(realpath -e -- "$output")
stage=$(mktemp -d -- "$package/stage.XXXXXXXX")
temporary=
trap 'rm -rf -- "$stage"; [[ -z $temporary ]] || rm -f -- "$temporary"' EXIT

# CMake's Runtime component is an explicit whitelist: no media, settings, saves,
# generated source, profiles or build directories. --strip removes the symbols
# of the targets it installs; the unstripped scoobymm stays in the build
# directory, where gdb finds it.
cmake --install "$build_directory" --prefix "$stage" --component Runtime --strip > "$package/install.log" ||
    { tail -n 40 -- "$package/install.log" >&2; exit 1; }

# The payload holds regular files only: each library keeps its loader name.
declare -A versioned=()
while IFS= read -r -d '' link; do
    target=$(realpath -e -- "$link")
    [[ $target == "$stage"/* && -f $target ]] || { echo "Unexpected link in the release: $link" >&2; exit 1; }
    cp --remove-destination -- "$target" "$link"
    versioned[$target]=1
done < <(find "$stage" -type l -print0)
for target in "${!versioned[@]}"; do rm -f -- "$target"; done

mapfile -d '' -t elves < <(find "$stage" -path "$stage/licenses" -prune -o -type f \( -name scoobymm -o -name '*.so.*' \) -print0 | sort -z)
for elf in "${elves[@]}"; do
    # DXVK's files come straight from its build tree, so strip them here, and keep the
    # runpath entries that point there out of the shipped file. The loader would
    # search a build folder that does not exist on the player's machine. The runpath
    # string is overwritten in place (and padded with NULs), so no patchelf is needed.
    [[ ${elf##*/} == scoobymm ]] || strip --strip-unneeded -- "$elf"
    runpath=$(readelf -d -- "$elf" | sed -n 's/^.*(\(RUNPATH\|RPATH\)).*\[\(.*\)]$/\2/p')
    [[ -n $runpath ]] || continue
    kept=$(printf '%s' "$runpath" | tr ':' '\n' | { grep '^\$ORIGIN' || true; } | paste -sd:)
    [[ $kept != "$runpath" ]] || continue
    [[ -n $kept ]] || kept='$ORIGIN'
    OLD=$runpath NEW=$kept perl -0777 -i -pe '
        BEGIN { $old = $ENV{OLD}; $new = $ENV{NEW}; die "Runpath too short\n" if length($new) > length($old);
                $new .= "\0" x (length($old) - length($new)); $count = 0 }
        $count += s/\Q$old\E\0/$new\0/g;
        END { die "Runpath not found exactly once\n" unless $count == 1 }' "$elf"
    echo "Runpath of ${elf#"$stage"/}: $runpath -> $kept"
done

# Bundle every library outside the assumed system base (the exclusion list of
# the smbd package). The base is what any distribution with a graphics driver
# provides; glibc, libstdc++ and Mesa's dependencies must stay the system's own
# so graphics drivers load correctly.
# OpenSSL (libcrypto.so.3, used for SHA-256 of the disc and executable) is on the list
# on purpose: SteamOS 3.x ships OpenSSL 3, a bundled copy would be one more
# library to keep patched, and the system's one is serviced by the distribution.
# Only SDL3 and DXVK Native's d3d11 and dxgi (from the Runtime component) are shipped.
system='^(linux-vdso\.so\.1|ld-linux-x86-64\.so\.2|lib(c|m|dl|pthread|rt|stdc\+\+|gcc_s|z|crypto)\.so\.[0-9]+)$'
bundled=() external=()
mkdir -p -- "$stage/lib" "$stage/licenses"
for (( pass=0; pass<8; ++pass )); do
    added=0
    while IFS= read -r -d '' elf; do
        while read -r name path; do
            [[ $path == "$stage"/* ]] && continue
            if [[ $name =~ $system ]]; then external+=("$name"); continue; fi
            [[ $path == not ]] && { echo "$(basename -- "$elf") needs $name, which is not installed." >&2; exit 1; }
            [[ $name =~ ^lib[A-Za-z0-9_.+-]+\.so\.[0-9]+$ && ! -e $stage/lib/$name ]] || {
                echo "Cannot bundle $name from $path." >&2; exit 1;
            }
            command -v dpkg-query >/dev/null || { echo "$name is not on the system list and its license cannot be found without dpkg." >&2; exit 1; }
            source_file=$(realpath -e -- "$path")
            cp -- "$source_file" "$stage/lib/$name"
            owner=$(dpkg-query -S "$source_file" | head -n1 | cut -d: -f1)
            [[ -f /usr/share/doc/$owner/copyright ]] || { echo "No license text for $owner." >&2; exit 1; }
            cp -- "/usr/share/doc/$owner/copyright" "$stage/licenses/$name.txt"
            bundled+=("$name")
            added=1
        # "name => path (address)" or "name => not found"; paths may contain spaces.
        done < <(LD_LIBRARY_PATH="$stage/lib" ldd -- "$elf" | sed -n \
            -e 's/^[[:space:]]*\([^[:space:]]*\) => not found$/\1 not/p' \
            -e 's/^[[:space:]]*\([^[:space:]]*\) => \(.*\) (0x[0-9a-f]*)$/\1 \2/p')
    done < <(find "$stage" -path "$stage/licenses" -prune -o -type f \( -name scoobymm -o -name '*.so.*' \) -print0)
    (( added )) || break
done
(( added == 0 )) || { echo 'Library bundling did not converge.' >&2; exit 1; }
for license in "$stage"/licenses/{SDL3,DXVK,dxbc-spirv,libdisplay-info}.txt; do
    [[ -s $license ]] || { echo "Missing license text ${license#"$stage"/}." >&2; exit 1; }
done
mapfile -t external < <(printf '%s\n' "${external[@]}" | sort -u)

# The versions the game and its libraries need from the system. Weak references
# are listed apart: the loader accepts them missing.
mapfile -d '' -t elves < <(find "$stage" -path "$stage/licenses" -prune -o -type f \( -name scoobymm -o -name '*.so.*' \) -print0 | sort -z)
needs() { # PREFIX strong|weak
    for elf in "${elves[@]}"; do objdump -T -- "$elf"; done | awk -v prefix="$1" -v kind="$2" '
        /\*UND\*/ { version = $(NF-1); gsub(/[()]/, "", version)
                    if (index(version, prefix) == 1 && (($2 == "w") == (kind == "weak"))) print substr(version, length(prefix) + 1) }' |
        sort -uV | tail -n1
}
glibc=$(needs GLIBC_ strong) glibc_weak=$(needs GLIBC_ weak) libstdcxx=$(needs GLIBCXX_ strong)
# SteamOS 3.6 and later ship glibc 2.39, the version of the build host; a symbol
# newer than that would stop the AppImage from starting on the Steam Deck.
glibc_limit=2.39
[[ -n $glibc ]] && [[ $(printf '%s\n%s\n' "$glibc" "$glibc_limit" | sort -V | tail -n1) == "$glibc_limit" ]] ||
    { echo "The game needs glibc ${glibc:-?}, newer than the $glibc_limit of SteamOS 3.6 and later." >&2; exit 1; }

version=$(sed -n 's/^project(native_recompiler VERSION \([0-9.]*\) .*/\1/p' CMakeLists.txt)
[[ $version =~ ^[0-9]+(\.[0-9]+)+$ ]] || { echo 'Cannot determine the release version.' >&2; exit 1; }
if command -v desktop-file-validate >/dev/null; then desktop-file-validate "$stage/scoobymm.desktop"; fi

# The type-2 runtime is pinned by release tag and checked by SHA-256.
tag=20251108
digest=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
runtime="$build_directory/deps/appimage-runtime-$tag-x86_64"
image="$output/scoobymm-$version-linux-x86_64.AppImage"
temporary=$(mktemp -- "$image.XXXXXXXX")
if [[ ! -f $runtime || $(scoobymm_sha256 "$runtime") != "$digest" ]]; then
    mkdir -p -- "$(dirname -- "$runtime")"
    curl -fsSL --retry 2 "https://github.com/AppImage/type2-runtime/releases/download/$tag/runtime-x86_64" -o "$temporary"
    [[ $(scoobymm_sha256 "$temporary") == "$digest" ]] || { echo 'AppImage runtime checksum mismatch.' >&2; exit 1; }
    install -m 0644 -- "$temporary" "$runtime"
fi
install -m 0755 resources/AppRun "$stage/AppRun"
ln -s resources/scoobymm.png "$stage/scoobymm.png"
ln -s scoobymm.png "$stage/.DirIcon"
# The type-2 runtime finds SquashFS immediately after its own ELF image.
mksquashfs "$stage" "$temporary" -noappend -all-root -comp zstd -processors "$workers" \
    -offset "$(stat -c %s -- "$runtime")" -no-progress > "$package/mksquashfs.log" ||
    { tail -n 40 -- "$package/mksquashfs.log" >&2; exit 1; }
dd if="$runtime" of="$temporary" conv=notrunc status=none
chmod 0755 "$temporary"
mv -f -- "$temporary" "$image"
temporary=
(cd -- "$output" && sha256sum -- "${image##*/}") > "$image.sha256"

echo "Game: $(stat -c %s -- "$stage/scoobymm") bytes stripped; $(stat -c %s -- "$build_directory/scoobymm") bytes with symbols kept in $build_directory/scoobymm"
echo "Bundled system libraries: ${bundled[*]:-none}. Resolved from the system: ${external[*]}"
echo "Needs glibc $glibc (weak: ${glibc_weak:-none}), libstdc++ GLIBCXX_$libstdcxx, SteamOS 3.6 or later (glibc $glibc_limit)"
echo "AppImage ready: $image ($(stat -c %s -- "$image") bytes)"
cat -- "$image.sha256"
