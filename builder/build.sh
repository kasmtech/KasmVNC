#!/bin/bash

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ -z "$SCRIPTS_DIR" ]; then
  SCRIPTS_DIR="$SCRIPT_DIR/scripts"
fi

# Optional flags. The default (no args) is unchanged, so pipeline builds — which
# invoke build.sh with no args — still produce the server tarball and still fail
# if the web assets (builder/www, from builder/build-www) are missing.
run_servertarball=1
force_autoreconf=1
for arg in "$@"; do
  case "$arg" in
    # Skip the final `make servertarball` packaging step (and the /build copies).
    # For dev/CI smoke builds that only need the Xvnc binary + libraries and don't
    # have builder/www. Do NOT pass this in packaging pipelines.
    --no-servertarball) run_servertarball=0 ;;
    # Keep dependency-based regeneration for incremental builds, without forcing
    # every Autotools output to be rewritten. Cold/package builds retain -f.
    --no-force-autoreconf) force_autoreconf=0 ;;
    *) echo "build.sh: ignoring unknown argument: $arg" >&2 ;;
  esac
done

debian_patches_dir="debian/patches"

is_debian_patches_present() {
  [[ -d "$debian_patches_dir" ]]
}

is_debian() {
  [[ -f /usr/bin/dpkg ]]
}

apply_debian_patches() {
  if is_debian_patches_present; then
    export QUILT_PATCHES="$debian_patches_dir"
    quilt push -a
    echo 'Patches applied!'
  fi
}

fail_on_gcc_12() {
  if [[ -n "$CC" && -n "$CXX" ]]; then
    return;
  fi

  if gcc --version | head -1 | grep -q 12; then
    cat >&2 <<EOF

Error: gcc 12 detected. It has a bug causing the build to fall because of a
-Warray-bounds bug. Please use gcc 11 in the build Dockerfile:
ENV CC=gcc-11
ENV CXX=g++-11
RUN <install gcc 11>
EOF
  exit 1
  fi
}

enable_sccache_debug_log() {
  export SCCACHE_LOG="sccache::server=debug,sccache::compiler=trace,sccache::cache=debug"
  export SCCACHE_ERROR_LOG=/tmp/sccache.log
}

setup_sccache() {
  export SCCACHE_CACHE_SIZE=160M
  export CC="sccache ${CC:-gcc}"
  export CXX="sccache ${CXX:-g++}"
}

setup_compilers_to_see_libs_in_dot_local() {
  export PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:$HOME/.local/lib64/pkgconfig:$HOME/.local/share/pkgconfig:${PKG_CONFIG_PATH}"
  export CPATH="$HOME/.local/include${CPATH:+:$CPATH}"
}

ensure_libturbojpeg_links() {
  export LDFLAGS="${KASMVNC_OPENSSL_PREFIX:+-L$KASMVNC_OPENSSL_PREFIX/lib }${KASMVNC_GCC_RUNTIME_PREFIX:+-L$KASMVNC_GCC_RUNTIME_PREFIX/lib }${KASMVNC_STATIC_RUNTIME_PREFIX:+-L$KASMVNC_STATIC_RUNTIME_PREFIX/lib }-L$HOME/.local/lib -L$HOME/.local/lib64 -Wl,-z,relro,-z,now"
}

# For build-dep to work, the apt sources need to have the source server
#sudo apt-get build-dep xorg-server

#sudo apt-get install cmake git libjpeg-dev libgnutls-dev

# Gcc12 builds fail due to bug
#fail_on_gcc_12

# Ubuntu applies a million patches, but here we use upstream to simplify matters
cd /tmp

setup_sccache
setup_compilers_to_see_libs_in_dot_local

if [[ ${KASMVNC_PREBUILT_DEPENDENCIES:-0} != 1 ]]; then
$SCRIPTS_DIR/build-deps.sh
else
    test "$(cat /opt/kasm-dependencies-ready)" = "${KASMVNC_DEPENDENCIES_MARKER:-kasmvnc-portable-dependencies-v1}"
fi

# default to the version of x in Ubuntu 18.04, otherwise caller will need to specify
XORG_VER=${XORG_VER:-"1.19.6"}
if [[ "${XORG_VER}" == 21* ]]; then
  XORG_PATCH=21
else
  XORG_PATCH=$(echo "$XORG_VER" | grep -Po '^\d.\d+' | sed 's#\.##')
fi

TARBALL="xorg-server-${XORG_VER}.tar.gz"

# Authenticate the X server source before anything extracts or builds it: HTTPS only,
# SHA-256 pinned in builder/xorg-server.sha256. An unpinned version, a mismatching
# download and a mismatching cached /tmp file all abort the build.
xorg_sha256=$(awk -v f="$TARBALL" '$1 !~ /^#/ && $2 == f {print $1}' "$SCRIPT_DIR/xorg-server.sha256")
[[ $xorg_sha256 =~ ^[0-9a-f]{64}$ ]] || { echo "build.sh: no single SHA-256 pinned for $TARBALL in builder/xorg-server.sha256" >&2; exit 1; }
# Mirrors need only be reachable, not trusted: the pin decides what is accepted. Their
# coverage is partial (a 404 moves on to the next URL), so x.org is the only source for
# some versions.
"$SCRIPT_DIR/scripts/portable-dependencies/fetch-archive" "/tmp/$TARBALL" "$xorg_sha256" \
  "https://xorg.freedesktop.org/archive/individual/xserver/$TARBALL" \
  "https://www.x.org/archive/individual/xserver/$TARBALL" \
  "https://ftp.mirrorservice.org/sites/ftp.x.org/pub/individual/xserver/$TARBALL" \
  "https://archive.ubuntu.com/ubuntu/pool/main/x/xorg-server/xorg-server_${XORG_VER}.orig.tar.gz"

#git clone https://kasmweb@bitbucket.org/kasmtech/kasmvnc.git
#cd kasmvnc
#git checkout dynjpeg
cd /src

ensure_libturbojpeg_links

cmake -D CMAKE_BUILD_TYPE=RelWithDebInfo . -DBUILD_VIEWER:BOOL=OFF \
  -DENABLE_GNUTLS:BOOL=OFF \
  -DKASMVNC_NATIVE_LAUNCHER:BOOL="${KASMVNC_NATIVE_LAUNCHER:-OFF}" \
  -DKASMVNC_STATIC_FFMPEG:BOOL="${KASMVNC_STATIC_FFMPEG:-OFF}" \
  -DKASMVNC_FFMPEG_ADAPTERS:BOOL="${KASMVNC_FFMPEG_ADAPTERS:-OFF}" \
  -DKASMVNC_FFMPEG_HEADERS_ROOT="${KASMVNC_FFMPEG_HEADERS_ROOT:-/opt/kasm-ffmpeg-headers}" \
  -DKASMVNC_CODEC_PREFIX="${KASMVNC_CODEC_PREFIX:-}" \
  -DKASMVNC_OPENSSL_PREFIX="${KASMVNC_OPENSSL_PREFIX:-}" \
  -DKASMVNC_STATIC_RUNTIME_PREFIX="${KASMVNC_STATIC_RUNTIME_PREFIX:-}" \
  -DKASMVNC_STATIC_DESKTOP_PREFIX="${KASMVNC_STATIC_DESKTOP_PREFIX:-}" \
  -DKASMVNC_DYNAMIC_DESKTOP:BOOL="${KASMVNC_DYNAMIC_DESKTOP:-OFF}" \
  -DKASMVNC_OWN_GLIBC_CRT:BOOL="${KASMVNC_OWN_GLIBC_CRT:-OFF}" \
  -DCMAKE_PREFIX_PATH="$HOME/.local" \
  -DCMAKE_LIBRARY_PATH="$HOME/.local/lib;$HOME/.local/lib64" \
  -DCMAKE_INCLUDE_PATH="$HOME/.local/include" \
  -DCMAKE_EXE_LINKER_FLAGS="$LDFLAGS" \
  -DCMAKE_SHARED_LINKER_FLAGS="-L$HOME/.local/lib -L$HOME/.local/lib64 -Wl,-z,relro,-z,now" \
  -DCMAKE_MODULE_LINKER_FLAGS="-L$HOME/.local/lib -L$HOME/.local/lib64 -Wl,-z,relro,-z,now"

make -j"${BUILD_JOBS:-$(nproc)}"

if [ -z "${ATSPI_DEBUG:-}" ] && [ -f CMakeCache.txt ]; then
  case "$(sed -n 's/^ATSPI_DEBUG:BOOL=//p' CMakeCache.txt)" in
    ON|on|1|TRUE|true|YES|yes) export ATSPI_DEBUG=1 ;;
  esac
fi

if [ ! -d unix/xserver/include ]; then
  tar -C unix/xserver -xf /tmp/"$TARBALL" --strip-components=1

  cd unix/xserver
  # Apply patches
  patch -Np1 -i ../xserver"${XORG_PATCH}".patch
  case "$XORG_VER" in
    1.20.*)
        patch -s -p0 < ../CVE-2022-2320-v1.20.patch
        if [ -f ../xserver120.7.patch ]; then
          patch -Np1 -i ../xserver120.7.patch
        fi ;;
    1.19.*)
        patch -s -p0 < ../CVE-2022-2320-v1.19.patch
        ;;
  esac
else
  cd unix/xserver
fi

autoreconf_options=(-i)
if [[ "$force_autoreconf" == 1 ]]; then
  autoreconf_options+=(-f)
fi
autoreconf "${autoreconf_options[@]}"
# Configuring Xorg is long and has many distro-specific paths.
# The distro paths start after prefix and end with the font path,
# everything after that is based on BUILDING.txt to remove unneeded
# components.
# remove gl check for opensuse
if [ "${KASMVNC_BUILD_OS}" == "opensuse" ] || ([ "${KASMVNC_BUILD_OS}" == "oracle" ] && [ "${KASMVNC_BUILD_OS_CODENAME}" == 9 ]); then
  sed -i 's/LIBGL="gl >= 7.1.0"/LIBGL="gl >= 1.1"/g' configure
fi

# build X11
./configure \
    --disable-config-hal \
    --disable-config-udev \
    --disable-dmx \
    --disable-dri \
    --disable-dri2 \
    --disable-kdrive \
    --disable-static \
    --disable-xephyr \
    --disable-xinerama \
    --disable-xnest \
    --disable-xorg \
    --disable-xvfb \
    --disable-xwayland \
    --disable-xwin \
    --enable-glx \
    --prefix=/opt/kasmweb \
    --with-default-font-path="/usr/share/fonts/X11/misc,/usr/share/fonts/X11/cyrillic,/usr/share/fonts/X11/100dpi/:unscaled,/usr/share/fonts/X11/75dpi/:unscaled,/usr/share/fonts/X11/Type1,/usr/share/fonts/X11/100dpi,/usr/share/fonts/X11/75dpi,built-ins" \
    --without-dtrace \
    --with-sha1=libcrypto \
    --with-xkb-bin-directory=/usr/bin \
    --with-xkb-output=/var/lib/xkb \
    --with-xkb-path=/usr/share/X11/xkb "${CONFIG_OPTIONS}"

# Xorg configure obtains this from the build distro dri.pc and has no override.
# Portable packages use upstream colon-separated search and environment overrides.
if [[ -n "${KASMVNC_PORTABLE_DRIVER_PATH:-}" ]]; then
  /src/builder/scripts/portable-driver-path --header include/dix-config.h
fi

# remove array bounds errors for new versions of GCC
find . -name "Makefile" -exec sed -i 's/-Werror=array-bounds//g' {} \;


# Portable packages ship the standalone Xvnc, never the loadable Xorg module.
# Linking that module repeats the static codec archives' LTO work and competes
# with Xvnc for CPU/memory. Keep the traditional build's default targets intact.
xserver_make_options=()
if [[ ${KASMVNC_BUILD_XORG_MODULE:-1} == 0 ]]; then
  xserver_make_options+=(libvnc_la_LTLIBRARIES=)
fi
make -j"${BUILD_JOBS:-$(nproc)}" "${xserver_make_options[@]}"

# modifications for the servertarball
cd /src
mkdir -p xorg.build/bin
mkdir -p xorg.build/lib
cd xorg.build/bin/
ln -sfn /src/unix/xserver/hw/vnc/Xvnc Xvnc
cd ..
mkdir -p man/man1
touch man/man1/Xserver.1
cp /src/unix/xserver/hw/vnc/Xvnc.man man/man1/Xvnc.1

mkdir -p lib

cd lib
if [ -d /usr/lib/x86_64-linux-gnu/dri ]; then
  ln -sfn /usr/lib/x86_64-linux-gnu/dri dri
elif [ -d /usr/lib/aarch64-linux-gnu/dri ]; then
  ln -sfn /usr/lib/aarch64-linux-gnu/dri dri
elif [ -d /usr/lib/arm-linux-gnueabihf/dri ]; then
  ln -sfn /usr/lib/arm-linux-gnueabihf/dri dri
elif [ -d /usr/lib/xorg/modules/dri ]; then
  ln -sfn /usr/lib/xorg/modules/dri dri
elif [ -d /usr/lib/dri ]; then
  ln -sfn /usr/lib/dri dri
else
  ln -sfn /usr/lib64/dri dri
fi
cd /src

if is_debian; then
  apply_debian_patches
fi

sccache --show-stats || true

if [ "$run_servertarball" = "1" ]; then
	make servertarball

	cp kasmvnc*.tar.gz /build/kasmvnc.${KASMVNC_BUILD_OS}_${KASMVNC_BUILD_OS_CODENAME}.tar.gz
	if [ "$BUILD_TAG" = "+libjpeg-turbo_latest" ]; then
		distro_build_dir="/build/${KASMVNC_BUILD_OS}_${KASMVNC_BUILD_OS_CODENAME}/"
		mkdir -p "$distro_build_dir"
		cp /libjpeg-turbo/libjpeg*.deb "$distro_build_dir"
	fi
else
	echo "Skipping 'make servertarball' (--no-servertarball); Xvnc and libraries are built."
fi
