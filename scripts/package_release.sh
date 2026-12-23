#!/usr/bin/env bash
# Assemble a self-contained scuzz release tree + tarball under dist/.
#
# The shipped `scuzz` is the Scuzz CLI (`examples/cli`). bootstrap.sh compiles
# it with the newest GitHub `v*` scuzz when that binary is missing. Layout
# matches SCUZZ_HOME (crates/ + scripts/). Host needs clang/make to link apps.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

TRIPLE="$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m)"
DIST_ROOT="${DIST_ROOT:-$ROOT/dist}"
NAME="scuzz-$TRIPLE"
OUT="$DIST_ROOT/$NAME"
TGZ="$DIST_ROOT/$NAME.tar.gz"

SCUZZ_BIN="${SCUZZ_PRODUCT:-$ROOT/examples/cli/build/cli}"
if [ -x "$SCUZZ_BIN" ]; then
  echo "==> using existing product CLI"
else
  echo "==> bootstrap product CLI"
  "$ROOT/scripts/bootstrap.sh"
fi
test -x "$SCUZZ_BIN"

echo "==> assembling $OUT"
rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/crates" "$OUT/scripts"

cp -f "$SCUZZ_BIN" "$OUT/bin/scuzz"
chmod +x "$OUT/bin/scuzz"

copy_crate() {
  local name="$1"
  shift
  local dest="$OUT/crates/$name"
  mkdir -p "$dest"
  for part in "$@"; do
    local src="$ROOT/crates/$name/$part"
    if [[ -d "$src" ]]; then
      mkdir -p "$dest/$part"
      # Copy tree; skip build artifacts if present.
      (cd "$src" && tar cf - --exclude='build' --exclude='*.o' --exclude='*.a' .) | (cd "$dest/$part" && tar xf -)
    elif [[ -f "$src" ]]; then
      mkdir -p "$(dirname "$dest/$part")"
      cp -f "$src" "$dest/$part"
    else
      echo "missing crates/$name/$part" >&2
      exit 1
    fi
  done
}

copy_crate runtime include src Makefile
copy_crate ffi-skia include src Makefile
copy_crate embedder-web build.sh sdk.py web.c web.h index.html net_stub.c fs_web.c
copy_crate embedder-desktop include src Makefile package_macos.py run_watch.sh
copy_crate embedder-mobile include src Makefile shells

cp -f "$ROOT/scripts/fetch_skia.sh" "$OUT/scripts/fetch_skia.sh"
cp -f "$ROOT/scripts/skia_triple.sh" "$OUT/scripts/skia_triple.sh"
cp -f "$ROOT/scripts/png_max_delta.py" "$OUT/scripts/png_max_delta.py"
chmod +x "$OUT/scripts/fetch_skia.sh" "$OUT/scripts/skia_triple.sh" "$OUT/scripts/png_max_delta.py"

# Skia pin + prebuilt for UI text (default backend). Opt out: SCUZZ_SKIA=sk_sw.
# fetch_skia.sh substitutes {triple} so Linux/macOS releases get the matching asset.
cp -f "$ROOT/scripts/fetch_fonts.py" "$OUT/scripts/fetch_fonts.py"
cp -f "$ROOT/scripts/arabic_joining.py" "$OUT/scripts/arabic_joining.py"
mkdir -p "$OUT/third_party/fonts"
cp -f "$ROOT/third_party/fonts/"* "$OUT/third_party/fonts/"
python3 "$ROOT/scripts/fetch_fonts.py" "$ROOT/crates/ffi-skia/build/fonts"
cp -f "$ROOT/crates/ffi-skia/build/fonts/"*.ttf "$OUT/third_party/fonts/"
mkdir -p "$OUT/third_party/skia"
cp -f "$ROOT/third_party/skia/PIN" "$OUT/third_party/skia/PIN"
cp -f "$ROOT/third_party/skia/SheenBidi-LICENSE" "$OUT/third_party/skia/SheenBidi-LICENSE"
make -C "$ROOT/crates/ffi-skia" build/sheenbidi/.stamp
mkdir -p "$OUT/crates/ffi-skia/build/sheenbidi"
cp -a "$ROOT/crates/ffi-skia/build/sheenbidi/Headers" "$ROOT/crates/ffi-skia/build/sheenbidi/Source" \
  "$OUT/crates/ffi-skia/build/sheenbidi/"
cp -f "$ROOT/crates/ffi-skia/build/sheenbidi/.stamp" "$OUT/crates/ffi-skia/build/sheenbidi/.stamp"
touch "$OUT/crates/ffi-skia/build/sheenbidi/.stamp"
make -C "$ROOT/crates/ffi-skia" build/harfbuzz/arabic_joining.h build/harfbuzz/HarfBuzz-LICENSE build/harfbuzz/.source-stamp
mkdir -p "$OUT/crates/ffi-skia/build/harfbuzz"
cp -a "$ROOT/crates/ffi-skia/build/harfbuzz/"*.h "$ROOT/crates/ffi-skia/build/harfbuzz/Source" "$ROOT/crates/ffi-skia/build/harfbuzz/.source-stamp" "$OUT/crates/ffi-skia/build/harfbuzz/"
cp -f "$ROOT/crates/ffi-skia/build/harfbuzz/.stamp" "$ROOT/crates/ffi-skia/build/harfbuzz/HarfBuzz-LICENSE"   "$OUT/crates/ffi-skia/build/harfbuzz/"
touch "$OUT/crates/ffi-skia/build/harfbuzz/.stamp"
touch "$OUT/crates/ffi-skia/build/harfbuzz/.source-stamp"
touch "$OUT/crates/ffi-skia/build/harfbuzz/arabic_joining.h" "$OUT/crates/ffi-skia/build/harfbuzz/HarfBuzz-LICENSE"
if [[ "${SCUZZ_SKIA:-}" == "sk_sw" ]]; then
  echo "==> SCUZZ_SKIA=sk_sw - release keeps in-tree sk_sw only"
else
  echo "==> fetching pinned Skia prebuilt into release tree"
  unset SCUZZ_SKIA_URL || true
  "$ROOT/scripts/fetch_skia.sh"
  SKIA_TRIPLE="$("$ROOT/scripts/skia_triple.sh")"
  if [[ ! -f "$ROOT/third_party/skia/prebuilt/${SKIA_TRIPLE}/libsk_capi.a" ]]; then
    echo "package_release: missing Skia prebuilt for ${SKIA_TRIPLE} (or set SCUZZ_SKIA=sk_sw)" >&2
    exit 1
  fi
  mkdir -p "$OUT/third_party/skia"
  cp -a "$ROOT/third_party/skia/prebuilt" "$OUT/third_party/skia/"
fi

# Check, eval, and the UI host need these packages by path.
echo "==> bundling compiler, syntax, UI host, and generation packages"
for pair in compiler:compiler syntax:syntax ui-host:ui-host generation:generation; do
  src="${pair%%:*}"
  dst="${pair##*:}"
  mkdir -p "$OUT/$dst"
  (cd "$ROOT/examples/$src" && tar cf - --exclude=build --exclude=goldens --exclude=corpus --exclude=.scuzz --exclude='*.actual.*' .) | (cd "$OUT/$dst" && tar xf -)
  if [[ ! -f "$OUT/$dst/scuzz.toml" ]]; then
    echo "package_release: missing examples/$src/scuzz.toml" >&2
    exit 1
  fi
done

ver="${SCUZZ_VERSION:-}"
if [[ -z "$ver" ]] && command -v git >/dev/null 2>&1 && git -C "$ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  ver="$(git -C "$ROOT" describe --tags --always --dirty 2>/dev/null || true)"
fi
{
  if [[ -n "$ver" ]]; then
    echo "version=$ver"
  fi
  echo "triple=$TRIPLE"
  echo "built=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
} >"$OUT/VERSION"

echo "==> writing $TGZ"
mkdir -p "$DIST_ROOT"
tar -C "$DIST_ROOT" -czf "$TGZ" "$NAME"

echo "packaged $OUT"
echo "  tarball $TGZ"
echo "Install with: RELEASE_TGZ=$TGZ ./scripts/install.sh"
echo "  or:        RELEASE_DIR=$OUT ./scripts/install.sh"
