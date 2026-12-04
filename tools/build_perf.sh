#!/bin/sh

# perf for the board, from the board kernel's own tools/perf, able to decode
# tracepoint fields such as strela:strela_job_done's.
#
# perf needs libtraceevent at build time for that. The board gets the library
# from Ubuntu (apt install libtraceevent1), so here the same upstream release is
# built only for its headers and to link against: the binary loads the board's
# libtraceevent.so.1 at run time. Keep LIBTRACEEVENT_TAG at the board's version.
#
# Everything else optional is left out, so the only dependency the board needs
# beyond glibc is libtraceevent1.

set -e

here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/.." && pwd)
ktree=$src/3rdparty/linux-xlnx
out=${OUT:-$src/build-pynq/perf}
cross=${CROSS_COMPILE:-arm-linux-gnueabihf-}
cc=${CC:-${cross}gcc-13}
jobs=${JOBS:-$(nproc)}
tag=${LIBTRACEEVENT_TAG:-libtraceevent-1.8.2}

tev=$out/libtraceevent
if [ ! -d "$tev/src" ]
then
	git clone --depth 1 --branch "$tag" \
		https://git.kernel.org/pub/scm/libs/libtrace/libtraceevent.git \
		"$tev/src"
fi
make -C "$tev/src" CROSS_COMPILE="$cross" CC="$cc" prefix="$tev" \
	libdir_relative=lib pkgconfig_dir="$tev/lib/pkgconfig" -j"$jobs" install

# PKG_CONFIG_LIBDIR, not _PATH, so the host's x86 libraries are never found.
# perf's feature probe for libtraceevent ignores pkg-config, hence the include
# and library paths too. LDFLAGS goes in the environment: on the command line it
# would override the Makefile's own LDFLAGS += lines.
mkdir -p "$out/build"
PKG_CONFIG_LIBDIR=$tev/lib/pkgconfig LDFLAGS=-L$tev/lib \
make -C "$ktree/tools/perf" O="$out/build" ARCH=arm \
	CROSS_COMPILE="$cross" CC="$cc" PKG_CONFIG=pkg-config \
	EXTRA_CFLAGS="-I$tev/include" \
	NO_LIBELF=1 NO_LIBDW=1 NO_LIBUNWIND=1 NO_LIBPYTHON=1 NO_LIBPERL=1 \
	NO_SLANG=1 NO_GTK2=1 NO_LIBNUMA=1 NO_LIBBPF=1 NO_BPF_SKEL=1 \
	NO_LIBCRYPTO=1 NO_LIBCAP=1 NO_JVMTI=1 NO_LIBBABELTRACE=1 \
	NO_LIBZSTD=1 NO_LZMA=1 NO_ZLIB=1 NO_AUXTRACE=1 NO_LIBLLVM=1 \
	NO_DEMANGLE=1 NO_SDT=1 -j"$jobs"
echo "perf: $out/build/perf"
