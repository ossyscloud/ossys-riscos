#!/usr/bin/env bash
# The RISC OS personality: the riscos program (src/ here), built with ossys-cc, and its manifest. Installed as
# /usr/bin/riscos and /usr/lib/personalities/riscos.json (personality.json beside this file), which is all the base
# needs to know of it: the Personalities module reads every manifest in that directory, so the files the manifest
# recognises are started by the program it names, and Configure ▸ System lists it (and shows Configure ▸ RISC OS, the
# section in configure/ here, installed beside the manifest in /usr/lib/personalities/riscos). The program is built in
# .cache/riscos/bin/riscos (with fetch.ts's modules and the add-on beside it there) and copied into the ports' tree.
# With --native, also a build for the build machine itself into .cache/riscos/native/riscos (for quick runs).
#
# The screen's window is OSSys's (the base's packages/c: the C bindings and the desktop program's layer).
# It setjmps and longjmps (aborts, errors, the top level) but never forks: -ossys-sjlj, no Asyncify. It translates hot
# ARM code into WebAssembly while it runs (src/jit.c, ADR 0086's facility): -ossys-jit, a table that can grow.
# RISCOS_JIT_CHECK=1 also builds the translator's checking build (every block run both ways and compared; slow):
# into .cache/riscos/check/riscos, not installed.
#
# RISC OS 5's modules are not built here: node <this directory>/tools/fetch.ts fetches them into .cache/riscos, and
# tools/addon.ts packs them as the add-on that riscos fetches at its first start (each run from the base checkout).
# Build-time settings:
#   OSSYS_RISCOS_ADDON_URL   (in the environment or the base's .env) the add-on's address on the site that serves
#                            OSSys; unset by default, and riscos then says it is not set. The archive's SHA-256 comes
#                            from addon.lock beside this file.
#   OSSYS_RISCOS_MODULES=1   the image gets /usr/systems/riscos, a directory of the group riscos (component.json's
#                            image-groups), which only that group's members see and the gate gives only to them, in two
#                            halves. system/ is the add-on's contents, laid out as it unpacks (System/Modules with its
#                            Index and the system font, Tools/26bit, LICENCE, Licences/, Manifest.json: tools/addon.ts
#                            makes them from .cache/riscos), which riscos uses in place, so that nothing is fetched or
#                            kept in /home. riscos/ is OSSys's: !Boot, which the Filer runs at start-up (the manifest's
#                            `start`: RISC OS 5's file-type sprites as PNG files, built here with riscos --sprites, and
#                            the run actions of the types the ROM's applications and the applications beside it open),
#                            and those applications (ports/riscos/riscos/!Name, none yet), each one's !Boot read here.
#   OSSYS_RISCOS_APPS=<dir>  (in the environment or the base's .env; only with OSSYS_RISCOS_MODULES=1) a directory of RISC
#                            OS applications of the builder's own, laid out as /usr/systems/riscos/riscos should be
#                            (directories of applications, at any depth): copied there beside the !Boot (a !Boot at its
#                            top is refused), and each application in it read as those above, its lines naming its path
#                            in the image. Unset, or set empty in the environment, nothing is added.
#                            With them, the application /apps/Utilities/!RISCOS (apps/ of the component), which opens
#                            riscos/ in the Filer, the group's too, staged in .cache/ports/systems/riscos-apps.
#                            Staged in .cache/ports/systems/riscos, never in out/, which goes into the image whole;
#                            without it, anything staged by an earlier run is taken out again.
source "${OSSYS_ROOT:?the base checkout: pnpm ports sets it}/toolchains/ports/lib.sh"
here="$(port riscos)"
work="$repo/.cache/riscos"
mkdir -p "$work/bin"

if [ -z "${OSSYS_RISCOS_ADDON_URL:-}" ] && [ -f "$repo/.env" ]; then
  OSSYS_RISCOS_ADDON_URL=$(sed -n 's/^OSSYS_RISCOS_ADDON_URL=//p' "$repo/.env" | tail -n 1)
fi
# A directory laid out as /usr/systems/riscos/riscos should be, of the builder's own applications (see the header).
if [ -z "${OSSYS_RISCOS_APPS+set}" ] && [ -f "$repo/.env" ]; then
  OSSYS_RISCOS_APPS=$(sed -n 's/^OSSYS_RISCOS_APPS=//p' "$repo/.env" | tail -n 1)
fi
own_apps="${OSSYS_RISCOS_APPS:-}"
[ "$own_apps" = / ] || own_apps="${own_apps%/}"
addon_sha=$(sed -n 's/.*"sha256": *"\([0-9a-f]\{64\}\)".*/\1/p' "$here/addon.lock" 2>/dev/null || true)
addon_defs=(-DRISCOS_ADDON_URL="\"${OSSYS_RISCOS_ADDON_URL:-}\"" -DRISCOS_ADDON_SHA256="\"$addon_sha\"")
srcs=("$here"/src/*.c)
c="$repo/packages/c"

if ! up_to_date riscos "${srcs[@]}" "$here"/src/*.h "$here/addon.lock" "$here/personality.json" "$here"/configure/* "$c/ossys.c" "$c/wimp.c" \
    "$c/include/ossys.h" "$c"/include/ossys/*.h <(printf '%s\n' "${OSSYS_RISCOS_ADDON_URL:-}") \
    || [ ! -f "$work/bin/riscos" ] || [ ! -f "$out/usr/bin/riscos" ]; then
  "$repo/toolchains/musl/ossys-cc" -O2 -ossys-sjlj -ossys-jit -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Werror -Wl,--strip-all \
    "${addon_defs[@]}" -I"$c/include" -o "$work/bin/riscos" "${srcs[@]}" "$c/ossys.c" "$c/wimp.c" -lm
  # Marked as the confined personality riscos's program: a custom section "ossys.confine" holding its
  # name, appended (20 bytes: the name's length, 13, the name, then "riscos"). The kernel holds it to that reach.
  printf '\000\024\015ossys.confineriscos' >> "$work/bin/riscos"
  install -D -m 755 "$work/bin/riscos" "$out/usr/bin/riscos"
  install -D -m 644 "$here/personality.json" "$out/usr/lib/personalities/riscos.json"
  # Configure ▸ RISC OS, the section the manifest names (desktop.configure), and its picture.
  install -D -m 644 -t "$out/usr/lib/personalities/riscos" "$here/configure/Configure.json" "$here/configure/personality_riscos.svg"
  mark_built riscos
  echo "port: riscos -> $out/usr/bin/riscos"
fi

# The translator's checking build (RISCOS_JIT_CHECK=1), for running workloads with every translated block compared.
if [ "${RISCOS_JIT_CHECK:-}" = 1 ]; then
  mkdir -p "$work/check"
  "$repo/toolchains/musl/ossys-cc" -O2 -ossys-sjlj -ossys-jit -DJIT_CHECK -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Werror \
    "${addon_defs[@]}" -I"$c/include" -o "$work/check/riscos" "${srcs[@]}" "$c/ossys.c" "$c/wimp.c" -lm
  printf '\000\024\015ossys.confineriscos' >> "$work/check/riscos"
  echo "port: riscos: the translator's checking build -> $work/check/riscos"
fi

# RISC OS's system files for the image's /usr/systems/riscos, the group riscos's, or none: the add-on, made again
# from .cache/riscos (the same bytes as the one addon.lock names, from the same inputs) and unpacked there. (Where an
# earlier recipe put the modules, out/usr/lib/riscos, they are taken out too: nothing of them may be anywhere else.)
rm -rf "$out/usr/lib/riscos" "$ports/systems/riscos" "$ports/systems/riscos-apps" "$work/addon-image"
if [ "${OSSYS_RISCOS_MODULES:-}" = 1 ]; then
  [ -f "$work/System/Modules/Index" ] || { echo "riscos: OSSYS_RISCOS_MODULES=1, but no modules in $work/System: run node $here/tools/fetch.ts" >&2; exit 1; }
  node "$here/tools/addon.ts" --no-lock --cache="$work" --out="$work/addon-image" >/dev/null
  sys="$ports/systems/riscos"
  mkdir -p "$sys/system"
  tar -xf "$work"/addon-image/riscos-addon-*.tar -C "$sys/system" --no-same-owner
  rm -rf "$work/addon-image"
  echo "port: riscos: RISC OS's system files -> $sys/system (the image's /usr/systems/riscos/system, the group riscos's)"
  # The application that opens OSSys's half below (the component's apps/Utilities/!RISCOS): the group's as the tree it
  # opens is (component.json's image-groups), so it is in the image only with that tree, and only its members see it.
  mkdir -p "$ports/systems/riscos-apps/Utilities"
  cp -R "$here/../../apps/Utilities/!RISCOS" "$ports/systems/riscos-apps/Utilities/"

  # OSSys's half, /usr/systems/riscos/riscos: converted here by the build machine's riscos (never at start-up).
  native="$work/native/riscos"
  if [ ! -x "$native" ] || [ -n "$(find "${srcs[@]}" "$here"/src/*.h -newer "$native" -print -quit)" ]; then
    mkdir -p "$work/native"
    gcc -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Werror "${addon_defs[@]}" -o "$native" "${srcs[@]}" -lm
  fi
  boot="$sys/riscos/!Boot"
  image=/usr/systems/riscos
  mkdir -p "$boot/Sprites"
  # RISC OS 5's file-type sprites: the Wimp's own sprite files, in two sizes of the same pictures (the ROM's, 34 pixels for 90
  # dots an inch, and the theme's Sprites11, 68 pixels for 180), converted to PNG files named as the personality's sprites
  # (riscos_file_xxx) for each type the Filer can ask for, each with the larger as its companion (riscos_file_xxx@2x), and
  # kept apart from OSSys's.
  rm -rf "$work/Sprites"
  node "$here/tools/sprites.ts" extract "$work/System/Modules/Messages,ffa" "$work/Sprites/Wimp,ff9"
  node "$here/tools/sprites.ts" extract11 "$work" "$work/Sprites/Wimp11,ff9"
  "$native" --sprites "$work/Sprites/Wimp,ff9" "$work/Sprites/png"
  "$native" --sprites "$work/Sprites/Wimp11,ff9" "$work/Sprites/png11"
  node "$here/tools/sprites.ts" select "$boot/Sprites" "$here/personality.json" "$work/Sprites/png" "$work/Sprites/png11"
  {
    echo "# RISC OS's part of the desktop's start-up, run by the Filer for the group riscos before the user's own !Boot: plain"
    echo "# 'filer' lines, nothing started. Made by the personality's recipe: a block of lines for each application beside it."
    echo "# The file types RISC OS 5's Wimp has pictures of (the sprites are RISC OS Open's, Apache-2.0: LICENCE here)."
    echo 'filer sprites $APP/Sprites'
    echo "# The ROM's !Draw and !Paint open Draw files and sprite files."
    echo "filer type aff /usr/bin/riscos -open Resources:Apps.!Draw"
    echo "filer type ff9 /usr/bin/riscos -open Resources:Apps.!Paint"
  } > "$boot/!Boot"
  # The applications beside it, each with its !Boot read (outside the machine) for its sprites and the types it opens.
  if [ -d "$here/riscos" ]; then
    for app in "$here"/riscos/'!'*/; do
      [ -d "$app" ] || continue
      name=$(basename "$app")
      cp -r "$app" "$sys/riscos/$name"
      "$native" --boot "$sys/riscos/$name" "$work/Sprites/$name.lines" --into "$boot/Apps/$name"
      { echo "# $name"; sed -e "s|\$APP|$image/riscos/$name|g" -e "s|$sys|$image|g" "$work/Sprites/$name.lines"; } >> "$boot/!Boot"
    done
  fi
  # The builder's own applications (OSSYS_RISCOS_APPS), copied beside the !Boot, and each application in them, at
  # any depth (a !Name directory with a !Run,feb, not looked inside), read as those above, its sprites in
  # !Boot/Added/<its path>: those its !Boot left in the Wimp's sprite pool when it was run by the build machine (below,
  # with the resources' variables and those of the applications before it, as RISC OS's Filer runs it), else those
  # the reading finds. Its lines, with its real path, go in its directory's .filer-boot under "# <its name>",
  # which the Filer reads when a viewer first shows the directory (in place of reading each application's !Boot in the
  # browser); only the file types it opens go in the !Boot, so the desktop's start loads none of their sprites. One that
  # cannot be read in time is left without them.
  # (For the awk below: swap(s, a, b) puts b for each a in s; paths(s, from, to) puts the host directory to for from,
  # as a host path and as the personality names it outside $, Unix:/ and the components as RISC OS's, dots as '/'.)
  ro_paths='function swap(s, a, b,   i, o) { o = ""; while ((i = index(s, a)) > 0) { o = o substr(s, 1, i - 1) b; s = substr(s, i + length(a)) } return o s }
    function ro(p,   n, c, i, o) { n = split(substr(p, 2), c, "/"); o = "Unix:/"; for (i = 1; i <= n; i++) { gsub(/\./, "/", c[i]); o = o (i > 1 ? "." : "") c[i] } return o }
    function paths(s, a, b) { return swap(swap(s, a, b), ro(a), ro(b)) }'
  if [ -n "$own_apps" ]; then
    if [ ! -d "$own_apps" ]; then
      echo "riscos: OSSYS_RISCOS_APPS ($own_apps) is not a directory: no applications of its added" >&2
    elif [ -n "$(find "$own_apps" -mindepth 1 -maxdepth 1 \( -iname '!boot' -o -iname '!boot,*' \) -print -quit)" ]; then
      echo "riscos: OSSYS_RISCOS_APPS ($own_apps) has a !Boot at its top: /usr/systems/riscos/riscos/!Boot is the recipe's own, so the directory is refused" >&2
      exit 1
    else
      cp -R --preserve=timestamps "$own_apps/." "$sys/riscos/"
      # (What the Wimp's sprite pool holds after each application's !Boot is run below, by its path, -sprites.)
      pools=$(mktemp -d /tmp/riscos-pools-XXXXXX)
      pool_of() { printf '%s/%s' "$pools" "$(printf '%s' "$1" | tr -c 'A-Za-z0-9!_+.,/-' '_')"; }
      # Its Resources directory, if it has one, holds resource applications (!System, !Fonts, ...), as RISC OS's
      # !Boot.Resources does: their !Boot files are run here, once, each in turn (!System first) by the build machine's
      # riscos, on a copy (whatever they write is thrown away), then the files of Resources/PreDesk (modules loaded,
      # anything else run), as RISC OS's boot sequence would. The variables that leaves set or changed go in
      # !Boot/Variables, with the copy's path made the image's, and the modules it loaded from outside the system's in
      # !Boot/Modules; the personality takes both at every start (main.c), so nothing of it is run in the browser.
      # The personality's own choices and scrap directories, which are writable, are never taken from them.
      if [ -d "$own_apps/Resources" ]; then
        run=$(mktemp -d /tmp/riscos-resources-XXXXXX)
        cp -R "$own_apps/Resources" "$run/"
        res=(RISCOS_CHOICES="$run/choices" RISCOS_SCRAP="$run/scrap" RISCOS_MODULES="$sys/system/System/Modules" RISCOS_ROOT="$run/home")
        mkdir -p "$run/home"
        env "${res[@]}" timeout 20 "$native" -vars "$run/base" Echo >/dev/null 2>&1 || true
        cp "$run/base" "$run/vars"
        : > "$run/loaded"; : > "$run/set"; : > "$run/failed"
        booted=0
        while IFS= read -r -d '' r; do
          [ -f "$r/!Boot,feb" ] || continue
          pool=$(pool_of "Resources/${r##*/}"); mkdir -p "${pool%/*}"
          LC_ALL=C sort "$run/vars" > "$run/before"
          env "${res[@]}" timeout 20 "$native" -vars "$run/vars" -loaded "$run/loaded" -sprites "$pool" -run "$r/!Boot,feb" >/dev/null 2>&1 \
            || { echo "riscos: Resources/${r##*/}: its !Boot ended with an error or did not end in time: what it had set by then is kept" >&2; echo "Resources/${r##*/}" >> "$run/failed"; }
          # (What each set or changed, for the file types it runs, below.)
          LC_ALL=C sort "$run/vars" | LC_ALL=C comm -13 "$run/before" - | sed "s|^|Resources/${r##*/}\t|" >> "$run/set"
          booted=$((booted + 1))
        done < <({ [ ! -d "$run/Resources/!System" ] || printf '%s\0' "$run/Resources/!System"; find "$run/Resources" -mindepth 1 -maxdepth 1 -type d -name '!*' ! -name '!System' -print0 | LC_ALL=C sort -z; })
        if [ -d "$run/Resources/PreDesk" ]; then
          for f in "$run/Resources/PreDesk"/*; do
            [ -f "$f" ] || continue
            leaf="${f##*/}"
            case "$leaf" in *,ffa) echo "RMLoad Unix:$run/Resources/PreDesk.${leaf%,ffa}" ;; *) echo "Run Unix:$run/Resources/PreDesk.${leaf%,???}" ;; esac
          done > "$run/predesk,feb"
          env "${res[@]}" timeout 20 "$native" -vars "$run/vars" -loaded "$run/loaded" -run "$run/predesk,feb" >/dev/null 2>&1 \
            || echo "riscos: Resources/PreDesk: not all of it could be loaded or run" >&2
        fi
        swap=''"$ro_paths"'
          { print paths(paths($0, ENVIRON["FROM"], ENVIRON["TO"]), ENVIRON["SYSFROM"], ENVIRON["SYSTO"]) }'
        LC_ALL=C sort "$run/base" > "$run/base.sorted"
        LC_ALL=C sort "$run/vars" | LC_ALL=C comm -13 "$run/base.sorted" - | grep -v '^#' \
          | grep -Eiv '^[0-9]+ (Obey\$Dir|Wimp\$Scrap|Wimp\$ScrapDir|Choices\$Write|Choices\$Path|Sys\$ReturnCode|Sys\$RCLimit) ' \
          | FROM="$run/Resources" TO="$image/riscos/Resources" SYSFROM="$sys/system" SYSTO="$image/system" awk "$swap" > "$boot/Variables"
        # (And where they are, as RISC OS's boot sets it for !Boot.Resources: some applications look there by name. Its
        # Boot$Dir is the !Boot here, whose Resources is a link to them, so that <Boot$Dir>.Resources names them too, and
        # <Boot$Dir>.^.Apps and the rest the directories beside it, as on RISC OS's disc.)
        printf '0 BootResources$Dir Unix:%s\n0 BootResources$Path Unix:%s.\n' "$image/riscos/Resources" "$image/riscos/Resources" >> "$boot/Variables"
        printf '0 Boot$Dir Unix:/%s\n' "$(printf '%s' "${image#/}/riscos/!Boot" | tr '/' '.')" >> "$boot/Variables"
        ln -sfn ../Resources "$boot/Resources"
        awk -F '\t' '!seen[$1]++' "$run/loaded" | FROM="$run/Resources" TO="$image/riscos/Resources" SYSFROM="$sys/system" SYSTO="$image/system" awk "$swap" > "$boot/Modules"
        [ -s "$boot/Modules" ] || rm -f "$boot/Modules"
        res_run="$run"
        echo "port: riscos: $booted resource applications booted: $(wc -l < "$boot/Variables") variables, $( [ -f "$boot/Modules" ] && wc -l < "$boot/Modules" || echo 0) modules for every start"
      fi
      # What each application's own !Boot sets, as RISC OS has it once the Filer has seen the application: every one
      # with a !Boot is run here in turn, in the order of their paths, each after the last (so the last to set a variable
      # wins, as with file types), from where the resources left the variables. What they write in the tree goes in a
      # shadow thrown away with the rest (RISCOS_SHADOW_TREE). The variables new to them go in !Boot/AppVariables, which
      # the personality takes from when a variable is first asked for (vars_lazy); one they changed that was set before
      # (Run$Path, a resource's) goes in !Boot/Variables, taken at every start. A variable two applications set
      # differently is listed. Values naming the throwaway choices or scrap directories are left out. The sprites each
      # leaves in the Wimp's pool are kept too (-sprites), for the lines of its directory's .filer-boot below.
      # (The tree is reached through a link of a name with no dot in it, as the image's own has none: RISC OS names of
      # the build's paths, Unix:/ and their components, then become the image's by changing the link's path alone.)
      av=$(mktemp -d /tmp/riscos-appvars-XXXXXX) avsys=$(mktemp -d /tmp/riscos-appsys-XXXXXX)
      ln -s "$sys" "$avsys/s"
      mkdir -p "$av/home"
      avenv=(RISCOS_CHOICES="$av/choices" RISCOS_SCRAP="$av/scrap" RISCOS_MODULES="$avsys/s/system/System/Modules" RISCOS_ROOT="$av/home" RISCOS_SHADOW_TREE="$avsys/s" RISCOS_APPVARS=)
      if [ -n "${res_run:-}" ]; then cp "$res_run/vars" "$av/vars"; else env "${avenv[@]}" timeout 20 "$native" -vars "$av/vars" Echo >/dev/null 2>&1 || true; fi
      LC_ALL=C sort "$av/vars" > "$av/start"
      : > "$av/set"; : > "$av/booted"; : > "$av/loaded"
      cp "$av/vars" "$av/vars0"
      app_boots=0 app_failed=0 started=$SECONDS
      while IFS= read -r -d '' app; do
        [ -f "$app/!Boot,feb" ] && [ -n "$(find "$app" -mindepth 1 -maxdepth 1 -iname '!run,feb' -print -quit)" ] || continue
        rel="${app#"$sys/riscos/"}"
        LC_ALL=C sort "$av/vars" > "$av/before"
        pool=$(pool_of "$rel"); mkdir -p "${pool%/*}"
        env "${avenv[@]}" timeout 10 "$native" -vars "$av/vars" -loaded "$av/loaded" -sprites "$pool" -run "$avsys/s/riscos/$rel/!Boot,feb" >/dev/null 2>&1 || app_failed=$((app_failed + 1))
        LC_ALL=C sort "$av/vars" | LC_ALL=C comm -13 "$av/before" - | sed "s|^|$rel\t|" >> "$av/set"
        printf '%s\0' "$rel" >> "$av/booted"
        app_boots=$((app_boots + 1))
      done < <(find "$sys/riscos" -mindepth 1 -path "$sys/riscos/!Boot" -prune -o -path "$sys/riscos/Resources" -prune -o -type d -name '!*' -prune -print0 | LC_ALL=C sort -z)
      AV="$av" RES="${res_run:-/nonexistent/}" SYS="$avsys/s" IMG="$image" BUILD="$ports" awk -F '\t' '
        '"$ro_paths"'
        BEGIN { while ((getline l < (ENVIRON["AV"] "/start")) > 0) { split(l, w, " "); before[tolower(w[2])] = 1 } }
        {
          line = $2; split(line, w, " "); name = w[2]
          if (substr(line, 1, 1) == "#") next
          if (tolower(name) ~ /^(obey\$dir|wimp\$scrap|wimp\$scrapdir|choices\$write|choices\$path|sys\$returncode|sys\$rclimit)$/) next
          line = paths(paths(line, ENVIRON["RES"] "/Resources", ENVIRON["IMG"] "/riscos/Resources"), ENVIRON["SYS"], ENVIRON["IMG"])
          if (index(line, "/tmp/riscos-") || index(line, "Unix:/tmp.riscos-") || index(line, ENVIRON["BUILD"]) || index(line, ro(ENVIRON["BUILD"])) || index(line, "/workspace./")) { dropped++; print $1 ": " line > (ENVIRON["AV"] "/dropped-lines"); next }
          k = tolower(name); value = substr(line, length(w[1]) + length(name) + 3)
          if (k in last && last[k] != value && !(k in clash)) clash[k] = by[k]
          if (k in clash && index(" " clash[k] ", ", " " $1 ", ") == 0) clash[k] = clash[k] ", " $1
          last[k] = value; by[k] = $1; out[k] = line; if (!(k in order)) { order[k] = ++n; keys[n] = k }
        }
        END {
          for (i = 1; i <= n; i++) { k = keys[i]; print out[k] > (ENVIRON["AV"] "/" ((k in before) ? "eager" : "lazy")) }
          for (k in clash) print out[k] " (" clash[k] ")" > (ENVIRON["AV"] "/clashes")
          printf "%d\n", dropped > (ENVIRON["AV"] "/dropped")
        }' "$av/set"
      [ -f "$av/eager" ] && cat "$av/eager" >> "$boot/Variables"
      rm -f "$boot/AppVariables"
      if [ -f "$av/lazy" ]; then
        cp "$av/lazy" "$boot/AppVariables"
        # (Which names it holds, in the file read at every start: a variable not found that it cannot hold reads nothing.)
        "$native" --lazy-filter "$boot/AppVariables" >> "$boot/Variables"
      fi
      # And the modules they loaded from their own files (a helper, a replacement for a system command an alias they set
      # names), as RISC OS keeps them once the Filer has run the !Boot: in !Boot/Modules after the resources' own, known
      # at every start and loaded when first used. (The first of a title wins.)
      if [ -s "$av/loaded" ]; then
        { [ ! -f "$boot/Modules" ] || cat "$boot/Modules"
          FROM="$avsys/s" TO="$image" awk "$ro_paths"' { print paths($0, ENVIRON["FROM"], ENVIRON["TO"]) }' "$av/loaded"; } \
          | awk -F '\t' '!seen[$1]++' > "$av/modules"
        mv "$av/modules" "$boot/Modules"
      fi
      echo "port: riscos: $app_boots applications' !Boot run ($app_failed ended with an error or not in time, $((SECONDS - started)) s): $( [ -f "$av/lazy" ] && wc -l < "$av/lazy" || echo 0) variables when first asked for, $( [ -f "$av/eager" ] && wc -l < "$av/eager" || echo 0) changed at every start, $(cat "$av/dropped") left out"
      if [ -s "$av/clashes" ]; then
        echo "port: riscos: variables applications set differently (the value kept, then the applications in order: the last wins):"
        LC_ALL=C sort "$av/clashes" | sed 's/^/  /'
      fi
      if [ -s "$av/dropped-lines" ]; then
        echo "port: riscos: variables left out, naming the build's own directories:"
        sed 's/^/  /' "$av/dropped-lines"
      fi
      # The file types each claims: those it runs (Alias$@RunType_xxx) when RISC OS's Filer has seen it first, whatever
      # its !Boot did to set them. Its !Boot is run again, alone, from where the resources left the variables (each run
      # in choices, scrap and a shadow of its own, several at once): run one after another, as above, one that claims a
      # type only if nobody has would lose it to one before it. A resource application's are those its own run among
      # the resources set. One whose run failed or set nothing has those --boot reads from its Set lines.
      alone="$av/alone" k=0 most=$(nproc 2>/dev/null || echo 4) alone_started=$SECONDS
      mkdir -p "$alone"; : > "$av/all-set"; : > "$av/all-failed"
      while IFS= read -r -d '' rel; do
        k=$((k + 1)); d="$alone/$k"; mkdir -p "$d/home"; printf '%s' "$rel" > "$d/rel"; cp "$av/vars0" "$d/vars"
        ( env "${avenv[@]}" RISCOS_CHOICES="$d/choices" RISCOS_SCRAP="$d/scrap" RISCOS_ROOT="$d/home" timeout 10 "$native" -vars "$d/vars" -run "$avsys/s/riscos/$rel/!Boot,feb" >/dev/null 2>&1 || : > "$d/failed" ) &
        while [ "$(jobs -rp | wc -l)" -ge "$most" ]; do wait -n || true; done
      done < "$av/booted"
      wait
      for ((i = 1; i <= k; i++)); do
        d="$alone/$i"; rel=$(cat "$d/rel")
        LC_ALL=C sort "$d/vars" | LC_ALL=C comm -13 "$av/start" - | REL="$rel" awk '{ print ENVIRON["REL"] "\t" $0 }' >> "$av/all-set"
        [ ! -f "$d/failed" ] || printf '%s\n' "$rel" >> "$av/all-failed"
      done
      [ -z "${res_run:-}" ] || { cat "$res_run/set" >> "$av/all-set"; cat "$res_run/failed" >> "$av/all-failed"; }
      echo "port: riscos: $k applications' !Boot run again alone for the file types each claims ($(wc -l < "$av/all-failed") of these runs and the resources' ended with an error or not in time, $((SECONDS - alone_started)) s)"
      read_apps=0 unread=0 from_pool=0 typed_run=0 typed_read=0 started=$SECONDS
      while IFS= read -r -d '' app; do
        [ -n "$(find "$app" -mindepth 1 -maxdepth 1 -iname '!run,feb' -print -quit)" ] || continue
        rel="${app#"$own_apps/"}" app="$sys/riscos/${app#"$own_apps/"}"
        key=$(printf '%s' "$rel" | tr -c 'A-Za-z0-9!_+.,/-' '_')
        into="$boot/Added/$key" pool="$pools/$key"
        mkdir -p "$into"
        REL="$rel" awk -F '\t' '$1 == ENVIRON["REL"] { print substr($0, length($1) + 2) }' "$av/all-set" > "$work/Sprites/added.vars"
        types=()
        if [ -s "$work/Sprites/added.vars" ] && ! grep -qxF -- "$rel" "$av/all-failed"; then types=(--types "$work/Sprites/added.vars"); typed_run=$((typed_run + 1)); else typed_read=$((typed_read + 1)); fi
        if timeout 20 "$native" --boot "$app" "$work/Sprites/added.lines" --into "$into" "${types[@]}" >/dev/null 2>&1; then
          # The sprites its !Boot left in the Wimp's pool when it was run above, if it left any, in place of those read.
          if [ -d "$pool" ] && [ -n "$(ls -A "$pool")" ]; then
            rm -rf "$into"; mkdir -p "$into"; mv "$pool" "$into/1"
            { echo "filer sprites $into/1"; grep -v '^filer sprites ' "$work/Sprites/added.lines" || true; } > "$work/Sprites/added.pool"
            mv "$work/Sprites/added.pool" "$work/Sprites/added.lines"
            from_pool=$((from_pool + 1))
          fi
          APP="$image/riscos/$rel" FROM="$sys" TO="$image" awk '
            '"$ro_paths"'
            { print paths(swap($0, "$APP", ENVIRON["APP"]), ENVIRON["FROM"], ENVIRON["TO"]) }' "$work/Sprites/added.lines" > "$work/Sprites/added.real"
          { echo "# ${app##*/}"; cat "$work/Sprites/added.real"; } >> "${app%/*}/.filer-boot"
          if grep -q '^filer type ' "$work/Sprites/added.real"; then
            { echo "# $rel"; grep '^filer type ' "$work/Sprites/added.real"; } >> "$boot/!Boot"
          fi
          read_apps=$((read_apps + 1))
        else
          echo "riscos: $rel: its !Boot could not be read in time: left without its sprites and file types" >&2
          rm -rf "$into"; unread=$((unread + 1))
        fi
      done < <(find "$own_apps" -mindepth 1 -type d -name '!*' -prune -print0 | LC_ALL=C sort -z)
      [ ! -d "$boot/Added" ] || find "$boot/Added" -depth -type d -empty -delete
      rm -rf "$av" "$avsys" "${res_run:-}" "$pools"
      # (The last line for a type wins: the ROM's !Draw and !Paint keep theirs over any application's here.)
      { echo "# The ROM's !Draw and !Paint keep Draw files and sprite files."
        echo "filer type aff /usr/bin/riscos -open Resources:Apps.!Draw"
        echo "filer type ff9 /usr/bin/riscos -open Resources:Apps.!Paint"
      } >> "$boot/!Boot"
      echo "port: riscos: $read_apps applications from OSSYS_RISCOS_APPS read ($from_pool with the sprites their !Boot left in the Wimp's pool, $unread left without; the types of $typed_run from the run of their !Boot, of $typed_read from its reading; $((SECONDS - started)) s)"
    fi
  fi
  {
    echo "The pictures in Sprites/ are RISC OS 5's: the file-type sprites of the Wimp's Sprites file at 34 by 34 pixels (RISC OS"
    echo "Open's Sources/Desktop/Wimp/Resources/UK/Sovereign/Sprites,ff9 in the IOMD source tree 5.31, the bytes of the IOMD ROM"
    echo "image 5.30's resources, which is where the build takes them), each with its companion, the same picture at 68 by 68, from the"
    echo "Wimp's Sprites11 file (.../Sovereign/DiscSprites/Sprites11,ff9: the same bytes as"
    echo "!Boot/Resources/!ThemeDefs/Themes/Sovereign/Sprites11 in RISC OS Open's stable hard disc image 5.30, which is where the build"
    echo "takes it from). They are converted to PNG files by OSSys's riscos (riscos --sprites) and the image data compressed"
    echo "(a palette in place of RGBA), the pictures otherwise unchanged; named riscos_file_<type> and riscos_file_<type>@2x. RISC OS"
    echo "Open publishes the Wimp under the Apache License, Version 2.0 (../../system/Licences/Apache-2.0;"
    echo "https://www.riscosopen.org/content/documents/licences)."
    echo "SHA-256 of Sprites11: $(sha256sum "$work/Sprites/Wimp11,ff9" | cut -c1-64)"
    echo "SHA-256 of Sprites:   $(sha256sum "$work/Sprites/Wimp,ff9" | cut -c1-64)"
  } > "$boot/LICENCE"
  echo "port: riscos: RISC OS's part of the desktop -> $boot ($(ls "$boot/Sprites" | wc -l) file-type sprites)"
fi

if [ "${1:-}" = --native ]; then
  mkdir -p "$work/native"
  gcc -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Werror "${addon_defs[@]}" -o "$work/native/riscos" "${srcs[@]}" -lm
  echo "built $work/native/riscos"
fi
