# Sourced by Build.sh with $root, $build_directory and $workers set. The pinned
# native HLSL compiler needs a copy-propagation fix: stock 2.2 still moves float
# negation through integer bitcasts. Only its standalone library is built; no
# Python or Wine runtime is needed.
prefix="$build_directory/deps/vkd3d-2.2"
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
if [[ ! -f "$prefix/lib/libvkd3d-shader.a" ]] || ! pkg-config --exact-version=2.2 scoobymm-vkd3d-shader ||
    ! cmp -s "$root/cmake/vkd3d-copy-propagation.patch" "$prefix/share/scoobymm/vkd3d-copy-propagation.patch" ||
    ! cmp -s "$root/cmake/vkd3d-json.patch" "$prefix/share/scoobymm/vkd3d-json.patch"; then
    for program in make flex bison perl cc patch curl tar xz; do
        command -v "$program" >/dev/null || { printf 'Missing %s; see README.md.\n' "$program" >&2; exit 1; }
    done
    perl -MJSON::PP -e 1 || { printf '%s\n' 'Perl with its core JSON::PP module is required; see README.md.' >&2; exit 1; }
    archive="$build_directory/deps/vkd3d-2.2.tar.xz"
    mkdir -p -- "$build_directory/deps"
    checksum=6f8cdbfc52e36eb74ab6aff42b1e958c3d9af912ab8f23d16d63711f2bab051b
    if [[ ! -f $archive ]] || [[ $(scoobymm_sha256 "$archive") != "$checksum" ]]; then
        curl -fL --retry 2 https://dl.winehq.org/vkd3d/source/vkd3d-2.2.tar.xz -o "$archive.download"
        [[ $(scoobymm_sha256 "$archive.download") == "$checksum" ]] || { printf '%s\n' 'vkd3d checksum mismatch.' >&2; exit 1; }
        mv -f -- "$archive.download" "$archive"
    fi
    (
        # Autotools and libtool need a build directory without spaces.
        source_directory=$(mktemp -d /tmp/scoobymm-vkd3d.XXXXXX)
        trap 'rm -rf -- "$source_directory"' EXIT
        tar -xJf "$archive" --strip-components=1 -C "$source_directory"
        cd -- "$source_directory"
        patch -p1 < "$root/cmake/vkd3d-copy-propagation.patch"
        patch -p1 < "$root/cmake/vkd3d-json.patch"
        # The release archive includes configure/Makefile.in; our patch updates
        # configure and configure.ac together, so no Autotools regeneration is needed.
        # Clang, like the rest of the build: GCC would add -flto=auto and the objects would be unreadable to LLD.
        ./configure CC=clang "CFLAGS=-O2" --disable-maintainer-mode --disable-shared --enable-static --disable-tests --disable-demos --disable-doxygen-doc
        make include/private/vkd3d_version.h
        make "-j${workers:-1}" libvkd3d-shader.la
        mkdir -p "$prefix/lib/pkgconfig" "$prefix/include/vkd3d" "$prefix/share/licenses/vkd3d" "$prefix/share/scoobymm"
        install -m644 .libs/libvkd3d-shader.a "$prefix/lib/"
        cat > "$prefix/lib/pkgconfig/scoobymm-vkd3d-shader.pc" <<'PC'
prefix=${pcfiledir}/../..
Name: scoobymm-vkd3d-shader
Description: Native offline HLSL compiler
Version: 2.2
Libs: -L"${prefix}/lib" -lvkd3d-shader -lm
Cflags: -I"${prefix}/include/vkd3d"
PC
        install -m644 include/vkd3d_shader.h include/vkd3d_types.h "$prefix/include/vkd3d/"
        install -m644 COPYING "$prefix/share/licenses/vkd3d/"
        install -m644 "$root/cmake/vkd3d-copy-propagation.patch" "$prefix/share/scoobymm/"
        install -m644 "$root/cmake/vkd3d-json.patch" "$prefix/share/scoobymm/"
    )
fi
