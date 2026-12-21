#!/bin/sh
# QEMU launcher for the Linux build (see .github/workflows/build.yml).
#
# The real binary is in ../libexec.  When this host's glibc is at least
# @GLIBC@ it runs against the host's own glibc, as an ordinary program, so the
# host's GPU drivers and the rest of its libraries load as usual; ../lib holds
# everything else it was built against.  On an older host it runs through the
# dynamic loader, glibc and libstdc++ in ../lib/runtime instead (Debian 12's):
# the host's older GPU drivers load into a newer glibc just as well.
# A host libstdc++ without GLIBCXX_@GLIBCXX@ is replaced by the bundled one.
# QEMU_PORTABLE=host or QEMU_PORTABLE=bundled forces one way.
need_glibc=@GLIBC@
need_cxx=@GLIBCXX@

self=$(readlink -f "$0" 2>/dev/null || echo "$0")
top=$(cd "$(dirname "$self")/.." && pwd)
name=$(basename "$self")
real=$top/libexec/$name
rt=$top/lib/runtime

# version_ge A B: A >= B, numerically per dotted component
version_ge() {
    awk -v a="$1" -v b="$2" 'BEGIN {
        n = split(a, x, "."); m = split(b, y, "."); if (m > n) n = m
        for (i = 1; i <= n; i++) {
            if (x[i] + 0 > y[i] + 0) exit 0
            if (x[i] + 0 < y[i] + 0) exit 1
        }
        exit 0 }'
}

mode=${QEMU_PORTABLE:-}
if [ -z "$mode" ]; then
    mode=bundled
    v=$(getconf GNU_LIBC_VERSION 2>/dev/null | awk '{ print $2 }')
    if [ -n "$v" ] && version_ge "$v" "$need_glibc"; then
        mode=host
    fi
fi

if [ "$mode" = host ]; then
    # the host's libstdc++, if it is too old for us, gives way to ours
    cxx=
    for d in $( { ldconfig -p || /sbin/ldconfig -p; } 2>/dev/null | awk '/libstdc\+\+\.so\.6 .*x86-64/ { print $NF }') \
             /usr/lib/x86_64-linux-gnu/libstdc++.so.6 /usr/lib64/libstdc++.so.6 /usr/lib/libstdc++.so.6; do
        if [ -e "$d" ]; then cxx=$d; break; fi
    done
    if [ -z "$cxx" ] || ! grep -q "GLIBCXX_$need_cxx" "$cxx" 2>/dev/null; then
        LD_LIBRARY_PATH=$rt/cxx${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
        export LD_LIBRARY_PATH
    fi
    exec "$real" "$@"
fi

# Bundled: /proc/self/exe is now the loader, so QEMU can't find its data
# files from its own path; name them with -L (last, after the user's own).
case $name in
    qemu-system-*) set -- "$@" -L "$top/share/qemu" ;;
esac
exec "$rt/glibc/ld-linux-x86-64.so.2" --library-path "$rt/glibc:$rt/cxx:$top/lib" \
     --argv0 "$0" "$real" "$@"
