#!/bin/sh
# QEMU as an AppImage (see .github/workflows/build.yml): the tree of the
# Linux tarball under usr/, run through the same launchers in usr/bin.
#
# Which program runs:
#   qemu-system-i386 -> QEMU.AppImage    (a link named after one: that one)
#   QEMU.AppImage qemu-img info x.qcow2  (or the program as the first word)
#   QEMU.AppImage -M hollywood ...       (otherwise qemu-system-x86_64)
#   QEMU.AppImage --programs             (lists them; the AppImage runtime
#                                         keeps every --appimage-* for itself)
#
# Without FUSE: QEMU.AppImage --appimage-extract-and-run [program] [args],
# or APPIMAGE_EXTRACT_AND_RUN=1.
here=${APPDIR:-$(cd "${0%/*}" && pwd)}
progs=$(cd "$here/usr/bin" && echo *)

pick() {
    n=${1##*/}
    n=${n%.AppImage}
    n=${n%.appimage}
    for p in $progs; do
        [ "$n" = "$p" ] && echo "$p" && return 0
    done
    return 1
}

if ! name=$(pick "${ARGV0:-$0}"); then
    if [ $# -gt 0 ] && name=$(pick "$1"); then
        shift
    else
        name=qemu-system-x86_64
    fi
fi

case $1 in
    --programs)
        echo "$progs"
        exit 0 ;;
esac
# the launcher looks at its own path: run it as usr/bin/<name>, with the
# name the user typed as argv[0] for QEMU's messages
exec "$here/usr/bin/$name" "$@"
