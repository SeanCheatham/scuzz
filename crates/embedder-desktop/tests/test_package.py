#!/usr/bin/env python3
"""Prove host watch controls, a relocated macOS bundle, and Finder launch."""

import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import uuid

cli = str(Path(sys.argv[1]).resolve())
name = "macosproof" + uuid.uuid4().hex[:8]

def descendants(pid):
    children = subprocess.run(["pgrep", "-P", str(pid)], text=True,
                              capture_output=True).stdout.split()
    return children + [nested for child in children for nested in descendants(child)]

def workers(pid):
    return [child for child in descendants(pid) if Path(subprocess.run(
        ["ps", "-o", "comm=", "-p", child], text=True,
        capture_output=True).stdout.strip()).name == name]

def wait_for(check, label, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check(): return
        time.sleep(0.1)
    raise AssertionError("timeout: " + label)

def worker_gone(pid):
    return subprocess.run(["ps", "-p", str(pid)], capture_output=True).returncode != 0

def read_text_safe(path):
    try:
        return path.read_text()
    except OSError:
        return ""

def write_atomic(path, content):
    tmp = path.with_name(path.name + ".tmp." + uuid.uuid4().hex[:8])
    tmp.write_text(content)
    os.replace(tmp, path)

def wait_quiet_log(path, quiet_seconds=0.6, timeout=30):
    deadline = time.monotonic() + timeout
    last = read_text_safe(path)
    since = time.monotonic()
    while time.monotonic() < deadline:
        current = read_text_safe(path)
        if current != last:
            last = current
            since = time.monotonic()
        elif time.monotonic() - since >= quiet_seconds:
            return
        time.sleep(0.05)
    raise AssertionError("log did not settle:\n" + last)

with tempfile.TemporaryDirectory(prefix="scuzz-macos-") as temp:
    root = Path(temp) / "author's project, with spaces"
    root.mkdir()
    toolchain = root / "toolchain, with spaces"
    toolchain.symlink_to(Path(os.environ.get("SCUZZ_HOME") or
                             Path(__file__).resolve().parents[3]).resolve(),
                        target_is_directory=True)
    author_env = dict(os.environ, SCUZZ_HOME=str(toolchain))
    subprocess.run([cli, "new", name, "--ui", "--path", str(root)], check=True)
    source = root / name
    manifest = source / "scuzz.toml"
    text = manifest.read_text().replace('version = "0.1.0"', 'version = "1.2.3"')
    text = re.sub(r"headless_size\s*=\s*\[[^]]+\]", "headless_size = [480, 320]", text)
    manifest.write_text(text)
    subprocess.run([cli, "package", "--target", "macos", "--out-dir", "native output",
                    str(source)], env=author_env, check=True)
    subprocess.run([cli, "run", "--target", "headless", "--exec", "", "--out-dir", "native output",
                    str(source)], env=author_env, check=True, timeout=30)
    assert (source / "native output" / "snapshot.png").is_file()
    # A source edit keeps the running worker and its Signal state.
    watch_env = {key: value for key, value in author_env.items()
                 if key != "SCUZZ_LIVE_FRAMES"}
    debug = source / "native output" / "debug.json"
    inject = source / "native output" / "inject.json"
    debug.unlink(missing_ok=True)
    inject.unlink(missing_ok=True)
    with (root / "watch.log").open("w") as output:
        watch = subprocess.Popen([cli, "run", "--watch", "--target", "headless", "--out-dir",
                                  "native output", str(source)], env=watch_env,
                                 stdout=output, stderr=subprocess.STDOUT,
                                 start_new_session=True, stdin=subprocess.PIPE, text=True)
        try:
            worker = None
            for expected in ("Counter", "count = 1", "Updated counter"):
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline:
                    assert watch.poll() is None, read_text_safe(root / "watch.log")
                    if expected in read_text_safe(debug):
                        break
                    time.sleep(0.1)
                else:
                    raise AssertionError("watch does not show " + expected + "\n" +
                                         read_text_safe(root / "watch.log"))
                active = workers(watch.pid)
                assert len(active) == 1, "one running UI worker is required"
                if worker is None:
                    worker = active[0]
                assert active[0] == worker, "a View reload replaces the worker"
                if expected == "Counter":
                    write_atomic(inject, json.dumps({"v": 1, "kind": "inject", "events": [
                        {"op": "tap", "id": "iconleading:+1"}]}))
                elif expected == "count = 1":
                    main = source / "src" / "Main.scuzz"
                    write_atomic(main, main.read_text().replace('"Counter"', '"Updated counter"'))
                else:
                    assert "count = 1" in read_text_safe(debug), "reload resets the Signal"
            main = source / "src" / "Main.scuzz"
            stable = main.read_text()
            def await_log(message):
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline:
                    assert watch.poll() is None, read_text_safe(root / "watch.log")
                    if message in read_text_safe(root / "watch.log"):
                        return
                    time.sleep(0.1)
                raise AssertionError("watch does not report " + message)
            write_atomic(main, "invalid source")
            await_log("Build fails. Fix the source and retry.")
            wait_quiet_log(root / "watch.log")
            assert "count = 1" in read_text_safe(debug)
            write_atomic(main, stable.replace("count = Signal.make(0)",
                                              "extra = 42\n    count = Signal.make(0)").replace(
                                                  '"Updated counter"', '"Unsafe counter"'))
            await_log("Restart the app.")
            wait_quiet_log(root / "watch.log")
            assert "Updated counter" in read_text_safe(debug) and "Unsafe counter" not in read_text_safe(debug)
            write_atomic(main, stable.replace('"Updated counter"', '"Recovered counter"'))
            deadline = time.monotonic() + 60
            while "Recovered counter" not in read_text_safe(debug):
                assert watch.poll() is None and time.monotonic() < deadline, read_text_safe(root / "watch.log")
                time.sleep(0.1)
            assert "count = 1" in read_text_safe(debug)
            assert subprocess.run(["ps", "-p", worker], capture_output=True).returncode == 0
            watch.stdin.write("r\n")
            watch.stdin.flush()
            wait_for(lambda: "count = 0" in read_text_safe(debug) and
                     workers(watch.pid) and workers(watch.pid)[0] != worker, "manual restart")
            wait_for(lambda: worker_gone(worker), "old worker stops", 30)
            worker = workers(watch.pid)[0]
            write_atomic(main, main.read_text().replace('"Recovered counter"', '"Restarted counter"'))
            wait_for(lambda: "Restarted counter" in read_text_safe(debug), "reload after restart")
            assert "count = 0" in read_text_safe(debug) and workers(watch.pid)[0] == worker
            watch.stdin.write("q\n")
            watch.stdin.flush()
            assert watch.wait(timeout=30) == 0, "quit fails"
            wait_for(lambda: worker_gone(worker), "quit stops worker", 30)
        finally:
            if watch.poll() is None:
                watch.send_signal(signal.SIGINT)
                watch.wait(timeout=30)
    # Native Desktop sessions also stop when the owner process ends.
    desktop_stable = main.read_text()
    write_atomic(manifest, manifest.read_text().replace('default_runtime = "headless"',
                                                        'default_runtime = "desktop"'))
    for mode in ("interrupt", "terminate", "window"):
        debug.unlink(missing_ok=True)
        inject.unlink(missing_ok=True)
        write_atomic(main, desktop_stable)
        mode_log = root / (mode + ".log")
        with mode_log.open("w") as output:
            watch = subprocess.Popen([cli, "run", "--watch", "--out-dir", "native output", str(source)],
                                     env=watch_env, stdin=subprocess.PIPE, stdout=output,
                                     stderr=subprocess.STDOUT, text=True)
            try:
                wait_for(lambda: '"runtime":"desktop"' in read_text_safe(debug) and
                         "window " in read_text_safe(mode_log) and
                         workers(watch.pid), "native " + mode)
                worker = workers(watch.pid)[0]
                if mode == "window":
                    write_atomic(main, "invalid source")
                    wait_for(lambda: "Build fails. Fix the source and retry." in
                             read_text_safe(mode_log), "failed build before window close")
                    wait_quiet_log(mode_log)
                    assert workers(watch.pid) == [worker], "failed build replaced desktop worker"
                    write_atomic(inject, json.dumps(
                        {"v": 1, "kind": "inject", "events": [{"op": "quit"}]}))
                else:
                    watch.send_signal(signal.SIGINT if mode == "interrupt" else signal.SIGTERM)
                try:
                    code = watch.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    raise AssertionError("session stays up\n" + read_text_safe(mode_log))
                expected = {"window": (0,), "interrupt": (-signal.SIGINT, 130),
                            "terminate": (-signal.SIGTERM, 128 + signal.SIGTERM)}
                assert code in expected[mode], "unexpected session exit: " + str(code)
                wait_for(lambda: worker_gone(worker), "native owner cleanup", 30)
            finally:
                if watch.poll() is None:
                    watch.send_signal(signal.SIGINT)
                    watch.wait(timeout=30)
    write_atomic(main, desktop_stable)
    io_name = "ioproof" + uuid.uuid4().hex[:8]
    subprocess.run([cli, "new", io_name, "--path", str(root)], check=True)
    io_source = root / io_name
    io_run = subprocess.run([cli, "run", "--out-dir", "native output", str(io_source)],
                            env=author_env, text=True, capture_output=True,
                            check=True, timeout=30)
    assert "Hello" in io_run.stdout, io_run.stdout
    subprocess.run([cli, "package", "--target", "macos", "--out-dir", "native output",
                    str(io_source)], env=author_env, check=True, timeout=30)
    io_exe = io_source / "native output" / "package" / "host" / io_name
    subprocess.run([str(io_exe)], capture_output=True, check=True, timeout=30)
    packaged = source / "native output" / "package" / "host" / (name + ".app")
    fonts = json.loads((toolchain / "third_party/fonts/PIN").read_text())
    expected_licenses = [
        *(toolchain / "third_party/fonts" / (font["name"] + "-LICENSE") for font in fonts),
        toolchain / "third_party/skia/SheenBidi-LICENSE",
        toolchain / "crates/ffi-skia/build/harfbuzz/HarfBuzz-LICENSE",
    ]
    for licenses in (
        packaged / "Contents/Resources/licenses",
        io_source / "native output" / "package" / "host" / "licenses",
    ):
        assert {item.name for item in licenses.iterdir()} == {item.name for item in expected_licenses}
        for license_file in expected_licenses:
            assert (licenses / license_file.name).read_bytes() == license_file.read_bytes()
    packager = Path(__file__).resolve().parents[1] / "package_macos.py"
    failed = subprocess.run([sys.executable, str(packager), str(root / "missing"),
                             str(packaged.parent), name, "1.2.3", "dev.scuzz." + name,
                             "480", "320", "1"], capture_output=True, text=True)
    assert failed.returncode != 0, "missing executable is accepted"
    assert packaged.is_dir(), "a failed package removes the working bundle"
    moved = root / "directory with spaces" / "Renamed app.app"
    moved.parent.mkdir()
    shutil.move(str(packaged), moved)
    info = plistlib.loads((moved / "Contents" / "Info.plist").read_bytes())
    assert info["CFBundleIdentifier"] == "dev.scuzz." + name
    assert info["CFBundleExecutable"] == name
    assert info["CFBundleShortVersionString"] == "1.2.3"
    subprocess.run(["codesign", "--verify", "--deep", "--strict", str(moved)], check=True)
    binaries = [moved / "Contents" / "MacOS" / name]
    private = list((moved / "Contents" / "Frameworks").glob("*.dylib"))
    assert private, "private libraries are missing"
    for binary in binaries + private:
        loads = subprocess.check_output(["otool", "-L", str(binary)], text=True)
        for row in loads.splitlines()[1:]:
            dependency = row.strip().split(" (compatibility version", 1)[0]
            assert dependency.startswith(("/System/Library/", "/usr/lib/", "@")), loads
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("SCUZZ_UI_") and key != "SCUZZ_LIVE_FRAMES"}
    env.update(SCUZZ_LIVE_FRAMES="2", SCUZZ_UI_DEBUG_DUMP=str(root / "direct.json"),
               DYLD_PRINT_LIBRARIES="1")
    direct = subprocess.run([str(binaries[0])], env=env, cwd=moved.parent,
                            text=True, capture_output=True, timeout=30)
    assert direct.returncode == 0, direct.stdout + direct.stderr
    assert "desktop embedder" in direct.stderr, direct.stderr
    assert "/opt/homebrew/" not in direct.stderr and "/usr/local/opt/" not in direct.stderr
    for library in private:
        assert library.name in direct.stderr, "bundled library is not loaded"
    dump = json.loads((root / "direct.json").read_text())
    assert dump["session"]["runtime"] == "desktop" and dump["session"]["width"] == 480
    assert dump["session"]["height"] == 320
    env.update(SCUZZ_UI_RUNTIME="headless", SCUZZ_UI_DEBUG_DUMP=str(root / "headless.json"))
    subprocess.run([str(binaries[0])], env=env, cwd=moved.parent,
                   capture_output=True, text=True, check=True, timeout=30)
    dump = json.loads((root / "headless.json").read_text())
    assert dump["session"]["runtime"] == "headless", "explicit runtime is ignored"
    # LaunchServices follows CFBundleExecutable after the bundle is renamed.
    subprocess.run(["open", "-n", "-W", "-a", str(moved),
                    "--env", "SCUZZ_LIVE_FRAMES=2", "--env",
                    "SCUZZ_UI_DEBUG_DUMP=" + str(root / "finder.json")],
                   check=True, timeout=30)
    dump = json.loads((root / "finder.json").read_text())
    assert dump["session"]["runtime"] == "desktop" and dump["session"]["width"] == 480
    print("macOS app bundle proof ok", flush=True)
