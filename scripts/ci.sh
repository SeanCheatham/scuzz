#!/usr/bin/env bash
# Same slices as `.github/workflows/ci.yml`. Run one slice locally.
# Selected slices use clean example build directories.
# Keep examples/cli/build because it contains the compiler.
set -eo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
SCUZZ="${SCUZZ:-$ROOT/examples/cli/build/cli}"
case "$SCUZZ" in
  /*) ;;
  *) SCUZZ="$ROOT/$SCUZZ" ;;
esac
export SCUZZ
JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"
# A prior `scuzz run` in this shell can leak session env. GitHub starts clean.
unset SCUZZ_SNAPSHOT_PATH SCUZZ_FUZZ_DUMP SCUZZ_UI_RUNTIME SCUZZ_UI_WIDTH \
  SCUZZ_UI_HEIGHT SCUZZ_UI_SCALE SCUZZ_LIVE_FRAMES SCUZZ_MOBILE_SHELL \
  SCUZZ_UI_RECORD SCUZZ_UI_DEBUG_DUMP SCUZZ_UI_SCRIPT SCUZZ_UI_INJECT \
  SCUZZ_UI_REDUCED_MOTION \
  SCUZZ_UI_TAP SCUZZ_UI_TEXT SCUZZ_SKIA || true

need_scuzz() {
  if [ ! -x "$SCUZZ" ]; then
    echo "missing $SCUZZ"
    echo "./scripts/bootstrap.sh"
    exit 1
  fi
}

need_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    echo "missing $1"
    echo "$2"
    exit 1
  fi
}

# Keep examples/cli/build: that tree holds the product CLI.
wipe_example_builds() {
  local d
  for d in examples/*/build; do
    [ -d "$d" ] || continue
    case "$d" in
      examples/cli/build) continue ;;
    esac
    rm -rf "$d"
  done
}

# GitHub sets CI=true and starts with clean build directories.
# Local runs use the same starting state for these slices.
maybe_wipe() {
  if [ "${CI:-}" = "" ]; then
    wipe_example_builds
  fi
}

slice_help() {
  cat <<'EOF'
Usage:
  ./scripts/ci.sh <slice>

Slices (same names as ci.yml where one step maps to one slice):
  pr              macos-smoke + oracles + kernel + ui + fuzz + delta
  linux-headless  full Linux job minus apt install and artifact upload
  macos-smoke     required Darwin PR job (runtime + hello smoke)
  macos-hello     hello and counter fuzz, kernel check, bad-intent
  macos-app       relocated macOS UI bundle and Finder launch
  oracles         hello, tyck, kits, codegen, hello-outdir, fixedpoint
  install-dry     installer and bump_version dry-run
  fetch-skia      fetch_skia.sh retry proof (no GitHub Releases)
  runtime         make -C crates/runtime test
  asan            runtime test-asan + [ui] corpus replay under ASan
  ubsan           make -C crates/runtime test-ubsan
  skia            ffi-skia tests
  embedders       ffi-skia lib + desktop and mobile embedders
  hello           hello, fmt
  tyck            typecheck oracle
  kits            check and corpus-only fuzz for examples/manual
  codegen         codegen emit + oracle
  tyck-replay     typechecker corpus replay
  codegen-replay  code-generation corpus replay
  compiler-cases  bounded generated compiler checks
  hello-outdir    hello via --out-dir
  fixedpoint      LLVM IR fixed-point
  kernel          ./scripts/ci-kernel.sh
  package         release tarball + install smoke
  ui              headless counter/studio/os/editor + fuzz --iterations 0
  ui-test         corpus-only fuzz for counter/studio/editor
  gpu             GPU presenter (needs xvfb)
  differential    skia vs sk_sw vs gpu dumps (needs xvfb)
  fuzz            ./scripts/ci-fuzz.sh
  delta           ./scripts/ci-delta.sh (scuzz diff on a temp git repo)
  new-ui          scuzz new --ui path + cheap search
  desktop         Desktop peer + X11 (needs xvfb)
  mobile          mobile shell + package targets
  ios             local iOS simulator loop (Apple Silicon + Xcode)
  web             Docs package + browser input + Headless claims

Examples:
  ./scripts/bootstrap.sh
  ./scripts/ci.sh pr
  ./scripts/ci.sh ui
  ./scripts/ci.sh fuzz
  SCUZZ=./examples/cli/build/cli ./scripts/ci.sh macos-smoke
EOF
}

# Local HTTP proof for fetch_skia.sh retries. Does not call GitHub Releases.
prove_fetch_skia_retry() (
  need_cmd python3 "sudo apt-get install -y python3"
  work="$(mktemp -d)"
  triple=fetch-retry-proof
  dest="$ROOT/third_party/skia/prebuilt/${triple}"
  mkdir -p "$work/pkg"
  : >"$work/pkg/libsk_capi.a"
  tar -czf "$work/skia.tgz" -C "$work/pkg" libsk_capi.a
  cat >"$work/server.py" <<'PY'
from http.server import BaseHTTPRequestHandler, HTTPServer
import sys

tarball = open(sys.argv[1], "rb").read()
truncated = tarball[:24]
state = {"n": 0}
portfile = sys.argv[2]


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path.startswith("/missing"):
            self.send_response(404)
            self.end_headers()
            self.wfile.write(b"not found")
            return
        state["n"] += 1
        n = state["n"]
        if n == 1:
            self.send_response(502)
            self.end_headers()
            self.wfile.write(b"bad gateway")
        elif n == 2:
            self.send_response(503)
            self.end_headers()
            self.wfile.write(b"unavailable")
        elif n == 3:
            self.send_response(504)
            self.end_headers()
        elif n == 4:
            body = truncated
            self.send_response(200)
            self.send_header("Content-Type", "application/gzip")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(200)
            self.send_header("Content-Type", "application/gzip")
            self.send_header("Content-Length", str(len(tarball)))
            self.end_headers()
            self.wfile.write(tarball)

    def log_message(self, *_args):
        return


httpd = HTTPServer(("127.0.0.1", 0), Handler)
with open(portfile, "w", encoding="utf-8") as f:
    f.write(str(httpd.server_address[1]))
httpd.serve_forever()
PY
  python3 "$work/server.py" "$work/skia.tgz" "$work/port" &
  srv_pid=$!
  # shellcheck disable=SC2064
  trap "kill $srv_pid 2>/dev/null || true; rm -rf '$work' '$dest'" EXIT
  i=0
  while [ ! -s "$work/port" ]; do
    i=$((i + 1))
    if [ "$i" -gt 50 ]; then
      echo "fetch_skia retry proof: server did not bind" >&2
      return 1
    fi
    sleep 0.1
  done
  port="$(cat "$work/port")"
  url="http://127.0.0.1:${port}/skia-cpu.tar.gz"
  rm -rf "$dest"
  SCUZZ_SKIA_URL="$url" SCUZZ_SKIA_TRIPLE="$triple" SCUZZ_SKIA_FORCE=1 \
    SCUZZ_SKIA_FETCH_ATTEMPTS=5 SCUZZ_SKIA_FETCH_RETRY_DELAY=0 \
    ./scripts/fetch_skia.sh >"$work/retry.out" 2>&1
  cat "$work/retry.out"
  grep -q "HTTP 502" "$work/retry.out"
  grep -q "HTTP 503" "$work/retry.out"
  grep -q "HTTP 504" "$work/retry.out"
  grep -q "truncated or corrupt gzip" "$work/retry.out"
  grep -q "installed under ${dest}" "$work/retry.out"
  test -f "$dest/libsk_capi.a"
  SCUZZ_SKIA_FETCH_ATTEMPTS=5 SCUZZ_SKIA_FETCH_RETRY_DELAY=0 \
    ./scripts/fetch_skia.sh --download "$url" "$work/include.tar.gz"
  tar -tzf "$work/include.tar.gz" >/dev/null
  test -f "$work/include.tar.gz"
  if SCUZZ_SKIA_URL="http://127.0.0.1:${port}/missing.tar.gz" \
      SCUZZ_SKIA_TRIPLE="$triple" SCUZZ_SKIA_FORCE=1 \
      SCUZZ_SKIA_FETCH_ATTEMPTS=5 SCUZZ_SKIA_FETCH_RETRY_DELAY=0 \
      ./scripts/fetch_skia.sh >"$work/missing.out" 2>&1; then
    echo "fetch_skia retry proof: 404 must fail closed" >&2
    cat "$work/missing.out" >&2
    return 1
  fi
  grep -q "HTTP 404" "$work/missing.out"
  if grep -q "retry in" "$work/missing.out"; then
    echo "fetch_skia retry proof: 404 must not retry" >&2
    cat "$work/missing.out" >&2
    return 1
  fi
  echo "fetch_skia retry proof: 404 fail-closed"
  cat "$work/missing.out"
  rm -rf "$dest"
  SCUZZ_SKIA_URL="file://${work}/skia.tgz" SCUZZ_SKIA_TRIPLE="$triple" \
    SCUZZ_SKIA_FORCE=1 ./scripts/fetch_skia.sh >"$work/file.out" 2>&1
  cat "$work/file.out"
  grep -q "copying file://" "$work/file.out"
  test -f "$dest/libsk_capi.a"
  rm -rf "$dest"
)

slice_install_dry() {
  python3 scripts/test_pre_commit.py
  ./scripts/install.sh --help
  SCUZZ_INSTALL_SOURCE=github SCUZZ_INSTALL_DRY_RUN=1 ./scripts/install.sh | tee /tmp/install-dry.out
  grep -q 'source=github SeanCheatham/scuzz latest' /tmp/install-dry.out
  grep -q 'api.github.com/repos/SeanCheatham/scuzz/releases' /tmp/install-dry.out
  grep -q 'asset=scuzz-' /tmp/install-dry.out
  SCUZZ_INSTALL_SOURCE=github SCUZZ_VERSION=v0.1.0 SCUZZ_INSTALL_DRY_RUN=1 ./scripts/install.sh | tee /tmp/install-pin.out
  grep -q 'releases/download/v0.1.0/scuzz-' /tmp/install-pin.out
  ./scripts/install.sh --dry-run | tee /tmp/install-checkout-dry.out
  grep -q 'source=checkout' /tmp/install-checkout-dry.out
  cat scripts/install.sh | sh -s -- --dry-run | tee /tmp/install-pipe.out
  grep -q 'source=github SeanCheatham/scuzz latest' /tmp/install-pipe.out
  grep -q 'api.github.com/repos/SeanCheatham/scuzz/releases' /tmp/install-pipe.out
  ./scripts/bump_version.sh --help
  ./scripts/bump_version.sh --dry-run patch | tee /tmp/bump.out
  grep -Eq '^tag=v[0-9]+\.[0-9]+\.[0-9]+$' /tmp/bump.out
  grep -q 'dry-run=1' /tmp/bump.out
  git diff --exit-code -- VERSION examples/cli/src/Version.scuzz
  printf '%s\n' '"tag_name": "skia-cpu-v0.1"' '"tag_name": "v0.1.0-rc.1"' '"tag_name": "v9.9.9"' > /tmp/releases.json
  SCUZZ_RELEASES_JSON=/tmp/releases.json SCUZZ_INSTALL_SOURCE=github SCUZZ_INSTALL_DRY_RUN=1 ./scripts/install.sh | tee /tmp/install-tag.out
  grep -q 'tag=v9.9.9' /tmp/install-tag.out
  printf '%s' '[{"tag_name":"skia-cpu-v0.1"},{"tag_name":"v0.1.0-rc.1"},{"tag_name":"v9.9.9"}]' > /tmp/releases-compact.json
  SCUZZ_RELEASES_JSON=/tmp/releases-compact.json SCUZZ_INSTALL_SOURCE=github SCUZZ_INSTALL_DRY_RUN=1 ./scripts/install.sh | tee /tmp/install-compact.out
  grep -q 'tag=v9.9.9' /tmp/install-compact.out
  python3 - "$ROOT" <<'PY_LOCAL_INSTALL'
import os, pathlib, shutil, subprocess, sys, tempfile

repo = pathlib.Path(sys.argv[1])
with tempfile.TemporaryDirectory(prefix='scuzz-local-install-') as directory:
    root = pathlib.Path(directory) / 'checkout with spaces'
    (root / 'scripts').mkdir(parents=True)
    shutil.copy2(repo / 'scripts/install-local.sh', root / 'scripts/install-local.sh')
    (root / 'examples/cli/build').mkdir(parents=True)
    binary = root / 'examples/cli/build/cli'
    binary.write_text('#!/bin/sh\nexit 99\n')
    binary.chmod(0o755)
    for name, body in [('bootstrap.sh', 'printf "%s\\n" "${SCUZZ_BOOTSTRAP:-latest}" >> "$INSTALL_TRACE"'),
                       ('package_release.sh', 'exit 0'),
                       ('install.sh', 'printf "%s\\n" "$1" >> "$INSTALL_TRACE"')]:
        script = root / 'scripts' / name
        script.write_text('#!/bin/sh\n' + body + '\n')
        script.chmod(0o755)
    trace = root / 'trace'
    env = dict(os.environ, INSTALL_TRACE=str(trace))
    env.pop('SCUZZ_BOOTSTRAP', None)
    for override in [None, 'explicit-bootstrap']:
        if override:
            env['SCUZZ_BOOTSTRAP'] = override
        subprocess.run([str(root / 'scripts/install-local.sh'), '--dry-run'], env=env, check=True)
    assert trace.read_text().splitlines() == ['latest', '--dry-run', 'explicit-bootstrap', '--dry-run']
print('Local install: release bootstrap default, explicit override, and arguments pass')
PY_LOCAL_INSTALL
  prove_fetch_skia_retry
}

slice_runtime() {
  make -C crates/runtime test -j"$JOBS" CC=clang
}

slice_asan() {
  make -C crates/runtime test-asan -j"$JOBS" CC=clang
  local asan_probe
  asan_probe="$(mktemp "${TMPDIR:-/tmp}/scuzz-ci-asan.XXXXXX")"
  if ! printf 'int main(void){return 0;}\n' | clang -x c -fsanitize=address - -o "$asan_probe" 2>/dev/null; then
    rm -f "$asan_probe"
    if [ "${GITHUB_ACTIONS:-}" = "true" ]; then
      echo "slice_asan: AddressSanitizer cannot link on CI" >&2
      exit 1
    fi
    echo "slice_asan: AddressSanitizer cannot link on this host; skipping [ui] replay"
    return 0
  fi
  rm -f "$asan_probe"
  need_scuzz
  maybe_wipe
  make -C crates/runtime lib-ui-asan -j"$JOBS" CC=clang
  local ar_path
  for ar_path in \
    crates/runtime/build/asan/libscuzz_rt.a \
    crates/ffi-skia/build/asan/libsk_capi.a \
    crates/embedder-desktop/build/asan/libscuzz_embedder.a \
    crates/embedder-mobile/build/asan/libscuzz_mobile.a; do
    nm "$ar_path" | grep '__asan_' >/dev/null
  done
  local pkg slug
  for pkg in examples/counter examples/ide-mobile examples/studio examples/os; do
    slug="${pkg#examples/}"
    if ! "$SCUZZ" fuzz --asan --iterations 0 "$pkg" | tee "/tmp/scuzz-ui-asan-$slug.log"; then
      echo "$pkg: ASan corpus replay failed" >&2
      exit 1
    fi
    if grep -E 'ERROR: (Address|Leak)Sanitizer' "/tmp/scuzz-ui-asan-$slug.log"; then
      echo "$pkg: ASan reported a defect" >&2
      exit 1
    fi
  done
  nm examples/counter/build/counter.asan | grep '__asan_' >/dev/null
  nm examples/counter/build/live/counter.asan | grep '__asan_' >/dev/null
  python3 - <<'PY_UI_ASAN_FUZZ'
import json
from pathlib import Path
for pkg in ("counter", "ide-mobile", "studio", "os"):
    summary = json.loads(Path(f"examples/{pkg}/build/fuzz/summary.json").read_text())
    assert summary["v"] == 1 and summary["kind"] == "fuzz", summary
    assert summary["status"] == "passed" and summary["fuzz"]["ok"] is True, summary
    assert summary["corpus"]["entries"] >= 1 and summary["corpus"]["failures"] == 0, summary
    assert summary["scope"]["required"]["failed"] == 0, summary
    assert all(w["engine"] == "compiled" for w in summary["scope"]["workloads"]), summary
PY_UI_ASAN_FUZZ
  "$SCUZZ" fuzz --asan --replay examples/counter/corpus/two-taps.toml --message-format=json examples/counter > /tmp/scuzz-ui-asan-replay.json
  python3 - <<'PY_UI_ASAN_REPLAY'
import json
from pathlib import Path
replay = json.loads(Path("/tmp/scuzz-ui-asan-replay.json").read_text())
assert replay["v"] == 1 and replay["kind"] == "replay", replay
assert replay["status"] == "passed" and replay["asan"] is True, replay
assert replay["mode"] == "simulation" and replay["guards"]["status"] == "guarded", replay
assert replay["scope"]["required"]["passed"] == 1 and replay["scope"]["required"]["planned"] == 1, replay
assert replay["scope"]["workloads"][0]["engine"] == "compiled", replay
PY_UI_ASAN_REPLAY
}

slice_ubsan() {
  make -C crates/runtime test-ubsan -j"$JOBS" CC=clang
}

slice_skia() {
  make -C crates/ffi-skia test -j"$JOBS" CC=clang
  grep -qx skia crates/ffi-skia/build/sk_capi_backend
}

slice_embedders() {
  make -C crates/ffi-skia lib -j"$JOBS" CC=clang
  grep -qx skia crates/ffi-skia/build/sk_capi_backend
  make -C crates/embedder-desktop lib -j"$JOBS" CC=clang
  make -C crates/embedder-mobile lib -j"$JOBS" CC=clang
}

slice_hello() {
  need_scuzz
  maybe_wipe
  "$SCUZZ" run examples/hello | tee /tmp/hello.out
  grep -q "Hello, Scuzz!" /tmp/hello.out
  grep -q "ready." /tmp/hello.out
  # Evaluator parity: eval stdout must equal the compiled program stdout.
  # The driver prints one "ok" line when it emits fresh IR; that line is not program output.
  "$SCUZZ" run examples/hello | grep -v '^ok$' > /tmp/hello.run.out
  "$SCUZZ" eval examples/hello | tee /tmp/hello.eval.out
  diff /tmp/hello.run.out /tmp/hello.eval.out
  "$SCUZZ" run examples/fmt | tee /tmp/fmt.out
  grep -q "fmt-ok" /tmp/fmt.out
  prove_format_preservation
}

prove_format_preservation() {
  python3 - "$SCUZZ" <<'PY_FORMAT'
from pathlib import Path
import json
import re
import shutil
import subprocess
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve())
cases = [('src/Main.scuzz', source) for source in (
    'def f(): Int = for { record = 1 } yield record',
    '@main def main: IO[Unit] = for { record <- IO.pure(1) } yield ()',
    'def f(): Int = for { n = } yield n',
    'def f(): Int = 1 +',
    'def f(): List[Int] = List.map([1], n => record)',
    'def f(record: Int): Int = 1',
    'record Item(record: Int)',
    'record record(value: Int)',
    'enum record:\n  case Good',
    'trait record:\n  def f(): Int',
    'type record = Int',
    '@main def record: IO[Unit] = IO.println(1)',
    'def f(x: Int = ): Int = 1',
    'def f(x: Int where ): Int = 1',
    'def f(): Int = 1 match { case n if => n }',
    'def f(): Int = (1:)',
    'def f(): Int = ((n:) => n)(1)',
    'def f(): Int = ((record, n) => n)((1, 2))',
    'trait Item:\n  def f(x: Int where ): Int',
)] + [('case.scuzz_scenario', 'def drive(record: Int): IO[Unit] = IO.pure(())'),
      ('case.scuzz_verify', 'oracle safe(): Bool = true &&')]
with tempfile.TemporaryDirectory(prefix='scuzz-format-input-') as directory:
    root = Path(directory)
    for index, (name, source) in enumerate(cases):
        package = root / str(index)
        path = package / name
        path.parent.mkdir(parents=True)
        (package / 'src').mkdir(exist_ok=True)
        (package / 'scuzz.toml').write_text('[package]\nname="format-input"\n')
        path.write_text(source)
        for flags in ([], ['--check']):
            result = subprocess.run([cli, 'fmt', *flags, str(package)],
                                    capture_output=True, text=True, timeout=30)
            assert result.returncode != 0 and 'parse error' in result.stdout, (name, source, result)
            assert path.read_bytes() == source.encode(), (name, source)
    package = root / 'valid'
    (package / 'src').mkdir(parents=True)
    (package / 'scuzz.toml').write_text('[package]\nname="format-input"\n')
    path = package / 'src/Main.scuzz'
    path.write_text('def f(): Int = 1')
    result = subprocess.run([cli, 'fmt', str(package)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and path.read_text() == 'def f(): Int =\n  1\n\n', result
print('Formatting preserves invalid source, scenario, and verification files. Valid source still formats.')
with tempfile.TemporaryDirectory(prefix='scuzz-format-control-') as directory:
    root = Path(directory)
    shutil.copytree(Path('examples/syntax'), root / 'syntax',
                    ignore=shutil.ignore_patterns('build', '.scuzz'))
    package = root / 'app'
    (package / 'src').mkdir(parents=True)
    (package / 'scuzz.toml').write_text('[package]\nname="format-control"\n[dependencies]\nsyntax={path="../syntax"}\n')
    (package / 'src/Main.scuzz').write_text('@main def main: IO[Unit] = IO.pure(())\n')
    source = Path('examples/cli/src/Cli.scuzz').read_text()
    functions = [re.search(r'^def ' + name + r'\(.*?(?=^def |\Z)', source, re.M | re.S)[0]
                 for name in ('fmtSrc', 'fmtParsed')]
    (package / 'src/Cli.scuzz').write_text('import Parse.Prog\n\n' + '\n'.join(functions))
    for module, names in (
            ('Lsp', ('formatJson', 'formatValidJson', 'lineCount', 'lineCountGo')),
            ('Check', ('jsonStr', '_esc', '_escCh', 'hex2', 'hexDigit'))):
        source = (Path('examples/compiler/src') / (module + '.scuzz')).read_text()
        functions = []
        for name in names:
            function = re.search(r'^def ' + name + r'\(.*?(?=^def |\Z)', source, re.M | re.S)
            assert function is not None, (module, name)
            functions.append(function[0])
        (package / 'src' / (module + '.scuzz')).write_text('\n'.join(functions))
    source = Path('examples/cli/cli.scuzz_verify').read_text()
    rule = re.search(r'^oracle cliInvalidFormatting\(.*?(?=^oracle |\Z)', source, re.M | re.S)[0]
    (package / 'input.scuzz_verify').write_text(rule)
    result = subprocess.run([cli, 'fmt', str(package)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, (result.stdout, result.stderr)
    result = subprocess.run([cli, 'fuzz', '--iterations', '0', str(package)],
                            capture_output=True, text=True, timeout=180)
    assert result.returncode == 0, (result.stdout, result.stderr)
    parser = root / 'syntax/src/Parse.scuzz'
    source = parser.read_text()
    body = re.search(r'^def parseErrorExpr\(.*?(?=^def |\Z)', source, re.M | re.S)
    assert body is not None
    parser.write_text(source[:body.start()] + 'def parseErrorExpr(e: Expr): Bool =\n  false\n\n' + source[body.end():])
    result = subprocess.run([cli, 'fuzz', '--iterations', '0', str(package)],
                            capture_output=True, text=True, timeout=180)
    report = json.loads((package / 'build/fuzz/summary.json').read_text())
    assert result.returncode != 0 and report['status'] == 'failed'
    assert report['scope']['required']['incomplete'] == 0 and 'cliInvalidFormatting' in report['guards']['properties']
    witness = package / 'failure.toml'
    witness.write_text('[fuzz]\nschedule_seed="0"\nfault_seed="0"\nevents=["drive cliInvalidFormatting"]\n')
    replay = subprocess.run([cli, 'fuzz', '--replay', str(witness), str(package)],
                            capture_output=True, text=True, timeout=180)
    assert replay.returncode != 0 and 'oracle cliInvalidFormatting rejected' in replay.stdout
print('The installed formatting rule rejects a disabled parser guard. Native replay reproduces the failure.')
PY_FORMAT
}

slice_tyck() {
  need_scuzz
  "$SCUZZ" run examples/tyck | tee /tmp/tyck.out
  grep -q "tyck-ok" /tmp/tyck.out
}

slice_kits() {
  need_scuzz
  "$SCUZZ" check examples/manual
  "$SCUZZ" fuzz --iterations 0 examples/manual
}

slice_codegen() {
  need_scuzz
  echo "codegen emit start"
  "$SCUZZ" build examples/codegen
  echo "codegen emit done"
  # The probe oracle runs last under SCUZZ_EV_*: two evAdd drive lines, one
  # claim, one coverage key.
  printf '{"v":1,"kind":"inject","events":[{"op":"drive","name":"evAdd","args":[3]},{"op":"drive","name":"evAdd","args":[4]}]}' > /tmp/codegen-probe.json
  rm -f /tmp/codegen-probe.cov
  SCUZZ_EV_TESTRT=1 SCUZZ_EV_DRIVE_SCRIPT=/tmp/codegen-probe.json SCUZZ_EV_COVERAGE_DUMP=/tmp/codegen-probe.cov \
    "$SCUZZ" run examples/codegen | tee /tmp/codegen.out
  grep -q "ir-ok" /tmp/codegen.out
  grep -q "eval-ok" /tmp/codegen.out
  grep -q "eval-ui-ok" /tmp/codegen.out
  grep -q "eval-trace-ok" /tmp/codegen.out
  grep -q "eval-sched-ok" /tmp/codegen.out
  grep -q "eval-camp-ok" /tmp/codegen.out
  grep -q "probe-ok" /tmp/codegen.out
  grep -qx "codegen:probe" /tmp/codegen-probe.cov
  local memory_dir
  memory_dir="$(mktemp -d "${TMPDIR:-/tmp}/scuzz-match-memory.XXXXXX")"
  mkdir -p "$memory_dir/src"
  cat > "$memory_dir/scuzz.toml" <<'MANIFEST'
[package]
name = "match-memory"
MANIFEST
  cat > "$memory_dir/src/Main.scuzz" <<'SOURCE'
enum MemoryPacket:
  case Fields(text: String, count: Int)

record MemoryRecord(text: String, count: Int)

def size(text: String): Int =
  MemoryPacket.Fields(text, 1) match {
    case MemoryPacket.Fields(label, _) => Str.len(label)
  }

def value(text: String): String =
  MemoryPacket.Fields(text, 1) match {
    case MemoryPacket.Fields(label, _) => label
  }

def recordSize(text: String): Int =
  MemoryRecord(text, 1) match {
    case MemoryRecord(label, _) => Str.len(label)
  }

def recordValue(text: String): String =
  MemoryRecord(text, 1) match {
    case MemoryRecord(label, _) => label
  }

def tailSize(text: String, count: Int): Int =
  MemoryPacket.Fields(Str.concat(text, ""), count) match {
    case MemoryPacket.Fields(label, n) if n > 0 => tailSize(label, n - 1)
    case MemoryPacket.Fields(label, _) => Str.len(label)
  }

def tailValue(text: String, count: Int): String =
  MemoryRecord(Str.concat(text, ""), count) match {
    case MemoryRecord(label, n) if n > 0 => tailValue(label, n - 1)
    case MemoryRecord(label, _) => label
  }

def guardValue(raw: String): String =
  Str.concat(raw, "").require(text => Str.len(text) > 0)

def reviewReady(raw: String, complete: Bool): Bool =
  for {
    parsed = Json.parse(raw)
    pieces = Str.split(raw, ",")
    label = Str.concat(raw, "!")
  } yield complete && List.len(pieces) > 0 && Str.len(label) > 0 && (parsed match {
    case Result.Ok(j) => Json.getBool(j, "complete", false)
    case Result.Err(_) => false
  })

@main def main: IO[Unit] =
  IO.println(value("ok"))
SOURCE
  "$SCUZZ" build --full "$memory_dir"
  python3 - "$memory_dir/build/match-memory.ll" <<'PY_IR'
from pathlib import Path
import sys
p = Path(sys.argv[1])
s = p.read_text()
for ty, name in (("i64", "size"), ("ptr", "value"), ("i64", "recordSize"), ("ptr", "recordValue"), ("i64", "tailSize"), ("ptr", "tailValue"), ("i64", "reviewReady"), ("ptr", "guardValue")):
    old = f"define internal {ty} @sz_user_Main_{name}("
    assert s.count(old) == 1
    s = s.replace(old, f"define {ty} @sz_user_Main_{name}(")
s = s.replace("define i32 @main(", "define i32 @scuzz_memory_main(")
p.write_text(s)
PY_IR
  cat > "$memory_dir/probe.c" <<'C_SOURCE'
#include "scuzz_rt.h"
#include <stdio.h>
#include <assert.h>
extern SzString *sz_user_Main_guardValue(SzString *);
extern int64_t sz_user_Main_reviewReady(SzString *, int64_t);
extern int64_t sz_user_Main_size(SzString *);
extern SzString *sz_user_Main_value(SzString *);
extern int64_t sz_user_Main_recordSize(SzString *);
extern SzString *sz_user_Main_recordValue(SzString *);
extern int64_t sz_user_Main_tailSize(SzString *, int64_t);
extern SzString *sz_user_Main_tailValue(SzString *, int64_t);
int main(void) {
  SzString *input = sz_string_from_cstr("payload");
  SzString *report = sz_string_from_cstr("{\"complete\":true}");
  size_t before, after;
  {
    /* Warm up: interned string literals pin on first evaluation. */
    SzString *warm = sz_user_Main_value(input);
    sz_release(warm);
    warm = sz_user_Main_guardValue(input);
    assert(sz_string_eq(input, warm));
    sz_release(warm);
    warm = sz_user_Main_recordValue(input);
    sz_release(warm);
    warm = sz_user_Main_tailValue(input, 1);
    sz_release(warm);
    assert(sz_user_Main_reviewReady(report, 1));
    assert(!sz_user_Main_reviewReady(report, 0));
    assert(sz_user_Main_size(input) == 7);
    assert(sz_user_Main_recordSize(input) == 7);
    assert(sz_user_Main_tailSize(input, 1) == 7);
  }
  sz_alloc_stats(&before, NULL);
  for (int i = 0; i < 1000; ++i) {
    assert(sz_user_Main_reviewReady(report, 1));
    assert(!sz_user_Main_reviewReady(report, 0));
    assert(sz_user_Main_size(input) == 7);
    SzString *output = sz_user_Main_guardValue(input);
    assert(sz_string_eq(input, output));
    sz_release(output);
    output = sz_user_Main_value(input);
    assert(sz_string_eq(input, output));
    sz_release(output);
    assert(sz_user_Main_recordSize(input) == 7);
    output = sz_user_Main_recordValue(input);
    assert(sz_string_eq(input, output));
    sz_release(output);
  }
  assert(sz_user_Main_tailSize(input, 10000) == 7);
  SzString *tail = sz_user_Main_tailValue(input, 10000);
  assert(sz_string_eq(input, tail));
  sz_release(tail);
  sz_alloc_stats(&after, NULL);
  printf("live allocation delta: %zu bytes\n", after-before);
  sz_release(input);
  sz_release(report);
  return after == before ? 0 : 1;
}
C_SOURCE
  local memory_host_link=()
  if [ "$(uname -s)" = Darwin ]; then
    memory_host_link=(-framework CoreFoundation -L/opt/homebrew/opt/openssl@3/lib -L/usr/local/opt/openssl@3/lib)
  fi
  clang -O2 "${memory_host_link[@]}" -I crates/runtime/include "$memory_dir/probe.c" \
    "$memory_dir/build/match-memory.ll" crates/runtime/build/libscuzz_rt.a \
    -lssl -lcrypto -lz -lbz2 -lm -lpthread -ldl -o "$memory_dir/probe"
  "$memory_dir/probe"
  rm -rf "$memory_dir"
}

slice_compiler_cases() (
  need_scuzz
  need_cmd python3 'Install Python 3 for generated compiler checks'
  local cases_dir
  cases_dir="$(mktemp -d "${TMPDIR:-/tmp}/scuzz-compiler-cases.XXXXXX")"
  trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$cases_dir"; else echo "Generated compiler artifacts: $cases_dir" >&2; fi' EXIT
  "$SCUZZ" run examples/compiler-cases > "$cases_dir/export.log"
  python3 - "$SCUZZ" "$cases_dir" <<'PY_CASES'
import json
import pathlib
import subprocess
import sys

cli = pathlib.Path(sys.argv[1]).resolve()
root = pathlib.Path(sys.argv[2])
rows = [json.loads(line) for line in (root / 'export.log').read_text().splitlines() if line.startswith('[')]
assert len(rows) == 2
cases = rows[0]
behaviors = rows[1]
assert len(cases) == 54 and len({c['seed'] for c in cases}) == 54
assert {c['family'] for c in cases} == set(range(6))
assert {c['input'] for c in cases} == {-8, 0, 8}

# The host model does not parse source or call either execution engine.
def reference(seed):
    n = seed % 4096
    x = n // 6 % 17 - 8
    def expression_value(choice, levels):
        if levels == 0:
            return x
        value = expression_value(choice // 4, levels - 1)
        amount = choice % 5 + 1
        return (value + amount, value - amount, abs(value), value * 2)[choice % 4]
    value = expression_value(n // 6, n // 102 % 3 + 1)
    result = (f'match:{value}', f'closure:{value + 3}', f'box:{value}:1',
              f'heap:{value}:{value + 1}', f'list:{value * 3 + 3}', f'io:{value}')[n % 6]
    return result, result + ':2' if n % 6 == 5 else result

def command(args, label, success=True):
    result = subprocess.run([str(cli), *map(str, args)], capture_output=True, text=True, timeout=180)
    (root / (label + '.stdout')).write_text(result.stdout)
    (root / (label + '.stderr')).write_text(result.stderr)
    if (result.returncode == 0) != success:
        raise AssertionError(f'{label}: exit {result.returncode}\n{result.stdout}\n{result.stderr}')
    return result

def require_output(actual, expected, label):
    if actual != expected:
        raise AssertionError(f'{label}: expected {expected!r}, got {actual!r}')

def native(package, label):
    command(['run', package], label + '-build')
    result = subprocess.run([str(package / 'build/generated')], capture_output=True, text=True, timeout=20)
    (root / (label + '.native')).write_text(result.stdout)
    assert result.returncode == 0, result.stderr
    return result.stdout

package = root / 'valid'
(package / 'src').mkdir(parents=True)
(package / 'scuzz.toml').write_text('[package]\nname="generated"\n')
main = []
claims = []
expected = ''
for i, case in enumerate(cases):
    value, output = reference(case['seed'])
    assert case['result'] == value and case['output'] == output, case
    (package / f'src/Case{i}.scuzz').write_text(case['body'])
    argument = str(case['input']) if case['input'] >= 0 else f"(0 - {-case['input']})"
    main.append(f'    _ <- Case{i}.emit({argument})')
    claims.append(f'oracle case{i}(): Bool =\n  Case{i}.f({argument}) == {json.dumps(value)}\n')
    expected += output + '\n'
(package / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  for {\n' + '\n'.join(main) + '\n  } yield ()\n')
(package / 'generated.scuzz_verify').write_text('\n'.join(claims))
(root / 'expected.txt').write_text(expected)
require_output(command(['eval', package], 'original-eval').stdout, expected, 'original evaluator model')
command(['fmt', package], 'valid-format')
formatted = {path: path.read_bytes() for path in (package / 'src').glob('*.scuzz')}
command(['fmt', package], 'valid-format-again')
assert all(path.read_bytes() == content for path, content in formatted.items()), 'formatter is not stable'
command(['check', package], 'valid-check')
require_output(command(['eval', package], 'valid-eval').stdout, expected, 'evaluator model')
require_output(native(package, 'valid'), expected, 'native model')
# Check separate module types with both declaration orders.
for case in cases[:6]:
    for reverse in [False, True]:
        label = f"modules-{case['seed']}-{int(reverse)}"
        modules = root / label
        (modules / 'src').mkdir(parents=True)
        (modules / 'scuzz.toml').write_text('[package]\nname="generated"\n')
        for stem, source in case['modules']:
            if reverse:
                stem = {'A': 'Z', 'B': 'A'}.get(stem, stem)
                source = source.replace('A.', 'Z.').replace('B.', 'A.').replace('shadow(A: Holder)', 'shadow(Z: Holder)')
            (modules / f'src/{stem}.scuzz').write_text(source)
        module_claims = '\n'.join([
            'oracle domainValues(): Bool =\n  Main.privateValues() == 0\n',
            'oracle fromA(c: A.Choice[String]): Bool =\n  c match { case A.Choice.Wrap(A.Box(text)) => A.read(c) == Str.len(text) case A.Choice.End => A.read(c) == 0 }\n',
            'oracle fromB(c: B.Choice[Int]): Bool =\n  c match { case B.Choice.Wrap(marker, B.Box(_, value)) => B.read(c) == marker + value case B.Choice.End => B.read(c) == 0 }\n',
        ])
        if reverse:
            module_claims = module_claims.replace('A.', 'Z.').replace('B.', 'A.')
        (modules / 'modules.scuzz_verify').write_text(module_claims)
        expected_module = str(21 + 2 * (case['seed'] % 6)) + '\n'
        command(['fmt', modules], label + '-format')
        command(['check', modules], label + '-check')
        require_output(command(['eval', modules], label + '-eval').stdout, expected_module, label + ' evaluator')
        require_output(native(modules, label), expected_module, label + ' native')
        command(['fuzz', '--iterations', '6', '--seed', '41', modules], label + '-campaign')
        module_summary = json.loads((modules / 'build/fuzz/summary.json').read_text())
        assert module_summary['fuzz']['ok'] and module_summary['fuzz']['search'] > 0
        original_main = (modules / 'src/Main.scuzz').read_text()
        owner = 'Z' if reverse else 'A'
        for bad, rule in [
            (f'def bad(): {owner}.Positive = {owner}.Positive(-1)', 'private record constructor'),
            (f'def bad(p: {owner}.Positive): {owner}.Positive = p.copy(value = -1)', 'private record copy'),
            (f'record Wrapped(value: {owner}.Positive)\ndef bad(p: {owner}.Positive): {owner}.Positive = Wrapped(p).copy(value = -1).value', 'expected'),
            (f'def bad(): {owner}.PrivateBox[String] = {owner}.PrivateBox("bad")', 'private record constructor'),
        ]:
            (modules / 'src/Main.scuzz').write_text(original_main + '\n' + bad + '\n')
            command(['fmt', modules], label + '-private-format')
            rejected = command(['check', modules], label + '-private-check', success=False)
            assert rule in rejected.stdout, (label, bad, rejected.stdout)
        (modules / 'src/Main.scuzz').write_text(original_main)

command(['fuzz', '--iterations', '16', '--seed', '41', package], 'valid-campaign')
summary = json.loads((package / 'build/fuzz/summary.json').read_text())
assert summary['fuzz']['ok'] and summary['fuzz']['search'] == 10
assert summary['mutate']['ran'] > 0 and summary['mutate']['killed'] > 0

invalid = root / 'invalid'
(invalid / 'src').mkdir(parents=True)
(invalid / 'scuzz.toml').write_text('[package]\nname="invalid"\n')
for i, case in enumerate(cases):
    (invalid / 'src/Main.scuzz').write_text(case['invalid'])
    command(['fmt', invalid], f'invalid-{i}-format')
    rejected = command(['check', '--message-format=json', invalid], f'invalid-{i}-check', success=False)
    assert 'type error' in rejected.stdout and 'unexpected token' not in rejected.stdout, rejected.stdout
    if 4 <= case['seed'] % 12 < 8:
        assert 'binding pattern does not cover every value' in rejected.stdout, rejected.stdout
    if case['seed'] % 12 >= 8:
        assert '<- needs IO' in rejected.stdout, rejected.stdout

# Both engines can agree on a wrong result. The model and oracle must reject it.
mutant = root / 'mutant'
(mutant / 'src').mkdir(parents=True)
(mutant / 'scuzz.toml').write_text('[package]\nname="generated"\n')
case = cases[0]
body = case['body']
start = body.index('def f(x: Int): String =')
end = body.index('def emit(x: Int): IO[Unit] =', start)
(mutant / 'src/Case0.scuzz').write_text(body[:start] + 'def f(x: Int): String =\n  s"wrong:$x"\n\n' + body[end:])
(mutant / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  Case0.emit(0 - 8)\n')
(mutant / 'generated.scuzz_verify').write_text(claims[0])
command(['fmt', mutant], 'mutant-format')
ev = command(['eval', mutant], 'mutant-eval').stdout
compiled = native(mutant, 'mutant')
assert ev == compiled
for label, actual in [('evaluator', ev), ('native', compiled)]:
    try:
        require_output(actual, reference(case['seed'])[1] + '\n', label)
    except AssertionError:
        pass
    else:
        raise AssertionError(f'{label}: model accepts a wrong result')
command(['fuzz', '--iterations', '0', mutant], 'mutant-campaign', success=False)
rejected = json.loads((mutant / 'build/fuzz/summary.json').read_text())
assert not rejected['fuzz']['ok'] and rejected['corpus']['failures'] == 1

# The host model does not parse source or call either execution engine.
def behavior_reference(seed):
    pick = seed % 5
    tag = (seed // 5) % 4
    value = (seed // 20) % 4
    extra = (seed // 80) % 4
    shift = (seed // 320) % 4
    shown = shift + value + extra
    nested = f'{value}{extra}'
    closed = shift + value + shift + extra
    small = 1 if pick in (0, 1) else 0
    guarded = 1 if pick > 1 and pick in (2, 4) else 0
    word = 1 if pick in (0, 1, 2) else 0
    return f't:{shift}:f:{tag}:s:{shown}:n:{nested}:c:{closed}:o:{small}:g:{guarded}:b:1:d:{pick}:w:{word}:l:1'

assert [c['seed'] for c in behaviors] == [0, 1, 2, 3, 4, 5, 20, 80, 100, 320, 321, 400, 405]

def behavior_field(text, name):
    body = text if text.startswith(':') else f':{text}'
    return body.split(f':{name}:', 1)[1].split(':', 1)[0]

expected_lines = [behavior_reference(c['seed']) for c in behaviors]
assert {int(behavior_field(line, 'd')) for line in expected_lines} == set(range(5))
assert any(behavior_field(line, 't') != behavior_field(line, 'f') for line in expected_lines)
assert any(behavior_field(line, 'n') == '11' for line in expected_lines)
assert any(behavior_field(line, 'g') == '1' for line in expected_lines)
assert any(behavior_field(line, 'g') == '0' for line in expected_lines)
assert any(behavior_field(line, 'w') == '1' for line in expected_lines)
assert any(behavior_field(line, 'w') == '0' for line in expected_lines)

behavior = root / 'behavior'
(behavior / 'src').mkdir(parents=True)
(behavior / 'scuzz.toml').write_text('[package]\nname="generated"\n')
behavior_main = []
behavior_claims = []
behavior_expected = ''
for i, case in enumerate(behaviors):
    value = behavior_reference(case['seed'])
    assert case['result'] == value, case
    assert 's"${s"$value"}$extra"' in case['body']
    assert '.copy(tag = shift)' in case['body']
    assert 'case 0 | 1 =>' in case['body']
    assert 'case Bit.Off | Bit.On =>' in case['body']
    assert 'case Side.Left(n) | Side.Right(n) =>' in case['body']
    assert 'case "a" | "b" | "x | y" =>' in case['body']
    assert 'case false | true =>' in case['body']
    (behavior / f'src/Case{i}.scuzz').write_text(case['body'])
    behavior_main.append(f'    _ <- IO.println(Case{i}.run())')
    behavior_claims.append(f'oracle behavior{i}(): Bool =\n  Case{i}.run() == {json.dumps(value)}\n')
    behavior_expected += value + '\n'
(behavior / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  for {\n' + '\n'.join(behavior_main) + '\n  } yield ()\n')
(behavior / 'behavior.scuzz_verify').write_text('\n'.join(behavior_claims))
command(['fmt', behavior], 'behavior-format')
command(['check', behavior], 'behavior-check')
require_output(command(['eval', behavior], 'behavior-eval').stdout, behavior_expected, 'behavior evaluator model')
require_output(native(behavior, 'behavior'), behavior_expected, 'behavior native model')
command(['fuzz', '--iterations', '0', behavior], 'behavior-replay')
behavior_summary = json.loads((behavior / 'build/fuzz/summary.json').read_text())
assert behavior_summary['fuzz']['ok']
compiled_replay = [row for row in behavior_summary['scope']['workloads'] if row['required'] and row['engine'] == 'compiled' and row['status'] == 'passed']
assert compiled_replay, behavior_summary['scope']['workloads']

behavior_mutant = root / 'behavior-mutant'
(behavior_mutant / 'src').mkdir(parents=True)
(behavior_mutant / 'scuzz.toml').write_text('[package]\nname="generated"\n')
mutated = behaviors[0]['body'].replace('yield s"t:', 'yield s"bad:', 1)
assert mutated != behaviors[0]['body']
(behavior_mutant / 'src/Case0.scuzz').write_text(mutated)
(behavior_mutant / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  IO.println(Case0.run())\n')
(behavior_mutant / 'behavior.scuzz_verify').write_text(behavior_claims[0])
command(['fmt', behavior_mutant], 'behavior-mutant-format')
behavior_ev = command(['eval', behavior_mutant], 'behavior-mutant-eval').stdout
behavior_native = native(behavior_mutant, 'behavior-mutant')
assert behavior_ev == behavior_native
for label, actual in [('evaluator', behavior_ev), ('native', behavior_native)]:
    try:
        require_output(actual, behavior_reference(behaviors[0]['seed']) + '\n', label)
    except AssertionError:
        pass
    else:
        raise AssertionError(f'{label}: model accepts a wrong behavior result')
command(['fuzz', '--iterations', '0', behavior_mutant], 'behavior-mutant-replay', success=False)
behavior_rejected = json.loads((behavior_mutant / 'build/fuzz/summary.json').read_text())
assert not behavior_rejected['fuzz']['ok'] and behavior_rejected['corpus']['failures'] == 1
print('Generated compiler checks: 54 cases, six families, three input signs, three depths, invalid types and binding patterns, 12 module checks, 13 behavior seeds, evaluator/native models, compiled replay, search, mutation, and wrong-result rejection')
PY_CASES
  mkdir -p "$cases_dir/generator/src"
  cp examples/compiler-cases/src/*.scuzz "$cases_dir/generator/src/"
  cp examples/compiler-cases/*.scuzz_verify "$cases_dir/generator/"
  python3 - "$ROOT" "$cases_dir/generator" <<'PY_GENERATOR'
import os
import pathlib
import sys
root, target = map(pathlib.Path, sys.argv[1:])
compiler = str(root / 'examples/compiler')
(target / 'scuzz.toml').write_text('[package]\nname="compiler-cases"\n[dependencies]\ncompiler={path="' + compiler + '"}\n')
PY_GENERATOR
  mkdir -p "$cases_dir/selector/src"
  cp "$cases_dir/generator/scuzz.toml" "$cases_dir/selector/scuzz.toml"
  cat > "$cases_dir/selector/src/Main.scuzz" <<'SOURCE'
@main def main: IO[Unit] =
  for {
    dir <- Sys.getenv("GENERATOR_DIR")
    files <- Drive.fuzzCollect(dir)
    sites = Mutate.defSites(Mutate.parseLive(files), false)
    selected = List.filter(sites, site => site.stem == "Cases" && site.name == "evaluated" && site.span > 0)
    _ <- if (List.len(selected) == 1) IO.println(Str.fromInt(List.at(selected, 0).base + List.at(selected, 0).span - 2)) else IO.fail("generator mutation site is missing")
  } yield ()
SOURCE
  GENERATOR_DIR="$cases_dir/generator" "$SCUZZ" run "$cases_dir/selector" > "$cases_dir/selector.log"
  local generator_seed
  generator_seed="$(awk '/^[0-9]+$/ { print }' "$cases_dir/selector.log")"
  test -n "$generator_seed"
  "$SCUZZ" fuzz --iterations 16 --seed "$generator_seed" "$cases_dir/generator" > "$cases_dir/generator-campaign.log" 2>&1
  python3 - "$cases_dir/generator/build/fuzz/summary.json" <<'PY_SUMMARY'
import json
import pathlib
import sys
summary = json.loads(pathlib.Path(sys.argv[1]).read_text())
assert summary['fuzz']['ok'] and summary['fuzz']['search'] == 10
assert summary['mutate']['ran'] > 0 and summary['mutate']['killed'] > 0
print(f"Compiler generator: {summary['fuzz']['search']} search cases, {summary['mutate']['killed']} mutations killed")
PY_SUMMARY
)

slice_hello_outdir() {
  need_scuzz
  "$SCUZZ" run --out-dir /tmp/scuzz-cli-hello examples/hello | tee /tmp/cli-hello.out
  grep -q "Hello, Scuzz!" /tmp/cli-hello.out
  grep -q "ready." /tmp/cli-hello.out
}

slice_fixedpoint() {
  need_scuzz
  ./scripts/fixedpoint-ll.sh
}

slice_kernel() {
  need_scuzz
  maybe_wipe
  ./scripts/ci-kernel.sh
}

slice_package() {
  # package_release.sh builds the product CLI when that binary is missing.
  # Subshell: do not leak PREFIX PATH into later slices in one local run.
  (
    triple="$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m)"
    ./scripts/package_release.sh
    test -f "dist/scuzz-${triple}.tar.gz"
    test -x "dist/scuzz-${triple}/bin/scuzz"
    skia_triple="$(./scripts/skia_triple.sh)"
    test -f "dist/scuzz-${triple}/third_party/skia/prebuilt/${skia_triple}/libsk_capi.a"
    prefix=/tmp/scuzz-prefix
    rm -rf "$prefix"
    RELEASE_TGZ="$PWD/dist/scuzz-${triple}.tar.gz" PREFIX="$prefix" ./scripts/install.sh
    export PATH="$prefix/bin:$PATH"
    unset SCUZZ_HOME SCUZZ_RUNTIME || true
    test "$(command -v scuzz)" = "$prefix/bin/scuzz"
    rm -rf /tmp/scuzz-release-app
    scuzz new --ui --path /tmp scuzz-release-app
    scuzz fuzz --iterations 0 /tmp/scuzz-release-app
    grep -qx skia "$prefix/share/scuzz/crates/ffi-skia/build/sk_capi_backend"
    scuzz run --target headless --exec "" /tmp/scuzz-release-app
    test -f /tmp/scuzz-release-app/build/snapshot.png
    python3 - "$prefix" <<'PY'
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time

prefix = Path(sys.argv[1])
home = prefix / "share/scuzz"
fonts = json.loads((home / "third_party/fonts/PIN").read_text())
for font in fonts:
    name = font["name"]
    data = (home / "third_party/fonts" / (name + ".ttf")).read_bytes()
    assert hashlib.sha256(data).hexdigest() == font["sha256"]
    assert (home / "third_party/fonts" / (name + "-LICENSE")).read_bytes() == (Path("third_party/fonts") / (name + "-LICENSE")).read_bytes()
import tempfile
with tempfile.TemporaryDirectory(prefix="scuzz fonts ") as temporary:
    destination = Path(temporary)
    proof = """import runpy, sys, urllib.request
from unittest.mock import patch
script, destination = sys.argv[1:]
sys.argv = [script, destination, '--assembly', destination + '/fonts.S', '--web', destination + '/web']
with patch.object(urllib.request, 'urlopen', side_effect=RuntimeError('font proof forbids downloads')):
    runpy.run_path(script, run_name='__main__')
"""
    subprocess.run([sys.executable, "-c", proof, str(home / "scripts/fetch_fonts.py"), temporary], check=True, timeout=30)
    for font in fonts:
        name = font["name"]
        asset = name + "-" + font["sha256"][:16] + ".ttf"
        if font.get("native_only"):
            assert not (destination / "web" / asset).exists()
        else:
            assert hashlib.sha256((destination / "web" / asset).read_bytes()).hexdigest() == font["sha256"]
        assert "SYM(scuzz_font_" + name + "):" in (destination / "fonts.S").read_text()
    subprocess.run(['clang', '-c', str(destination / 'fonts.S'), '-o', str(destination / 'fonts.o')], check=True, timeout=30)
    bidi = home / "crates/ffi-skia/build/sheenbidi"
    pin = dict(line.split("=", 1) for line in (home / "third_party/skia/PIN").read_text().splitlines() if "=" in line and not line.startswith("#"))
    assert (bidi / ".stamp").read_text().strip() == pin["sheenbidi_revision"]
    subprocess.run(['clang', '-std=c11', '-DSB_CONFIG_UNITY', '-I' + str(bidi / 'Headers'), '-I' + str(bidi / 'Source'),
                    '-c', str(bidi / 'Source/SheenBidi.c'), '-o', str(destination / 'bidi.o')], check=True, timeout=30)
    joining = home / "crates/ffi-skia/build/harfbuzz"
    assert (joining / ".stamp").read_text().strip() == pin["harfbuzz_revision"]
    subprocess.run(['make', '-q', '-C', str(home / 'crates/ffi-skia'), 'build/harfbuzz/arabic_joining.h', 'build/harfbuzz/HarfBuzz-LICENSE'], check=True, timeout=30)
    assert (joining / "HarfBuzz-LICENSE").read_bytes() == Path("crates/ffi-skia/build/harfbuzz/HarfBuzz-LICENSE").read_bytes()
    proof = destination / "joining.c"
    proof.write_text('#include "arabic_joining.h"\nint main(void) { return sk_joining_type(0x645) != JOINING_TYPE_D || sk_joining_type(0x627) != JOINING_TYPE_R || sk_joining_type(0x200c) != JOINING_TYPE_U || sk_joining_type(0x200d) != JOINING_TYPE_D; }\n')
    subprocess.run(['clang', '-std=c11', '-I' + str(joining), str(proof), '-o', str(destination / 'joining')], check=True, timeout=30)
    subprocess.run([str(destination / 'joining')], check=True, timeout=30)
    assert (joining / ".source-stamp").read_text().strip() == pin["harfbuzz_revision"]
    assert (joining / "Source/harfbuzz.cc").is_file()
    snapshots = {"skia": [], "sk_sw": []}
    for name, letters in [("joining-source", ["م", "ر"]), ("joining-forms", ["ﻣ", "ﺮ"])]:
        package = destination / name
        (package / "src").mkdir(parents=True)
        (package / "scuzz.toml").write_text('[package]\nname = "' + name + '"\n\n[ui]\ndefault_runtime = "headless"\nheadless_size = [160, 96]\n')
        words = [json.dumps(letter, ensure_ascii=False) for letter in letters]
        (package / "src/Main.scuzz").write_text('@main def main: IO[Unit] = Ui.run(_ => View.fontSize(24, View.richText(Text.concat([Text.bold(Text.span(' + words[0] + ')), Text.span(' + words[1] + ')]))))\n')
        subprocess.run([str(prefix / "bin/scuzz"), "fmt", str(package)], check=True, timeout=60)
        for backend, images in snapshots.items():
            target = package / "build" / backend
            subprocess.run([str(prefix / "bin/scuzz"), "run", "--target", "headless", "--out-dir", str(target), "--exec", "", str(package)],
                           env=dict(os.environ, SCUZZ_SKIA=backend), check=True, timeout=180)
            images.append(str(target / "snapshot.png"))
    for images in snapshots.values():
        subprocess.run([sys.executable, str(home / "scripts/png_max_delta.py"), "0", *images], check=True, timeout=30)

print('Release fonts and direction: pinned data, licenses, offline reuse, and source assembly pass', flush=True)
root = Path("/tmp/scuzz-release-app")
package_out = root / "build/native package"
subprocess.run([str(prefix / "bin/scuzz"), "package", "--out-dir", str(package_out), str(root)], check=True, timeout=180)
licenses = package_out / "package/host"
if sys.platform == "darwin":
    licenses = licenses / "scuzz-release-app.app/Contents/Resources"
licenses = licenses / "licenses"
expected_licenses = [*(home / "third_party/fonts" / (font["name"] + "-LICENSE") for font in fonts), home / "third_party/skia/SheenBidi-LICENSE", joining / "HarfBuzz-LICENSE"]
assert {item.name for item in licenses.iterdir()} == {item.name for item in expected_licenses}
for source in expected_licenses:
    assert (licenses / source.name).read_bytes() == source.read_bytes()
if sys.platform != "darwin":
    import importlib.util
    from unittest.mock import patch
    spec = importlib.util.spec_from_file_location("package_macos", home / "crates/embedder-desktop/package_macos.py")
    macos_packager = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(macos_packager)
    with patch.object(macos_packager, "run", return_value=""):
        macos_packager.bundle(package_out / "scuzz-release-app", root / "build/macos-bundle/host",
                              "scuzz-release-app", "0.1.0", "dev.scuzz.release", "480", "320", "1")
    macos_licenses = root / "build/macos-bundle/host/scuzz-release-app.app/Contents/Resources/licenses"
    assert {item.name for item in macos_licenses.iterdir()} == {item.name for item in expected_licenses}
    for source in expected_licenses:
        assert (macos_licenses / source.name).read_bytes() == source.read_bytes()
print('Native package: font and text shaper licenses pass', flush=True)
out = root / "build/ide-host"
out.mkdir(parents=True, exist_ok=True)
inject = out / "inject.json"
inject.write_text(json.dumps({"v": 1, "kind": "inject", "events": [
    {"op": "tap", "id": "choicechip:Session"},
    {"op": "text", "i": 0, "value": "Increase the counter"},
    {"op": "text", "i": 1, "value": "src/Main.scuzz"},
    {"op": "tap", "id": "choicechip:Review"},
    {"op": "tap", "id": "button:Start"}]}))
env = dict(os.environ, SCUZZ_UI_SCRIPT=str(inject))
with (out / "host.log").open("w") as log:
    proc = subprocess.Popen([str(prefix / "bin/scuzz"), "ide", "--target", "headless",
                             "--out-dir", str(out)], cwd=root, env=env,
                            stdout=log, stderr=subprocess.STDOUT)
    try:
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            assert proc.poll() is None, (out / "host.log").read_text()
            request = root / "build/ide/request.json"
            debug = out / "debug.json"
            if request.exists() and debug.exists():
                ui = json.loads(debug.read_text())
                if any(v.get("label", "").startswith("Ready cards:")
                       for v in ui.get("taps", [])) or any(
                       v.get("value", "").startswith("Ready cards:")
                       for v in ui.get("signals", []) if v.get("type") == "str"):
                    break
            time.sleep(0.1)
        else:
            raise AssertionError("SDK review preparation does not finish")
        expected = hashlib.sha256((home / "bin/scuzz").read_bytes()).hexdigest()
        assert json.loads(request.read_text())["compiler"] == expected
        assert (home / "ui-host/build/ui-host").is_file()
    finally:
        (out / "inject.json").write_text(json.dumps({"v": 1, "kind": "inject",
                                                      "events": [{"op": "quit"}]}))
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=20)
PY
    scuzz run examples/hello | tee /tmp/rel-hello.out
    grep -q "Hello, Scuzz!" /tmp/rel-hello.out
    grep -q "ready." /tmp/rel-hello.out
    scuzz run --out-dir /tmp/scuzz-rel-cli examples/cli | tee /tmp/rel-cli.out
    grep -q "cli-ok" /tmp/rel-cli.out
    scuzz check "$prefix/share/scuzz/ide"
  )
}

slice_ui() {
  need_scuzz
  need_cmd python3 "sudo apt-get install -y python3"
  maybe_wipe
  "$SCUZZ" run --target headless --exec "" examples/counter
  test -f examples/counter/build/snapshot.png
  "$SCUZZ" run --target headless --exec "" --dump examples/counter/build/session.json examples/counter
  python3 - <<'PY'
import json
with open("examples/counter/build/session.json") as f:
    d = json.load(f)
assert d["v"] == 2 and d["kind"] == "dump"
assert any(s.get("name") == "count" and s.get("type") == "int" and s.get("value") == 0 for s in d["signals"])
state = [s for s in d["signals"] if s.get("name") == "state"][0]
assert state["type"] == "value" and isinstance(state["value"], dict) and "tag" in state["value"]
assert d["taps"] and d["taps"][0]["label"] == "+1"
assert isinstance(d["views"], list) and d["views"]
assert any(n.get("role") == "button" and n.get("label") == "+1" for n in d["a11y"])
assert isinstance(d["fields"], list) and isinstance(d["scrolls"], list)
PY
  printf '%s\n' '{"v":1,"kind":"inject","events":[{"op":"tap","id":"button:+1"}]}' > examples/counter/build/inject.json
  "$SCUZZ" run --target headless --exec examples/counter/build/inject.json --dump examples/counter/build/session.json examples/counter
  python3 - <<'PY'
import json
with open("examples/counter/build/session.json") as f:
    d = json.load(f)
assert any(s.get("name") == "count" and s.get("value") == 1 for s in d["signals"])
PY
  rm -f examples/counter/build/inject.json
  # Daemon headless: no --exec stays live. scuzz exec drives the channel.
  rm -f examples/counter/build/debug.json examples/counter/build/live.png
  "$SCUZZ" run --target headless examples/counter &
  daemon_pid=$!
  trap 'kill $daemon_pid 2>/dev/null || true' EXIT
  for i in $(seq 1 100); do [ -f examples/counter/build/debug.json ] && break; sleep 0.2; done
  test -f examples/counter/build/debug.json
  "$SCUZZ" exec examples/counter tap id:button:+1
  for i in $(seq 1 50); do grep -q '"name":"count","value":1' examples/counter/build/debug.json 2>/dev/null && break; sleep 0.2; done
  python3 - <<'PY'
import json
with open("examples/counter/build/debug.json") as f:
    d = json.load(f)
assert any(s.get("name") == "count" and s.get("value") == 1 for s in d["signals"])
assert d.get("last_hit", {}).get("desc") == "button:+1"
PY
  "$SCUZZ" exec examples/counter reduceMotion true lifecycle pause
  python3 - <<'PY_MOTION'
import json, time
from pathlib import Path
path = Path('examples/counter/build/debug.json')
deadline = time.monotonic() + 10
while True:
    try:
        dump = json.loads(path.read_text())
        if dump['reducedMotion'] and dump['session']['lifecycle'] == 'pause': break
    except (OSError, ValueError): pass
    assert time.monotonic() < deadline, 'CLI motion preference and pause reach the session'
    time.sleep(.05)
PY_MOTION
  "$SCUZZ" exec examples/counter lifecycle resume reduceMotion false
  python3 - <<'PY_MOTION'
import json, time
from pathlib import Path
path = Path('examples/counter/build/debug.json')
deadline = time.monotonic() + 10
while True:
    try:
        dump = json.loads(path.read_text())
        if not dump['reducedMotion'] and dump['session']['lifecycle'] == 'resume': break
    except (OSError, ValueError): pass
    assert time.monotonic() < deadline, 'CLI resume and motion preference reach the session'
    time.sleep(.05)
print('CLI motion: preference, pause, and resume reach the live session', flush=True)
PY_MOTION
  "$SCUZZ" exec examples/counter snapshot "$ROOT/examples/counter/build/live.png"
  for i in $(seq 1 50); do [ -f examples/counter/build/live.png ] && break; sleep 0.2; done
  test -f examples/counter/build/live.png
  "$SCUZZ" exec examples/counter quit
  wait $daemon_pid
  trap - EXIT
  "$SCUZZ" fuzz --iterations 0 examples/counter
  "$SCUZZ" run --target headless --exec "" examples/studio
  test -f examples/studio/build/snapshot.png
  "$SCUZZ" fuzz --iterations 0 examples/studio
  "$SCUZZ" run --target headless --exec "" examples/ide-mobile
  test -f examples/ide-mobile/build/snapshot.png
  "$SCUZZ" fuzz --iterations 0 examples/ide-mobile
  "$SCUZZ" check examples/repair
  "$SCUZZ" check examples/os
  "$SCUZZ" run --target headless --exec "" examples/os
  test -f examples/os/build/snapshot.png
  "$SCUZZ" fuzz --iterations 0 examples/os
  "$SCUZZ" check examples/layout
  "$SCUZZ" fuzz --iterations 16 examples/layout
  prove_evaluator_replay layout
  "$SCUZZ" check examples/list
  "$SCUZZ" fuzz --iterations 16 examples/list
  prove_evaluator_replay list
  "$SCUZZ" check examples/controls
  "$SCUZZ" fuzz --iterations 16 examples/controls
  prove_evaluator_replay controls
  "$SCUZZ" check examples/split
  "$SCUZZ" fuzz --iterations 16 examples/split
  prove_evaluator_replay split
  "$SCUZZ" check examples/motion
  "$SCUZZ" fuzz --iterations 16 examples/motion
  prove_evaluator_replay motion
  "$SCUZZ" check examples/select
  "$SCUZZ" fuzz --iterations 16 examples/select
  prove_evaluator_replay select
  "$SCUZZ" check examples/choices
  "$SCUZZ" fuzz --iterations 16 examples/choices
  prove_evaluator_replay choices
  "$SCUZZ" check examples/disclosure
  "$SCUZZ" fuzz --iterations 16 examples/disclosure
  prove_evaluator_replay disclosure
  "$SCUZZ" check examples/inline
  "$SCUZZ" fuzz --iterations 16 examples/inline
  prove_evaluator_replay inline
  "$SCUZZ" check examples/tooltips
  "$SCUZZ" fuzz --iterations 16 examples/tooltips
  prove_evaluator_replay tooltips
  "$SCUZZ" check examples/shaping
  "$SCUZZ" fuzz --iterations 16 examples/shaping
  prove_evaluator_replay shaping
  "$SCUZZ" check examples/themes
  "$SCUZZ" fuzz --iterations 16 examples/themes
  prove_evaluator_replay themes
  "$SCUZZ" check examples/text
  "$SCUZZ" fuzz --iterations 16 examples/text
  prove_evaluator_replay text
  "$SCUZZ" check examples/measured
  "$SCUZZ" fuzz --iterations 16 examples/measured
  prove_evaluator_replay measured
  python3 - <<'PY_LAYOUT'
import json, os, pathlib, subprocess

package = pathlib.Path("examples/layout")
for width, scale, columns in [(640, 1, 3), (300, 1, 2), (180, 1, 1), (640, 2, 3)]:
    output = package / "build" / f"resize-{width}-{scale}.json"
    events = [{"op": "resize", "width": width, "height": 480, "scale": scale},
              {"op": "tap", "id": "button:Third"}]
    script = json.dumps({"v": 1, "kind": "inject", "events": events})
    subprocess.run([os.environ["SCUZZ"], "run", "--target", "headless", "--exec",
                    script, "--dump", str(output), str(package)], check=True, timeout=60)
    dump = json.loads(output.read_text())
    buttons = {button["label"]: button for button in dump["taps"]}
    assert len({buttons[label]["x"] for label in ["First", "Second", "Third"]}) == columns, dump
    assert next(value["value"] for value in dump["signals"] if value.get("name") == "selected") == 3
    assert all(0 <= b["x"] and b["x"] + b["w"] <= width * scale and
               0 <= b["y"] and b["y"] + b["h"] <= 480 * scale for b in dump["taps"]), dump
    assert "image:Color sample" in dump["views"], dump
print("Automatic grid: resize columns, scale, and input pass")
PY_LAYOUT
  python3 - <<'PY_CACHE'
import json,os,pathlib,subprocess,tempfile
repo=pathlib.Path.cwd();cli=pathlib.Path(os.environ['SCUZZ'])
with tempfile.TemporaryDirectory(prefix='scuzz-ui-cache-') as directory:
 root=pathlib.Path(directory);(root/'src').mkdir()
 (root/'scuzz.toml').write_text('[package]\nname="cache-proof"\n[ui]\ndefault_runtime="headless"\nheadless_size=[320,240]\n')
 (root/'src/Main.scuzz').write_text('def message(): IO[String] = IO.pure("live")\n\n@main def main: IO[Unit] = message().flatMap(text => Ui.run(_ => View.column([View.text(text)])))\n')
 (root/'setup.scuzz_scenario').write_text('def setup(): IO[Unit] = IO.pure(())\n\ndef Main.message(): IO[String] = IO.pure("simulation")\n')
 (root/'claim.scuzz_verify').write_text('def simulationTitle(t: Timeline): Verdict = Verdict.alwaysHas(t, \"text:simulation\")\n')
 script=root/'idle.toml';script.write_text('[fuzz]\nevents=[]\n')
 def run(*args):
  subprocess.run([str(cli),*map(str,args)],check=True,timeout=180,stdout=subprocess.DEVNULL)
 run('fmt',root)
 run('run','--target','headless','--exec','','--dump',root/'live.json',root)
 assert json.loads((root/'live.json').read_text())['views']==['text:live']
 run('build','--verify',root)
 assert not (root/'build/fingerprint').exists()
 assert not (root/'build/fingerprint.verify').exists()
 run('fuzz','--replay',script,root)
 summary=json.loads((root/'build/fuzz/summary.json').read_text())
 assert summary['status']=='passed'
 assert 'simulationTitle' in str(summary['scope']['claims']),summary
 print('UI cache: unlinked verification invalidates both stamps; replay links the scenario output')
PY_CACHE
  python3 - <<'PY'
import json
with open("examples/studio/build/fuzz/summary.json") as f:
    d = json.load(f)
b = d["coverage"]["branches"]
assert b["total"] > 0 and b["reached"] > 0
assert all("location" in r and "reached" in r for r in b["regions"])
PY
  # The editor seeds scuzz.toml and src/ into the CWD at boot.
  # Run it from a scratch dir so the worktree root stays clean. SCUZZ_HOME
  # keeps crates/ anchored at the checkout from that CWD.
  mkdir -p scratchpad/editor
  (cd scratchpad/editor && SCUZZ_HOME="$ROOT" "$SCUZZ" run --target headless --exec "" "$ROOT/examples/editor")
  test -f examples/editor/build/snapshot.png
  python3 - <<'PY'
import json
import os
from pathlib import Path
import subprocess

repo = Path.cwd()
root = repo / "scratchpad/editor"
script = root / "layout.json"
dump = root / "layout-dump.json"
script.write_text(json.dumps({"v": 1, "kind": "inject", "events": [
    {"op": "tap", "id": "choicechip:Session"},
    {"op": "xy", "x": 200, "y": 350},
    {"op": "key", "key": "x", "text": "scope"}]}))
env = dict(os.environ, SCUZZ_HOME=str(repo), SCUZZ_UI_RUNTIME="headless",
           SCUZZ_UI_WIDTH="960", SCUZZ_UI_HEIGHT="560", SCUZZ_UI_SCALE="1",
           SCUZZ_LIVE_FRAMES="2", SCUZZ_UI_SCRIPT=str(script),
           SCUZZ_UI_DEBUG_DUMP=str(dump))
subprocess.run([str(repo / "examples/editor/build/editor")], cwd=root,
               env=env, check=True, timeout=30)
ui = json.loads(dump.read_text())
assert ui["fields"][1]["value"].endswith("scope"), "source scope field is clipped"
PY
  (cd scratchpad/editor && SCUZZ_HOME="$ROOT" "$SCUZZ" fuzz --iterations 0 "$ROOT/examples/editor")
  # Live in-memory review: the editor diffs an edited buffer against disk on
  # the evaluator, with no git and no native build of the target package.
  rm -rf scratchpad/review scratchpad/shared
  mkdir -p scratchpad/review
  cp -R examples/counter/. scratchpad/review/
  cp -R examples/shared scratchpad/shared
  rm -rf scratchpad/review/build scratchpad/shared/build
  python3 - <<'PY'
import json
src = open("scratchpad/review/src/Main.scuzz").read()
i = src.index('"Counter"') + len('"Counter')
ops = {"v": 1, "kind": "inject", "events": [
    {"op": "tap", "id": "choicechip:Code"},
    {"op": "caret", "offset": i},
    {"op": "type", "value": " app"},
    {"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"},
    {"op": "tap", "id": "outlined:Compare buffers"},
    {"op": "pump", "k": 50},
]}
open("scratchpad/review/ops.json", "w").write(json.dumps(ops))
PY
  (cd scratchpad/review && SCUZZ_HOME="$ROOT" "$SCUZZ" run --target headless --exec ops.json "$ROOT/examples/editor")
  python3 - <<'PY'
import json
with open("scratchpad/review/build/ide/report.json") as f:
    r = json.load(f)
assert r["kind"] == "diff" and r["rev"] == "buffers", r
assert r["counts"]["diverged"] >= 1, r["counts"]
assert r["review"]["complete"] and r["review"]["required"] == r["review"]["completed_required"], r["review"]
assert r["search"]["ran"] == r["search"]["iterations"] == 32, r["search"]
assert r["review"]["recorded_workloads"] == len(r["workloads"])
assert all(w["why_b"] is None for w in r["workloads"]), r["workloads"]
row = r["workloads"][0]
assert row["class"] == "diverged", row
sections = {c["section"] for c in row["delta"]["changes"]}
assert "signals" in sections, row
PY
  python3 - <<'PYREVIEWIO'
import difflib, hashlib, json, os, shutil, subprocess
from pathlib import Path
repo = Path.cwd()
cli = Path(os.environ["SCUZZ"])
proof = repo / "scratchpad/review-io"
shutil.rmtree(proof, ignore_errors=True)
target = proof / "target"
for directory in (proof / "src", target / "src", target / "corpus"):
    directory.mkdir(parents=True, exist_ok=True)
(proof / "scuzz.toml").write_text('[package]\nname = "review-proof"\n[dependencies]\ncompiler = { path = "../../examples/compiler" }\n')
(target / "scuzz.toml").write_text('[package]\nname = "review-io"\n')
baseline = 'def value(n: Int): String =\n  if (n == 3) "one" else "same"\n\n@main def main: IO[Unit] =\n  IO.pure(())\n'
(target / "src/Main.scuzz").write_text(baseline)
(target / "scenario.scuzz_scenario").write_text('def setup(): IO[Unit] =\n  IO.pure(())\n\ndef emit(n: Int where n >= 1 && n <= 3): IO[Unit] =\n  Fs.write("value.txt", Main.value(n))\n\n')
corpus = target / "corpus/only.toml"
corpus.write_text('[fuzz]\nschedule_seed = "2"\nevents = ["drive emit 3"]\n')
(proof / "src/Main.scuzz").write_text("""@main def main: IO[Unit] =
  for {
    root <- Sys.getenv("SCUZZ_REVIEW_TARGET")
    cli <- Sys.getenv("SCUZZ_REVIEW_CLI")
    same <- Sys.getenv("SCUZZ_REVIEW_SAME")
    context <- Sys.getenv("SCUZZ_REVIEW_CONTEXT")
    toml <- Fs.read(Fs.join(root, "scuzz.toml"))
    baseline <- Fs.read(Fs.join(root, "src/Main.scuzz"))
    candidate = if (same == "1") baseline else Str.replace(baseline, "one", "two")
    _ <- Diff.reviewSets(root, toml, [("Main", baseline)], [("Main", candidate)], 1, 32, cli, context)
  } yield ()
""")
env = dict(os.environ, SCUZZ_REVIEW_TARGET=str(target), SCUZZ_REVIEW_CLI=str(cli))
def review_context():
    files = [(str(p.relative_to(target)), p.read_text()) for p in sorted(target.rglob("*")) if p.is_file() and "build" not in p.relative_to(target).parts]
    return hashlib.sha256(json.dumps([hashlib.sha256(cli.read_bytes()).hexdigest(), files], separators=(',', ':')).encode()).hexdigest()
env["SCUZZ_REVIEW_CONTEXT"] = review_context()
def run(*args, **kwargs):
    return subprocess.run([str(cli), *map(str, args)], env=env, check=True, timeout=180, stdout=subprocess.DEVNULL, **kwargs)
run("fmt", target)
env["SCUZZ_REVIEW_CONTEXT"] = review_context()
run("run", proof)
exe = proof / "build/review-proof"
def review():
    env["SCUZZ_REVIEW_CONTEXT"] = review_context()
    subprocess.run([str(exe)], env=env, check=True, timeout=180, stdout=subprocess.DEVNULL)
    report = json.loads((target / "build/ide/report.json").read_text())
    assert report["review"]["complete"] and report["search"]["ran"] == 32
    assert all(w["why_b"] is None for w in report["workloads"])
    return report
report = json.loads((target / "build/ide/report.json").read_text())
assert next(w for w in report["workloads"] if w["label"].startswith("idle"))["class"] == "same"
assert next(w for w in report["workloads"] if w["label"].startswith("corpus/"))["class"] == "diverged"
shutil.rmtree(target / "build/ide/baseline")
cold = review()
assert cold["review"]["baseline_probes"] > 0, cold["review"]
warm = review()
assert warm["review"]["baseline_probes"] == 0 and warm["review"]["baseline_reused"] >= warm["review"]["required"] + 32, warm["review"]
assert warm["workloads"] == cold["workloads"] and warm["witnesses"] == cold["witnesses"]
assert warm["review"]["reached_a"] == cold["review"]["reached_a"]
cache_files = list((target / "build/ide/baseline").glob("*/*.json"))
assert cache_files
for path in cache_files:
    path.write_text("interrupted cache write")
recovered = review()
assert recovered["review"]["baseline_probes"] > 0 and recovered["workloads"] == cold["workloads"]
print("IO baseline reuse: exact workloads and witnesses; damaged cache requires fresh probes")
corpus.unlink()
report = review()
assert report["review"]["corpus"] == report["review"]["seeds"] == 0
assert next(w for w in report["workloads"] if w["label"].startswith("idle"))["class"] == "same"
assert report["search"]["divergent"] > 0 and report["witnesses"]
question = min((w for w in report["workloads"] if w["label"].startswith("witness ")), key=lambda w: len(w["events"]))
assert len(question["events"]) == 1
witness = Path(report["witnesses"][0]["path"])
# Compile and replay both sides of the same retained witness.
for side, source in (("a", baseline), ("b", baseline.replace("one", "two"))):
    (target / "src/Main.scuzz").write_text(source)
    run("fuzz", "--replay", witness, target)
    timeline = proof / ("compiled-" + side + ".txt")
    probe_env = dict(env, SCUZZ_TESTRT="1", SCUZZ_SERVE="1", SCUZZ_KIT="sealed", SCUZZ_SCHED_SEED="0", SCUZZ_DRIVE_SCRIPT=str(target / "build/fuzz/drive.json"), SCUZZ_TIMELINE_DUMP=str(timeline))
    subprocess.run([str(target / "build/review-io")], env=probe_env, check=True, timeout=20, stdout=subprocess.DEVNULL)
    expected = (target / "build/ide" / question["timelines"][side]).read_text()
    actual = timeline.read_text()
    assert actual == expected, "".join(difflib.unified_diff(expected.splitlines(True), actual.splitlines(True)))
(target / "src/Main.scuzz").write_text(baseline)
env["SCUZZ_REVIEW_SAME"] = "1"
report = review()
assert all(w["class"] == "same" for w in report["workloads"])
print("IO review: corpus, search, shrinking, compiled parity, and complete no-difference budget")
PYREVIEWIO
  python3 - <<'PYLSP'
import json, os, select, subprocess, time
from pathlib import Path
root = (Path.cwd() / "scratchpad/review").resolve()
proc = subprocess.Popen([os.environ["SCUZZ"], "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
buffer = bytearray()
def frame(message):
    body = json.dumps(message, ensure_ascii=False, separators=(',', ':')).encode()
    return b'Content-Length: ' + str(len(body)).encode() + b'\r\n\r\n' + body
def result(want):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        cut = buffer.find(b'\r\n\r\n')
        width = 4
        if cut < 0:
            cut = buffer.find(b'\n\n')
            width = 2
        if cut >= 0:
            size = int(bytes(buffer[:cut]).split(b':', 1)[1])
            end = cut + width + size
            if len(buffer) >= end:
                message = json.loads(bytes(buffer[cut + width:end]))
                del buffer[:end]
                if message.get('id') == want:
                    return message
                continue
        assert proc.poll() is None, "LSP exits before its result"
        if select.select([proc.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
            buffer.extend(os.read(proc.stdout.fileno(), 8192))
    raise AssertionError("LSP frame deadline")
try:
    initial = frame({'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}})
    assert len(initial) < 256
    proc.stdin.write(initial[:8])
    proc.stdin.flush()
    proc.stdin.write(initial[8:])
    proc.stdin.flush()
    assert 'capabilities' in result(1)['result']
    uri = (root / 'src/Main.scuzz').as_uri()
    source = (root / 'src/Main.scuzz').read_text().replace('"Counter"', '"Café"', 1)
    opened = frame({'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {'uri': uri, 'languageId': 'scuzz', 'version': 1, 'text': source}}})
    tokens = frame({'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/semanticTokens/full', 'params': {'textDocument': {'uri': uri}}})
    again = frame({'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/semanticTokens/full', 'params': {'textDocument': {'uri': uri}}})
    proc.stdin.write(opened + tokens + again)
    proc.stdin.flush()
    data = result(2)['result']['data']
    assert data and result(3)['result']['data'] == data
finally:
    proc.terminate()
    proc.wait(timeout=10)
PYLSP
  python3 - <<'PYUILIFECYCLE'
import json, os, pathlib, shutil, subprocess
root = pathlib.Path.cwd() / "scratchpad/ui-lifecycle"
shutil.rmtree(root, ignore_errors=True)
(root / "src").mkdir(parents=True)
(root / "corpus").mkdir()
(root / "scuzz.toml").write_text('[package]\nname="ui-lifecycle"\n[ui]\ndefault_runtime="headless"\n')
(root / "src/Main.scuzz").write_text('''@main def main: IO[Unit] =
  for {
    active = Signal.make(1)
    seen = Signal.make(0)
    catalog = Signal.make([Json.Obj([("id", Json.Str("one")), ("size", Json.Int(5680522464)), ("cached", Json.Bool(false)), ("profiles", Json.Arr([Json.Null(), Json.Str("cpu")]))])])
    _ <- IO.ensure(Ui.run(_ => View.column([View.bindText(Signal.map(active, n => Str.fromInt(n))), View.each(catalog, m => View.text(Json.getStr(m, "id", ""))), View.button("Observe", _ => IO.pure(()).map(_ => for {
  local = Signal.make(1)
  derived = Signal.map(local, n => n + 1)
  _ = Signal.set(seen, Signal.get(active) + Signal.get(derived) - 2)
} yield ()))])), IO.pure(()).map(_ => Signal.set(active, 0)))
  } yield ()
''')
(root / "lifecycle.scuzz_verify").write_text('''def activeAtInput(t: Timeline): Verdict =
  Verdict.onHit(t, "button:Observe", (a, b) => Timeline.signalInt(t, b, "active") == 1)

def observeCompletes(t: Timeline): Verdict =
  if (!Timeline.exists(t, i => Timeline.hit(t, i, "button:Observe"))) Verdict.ok() else if (Timeline.signalInt(t, Timeline.len(t) - 1, "seen") == 1 && Timeline.signalInt(t, Timeline.len(t) - 1, "local") == 1 && Timeline.signalInt(t, Timeline.len(t) - 1, "derived") == 2 && Timeline.signalInt(t, Timeline.len(t) - 1, "active") == 1) Verdict.ok() else Verdict.fail(Timeline.len(t) - 1, "callback signals complete during the active session")
''')
(root / "corpus/observe.toml").write_text('[fuzz]\nevents=["tap button:Observe"]\n')
result = subprocess.run([os.environ["SCUZZ"], "fuzz", "--iterations", "0", str(root)], capture_output=True, text=True, timeout=240)
assert result.returncode == 0, result.stdout + result.stderr
assert "probes run compiled" not in result.stdout + result.stderr, result.stdout + result.stderr
summary = json.loads((root / "build/fuzz/summary.json").read_text())
assert summary["fuzz"]["ok"] and summary["corpus"]["entries"] == 1 and summary["corpus"]["failures"] == 0
print("UI lifecycle: evaluator and compiled JSON snapshots match; active state and callback signal cleanup pass")
PYUILIFECYCLE
  # Fixed catalog inspection and bounded private transport use no weights.
  python3 - <<'PYGENERATION'
import hashlib, json, os, pathlib, shutil, signal, socket, subprocess, time
repo = pathlib.Path.cwd()
cli = pathlib.Path(os.environ["SCUZZ"])
next_port = 18000
def free_port():
 global next_port
 while next_port < 26000:
  p = next_port; next_port += 1
  with socket.socket() as s:
   try: s.bind(("127.0.0.1", p)); return str(p)
   except OSError: continue
 raise RuntimeError("no free port in 18000..25999")
root = repo / "scratchpad/generation-contract"
shutil.rmtree(root, ignore_errors=True)
(root / "src").mkdir(parents=True)
cache = root / "scuzz-models"
cache.mkdir()
env = dict(os.environ, HF_HUB_CACHE=str(cache))
listed = subprocess.run([str(cli), "models", "list", "--message-format=json"], env=env, check=True, capture_output=True, text=True, timeout=30)
models = json.loads(listed.stdout)["models"]
assert [m["id"] for m in models] == ["inkling-2-mini"]
assert all(m["status"] == "unavailable" for m in models)
assert not list(cache.iterdir())
no_tools = dict(env)
for key in ("HF_HUB_CACHE", "HUGGINGFACE_HUB_CACHE", "HF_HOME", "XDG_CACHE_HOME", "HOME", "SCUZZ_MODEL_CACHE"):
 no_tools.pop(key, None)
for locations, expected in (({"HF_HUB_CACHE": str(cache), "XDG_CACHE_HOME": str(root / "xdg"), "HOME": str(root / "home")}, cache), ({"HUGGINGFACE_HUB_CACHE": str(cache), "HF_HOME": str(root / "hfhome"), "XDG_CACHE_HOME": str(root / "xdg"), "HOME": str(root / "home")}, cache), ({"HF_HOME": str(root / "hfhome"), "XDG_CACHE_HOME": str(root / "xdg"), "HOME": str(root / "home")}, root / "hfhome/hub"), ({"XDG_CACHE_HOME": str(root / "xdg"), "HOME": str(root / "home")}, root / "xdg/huggingface/hub"), ({"HOME": str(root / "home")}, root / "home/.cache/huggingface/hub")):
 offline = subprocess.run([str(cli), "models", "list", "--message-format=json"], env=dict(no_tools, **locations), capture_output=True, text=True, check=True, timeout=30)
 rows = json.loads(offline.stdout)["models"]
 assert [m["id"] for m in rows] == ["inkling-2-mini"]
 assert all(m["cache"] == str(expected) and m["status"] == "unavailable" for m in rows)
 assert not list(cache.iterdir())
missing_cache = subprocess.run([str(cli), "models", "list", "--message-format=json"], env=no_tools, capture_output=True, text=True, timeout=30)
assert missing_cache.returncode != 0 and not missing_cache.stdout and "user cache location is unavailable" in missing_cache.stderr
default = subprocess.run([str(cli), "models", "list", "--message-format=json"], env=dict(no_tools, HOME=str(root / "home")), capture_output=True, text=True, check=True, timeout=30)
assert all(m["cache"] == str(root / "home/.cache/huggingface/hub") for m in json.loads(default.stdout)["models"])
partial = pathlib.Path(models[0]["path"])
partial.parent.mkdir(parents=True)
partial.write_bytes(b"incomplete")
again = subprocess.run([str(cli), "models", "list", "--message-format=json"], env=env, check=True, capture_output=True, text=True, timeout=30)
assert all(m["status"] == "unavailable" for m in json.loads(again.stdout)["models"])
assert partial.read_bytes() == b"incomplete"
unknown = subprocess.run([str(cli), "models", "download", "unlisted-model"], env=env, capture_output=True, timeout=30)
assert unknown.returncode != 0
(root / "scuzz.toml").write_text('[package]\nname="generation-contract"\nversion="0.1.0"\n[dependencies]\ngeneration={path="../../examples/editor/generation"}\n')
server = root / "server.py"
server.write_text(r'''import http.server,json,os,pathlib,sys,time
key,port,mode,pidfile=sys.argv[1:]
pathlib.Path(pidfile).write_text(str(os.getpid()))
(pathlib.Path(pidfile).parent.parent / "pid").write_text(str(os.getpid()))
class Handler(http.server.BaseHTTPRequestHandler):
 def log_message(self,*args): pass
 def reply(self,value):
  body=json.dumps(value).encode();self.send_response(200);self.send_header("Content-Length",str(len(body)));self.end_headers();self.wfile.write(body)
 def do_GET(self):
  assert self.headers["Authorization"]=="Bearer "+key
  self.reply({"data":[{"id":key}]})
 def do_POST(self):
  assert self.headers["Authorization"]=="Bearer "+key
  assert self.headers["Prefer"]=="wait=900"
  body=json.loads(self.rfile.read(int(self.headers["Content-Length"])))
  if self.path=="/apply-template": self.reply({"prompt":"controlled prompt"});return
  if self.path=="/tokenize": self.reply({"tokens":list(range(3073 if mode=="context" else 10))});return
  assert body["stream"] is False and body["max_tokens"]==1024 and body["reasoning_effort"]=="none"
  schema=body["response_format"]["json_schema"]["schema"]
  assert schema["additionalProperties"] is False and schema["properties"]["edits"]["maxItems"]==3
  req=json.JSONDecoder().raw_decode(body["messages"][1]["content"])[0]
  reply={"change":"Print two.","edits":[{"path":"src/Main.scuzz","search":req["sources"][0]["content"].strip(),"replacement":"@main def main: IO[Unit] = IO.println(2)"}]}
  if mode=="stale": reply["request"]="stale"
  if mode=="timeout": time.sleep(5)
  if mode=="interrupt": time.sleep(120)
  self.reply({"choices":[{"finish_reason":"length" if mode=="truncated" else "stop","message":{"content":"<think>reasoning" if mode=="reasoning" else json.dumps(reply)}}],"usage":{},"timings":{}})
http.server.HTTPServer(("127.0.0.1",int(port)),Handler).serve_forever()
''')
(root / "src/Main.scuzz").write_text('''@main def main: IO[Unit] =
  for {
    mode <- Sys.getenv("GENERATION_PROOF_MODE")
    _ <- if (mode == "request") exportRequest() else transport()
  } yield ()

def exportRequest(): IO[Unit] =
  for {
    root <- Sys.getenv("GENERATION_PROOF_ROOT")
    compiler <- Sys.getenv("COMMAND_PROOF_COMPILER")
    request <- Proposal.make(root, "Check finite command refusals", ["src/Main.scuzz"], compiler, [])
    _ <- Fs.mkdirs(Fs.join(root, "build"))
    _ <- Fs.write(Fs.join(root, "build/command-request.json"), Proposal.text(request))
  } yield ()

def transport(): IO[Unit] =
  for {
    root <- Sys.getenv("GENERATION_PROOF_ROOT")
    mode <- Sys.getenv("GENERATION_PROOF_MODE")
    id <- Sys.getenv("GENERATION_PROOF_MODEL")
    port <- Sys.getenv("GENERATION_PROOF_PORT")
    key <- Uuid.v4()
    dir = Fs.join(root, "owned")
    _ <- Fs.mkdirs(dir)
    exited <- Ref.of(false)
    script = Fs.join(root, "server.py")
    command = List.join(["exec python3", Models.quote(script), Models.quote(key), port, Models.quote(mode), Models.quote(Fs.join(dir, "pid"))], " ")
    job <- Fiber.fork(IO.ensure(Sys.exec(command).map(_ => ()), Ref.set(exited, true)))
    process = Generate.Process(job, exited, Str.concat("http://127.0.0.1:", port), key, dir, "cpu")
    model <- Models.select(id)
    request = Json.Obj([("request", Json.Str("controlled")), ("baseline", Json.Str(Hash.sha256("baseline"))), ("kind", Json.Str("behavior")), ("allowed", Json.Arr([Json.Str("src/Main.scuzz")])), ("sources", Proposal.pairsJson([("src/Main.scuzz", "@main def main: IO[Unit] = IO.println(1)")]))])
    result <- IO.ensure(IO.attempt(IO.timeout(if (mode == "timeout") 500 else 5000, Generate.ready(process).flatMap(_ => Generate.complete(process, request, model, _ => IO.pure(()))))), Generate.stop(process))
    _ <- result match {
      case Result.Ok(_) => Models.need(mode == "ok", "invalid controlled reply passed")
      case Result.Err(e) => if (mode == "ok") IO.fail(e) else IO.pure(())
    }
    _ <- IO.println("controlled transport ok")
  } yield ()
''')
# Build once. Each native run owns a fresh process and private key.
subprocess.run([str(cli), "run", str(root)], env=dict(env, GENERATION_PROOF_ROOT=str(root), GENERATION_PROOF_MODE="ok", GENERATION_PROOF_MODEL="inkling-2-mini", GENERATION_PROOF_PORT=free_port()), check=True, timeout=240, stdout=subprocess.DEVNULL)
exe = root / "build/generation-contract"
subprocess.run([str(exe)], env=dict(env, GENERATION_PROOF_ROOT=str(root), GENERATION_PROOF_MODE="request", COMMAND_PROOF_COMPILER=hashlib.sha256(cli.read_bytes()).hexdigest()), check=True, timeout=30)
request = json.loads((root / "build/command-request.json").read_text())
source = (root / "src/Main.scuzz").read_bytes()
existing = root / "build/proposals/existing"
existing.mkdir(parents=True)
(existing / "preserve").write_text("existing publication")
cases = []
for name, key, value in (("version", "v", 2), ("baseline", "baseline", "0" * 64), ("compiler", "compiler", "0" * 64), ("scope", "allowed", ["../Main.scuzz"]), ("limits", "limits", {}), ("feedback", "feedback", {}), ("unknown-field", "extra", 1)):
 changed = dict(request)
 changed[key] = value
 cases.append((name, changed, "inkling-2-mini", root / "build/proposals" / name))
cases.extend((("unknown-model", request, "unlisted", root / "build/proposals/unknown-model"), ("existing", request, "inkling-2-mini", existing), ("source-output", request, "inkling-2-mini", root / "src/forbidden"), ("build-output", request, "inkling-2-mini", root / "build/forbidden"), ("unavailable", request, "inkling-2-mini", root / "build/proposals/unavailable")))
for name, body, model, out in cases:
 file = root / "build" / (name + ".json")
 file.write_text(json.dumps(body))
 refused = subprocess.run([str(cli), "ide", "generate-suggestion", str(root), "--request", str(file), "--model", model, "--out", str(out)], env=env, capture_output=True, timeout=30)
 assert refused.returncode != 0 and not refused.stdout and refused.stderr, (name, refused.stdout, refused.stderr)
 assert b"Loading model" not in refused.stderr
 assert (root / "src/Main.scuzz").read_bytes() == source
 assert (existing / "preserve").read_text() == "existing publication"
 if name != "existing": assert not out.exists(), name
def alive(pid):
 try:
  os.kill(pid,0)
  state = pathlib.Path("/proc") / str(pid) / "stat"
  return not (state.exists() and state.read_text().rsplit(")",1)[1].split()[0] == "Z")
 except (ProcessLookupError,FileNotFoundError): return False
unrelated = subprocess.Popen(["sleep", "120"])
try:
 for model in ("inkling-2-mini",):
  for sig in (signal.SIGINT, signal.SIGTERM):
   (root / "pid").unlink(missing_ok=True)
   runenv = dict(env, GENERATION_PROOF_ROOT=str(root), GENERATION_PROOF_MODE="interrupt", GENERATION_PROOF_MODEL=model, GENERATION_PROOF_PORT=free_port())
   child = subprocess.Popen([str(exe)], env=runenv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
   try:
    deadline = time.monotonic()+5
    while not (root / "pid").exists() and time.monotonic()<deadline:
     assert child.poll() is None
     time.sleep(.005)
    pid = int((root / "pid").read_text())
    assert alive(pid)
    child.send_signal(sig)
    assert child.wait(timeout=5) == 128 + sig
    deadline = time.monotonic()+2
    while alive(pid) and time.monotonic()<deadline: time.sleep(.02)
    assert not alive(pid), (model,sig,pid)
    assert not (root / "owned").exists() and unrelated.poll() is None
   finally:
    if child.poll() is None:
     child.kill();child.wait(timeout=5)
 for model in ("inkling-2-mini",):
  for mode in ("ok", "stale", "truncated", "reasoning", "context", "timeout"):
   (root / "pid").unlink(missing_ok=True)
   runenv = dict(env, GENERATION_PROOF_ROOT=str(root), GENERATION_PROOF_MODE=mode, GENERATION_PROOF_MODEL=model, GENERATION_PROOF_PORT=free_port())
   subprocess.run([str(exe)], env=runenv, check=True, timeout=15, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
   pid = int((root / "pid").read_text())
   deadline = time.monotonic()+2
   while alive(pid) and time.monotonic()<deadline: time.sleep(.02)
   assert not alive(pid), (model,mode,pid)
   assert not (root / "owned").exists()
   assert unrelated.poll() is None
 assert partial.read_bytes() == b"incomplete" and unrelated.poll() is None
finally:
 unrelated.terminate();unrelated.wait(timeout=5)
import urllib.request
crank_ws = root / "crank-hardening"
helper = crank_ws / "pkg/helper"
pkg = crank_ws / "pkg"
(helper / "src").mkdir(parents=True)
(pkg / "src").mkdir(parents=True)
(pkg / "corpus").mkdir(parents=True)
(pkg / ".scuzz/ide").mkdir(parents=True)
(helper / "scuzz.toml").write_text('[package]\nname = "helper"\nversion = "0.1.0"\n')
(helper / "src/HelperMod.scuzz").write_text('def v1(): String =\n  "v1"\n\ndef v2(): String =\n  "v2"\n\ndef v3(): String =\n  "v3"\n\ndef writeV2(): IO[Unit] =\n  Fs.write("out.txt", "v2")\n\ndef writeExtra(s: String): IO[Unit] =\n  Fs.write("unused.txt", s)\n')
(pkg / "scuzz.toml").write_text('[package]\nname = "helper"\nversion = "0.1.0"\ndescription = "helper"\n\n[dependencies]\nhelper = { path = "helper" }\n\n[fuzz]\nscore_floor = 0.0\n')
(pkg / "src/Main.scuzz").write_text('def step(): IO[Unit] =\n  Fs.write("out.txt", HelperMod.v1())\n\n@main def main: IO[Unit] =\n  step()\n')
(pkg / "smoke.scuzz_scenario").write_text('def setup(): IO[Unit] =\n  Fs.write("out.txt", "init")\n\ndef runStep(): IO[Unit] =\n  Main.step()\n')
(pkg / "smoke.scuzz_verify").write_text('def writesExpected(t: Timeline): Verdict =\n  Verdict.every(t, i => !Timeline.driveHas(t, i, "runStep") || Timeline.fileTextIs(t, i, "out.txt", "v1") || Timeline.fileTextIs(t, i, "out.txt", "v2") || Timeline.fileTextIs(t, i, "out.txt", "v3"))\n')
(pkg / "corpus/run.toml").write_text('[fuzz]\nevents = ["drive runStep"]\n')
subprocess.run([str(cli), "fmt", str(helper)], env=env, check=True, timeout=30, stdout=subprocess.DEVNULL)
subprocess.run([str(cli), "fmt", str(pkg)], env=env, check=True, timeout=30, stdout=subprocess.DEVNULL)
def run_crank(rounds=1):
 proc = subprocess.run([str(cli), "ide", "crank", "--rounds", str(rounds), "--message-format=json", str(pkg)], env=env, capture_output=True, text=True, timeout=180)
 assert proc.returncode == 0, (proc.returncode, proc.stdout, proc.stderr)
 return json.loads(proc.stdout)
idle0 = run_crank(1)
assert idle0["results"][0]["status"] == "idle", idle0
base_hash = idle0["baseline"]
(pkg / ".scuzz/ide/session.json").write_text(json.dumps({"objective": "switch output to v2", "allowed": ["src/Main.scuzz", "src/HelperMod.scuzz"]}))
outside = crank_ws / "outside.scuzz"
outside.write_text('def step(): IO[Unit] =\n  Fs.write("out.txt", "outside")\n\n@main def main: IO[Unit] =\n  step()\n')
sym_file = pkg / "build/proposals/01-sym-file/src"
sym_file.mkdir(parents=True)
(sym_file / "Main.scuzz").symlink_to(outside)
c1 = run_crank(1)
assert c1["published"] == 0 and c1["rejected"] == 1 and "unsafe resolved path" in c1["results"][0]["diagnostic"], c1
outside_dir = crank_ws / "outside-dir"
(outside_dir / "src").mkdir(parents=True)
(outside_dir / "src/Main.scuzz").write_text(outside.read_text())
(pkg / "build/proposals/02-sym-dir").symlink_to(outside_dir)
c2 = run_crank(1)
assert c2["published"] == 0 and c2["rejected"] == 1 and "unsafe resolved path" in c2["results"][0]["diagnostic"], c2
v2_src = 'def step(): IO[Unit] =\n  Fs.write("out.txt", HelperMod.v2())\n\n@main def main: IO[Unit] =\n  step()\n'
v2_sha = hashlib.sha256(v2_src.encode()).hexdigest()
def pub_meta(req_id, base, files, kind="behavior", v=1):
 return json.dumps({"v": v, "request": req_id, "baseline": base, "kind": kind, "generator": "external", "files": [{"path": p, "sha256": h} for p, h in files]})
corrupt_dir = pkg / "build/proposals/03-corrupt"
corrupt_dir.mkdir(parents=True)
(corrupt_dir / "proposal.json").write_text('{"v": 1, "kind":')
mismatch_dir = pkg / "build/proposals/04-hash-mismatch"
(mismatch_dir / "src").mkdir(parents=True)
(mismatch_dir / "src/Main.scuzz").write_text("partial write")
(mismatch_dir / "proposal.json").write_text(pub_meta("req-04", base_hash, [("src/Main.scuzz", v2_sha)]))
rule_dir = pkg / "build/proposals/05-rule-draft"
rule_dir.mkdir(parents=True)
rule_src = (pkg / "smoke.scuzz_verify").read_text()
(rule_dir / "smoke.scuzz_verify").write_text(rule_src)
(rule_dir / "proposal.json").write_text(json.dumps({"v": 1, "request": "req-rule", "baseline": base_hash, "kind": "rule", "witness": "a" * 64, "generator": "external", "files": [{"path": "smoke.scuzz_verify", "sha256": hashlib.sha256(rule_src.encode()).hexdigest()}]}))
bad_meta = pkg / "build/proposals/06-bad-meta"
(bad_meta / "src").mkdir(parents=True)
(bad_meta / "src/Main.scuzz").write_text(v2_src)
(bad_meta / "proposal.json").write_text(pub_meta("req-06", base_hash, [("src/Main.scuzz", v2_sha)], v=2))
undeclared = pkg / "build/proposals/07-undeclared"
(undeclared / "src").mkdir(parents=True)
(undeclared / "src/Main.scuzz").write_text(v2_src)
(undeclared / "src/Extra.scuzz").write_text('def extra(): Int =\n  1\n')
(undeclared / "proposal.json").write_text(pub_meta("req-07", base_hash, [("src/Main.scuzz", v2_sha)]))
c3 = run_crank(2)
assert c3["published"] == 0 and c3["rejected"] == 2, c3
assert [r["diagnostic"] for r in c3["results"]] == ["invalid publication fields", "undeclared publication file"], c3
for skipped in ("03-corrupt", "04-hash-mismatch", "05-rule-draft"):
 assert not (pkg / ".scuzz/ide/sync/claimed" / (skipped + ".json")).exists(), skipped
shutil.rmtree(corrupt_dir)
dup_dir = pkg / "build/proposals/03b-dup-stem"
(dup_dir / "src").mkdir(parents=True)
dup_src = 'def shadow(): Int =\n  1\n'
(dup_dir / "src/HelperMod.scuzz").write_text(dup_src)
(dup_dir / "proposal.json").write_text(pub_meta("req-dup", base_hash, [("src/HelperMod.scuzz", hashlib.sha256(dup_src.encode()).hexdigest())]))
c_dup = run_crank(1)
assert c_dup["published"] == 0 and c_dup["rejected"] == 1 and c_dup["results"][0]["diagnostic"] == "duplicate module stem", c_dup
inc_dir = pkg / "build/proposals/03c-mut-incomplete"
(inc_dir / "src").mkdir(parents=True)
inc_src = 'def guard(): Int =\n  10 / (if (true) 1 else 0)\n\ndef step(): IO[Unit] =\n  if (guard() == 10) Fs.write("out.txt", HelperMod.v2()) else IO.pure(())\n\n@main def main: IO[Unit] =\n  step()\n'
(inc_dir / "src/Main.scuzz").write_text(inc_src)
subprocess.run([str(cli), "fmt", str(inc_dir)], env=env, check=True, timeout=30, stdout=subprocess.DEVNULL)
inc_fmt = (inc_dir / "src/Main.scuzz").read_text()
(inc_dir / "proposal.json").write_text(pub_meta("req-inc", base_hash, [("src/Main.scuzz", hashlib.sha256(inc_fmt.encode()).hexdigest())]))
c_inc = run_crank(1)
assert c_inc["published"] == 0 and c_inc["rejected"] == 1 and c_inc["results"][0]["diagnostic"] == "mutation-incomplete", c_inc
surv_dir = pkg / "build/proposals/03d-mut-survived"
(surv_dir / "src").mkdir(parents=True)
surv_src = 'def step(): IO[Unit] =\n  HelperMod.writeExtra(Str.fromInt(if (true) 1 else 2)).flatMap(_ => HelperMod.writeV2())\n\n@main def main: IO[Unit] =\n  step()\n'
(surv_dir / "src/Main.scuzz").write_text(surv_src)
subprocess.run([str(cli), "fmt", str(surv_dir)], env=env, check=True, timeout=30, stdout=subprocess.DEVNULL)
surv_fmt = (surv_dir / "src/Main.scuzz").read_text()
(surv_dir / "proposal.json").write_text(pub_meta("req-surv", base_hash, [("src/Main.scuzz", hashlib.sha256(surv_fmt.encode()).hexdigest())]))
c_surv = run_crank(1)
assert c_surv["published"] == 0 and c_surv["rejected"] == 1 and c_surv["results"][0]["diagnostic"] == "mutation-survived", c_surv
assert not list((pkg / ".scuzz/ide/cards").glob("*/card.json"))
(mismatch_dir / "src/Main.scuzz").write_text(v2_src)
serve_port = free_port()
srv = subprocess.Popen([str(cli), "ide", "serve", "--port", serve_port, "--once", "--generate", "--rounds", "1", "--message-format=json", str(pkg)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
 ready_line = srv.stdout.readline()
 assert ready_line, srv.stderr.read()
 ready_doc = json.loads(ready_line)
 assert ready_doc["ok"] is True and ready_doc["generate"] is True, ready_doc
 deadline = time.monotonic() + 180
 snap = None
 while time.monotonic() < deadline:
  try:
   req_http = urllib.request.Request("http://127.0.0.1:" + serve_port + "/v1/ide/sync", headers={"Authorization": "Bearer " + ready_doc["token"]})
   with urllib.request.urlopen(req_http, timeout=10) as resp:
    snap = json.loads(resp.read().decode())
   break
  except OSError:
   assert srv.poll() is None, srv.stderr.read()
   time.sleep(0.05)
 assert snap is not None and len(snap["cards"]) == 1 and snap["cards"][0]["proposal"] == "04-hash-mismatch", snap
 out_rest, err_rest = srv.communicate(timeout=15)
 assert srv.returncode == 0 and out_rest == "", (srv.returncode, out_rest, err_rest)
finally:
 if srv.poll() is None:
  srv.kill();srv.wait(timeout=5)
assert not (pkg / ".scuzz/ide/sync/claimed/05-rule-draft.json").exists() and (rule_dir / "proposal.json").exists()
assert 'name = "helper"' in (pkg / "scuzz.toml").read_text() and 'description = "helper"' in (pkg / "scuzz.toml").read_text()
(pkg / "src/Main.scuzz").write_text(v2_src)
v3_src = 'def step(): IO[Unit] =\n  Fs.write("out.txt", HelperMod.v3())\n\n@main def main: IO[Unit] =\n  step()\n'
stale_dir = pkg / "build/proposals/08-stale-base"
(stale_dir / "src").mkdir(parents=True)
(stale_dir / "src/Main.scuzz").write_text(v3_src)
(stale_dir / "proposal.json").write_text(pub_meta("req-08", base_hash, [("src/Main.scuzz", hashlib.sha256(v3_src.encode()).hexdigest())]))
c_stale = run_crank(1)
assert c_stale["published"] == 0 and c_stale["rejected"] == 1 and c_stale["results"][0]["diagnostic"] == "stale-proposal-baseline", c_stale
assert (pkg / "src/Main.scuzz").read_text() == v2_src
print("Generation: offline catalog, finite command refusals, the pinned local profile, strict schema, context, timeout, signals, private HTTP, inbox hardening, and owned cleanup")
PYGENERATION
  # Controlled artifacts exercise the shared finite command without weights.
  python3 - <<'PYGENCOMMAND'
import hashlib, io, json, os, pathlib, platform, re, shlex, shutil, signal, socket, subprocess, tarfile, tempfile, time

repo = pathlib.Path.cwd()
cli = pathlib.Path(os.environ["SCUZZ"])
next_port = 18500
def free_port():
 global next_port
 while next_port < 26000:
  p = next_port; next_port += 1
  with socket.socket() as s:
   try: s.bind(('127.0.0.1', p)); return str(p)
   except OSError: continue
 raise RuntimeError('no free port in 18500..25999')
root = pathlib.Path(tempfile.mkdtemp(prefix='scuzz-gate3-command-live-')).resolve()
generation = root / 'generation'
shutil.copytree(repo / 'examples/editor/generation', generation, ignore=shutil.ignore_patterns('build'))
(generation / 'scuzz.toml').write_text('[package]\nname="generation"\n[dependencies]\ncompiler={path="' + str(repo / 'examples/compiler') + '"}\n')
server = b'''#!/usr/bin/env python3
import http.server,json,os,pathlib,sys,time
if '--version' in sys.argv:
 print('build 12898, commit a3f7cb2b9');sys.exit(0)
if '--list-devices' in sys.argv:
 print('Available devices:\\n  Vulkan0: Controlled GPU');sys.exit(0)
def arg(name): return sys.argv[sys.argv.index(name)+1]
assert arg('--host')=='127.0.0.1' and arg('--parallel')=='1' and arg('--ctx-size')=='4096'
assert arg('--device')=='Vulkan0' and arg('--n-gpu-layers')=='auto'
key=arg('--api-key')
pathlib.Path(os.environ['CONTROLLED_PID']).write_text(str(os.getpid()))
class Handler(http.server.BaseHTTPRequestHandler):
 def log_message(self,*args): pass
 def reply(self,value):
  data=json.dumps(value).encode();self.send_response(200);self.send_header('Content-Length',str(len(data)));self.end_headers();self.wfile.write(data)
 def do_GET(self):
  assert self.headers['Authorization']=='Bearer '+key
  self.reply({'data':[{'id':key}]})
 def do_POST(self):
  assert self.headers['Authorization']=='Bearer '+key and self.headers['Prefer']=='wait=900'
  body=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
  if self.path=='/apply-template': self.reply({'prompt':'controlled prompt'});return
  if self.path=='/tokenize': self.reply({'tokens':[1,2,3]});return
  assert body['model']==key and not body['stream'] and body['max_tokens']==1024
  schema=body['response_format']['json_schema']['schema']
  request=json.JSONDecoder().raw_decode(body['messages'][1]['content'])[0]
  proposal={'change':'Print two.','edits':[{'path':'src/Main.scuzz','search':request['sources'][0]['content'].strip(),'replacement':'@main def main: IO[Unit] = IO.println(2)'}]}
  pathlib.Path(os.environ['CONTROLLED_RECEIVED']).write_text('ready')
  if os.environ.get('CONTROLLED_ACTION')=='hang': time.sleep(120)
  self.reply({'choices':[{'finish_reason':'stop','message':{'content':json.dumps(proposal)}}]})
http.server.HTTPServer(('127.0.0.1',int(arg('--port'))),Handler).serve_forever()
'''
archive = io.BytesIO()
with tarfile.open(fileobj=archive, mode='w:gz') as tar:
 entry = tarfile.TarInfo('llama-b12898/llama-server')
 entry.size = len(server)
 entry.mode = 0o700
 tar.addfile(entry, io.BytesIO(server))
artifact = archive.getvalue()
weights = b'controlled weights'
models = generation / 'src/Models.scuzz'
source = models.read_text()
for count, digest in ((9138716608, 'b42841608ea380ddde5a3f1125081357128a3c71b80d006246de4e31292fc6c1'), (13631779296, 'e2d03e8c92ac21cff0e3309b95f40dfd27d1825184f0d2bc09db249797273639'), (17629760736, 'e64276656f072e9b2197a61723667cbdb71da66a716ffd966e572c21088f3cd3'), (22867452896, '2da51788d43a17e1f033bec420fa83ba9cb87ac1f0130dc9135a4d2ed2678b68')):
 source = source.replace(str(count), str(len(weights))).replace(digest, hashlib.sha256(weights).hexdigest())
source = re.sub(r'Backend\("([^"]+)", "([^"]+)", [0-9]+, "[a-f0-9]+"\)', lambda m: 'Backend("' + m[1] + '", "' + m[2] + '", ' + str(len(artifact)) + ', "' + hashlib.sha256(artifact).hexdigest() + '")', source)
models.write_text(source)
generate = generation / 'src/Generate.scuzz'
gen_source = generate.read_text()
assert 'port <- Random.nextInt(30000)' in gen_source and 'port + 30000' in gen_source
generate.write_text(gen_source.replace('port <- Random.nextInt(30000)', 'port <- Sys.getenv("CONTROLLED_PORT").map(s => Str.toInt(s, 0))').replace('port + 30000', 'port'))
cache = root / 'cache'
backend_platform = platform.system() + '-' + platform.machine()
if backend_platform in ('Linux-x86_64', 'Linux-aarch64'): backend_platform += '-vulkan'
backend = cache / 'scuzz/tools/llama/b12898' / backend_platform
backend.mkdir(parents=True)
(backend / 'release.tar.gz').write_bytes(artifact)
model_cache = root / 'models-cache'
rev = '8078d149286eec7193795413b9e0643da6d11fa1'
for filename in ('Mainline_Support/Inkling-2-Mini-UD-Q2_K_XL.gguf_file', 'Mainline_Support/Inkling-2-Mini-UD-Q3_K_XL.gguf_file', 'Mainline_Support/Inkling-2-Mini-UD-Q4_K_XL.gguf_file', 'Mainline_Support/Inkling-2-Mini-UD-Q8_K_XL.gguf_file'):
 path = model_cache / 'models--unsloth--Inkling-2-Mini-GGUF' / 'snapshots' / rev / filename
 path.parent.mkdir(parents=True, exist_ok=True)
 path.write_bytes(weights)
(root / 'src').mkdir()
(root / 'scuzz.toml').write_text('[package]\nname="controlled-command"\n[dependencies]\ngeneration={path="generation"}\n')
(root / 'src/Main.scuzz').write_text('''@main def main: IO[Unit] =
  for {
    root <- Sys.getenv("CONTROLLED_ROOT")
    model <- Sys.getenv("CONTROLLED_MODEL")
    compiler <- Sys.getenv("SCUZZ_EXECUTABLE_SHA256")
    deadline <- Sys.getenv("CONTROLLED_TIMEOUT")
    request <- Proposal.make(root, "Print two", ["src/Main.scuzz"], compiler, [])
    file = Fs.join(root, "request.json")
    _ <- Fs.write(file, Proposal.text(request))
    _ <- if (model == "") IO.pure(()) else if (deadline == "yes") IO.timeout(3000, Generate.command(root, file, model, Fs.join(root, "candidate"), false)) else Generate.command(root, file, model, Fs.join(root, "candidate"), false)
  } yield ()
''')
target = root / 'target'
(target / 'src').mkdir(parents=True)
(target / 'scuzz.toml').write_text('[package]\nname="target"\n')
original = b'@main def main: IO[Unit] = IO.println(1)'
(target / 'src/Main.scuzz').write_bytes(original)
tools = root / 'tools'
tools.mkdir()
real_awk = shutil.which('awk')
assert real_awk
(tools / 'awk').write_text('#!/bin/sh\ncase "$1" in *MemAvailable:*) printf \'34359738368\\n\';; *"Pages free:"*) printf \'34359738368\\n\';; *) exec ' + shlex.quote(real_awk) + ' "$@";; esac\n')
(tools / 'awk').chmod(0o700)
env = dict(os.environ, PATH=str(tools)+os.pathsep+os.environ['PATH'], XDG_CACHE_HOME=str(cache), HF_HUB_CACHE=str(model_cache), CONTROLLED_ROOT=str(target), CONTROLLED_PID=str(root/'pid'), CONTROLLED_RECEIVED=str(root/'received'), CONTROLLED_MODEL='inkling-2-mini')
subprocess.run([str(cli), 'run', str(root)], env=dict(env, CONTROLLED_MODEL=''), check=True, timeout=240)
exe = root / 'build/controlled-command'
unrelated = subprocess.Popen(['sleep','120'])
try:
 for model in ('inkling-2-mini',):
  result = subprocess.run([str(exe)], env=dict(env, CONTROLLED_MODEL=model, CONTROLLED_PORT=free_port()), check=True, capture_output=True, text=True, timeout=30)
  output = json.loads(result.stdout)
  assert output['result']=='published' and output['model']==model and output['behavioral_review']=='pending' and not output['accepted']
  candidate = target / 'candidate'
  metadata = json.loads((candidate / 'proposal.json').read_text())
  content = (candidate / 'src/Main.scuzz').read_bytes()
  assert metadata['request']==output['request'] and metadata['baseline']==output['baseline'] and metadata['files'][0]['sha256']==hashlib.sha256(content).hexdigest()
  assert (target / 'src/Main.scuzz').read_bytes()==original and content!=original
  pid = int((root / 'pid').read_text())
  try: os.kill(pid,0)
  except ProcessLookupError: pass
  else: raise AssertionError(('owned backend remains',pid))
  assert unrelated.poll() is None and not list((cache/'scuzz/requests').iterdir())
  print('Controlled finite command:',model,'structured publication, no source writes, pending review, owned cleanup',flush=True)
  shutil.rmtree(candidate)
 for model in ('inkling-2-mini',):
  for sig in (signal.SIGINT, signal.SIGTERM):
   (root / 'received').unlink(missing_ok=True)
   child = subprocess.Popen([str(exe)], env=dict(env, CONTROLLED_MODEL=model, CONTROLLED_ACTION='hang', CONTROLLED_PORT=free_port()), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
   try:
    deadline = time.monotonic()+10
    while not (root / 'received').exists() and time.monotonic()<deadline:
     assert child.poll() is None, (model, sig, child.returncode, child.communicate())
     time.sleep(.01)
    assert (root / 'received').exists()
    pid = int((root / 'pid').read_text())
    child.send_signal(sig)
    stdout, stderr = child.communicate(timeout=5)
    assert child.returncode == 128 + sig and not stdout, (model,sig,child.returncode,stderr)
   finally:
    if child.poll() is None:
     child.kill();child.wait(timeout=5)
   try: os.kill(pid,0)
   except ProcessLookupError: pass
   else: raise AssertionError(('interrupted backend remains',pid))
   assert not (target / 'candidate').exists() and (target / 'src/Main.scuzz').read_bytes()==original
   assert not list((cache/'scuzz/requests').iterdir()) and unrelated.poll() is None
  (root / 'received').unlink(missing_ok=True)
  timed = subprocess.run([str(exe)], env=dict(env, CONTROLLED_MODEL=model, CONTROLLED_ACTION='hang', CONTROLLED_TIMEOUT='yes', CONTROLLED_PORT=free_port()), capture_output=True, text=True, timeout=10)
  assert timed.returncode != 0 and not timed.stdout and 'timeout' in timed.stderr and (root / 'received').exists(), (model,timed.returncode,timed.stderr)
  pid = int((root / 'pid').read_text())
  try: os.kill(pid,0)
  except ProcessLookupError: pass
  else: raise AssertionError(('timed-out backend remains',pid))
  assert not (target / 'candidate').exists() and (target / 'src/Main.scuzz').read_bytes()==original
  assert not list((cache/'scuzz/requests').iterdir()) and unrelated.poll() is None
  assert (backend/'release.tar.gz').read_bytes()==artifact
  assert not list(root.glob('.scuzz-publish-*'))
  print('Controlled finite command:',model,'interruptions and timeout preserve source and cache, remove incomplete output, and stop only owned work',flush=True)
finally:
 unrelated.terminate();unrelated.wait(timeout=5)
PYGENCOMMAND
  # Live choices select the displayed lane and retain complete local evidence.
  python3 - <<'PYDECK'
import hashlib, json, os, shutil, subprocess, time
from pathlib import Path
repo = Path.cwd()
root = (repo / "scratchpad/review").resolve()
shutil.rmtree(root / ".scuzz/ide", ignore_errors=True)
shutil.rmtree(root / "build/ide", ignore_errors=True)
shutil.rmtree(root / "build/proposals/p1", ignore_errors=True)
src = (root / "src/Main.scuzz").read_text()
if '"Counter app"' in src:
    src = src.replace('"Counter app"', '"Counter"', 1)
    (root / "src/Main.scuzz").write_text(src)
prop = src.replace('"Counter"', '"Counter app"', 1)
d = root / "build/proposals/p1"
stage = root / "build/p1.stage"
(stage / "src").mkdir(parents=True, exist_ok=True)
(stage / "src/Main.scuzz").write_text(prop)
session_dir = root / ".scuzz/ide"
session_dir.mkdir(parents=True, exist_ok=True)
(session_dir / "session.json").write_text(json.dumps({"v": 1, "objective": "Review behavior", "allowed": ["src/Main.scuzz", "src/Other.scuzz"], "mode": "external", "model": "inkling-2-mini", "requests": 0}))
records = [{"path": "src/" + p.name, "content": p.read_text()} for p in sorted((root / "src").glob("*.scuzz"))]
baseline = hashlib.sha256(json.dumps(records, ensure_ascii=False, separators=(',', ':')).encode()).hexdigest()

ops = {"v": 1, "kind": "inject", "events": [{"op": "tap", "id": "button:Start"}]}
script = root / "ops-deck.json"
path = root / "ops-deck-live.json"
script.write_text(json.dumps(ops))
path.unlink(missing_ok=True)
(root / "deck-debug.json").unlink(missing_ok=True)
env = dict(os.environ, SCUZZ_HOME=str(repo), SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_WIDTH="960", SCUZZ_UI_HEIGHT="560", SCUZZ_UI_SERVE="1", SCUZZ_LIVE_FRAMES="15000", SCUZZ_UI_SCRIPT=str(script), SCUZZ_UI_INJECT=str(path), SCUZZ_UI_DEBUG_DUMP=str(root / "deck-debug.json"))
with open(root / "deck-live.log", "w") as log:
    proc = subprocess.Popen([str(repo / "examples/editor/build/editor")], cwd=root, env=env, stdout=log, stderr=log)
    def await_state(predicate):
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            assert proc.poll() is None, (root / "deck-live.log").read_text()[-3000:]
            try:
                result = predicate()
            except (FileNotFoundError, json.JSONDecodeError):
                result = False
            if result:
                return result
            time.sleep(0.05)
        raise AssertionError("live lane choice deadline")
    def ready():
        ui = json.loads((root / "deck-debug.json").read_text())
        return any(v.get("name") == "deckArmed" and v.get("value") for v in ui["signals"]) and any(v.get("name") == "deckBusy" and v.get("value") == 0 for v in ui["signals"]) and "Choose left" in json.dumps(ui.get("taps", []))
    def inject(events):
        temp = root / "ops-deck.tmp"
        temp.write_text(json.dumps({"v": 1, "kind": "inject", "events": events}))
        temp.replace(path)
    try:
        await_state(lambda: (root / "build/ide/request.json").is_file() and "External proposals: publish a complete directory" in json.dumps(json.loads((root / "deck-debug.json").read_text())))
        request = json.loads((root / "build/ide/request.json").read_text())
        assert request["objective"] == "Review behavior"
        (stage / "proposal.json").write_text(json.dumps({"v": 1, "request": request["request"], "baseline": request["baseline"], "kind": "behavior", "generator": "manual", "files": [{"path": "src/Main.scuzz", "sha256": hashlib.sha256(prop.encode()).hexdigest()}]}))
        d.parent.mkdir(parents=True, exist_ok=True)
        stage.replace(d)
        inject([{"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
        await_state(ready)
        inject([{"op": "tap", "id": "button:Choose left"}])
        await_state(lambda: len(list((root / ".scuzz/ide/records").glob("*.json"))) == 1)
        inject([{"op": "quit"}])
        assert proc.wait(timeout=15) == 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
PYDECK
  python3 - <<'PYDECK'
import json
from pathlib import Path
root = Path("scratchpad/review")
records = list((root / ".scuzz/ide/records").glob("*.json"))
assert len(records) == 1, records
d = json.loads(records[0].read_text())
c = json.loads((root / ".scuzz/ide/cards" / d["card"] / "card.json").read_text())
assert d["proposal"] == "p1" and d["lane"] == 0, d
accepted = d["flip"] == 1
assert d["decision"] == ("accept" if accepted else "baseline"), d
expected = {f["path"]: f["content"] for f in c["proposed"] if accepted} if accepted else {f["path"]: f["content"] for f in c["baseline"]}
assert (root / "src/Main.scuzz").read_text() == expected["src/Main.scuzz"]
assert len(c["a"]) == 64 and len(c["b"]) == 64 and c["a"] != c["b"], c
assert c["status"] == "ready" and c["evidence"]["workloads"], c
for w in c["evidence"]["workloads"]:
    for side in ["a", "b"]:
        assert (root / ".scuzz/ide/cards" / c["id"] / w["timelines"][side]).is_file()
assert not (root / "build/ide/decisions.jsonl").exists()
PYDECK
  # Replay a retained UI witness on both compiled source sets.
  python3 - <<'PYREVIEWUI'
import difflib, json, os, shutil, subprocess, tomllib
from pathlib import Path
repo = Path.cwd()
cli = Path(os.environ["SCUZZ"])
root = repo / "scratchpad/review"
record = json.loads(next((root / ".scuzz/ide/records").glob("*.json")).read_text())
card_dir = root / ".scuzz/ide/cards" / record["card"]
card = json.loads((card_dir / "card.json").read_text())
assert card["evidence"]["witnesses"]
witness = card_dir / card["evidence"]["witnesses"][0]["path"]
script = tomllib.loads(witness.read_text())["fuzz"]
question = next(w for w in card["evidence"]["workloads"] if w["label"].startswith("witness ") and w["events"] == script.get("events", []))
target = repo / "scratchpad/review-ui-parity"
shutil.rmtree(target, ignore_errors=True)
shutil.copytree(repo / "examples/counter", target, ignore=shutil.ignore_patterns("build", ".scuzz"))
env = dict(os.environ, SCUZZ_HOME=str(repo))
for side, files in (("a", card["baseline"]), ("b", card["proposed"])):
    for item in card["baseline"]:
        (target / item["path"]).write_text(item["content"])
    for item in files:
        (target / item["path"]).write_text(item["content"])
    subprocess.run([str(cli), "fuzz", "--replay", str(witness), str(target)], env=env, check=True, timeout=180, stdout=subprocess.DEVNULL)
    timeline = target / ("compiled-" + side + ".txt")
    probe_env = dict(env, SCUZZ_TESTRT="1", SCUZZ_SERVE="1", SCUZZ_KIT="sealed", SCUZZ_SCHED_SEED=script.get("schedule_seed", "0"), SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_SCRIPT=str(target / "build/fuzz/drive.json"), SCUZZ_FUZZ_DUMP=str(target / "compiled-dump.json"), SCUZZ_TIMELINE_DUMP=str(timeline))
    probe_env["SCUZZ_SCHED_PICKS"] = ";".join(script.get("schedule_picks", []))
    probe_env["SCUZZ_FAULT_SEED"] = script.get("fault_seed", "")
    subprocess.run([str(target / "build/counter")], cwd=target, env=probe_env, check=True, timeout=20, stdout=subprocess.DEVNULL)
    expected = (card_dir / question["timelines"][side]).read_text()
    actual = timeline.read_text()
    assert actual == expected, "".join(difflib.unified_diff(expected.splitlines(True), actual.splitlines(True)))
print("UI review: retained witness has exact compiled parity on both sides")
PYREVIEWUI
  # A real write failure leaves a journal. Restart and Undo use that journal.
  python3 - <<'PYINTEGRITY'
import hashlib, json, os, shutil, subprocess, time
from pathlib import Path
repo = Path.cwd()
cli = Path(os.environ["SCUZZ"])
editor = repo / "examples/editor/build/editor"
root = repo / "scratchpad/integrity"
shutil.rmtree(root, ignore_errors=True)
shutil.copytree(repo / "examples/counter", root, ignore=shutil.ignore_patterns("build", ".scuzz"))
original = (root / "src/Main.scuzz").read_text()
proposed = original.replace('"Counter"', '"Counter proof"', 1)

def read_ui(where):
    deadline = time.monotonic() + 5
    while True:
        try:
            return json.loads((where / "debug.json").read_text())
        except json.JSONDecodeError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.005)

def publish(where, files):
    stage = where / "build/proposals.stage/p"
    shutil.rmtree(stage, ignore_errors=True)
    (stage / "src").mkdir(parents=True, exist_ok=True)
    session_dir = where / ".scuzz/ide"
    session_dir.mkdir(parents=True, exist_ok=True)
    (session_dir / "session.json").write_text(json.dumps({"v": 1, "objective": "Review behavior", "allowed": ["src/Main.scuzz", "src/Other.scuzz"], "mode": "external", "model": "inkling-2-mini", "requests": 0}))
    for path, content in files:
        (stage / path).write_text(content)

def bind_publication(where):
    request = json.loads((where / "build/ide/request.json").read_text())
    stage = where / "build/proposals.stage/p"
    dest = where / "build/proposals/p"
    source = stage if stage.exists() else dest
    files = [{"path": "src/" + p.name, "sha256": hashlib.sha256(p.read_bytes()).hexdigest()} for p in sorted((source / "src").glob("*.scuzz"))]
    body = json.dumps({"v": 1, "request": request["request"], "baseline": request["baseline"], "kind": "behavior", "generator": "manual", "files": files})
    if stage.exists():
        (stage / "proposal.json").write_text(body)
        shutil.rmtree(dest, ignore_errors=True)
        dest.parent.mkdir(parents=True, exist_ok=True)
        stage.replace(dest)
    else:
        tmp = dest / "proposal.json.tmp"
        tmp.write_text(body)
        tmp.replace(dest / "proposal.json")

def write_ops(where, events):
    path = where / "inject.json"
    temp = where / "inject.tmp"
    temp.write_text(json.dumps({"v": 1, "kind": "inject", "stamp": time.monotonic_ns(), "events": events}))
    temp.replace(path)
    return path

def batch(where, events):
    if len(events) > 1 and events[0] == {"op": "tap", "id": "button:Start"}:
        return started_batch(where, events)
    path = write_ops(where, events)
    env = dict(os.environ, SCUZZ_HOME=str(repo), SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_WIDTH="960", SCUZZ_UI_HEIGHT="560", SCUZZ_UI_SCRIPT=str(path), SCUZZ_UI_DEBUG_DUMP=str(where / "debug.json"))
    env.pop("SCUZZ_UI_SERVE", None)
    subprocess.run([str(editor)], cwd=where, env=env, check=True, timeout=180, stdout=subprocess.DEVNULL)

def started_batch(where, events):
    path = write_ops(where, events[:1])
    (where / "debug.json").unlink(missing_ok=True)
    env = dict(os.environ, SCUZZ_HOME=str(repo), SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_WIDTH="960", SCUZZ_UI_HEIGHT="560", SCUZZ_UI_SERVE="1", SCUZZ_LIVE_FRAMES="15000", SCUZZ_UI_SCRIPT=str(path), SCUZZ_UI_INJECT=str(path), SCUZZ_UI_DEBUG_DUMP=str(where / "debug.json"))
    log = open(where / "batch.log", "w")
    proc = subprocess.Popen([str(editor)], cwd=where, env=env, stdout=log, stderr=log)
    def await_ui(predicate):
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            assert proc.poll() is None, (where / "batch.log").read_text()[-3000:]
            try:
                ui = json.loads((where / "debug.json").read_text())
                if predicate(ui): return ui
            except (FileNotFoundError, json.JSONDecodeError):
                pass
            time.sleep(.05)
        raise AssertionError("started review deadline: " + str(where))
    try:
        ui = await_ui(lambda ui: "External proposals: publish a complete directory" in json.dumps(ui) or "unsafe resolved path" in json.dumps(ui))
        if "unsafe resolved path" not in json.dumps(ui):
            write_ops(where, events[1:])
            def preparation_done(ui):
                idle = any(v.get("name") == "deckBusy" and v.get("value") == 0 for v in ui["signals"])
                status = json.dumps(ui)
                ready = any(v.get("name") == "deckArmed" and v.get("value") for v in ui["signals"])
                excluded = any(json.loads(p.read_text()).get("decision") == "no-observed-difference" for p in (where / ".scuzz/ide/records").glob("*.json"))
                failed = "Retry preparation explicitly" in status or "unsafe resolved path" in status
                return idle and (ready or excluded or failed)
            await_ui(preparation_done)
        write_ops(where, [{"op": "quit"}])
        assert proc.wait(timeout=15) == 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
        log.close()

publish(root, [("src/Main.scuzz", proposed), ("src/Other.scuzz", "def other(): Int =\n  3\n\n")])
fault = root / "fault.c"
fault.write_text(r'''#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
int rename(const char *from, const char *to) {
  static int failed;
  const char *suffix = "/src/Other.scuzz";
  size_t n = strlen(to), m = strlen(suffix);
  if (!failed && (strcmp(to, "src/Other.scuzz") == 0 || (n >= m && strcmp(to + n - m, suffix) == 0))) {
    failed = 1;
    errno = EIO;
    return -1;
  }
  int (*next)(const char *, const char *) = dlsym(RTLD_NEXT, "rename");
  return next(from, to);
}
''')
# This host proof uses an owned process. The wall deadline is its frame budget.
# The headless pump sleeps 16 ms per live frame.
if os.uname().sysname == "Linux":
    library = root / "fault.so"
    subprocess.run(["clang", "-shared", "-fPIC", str(fault), "-ldl", "-o", str(library)], check=True)
    inject = write_ops(root, [{"op": "tap", "id": "button:Start"}])
    (root / "debug.json").unlink(missing_ok=True)
    live_frames = 15000
    frame_s = 0.016
    env = dict(os.environ, SCUZZ_HOME=str(repo), SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_WIDTH="960", SCUZZ_UI_HEIGHT="560", SCUZZ_UI_SERVE="1", SCUZZ_LIVE_FRAMES=str(live_frames), SCUZZ_UI_SCRIPT=str(inject), SCUZZ_UI_INJECT=str(inject), SCUZZ_UI_DEBUG_DUMP=str(root / "debug.json"), LD_PRELOAD=str(library))
    log = open(root / "live.log", "w")
    review_wall_start = time.monotonic()
    proc = subprocess.Popen([str(editor)], cwd=root, env=env, stdout=log, stderr=log)
    def await_state(predicate):
        deadline = review_wall_start + live_frames * frame_s
        while time.monotonic() < deadline:
            assert proc.poll() is None, (root / "live.log").read_text()[-3000:]
            try:
                result = predicate()
            except (json.JSONDecodeError, FileNotFoundError):
                result = None
            if result:
                return result
            time.sleep(0.05)
        shown = ""
        if (root / "debug.json").exists():
            try: shown = (root / "debug.json").read_text()[:500]
            except OSError: shown = ""
        raise AssertionError("live review deadline\n" + (root / "live.log").read_text()[-1500:] + shown)
    def ready_card():
        for path in (root / ".scuzz/ide/cards").glob("*/card.json"):
            c = json.loads(path.read_text())
            debug = root / "debug.json"
            if c["status"] == "ready" and debug.exists():
                ui = json.loads(debug.read_text())
                idle = any(v.get("name") == "deckBusy" and v.get("value") == 0 for v in ui.get("signals", []))
                armed = any(v.get("name") == "deckArmed" and v.get("value") == c["id"] for v in ui.get("signals", []))
                if idle and armed and "Choose left" in json.dumps(ui.get("taps", [])):
                    return c
    try:
        await_state(lambda: (root / "build/ide/request.json").is_file() and "External proposals: publish a complete directory" in json.dumps(read_ui(root)))
        write_ops(root, [{"op": "tap", "id": "choicechip:Code"}])
        await_state(lambda: read_ui(root).get("editors"))
        write_ops(root, [{"op": "caret", "offset": len(original)}, {"op": "key", "key": "x", "text": "x"}])
        await_state(lambda: any(v.get("name") == "buf" and v.get("value") == original + "x" for v in read_ui(root)["signals"]))
        bind_publication(root)
        write_ops(root, [{"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
        c = await_state(ready_card)
        ui = read_ui(root)
        values = {v["name"]: v["value"] for v in ui["signals"]}
        assert values["playOn"] == 0 and values["evidenceDetails"] == 0, values
        evidence = c["evidence"]
        questions = [w for w in evidence["workloads"] if w["class"] != "same"]
        selected = next(w for w in questions if w["label"] == values["questionWork"])
        assert len(selected["events"]) == min(len(w["events"]) for w in questions), selected
        assert c["question"]["workload"] == values["questionWork"] and c["question"]["step"] == values["step"]
        assert values["resultLeft"] and values["resultRight"]
        assert "review-host" in {f["path"] for f in c["inputs"]}
        for witness in evidence.get("witnesses", []):
            assert (root / ".scuzz/ide/cards" / c["id"] / witness["path"]).is_file()
        print("Counter first card readiness (fresh target; cached host):", round((time.monotonic() - review_wall_start) * 1000, 1), "ms wall; freeze to ready:", c["ready"] - c["started"], "ms; required:", evidence["review"]["required"], "; search:", evidence["search"]["ran"])
        successor_source = original.replace('"Counter"', '"Counter successor"', 1)
        successor_stage = root / "build/p-next.stage"
        successor_dir = root / "build/proposals/p-next"
        (successor_stage / "src").mkdir(parents=True)
        (successor_stage / "src/Main.scuzz").write_text(successor_source)
        request = json.loads((root / "build/ide/request.json").read_text())
        (successor_stage / "proposal.json").write_text(json.dumps({"v": 1, "request": request["request"], "baseline": request["baseline"], "kind": "behavior", "generator": "controlled-successor", "files": [{"path": "src/Main.scuzz", "sha256": hashlib.sha256(successor_source.encode()).hexdigest()}]}))
        successor_dir.parent.mkdir(parents=True, exist_ok=True)
        successor_stage.replace(successor_dir)
        await_state(lambda: "Ready cards: 2 / 2; reserved: 0" in json.dumps(read_ui(root)))
        assert next(v["value"] for v in read_ui(root)["signals"] if v.get("name") == "deckArmed") == c["id"]
        unread = root / "build/proposals/p-unread"
        unread.mkdir()
        (unread / "proposal.json").write_text("incomplete independent publication")
        time.sleep(.4)
        assert "Ready cards: 2 / 2; reserved: 0" in json.dumps(read_ui(root))
        assert not any(json.loads(path.read_text()).get("proposal") == "p-unread" for path in (root / ".scuzz/ide/cards").glob("*/card.json"))
        start = time.monotonic()
        write_ops(root, [{"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Randomize"}])
        await_state(lambda: next(v["value"] for v in read_ui(root)["signals"] if v.get("name") == "deckArmed") != c["id"])
        card_ms = (time.monotonic() - start) * 1000
        write_ops(root, [{"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Randomize"}])
        await_state(lambda: next(v["value"] for v in read_ui(root)["signals"] if v.get("name") == "deckArmed") == c["id"])
        print("Counter cached card navigation:", round(card_ms, 1), "ms; 250 ms target:", "met" if card_ms < 250 else "unmet")
        # Navigation uses the loaded evidence while its files are unavailable.
        other = max(questions, key=lambda w: len(w["events"]))
        assert other["label"] != selected["label"] and other["events"]
        cached = root / ".scuzz/ide/cards" / c["id"]
        held = cached.with_name(cached.name + "-held")
        build = root / "build"
        held_build = root / "build-held"
        cached.rename(held)
        build.rename(held_build)
        try:
            time.sleep(.55)
            assert next(v["value"] for v in read_ui(root)["signals"] if v.get("name") == "deckArmed") == c["id"]
            write_ops(root, [{"op": "tap", "id": "choicechip:More evidence"}])
            await_state(lambda: any(v.get("name") == "evidenceDetails" and v.get("value") == 1 for v in read_ui(root)["signals"]))
            start = time.monotonic()
            write_ops(root, [{"op": "tap", "id": "textbutton:" + other["label"]}])
            await_state(lambda: any(v.get("name") == "questionWork" and v.get("value") == other["label"] for v in read_ui(root)["signals"]))
            work_ms = (time.monotonic() - start) * 1000
            current = {v["name"]: v["value"] for v in read_ui(root)["signals"]}
            index = 0 if current["step"] != 0 else 1
            assert len(current["rail"]) > index
            start = time.monotonic()
            write_ops(root, [{"op": "tap", "id": "textbutton:" + current["rail"][index]}])
            await_state(lambda: any(v.get("name") == "step" and v.get("value") == index for v in read_ui(root)["signals"]))
            step_ms = (time.monotonic() - start) * 1000
            current = {v["name"]: v["value"] for v in read_ui(root)["signals"]}
            assert current["playOn"] == 0 and current["deckArmed"] == c["id"] and current["resultLeft"] and current["resultRight"]
            print("Counter cached navigation:", round(work_ms, 1), "ms workload;", round(step_ms, 1), "ms step; 250 ms target:", "met" if max(work_ms, step_ms) < 250 else "unmet")
        finally:
            held_build.rename(build)
            held.rename(cached)
        dirty = next(v["value"] for v in ui["signals"] if v.get("name") == "buf")
        assert dirty == original + "x", dirty
        lane = "Choose left" if c["flip"] == 1 else "Choose right"
        write_ops(root, [{"op": "tap", "id": "choicechip:Question"}, {"op": "tap", "id": "button:" + lane}])
        def refused_dirty():
            ui = read_ui(root)
            return any(v.get("name") == "deltaStatus" and "dirty buffer:" in json.dumps(v.get("value")) for v in ui.get("signals", []))
        await_state(refused_dirty)
        time.sleep(.7)
        assert refused_dirty()
        ui = read_ui(root)
        assert any(v.get("name") == "deckArmed" and not v.get("value") for v in ui["signals"])
        assert "Retry preparation explicitly" in json.dumps(ui)
        assert not any(v.get("label") in ("Choose left", "Choose right", "Can't decide") for v in ui.get("taps", []))
        assert (root / "src/Main.scuzz").read_text() == original
        assert not (root / "src/Other.scuzz").exists()
        assert not list((root / ".scuzz/ide/records").glob("*.json"))
        ui = read_ui(root)
        assert any(v.get("name") == "buf" and v.get("value") == dirty for v in ui["signals"])
        write_ops(root, [{"op": "quit"}])
        assert proc.wait(timeout=15) == 0
        assert successor_dir.is_dir() and unread.is_dir()
        previous_request = (root / "build/ide/request.json").read_text()
        previous_card = c
        previous_report = (root / "build/ide/report.json").read_bytes()
        write_ops(root, [{"op": "tap", "id": "button:Start"}])
        (root / "debug.json").unlink()
        review_wall_start = time.monotonic()
        proc = subprocess.Popen([str(editor)], cwd=root, env=env, stdout=log, stderr=log)
        await_state(lambda: "External proposals: publish a complete directory" in json.dumps(read_ui(root)))
        bind_publication(root)
        write_ops(root, [{"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
        c = await_state(ready_card)
        if c["id"] != previous_card["id"]:
            write_ops(root, [{"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Randomize"}])
            c = await_state(lambda: (candidate if (candidate := ready_card()) and candidate["id"] == previous_card["id"] else None))
        assert "Ready cards: 2 / 2; reserved: 0" in json.dumps(read_ui(root))
        assert successor_dir.is_dir() and unread.is_dir()
        successor_dir.rename(root / "retained-successor")
        unread.rename(root / "retained-independent")
        assert c == previous_card and (root / "build/ide/request.json").read_text() == previous_request
        assert (root / "build/ide/report.json").read_bytes() == previous_report
        print("Counter warm card readiness:", round((time.monotonic() - review_wall_start) * 1000, 1), "ms wall; saved card identity and evidence reused")
        lane = "Choose left" if c["flip"] == 1 else "Choose right"
        write_ops(root, [{"op": "tap", "id": "choicechip:Question"}, {"op": "tap", "id": "button:" + lane}])
        journal = root / ".scuzz/ide/journal.json"
        await_state(lambda: journal.exists() and journal.read_text() and (root / "src/Main.scuzz").read_text() == proposed)
        assert not (root / "src/Other.scuzz").exists()
        write_ops(root, [{"op": "quit"}])
        assert proc.wait(timeout=15) == 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
        log.close()
    batch(root, [])
    assert (root / "src/Main.scuzz").read_text() == proposed
    assert any(v.get("name") == "buf" and v.get("value") == proposed for v in read_ui(root)["signals"])
    assert (root / "src/Other.scuzz").read_text() == "def other(): Int =\n  3\n\n"
    assert journal.read_text() == ""
    records = list((root / ".scuzz/ide/records").glob("*.json"))
    assert len(records) == 1, records
    shutil.rmtree(root / "build")
    batch(root, [])
    assert len(list((root / ".scuzz/ide/records").glob("*.json"))) == 1
    batch(root, [{"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "outlined:Undo"}])
    assert (root / "src/Main.scuzz").read_text() == original
    assert any(v.get("name") == "buf" and v.get("value") == original for v in read_ui(root)["signals"])
    assert not (root / "src/Other.scuzz").exists()
    assert len(list((root / ".scuzz/ide/records").glob("*.json"))) == 2
    publish(root, [("src/Main.scuzz", proposed), ("src/Other.scuzz", "def other(): Int =\n  3\n\n")])
    env.pop("LD_PRELOAD", None)
    write_ops(root, [{"op": "tap", "id": "button:Start"}])
    (root / "debug.json").unlink(missing_ok=True)
    log = open(root / "live.log", "a")
    review_wall_start = time.monotonic()
    proc = subprocess.Popen([str(editor)], cwd=root, env=env, stdout=log, stderr=log)
    try:
        await_state(lambda: (root / "build/ide/request.json").is_file() and "External proposals: publish a complete directory" in json.dumps(read_ui(root)))
        bind_publication(root)
        write_ops(root, [{"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
        c = await_state(ready_card)
        lane = "Choose left" if c["flip"] == 1 else "Choose right"
        write_ops(root, [{"op": "tap", "id": "button:" + lane}, {"op": "tap", "id": "button:" + lane}])
        def accepted_clean():
            ui = read_ui(root)
            idle = any(v.get("name") == "deckBusy" and v.get("value") == 0 for v in ui["signals"])
            return idle and len(list((root / ".scuzz/ide/records").glob("*.json"))) == 3 and any(v.get("name") == "buf" and v.get("value") == proposed for v in ui["signals"])
        await_state(accepted_clean)
        write_ops(root, [{"op": "tap", "id": "choicechip:Verify"}, {"op": "tap", "id": "outlined:Check"}])
        await_state(lambda: any(v.get("name") == "checkedSource" and v.get("value") == proposed for v in read_ui(root)["signals"]))
        write_ops(root, [{"op": "tap", "id": "choicechip:Develop"}, {"op": "tap", "id": "choicechip:Code"}])
        def checked_acceptance():
            ui = read_ui(root)
            checked = any(v.get("name") == "checkedSource" and v.get("value") == proposed for v in ui["signals"])
            return checked and any(v.get("tokens", 0) > 0 for v in ui.get("editors", []))
        await_state(checked_acceptance)
        assert (root / "src/Main.scuzz").read_text() == proposed
        assert (root / "src/Other.scuzz").read_text() == "def other(): Int =\n  3\n\n"
        assert len(list((root / ".scuzz/ide/records").glob("*.json"))) == 3
        write_ops(root, [{"op": "quit"}])
        assert proc.wait(timeout=15) == 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
        log.close()
else:
    print("live filesystem fault injection: unverified on this host")

failure = repo / "scratchpad/review-failure"
shutil.rmtree(failure, ignore_errors=True)
shutil.copytree(repo / "examples/counter", failure, ignore=shutil.ignore_patterns("build", ".scuzz"))
(failure / "failure.scuzz_verify").write_text('def sharedFailure(t: Timeline): Verdict =\n  Verdict.fail(0, "shared failure")\n\n')
publish(failure, [("src/Main.scuzz", proposed)])
batch(failure, [{"op": "tap", "id": "button:Start"}])
bind_publication(failure)
batch(failure, [{"op": "tap", "id": "button:Start"}, {"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
report = json.loads((failure / "build/ide/report.json").read_text())
assert not report["review"]["complete"] and any(w["why_b"] for w in report["workloads"]), report
assert (failure / "src/Main.scuzz").read_text() == original
assert not list((failure / ".scuzz/ide/records").glob("*.json"))
assert all(json.loads(p.read_text())["status"] != "ready" for p in (failure / ".scuzz/ide/cards").glob("*/card.json"))

source_only = repo / "scratchpad/review-source-only"
shutil.rmtree(source_only, ignore_errors=True)
shutil.copytree(repo / "examples/counter", source_only, ignore=shutil.ignore_patterns("build", ".scuzz"))
publish(source_only, [("src/Main.scuzz", original.replace("noteDrive(n:", "noteDrive(steps:").replace("steps: Int where n >= 0", "steps: Int where steps >= 0"))])
batch(source_only, [{"op": "tap", "id": "button:Start"}])
bind_publication(source_only)
batch(source_only, [{"op": "tap", "id": "button:Start"}, {"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
assert (source_only / "src/Main.scuzz").read_text() == original
records = [json.loads(p.read_text()) for p in (source_only / ".scuzz/ide/records").glob("*.json")]
assert len(records) == 1 and records[0]["decision"] == "no-observed-difference" and records[0]["kind"] == "automatic", records
assert not records[0]["writes"] and records[0]["evidence"]["review"]["complete"]
assert records[0]["evidence"]["search"]["ran"] == 32
assert (source_only / "build/proposals/p/proposal.json").is_file()
excluded = [json.loads(p.read_text()) for p in (source_only / ".scuzz/ide/cards").glob("*/card.json")]
assert len(excluded) == 1 and excluded[0]["status"] == "excluded", excluded
assert excluded[0]["proposal"] == "p" and records[0]["card"] == excluded[0]["id"]
assert not (source_only / ".scuzz/ide/last.json").exists()
ui = read_ui(source_only)
assert not any(v.get("name") == "deckArmed" and v.get("value") for v in ui["signals"])

repair = repo / "scratchpad/review-repair"
shutil.rmtree(repair, ignore_errors=True)
shutil.copytree(repo / "examples/counter", repair, ignore=shutil.ignore_patterns("build", ".scuzz"))
(repair / "src/Main.scuzz").write_text(original.replace("Signal.get(count) + 1", 'Signal.get(count) + "x"'))
assert (repair / "src/Main.scuzz").read_text() != original
publish(repair, [("src/Main.scuzz", proposed)])
batch(repair, [{"op": "tap", "id": "button:Start"}])
bind_publication(repair)
batch(repair, [{"op": "tap", "id": "button:Start"}, {"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
cards = [json.loads(p.read_text()) for p in (repair / ".scuzz/ide/cards").glob("*/card.json")]
assert len(cards) == 1 and cards[0]["status"] == "ready", cards
assert all(w["why_a"] == "check failed" and w["why_b"] is None for w in cards[0]["evidence"]["workloads"])

for side in ("publication", "target"):
    unsafe = repo / ("scratchpad/review-unsafe-" + side)
    shutil.rmtree(unsafe, ignore_errors=True)
    shutil.copytree(repo / "examples/counter", unsafe, ignore=shutil.ignore_patterns("build", ".scuzz"))
    publish(unsafe, [("src/Main.scuzz", proposed)])
    batch(unsafe, [{"op": "tap", "id": "button:Start"}])
    bind_publication(unsafe)
    linked = unsafe / ("build/proposals/p/src/Main.scuzz" if side == "publication" else "src/Main.scuzz")
    outside = unsafe / "outside.scuzz"
    outside.write_text(linked.read_text())
    linked.unlink()
    linked.symlink_to(outside)
    batch(unsafe, [{"op": "tap", "id": "button:Start"}, {"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"}, {"op": "tap", "id": "outlined:Proposals"}])
    assert outside.read_text() == (proposed if side == "publication" else original)
    assert not list((unsafe / ".scuzz/ide/cards").glob("*/card.json"))
    assert not list((unsafe / ".scuzz/ide/records").glob("*.json"))

paused_root = repo / "scratchpad/paused-settings"
shutil.rmtree(paused_root, ignore_errors=True)
shutil.copytree(repo / "examples/counter", paused_root, ignore=shutil.ignore_patterns("build", ".scuzz"))
paused_storage = paused_root / ".scuzz/ide"
paused_storage.mkdir(parents=True)
paused_metadata = paused_storage / "session.json"
paused_metadata.write_text(json.dumps({"v": 1, "baseline_epoch": "restored-paused-source", "objective": "Review paused settings", "allowed": ["src/Main.scuzz"], "mode": "external", "model": "inkling-2-mini", "requests": 0}))
paused_source = (paused_root / "src/Main.scuzz").read_text()
paused_inject = write_ops(paused_root, [{"op": "tap", "id": "choicechip:Session"}])
paused_env = dict(os.environ, SCUZZ_HOME=str(repo), SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_WIDTH="960", SCUZZ_UI_HEIGHT="560", SCUZZ_UI_SERVE="1", SCUZZ_LIVE_FRAMES="15000", SCUZZ_UI_SCRIPT=str(paused_inject), SCUZZ_UI_INJECT=str(paused_inject), SCUZZ_UI_DEBUG_DUMP=str(paused_root / "debug.json"))
paused_log = open(paused_root / "live.log", "w")
paused_proc = subprocess.Popen([str(editor)], cwd=paused_root, env=paused_env, stdout=paused_log, stderr=paused_log)
def paused_wait(predicate):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        assert paused_proc.poll() is None, (paused_root / "live.log").read_text()[-1000:]
        try:
            result = predicate()
            if result: return result
        except (FileNotFoundError, json.JSONDecodeError):
            pass
        time.sleep(.025)
    raise AssertionError("paused settings deadline")
def paused_saved():
    return json.loads(paused_metadata.read_text())
def paused_ready_ui():
    value = read_ui(paused_root)
    return value if any(f.get("label") == "One short objective" for f in value.get("fields", [])) else None
try:
    ui = paused_wait(paused_ready_ui)
    initial = paused_saved()
    expected = {"objective": initial["objective"], "allowed": initial["allowed"], "mode": 0, "model": initial["model"]}
    assert any(v.get("type") == "str" and v.get("value") == json.dumps(expected, separators=(',', ':')) for v in ui["signals"])
    index = next(f["i"] for f in ui["fields"] if f.get("label") == "One short objective")
    write_ops(paused_root, [{"op": "text", "i": index, "value": "Another paused objective"}])
    changed = paused_wait(lambda: (value if (value := paused_saved())["objective"] == "Another paused objective" and value["baseline_epoch"] != initial["baseline_epoch"] else None))
    time.sleep(.7)
    assert paused_saved()["baseline_epoch"] == changed["baseline_epoch"]
    write_ops(paused_root, [{"op": "text", "i": index, "value": initial["objective"]}])
    restored = paused_wait(lambda: (value if (value := paused_saved())["objective"] == initial["objective"] and value["baseline_epoch"] != changed["baseline_epoch"] else None))
    assert restored["baseline_epoch"] != initial["baseline_epoch"]
    assert restored["requests"] == 0 and not (paused_root / "build/ide/request.json").exists()
    assert (paused_root / "src/Main.scuzz").read_text() == paused_source
    write_ops(paused_root, [{"op": "quit"}])
    assert paused_proc.wait(timeout=15) == 0
    print("Headless session restores its settings. Paused objective changes advance the baseline once. No request or source write starts.")
finally:
    if paused_proc.poll() is None:
        paused_proc.terminate()
        paused_proc.wait(timeout=15)
    paused_log.close()

PYINTEGRITY
  # Live generation: mutation sites of the working tree become proposals.
  python3 - <<'PY'
import json
ops = {"v": 1, "kind": "inject", "events": [
    {"op": "tap", "id": "choicechip:Review"}, {"op": "tap", "id": "choicechip:More evidence"},
    {"op": "tap", "id": "outlined:Generate mutations"},
    {"op": "pump", "k": 50},
]}
ops["events"].insert(0, {"op": "tap", "id": "button:Start"})
open("scratchpad/review/ops-gen.json", "w").write(json.dumps(ops))
PY
  (cd scratchpad/review && SCUZZ_HOME="$ROOT" "$SCUZZ" run --target headless --exec ops-gen.json "$ROOT/examples/editor")
  python3 - <<'PY'
import os
props = [p for p in os.listdir("scratchpad/review/build/proposals") if p.startswith("m")]
assert props, os.listdir("scratchpad/review/build/proposals")
first = sorted(props)[0]
src = os.path.join("scratchpad/review/build/proposals", first, "src", "Main.scuzz")
assert os.path.isfile(src), src
disk = open("scratchpad/review/src/Main.scuzz").read()
assert open(src).read() != disk
PY
}

slice_ui_test() {
  need_scuzz
  "$SCUZZ" fuzz --iterations 0 examples/counter
  python3 - <<'PY'
import json
with open("examples/counter/build/fuzz/summary.json") as f:
    d = json.load(f)
br = d["breadth"]
assert "signals" in br["varied"], br
assert "count" in br["claimed"]["signalInt"], br
assert "signals" not in br["unclaimed"], br
PY
  "$SCUZZ" fuzz --iterations 0 examples/studio
  mkdir -p scratchpad/editor
  (cd scratchpad/editor && SCUZZ_HOME="$ROOT" "$SCUZZ" fuzz --iterations 0 "$ROOT/examples/editor")
  prove_evaluator_replay editor
}

slice_gpu() {
  need_scuzz
  need_cmd xvfb-run "sudo apt-get install -y xvfb"
  xvfb-run -a env LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=0 SCUZZ_SKIA=gpu make -C crates/ffi-skia test -j"$JOBS" CC=clang
  xvfb-run -a env LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=0 SCUZZ_SKIA=gpu "$SCUZZ" fuzz --iterations 0 examples/counter
  make -C crates/ffi-skia lib -j"$JOBS" CC=clang
}

slice_differential() {
  need_scuzz
  need_cmd xvfb-run "sudo apt-get install -y xvfb"
  need_cmd python3 "sudo apt-get install -y python3"
  python3 scripts/test_png_max_delta.py
  xvfb-run -a env LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=0 python3 scripts/test_native_text.py
  xvfb-run -a env LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=0 "$SCUZZ" fuzz --differential --iterations 0 examples/counter
  make -C crates/ffi-skia lib -j"$JOBS" CC=clang
}

slice_fuzz() {
  need_scuzz
  need_cmd python3 "sudo apt-get install -y python3"
  maybe_wipe
  ./scripts/ci-fuzz.sh
}

slice_delta() {
  need_scuzz
  need_cmd git "sudo apt-get install -y git"
  need_cmd python3 "sudo apt-get install -y python3"
  ./scripts/ci-delta.sh
}

slice_new_ui() {
  need_scuzz
  need_cmd python3 "sudo apt-get install -y python3"
  rm -rf /tmp/scuzz-v0app
  "$SCUZZ" new --ui --path /tmp scuzz-v0app
  "$SCUZZ" fmt --check /tmp/scuzz-v0app
  "$SCUZZ" check /tmp/scuzz-v0app
  grep -q 'tap button:+1' /tmp/scuzz-v0app/corpus/plus.toml
  "$SCUZZ" fuzz --iterations 4 /tmp/scuzz-v0app
  python3 - <<'PY'
import json
with open("/tmp/scuzz-v0app/build/fuzz/summary.json") as f:
    d = json.load(f)
assert d["fuzz"]["ok"] is True
assert d["fuzz"]["iterations"] == 4
assert d["fuzz"]["search"] > 0
assert "button:+1" in d["triggers"]["declared"], d["triggers"]
assert "button:+1" in d["triggers"]["reached"], d["triggers"]
assert "button:+1" not in d["triggers"]["never"], d["triggers"]
PY
  "$SCUZZ" run --target headless --exec "" /tmp/scuzz-v0app
  test -f /tmp/scuzz-v0app/build/snapshot.png
  rm -rf /tmp/scuzz-v0rot
  "$SCUZZ" new --ui --path /tmp scuzz-v0rot
  cat > /tmp/scuzz-v0rot/src/Main.scuzz <<'SCUZZ_ROT'
@main def main: IO[Unit] =
  for {
    angle = Signal.make(0)
    visible = Signal.make(1)
    name = Signal.make("Kept")
    _ <- Ui.run(_ => View.column([View.button("Turn", _ => Signal.set(angle, 90)), View.checkbox(visible, "Show"), View.visibility(visible, View.rotate(90, View.rotate(-90, View.animatedRotation(angle, 4, View.semantics("Spin", View.textField(name, "Label"))))))]))
  } yield ()
SCUZZ_ROT
  cat > /tmp/scuzz-v0rot/scuzz-v0rot.scuzz_verify <<'SCUZZ_ROT_VERIFY'
def startsReady(t: Timeline): Verdict =
  Verdict.every(t, i => i != 0 || Timeline.signalInt(t, i, "angle") == 0 && Timeline.signalInt(t, i, "visible") == 1 && Timeline.signalStrHas(t, i, "name", "Kept"))

def turnSetsAngle(t: Timeline): Verdict =
  Verdict.onHit(t, "button:Turn", pair => pair match {
  case (before, after) => Timeline.signalInt(t, after, "angle") == 90
})

def visibleRotationTarget(t: Timeline): Verdict =
  Verdict.every(t, i => Timeline.signalInt(t, i, "visible") == 0 || Timeline.a11yHas(t, i, s"target:rotation:Spin=${Timeline.signalInt(t, i, "angle")}") && Timeline.a11yHas(t, i, "textfield:Label"))
SCUZZ_ROT_VERIFY
  cat > /tmp/scuzz-v0rot/corpus/plus.toml <<'SCUZZ_ROT_CORPUS'
[fuzz]
events = ["tap button:Turn", "pump 2", "tap checkbox:Show", "tap checkbox:Show"]
SCUZZ_ROT_CORPUS
  "$SCUZZ" fmt /tmp/scuzz-v0rot
  "$SCUZZ" check /tmp/scuzz-v0rot
  "$SCUZZ" fuzz --iterations 2 /tmp/scuzz-v0rot
  "$SCUZZ" run --target headless --exec "" /tmp/scuzz-v0rot
  test -f /tmp/scuzz-v0rot/build/snapshot.png
}

slice_desktop() {
  need_cmd xvfb-run "sudo apt-get install -y xvfb libx11-dev"
  need_cmd timeout "sudo apt-get install -y coreutils"
  xvfb-run -a make -C crates/embedder-desktop test
  test -x examples/studio/build/studio || slice_ui
  timeout 30s xvfb-run -a env SCUZZ_UI_RUNTIME=desktop SCUZZ_LIVE_FRAMES=2 \
    SCUZZ_UI_WIDTH=400 SCUZZ_UI_HEIGHT=560 \
    ./examples/studio/build/studio 2>&1 | tee /tmp/win.out
  grep -q "desktop embedder" /tmp/win.out
  grep -q "X11 window" /tmp/win.out
}

slice_ios() {
  need_scuzz
  need_cmd xcrun "Install Xcode and an iOS simulator runtime"
  need_cmd python3 "Install the Xcode command-line tools"
  "$SCUZZ" fuzz --iterations 0 examples/network-ui
  "$SCUZZ" fuzz --iterations 0 examples/ide-mobile
  python3 crates/runtime/tests/test_net_apple.py --ios
  "$SCUZZ" fuzz --iterations 0 examples/counter
  python3 crates/embedder-mobile/shells/ios/test_loop.py "$SCUZZ"
}

slice_mobile() {
  need_scuzz
  test -x examples/counter/build/counter || slice_ui
  env SCUZZ_UI_RUNTIME=mobile SCUZZ_MOBILE_SHELL=1 SCUZZ_UI_WIDTH=200 SCUZZ_UI_HEIGHT=120 \
    ./examples/counter/build/counter 2>&1 | tee /tmp/mobile.out
  grep -q "UiRuntime.Mobile" /tmp/mobile.out
  grep -q "scuzz mobile: present" /tmp/mobile.out
  env SCUZZ_IDE_MOBILE_DIR=/tmp/scuzz-mobile-shell-state \
    "$SCUZZ" run --target headless --out-dir /tmp/scuzz-ide-mobile-shell --exec "" examples/ide-mobile
  env SCUZZ_UI_RUNTIME=mobile SCUZZ_MOBILE_SHELL=1 SCUZZ_UI_WIDTH=390 SCUZZ_UI_HEIGHT=844 \
    SCUZZ_IDE_MOBILE_DIR=/tmp/scuzz-mobile-shell-state \
    /tmp/scuzz-ide-mobile-shell/ide-mobile 2>&1 | tee /tmp/ide-mobile.out
  grep -q "UiRuntime.Mobile" /tmp/ide-mobile.out
  grep -q "scuzz mobile: present" /tmp/ide-mobile.out
  if "$SCUZZ" package --target android examples/ide-mobile > /tmp/android-ide-mobile.out 2>&1; then
    test -f examples/ide-mobile/build/package/android/lib/arm64-v8a/libscuzz.so
    test -f examples/ide-mobile/build/package/android/ide-mobile.apk
  else
    grep -Eq "ANDROID_NDK_HOME|ANDROID_HOME" /tmp/android-ide-mobile.out
  fi
  host_target="linux"
  [ "$(uname -s)" = Darwin ] && host_target="macos"
  "$SCUZZ" package --target "$host_target" examples/counter
  if [ "$(uname -s)" = Darwin ]; then
    test -x examples/counter/build/package/host/counter.app/Contents/MacOS/counter
  else
    test -x examples/counter/build/package/host/run.sh
  fi
  if "$SCUZZ" package --target android examples/counter > /tmp/android-pkg.out 2>&1; then
    test -f examples/counter/build/package/android/lib/arm64-v8a/libscuzz.so
    test -f examples/counter/build/package/android/counter.apk
  else
    grep -Eq "ANDROID_NDK_HOME|ANDROID_HOME" /tmp/android-pkg.out
  fi
  if "$SCUZZ" package --target ios examples/counter > /tmp/ios-pkg.out 2>&1; then
    if [ "$(uname -s)" != Darwin ]; then
      echo "ios package succeeded without Xcode" >&2
      cat /tmp/ios-pkg.out >&2
      exit 1
    fi
  else
    grep -q "xcode-select --install" /tmp/ios-pkg.out
  fi
  if [ "$(uname -s)" = Darwin ]; then
    env SCUZZ_UI_RUNTIME=desktop SCUZZ_LIVE_FRAMES=2 SCUZZ_UI_WIDTH=200 SCUZZ_UI_HEIGHT=120 \
      ./examples/counter/build/package/host/counter.app/Contents/MacOS/counter 2>&1 | tee /tmp/pkg-host.out
    grep -q "desktop embedder" /tmp/pkg-host.out
  else
    env SCUZZ_UI_WIDTH=200 SCUZZ_UI_HEIGHT=120 \
      ./examples/counter/build/package/host/run.sh 2>&1 | tee /tmp/pkg-host.out
    grep -q "scuzz mobile: present" /tmp/pkg-host.out
  fi
  python3 - "$ROOT" <<'PY'
import os, pathlib, signal, subprocess, sys, tempfile, time

root = pathlib.Path(sys.argv[1])
script = root / "crates/embedder-mobile/shells/ios/run_sim.sh"
with tempfile.TemporaryDirectory(prefix="scuzz-ios-console-") as tmp:
    base = pathlib.Path(tmp)
    bin_dir = base / "bin"
    bin_dir.mkdir()
    pkg = base / "out/package/ios/simapp.app"
    pkg.mkdir(parents=True)
    (base / "out/package/ios/package.toml").write_text('name = "simapp"\n')
    (pkg / "Info.plist").write_text("dev.scuzz.simapp\n")
    sim_bin = base / "sim-dev/data/simapp.app/simapp"
    sim_bin.parent.mkdir(parents=True)
    sim_bin.write_text(
        "#!/usr/bin/env bash\n"
        "trap '' TERM\n"
        f"printf '%s\\n' \"$$\" > \"{base / 'app.pid'}\"\n"
        "while :; do sleep 1; done\n"
    )
    sim_bin.chmod(0o755)
    plist = bin_dir / "PlistBuddy"
    plist.write_text("#!/usr/bin/env bash\ncat \"$3\"\n")
    plist.chmod(0o755)
    xcrun = bin_dir / "xcrun"
    xcrun.write_text(
        "#!/usr/bin/env bash\n"
        "case \"$2\" in\n"
        "  install) exit 0 ;;\n"
        f"  launch) \"{sim_bin}\" & wait $! ;;\n"
        "  terminate) sleep 30 ;;\n"
        "esac\n"
    )
    xcrun.chmod(0o755)
    env = dict(os.environ, PATH=f"{bin_dir}:{os.environ['PATH']}", PLISTBUDDY=str(plist))
    proc = subprocess.Popen(
        ["bash", str(script), "sim-dev", str(base / "out"), "watch"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        env=env,
    )
    deadline = time.monotonic() + 10
    while not (base / "app.pid").exists():
        assert time.monotonic() < deadline, "simapp never started"
        time.sleep(0.05)
    app_pid = int((base / "app.pid").read_text().strip())
    t0 = time.monotonic()
    proc.stdin.write("quit\n")
    proc.stdin.flush()
    time.sleep(0.4)
    proc.send_signal(signal.SIGTERM)
    rc = proc.wait(timeout=15)
    elapsed = time.monotonic() - t0
    assert rc == 0, f"expected 0, got {rc}"
    assert elapsed < 12.0, f"stop_app stalled: {elapsed:.2f}s"
    try:
        os.kill(app_pid, 0)
        raise AssertionError(f"simulator app pid {app_pid} survived stop_app")
    except ProcessLookupError:
        pass
PY
}

slice_macos_app() {
  need_scuzz
  need_cmd python3 "Install the Xcode command-line tools"
  make -C crates/embedder-desktop test CC=clang
  python3 crates/embedder-desktop/tests/test_package.py "$SCUZZ"
  python3 crates/runtime/tests/test_net_apple.py
}

slice_macos_hello() {
  need_scuzz
  maybe_wipe
  "$SCUZZ" build --full examples/hello
  "$SCUZZ" fuzz --iterations 0 examples/hello
  "$SCUZZ" fuzz --iterations 0 examples/counter
  "$SCUZZ" check examples/kernel
  if "$SCUZZ" check examples/bad-intent; then
    echo "empty verify should fail check" && exit 1
  fi
}

slice_macos_smoke() {
  slice_runtime
  slice_macos_hello
  if [ "$(uname -s)" = Darwin ]; then slice_macos_app; fi
}

prove_evaluator_replay() {
  python3 - "$ROOT" "$SCUZZ" "$1" <<'PY_PARITY'
import json, os, pathlib, resource, shutil, subprocess, sys, time

repo, cli = map(pathlib.Path, sys.argv[1:3])
name = sys.argv[3]
package = repo / 'examples' / name
build = package / 'build'
source = build / 'fuzz/ev'
ui = name in ('editor', 'layout', 'list', 'controls', 'split', 'choices', 'disclosure', 'inline', 'tooltips', 'shaping', 'themes', 'text', 'measured', 'select', 'motion')
cases = {
    'motion': [('rotation-baseline', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-pending', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-retarget', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 3},
        {'op': 'tap', 'id': 'button:Turn counter'},
        {'op': 'pump', 'k': 1},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-flip', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Flip rotation'},
        {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-full', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Full turn'},
        {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-reset', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept rotation input'},
        {'op': 'tap', 'id': 'button:Rotation add'},
        {'op': 'tap', 'id': 'button:Reset rotation'},
        {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-hidden', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 2},
        {'op': 'tap', 'id': 'checkbox:Show rotation content'},
        {'op': 'tap', 'id': 'button:Turn counter'},
        {'op': 'pump', 'k': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation content'},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-reduced', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 2},
        {'op': 'reduceMotion', 'value': True},
        {'op': 'pump', 'k': 1}]),
        ('rotation-retained', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept rotation input'},
        {'op': 'tap', 'id': 'button:Rotation add'},
        {'op': 'tap', 'id': 'button:Turn counter'},
        {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-device', [
        {'op': 'resize', 'width': 360, 'height': 2000, 'scale': 2},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('rotation-paused-target', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
        {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'},
        {'op': 'tap', 'id': 'button:Turn counter'},
        {'op': 'pump', 'k': 3}]),
        ('scale-baseline', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show scale sample'},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('scale-pending',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 2},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-retarget',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 3},
   {'op': 'tap', 'id': 'button:Shrink scale'},
   {'op': 'pump', 'k': 1},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-collapse',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 8},
   {'op': 'text', 'i': 1, 'value': 'Kept scale input'},
   {'op': 'tap', 'id': 'button:Scale add'},
   {'op': 'tap', 'id': 'button:Collapse scale'},
   {'op': 'pump', 'k': 8},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-reset',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 8},
   {'op': 'text', 'i': 1, 'value': 'Kept scale input'},
   {'op': 'tap', 'id': 'button:Scale add'},
   {'op': 'tap', 'id': 'button:Reset scale'},
   {'op': 'pump', 'k': 8},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-hidden',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 2},
   {'op': 'tap', 'id': 'checkbox:Show scale content'},
   {'op': 'tap', 'id': 'button:Shrink scale'},
   {'op': 'pump', 'k': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale content'},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-reduced',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 2},
   {'op': 'reduceMotion', 'value': True},
   {'op': 'pump', 'k': 1}]),
 ('scale-retained',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 8},
   {'op': 'text', 'i': 1, 'value': 'Kept scale input'},
   {'op': 'tap', 'id': 'button:Scale add'},
   {'op': 'tap', 'id': 'button:Shrink scale'},
   {'op': 'pump', 'k': 2},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-device',
  [{'op': 'resize', 'width': 360, 'height': 2000, 'scale': 2},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 2},
   {'op': 'lifecycle', 'phase': 'pause'}]),
 ('scale-paused-target',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Grow scale'},
   {'op': 'pump', 'k': 2},
   {'op': 'lifecycle', 'phase': 'pause'},
   {'op': 'tap', 'id': 'button:Shrink scale'},
   {'op': 'pump', 'k': 3}]),
 ('scale-small',
  [{'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
   {'op': 'tap', 'id': 'checkbox:Show scale sample'},
   {'op': 'tap', 'id': 'button:Small scale'},
   {'op': 'pump', 'k': 8},
   {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-pending', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-retarget', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 3},
        {'op': 'tap', 'id': 'button:Near position'}, {'op': 'pump', 'k': 1},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-axes', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Right position'}, {'op': 'pump', 'k': 8},
        {'op': 'tap', 'id': 'button:Down position'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-origin', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept position input'},
        {'op': 'tap', 'id': 'button:Position add'},
        {'op': 'tap', 'id': 'button:Home position'}, {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-hidden', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 2},
        {'op': 'tap', 'id': 'checkbox:Show position content'},
        {'op': 'tap', 'id': 'button:Near position'}, {'op': 'pump', 'k': 1},
        {'op': 'tap', 'id': 'checkbox:Show position content'},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-reduced', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 2},
        {'op': 'reduceMotion', 'value': True}, {'op': 'pump', 'k': 1}]),
        ('position-retained', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept position input'},
        {'op': 'tap', 'id': 'button:Position add'},
        {'op': 'tap', 'id': 'button:Near position'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-scale', [
        {'op': 'resize', 'width': 360, 'height': 2000, 'scale': 2},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('position-paused-target', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Far position'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'},
        {'op': 'tap', 'id': 'button:Near position'}, {'op': 'pump', 'k': 3}]),
        ('position-clipped', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'button:Outside position'}, {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-pending', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-retarget', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 3},
        {'op': 'tap', 'id': 'button:Detail content'}, {'op': 'pump', 'k': 1},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-collapse', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept content input'},
        {'op': 'tap', 'id': 'button:Content add'},
        {'op': 'tap', 'id': 'button:Empty content'}, {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-hidden', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 2},
        {'op': 'tap', 'id': 'checkbox:Show measured content'},
        {'op': 'tap', 'id': 'button:Detail content'}, {'op': 'pump', 'k': 1},
        {'op': 'tap', 'id': 'checkbox:Show measured content'},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-reduced', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 2},
        {'op': 'reduceMotion', 'value': True}, {'op': 'pump', 'k': 1}]),
        ('content-retained', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept content input'},
        {'op': 'tap', 'id': 'button:Content add'},
        {'op': 'tap', 'id': 'button:Shrink content'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-scale', [
        {'op': 'resize', 'width': 360, 'height': 2000, 'scale': 2},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('content-paused-target', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'},
        {'op': 'tap', 'id': 'button:Detail content'}, {'op': 'pump', 'k': 3}]),
        ('content-resize', [
        {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'button:Grow content'}, {'op': 'pump', 'k': 8},
        {'op': 'resize', 'width': 300, 'height': 2000, 'scale': 1},
        {'op': 'pump', 'k': 2}, {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-pending', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-retarget', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 3},
        {'op': 'tap', 'id': 'button:Narrow size'}, {'op': 'pump', 'k': 1},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-axes', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Wide size'}, {'op': 'pump', 'k': 8},
        {'op': 'tap', 'id': 'button:Tall size'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-collapse', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept size input'},
        {'op': 'tap', 'id': 'button:Size add'},
        {'op': 'tap', 'id': 'button:Collapse size'}, {'op': 'pump', 'k': 8},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-hidden', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 2},
        {'op': 'tap', 'id': 'checkbox:Show size content'},
        {'op': 'tap', 'id': 'button:Narrow size'}, {'op': 'pump', 'k': 1},
        {'op': 'tap', 'id': 'checkbox:Show size content'},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-reduced', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 2},
        {'op': 'reduceMotion', 'value': True}, {'op': 'pump', 'k': 1}]),
        ('size-retained', [
        {'op': 'resize', 'width': 640, 'height': 1400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 8},
        {'op': 'text', 'i': 1, 'value': 'Kept size input'},
        {'op': 'tap', 'id': 'button:Size add'},
        {'op': 'tap', 'id': 'button:Shrink size'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('size-scale', [
        {'op': 'resize', 'width': 360, 'height': 1400, 'scale': 2},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'button:Grow size'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('pending', [
        {'op': 'tap', 'id': 'button:Fade out'}, {'op': 'pump', 'k': 2},
        {'op': 'lifecycle', 'phase': 'pause'}]),
        ('retarget', [
            {'op': 'tap', 'id': 'button:Fade out'}, {'op': 'pump', 'k': 3},
            {'op': 'tap', 'id': 'button:Fade in'}, {'op': 'pump', 'k': 2},
            {'op': 'lifecycle', 'phase': 'pause'}]),
        ('input-batch', [
            {'op': 'tap', 'id': 'button:Fade out'}, {'op': 'tap', 'id': 'button:Half'},
            {'op': 'pump', 'k': 2}, {'op': 'lifecycle', 'phase': 'pause'}]),
        ('reduced', [
            {'op': 'tap', 'id': 'button:Fade out'}, {'op': 'pump', 'k': 2},
            {'op': 'reduceMotion', 'value': True}, {'op': 'pump', 'k': 1}]),
        ('retained', [
            {'op': 'tap', 'id': 'button:Fade out'}, {'op': 'pump', 'k': 8},
            {'op': 'text', 'i': 0, 'value': 'Kept'}, {'op': 'tap', 'id': 'button:Add'},
            {'op': 'pump', 'k': 5}]),
        ('hide', [
            {'op': 'tap', 'id': 'button:Fade out'}, {'op': 'pump', 'k': 2},
            {'op': 'tap', 'id': 'checkbox:Show content'}, {'op': 'pump', 'k': 1},
            {'op': 'tap', 'id': 'button:Fade in'}, {'op': 'pump', 'k': 1},
            {'op': 'tap', 'id': 'checkbox:Show content'}, {'op': 'pump', 'k': 1}])],
    'select': [('options', [
        {'op': 'tap', 'id': 'button:Set Beta'},
        {'op': 'tap', 'id': 'button:Replace options'},
        {'op': 'tap', 'id': 'combobox:Language'}, {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'Enter'}]),
        ('empty', [
        {'op': 'tap', 'id': 'button:Set Beta'},
        {'op': 'tap', 'id': 'button:Clear options'}]),
        ('restore', [
        {'op': 'tap', 'id': 'button:Set Beta'},
        {'op': 'tap', 'id': 'button:Clear options'},
        {'op': 'tap', 'id': 'button:Restore options'},
        {'op': 'tap', 'id': 'combobox:Language'}, {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'Enter'}]),
        ('pending', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'End'},
        {'op': 'resize', 'width': 300, 'height': 400, 'scale': 2}]),
        ('cancel', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'Escape'}]),
        ('keys', [
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'End'},
            {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'End'}, {'op': 'key', 'key': 'PageUp'},
            {'op': 'key', 'key': 'Enter'}]),
        ('timeout', [
            {'op': 'key', 'key': 'Tab'}, {'op': 'inputTime', 'ms': 0},
            {'op': 'key', 'key': 'B'}, {'op': 'inputTime', 'ms': 1001},
            {'op': 'key', 'key': 'r'}, {'op': 'key', 'key': 'Enter'}]),
        ('dialog', [
            {'op': 'tap', 'id': 'button:Settings'}, {'op': 'key', 'key': 'End'},
            {'op': 'resize', 'width': 300, 'height': 400, 'scale': 2},
            {'op': 'key', 'key': 'Escape'}, {'op': 'key', 'key': 'Home'},
            {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Escape'}]),
        ('custom', [
            {'op': 'tap', 'id': 'combobox:Custom'}, {'op': 'key', 'key': 'Z'},
            {'op': 'key', 'key': 'e'}, {'op': 'key', 'key': 'd'},
            {'op': 'key', 'key': 'Enter'}]),
        ('match', [
            {'op': 'tap', 'id': 'combobox:Custom'}, {'op': 'key', 'key': 'B'},
            {'op': 'key', 'key': 'e'}, {'op': 'key', 'key': 'Enter'}]),
        ('custom-cancel', [
            {'op': 'tap', 'id': 'combobox:Custom'}, {'op': 'key', 'key': 'Z'},
            {'op': 'key', 'key': 'e'}, {'op': 'key', 'key': 'd'},
            {'op': 'key', 'key': 'Escape'}])],
    'text': [('source', [{'op': 'drive', 'name': 'sourceText', 'args': []},
                         {'op': 'drive', 'name': 'emptyText', 'args': []},
                         {'op': 'drive', 'name': 'manySpans', 'args': []},
                         {'op': 'drive', 'name': 'stylesPreserveText', 'args': []},
                         {'op': 'drive', 'name': 'countLabel', 'args': [-9223372036854775808]}]),
             ('input', [{'op': 'type', 'i': 0, 'value': 'retained'},
                        {'op': 'tap', 'id': 'button:Increment'},
                        {'op': 'resize', 'width': 300, 'height': 720, 'scale': 2},
                        {'op': 'tap', 'id': 'button:Increment'}])],
    'measured': [('labels', [{'op': 'drive', 'name': 'recordLabel', 'args': []},
                             {'op': 'drive', 'name': 'scalarLabels', 'args': []}]),
                 ('resize', [
        {'op': 'type', 'i': 0, 'value': 'kept'},
        {'op': 'resize', 'width': 300, 'height': 480, 'scale': 1},
        {'op': 'resize', 'width': 640, 'height': 720, 'scale': 2}]),
        ('reorder', [
            {'op': 'type', 'i': 0, 'value': 'kept'},
            {'op': 'tap', 'id': 'button:Reverse'},
            {'op': 'tap', 'id': 'button:Remove first'}]),
        ('scroll', [{'op': 'scroll', 'i': 0, 'dy': 1200},
                    {'op': 'resize', 'width': 300, 'height': 720, 'scale': 2}])],
    'shaping': [('keys', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Home'},
        {'op': 'key', 'key': 'ArrowLeft'}, {'op': 'type', 'value': 'X'},
        {'op': 'key', 'key': 'End'}, {'op': 'compose', 'value': 'لا'},
        {'op': 'key', 'key': 'Escape'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Space'}, {'op': 'text', 'i': 0, 'value': 'café'},
        {'op': 'resize', 'width': 220, 'height': 720, 'scale': 2},
        {'op': 'resize', 'width': 640, 'height': 720, 'scale': 1}]),
        ('pointer', [{'op': 'tap', 'id': 'textbutton:تفاصيل'},
                     {'op': 'text', 'i': 0, 'value': 'क्षि'},
                     {'op': 'select', 'i': 0, 'start': 0, 'end': 12},
                     {'op': 'compose', 'value': 'ปู่'}, {'op': 'commit'},
                     {'op': 'text', 'i': 0, 'value': '中文漢字'},
                     {'op': 'tap', 'id': 'button:Set Arabic'},
                     {'op': 'select', 'i': 0, 'start': 0, 'end': 4},
                     {'op': 'compose', 'value': 'AV'}, {'op': 'commit'},
                     {'op': 'paste', 'value': ' fi é'},
                     {'op': 'tap', 'id': 'button:Add'},
                     {'op': 'scroll', 'i': 1, 'dx': 10000, 'dy': 0},
                     {'op': 'resize', 'width': 300, 'height': 720, 'scale': 2}]),
        ('paragraphs', [{'op': 'text', 'i': 0, 'value': 'retained'},
                        {'op': 'tap', 'id': 'expansion:Paragraphs'},
                        {'op': 'resize', 'width': 640, 'height': 1600, 'scale': 1},
                        {'op': 'tap', 'id': 'textbutton:שלום ABCDEF אב'},
                        {'op': 'resize', 'width': 300, 'height': 720, 'scale': 2},
                        {'op': 'scroll', 'i': 0, 'dy': 600},
                        {'op': 'resize', 'width': 640, 'height': 1600},
                        {'op': 'tap', 'id': 'expansion:Paragraphs'},
                        {'op': 'resize', 'width': 640, 'height': 720, 'scale': 1}]),
        ('fonts', [{'op': 'text', 'i': 0, 'value': 'retained'},
                   {'op': 'tap', 'id': 'expansion:Font changes'},
                   {'op': 'resize', 'width': 640, 'height': 1600, 'scale': 1},
                   {'op': 'tap', 'id': 'textbutton:קר AB CD'},
                   {'op': 'resize', 'width': 300, 'height': 720, 'scale': 2},
                   {'op': 'scroll', 'i': 0, 'dy': 400},
                   {'op': 'resize', 'width': 640, 'height': 1600},
                   {'op': 'tap', 'id': 'expansion:Font changes'},
                   {'op': 'resize', 'width': 640, 'height': 720, 'scale': 1}]),
        ('joining', [{'op': 'text', 'i': 0, 'value': 'retained'},
                     {'op': 'tap', 'id': 'expansion:Joining'},
                     {'op': 'resize', 'width': 640, 'height': 2000, 'scale': 1},
                     {'op': 'tap', 'id': 'textbutton:محمد'},
                     {'op': 'resize', 'width': 300, 'height': 720, 'scale': 2},
                     {'op': 'scroll', 'i': 0, 'dy': 500},
                     {'op': 'resize', 'width': 640, 'height': 2000},
                     {'op': 'tap', 'id': 'expansion:Joining'},
                     {'op': 'resize', 'width': 640, 'height': 720, 'scale': 1}])],
    'tooltips': [('keys', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Escape'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Space'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'type', 'value': 'kept'}, {'op': 'key', 'key': 'Escape'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Escape'}, {'op': 'key', 'key': 'Escape'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Space'},
        {'op': 'key', 'key': 'Space'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'resize', 'width': 220, 'height': 480, 'scale': 2},
        {'op': 'resize', 'width': 640, 'height': 480, 'scale': 1},
        {'op': 'key', 'key': 'Escape'}, {'op': 'key', 'key': 'Tab'}]),
        ('pointer', [{'op': 'hover', 'x': 30, 'y': 30},
                     {'op': 'hover', 'x': 30, 'y': 70},
                     {'op': 'key', 'key': 'Escape'},
                     {'op': 'hover', 'x': 30, 'y': 30},
                     {'op': 'hover', 'x': 600, 'y': 450},
                     {'op': 'hover', 'x': 30, 'y': 30},
                     {'op': 'tap', 'id': 'button:Next'},
                     {'op': 'hover', 'x': 600, 'y': 450},
                     {'op': 'tap', 'id': 'button:Open details'},
                     {'op': 'key', 'key': 'Escape'},
                     {'op': 'tap', 'id': 'button:Close'},
                     {'op': 'tap', 'id': 'button:Nested'}])],
    'inline': [('keys', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Space'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Space'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'type', 'value': 'kept'}]),
        ('pointer', [{'op': 'tap', 'id': 'textbutton:add one'},
                     {'op': 'tap', 'id': 'textbutton:reset'},
                     {'op': 'tap', 'id': 'textbutton:open the details dialog across wrapped lines'},
                     {'op': 'tap', 'id': 'button:Close'},
                     {'op': 'tap', 'id': 'textbutton:Minimum'},
                     {'op': 'tap', 'id': 'textbutton:Maximum'},
                     {'op': 'tap', 'id': 'textbutton:Named handler'},
                     {'op': 'tap', 'id': 'textbutton:Value handler'}]),
        ('resize', [{'op': 'resize', 'width': 220, 'height': 720, 'scale': 2},
                    {'op': 'tap', 'id': 'textbutton:add one'},
                    {'op': 'tap', 'id': 'textbutton:open the details dialog across wrapped lines'},
                    {'op': 'tap', 'id': 'button:Close'},
                    {'op': 'tap', 'id': 'textbutton:Maximum'}])],
    'disclosure': [('keys', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'type', 'value': 'kept'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Space'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'type', 'value': 'kept note'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Space'}]),
        ('pointer', [{'op': 'tap', 'id': 'button:Open details'},
                     {'op': 'tap', 'id': 'button:Add'},
                     {'op': 'tap', 'id': 'expansion:More details'},
                     {'op': 'tap', 'id': 'button:Close details'},
                     {'op': 'tap', 'id': 'button:Open details'},
                     {'op': 'tap', 'id': 'checkbox:Show conditional body'},
                     {'op': 'tap', 'id': 'expansion:Conditional'},
                     {'op': 'tap', 'id': 'expansion:Conditional'}]),
        ('resize', [{'op': 'resize', 'width': 300, 'height': 720, 'scale': 2},
                    {'op': 'tap', 'id': 'expansion:Details'},
                    {'op': 'type', 'i': 0, 'value': 'kept'},
                    {'op': 'tap', 'id': 'button:Hide details'},
                    {'op': 'tap', 'id': 'button:Open details'}]),
        ('composite-modal', [
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'End'}, {'op': 'key', 'key': 'Space'},
            {'op': 'key', 'key': 'ArrowLeft'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'ArrowDown'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'Tab', 'mods': ['shift']},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'ArrowLeft'}, {'op': 'key', 'key': 'Home'},
            {'op': 'key', 'key': 'ArrowDown'}, {'op': 'key', 'key': 'Space'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'End'}, {'op': 'key', 'key': 'ArrowUp'},
            {'op': 'key', 'key': 'Space'},
            {'op': 'key', 'key': 'ArrowRight'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'End'}, {'op': 'key', 'key': 'Space'},
            {'op': 'key', 'key': 'Escape'},
            {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'ArrowRight'}, {'op': 'key', 'key': 'Space'},
            {'op': 'key', 'key': 'ArrowLeft'}, {'op': 'key', 'key': 'Enter'}]),
        ('modal-open', [
            {'op': 'tap', 'id': 'button:Open modal'},
            {'op': 'key', 'key': 'ArrowRight'}, {'op': 'key', 'key': 'Enter'},
            {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Space'},
            {'op': 'key', 'key': 'ArrowRight'},
            {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'ArrowDown'}, {'op': 'key', 'key': 'Enter'}])],
    'choices': [('keys', [
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'ArrowRight'},
        {'op': 'key', 'key': 'ArrowDown'}, {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'ArrowRight'},
        {'op': 'key', 'key': 'ArrowLeft'}, {'op': 'key', 'key': 'Home'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Space'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'type', 'value': 'kept'}]),
        ('pointer', [{'op': 'tap', 'id': 'choicechip:Columns'},
                     {'op': 'tap', 'id': 'choicechip:Roomy'},
                     {'op': 'tap', 'id': 'choicechip:Only choice'}]),
        ('resize', [{'op': 'resize', 'width': 300, 'height': 600, 'scale': 2},
                    {'op': 'tap', 'id': 'choicechip:List'},
                    {'op': 'tap', 'id': 'choicechip:Wide'},
                    {'op': 'tap', 'id': 'button:Reset'}])],
    'split': [('keys', [
        {'op': 'type', 'i': 0, 'value': 'kept'},
        {'op': 'key', 'key': 'Tab'}, {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'ArrowRight'}, {'op': 'key', 'key': 'Enter'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'Home'},
        {'op': 'key', 'key': 'Enter'}, {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'ArrowLeft'}]),
        ('collapse', [{'op': 'type', 'i': 0, 'value': 'kept'},
                      {'op': 'tap', 'id': 'button:Hide tools'},
                      {'op': 'tap', 'id': 'button:Reset panes'},
                      {'op': 'tap', 'id': 'button:Add'},
                      {'op': 'tap', 'id': 'button:Hide preview'}]),
        ('resize', [{'op': 'resize', 'width': 300, 'height': 480, 'scale': 2},
                    {'op': 'tap', 'id': 'button:Reset panes'}])],
    'themes': [('input', [
        {'op': 'type', 'i': 0, 'value': 'Ada'},
        {'op': 'tap', 'id': 'checkbox:Updates Light'},
        {'op': 'tap', 'id': 'checkbox:Updates Custom'},
        {'op': 'tap', 'id': 'button:Apply'},
        {'op': 'resize', 'width': 320, 'height': 480, 'scale': 2}]),
        ('compact', [{'op': 'type', 'i': 1, 'value': 'Ada'},
                     {'op': 'tap', 'id': 'checkbox:Updates Light'},
                     {'op': 'resize', 'width': 320, 'height': 480, 'scale': 1}]),
        ('large', [{'op': 'type', 'i': 2, 'value': 'Ada'},
                   {'op': 'tap', 'id': 'checkbox:Updates Custom'},
                   {'op': 'resize', 'width': 640, 'height': 720, 'scale': 2}])],
    'controls': [('progress', [
        {'op': 'tap', 'id': 'slider:Volume'},
        {'op': 'key', 'key': 'Home'},
        {'op': 'key', 'key': 'PageUp'},
        {'op': 'key', 'key': 'End'},
        {'op': 'key', 'key': 'PageDown'},
        {'op': 'key', 'key': 'Home'},
        {'op': 'tap', 'id': 'button:Mute'},
        {'op': 'tap', 'id': 'checkbox:Updates'},
        {'op': 'tap', 'id': 'button:Open'},
        {'op': 'key', 'key': 'Escape'}]),
        ('busy', [
        {'op': 'tap', 'id': 'button:Hide task'},
        {'op': 'tap', 'id': 'button:Show value'},
        {'op': 'tap', 'id': 'button:Remove task'}]),
        ('form', [
        {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'a', 'text': 'Ada'},
        {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Space'},
        {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'ArrowRight'},
        {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'ArrowRight'},
        {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'n', 'text': 'notes'},
        {'op': 'key', 'key': 'Tab'},
        {'op': 'key', 'key': 'Tab', 'mods': ['ctrl']},
        {'op': 'key', 'key': 'Enter'}]),
        ('modal', [
            {'op': 'tap', 'id': 'button:Open'},
            {'op': 'key', 'key': 'd', 'text': 'dialog'},
            {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'Tab'},
            {'op': 'key', 'key': 'Tab', 'mods': ['shift']},
            {'op': 'tap', 'id': 'button:Review details'},
            {'op': 'key', 'key': 'Escape'},
            {'op': 'key', 'key': 'Escape'}]),
        ('ranges', [{'op': 'tap', 'id': 'slider:Temperature (°C)'},
                    {'op': 'key', 'key': 'Home'},
                    {'op': 'key', 'key': 'ArrowUp'},
                    {'op': 'key', 'key': 'PageUp'},
                    {'op': 'key', 'key': 'End'},
                    {'op': 'key', 'key': 'ArrowDown'},
                    {'op': 'tap', 'id': 'slider:Precise count'},
                    {'op': 'key', 'key': 'End'},
                    {'op': 'key', 'key': 'ArrowLeft'},
                    {'op': 'key', 'key': 'PageDown'},
                    {'op': 'key', 'key': 'Home'},
                    {'op': 'key', 'key': 'ArrowRight'}]),
        ('surface', [{'op': 'tap', 'id': 'button:Open'},
                     {'op': 'key', 'key': 'd', 'text': 'dialog'},
                     {'op': 'xy', 'x': 280, 'y': 190},
                     {'op': 'xy', 'x': 250, 'y': 170}]),
        ('nested-surface', [{'op': 'tap', 'id': 'button:Open'},
                     {'op': 'key', 'key': 'd', 'text': 'dialog'},
                     {'op': 'tap', 'id': 'button:Review details'},
                     {'op': 'xy', 'x': 300, 'y': 250}]),
        ('backdrop', [{'op': 'tap', 'id': 'button:Open'},
                     {'op': 'key', 'key': 'd', 'text': 'dialog'},
                     {'op': 'xy', 'x': 30, 'y': 30}]),
        ('close', [{'op': 'tap', 'id': 'button:Open'},
                   {'op': 'key', 'key': 'd', 'text': 'dialog'},
                   {'op': 'tap', 'id': 'button:Close'}])],
    'list': [('edit', [{'op': 'type', 'i': 0, 'value': 'kept'}]),
             ('reorder', [{'op': 'type', 'i': 0, 'value': 'kept'},
                          {'op': 'tap', 'id': 'button:Reverse'},
                          {'op': 'resize', 'width': 300, 'height': 480, 'scale': 2}])],
    'layout': [(f'columns-{width}-{scale}', [
        {'op': 'resize', 'width': width, 'height': 480, 'scale': scale},
        {'op': 'tap', 'id': 'button:Third'}])
        for width, scale in [(180, 1), (300, 1), (640, 1), (640, 2)]] + [
        ('adaptive-resize', [
            {'op': 'tap', 'id': 'button:First'},
            {'op': 'resize', 'width': 180, 'height': 480, 'scale': 1},
            {'op': 'tap', 'id': 'button:Second'},
            {'op': 'resize', 'width': 640, 'height': 480, 'scale': 2},
            {'op': 'tap', 'id': 'button:Third'}])],
    'tyck': [('generated', [
        {'op': 'drive', 'name': 'tyckGenerated', 'args': [7]},
        {'op': 'drive', 'name': 'prettyGenerated', 'args': [7]}])],
    'codegen': [('generated', [
        {'op': 'drive', 'name': 'irGenerated', 'args': [7]},
        {'op': 'drive', 'name': 'evGenerated', 'args': [7]}]),
        ('lookup', [{'op': 'drive', 'name': 'evLookup', 'args': []}]),
        ('constructors', [{'op': 'drive', 'name': 'evConstructors', 'args': []}]),
        ('maps', [{'op': 'drive', 'name': 'evMaps', 'args': []}])] + [
        (f'module-{seed}-{rev}', [{'op': 'drive', 'name': 'evModuleOrder', 'args': [seed, rev]}])
        for seed in range(6) for rev in range(2)],
    'editor': [('idle', None), ('queue-cache', [
        {'op': 'drive', 'name': 'queueCacheFlow', 'args': [3]}]),
        ('protocol', [
            {'op': 'drive', 'name': 'laneFlow', 'args': [0, 1]},
            {'op': 'drive', 'name': 'journalFlow', 'args': [4]},
            {'op': 'drive', 'name': 'staleFlow', 'args': [3]},
            {'op': 'drive', 'name': 'laneFlow', 'args': [1, 0]},
            {'op': 'drive', 'name': 'unsafeFlow', 'args': [5]}])],
}[name]
base_env = {k: v for k, v in os.environ.items() if not k.startswith('SCUZZ_')}
base_env['SCUZZ_HOME'] = str(repo)

def limit():
    if sys.platform.startswith('linux'):
        resource.setrlimit(resource.RLIMIT_AS, (512 * 1024 * 1024,) * 2)

eval_servers = {}

def read_server_line(proc, wait_seconds):
    import selectors
    selector = selectors.DefaultSelector()
    selector.register(proc.stdout, selectors.EVENT_READ)
    deadline = time.monotonic() + wait_seconds
    try:
        while time.monotonic() < deadline:
            remaining = deadline - time.monotonic()
            if not selector.select(remaining if remaining > 0 else 0):
                break
            return proc.stdout.readline()
    finally:
        selector.close()
    raise TimeoutError('evaluator probe server timed out')

def stop_eval_servers():
    for proc, _, _ in list(eval_servers.values()):
        try:
            if proc.stdin:
                proc.stdin.close()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
            proc.wait(timeout=5)
    eval_servers.clear()

import atexit
atexit.register(stop_eval_servers)

def replay(package, executable, label, events, ui=False, auto_tap=True, expected_error=None):
    build = package / 'build'
    source = build / 'fuzz/ev'
    out = build / 'fuzz/parity' / label
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    request = {'TESTRT': '1', 'SERVE': '1', 'KIT': 'sealed'}
    if events is not None:
        script = out / 'drive.json'
        script.write_text(json.dumps(dict({'v': 1, 'kind': 'inject', 'events': events}, **({'manualPumps': True} if name == 'motion' else {}))))
        request['UI_SCRIPT' if ui else 'DRIVE_SCRIPT'] = str(script)
    if ui:
        request.update(UI_RUNTIME='headless', UI_WIDTH='960', UI_HEIGHT='560', UI_SCALE='1.0')
        if auto_tap:
            request['UI_TAP'] = '1'
    reuse_eval = not ui and name in ('tyck', 'codegen') and package == repo / 'examples' / name
    for engine in ['eval', 'native']:
        work = out / 'work'
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir()
        req = dict(request, TIMELINE_DUMP=str(out / f'{engine}.timeline'),
                   CLAIM_DUMP=str(out / f'{engine}.claims'))
        env = dict(base_env)
        if ui:
            req['FUZZ_DUMP'] = str(out / f'{engine}.json')
            if name == 'controls': env['SCUZZ_UI_DEBUG_DUMP'] = req['FUZZ_DUMP']
        if engine == 'eval' and reuse_eval:
            req['PROBE_LOG'] = str(out / 'probe.log')
            key = str(source)
            if key not in eval_servers or eval_servers[key][0].poll() is not None:
                shared_dir = build / 'fuzz/parity/eval-server'
                shared_dir.mkdir(parents=True, exist_ok=True)
                shared_req = shared_dir / 'request.txt'
                srv_env = dict(env, SCUZZ_EV_REQUEST=str(shared_req))
                boot_started = time.monotonic()
                proc = subprocess.Popen([str(cli), 'eval', '--probe', str(source)],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True, env=srv_env,
                                        cwd=shared_dir)
                ready = read_server_line(proc, 30)
                assert ready == 'ready\n', (name, label, ready, proc.stderr.read() if proc.poll() is not None else '')
                print(f'{name} eval-server ready: {time.monotonic() - boot_started:.2f} s', flush=True)
                eval_servers[key] = (proc, shared_req, shared_dir)
            proc, shared_req, _ = eval_servers[key]
            shared_req.write_text(''.join(f'{k}={v}\n' for k, v in req.items()))
            started = time.monotonic()
            proc.stdin.write('probe\n')
            proc.stdin.flush()
            status_line = read_server_line(proc, 30)
            stdout_text = 'ready\n' + status_line
            returncode = 0 if status_line else (proc.poll() or 1)
            (out / f'{engine}.log').write_text(stdout_text)
            detail = stdout_text
            if (out / 'probe.log').exists():
                detail += (out / 'probe.log').read_text()
            if expected_error is not None:
                assert expected_error in detail, (name, label, engine, detail)
                assert returncode == 0 and stdout_text == 'ready\n1\n', (name, label, detail)
            else:
                assert returncode == 0 and stdout_text == 'ready\n0\n', (name, label, detail)
            print(f'{name} {label} {engine}: {time.monotonic() - started:.2f} s', flush=True)
            continue
        if engine == 'eval':
            req['PROBE_LOG'] = str(out / 'probe.log')
            path = out / 'request.txt'
            path.write_text(''.join(f'{k}={v}\n' for k, v in req.items()))
            env['SCUZZ_EV_REQUEST'] = str(path)
            command = [str(cli), 'eval', '--probe', str(source)]
            if ui:
                command = [str(repo / 'examples/ui-host/build/ui-host'), str(source)]
                env.update(SCUZZ_EVAL_MIRROR='1', SCUZZ_UI_RUNTIME='headless',
                           SCUZZ_EVAL_TAGS=str(out / 'tags.txt'))
        else:
            env.update({'SCUZZ_' + k: v for k, v in req.items()})
            command = [str(build / executable)]
        started = time.monotonic()
        result = subprocess.run(command, input='probe\n' if engine == 'eval' else None,
                                text=True, capture_output=True, env=env, cwd=work,
                                timeout=90 if engine == 'eval' else 20,
                                preexec_fn=None if engine == 'eval' else limit)
        (out / f'{engine}.log').write_text(result.stdout + result.stderr)
        detail = result.stdout + result.stderr
        if engine == 'eval' and (out / 'probe.log').exists():
            detail += (out / 'probe.log').read_text()
        if expected_error is not None:
            assert expected_error in detail, (name, label, engine, detail)
            if engine == 'eval':
                assert result.returncode == 0 and result.stdout == 'ready\n1\n', (name, label, detail)
            else:
                assert result.returncode != 0, (name, label, engine, detail)
        else:
            assert result.returncode == 0, (name, label, engine, detail)
            if engine == 'eval':
                assert result.stdout == 'ready\n0\n', (name, label, detail)
        print(f'{name} {label} {engine}: {time.monotonic() - started:.2f} s', flush=True)
    if expected_error is not None:
        print(f'{name} {label}: evaluator and native reject {expected_error}', flush=True)
        return out
    for suffix in ['timeline', 'claims']:
        assert (out / f'eval.{suffix}').read_bytes() == (out / f'native.{suffix}').read_bytes(), (
            name, label, suffix, str(out))
    print(f'{name} {label}: exact evaluator and compiled timelines and claims', flush=True)
    return out

def ui_fixture(fixture_name, source_text):
    target = build / 'fuzz/parity' / fixture_name
    shutil.rmtree(target, ignore_errors=True)
    (target / 'src').mkdir(parents=True)
    (target / 'work').mkdir()
    (target / 'scuzz.toml').write_text(
        f'[package]\nname="{fixture_name}"\n[ui]\ndefault_runtime="headless"\n'
        'headless_size=[960, 560]\nheadless_scale=1.0\n')
    (target / 'src/Main.scuzz').write_text(source_text)
    subprocess.run([str(cli), 'fmt', str(target)], env=base_env, check=True,
                   capture_output=True, text=True, timeout=30)
    result = subprocess.run([str(cli), 'fuzz', '--iterations', '0', str(target)],
                            env=base_env, cwd=target / 'work', capture_output=True,
                            text=True, timeout=180)
    (target / 'campaign.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0, result.stdout + result.stderr
    assert (target / 'build/fuzz/ev/files.txt').is_file(), result.stdout + result.stderr
    return target

for label, events in cases:
    output = replay(package, name, label, events, ui, auto_tap=name not in ('layout', 'list', 'controls', 'split', 'choices', 'disclosure', 'inline', 'tooltips', 'shaping', 'themes', 'text', 'measured', 'select', 'motion'))
    if name == 'motion':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        for field in ('transitions', 'reducedMotion', 'fields', 'taps', 'a11y'):
            assert native[field] == evaluated[field], (label, field, native[field], evaluated[field])
        if label.startswith('rotation-'):
            import math
            transition = next(item for item in native['transitions'] if item['kind'] == 'rotation')
            expected = {'rotation-baseline': (0, 0, 0), 'rotation-pending': (23, 90, 6), 'rotation-retarget': (19, -90, 7),
                'rotation-flip': (180, 180, 0), 'rotation-full': (360, 360, 0), 'rotation-reset': (0, 0, 0),
                'rotation-hidden': (-90, -90, 0), 'rotation-reduced': (90, 90, 0),
                'rotation-retained': (45, -90, 6), 'rotation-device': (23, 90, 6),
                'rotation-paused-target': (23, -90, 8)}[label]
            assert tuple(transition[key] for key in ('value', 'target', 'remaining')) == expected, transition
            values = {item.get('name'): item.get('value') for item in native['signals']}
            assert values['rotationValue'] == expected[1], values
            retained = label in ('rotation-reset', 'rotation-retained')
            assert values['rotationName'] == ('Kept rotation input' if retained else 'Retained rotation input'), values
            assert values['rotationCount'] == (1 if retained else 0), values
            fields = [item for item in native['fields'] if item['label'] == 'Rotation name']
            assert len(fields) == 1, native['fields']
            button = next(item for item in native['taps'] if item['label'] == 'Rotation add')
            toggle = next(item for item in native['taps'] if item['label'] == 'Show rotation content')
            if label == 'rotation-baseline': rotation_button_width = button['w']
            deg = expected[0]
            if deg % 90 == 0:
                q = ((deg % 360) + 360) % 360
                a = 1.0 if q == 0 else (-1.0 if q == 180 else 0.0)
                b = 1.0 if q == 90 else (-1.0 if q == 270 else 0.0)
            else:
                rad = math.radians(deg)
                a, b = math.cos(rad), math.sin(rad)
            pivot_x, pivot_y = 172.0, toggle['y'] + 200.0
            corners = [(pivot_x + dx * a - dy * b, pivot_y + dx * b + dy * a)
                       for dx in (-60.0, -60.0 + rotation_button_width) for dy in (0.0, 40.0)]
            bx0 = min(cx for cx, _ in corners)
            bx1 = max(cx for cx, _ in corners)
            by0 = min(cy for _, cy in corners)
            by1 = max(cy for _, cy in corners)
            assert abs(button['x'] - bx0) < .003 and abs(button['y'] - by0) < .003, (button, bx0, by0)
            assert abs(button['w'] - (bx1 - bx0)) < .003 and abs(button['h'] - (by1 - by0)) < .003, (button, bx1 - bx0, by1 - by0)
            assert native['reducedMotion'] == (label == 'rotation-reduced'), native
            print(f'motion {label}: exact rotation, targets, displayed control bounds, and retained input pass', flush=True)
            continue
        if label.startswith('scale-'):
            transition = next(item for item in native['transitions'] if item['kind'] == 'scale')
            expected = {'scale-baseline': (100, 100, 0), 'scale-pending': (125, 200, 6), 'scale-retarget': (127, 50, 7),
                'scale-collapse': (0, 0, 0), 'scale-reset': (100, 100, 0),
                'scale-hidden': (50, 50, 0), 'scale-reduced': (200, 200, 0),
                'scale-retained': (163, 50, 6), 'scale-device': (125, 200, 6),
                'scale-paused-target': (125, 50, 8), 'scale-small': (1, 1, 0)}[label]
            assert tuple(transition[key] for key in ('value', 'target', 'remaining')) == expected, transition
            values = {item.get('name'): item.get('value') for item in native['signals']}
            assert values['scaleValue'] == expected[1], values
            retained = label in ('scale-collapse', 'scale-reset', 'scale-retained')
            assert values['scaleName'] == ('Kept scale input' if retained else 'Retained scale input'), values
            assert values['scaleCount'] == (1 if retained else 0), values
            fields = [item for item in native['fields'] if item['label'] == 'Scale name']
            assert len(fields) == (0 if label == 'scale-collapse' else 1), native['fields']
            buttons = [item for item in native['taps'] if item['label'] == 'Scale add']
            assert len(buttons) == (0 if label == 'scale-collapse' else 1), native['taps']
            if buttons:
                button = buttons[0]
                toggle = next(item for item in native['taps'] if item['label'] == 'Show scale content')
                factor = expected[0] / 100
                assert abs(button['x'] - (172 - 60 * factor)) < .002, button
                assert abs(button['y'] - (toggle['y'] + 200)) < .002, (button, toggle)
                if label == 'scale-baseline': scale_button_width = button['w']
                assert abs(button['w'] - scale_button_width * factor) < .003 and abs(button['h'] - 40 * factor) < .002, button
            assert native['reducedMotion'] == (label == 'scale-reduced'), native
            print(f'motion {label}: exact scale, targets, displayed control bounds, and retained input pass', flush=True)
            continue
        if label.startswith('position-'):
            transition = next(item for item in native['transitions'] if item['kind'] == 'position')
            expected = {'position-pending': (56, 46, 176, 136, 6),
                'position-retarget': (74, 57, 56, 26, 7), 'position-axes': (176, 46, 176, 136, 6),
                'position-origin': (0, 0, 0, 0, 0), 'position-hidden': (56, 26, 56, 26, 0),
                'position-reduced': (176, 136, 176, 136, 0), 'position-retained': (146, 109, 56, 26, 6),
                'position-scale': (56, 46, 176, 136, 6), 'position-paused-target': (56, 46, 56, 26, 8),
                'position-clipped': (330, 250, 330, 250, 0)}[label]
            assert tuple(transition[key] for key in ('x', 'y', 'targetX', 'targetY', 'remaining')) == expected, transition
            values = {item.get('name'): item.get('value') for item in native['signals']}
            assert (values['positionX'], values['positionY']) == expected[2:4], values
            retained = label in ('position-origin', 'position-retained')
            assert values['positionName'] == ('Kept position input' if retained else 'Retained position input'), values
            assert values['positionCount'] == (1 if retained else 0), values
            fields = [item for item in native['fields'] if item['label'] == 'Position name']
            assert len(fields) == 1, native['fields']
            button = next(item for item in native['taps'] if item['label'] == 'Position add')
            toggle = next(item for item in native['taps'] if item['label'] == 'Show position content')
            assert button['x'] == 12 + expected[0], button
            assert button['y'] == toggle['y'] + 140 + expected[1], button
            assert button['h'] == 40, button
            assert native['reducedMotion'] == (label == 'position-reduced'), native
            print(f'motion {label}: exact position, targets, control bounds, and retained input pass', flush=True)
            continue
        if label.startswith('content-'):
            transition = next(item for item in native['transitions'] if item['kind'] == 'contentSize')
            expected = {'content-pending': (616, 115, 616, 160, 6),
                'content-retarget': (616, 122.1875, 616, 120, 7),
                'content-collapse': (0, 0, 0, 0, 0), 'content-hidden': (616, 120, 616, 120, 0),
                'content-reduced': (616, 160, 616, 160, 0), 'content-retained': (616, 145, 616, 100, 6),
                'content-scale': (336, 115, 336, 160, 6), 'content-paused-target': (616, 115, 616, 120, 8),
                'content-resize': (531, 160, 276, 160, 6)}[label]
            assert tuple(transition[key] for key in ('width', 'height', 'targetWidth', 'targetHeight', 'remaining')) == expected, transition
            values = {item.get('name'): item.get('value') for item in native['signals']}
            mode = {'content-retarget': 2, 'content-hidden': 2, 'content-paused-target': 2,
                'content-collapse': 3, 'content-retained': 0}.get(label, 1)
            assert values['contentMode'] == mode and values['contentPresent'] == (0 if mode == 3 else 1), values
            retained = label in ('content-collapse', 'content-retained')
            assert values['contentName'] == ('Kept content input' if retained else 'Retained content input'), values
            assert values['contentCount'] == (1 if retained else 0), values
            fields = [item for item in native['fields'] if item['label'] == 'Content name']
            assert len(fields) == (0 if label == 'content-collapse' else 1), native['fields']
            assert native['reducedMotion'] == (label == 'content-reduced'), native
            print(f'motion {label}: measured size, exact steps, retained input, and cancellation pass', flush=True)
            continue
        if label.startswith('size-'):
            transition = next(item for item in native['transitions'] if item['kind'] == 'size')
            expected = {'size-pending': (120, 90, 240, 180, 6),
                'size-retarget': (128, 96, 40, 30, 7), 'size-axes': (240, 90, 240, 180, 6),
                'size-collapse': (0, 0, 0, 0, 0), 'size-hidden': (40, 30, 40, 30, 0),
                'size-reduced': (240, 180, 240, 180, 0), 'size-retained': (200, 150, 80, 60, 6),
                'size-scale': (120, 90, 240, 180, 6)}[label]
            assert tuple(transition[key] for key in ('width', 'height', 'targetWidth', 'targetHeight', 'remaining')) == expected, transition
            values = {item.get('name'): item.get('value') for item in native['signals']}
            assert (values['boxWidth'], values['boxHeight']) == expected[2:4], values
            retained = label in ('size-collapse', 'size-retained')
            assert values['sizeName'] == ('Kept size input' if retained else 'Retained size input'), values
            assert values['sizeCount'] == (1 if retained else 0), values
            fields = [item for item in native['fields'] if item['label'] == 'Size name']
            assert len(fields) == (0 if label == 'size-collapse' else 1), native['fields']
            assert native['reducedMotion'] == (label == 'size-reduced'), native
            print(f'motion {label}: exact size steps, targets, input, and scope pass', flush=True)
            continue
        transition = native['transitions'][0]
        assert transition['kind'] == 'opacity', transition
        expected = {'pending': (75, 0, 6), 'retarget': (72, 100, 6),
                    'input-batch': (88, 50, 6), 'reduced': (0, 0, 0),
                    'retained': (0, 0, 0), 'hide': (100, 100, 0)}[label]
        assert tuple(transition[key] for key in ('value', 'target', 'remaining')) == expected, transition
        values = {s.get('name'): s.get('value') for s in native['signals']}
        assert values['opacity'] == expected[1], values
        assert values['count'] == (1 if label == 'retained' else 0), values
        assert values['name'] == ('Kept' if label == 'retained' else 'Retained input'), values
        assert native['reducedMotion'] == (label == 'reduced'), native
        print(f'motion {label}: equal frames, targets, input, and reduced motion pass', flush=True)
    if name == 'select':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        for field in ('selects', 'fields', 'taps', 'scrolls'):
            assert native[field] == evaluated[field], (label, field, native[field], evaluated[field])
        values = {s.get('name'): s.get('value') for s in native['signals']}
        expected = {'cancel': (-1, 0), 'keys': (4, 119), 'timeout': (2, 0), 'dialog': (0, 0), 'pending': (-1, 0), 'options': (3, 0), 'empty': (2, 0), 'restore': (4, 0), 'custom': (-1, 0), 'match': (-1, 0), 'custom-cancel': (-1, 0)}[label]
        assert (values['choice'], values['item']) == expected, values
        assert values['name'] == 'Keep this text' and values['count'] == 0, values
        if label == 'custom':
            assert values['custom'] == 'Zed' and values['customIndex'] == -1, values
        elif label == 'match':
            assert values['custom'] == 'Beta' and values['customIndex'] == 2, values
        else:
            assert values['custom'] == '' and values['customIndex'] == -1, values
        if label == 'pending':
            opened = [item for item in native['selects'] if item['open']]
            assert len(opened) == 1 and opened[0]['active'] == 129, opened
            assert opened[0]['first'] >= 120 and opened[0]['popup'][3] > 0, opened
        else:
            assert not any(item['open'] for item in native['selects']), native['selects']
        if label in ('options', 'empty', 'restore'):
            counts = {'options': 4, 'empty': 0, 'restore': 5}
            assert len(values['options']) == counts[label], values
            assert native['selects'][0]['count'] == counts[label], native['selects']
        print(f'select {label}: equal selection, popup, and field state pass', flush=True)
    if name == 'shaping':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        assert native['scrolls'] == evaluated['scrolls'], (label, native, evaluated)
        values = {s.get('name'): s.get('value') for s in native['signals']}
        expected = 'retained' if label in ('paragraphs', 'fonts', 'joining') else 'café' if label == 'keys' else 'AV fi é'
        assert values['count'] == (31 if label == 'joining' else 23 if label == 'fonts' else 17 if label == 'paragraphs' else 12) and values['name'] == expected, values
        assert native['fields'][0]['value'] == expected
        assert any(t['label'] == 'تفاصيل' for t in native['taps'])
        timeline = (output / 'native.timeline').read_text()
        assert 'text:اب AB 12' in timeline and 'M' * 400 in timeline
        assert 'text:नमस्ते สวัสดี 中文漢字' in timeline and 'text:क्षि ปู่ 中文' in timeline
        if label == 'paragraphs':
            assert 'textbutton:שלום ABCDEF אב' in timeline and 'text:WWWWWW אבגד AB' in timeline
        if label == 'fonts':
            assert 'textbutton:קר AB CD' in timeline and 'text:אבגדהו' in timeline
        if label == 'joining':
            assert 'textbutton:محمد' in timeline and 'text:مر' in timeline
        if label == 'pointer':
            for source in ['क्षि', 'ปู่', '中文漢字']:
                assert 'text:Value: ' + source in timeline
        print(f'shaping {label}: equal source, fields, geometry, and scrolling pass', flush=True)
    if name == 'tooltips':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        values = {s.get('name'): s.get('value') for s in native['signals']}
        assert values['count'] == (111 if label == 'keys' else 110), values
        assert values['open'] == 0 and values['shown'] == 1, values
        assert values['name'] == ('kept' if label == 'keys' else ''), values
        timeline = (output / 'native.timeline').read_text()
        assert 'tooltip:Save the current document=1' in timeline
        assert 'tooltip:Save the current document=0' in timeline
        assert 'tooltip:Close the details dialog=1' in timeline
        assert 'tooltip:Close the details dialog=0' in timeline
        assert 'tooltip:Outer help=1' not in timeline
        assert [t['label'] for t in native['taps']] == ['Save', 'Next', 'Open details', 'Nested', 'Show help', 'Long help', 'Empty help'], native['taps']
        print(f'tooltips {label}: equal visibility, input, and retained fields pass', flush=True)
    if name == 'inline':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        values = {s.get('name'): s.get('value') for s in native['signals']}
        assert values['last'] == (9223372036854775807 if label == 'resize' else 6), values
        assert values['count'] == (0 if label == 'pointer' else 1), values
        assert values['open'] == 0 and values['name'] == ('kept' if label == 'keys' else ''), values
        assert not any(t['label'] in ('Hidden action', '') for t in native['taps']), native['taps']
        print(f'inline {label}: equal actions, geometry, and retained fields pass', flush=True)
    if name == 'disclosure':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        for field in ('fields', 'taps', 'a11y'):
            assert native[field] == evaluated[field], (label, field, native[field], evaluated[field])
        values = {s.get('name'): s.get('value') for s in native['signals']}
        expected = {'keys': (1, 1, 1, 0), 'pointer': (2, 1, 1, 1), 'resize': (2, 0, 0, 0),
                    'composite-modal': (0, 0, 0, 0), 'modal-open': (0, 0, 0, 0)}[label]
        assert tuple(values[k] for k in ('open', 'nested', 'count', 'show')) == expected, values
        assert values['name'] == ('kept' if label in ('keys', 'resize') else ''), values
        assert values['note'] == ('kept note' if label == 'keys' else ''), values
        assert values['conditional'] == 1, values
        if label == 'composite-modal':
            assert tuple(values[k] for k in ('tab', 'book', 'picks', 'modal', 'modalTab', 'modalBook', 'modalPicks')) == (1, 1, 211, 0, 1, 1, 2), values
        if label == 'modal-open':
            assert tuple(values[k] for k in ('tab', 'book', 'picks', 'modal', 'modalTab', 'modalBook', 'modalPicks')) == (0, 0, 0, 1, 1, 1, 1), values
            assert [t['label'] for t in native['taps']] == ['Alpha', 'Beta', 'Modal pick', 'Done modal', 'First', 'Second'], native['taps']
        print(f'disclosure {label}: equal content, geometry, and retained fields pass', flush=True)
    if name == 'choices':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        values = {s.get('name'): s.get('value') for s in native['signals']}
        expected = {'keys': (2, 3, 0, 0), 'pointer': (2, 2, 2, 0), 'resize': (1, 0, 2, 99)}[label]
        assert tuple(values[k] for k in ('layout', 'density', 'repeated', 'single')) == expected, values
        assert values['empty'] == 99 and values['name'] == ('kept' if label == 'keys' else ''), values
        print(f'choices {label}: equal selection, geometry, and field state pass', flush=True)
    if name == 'split':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        values = {s.get('name'): s.get('value') for s in native['signals']}
        assert values['fraction'] == {'keys': 99, 'collapse': 100, 'resize': 40}[label], values
        assert values['primary'] == ('kept' if label != 'resize' else ''), values
        assert values['count'] == (1 if label == 'collapse' else 0), values
        print(f'split {label}: equal pane geometry, state, and values pass', flush=True)
    if name == 'measured':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        assert 0 < len(native['fields']) < 12, native
        if label == 'resize': assert native['fields'][0]['value'] == 'kept', native
        if label == 'reorder': assert any(f['value'] == 'kept' for f in native['fields']), native
        print(f'measured {label}: equal row input geometry and values', flush=True)
    if name == 'text':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (label, native, evaluated)
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        expected = 2 if label == 'input' else 0
        assert any(s.get('name') == 'count' and s.get('value') == expected for s in native['signals']), native
        if label == 'input': assert native['fields'][0]['value'] == 'retained', native
        print(f'text {label}: equal source text, control geometry, and field state pass', flush=True)
    if name == 'themes':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['fields'] == evaluated['fields'], (native, evaluated)
        assert len(native['fields']) == 3 and all(f['value'] == 'Ada' for f in native['fields']), native
        assert any(s.get('name') == 'checked' and s.get('value') == 1 for s in native['signals']), native
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        sizes = {tap['label']: tap['h'] for tap in native['taps'] if tap['label'].startswith('Updates ')}
        assert sizes == {'Updates Dark': 40, 'Updates Light': 28, 'Updates Custom': 52}, sizes
        print(f'themes {label}: equal control geometry and field state pass', flush=True)
    if name == 'controls':
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        for field in ['fields', 'editors']:
            assert native.get(field) == evaluated.get(field), (label, field, native, evaluated)
        assert native['session']['focus'] == evaluated['session']['focus'], (native, evaluated)
        values = {s.get('name'): s.get('value') for s in native['signals']}
        def a11y_nodes(nodes):
            for node in nodes:
                yield node
                yield from a11y_nodes(node.get('children', []))
        sliders = {node['label']: node for node in a11y_nodes(native['a11y']) if node['role'] == 'slider'}
        for label_name, signal, minimum, maximum, step in [('Volume', 'volume', 0, 100, 1),
                ('Temperature (°C)', 'temperature', -60, 120, 3),
                ('Precise count', 'precise', 9223372036854775797, 9223372036854775807, 1)]:
            slider = sliders[label_name]
            assert (slider['value'], slider['minimum'], slider['maximum'], slider['step']) == (values[signal], minimum, maximum, step), slider
            assert 'on' not in slider, slider

        progress = {node['label']: node for node in a11y_nodes(native['a11y']) if node['role'] in ('progress', 'circular')}
        expected = max(0, min(100, values['volume'] * 2 - 50))
        names = {'Linear completion', 'Circular completion'}
        if values['updates']: names.add('Optional completion')
        task_present = values['taskShown'] != 0 and values['taskKeep'] != 0
        busy_names = {'Task'} if task_present and values['taskMode'] != 0 else set()
        if task_present and values['taskMode'] == 0: names.add('Task')
        valued = {label_name: node for label_name, node in progress.items() if 'value' in node}
        busy_nodes = {label_name: node for label_name, node in progress.items() if node.get('busy') is True}
        assert set(valued) == names, progress
        assert set(busy_nodes) == busy_names, progress
        for node in valued.values():
            shown = values['taskValue'] if node['label'] == 'Task' else expected
            assert (node['value'], node['minimum'], node['maximum']) == (shown, 0, 100), node
            assert 'busy' not in node, node
        for node in busy_nodes.values():
            assert 'value' not in node and 'minimum' not in node and 'maximum' not in node, node
        if label == 'progress':
            assert values['volume'] == 0 and values['updates'] == 1, values
            assert native['session']['focus'] == 'button:Open', native
        elif label == 'form':
            assert all(values[k] == v for k, v in dict(name='Ada', nameText='Name: Ada', updates=1, volume=51,
                plan=2, notes='notes  ', submitted=1).items()), values
        elif label == 'busy':
            def task_states(text):
                states = []
                for part in text.split('a11y:\n')[1:]:
                    section = part.split('\neffects:\n', 1)[0]
                    if 'progress:Linear completion=' not in section:
                        continue
                    busy = 'progress:Task=busy' in section
                    value = 'progress:Task=35' in section
                    state = 'both' if busy and value else 'busy' if busy else 'value' if value else 'absent'
                    if not states or states[-1] != state:
                        states.append(state)
                return states
            assert task_states((output / 'native.timeline').read_text()) == ['busy', 'absent', 'value', 'absent']
            assert values['taskShown'] == 1 and values['taskKeep'] == 0 and values['taskMode'] == 0 and values['taskValue'] == 35, values
            assert native['session']['focus'] == 'button:Remove task', native
        elif label == 'ranges':
            assert values['temperature'] == 117 and values['precise'] == 9223372036854775798, values
            assert native['session']['focus'] == 'slider:Precise count', native
        elif label in ('surface', 'nested-surface'):
            assert values['dialog'] == 1 and values['dialogName'] == 'dialog', values
            assert values['confirm'] == (1 if label == 'nested-surface' else 0), values
            assert native['session']['focus'] == ('button:Back' if label == 'nested-surface' else 'field'), native
        else:
            assert values['dialog'] == 0 and values['confirm'] == 0 and values['dialogName'] == 'dialog', values
            assert native['session']['focus'] == 'button:Open', native
            assert values['name'] == '', values
        print(f'controls {label}: equal fields, editor state, focus, and expected Signals', flush=True)
    if name in ('layout', 'list'):
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['taps'] == evaluated['taps'], (label, native, evaluated)
        if name == 'list':
            assert native['fields'] == evaluated['fields'], (label, native, evaluated)
            assert len(native['fields']) < 10, native
            if label == 'edit': assert native['fields'][0]['value'] == 'kept', native
        print(f'{name} {label}: equal input geometry', flush=True)

if name == 'inline':
    proof = build / 'fuzz/inline-exit'
    shutil.rmtree(proof, ignore_errors=True)
    (proof / 'src').mkdir(parents=True)
    (proof / 'scuzz.toml').write_text('[package]\nname="inline-exit"\n[ui]\ndefault_runtime="headless"\n')
    (proof / 'src/Main.scuzz').write_text('''@main def main: IO[Unit] =
  for {
    _ <- Ui.run(_ => View.actionText(Text.action(1, Text.span("Wait")), _ => IO.sleep(500).flatMap(_ => IO.println("late"))))
    _ <- IO.sleep(1000)
    _ <- IO.println("closed")
  } yield ()
''')
    script = proof / 'ops.json'
    script.write_text(json.dumps({'v': 1, 'kind': 'inject', 'events': [
        {'op': 'tap', 'id': 'textbutton:Wait'}, {'op': 'quit'}]}))
    formatted = subprocess.run([str(cli), 'fmt', str(proof)], capture_output=True, text=True, timeout=20)
    assert formatted.returncode == 0, formatted.stdout + formatted.stderr
    result = subprocess.run([str(cli), 'run', '--target', 'headless', '--exec', str(script), str(proof)],
                            cwd=repo, env=base_env, capture_output=True, text=True, timeout=20)
    (proof / 'exit.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0 and result.stdout.splitlines()[-1] == 'closed', result
    assert 'late' not in result.stdout.splitlines(), result.stdout
    for index, expression in enumerate([
            'View.actionText(Text.span("Bad"), 7)',
            'View.actionText(Text.span("Bad"), (key: String) => IO.println(key))',
            'View.richText(Text.action("bad", Text.span("Bad")))']):
        target = proof / f'invalid-{index}'
        (target / 'src').mkdir(parents=True)
        (target / 'scuzz.toml').write_text('[package]\nname="invalid"\n[ui]\ndefault_runtime="headless"\n')
        (target / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  Ui.run(_ => ' + expression + ')\n')
        formatted = subprocess.run([str(cli), 'fmt', str(target)], capture_output=True, text=True, timeout=20)
        assert formatted.returncode == 0, formatted.stdout + formatted.stderr
        checked = subprocess.run([str(cli), 'check', str(target)], capture_output=True, text=True, timeout=20)
        assert checked.returncode != 0 and 'arg type mismatch' in checked.stdout + checked.stderr, checked
    print('inline: callback types and cancellation at session exit pass', flush=True)


if name == 'controls':
    import tempfile
    with tempfile.TemporaryDirectory(prefix='scuzz-slider-literals-') as directory:
        fixture = pathlib.Path(directory)
        (fixture / 'src').mkdir()
        (fixture / 'scuzz.toml').write_text('[package]\nname="slider-literals"\n[ui]\ndefault_runtime="headless"\n')
        for minimum, maximum, step, diagnostic in [
                ('0', '100', '0', 'View.slider step must be positive'),
                ('0', '100', '-1', 'View.slider step must be positive'),
                ('10', '0', '1', 'View.slider minimum must not exceed maximum'),
                ('-2', '-5', '1', 'View.slider minimum must not exceed maximum'),
                ('5', '5', '1', ''),
                ('-9223372036854775808', '9223372036854775807', '1', '')]:
            (fixture / 'src/Main.scuzz').write_text(f'@main def main: IO[Unit] = Ui.run(_ => View.slider(Signal.make(0), "Range", {minimum}, {maximum}, {step}))\n')
            subprocess.run([str(cli), 'fmt', str(fixture)], check=True, capture_output=True)
            result = subprocess.run([str(cli), 'check', str(fixture)], capture_output=True, text=True)
            if diagnostic:
                assert result.returncode != 0 and diagnostic in result.stdout + result.stderr, result
            else:
                assert result.returncode == 0, result.stdout + result.stderr
    print('controls: signed slider bounds and step literals are checked', flush=True)

if name == 'list':
    target = ui_fixture('record-rows', '''record Item(id: Int, title: String)

def itemKey(item: Item): Int = item.id

def itemRow(item: Signal[Item]): View =
  for {
    label = Signal.map(item, value => value.title)
    draft = Signal.make("")
  } yield View.column([View.bindText(label), View.textField(draft, "Draft")])

@main def main: IO[Unit] =
  for {
    items = Signal.make([Item(1, "One"), Item(2, "Two")])
    _ <- Ui.run(_ => View.column([View.button("Change", _ => Signal.set(items, [Item(1, "Changed"), Item(2, "Two")])), View.expanded(1, View.virtualList(120, items, itemKey, itemRow))]))
  } yield ()
''')
    output = replay(target, 'record-rows', 'record-update', [
        {'op': 'type', 'i': 0, 'value': 'kept'},
        {'op': 'tap', 'id': 'button:Change'}], ui=True, auto_tap=False)
    native = json.loads((output / 'native.json').read_text())
    evaluated = json.loads((output / 'eval.json').read_text())
    assert native['fields'] == evaluated['fields']
    assert native['fields'][0]['value'] == 'kept', native
    assert 'text:Changed' in native['views'] and 'text:One' not in native['views'], native
    print('Record rows: named callbacks, item updates, and retained field state pass', flush=True)

if name == 'layout':
    target = ui_fixture('adaptive-parent', '''@main def main: IO[Unit] =
  for {
    selected = Signal.make(0)
    _ <- Ui.run(_ => View.padding(20, View.adaptive(200,
      View.button("compact", _ => Signal.set(selected, 1)),
      View.button("wide", _ => Signal.set(selected, 2)))))
  } yield ()
''')
    for width, scale in [(239, 1), (240, 1), (239, 2), (240, 2)]:
        branch = 'compact' if width < 240 else 'wide'
        output = replay(target, 'adaptive-parent', f'parent-{width}-{scale}', [
            {'op': 'resize', 'width': width, 'height': 480, 'scale': scale},
            {'op': 'tap', 'id': 'button:' + branch}], ui=True, auto_tap=False)
        native = json.loads((output / 'native.json').read_text())
        evaluated = json.loads((output / 'eval.json').read_text())
        assert native['taps'] == evaluated['taps']
        assert [tap['label'] for tap in native['taps']] == [branch], native
        state = next(signal['value'] for signal in native['signals'] if signal['name'] == 'selected')
        assert state == (1 if branch == 'compact' else 2), native
    print('Adaptive parent: threshold, scale, input, and hidden branches pass', flush=True)
    for axis in ['row', 'column']:
        target = ui_fixture('weighted-' + axis, '''@main def main: IO[Unit] =
  for {
    selected = Signal.make(0)
    _ <- Ui.run(_ => View.''' + axis + '''([View.sized(20, 20, View.text("fixed")), View.expanded(1, View.button("small", _ => Signal.set(selected, 1))), View.stretch(View.expanded(2, View.button("large", _ => Signal.set(selected, 2))))]))
  } yield ()
''')
        for size, scale in [(320, 1), (640, 1), (640, 2)]:
            out = replay(target, 'weighted-' + axis, f'size-{size}-{scale}',
                         [{'op': 'resize', 'width': size, 'height': size, 'scale': scale},
                          {'op': 'tap', 'id': 'button:large'}], ui=True, auto_tap=False)
            native = json.loads((out / 'native.json').read_text())
            evaluated = json.loads((out / 'eval.json').read_text())
            assert native['taps'] == evaluated['taps'], (axis, native, evaluated)
            buttons = {b['label']: b for b in native['taps']}
            dimension = 'w' if axis == 'row' else 'h'
            # The dump rounds each dimension to a whole pixel.
            assert abs(buttons['large'][dimension] - 2 * buttons['small'][dimension]) <= 1.5, buttons
            assert next(v['value'] for v in native['signals'] if v.get('name') == 'selected') == 2
        print(f'Weighted {axis}: resize, scale, input, and geometry pass', flush=True)

    target = ui_fixture('child-order', '''def next(order: Signal[Int]): Int =
  for {
    n = Signal.get(order) + 1
    _ = Signal.set(order, n)
  } yield n

@main def main: IO[Unit] =
  for {
    order = Signal.make(0)
    values = [next(order), next(order), next(order)]
    text = Signal.make(["left"])
    snapshots = [Signal.get(text), for { _ = Signal.set(text, ["right"]) } yield Signal.get(text)]
    _ <- Ui.run(_ => View.column([View.bindText(Signal.map(Signal.make("first"), s => s)), View.bindText(Signal.map(Signal.make("second"), s => s)), View.text(Str.fromInt(List.at(values, 0))), View.text(Str.fromInt(List.at(values, 1))), View.text(Str.fromInt(List.at(values, 2))), View.text(List.at(List.at(snapshots, 0), 0)), View.text(List.at(List.at(snapshots, 1), 0))]))
  } yield ()
''')
    out = replay(target, 'child-order', 'order', None, ui=True, auto_tap=False)
    dump = json.loads((out / 'native.json').read_text())
    assert dump['views'] == ['text:first', 'text:second', 'text:1', 'text:2', 'text:3', 'text:left', 'text:right'], dump
    assert next(value['value'] for value in dump['signals'] if value.get('name') == 'order') == 3
    print('List elements: left-to-right values and Signal creation order pass', flush=True)

    for kind in ['column', 'row', 'stack', 'wrap', 'breadcrumb', 'grid', 'autoGrid']:
        constructor = f'View.{kind}(' + ('3, ' if kind == 'grid' else '120, ' if kind == 'autoGrid' else '') + 'cells(chosen))'
        source_text = '''def cells(chosen: Signal[Int]): List[View] =
  List.map(List.range(0, 12), n => View.sized(48, 24, View.button(s"cell$n", _ => Signal.set(chosen, n))))

@main def main: IO[Unit] =
  for {
    chosen = Signal.make(-1)
    _ <- Ui.run(_ => ''' + constructor + ''')
  } yield ()
'''
        target = ui_fixture('children-' + kind, source_text)
        out = replay(target, 'children-' + kind, 'last-child',
                     [{'op': 'tap', 'id': 'button:cell11'}], ui=True, auto_tap=False)
        native = json.loads((out / 'native.json').read_text())
        evaluated = json.loads((out / 'eval.json').read_text())
        assert native['taps'] == evaluated['taps'], (kind, native, evaluated)
        assert len(native['taps']) == 12, (kind, native)
        assert next(value['value'] for value in native['signals'] if value.get('name') == 'chosen') == 11, (kind, native)
        print(f'{kind}: twelve mapped children, flat layout, equal geometry, and last-child input pass', flush=True)
        empty = f'View.{kind}(' + ('3, ' if kind == 'grid' else '120, ' if kind == 'autoGrid' else '') + '[])'
        target = ui_fixture('empty-' + kind,
                            '@main def main: IO[Unit] = Ui.run(_ => View.column([View.text("empty"), ' + empty + ']))\n')
        out = replay(target, 'empty-' + kind, 'empty', None, ui=True, auto_tap=False)
        dump = json.loads((out / 'native.json').read_text())
        expected = ['text:empty'] + (['breadcrumb:Breadcrumb'] if kind == 'breadcrumb' else [])
        assert dump['views'] == expected and not dump['taps'], (kind, dump)
        print(f'{kind}: empty children pass', flush=True)

if name == 'codegen':
    target = build / 'fuzz/parity/map-api'
    shutil.rmtree(target, ignore_errors=True)
    (target / 'src').mkdir(parents=True)
    (target / 'work').mkdir()
    (target / 'scuzz.toml').write_text('[package]\nname="map-parity"\n')
    (target / 'src/Main.scuzz').write_text('''enum MapKey:
  case First(n: Int)
  case Last(n: Int)

def maps(): Bool =
  for {
    order = Signal.makeN("order", "")
    m = List.toMap([("c", 3), ("a", 0), ("b", 2), ("a", 1)])
    doubled = Map.mapValues(m, v => for {
      _ = Signal.set(order, Str.concat(Signal.get(order), s"${v}"))
    } yield v * 2)
    other = List.toMap([("b", 8), ("d", 4)])
    groups = List.groupBy([3, 1, 4, 2], (v: Int) => v % 2)
    tuples = List.toMap([((2, "a"), 3), ((1, "b"), 2), ((1, "a"), 1)])
    lists = List.toMap([([2], 3), ([1, 2], 2), ([1], 1)])
    enums = List.toMap([(MapKey.Last(0), 3), (MapKey.First(2), 2), (MapKey.First(1), 1)])
    nested = List.toMap([(List.toMap([(2, 1)]), 2), (Map.empty(): Map[Int, Int], 0), (List.toMap([(1, 1)]), 1)])
    nan = 0.0 / 0.0
    floats = List.toMap([(nan, 7), (2.0, 2), (0.0, 0), ((0.0 - 1.0) * 0.0, 4), (0.0 - 1.0, 1), (nan, 9)])
    floatKeys = Map.keys(floats)
    floatSet = Set.add(Set.add(Set.add(Set.empty(), nan), 2.0), nan)
    fractional = Map.mapValues(List.toMap([("a", 1.5), ("b", 2.5)]), v => v + 0.5)
    flags = List.toMap([("a", false), ("b", true)])
  } yield Signal.get(order) == "123" && Map.keys(m) == ["a", "b", "c"] && Map.values(m) == [1, 2, 3] && Map.toList(doubled) == [("a", 2), ("b", 4), ("c", 6)] && Map.size(m) == 3 && Map.nonEmpty(m) && !Map.isEmpty(m) && Map.contains(m, "b") && Map.get(m, "b") == Some(2) && Map.get(m, "z") == None && Map.getOrElse(m, "z", 9) == 9 && Map.remove(m, "z") == m && Map.keys(Map.remove(m, "b")) == ["a", "c"] && Map.toList(Map.union(m, other)) == [("a", 1), ("b", 8), ("c", 3), ("d", 4)] && Map.toList(Map.intersect(m, other)) == [("b", 2)] && Map.keys(Map.diff(m, other)) == ["a", "c"] && Map.keys(Map.filter(m, v => v > 1)) == ["b", "c"] && Map.exists(m, v => v == 2) && Map.forall(m, v => v > 0) && Map.toList(groups) == [(0, [4, 2]), (1, [3, 1])] && Map.values(tuples) == [1, 2, 3] && Map.values(lists) == [1, 2, 3] && Map.values(enums) == [1, 2, 3] && Map.values(nested) == [0, 1, 2] && Map.size(floats) == 4 && Map.values(floats) == [1, 4, 2, 9] && List.at(floatKeys, 0) == 0.0 - 1.0 && List.at(floatKeys, 3) != List.at(floatKeys, 3) && Map.getOrElse(floats, nan, 0) == 9 && Map.getOrElse(floats, 0.0, 0) == 4 && Map.size(Map.remove(floats, nan)) == 3 && Set.size(floatSet) == 2 && Set.contains(floatSet, nan) && Set.size(Set.remove(floatSet, nan)) == 1 && Map.values(fractional) == [2.0, 3.0] && Map.exists(flags, v => v) && !Map.forall(flags, v => v) && Map.keys(Map.filter(flags, v => v)) == ["b"]

@main def main: IO[Unit] =
  IO.pure(())
''')
    (target / 'maps.scuzz_verify').write_text('oracle maps(): Bool =\n  Main.maps()\n')
    subprocess.run([str(cli), 'fmt', str(target)], env=base_env, check=True,
                   capture_output=True, text=True, timeout=30)
    result = subprocess.run([str(cli), 'fuzz', '--iterations', '0', str(target)],
                            env=base_env, cwd=target / 'work', capture_output=True,
                            text=True, timeout=180)
    detail = result.stdout + result.stderr
    (target / 'campaign.log').write_text(detail)
    assert result.returncode == 0 and 'probes run compiled' not in detail, detail
    out = replay(target, 'map-parity', 'map-api', [
        {'op': 'drive', 'name': 'maps', 'args': []}])
    signals = json.loads((out / 'eval.timeline').read_text().split('signals:\n', 1)[1].split('\n', 1)[0])
    assert [(s['name'], s['value']) for s in signals] == [('order', '123')], signals
    print('Map API: ordered callbacks, immutable values, compound keys, and NaN order', flush=True)

if name == 'codegen':
    for reverse in [False, True]:
        target = build / f'fuzz/parity/constructor-order-{int(reverse)}'
        shutil.rmtree(target, ignore_errors=True)
        (target / 'src').mkdir(parents=True)
        (target / 'work').mkdir()
        (target / 'scuzz.toml').write_text('[package]\nname="constructor-parity"\n')
        declarations = [
            'enum Packet:\n  case Wrap(value: Int = 7)\n  case Empty\nrecord Parcel(value: Int = 11)\n',
            'enum Packet:\n  case Wrap(value: Int, text: String)\n  case Empty\nrecord Parcel(value: Int, text: String)\n']
        if reverse:
            declarations.reverse()
        for stem, source_text in zip(['A', 'B'], declarations):
            (target / f'src/{stem}.scuzz').write_text(source_text)
        first, second = ('B', 'A') if reverse else ('A', 'B')
        body = (
            f'def first(): Int =\n  {first}.Packet.Wrap() match {{ case {first}.Packet.Wrap(value = n) => n + {first}.Parcel().value case _ => 0 }}\n'
            f'def second(): Int =\n  {second}.Packet.Wrap(text = "b", value = 9) match {{ case {second}.Packet.Wrap(text = label, value = n) => n + Str.len(label) + {second}.Parcel(text = "cd", value = 13).value case _ => 0 }}\n'
            'def result(): Int = first() + second()\n@main def main: IO[Unit] =\n  IO.pure(())\n')
        (target / 'src/Main.scuzz').write_text(body)
        (target / 'constructors.scuzz_verify').write_text('oracle result(): Bool =\n  Main.result() == 41\n')
        subprocess.run([str(cli), 'fmt', str(target)], env=base_env, check=True,
                       capture_output=True, text=True, timeout=30)
        result = subprocess.run([str(cli), 'fuzz', '--iterations', '0', str(target)],
                                env=base_env, cwd=target / 'work', capture_output=True,
                                text=True, timeout=180)
        detail = result.stdout + result.stderr
        (target / 'campaign.log').write_text(detail)
        assert result.returncode == 0 and 'probes run compiled' not in detail, detail
        replay(target, 'constructor-parity', 'constructors', [
            {'op': 'drive', 'name': 'result', 'args': []}])
    target = build / 'fuzz/parity/view-signals'
    shutil.rmtree(target, ignore_errors=True)
    (target / 'src').mkdir(parents=True)
    (target / 'work').mkdir()
    (target / 'scuzz.toml').write_text('[package]\nname="view-parity"\n[ui]\ndefault_runtime="headless"\nheadless_size=[960, 560]\nheadless_scale=1.0\n')
    (target / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  for {\n    view = Signal.makeN("view", View.text("a"))\n    views = Signal.makeN("views", [View.text("b"), View.column([View.padding(4, View.text("c"))]), View.button("row", _ => Signal.set(view, View.text("row")))])\n    nested = Signal.makeN("nested", (View.text("d"), [View.text("e")]))\n    _ <- Ui.run(_ => View.button("replace", _ => Signal.set(views, [View.text("updated")])))\n  } yield ()\n')
    (target / 'views.scuzz_verify').write_text('def viewsStayPresent(t: Timeline): Verdict =\n  Verdict.every(t, i => Timeline.signalListLen(t, i, "views") >= 1)\n\ndef viewsStartAtThree(t: Timeline): Verdict =\n  Verdict.every(t, i => i != 0 || Timeline.signalListLen(t, i, "views") == 3)\n')
    subprocess.run([str(cli), 'fmt', str(target)], env=base_env, check=True,
                   capture_output=True, text=True, timeout=30)
    result = subprocess.run([str(cli), 'fuzz', '--iterations', '0', str(target)],
                            env=base_env, cwd=target / 'work', capture_output=True,
                            text=True, timeout=180)
    (target / 'campaign.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0, result.stdout + result.stderr
    out = replay(target, 'view-parity', 'view-signals', None, ui=True)
    def signal_blocks(path):
        blocks = []
        for part in path.read_text().split('signals:\n')[1:]:
            line = part.split('\n', 1)[0]
            if line.startswith('['):
                blocks.append(json.loads(line))
        return blocks
    def text_view(label):
        return {'kind': 'View.text', 'args': [label]}
    blocks = signal_blocks(out / 'eval.timeline')
    assert blocks, 'view signal timeline has no signal dump'
    padding = {'kind': 'View.padding', 'args': [4, text_view('c')]}
    column = {'kind': 'View.column', 'args': [[padding]]}
    button = {'kind': 'View.button', 'args': ['row', '<handle>']}
    assert [(s['name'], s['value']) for s in blocks[0]] == [
        ('view', text_view('a')),
        ('views', [text_view('b'), column, button]),
        ('nested', [text_view('d'), [text_view('e')]])], blocks[0]
    updated = next(s for s in blocks[-1] if s['name'] == 'views')
    assert updated['value'] == [text_view('updated')], updated
    assert '<handle>' not in json.dumps(blocks[0][0]['value']), blocks[0]
    print('View signals: list, direct, and nested constructor graphs match', flush=True)

    target = ui_fixture('accessibility-input', '''@main def main: IO[Unit] =
  for {
    first = Signal.makeN("first", 0)
    second = Signal.makeN("second", 0)
    draft = Signal.makeN("draft", "")
    checked = Signal.makeN("checked", 0)
    amount = Signal.makeN("amount", 0)
    _ <- Ui.run(_ => View.column([
      View.button("Same", _ => Signal.set(first, Signal.get(first) + 1)),
      View.button("Same", _ => Signal.set(second, Signal.get(second) + 1)),
      View.textField(draft, "Draft"),
      View.checkbox(checked, "Checked"),
      View.slider(amount, "Amount", -9223372036854775808, 9223372036854775807, 1)
    ]))
  } yield ()
''')
    out = replay(target, 'accessibility-input', 'actions', [
        {'op': 'accessibility', 'i': 1, 'action': 'activate'},
        {'op': 'accessibility', 'i': 2, 'action': 'focus'},
        {'op': 'accessibility', 'i': 2, 'action': 'setText', 'text': 'é😀"z'},
        {'op': 'accessibility', 'i': 2, 'action': 'setSelection', 'start': 2, 'end': 6},
        {'op': 'accessibility', 'i': 2, 'action': 'clearFocus'},
        {'op': 'accessibility', 'i': 3, 'action': 'activate'},
        {'op': 'accessibility', 'i': 4, 'action': 'setValue', 'value': 9223372036854775807},
        {'op': 'accessibility', 'i': 4, 'action': 'decrement'},
        {'op': 'accessibility', 'i': -1, 'action': 'activate'}], ui=True, auto_tap=False)
    for engine in ('eval', 'native'):
        dump = json.loads((out / f'{engine}.json').read_text())
        values = {item['name']: item['value'] for item in dump['signals']}
        assert values == {'first': 0, 'second': 1, 'draft': 'é😀"z',
                          'checked': 1, 'amount': 9223372036854775806}, values
    print('Accessibility input: repeated labels, Unicode editing, selection, and Int64 ranges match', flush=True)

    target = ui_fixture('mount-each', '''@main def main: IO[Unit] =
  for {
    count = Signal.makeN("count", 0)
    rows = Signal.makeN("rows", ["a"])
    _ <- Ui.run(_ => View.column([
      View.button("grow", _ => for {
        _ = Signal.set(count, Signal.get(count) + 1)
        _ = Signal.set(rows, List.append(Signal.get(rows), "b"))
      } yield ()),
      View.button("fail", _ => 1 / 0),
      View.each(rows, row => View.bindText(Signal.map(count, n => s"$row:$n")))
    ]))
  } yield ()
''')
    out = replay(target, 'mount-each', 'grow', [{'op': 'tap', 'id': 'button:grow'}],
                 ui=True, auto_tap=False)
    dump = json.loads((out / 'eval.json').read_text())
    assert 'text:a:1' in dump['views'] and 'text:b:1' in dump['views'], dump['views']
    print('Shared View mount: row insertion and nested mapped signals match native output', flush=True)
    replay(target, 'mount-each', 'tap-error', [{'op': 'tap', 'id': 'button:fail'}],
           ui=True, auto_tap=False, expected_error="division by zero")

    target = ui_fixture('mount-wrappers', '''@main def main: IO[Unit] =
  Ui.run(_ => View.column([
    View.stretch(View.clip(View.align(1, 1, View.border(2, Color.rgb(0, 0, 0),
      View.radius(4, View.opacity(80, View.gap(3, View.maxLines(2, View.ellipsis(View.text("wrapped")))))))))),
    View.ignorePointer(View.text("ignored")),
    View.absorbPointer(View.text("absorbed")),
    View.excludeSemantics(View.text("hidden")),
    View.list()
  ]))
''')
    out = replay(target, 'mount-wrappers', 'wrappers', None, ui=True, auto_tap=False)
    dump = json.loads((out / 'eval.json').read_text())
    assert {'text:wrapped', 'text:ignored', 'text:absorbed', 'list:list'} <= set(dump['views']), dump['views']
    assert 'text:hidden' not in dump['views'], dump['views']
    print('Shared View mount: all wrapper cases match native structure and semantics', flush=True)

if name == 'tyck':
    target = build / 'fuzz/parity/signals'
    shutil.rmtree(target, ignore_errors=True)
    (target / 'src').mkdir(parents=True)
    (target / 'work').mkdir()
    (target / 'scuzz.toml').write_text(
        '[package]\nname="signal-parity"\n[dependencies]\ncompiler={path="' +
        str(repo / 'examples/compiler') + '"}\n')
    (target / 'src/Main.scuzz').write_text('''def signals(): Bool =
  for {
    count = Signal.makeN("count", 4)
    label = Signal.makeN("label", "ready")
    _ = Eval.load([("Main", "def answer(): Int = 42\\n")])
  } yield Signal.get(count) == 4 && Signal.get(label) == "ready"

@main def main: IO[Unit] =
  IO.pure(())
''')
    (target / 'signals.scuzz_verify').write_text('oracle signals(): Bool =\n  Main.signals()\n')
    subprocess.run([str(cli), 'fmt', str(target)], env=base_env, check=True,
                   capture_output=True, text=True, timeout=30)
    result = subprocess.run([str(cli), 'fuzz', '--iterations', '0', str(target)],
                            env=base_env, cwd=target / 'work', capture_output=True,
                            text=True, timeout=360)
    detail = result.stdout + result.stderr
    (target / 'campaign.log').write_text(detail)
    assert result.returncode == 0 and 'probes run compiled' not in detail, detail
    out = replay(target, 'signal-parity', 'signals', [
        {'op': 'drive', 'name': 'signals', 'args': []}])
    ev = (out / 'eval.timeline').read_bytes()
    signals = json.loads(ev.decode().split('signals:\n', 1)[1].split('\n', 1)[0])
    assert [(s['name'], s['value']) for s in signals] == [('count', 4), ('label', 'ready')], signals
    print('IO probe: user signals stay visible; internal signal storage stays hidden', flush=True)
if name == 'text':

    import tempfile
    with tempfile.TemporaryDirectory(prefix='scuzz-heading-') as directory:
        fixture = pathlib.Path(directory)
        (fixture / 'src').mkdir()
        (fixture / 'scuzz.toml').write_text('[package]\nname="heading"\n')
        for level in [0, 7]:
            (fixture / 'src/Main.scuzz').write_text('@main def main: IO[Unit] = Ui.run(_ => View.heading(' + str(level) + ', View.text("bad")))\n')
            subprocess.run([str(cli), 'fmt', str(fixture)], capture_output=True, text=True, timeout=30, check=True)
            result = subprocess.run([str(cli), 'check', str(fixture)], capture_output=True, text=True, timeout=30)
            assert result.returncode != 0 and 'View.heading level must be 1 through 6' in result.stdout + result.stderr, result
    print('text: invalid constant heading levels are rejected', flush=True)

if name == 'motion':
    import tempfile, tomllib
    executable = build / ('motion.exe' if os.name == 'nt' else 'motion')
    ui_host = repo / 'examples/ui-host/build' / ('ui-host.exe' if os.name == 'nt' else 'ui-host')
    show_all = [
        {'op': 'resize', 'width': 640, 'height': 2400, 'scale': 1},
        {'op': 'tap', 'id': 'checkbox:Show size sample'},
        {'op': 'tap', 'id': 'checkbox:Show content sample'},
        {'op': 'tap', 'id': 'checkbox:Show position sample'},
        {'op': 'tap', 'id': 'checkbox:Show scale sample'},
        {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
    ]
    selections = [(0, 1, 8), (1, 2, 10), (2, 3, 12), (3, 1, 11), (4, 2, 12), (5, 4, 15)]
    select_ops = [{'op': 'select', 'i': idx, 'start': start, 'end': end} for idx, start, end in selections]
    forward_taps = [
        {'op': 'tap', 'id': 'button:Fade out'},
        {'op': 'tap', 'id': 'button:Grow size'},
        {'op': 'tap', 'id': 'button:Grow content'},
        {'op': 'tap', 'id': 'button:Far position'},
        {'op': 'tap', 'id': 'button:Grow scale'},
        {'op': 'tap', 'id': 'button:Turn clockwise'},
    ]
    reverse_taps = [
        {'op': 'tap', 'id': 'button:Half'},
        {'op': 'tap', 'id': 'button:Shrink size'},
        {'op': 'tap', 'id': 'button:Detail content'},
        {'op': 'tap', 'id': 'button:Near position'},
        {'op': 'tap', 'id': 'button:Shrink scale'},
        {'op': 'tap', 'id': 'button:Turn counter'},
    ]
    expected_kinds = {'opacity', 'size', 'contentSize', 'position', 'scale', 'rotation'}

    def corpus_event(line):
        parts = line.split(' ')
        verb = parts[0]
        if verb == 'resize':
            ev = {'op': 'resize', 'width': int(parts[1]), 'height': int(parts[2])}
            if len(parts) > 3:
                ev['scale'] = float(parts[3]) if '.' in parts[3] else int(parts[3])
            return ev
        if verb == 'tap':
            rest = line[4:].strip()
            return {'op': 'tap', 'i': int(rest)} if rest.isdigit() else {'op': 'tap', 'id': rest}
        if verb == 'pump':
            return {'op': 'pump', 'k': int(parts[1]) if len(parts) > 1 else 1}
        if verb == 'reduceMotion':
            return {'op': 'reduceMotion', 'value': parts[1] == 'true'}
        if verb == 'lifecycle':
            return {'op': 'lifecycle', 'phase': parts[1]}
        if verb == 'select':
            return {'op': 'select', 'i': int(parts[1]), 'start': int(parts[2]), 'end': int(parts[3])}
        if verb in ('text', 'type'):
            rest = line[len(verb) + 1:]
            head, _, tail = rest.partition(' ')
            return {'op': verb, 'i': int(head), 'value': tail} if head.isdigit() and tail else {'op': verb, 'value': rest}
        if verb == 'reload':
            return {'op': 'reload'}
        raise AssertionError(f'unexpected corpus verb: {line}')

    with tempfile.TemporaryDirectory(prefix='scuzz-motion-pref-') as tmpdir:
        root_dir = pathlib.Path(tmpdir)

        def start_ui_server(tag_name, extra_env=None):
            srv_dir = root_dir / tag_name
            srv_dir.mkdir(parents=True, exist_ok=True)
            req_file = srv_dir / 'request.txt'
            srv_env = dict(base_env,
                           SCUZZ_EVAL_MIRROR='1',
                           SCUZZ_UI_RUNTIME='headless',
                           SCUZZ_EVAL_TAGS=str(srv_dir / 'tags.txt'),
                           SCUZZ_EV_REQUEST=str(req_file))
            for key in ('SCUZZ_UI_REDUCED_MOTION', 'SCUZZ_EV_UI_REDUCED_MOTION'):
                srv_env.pop(key, None)
            if extra_env:
                srv_env.update(extra_env)
            proc = subprocess.Popen([str(ui_host), str(source)],
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True, env=srv_env, cwd=srv_dir)
            ready = read_server_line(proc, 30)
            assert ready == 'ready\n', (tag_name, ready, proc.stderr.read() if proc.poll() is not None else '')
            return proc, req_file, extra_env or {}

        def run_pair(label, script_path, reduced_opt, srv_tuple, check_all_kinds=True):
            case_dir = root_dir / label
            case_dir.mkdir(parents=True, exist_ok=True)
            base_req = {
                'TESTRT': '1', 'SERVE': '1', 'KIT': 'sealed',
                'UI_RUNTIME': 'headless', 'UI_WIDTH': '640', 'UI_HEIGHT': '720', 'UI_SCALE': '1.0',
                'UI_SCRIPT': str(script_path),
            }
            nat_req = dict(base_req,
                           TIMELINE_DUMP=str(case_dir / 'native.timeline'),
                           CLAIM_DUMP=str(case_dir / 'native.claims'),
                           FUZZ_DUMP=str(case_dir / 'native.json'))
            nat_env = dict(base_env)
            nat_env.pop('SCUZZ_UI_REDUCED_MOTION', None)
            if reduced_opt is not None:
                nat_req['UI_REDUCED_MOTION'] = reduced_opt
            elif 'SCUZZ_EV_UI_REDUCED_MOTION' in srv_tuple[2]:
                nat_env['SCUZZ_UI_REDUCED_MOTION'] = srv_tuple[2]['SCUZZ_EV_UI_REDUCED_MOTION']
            nat_env.update({'SCUZZ_' + k: v for k, v in nat_req.items()})
            nat_res = subprocess.run([str(executable)], env=nat_env, cwd=case_dir,
                                     capture_output=True, text=True, timeout=20, preexec_fn=limit)
            assert nat_res.returncode == 0, (label, nat_res.stdout, nat_res.stderr)

            proc, req_file, _ = srv_tuple
            ev_req = dict(base_req,
                          TIMELINE_DUMP=str(case_dir / 'eval.timeline'),
                          CLAIM_DUMP=str(case_dir / 'eval.claims'),
                          FUZZ_DUMP=str(case_dir / 'eval.json'),
                          PROBE_LOG=str(case_dir / 'probe.log'))
            if reduced_opt is not None:
                ev_req['UI_REDUCED_MOTION'] = reduced_opt
            req_file.write_text(''.join(f'{k}={v}\n' for k, v in ev_req.items()))
            proc.stdin.write('probe\n')
            proc.stdin.flush()
            status = read_server_line(proc, 30)
            log_txt = (case_dir / 'probe.log').read_text() if (case_dir / 'probe.log').exists() else ''
            assert status == '0\n', (label, status, log_txt)

            for suffix in ('timeline', 'claims'):
                assert (case_dir / f'eval.{suffix}').read_bytes() == (case_dir / f'native.{suffix}').read_bytes(), (label, suffix)
            nat_json = json.loads((case_dir / 'native.json').read_text())
            ev_json = json.loads((case_dir / 'eval.json').read_text())
            for field in ('transitions', 'reducedMotion', 'fields', 'taps', 'a11y', 'signals'):
                assert nat_json[field] == ev_json[field], (label, field, nat_json[field], ev_json[field])
            if check_all_kinds:
                assert {t['kind'] for t in nat_json['transitions']} == expected_kinds, nat_json['transitions']
            return nat_json

        def check_selections(dump_json, expected_sel):
            assert len(dump_json['fields']) == 6, dump_json['fields']
            for idx, start, end in expected_sel:
                fld = dump_json['fields'][idx]
                assert (fld['sel_start'], fld['sel_end']) == (start, end), (idx, fld)

        srv_clean = start_ui_server('clean')
        srv_ev_rm = start_ui_server('ev-rm', {'SCUZZ_EV_UI_REDUCED_MOTION': '1'})
        try:
            # Check initial SCUZZ_UI_REDUCED_MOTION=1 snap and clean server reset on the next probe.
            s_flight = root_dir / 'flight.json'
            s_flight.write_text(json.dumps({'v': 1, 'kind': 'inject', 'manualPumps': True,
                'events': show_all + select_ops + forward_taps + [{'op': 'pump', 'k': 2}, {'op': 'lifecycle', 'phase': 'pause'}]}))
            d_initial = run_pair('pref-initial-reduced', s_flight, '1', srv_clean)
            assert d_initial['reducedMotion'] is True
            assert all(t['remaining'] == 0 and t['suppressed'] is True for t in d_initial['transitions']), d_initial['transitions']
            check_selections(d_initial, selections)

            d_reset = run_pair('pref-reset-clean', s_flight, None, srv_clean)
            assert d_reset['reducedMotion'] is False
            assert all(t['remaining'] == 6 and t['suppressed'] is False for t in d_reset['transitions']), d_reset['transitions']
            check_selections(d_reset, selections)

            # Check live reduceMotion false override after an initial reduced session preference.
            s_enable = root_dir / 'enable.json'
            s_enable.write_text(json.dumps({'v': 1, 'kind': 'inject', 'manualPumps': True,
                'events': show_all + select_ops + forward_taps + [{'op': 'reduceMotion', 'value': False}] + reverse_taps + [{'op': 'pump', 'k': 2}, {'op': 'lifecycle', 'phase': 'pause'}]}))
            d_enable = run_pair('pref-live-enable', s_enable, '1', srv_clean)
            assert d_enable['reducedMotion'] is False
            assert all(t['remaining'] == 6 and t['suppressed'] is False for t in d_enable['transitions']), d_enable['transitions']
            check_selections(d_enable, selections)

            # Check mid-transition snap, pause, root and subtree View replacement, resume, and retained selection.
            text_edits = [{'op': 'text', 'i': idx, 'value': f'Edited field {idx} value'} for idx in range(6)]
            reselect = [(idx, 0, 6 + idx) for idx in range(6)]
            reselect_ops = [{'op': 'select', 'i': idx, 'start': s, 'end': e} for idx, s, e in reselect]
            s_replace = root_dir / 'replace.json'
            s_replace.write_text(json.dumps({'v': 1, 'kind': 'inject', 'manualPumps': True,
                'events': (show_all + text_edits + select_ops + forward_taps +
                           [{'op': 'pump', 'k': 2}, {'op': 'lifecycle', 'phase': 'pause'},
                            {'op': 'reduceMotion', 'value': True}, {'op': 'reload'},
                            {'op': 'tap', 'id': 'checkbox:Show rotation sample'},
                            {'op': 'tap', 'id': 'checkbox:Show rotation sample'}] +
                           reselect_ops +
                           [{'op': 'reduceMotion', 'value': False}] + reverse_taps +
                           [{'op': 'lifecycle', 'phase': 'resume'}, {'op': 'pump', 'k': 2},
                            {'op': 'lifecycle', 'phase': 'pause'}])}))
            d_replace = run_pair('pref-pause-replace-resume', s_replace, '0', srv_clean)
            assert d_replace['reducedMotion'] is False
            assert all(t['remaining'] == 6 and t['suppressed'] is False for t in d_replace['transitions']), d_replace['transitions']
            assert [f['value'] for f in d_replace['fields']] == [f'Edited field {idx} value' for idx in range(6)], d_replace['fields']
            check_selections(d_replace, reselect)

            # Check per-probe request override when SCUZZ_EV_UI_REDUCED_MOTION=1 is set on the server.
            d_ev_default = run_pair('pref-ev-default', s_flight, None, srv_ev_rm)
            assert d_ev_default['reducedMotion'] is True and all(t['remaining'] == 0 for t in d_ev_default['transitions'])
            d_ev_override = run_pair('pref-ev-override-zero', s_flight, '0', srv_ev_rm)
            assert d_ev_override['reducedMotion'] is False and all(t['remaining'] == 6 for t in d_ev_override['transitions'])

            # Check initial preference recording and replay under opposite initial SCUZZ_UI_REDUCED_MOTION.
            for init_rm, opp_rm, tail_events, exp_final_rm, live_ref in [
                ('1', '0', show_all + select_ops + forward_taps + [{'op': 'reduceMotion', 'value': False}] + reverse_taps + [{'op': 'pump', 'k': 2}, {'op': 'lifecycle', 'phase': 'pause'}], False, d_enable),
                ('0', '1', show_all + select_ops + forward_taps + [{'op': 'pump', 'k': 2}, {'op': 'reduceMotion', 'value': True}, {'op': 'pump', 'k': 1}], True, None),
            ]:
                rec_nat = root_dir / f'rec_nat_{init_rm}.json'
                rec_ev = root_dir / f'rec_ev_{init_rm}.json'
                empty_script = root_dir / f'empty_{init_rm}.json'
                empty_script.write_text(json.dumps({'v': 1, 'kind': 'inject', 'manualPumps': True, 'events': []}))
                nat_rec_env = dict(base_env, SCUZZ_UI_RUNTIME='headless', SCUZZ_UI_WIDTH='640', SCUZZ_UI_HEIGHT='720',
                                   SCUZZ_UI_SCALE='1.0', SCUZZ_UI_REDUCED_MOTION=init_rm,
                                   SCUZZ_UI_SCRIPT=str(empty_script), SCUZZ_UI_RECORD=str(rec_nat))
                subprocess.run([str(executable)], env=nat_rec_env, cwd=root_dir, check=True, capture_output=True, text=True, timeout=20)
                proc, req_file, _ = srv_clean
                req_file.write_text(''.join(f'{k}={v}\n' for k, v in {
                    'UI_RUNTIME': 'headless', 'UI_WIDTH': '640', 'UI_HEIGHT': '720', 'UI_SCALE': '1.0',
                    'UI_REDUCED_MOTION': init_rm, 'UI_SCRIPT': str(empty_script), 'UI_RECORD': str(rec_ev),
                    'PROBE_LOG': str(root_dir / f'rec_ev_{init_rm}.log'),
                }.items()))
                proc.stdin.write('probe\n')
                proc.stdin.flush()
                assert read_server_line(proc, 30) == '0\n'
                nat_doc = json.loads(rec_nat.read_text())
                ev_doc = json.loads(rec_ev.read_text())
                assert nat_doc == ev_doc and nat_doc['events'][0] == {'op': 'reduceMotion', 'value': init_rm == '1'}, (nat_doc, ev_doc)
                if live_ref is None:
                    s_live = root_dir / f'live_{init_rm}.json'
                    s_live.write_text(json.dumps({'v': 1, 'kind': 'inject', 'manualPumps': True, 'events': tail_events}))
                    live_ref = run_pair(f'pref-live-ref-{init_rm}', s_live, init_rm, srv_clean)
                full_rec = root_dir / f'full_rec_{init_rm}.json'
                full_rec.write_text(json.dumps({'v': 1, 'kind': 'inject', 'manualPumps': True,
                                                'events': [nat_doc['events'][0]] + tail_events}))
                rep_json = run_pair(f'pref-recorded-{init_rm}-on-{opp_rm}', full_rec, opp_rm, srv_clean)
                assert rep_json['reducedMotion'] is exp_final_rm
                for field in ('transitions', 'reducedMotion', 'fields', 'taps', 'a11y', 'signals'):
                    assert rep_json[field] == live_ref[field], (init_rm, field, rep_json[field], live_ref[field])

            # Replay every corpus file under both initial SCUZZ_UI_REDUCED_MOTION values.
            for corpus_file in sorted((package / 'corpus').glob('*.toml')):
                raw_events = tomllib.loads(corpus_file.read_text())['fuzz']['events']
                corpus_script = root_dir / f'corpus_{corpus_file.stem}.json'
                corpus_script.write_text(json.dumps({'v': 1, 'kind': 'inject', 'events': [corpus_event(item) for item in raw_events]}))
                for rm_val in ('0', '1'):
                    run_pair(f'corpus-{corpus_file.stem}-rm{rm_val}', corpus_script, rm_val, srv_clean,
                             check_all_kinds=corpus_file.stem == 'preference')
            print('motion preference parity: initial env, server reset, recordings, pause, View replacement, and selection match across six transition types', flush=True)
        finally:
            for srv, _, _ in (srv_clean, srv_ev_rm):
                srv.terminate()
                try:
                    srv.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    srv.kill()

PY_PARITY
}

slice_tyck_replay() {
  need_scuzz
  "$SCUZZ" fuzz --iterations 0 examples/tyck
  prove_evaluator_replay tyck
}

prove_probe_startup() {
  python3 - "$ROOT" "$SCUZZ" <<'PY_STARTUP'
import os, pathlib, shutil, signal, subprocess, sys, tempfile, time

repo, cli = map(pathlib.Path, sys.argv[1:])
env = {k: v for k, v in os.environ.items() if not k.startswith('SCUZZ_')}
with tempfile.TemporaryDirectory(prefix='scuzz-probe-startup-') as directory:
    target = pathlib.Path(directory)
    (target / 'src').mkdir()
    (target / 'probe').mkdir()
    shutil.copyfile(repo / 'examples/cli/src/Ios.scuzz', target / 'src/Ios.scuzz')
    console = target / 'crates/embedder-mobile/shells/ios/run_sim.sh'
    console.parent.mkdir(parents=True)
    console.write_text("trap 'printf stopped > \"$2/stopped\"; exit 0' TERM\nprintf '%s' \"$$\" > \"$2/owner\"\nwhile :; do sleep .01; done\n")
    (target / 'scuzz.toml').write_text(
        '[package]\nname="probe-startup"\n[dependencies]\ncompiler={path="' +
        str(repo / 'examples/compiler') + '"}\n')
    (target / 'src/Main.scuzz').write_text('''import Drive.FuzzJob
import Parse.En

def waitStopped(pid: Int): IO[Int] =
  Sys.alive(pid).flatMap(alive => if (alive == 0) IO.pure(0) else IO.sleep(10).flatMap(_ => waitStopped(pid)))

def waitFile(path: String): IO[Unit] =
  Fs.exists(path).flatMap(hit => if (hit != 0) IO.pure(()) else IO.sleep(10).flatMap(_ => waitFile(path)))

def consoleProof(): IO[Unit] =
  for {
    home <- Sys.getenv("CONSOLE_HOME")
    dir <- Sys.getenv("PROBE_DIR")
    pid <- Sys.spawn(Ios.consoleCommand(home, Ios.Sim("device", "simulator", "", false), dir, true))
    _ <- IO.ensure(for {
  _ <- IO.timeout(1000, waitFile(Fs.join(dir, "owner")))
  owner <- Fs.read(Fs.join(dir, "owner"))
  _ <- if (Str.toInt(owner, 0) == pid) Ios.stop(pid) else IO.fail("console owner differs")
  _ <- IO.timeout(1000, waitFile(Fs.join(dir, "stopped")))
} yield (), Sys.kill(pid).handleErrorWith(_ => IO.pure(())))
    _ <- IO.println("console-startup-ok")
  } yield ()

@main def main: IO[Unit] =
  Sys.getenv("PROBE_MODE").flatMap(mode => if (mode == "console") consoleProof() else probeMain())

def probeMain(): IO[Unit] =
  for {
    server <- Sys.getenv("PROBE_SERVER")
    dir <- Sys.getenv("PROBE_DIR")
    mode <- Sys.getenv("PROBE_MODE")
    srv <- Ref.of(("", 0, false))
    files = []: List[(String, String)]
    ens = []: List[En]
    faults = []: List[(Int, Int)]
    job = FuzzJob(dir, dir, "", "probe", false, 0, 42, false, files, false, "", false, ens, true, server, srv, faults, false, false, false, false)
    first <- Drive.evProbe(job, dir, "KIT=sealed\\n")
    before <- Ref.get(srv)
    second <- if (mode == "slow") Drive.evProbe(job, dir, "KIT=sealed\\n") else IO.pure(1)
    acc = Drive.FuzzAcc(0, 0, 0, "", Drive.climbNew(), [])
    run = Drive.FuzzRun("", "", "drive startup 7", "2", "", [])
    done <- if (mode == "fallback") Drive.fuzzSearchProbe(job.copy(exe = server, iterations = 2), "", [], [], acc, run, 124) else IO.pure(acc)
    engine <- Drive.fuzzJobEngine(job)
    after <- Ref.get(srv)
    _ <- Drive.evStop(job)
    alive <- if (before._2 == 0) IO.pure(0) else IO.timeout(1000, waitStopped(before._2))
    valid = if (mode == "fallback") first == 0 && before._2 != 0 && after._2 == 0 && after._3 && !engine.ev && done.search == 1 && List.len(done.workloads) == 1 && List.at(done.workloads, 0).engine == "compiled" && List.at(done.workloads, 0).status == "passed" && List.at(done.workloads, 0).script == run.script else if (mode == "slow") first == 0 && second == 124 && before._2 != 0 && before == after else first == (if (mode == "reject") 3 else 1) && before._2 == 0 && after._2 == 0
    _ <- if (valid && alive == 0) IO.println("probe-startup-ok") else IO.fail(s"probe startup differs: first=$first second=$second before=${before._2} after=${after._2} alive=$alive")
  } yield ()
''')
    rejected = target / 'rejected'
    rejected.mkdir()
    (rejected / 'files.txt').write_text('Main\n')
    (rejected / '0.scuzz').write_text('def invalid(): String = 1\n@main def main: IO[Unit] = IO.pure(())\n')
    result = subprocess.run([str(cli), 'eval', '--probe', str(rejected)],
                            input='', env=env, capture_output=True, text=True, timeout=10)
    assert result.returncode != 0 and result.stdout.startswith('3\n'), result.stdout + result.stderr
    assert 'type error' in result.stdout + result.stderr, result.stdout + result.stderr
    print('Probe startup: invalid source reports its check failure before a request', flush=True)
    server = target / 'server'
    server.write_text('''#!/usr/bin/env python3
import json, os, pathlib, sys, time
if os.environ.get('SCUZZ_TESTRT') == '1':
    data = json.loads(pathlib.Path(os.environ['SCUZZ_DRIVE_SCRIPT']).read_text())
    assert data['events'] == [{'op': 'drive', 'name': 'startup', 'args': ['7']}], data
    sys.exit(0)
mode = os.environ['PROBE_MODE']
if mode == 'closed':
    sys.exit(1)
if mode in ['bad', 'reject']:
    print('3' if mode == 'reject' else 'invalid', flush=True)
    time.sleep(60)
    sys.exit(1)
if mode != 'fallback':
    time.sleep(12)
print('ready', flush=True)
for number, line in enumerate(sys.stdin):
    assert line.strip() == 'probe'
    if number == 0 and mode != 'fallback':
        time.sleep(19)
    print('0' if number == 0 else '124', flush=True)
''')
    server.chmod(0o755)
    subprocess.run([str(cli), 'fmt', str(target)], env=env, check=True,
                   capture_output=True, text=True, timeout=30)
    native_env = dict(env, PROBE_SERVER=str(server), PROBE_DIR=str(target / 'probe'), PROBE_MODE='closed', CONSOLE_HOME=str(target))
    result = subprocess.run([str(cli), 'run', str(target)], env=native_env,
                            capture_output=True, text=True, timeout=180)
    assert result.returncode == 0 and 'probe-startup-ok' in result.stdout, result.stdout + result.stderr
    for mode in ['bad', 'reject', 'slow', 'fallback', 'console']:
        started = time.monotonic()
        native_env['PROBE_MODE'] = mode
        try:
            result = subprocess.run([str(target / 'build/probe-startup')], env=native_env,
                                    capture_output=True, text=True, timeout=45)
        finally:
            owner = target / 'probe/owner'
            if mode == 'console' and owner.exists():
                try:
                    os.kill(int(owner.read_text()), signal.SIGTERM)
                except ProcessLookupError:
                    pass
        seconds = time.monotonic() - started
        expected = 'console-startup-ok\n' if mode == 'console' else ('evaluator probe reaches its deadline; probes run compiled\n' if mode == 'fallback' else '') + 'probe-startup-ok\n'
        assert result.returncode == 0 and result.stdout == expected, result.stdout + result.stderr
        if mode in ['slow', 'console']:
            assert seconds >= (30 if mode == 'slow' else 20), seconds
        if mode == 'console':
            print(f'iOS console fallback: {seconds:.2f} s; owned shell and cleanup trap pass', flush=True)
        else:
            print(f'Probe startup {mode}: {seconds:.2f} s; separate waits, server reuse, and shutdown pass', flush=True)
    native_env.update(PROBE_SERVER=str(cli), PROBE_DIR=str(rejected), PROBE_MODE='reject')
    result = subprocess.run([str(target / 'build/probe-startup')], env=native_env,
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 0 and result.stdout == 'probe-startup-ok\n', result.stdout + result.stderr
    print('Probe startup: the client preserves invalid-source status 3', flush=True)
PY_STARTUP
}

prove_lexer_stack() {
  python3 - "$ROOT" "$SCUZZ" <<'PY_LEXER'
import os, pathlib, resource, subprocess, sys, tempfile

repo, cli = map(pathlib.Path, sys.argv[1:])
with tempfile.TemporaryDirectory(prefix='scuzz-lexer-') as directory:
    target = pathlib.Path(directory)
    (target / 'src').mkdir()
    (target / 'scuzz.toml').write_text(
        '[package]\nname="lexer-stack"\n[dependencies]\nsyntax={path="' +
        str(repo / 'examples/syntax') + '"}\n')
    (target / 'src/Main.scuzz').write_text('''import Lexer.SpTok
import Lexer.Tok

def tokenOk(p: SpTok, i: Int, n: Int): Bool =
  p.stem == "batch" && p.off == i * 5 && (p.tok match {
    case Tok.Ident(name) => i < n && name == "item"
    case Tok.Eof => i == n
    case _ => false
  })

def batchOk(n: Int): Bool =
  for {
    text = List.join(List.fill(n, "item "), "")
    tokens = Lexer.lexStem(text, "batch")
  } yield List.len(tokens) == n + 1 && List.forall(List.zipWithIndex(tokens), row => tokenOk(row._2, row._1, n))

@main def main: IO[Unit] =
  IO.pure(()).flatMap(_ => if (List.forall([0, 1, 100000], n => batchOk(n))) IO.println("lexer-stack-ok") else IO.fail("lexer token names, offsets, or end marker differ"))
''')
    subprocess.run([str(cli), 'fmt', str(target)], check=True,
                   capture_output=True, text=True, timeout=30)
    result = subprocess.run([str(cli), 'run', str(target)],
                            capture_output=True, text=True, timeout=180)
    assert result.returncode == 0 and 'lexer-stack-ok' in result.stdout, result.stdout + result.stderr
    def limit():
        if sys.platform.startswith('linux'):
            resource.setrlimit(resource.RLIMIT_AS, (512 * 1024 * 1024,) * 2)
            resource.setrlimit(resource.RLIMIT_STACK, (8 * 1024 * 1024,) * 2)
    result = subprocess.run([str(target / 'build/lexer-stack')],
                            capture_output=True, text=True, timeout=20, preexec_fn=limit)
    assert result.returncode == 0 and result.stdout == 'lexer-stack-ok\n', result.stdout + result.stderr
    print('Native lexer: 100,000 identifiers, exact names, offsets, and end marker; 8 MiB stack', flush=True)
PY_LEXER
}

slice_codegen_replay() {
  need_scuzz
  "$SCUZZ" fuzz --iterations 0 examples/codegen
  prove_evaluator_replay codegen
  prove_lexer_stack
  prove_probe_startup
}

slice_oracles() {
  slice_hello
  slice_tyck
  slice_kits
  slice_codegen
  slice_tyck_replay
  slice_codegen_replay
  slice_hello_outdir
  slice_fixedpoint
}

prove_web_hot() {
  local src out served ready next pid deadline
  src="$web_tmp/web-hot-src"
  out="$web_tmp/web-hot output"
  next="$web_tmp/web-hot-next output"
  served="$out/package/web"
  ready="$web_tmp/web-hot-ready"
  rm -rf "$src"
  mkdir -p "$src"
  cp -a examples/web-hot/. "$src/"
  "$SCUZZ" check "$src"
  "$SCUZZ" package --target web --out-dir "$out" "$src"
  SCUZZ_WEB_HOT_READY="$ready" node crates/embedder-web/test.cjs "$served" '' web-hot &
  pid=$!
  deadline=$((SECONDS + 300))
  while [ ! -f "$ready" ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
      wait "$pid" || true
      echo 'web hot reload: page failed before the first line' >&2
      exit 1
    fi
    if [ "$SECONDS" -ge "$deadline" ]; then
      kill "$pid" 2>/dev/null || true
      wait "$pid" 2>/dev/null || true
      echo 'web hot reload: first line was not stable' >&2
      exit 1
    fi
    sleep 0.2
  done
  python3 - "$src/src/Main.scuzz" <<'PY'
import pathlib, sys
path = pathlib.Path(sys.argv[1])
text = path.read_text()
old = '"hot:before"'
new = '"hot:after"'
if text.count(old) != 1:
    raise SystemExit('web hot reload: source line missing')
path.write_text(text.replace(old, new, 1))
PY
  "$SCUZZ" package --target web --out-dir "$next" "$src"
  cp -a "$next/package/web/." "$served/"
  printf '1\n' > "$served/reload.stamp"
  wait "$pid"
}

slice_web() (
  need_scuzz
  need_cmd python3 'Install Python 3 to build for the web'
  python3 crates/embedder-web/test_sdk.py
  need_cmd node 'Install Node.js and Playwright 1.63.0 with Chromium'
  web_tmp="$(mktemp -d)"
  trap 'rm -rf "$web_tmp"' EXIT
  "$SCUZZ" check examples/web-get
  SCUZZ_SKIA=sk_sw "$SCUZZ" run examples/web-get > "$web_tmp/web-get-run.out"
  if [ "$(tail -n 1 "$web_tmp/web-get-run.out")" != "web-get:missing" ]; then
    echo "empty URL must not call a live host: $(cat "$web_tmp/web-get-run.out")" >&2
    exit 1
  fi
  sim_out="$(env -u SCUZZ_WEB_GET -u SCUZZ_NET_LIVE -u SCUZZ_UI_SERVE SCUZZ_TESTRT=1 examples/web-get/build/web-get)"
  if [ "$sim_out" != "sim:rejected" ]; then
    echo "simulation must reject a live external host: $sim_out" >&2
    exit 1
  fi
  "$SCUZZ" package --target web --out-dir "$web_tmp/web-get output" examples/web-get
  node crates/embedder-web/test.cjs "$web_tmp/web-get output/package/web" '' web-get
  "$SCUZZ" check examples/web-get-timeout
  env -u SCUZZ_WEB_GET_TIMEOUT -u SCUZZ_TESTRT SCUZZ_SKIA=sk_sw "$SCUZZ" run examples/web-get-timeout > "$web_tmp/web-get-timeout-run.out"
  if [ "$(tail -n 1 "$web_tmp/web-get-timeout-run.out")" != "web-get-timeout:missing" ]; then
    echo "empty URL must not call a live host: $(cat "$web_tmp/web-get-timeout-run.out")" >&2
    exit 1
  fi
  timeout_sim="$(env -u SCUZZ_WEB_GET_TIMEOUT -u SCUZZ_NET_LIVE -u SCUZZ_UI_SERVE SCUZZ_TESTRT=1 examples/web-get-timeout/build/web-get-timeout)"
  if [ "$timeout_sim" != "sim:rejected" ]; then
    echo "simulation must reject a live external host: $timeout_sim" >&2
    exit 1
  fi
  "$SCUZZ" package --target web --out-dir "$web_tmp/web-get-timeout output" examples/web-get-timeout
  node crates/embedder-web/test.cjs "$web_tmp/web-get-timeout output/package/web" '' web-get-timeout
  "$SCUZZ" check examples/web-post
  env -u SCUZZ_WEB_POST -u SCUZZ_TESTRT SCUZZ_SKIA=sk_sw "$SCUZZ" run examples/web-post > "$web_tmp/web-post-run.out"
  if [ "$(tail -n 1 "$web_tmp/web-post-run.out")" != "web-post:missing" ]; then
    echo "empty URL must not call a live host: $(cat "$web_tmp/web-post-run.out")" >&2
    exit 1
  fi
  post_sim="$(env -u SCUZZ_WEB_POST -u SCUZZ_NET_LIVE -u SCUZZ_UI_SERVE SCUZZ_TESTRT=1 examples/web-post/build/web-post)"
  if [ "$post_sim" != "sim:rejected" ]; then
    echo "simulation must reject a live external host: $post_sim" >&2
    exit 1
  fi
  "$SCUZZ" package --target web --out-dir "$web_tmp/web-post output" examples/web-post
  node crates/embedder-web/test.cjs "$web_tmp/web-post output/package/web" '' web-post
  "$SCUZZ" check examples/web-bytes
  env -u SCUZZ_WEB_BYTES -u SCUZZ_TESTRT SCUZZ_SKIA=sk_sw "$SCUZZ" run examples/web-bytes > "$web_tmp/web-bytes-run.out"
  if [ "$(tail -n 1 "$web_tmp/web-bytes-run.out")" != "web-bytes:missing" ]; then
    echo "empty URL must not call a live host: $(cat "$web_tmp/web-bytes-run.out")" >&2
    exit 1
  fi
  bytes_sim="$(env -u SCUZZ_WEB_BYTES -u SCUZZ_NET_LIVE -u SCUZZ_UI_SERVE SCUZZ_TESTRT=1 examples/web-bytes/build/web-bytes)"
  if [ "$bytes_sim" != "sim:rejected" ]; then
    echo "simulation must reject a live external host: $bytes_sim" >&2
    exit 1
  fi
  "$SCUZZ" package --target web --out-dir "$web_tmp/web-bytes output" examples/web-bytes
  node crates/embedder-web/test.cjs "$web_tmp/web-bytes output/package/web" '' web-bytes
  "$SCUZZ" check examples/web-file
  env -u SCUZZ_WEB_FILE -u SCUZZ_TESTRT SCUZZ_SKIA=sk_sw "$SCUZZ" run examples/web-file > "$web_tmp/web-file-run.out"
  if [ "$(tail -n 1 "$web_tmp/web-file-run.out")" != "web-file:fffe80" ]; then
    echo "native run must not use the browser store: $(cat "$web_tmp/web-file-run.out")" >&2
    exit 1
  fi
  file_sim="$(env -u SCUZZ_WEB_FILE -u SCUZZ_NET_LIVE -u SCUZZ_UI_SERVE SCUZZ_TESTRT=1 examples/web-file/build/web-file)"
  if [ "$file_sim" != "sim:fffe80" ]; then
    echo "simulation must rename and delete the same file bytes: $file_sim" >&2
    exit 1
  fi
  "$SCUZZ" package --target web --out-dir "$web_tmp/web-file output" examples/web-file
  node crates/embedder-web/test.cjs "$web_tmp/web-file output/package/web" '' web-file
  "$SCUZZ" check examples/docs
  "$SCUZZ" package --target web --out-dir "$web_tmp/docs output" examples/docs
  mkdir -p "$web_tmp/sdk/crates/embedder-web"
  cat > "$web_tmp/sdk/crates/embedder-web/build.sh" <<'SH'
echo 'web compiler failed' >&2
exit 23
SH
  if SCUZZ_HOME="$web_tmp/sdk" "$SCUZZ" package --target web \
      --out-dir "$web_tmp/failed output" examples/docs > "$web_tmp/failure.log" 2>&1; then
    echo 'web must report a failed compiler process' >&2
    exit 1
  fi
  grep -q 'web compiler failed' "$web_tmp/failure.log"
  grep -q 'web package failed with exit code 23' "$web_tmp/failure.log"
  node crates/embedder-web/test.cjs "$web_tmp/docs output/package/web"
  "$SCUZZ" check examples/layout
  "$SCUZZ" package --target web --out-dir "$web_tmp/layout output" examples/layout
  node crates/embedder-web/test.cjs "$web_tmp/layout output/package/web" '' layout
  "$SCUZZ" check examples/list
  "$SCUZZ" package --target web --out-dir "$web_tmp/list output" examples/list
  node crates/embedder-web/test.cjs "$web_tmp/list output/package/web" '' list
  "$SCUZZ" check examples/controls
  "$SCUZZ" package --target web --out-dir "$web_tmp/controls output" examples/controls
  node crates/embedder-web/test.cjs "$web_tmp/controls output/package/web" '' controls
  node crates/embedder-web/test.cjs "$web_tmp/controls output/package/web" '' progress

  python3 - "$web_tmp/range-boundary" <<'PY_RANGE'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / 'src').mkdir(parents=True)
(root / 'scuzz.toml').write_text('[package]\nname="range-boundary"\n[ui]\ndefault_runtime="headless"\n')
(root / 'src/Main.scuzz').write_text('''@main def main: IO[Unit] =
  for {
    negative = Signal.make(-9223372036854775807)
    full = Signal.make(0)
    negativeText = Signal.map(negative, n => Str.fromInt(n))
    fullText = Signal.map(full, n => Str.fromInt(n))
    _ <- Ui.run(_ => View.column([View.slider(negative, "Negative", -9223372036854775808, -9223372036854775798, 1), View.bindText(negativeText), View.slider(full, "Full", -9223372036854775808, 9223372036854775807, 1), View.bindText(fullText)]))
  } yield ()
''')
PY_RANGE
  "$SCUZZ" fmt "$web_tmp/range-boundary"
  "$SCUZZ" package --target web --out-dir "$web_tmp/range-boundary output" "$web_tmp/range-boundary"
  node crates/embedder-web/test.cjs "$web_tmp/range-boundary output/package/web" '' range-boundary
  "$SCUZZ" check examples/shaping
  "$SCUZZ" package --target web --out-dir "$web_tmp/shaping output" examples/shaping
  node crates/embedder-web/test.cjs "$web_tmp/shaping output/package/web" '' shaping
  "$SCUZZ" check examples/tooltips
  "$SCUZZ" package --target web --out-dir "$web_tmp/tooltips output" examples/tooltips
  node crates/embedder-web/test.cjs "$web_tmp/tooltips output/package/web" '' tooltips
  "$SCUZZ" check examples/inline
  "$SCUZZ" package --target web --out-dir "$web_tmp/inline output" examples/inline
  node crates/embedder-web/test.cjs "$web_tmp/inline output/package/web" '' inline
  "$SCUZZ" check examples/disclosure
  "$SCUZZ" package --target web --out-dir "$web_tmp/disclosure output" examples/disclosure
  node crates/embedder-web/test.cjs "$web_tmp/disclosure output/package/web" '' disclosure
  "$SCUZZ" check examples/motion
  "$SCUZZ" package --target web --out-dir "$web_tmp/motion output" examples/motion
  node crates/embedder-web/test.cjs "$web_tmp/motion output/package/web" '' motion
  node crates/embedder-web/test.cjs "$web_tmp/motion output/package/web" '' size-motion
  node crates/embedder-web/test.cjs "$web_tmp/motion output/package/web" '' content-motion
  node crates/embedder-web/test.cjs "$web_tmp/motion output/package/web" '' position-motion
  node crates/embedder-web/test.cjs "$web_tmp/motion output/package/web" '' scale-motion
  node crates/embedder-web/test.cjs "$web_tmp/motion output/package/web" '' rotation-motion
  python3 - "$web_tmp/size limit" <<'PY_SIZE_LIMIT'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / 'src').mkdir(parents=True)
(root / 'scuzz.toml').write_text('[package]\nname="size-limit"\n[ui]\ndefault_runtime="headless"\n')
(root / 'src/Main.scuzz').write_text('''@main def main: IO[Unit] =
  for {
    width = Signal.make(9223372036854775807)
    height = Signal.make(9223372036854775807)
    _ <- Ui.run(_ => View.unconstrainedBox(View.animatedSize(width, height, 8, View.background(Color.rgb(255, 0, 0), View.text("")))))
  } yield ()
''')
PY_SIZE_LIMIT
  "$SCUZZ" fmt "$web_tmp/size limit"
  "$SCUZZ" package --target web --out-dir "$web_tmp/size limit output" "$web_tmp/size limit"
  node crates/embedder-web/test.cjs "$web_tmp/size limit output/package/web" '' size-limit
  python3 - "$web_tmp/position limit" <<'PY_POSITION_LIMIT'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / 'src').mkdir(parents=True)
(root / 'scuzz.toml').write_text('[package]\nname="position-limit"\n[ui]\ndefault_runtime="headless"\n')
(root / 'src/Main.scuzz').write_text('''def minimum(x: Signal[Int], y: Signal[Int]): Unit =
  for {
    _ = Signal.set(x, -9223372036854775808)
  } yield Signal.set(y, -9223372036854775808)

@main def main: IO[Unit] =
  for {
    rangeX = Signal.makeN("rangeX", 9223372036854775807)
    rangeY = Signal.makeN("rangeY", 9223372036854775807)
    sourceX = Signal.map(rangeX, n => s"X: $n")
    sourceY = Signal.map(rangeY, n => s"Y: $n")
    _ <- Ui.run(_ => View.theme(Theme.metrics(Theme.light(), 14, 6, 0, 0, 40), View.column([View.sized(64, 32, View.clip(View.stack([View.sized(64, 32, View.background(Color.rgb(255, 255, 255), View.text(""))), View.animatedPosition(rangeX, rangeY, 4, View.sized(40, 30, View.background(Color.rgb(255, 0, 0), View.text(""))))]))), View.button("Minimum", _ => minimum(rangeX, rangeY)), View.bindText(sourceX), View.bindText(sourceY)])))
  } yield ()
''')
PY_POSITION_LIMIT
  "$SCUZZ" fmt "$web_tmp/position limit"
  "$SCUZZ" package --target web --out-dir "$web_tmp/position limit output" "$web_tmp/position limit"
  node crates/embedder-web/test.cjs "$web_tmp/position limit output/package/web" '' position-limit
  python3 - "$web_tmp/scale limit" "$web_tmp/scale input" "$web_tmp/scale glyph" <<'PY_SCALE_FIXTURES'
import pathlib, sys
fixtures = [
    (sys.argv[1], 'scale-limit', '''def scene(label: String, child: View): View =
  View.semantics(label, View.sized(64, 32, View.clip(View.stack([View.sized(64, 32, View.background(Color.rgb(255, 255, 255), View.text(""))), child]))))

def red(): View =
  View.sized(40, 30, View.background(Color.rgb(255, 0, 0), View.text("")))

@main def main: IO[Unit] =
  for {
    value = Signal.make(9223372036854775807)
    raw = Signal.map(value, n => s"Raw scale: $n")
    _ <- Ui.run(_ => View.theme(Theme.metrics(Theme.light(), 14, 6, 0, 0, 40), View.column([View.button("Minimum scale", _ => Signal.set(value, -9223372036854775808)), View.button("Normal scale", _ => Signal.set(value, 100)), View.button("Maximum scale", _ => Signal.set(value, 9223372036854775807)), View.bindText(raw), scene("Animated scale scene", View.animatedScale(value, 8, red())), scene("Static scale scene", View.scale(9223372036854775807, red())), scene("Zero scale scene", View.scale(-9223372036854775808, red()))])))
  } yield ()
'''),
    (sys.argv[2], 'scale-input', '''def panel(name: Signal[String], selected: Signal[Int], options: Signal[List[String]], count: Signal[Int]): View =
  View.column([View.textField(name, "Scaled field"), View.select(selected, "Scaled choices", options), View.tooltip("Scaled action help", View.sized(120, 40, View.button("Scaled action", _ => Signal.set(count, Signal.get(count) + 1))))])

def scene(value: Signal[Int], child: View): View =
  View.semantics("Scale input scene", View.sized(320, 240, View.clip(View.stack([View.sized(320, 240, View.background(Color.rgb(255, 255, 255), View.text(""))), View.positioned(100, 60, View.animatedScale(value, 8, View.semantics("Scale input bounds", View.sized(120, 120, child))))]))))

@main def main: IO[Unit] =
  for {
    value = Signal.make(200)
    name = Signal.make("Scaled input")
    selected = Signal.make(0)
    options = Signal.make(["First", "Second", "Third"])
    count = Signal.make(0)
    countText = Signal.map(count, n => s"Action count: $n")
    _ <- Ui.run(_ => View.theme(Theme.metrics(Theme.light(), 14, 6, 0, 0, 40), View.column([View.button("Large scale", _ => Signal.set(value, 400)), View.button("Double scale", _ => Signal.set(value, 200)), View.bindText(countText), View.padding(20, scene(value, panel(name, selected, options, count)))])))
  } yield ()
'''),
    (sys.argv[3], 'scale-glyph', '''@main def main: IO[Unit] =
  for {
    value = Signal.make(100)
    _ <- Ui.run(_ => View.theme(Theme.metrics(Theme.light(), 14, 6, 0, 0, 40), View.column([View.wrap([View.button("Normal", _ => Signal.set(value, 100)), View.button("Fraction", _ => Signal.set(value, 113)), View.button("Double", _ => Signal.set(value, 200)), View.button("Quad", _ => Signal.set(value, 400)), View.button("Huge", _ => Signal.set(value, 100000)), View.button("Maximum", _ => Signal.set(value, 9223372036854775807))]), View.semantics("Glyph scene", View.sized(300, 160, View.clip(View.stack([View.sized(300, 160, View.background(Color.rgb(255, 255, 255), View.text(""))), View.positioned(130, 70, View.animatedScale(value, 8, View.sized(40, 20, View.textColor(Color.rgb(0, 0, 0), View.text("HHHH")))))]))))])))
  } yield ()
'''),
 ]
for destination, name, source in fixtures:
    root = pathlib.Path(destination)
    (root / 'src').mkdir(parents=True)
    (root / 'scuzz.toml').write_text(f'[package]\nname="{name}"\n[ui]\ndefault_runtime="headless"\n')
    (root / 'src/Main.scuzz').write_text(source)
PY_SCALE_FIXTURES
  for mode in limit input glyph; do
    "$SCUZZ" fmt "$web_tmp/scale $mode"
    "$SCUZZ" package --target web --out-dir "$web_tmp/scale $mode output" "$web_tmp/scale $mode"
    node crates/embedder-web/test.cjs "$web_tmp/scale $mode output/package/web" '' "scale-$mode"
  done
  python3 - "$web_tmp/motion Unicode" <<'PY_MOTION_UTF8'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / 'src').mkdir(parents=True)
(root / 'scuzz.toml').write_text('[package]\nname="motion-unicode"\n[ui]\ndefault_runtime="headless"\nheadless_size=[640,160]\n')
label = 'a' * 62 + '中文'
(root / 'src/Main.scuzz').write_text('@main def main: IO[Unit] =\n  for {\n    value = Signal.make(50)\n    _ <- Ui.run(_ => View.animatedOpacity(value, 8, View.text("' + label + '")))\n  } yield ()\n')
PY_MOTION_UTF8
  "$SCUZZ" run --target headless --exec '' --dump "$web_tmp/motion Unicode/dump.json" "$web_tmp/motion Unicode"
  python3 - "$web_tmp/motion Unicode/dump.json" <<'PY_MOTION_UTF8'
import json, pathlib, sys
value = json.loads(pathlib.Path(sys.argv[1]).read_text())
prefix = 'a' * 62
assert value['views'][0] == 'opacity:' + prefix + '=50', value
assert 'target:opacity:' + prefix + '=50' in value['views'], value
assert 'pumps:opacity:' + prefix + '=0' in value['views'], value
assert 'text:' + prefix + '中文' in value['views'], value
print('Motion Unicode: native JSON preserves complete UTF-8 characters', flush=True)
PY_MOTION_UTF8
  "$SCUZZ" package --target web --out-dir "$web_tmp/motion Unicode output" "$web_tmp/motion Unicode"
  node crates/embedder-web/test.cjs "$web_tmp/motion Unicode output/package/web" '' motion-unicode
  "$SCUZZ" check examples/select
  "$SCUZZ" package --target web --out-dir "$web_tmp/select output" examples/select
  node crates/embedder-web/test.cjs "$web_tmp/select output/package/web" '' select
  "$SCUZZ" check examples/choices
  "$SCUZZ" package --target web --out-dir "$web_tmp/choices output" examples/choices
  node crates/embedder-web/test.cjs "$web_tmp/choices output/package/web" '' choices
  "$SCUZZ" check examples/split
  "$SCUZZ" package --target web --out-dir "$web_tmp/split output" examples/split
  node crates/embedder-web/test.cjs "$web_tmp/split output/package/web" '' split
  "$SCUZZ" check examples/themes
  "$SCUZZ" package --target web --out-dir "$web_tmp/themes output" examples/themes
  node crates/embedder-web/test.cjs "$web_tmp/themes output/package/web" '' themes
  "$SCUZZ" check examples/text
  "$SCUZZ" package --target web --out-dir "$web_tmp/text output" examples/text
  node crates/embedder-web/test.cjs "$web_tmp/text output/package/web" '' text
  "$SCUZZ" check examples/measured
  "$SCUZZ" package --target web --out-dir "$web_tmp/measured output" examples/measured
  node crates/embedder-web/test.cjs "$web_tmp/measured output/package/web" '' measured
  "$SCUZZ" fuzz --iterations 0 examples/docs
  if "$SCUZZ" package --target web examples/hello; then
    echo 'web must reject a package without [ui]' >&2
    exit 1
  fi
  "$SCUZZ" check examples/web-hot
  prove_web_hot
)

slice_pr() {
  maybe_wipe
  export CI=1
  slice_macos_smoke
  slice_oracles
  slice_kernel
  slice_ui
  slice_fuzz
  slice_delta
}

slice_linux_headless() {
  maybe_wipe
  export CI=1
  slice_install_dry
  slice_runtime
  slice_asan
  slice_ubsan
  slice_skia
  slice_embedders
  slice_oracles
  slice_kernel
  slice_package
  slice_ui
  slice_gpu
  slice_differential
  slice_fuzz
  slice_delta
  slice_new_ui
  slice_desktop
  slice_mobile
}

SLICE="${1:-pr}"
case "$SLICE" in
  -h|--help|help) slice_help ;;
  pr) slice_pr ;;
  linux-headless) slice_linux_headless ;;
  macos-smoke) slice_macos_smoke ;;
  macos-hello) slice_macos_hello ;;
  install-dry) slice_install_dry ;;
  fetch-skia) prove_fetch_skia_retry ;;
  runtime) slice_runtime ;;
  asan) slice_asan ;;
  ubsan) slice_ubsan ;;
  skia) slice_skia ;;
  embedders) slice_embedders ;;
  hello) slice_hello ;;
  tyck) slice_tyck ;;
  kits) slice_kits ;;
  codegen) slice_codegen ;;
  compiler-cases) slice_compiler_cases ;;
  tyck-replay) slice_tyck_replay ;;
  codegen-replay) slice_codegen_replay ;;
  hello-outdir) slice_hello_outdir ;;
  fixedpoint) slice_fixedpoint ;;
  kernel) slice_kernel ;;
  package) slice_package ;;
  ui) slice_ui ;;
  ui-test) slice_ui_test ;;
  gpu) slice_gpu ;;
  differential) slice_differential ;;
  fuzz) slice_fuzz ;;
  delta) slice_delta ;;
  new-ui) slice_new_ui ;;
  desktop) slice_desktop ;;
  mobile) slice_mobile ;;
  ios) slice_ios ;;
  macos-app) slice_macos_app ;;
  web) slice_web ;;
  oracles) slice_oracles ;;
  *)
    echo "unknown slice: $SLICE"
    echo "./scripts/ci.sh --help"
    exit 1
    ;;
esac
