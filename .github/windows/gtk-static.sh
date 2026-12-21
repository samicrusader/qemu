#!/bin/sh
# gtk-static.sh DIR: make MSYS2's (UCRT64) static GTK3 linkable; then build
# with PKG_CONFIG_PATH=DIR/lib/pkgconfig first.
#
# MSYS2's libgtk-3.a, libgdk-3.a and libatk-1.0.a were compiled to call
# GLib, Pango, cairo and each other through DLL imports (__imp_g_free...),
# which static libraries don't provide: a static link fails by the tens of
# thousands. For each such __imp_X whose X one of GTK's static libraries
# defines, this writes a one-symbol object defining __imp_X as &X (so
# nothing Windows' own import libraries provide is shadowed), and adds them
# to copies of the three archives in DIR/lib: the linker pulls in only the
# ones an archive's own members ask for. Copies of their .pc files there
# point at the copies (as libgtk-3-imp.a..., so no -L order can pick the
# originals), for nothing else to see. Build with -DGOBJECT_STATIC_COMPILATION
# -DGIO_STATIC_COMPILATION -DGMODULE_STATIC_COMPILATION too, for QEMU's own
# objects (only GLib's is set by its .pc).
set -e
dir=${1:?usage: gtk-static.sh DIR}
prefix=${MINGW_PREFIX:-/ucrt64}
lib=$prefix/lib
mkdir -p "$dir/lib/pkgconfig" "$dir/obj"
dir=$(cd "$dir" && pwd)
pcdir=$lib/pkgconfig
shimmed="gtk-3 gdk-3 atk-1.0"

for a in $shimmed; do
    nm -u "$lib/lib$a.a" 2>/dev/null
done | sed -n 's/^ *U __imp_//p' | sort -u > "$dir/want"

# (not Windows' import libraries, -lgdi32 and the like: those define their
# own __imp_ symbols, and must keep them)
for l in $(pkg-config --static --libs-only-l gtk+-3.0 | tr ' ' '\n' | sed -n 's/^-l//p' | sort -u); do
    [ -f "$lib/lib$l.a" ] || continue
    nm -g --defined-only "$lib/lib$l.a" 2>/dev/null > "$dir/syms" || continue
    grep -q ' __imp_' "$dir/syms" && continue
    cat "$dir/syms"
done | awk 'NF >= 3 && $2 ~ /^[TDRBC]$/ {print $3}' | sort -u > "$dir/have"

comm -12 "$dir/want" "$dir/have" > "$dir/shims"
echo "$(wc -l < "$dir/shims") of $(wc -l < "$dir/want") imported symbols shimmed" >&2

# one object per symbol, compiled together
( cd "$dir/obj"
  rm -f ./*.c ./*.o
  while read -r s; do
      printf 'extern char %s[];\nvoid *__imp_%s = (void *)%s;\n' "$s" "$s" "$s" > "imp_$s.c"
  done < "$dir/shims"
  find . -name 'imp_*.c' | xargs cc -O2 -c )

# A static library's DllMain is never called in an .exe, but GTK's, GDK's,
# libthai's... clash with each other and with epoxy's (which QEMU links on
# its own, and keeps). Rename them in copies: GTK, GDK and ATK below; the
# rest under their own names, found first through the -L that the .pc
# copies put ahead of MSYS2's.
for l in $(pkg-config --static --libs-only-l gtk+-3.0 | tr ' ' '\n' | sed -n 's/^-l//p' | sort -u); do
    case " $shimmed epoxy " in *" $l "*) continue ;; esac
    [ -f "$lib/lib$l.a" ] || continue
    nm -g --defined-only "$lib/lib$l.a" 2>/dev/null | grep -q ' T DllMain$' || continue
    objcopy --redefine-sym "DllMain=${l%%-*}_dll_main_unused" "$lib/lib$l.a" "$dir/lib/lib$l.a"
    echo "renamed DllMain in lib$l.a" >&2
done
for a in $shimmed; do
    objcopy --redefine-sym "DllMain=${a%%-*}_dll_main_unused" "$lib/lib$a.a" "$dir/lib/lib$a-imp.a"
    find "$dir/obj" -name 'imp_*.o' | xargs ar q "$dir/lib/lib$a-imp.a"
    ranlib "$dir/lib/lib$a-imp.a"
done

# the .pc files naming those libraries, pointed at the copies
for pc in "$pcdir"/gtk+-3.0.pc "$pcdir"/gtk+-win32-3.0.pc "$pcdir"/gdk-3.0.pc \
          "$pcdir"/gdk-win32-3.0.pc "$pcdir"/atk.pc; do
    [ -f "$pc" ] || continue
    # (MSYS2's pkgconf resets a .pc file's prefix= from where the file is:
    # spell the real one out instead)
    sed -e "s#\${prefix}#$(cygpath -m "$prefix")#g" \
        -e "s#-lgtk-3\\b#-L$(cygpath -m "$dir/lib") -lgtk-3-imp#" \
        -e "s#-lgdk-3\\b#-L$(cygpath -m "$dir/lib") -lgdk-3-imp#" \
        -e "s#-latk-1.0\\b#-L$(cygpath -m "$dir/lib") -latk-1.0-imp#" \
        "$pc" > "$dir/lib/pkgconfig/${pc##*/}"
done
echo "PKG_CONFIG_PATH=$(cygpath -m "$dir/lib/pkgconfig")"
