"""Create two tools through the live OS UI on Kimi where the second tool discovers and reads the first tool shared Store key without naming it, then verify tool selection, shared data card, and session 2 restore."""
import json
import os
import subprocess
import sys
import time
import shutil
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from os_kimi_session import SessionRunner, wait_for, descendants, set_os_draft

root = Path(__file__).resolve().parent.parent
cli = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else root / "examples/cli/build/cli"
shared = root / "build/two-shared-ui-test.json"
store = root / ".scuzz/store.json"
catalog = root / ".scuzz/os/tools.json"
undo = root / ".scuzz/os/undo.json"

def read_json(p):
    return p.read_bytes() if p.exists() else None

backups = {p: read_json(p) for p in (store, catalog, undo)}
tools_root = root / ".scuzz/os/tools"
base_dirs = {p.resolve() for p in tools_root.iterdir() if p.is_dir()} if tools_root.is_dir() else set()

env = dict(os.environ, SCUZZ=str(cli), SCUZZ_EXECUTABLE=str(cli), SCUZZ_HOME=str(root), SCUZZ_OS_SHARED_STORE=str(shared))

runner = SessionRunner(root, cli)
runner.env = env

def exec_os(*args, wait=1.0):
    r = subprocess.run([str(cli), "exec", "--out-dir", str(runner.bdir), str(runner.pkg), *args], cwd=root, env=env, capture_output=True, text=True, timeout=40)
    if r.returncode != 0:
        raise RuntimeError(f"os exec {args} failed: {r.stdout} {r.stderr}")
    time.sleep(wait)

def tap_label(label, wait=1.0):
    d = runner.read() or {}
    t = next((t for t in d.get("taps", []) if t.get("label") == label), None)
    if t is None:
        raise RuntimeError(f"no tap label {label!r}: {[x.get('label') for x in d.get('taps', [])]}")
    exec_os("tap", str(t["i"]), wait=wait)

def headless_labels(tool_dir, events=None):
    cmd = [str(cli), "run", "--target", "headless", "--exec", json.dumps({"v":1,"kind":"inject","events":events or [{"op":"pump","k":2}]}), "--dump", "build/ui-proof-dump.json", "."]
    e = dict(env)
    e.pop("SCUZZ_UI_RUNTIME", None)
    r = subprocess.run(cmd, cwd=tool_dir, env=e, capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        raise RuntimeError(f"tool headless failed: {r.stderr[-300:]} {r.stdout[-300:]}")
    d = json.loads((Path(tool_dir) / "build/ui-proof-dump.json").read_text())
    out = []
    def w(ns):
        for n in ns:
            if n.get("label"): out.append(str(n["label"]))
            w(n.get("children", []))
    w(d.get("a11y", []))
    return out, d

started = time.time()
try:
    shared.parent.mkdir(parents=True, exist_ok=True)
    shared.write_text('{"notes.items":"FromSeed"}')
    prev = json.loads(store.read_text()) if store.exists() else {}
    prev["os.provider"] = "1"
    prev["os.turns"] = '{"turns":[]}'
    store.write_text(json.dumps(prev))
    for p in (catalog, undo):
        if p.exists(): p.unlink()

    runner.start()
    assert runner.sig("provider") == 1

    draft_a = "A simple notes list tool with a text field (hint Note) and an Add note button labeled exactly Add note. Save notes as newline-joined strings under shared workspace Store key notes.items using Store.getShared and Store.setShared, and list every saved note. Load notes from shared Store on startup. Keep it small."
    set_os_draft(runner, draft_a)
    assert runner.sig("draft") == draft_a
    exec_os("tap", "id:iconleading:Create tool", wait=1.0)
    assert wait_for(lambda: runner.sig("stage") != 1, 300.0), f"A gen timeout: {runner.sig('diagnostic')}"
    assert runner.sig("stage") == 2, f"A failed gate: {runner.sig('diagnostic')}"
    exec_os("tap", "id:button:Accept", wait=2.0)
    assert runner.sig("stage") == 3 and runner.sig("savedCount") == 1
    a_id = runner.sig("selectedId")
    a_dir = Path(runner.sig("acceptedDir"))
    if not a_dir.is_absolute(): a_dir = root / a_dir
    print(f"Tool A accepted: {runner.sig('summary')!r}", flush=True)

    # Type a note into Tool A via Headless and tap Add note -> writes shared file
    la, da = headless_labels(a_dir)
    fi = da["fields"][0]["i"]
    bi = next(t["i"] for t in da["taps"] if "Add" in t["label"])
    _, _ = headless_labels(a_dir, [
        {"op":"select","i":fi,"start":0,"end":99},{"op":"type","i":fi,"value":"WrittenByA"},
        {"op":"tap","i":bi}, {"op":"pump","k":4}
    ])
    sraw = shared.read_text()
    print("shared store after A:", sraw, flush=True)
    assert "WrittenByA" in sraw, "Tool A did not persist note to shared store file"

    # Create Tool B from draft with NO key name
    draft_b = "Build a small reader for the notes list already saved in this workspace's shared Store by our notes tool. Use the existing shared Store key and newline-joined value format shown in your shared data context. Show a label starting with Shared count: with the number of notes, list every saved note text on screen, and include a Refresh button labeled exactly Refresh that reloads from Store.getShared. Never modify or clear the shared data."
    set_os_draft(runner, draft_b)
    assert runner.sig("draft") == draft_b
    exec_os("tap", "id:iconleading:Create tool", wait=1.0)
    assert wait_for(lambda: runner.sig("stage") != 1, 300.0), f"B gen timeout: {runner.sig('diagnostic')}"
    assert runner.sig("stage") == 2, f"B failed gate: {runner.sig('diagnostic')}"
    assert "notes.items" in runner.sig("candidateSource"), "Tool B source did not discover notes.items from shared context"
    exec_os("tap", "id:button:Accept", wait=2.0)
    assert runner.sig("stage") == 3 and runner.sig("savedCount") == 2
    b_id = runner.sig("selectedId")
    b_dir = Path(runner.sig("acceptedDir"))
    if not b_dir.is_absolute(): b_dir = root / b_dir
    print(f"Tool B accepted: {runner.sig('summary')!r}; selected notes.items from digest", flush=True)

    lb, _ = headless_labels(b_dir)
    print("Tool B initial Headless labels:", [l for l in lb if "notes" in l.lower() or "Seed" in l or "Written" in l or "Shared" in l], flush=True)
    assert any("WrittenByA" in l for l in lb) and any("FromSeed" in l for l in lb), (
        f"Tool B did not display shared notes: {lb[:20]}"
    )

    # Select saved tools back and forth through live UI buttons (exercises savedRow wrap + preview load)
    # read summaries from Tool session via labels or signals
    d = runner.read()
    # select B already selected; find A summary from catalog file
    cat = json.loads(catalog.read_text())
    a_sum = next(t["summary"] for t in cat["tools"] if t["id"] == a_id)
    b_sum = next(t["summary"] for t in cat["tools"] if t["id"] == b_id)
    tap_label(a_sum, wait=1.5)
    assert runner.sig("selectedId") == a_id and runner.sig("stage") == 3
    tap_label(b_sum, wait=1.5)
    assert runner.sig("selectedId") == b_id and runner.sig("stage") == 3
    print("live UI saved-tool selection round-trip ok", flush=True)

    # Refresh shared workspace data card in OS UI and confirm notes.items value preview appears
    exec_os("tap", "id:outlined:Refresh data", wait=1.5)
    raw_ui = runner.read_text() if hasattr(runner, "read_text") else runner.dbg.read_text()
    assert "notes.items:" in raw_ui, "Shared workspace data card did not list notes.items after Refresh data"
    print("Shared workspace data card lists notes.items", flush=True)

    # Restart session 2 and verify both tools and shared data restore
    runner.stop()
    runner.start()
    assert runner.sig("savedCount") == 2 and runner.sig("selectedId") == b_id
    lb2, _ = headless_labels(b_dir)
    assert any("WrittenByA" in l for l in lb2), "Tool B lost shared note after OS session restart"
    print(f"OS_TWO_SHARED_UI_OK total={time.time() - started:.1f}s", flush=True)
finally:
    runner.stop()
    for p in tools_root.iterdir() if tools_root.is_dir() else []:
        if p.is_dir() and p.resolve() not in base_dirs:
            shutil.rmtree(p, ignore_errors=True)
    for p, content in backups.items():
        if content is None:
            if p.exists(): p.unlink()
        else:
            p.write_bytes(content)
    if shared.exists(): shared.unlink()
