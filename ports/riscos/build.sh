#!/usr/bin/env bash
# The RISC OS personality: the riscos program (src/ here), built with ossys-cc, and its manifest. Installed as
# /usr/bin/riscos and /usr/lib/personalities/riscos.json (personality.json beside this file), which is all the base
# needs to know of it: the Personalities module reads every manifest in that directory, so the files the manifest
# recognises are started by the program it names, and Configure ▸ System lists it. The program is built in
# .cache/riscos/bin/riscos (with fetch.ts's modules and the add-on beside it there) and copied into the ports' tree.
# With --native, also a build for the build machine itself into .cache/riscos/native/riscos (for quick runs).
#
# The screen's window is OSSys's (the base's packages/c: the C bindings and the desktop program's layer).
# It setjmps and longjmps (aborts, errors, the top level) but never forks: -ossys-sjlj, no Asyncify.
#
# RISC OS 5's modules are not built here: node <this directory>/tools/fetch.ts fetches them into .cache/riscos, and
# tools/addon.ts packs them as the add-on that riscos fetches at its first start (each run from the base checkout).
# Build-time settings:
#   OSSYS_RISCOS_ADDON_URL   (in the environment or the base's .env) the add-on's address on the site that serves
#                            OSSys; unset by default, and riscos then says it is not set. The archive's SHA-256 comes
#                            from addon.lock beside this file.
#   OSSYS_RISCOS_MODULES=1   (development only) the fetched modules go into the image as well, as /usr/lib/riscos/Modules
#                            with their LICENCE, so that riscos needs no add-on; otherwise any staged by an earlier run
#                            are taken out again.
source "${OSSYS_ROOT:?the base checkout: pnpm ports sets it}/toolchains/ports/lib.sh"
here="$(port riscos)"
work="$repo/.cache/riscos"
mkdir -p "$work/bin"

if [ -z "${OSSYS_RISCOS_ADDON_URL:-}" ] && [ -f "$repo/.env" ]; then
  OSSYS_RISCOS_ADDON_URL=$(sed -n 's/^OSSYS_RISCOS_ADDON_URL=//p' "$repo/.env" | tail -n 1)
fi
addon_sha=$(sed -n 's/.*"sha256": *"\([0-9a-f]\{64\}\)".*/\1/p' "$here/addon.lock" 2>/dev/null || true)
addon_defs=(-DRISCOS_ADDON_URL="\"${OSSYS_RISCOS_ADDON_URL:-}\"" -DRISCOS_ADDON_SHA256="\"$addon_sha\"")
srcs=("$here"/src/*.c)
c="$repo/packages/c"

if ! up_to_date riscos "${srcs[@]}" "$here"/src/*.h "$here/addon.lock" "$here/personality.json" "$c/ossys.c" "$c/wimp.c" \
    "$c/include/ossys.h" "$c"/include/ossys/*.h <(printf '%s\n' "${OSSYS_RISCOS_ADDON_URL:-}") \
    || [ ! -f "$work/bin/riscos" ] || [ ! -f "$out/usr/bin/riscos" ]; then
  "$repo/toolchains/musl/ossys-cc" -O2 -ossys-sjlj -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Werror -Wl,--strip-all \
    "${addon_defs[@]}" -I"$c/include" -o "$work/bin/riscos" "${srcs[@]}" "$c/ossys.c" "$c/wimp.c" -lm
  # Marked as the confined personality riscos's program: a custom section "ossys.confine" holding its
  # name, appended (20 bytes: the name's length, 13, the name, then "riscos"). The kernel holds it to that reach.
  printf '\000\024\015ossys.confineriscos' >> "$work/bin/riscos"
  install -D -m 755 "$work/bin/riscos" "$out/usr/bin/riscos"
  install -D -m 644 "$here/personality.json" "$out/usr/lib/personalities/riscos.json"
  mark_built riscos
  echo "port: riscos -> $out/usr/bin/riscos"
fi

# The modules in the image (development only), or none.
rm -rf "$out/usr/lib/riscos"
if [ "${OSSYS_RISCOS_MODULES:-}" = 1 ]; then
  [ -f "$work/System/Modules/Index" ] || { echo "riscos: OSSYS_RISCOS_MODULES=1, but no modules in $work/System: run node $here/tools/fetch.ts" >&2; exit 1; }
  mkdir -p "$out/usr/lib/riscos"
  cp -R "$work/System/Modules" "$out/usr/lib/riscos/Modules"
  install -m 644 "$work/System/LICENCE" "$out/usr/lib/riscos/LICENCE"
  echo "port: riscos: the modules -> $out/usr/lib/riscos"
fi

if [ "${1:-}" = --native ]; then
  mkdir -p "$work/native"
  gcc -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Werror "${addon_defs[@]}" -o "$work/native/riscos" "${srcs[@]}" -lm
  echo "built $work/native/riscos"
fi
