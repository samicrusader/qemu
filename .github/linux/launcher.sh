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
#
# ../lib/fallback/<soname>/ holds the libraries the host is meant to supply
# (X11, xcb, Wayland, sound, D-Bus, fonts): the host's own are used when they
# are as new as ours (its .version says), as its GPU drivers need those, and
# ours where it lacks them or has older ones, which the rest of ../lib may be
# too new for.  libgbm is the host's whenever it has one: it goes with the
# host's Mesa.  A fallback that needs a newer glibc than the rest (its .glibc
# says) raises the bar only when it is used.
#
# QEMU_PORTABLE=host or QEMU_PORTABLE=bundled forces one way.
# Plain sh only: a minimal host may have no awk, sed or grep.
need_glibc=@GLIBC@
need_cxx=@GLIBCXX@

self=$(readlink -f "$0" 2>/dev/null || echo "$0")
top=$(cd "${self%/*}/.." && pwd)
name=${self##*/}
real=$top/libexec/$name
rt=$top/lib/runtime

# version_ge A B: A >= B, numerically per dotted component
version_ge() {
    a=$1 b=$2
    while [ -n "$a$b" ]; do
        x=${a%%.*} y=${b%%.*}
        case $a in *.*) a=${a#*.} ;; *) a= ;; esac
        case $b in *.*) b=${b#*.} ;; *) b= ;; esac
        case $x in ''|*[!0-9]*) x=0 ;; esac
        case $y in ''|*[!0-9]*) y=0 ;; esac
        [ "$x" -gt "$y" ] && return 0
        [ "$x" -lt "$y" ] && return 1
    done
    return 0
}

# The libraries asked about below: the fallbacks and libstdc++.  The host's
# library cache, cut down to those (dash is slow at matching a big string),
# as "soname path" lines.
names=libstdc++.so.6
for d in "$top"/lib/fallback/*; do
    [ -d "$d" ] && names="$names ${d##*/}"
done
have=$( { ldconfig -p || /sbin/ldconfig -p; } 2>/dev/null |
        while read -r so arch rest; do
            case $arch in "(libc6,x86-64"*) ;; *) continue ;; esac
            case " $names " in *" $so "*) echo "$so ${rest##*=> }" ;; esac
        done )
nl='
'
host_lib() {
    case "$nl$have" in
        *"$nl$1 "*)
            l=$nl$have
            l=${l#*"$nl$1 "}
            echo "${l%%"$nl"*}"
            return 0 ;;
    esac
    # (sh has no locals: not $d, which the callers loop over)
    for hd in /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu /lib64 /usr/lib64 \
              /usr/lib /lib; do
        if [ -e "$hd/$1" ]; then
            echo "$hd/$1"
            return 0
        fi
    done
    return 1
}

# ours in place of what the host lacks
path=
for d in "$top"/lib/fallback/*; do
    [ -d "$d" ] || continue
    so=${d##*/}
    if hp=$(host_lib "$so"); then
        [ "$so" = libgbm.so.1 ] && continue
        # libfoo.so.6.18.3 against the host's real file: older, or unknown?
        ov= hv=$(readlink -f "$hp" 2>/dev/null)
        [ -f "$d/.version" ] && read -r ov < "$d/.version"
        case ${ov:-x}/${hv:-x} in
            *.so.*/*.so.*) version_ge "${hv##*/*.so.}" "${ov#*.so.}" && continue ;;
            *) continue ;;
        esac
    fi
    path=$path${path:+:}$d
    fv=
    [ -f "$d/.glibc" ] && read -r fv < "$d/.glibc"
    if [ -n "$fv" ] && ! version_ge "$need_glibc" "$fv"; then
        need_glibc=$fv
    fi
done

mode=${QEMU_PORTABLE:-}
if [ -z "$mode" ]; then
    mode=bundled
    v=$(getconf GNU_LIBC_VERSION 2>/dev/null)
    v=${v##* }
    if [ -n "$v" ] && version_ge "$v" "$need_glibc"; then
        mode=host
    fi
fi

if [ "$mode" = host ]; then
    # the host's libstdc++, if it is too old for us, gives way to ours
    cxx=$(host_lib libstdc++.so.6)
    if command -v grep > /dev/null 2>&1; then
        grep -q "GLIBCXX_$need_cxx" "$cxx" 2>/dev/null && cxx=ok
    else
        case $(cat "$cxx" 2>/dev/null) in *"GLIBCXX_$need_cxx"*) cxx=ok ;; esac
    fi
    [ "$cxx" = ok ] || path=$rt/cxx${path:+:$path}
    if [ -n "$path" ]; then
        LD_LIBRARY_PATH=$path${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
        export LD_LIBRARY_PATH
    fi
    exec "$real" "$@"
fi

# Bundled: /proc/self/exe is now the loader, so QEMU can't find its data
# files from its own path; name them with -L (last, after the user's own).
case $name in
    qemu-system-*) set -- "$@" -L "$top/share/qemu" ;;
esac
exec "$rt/glibc/ld-linux-x86-64.so.2" \
     --library-path "$rt/glibc:$rt/cxx:$top/lib${path:+:$path}" \
     --argv0 "$0" "$real" "$@"
