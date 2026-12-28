"""Prove a two-tool shared workspace on Kimi: generate writer and reader in the live OS UI, open both tool windows from the Apps launcher, stop them, then run both tool binaries as concurrent Headless server windows and verify on-demand cross-window Refresh of a new item."""
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

root = Path(__file__).resolve().parent.parent
cli = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else root / "examples/cli/build/cli"
pkg = root / "examples/os"
bdir = pkg / "build"
ws = Path(f"/tmp/scuzz-live-workspace-{os.getpid()}")

WRITER_PROMPT = (
    "A shared wishlist writer. Users type one item name into a text field and tap an Add item button. "
    "Each added item is appended and saved into shared workspace Store data as a JSON list of records "
    "with a title field so other tools can read it. Show the saved item titles and an item count label."
)
READER_PROMPT = (
    "A shared wishlist summary reader that shows how many wishlist items exist in the workspace and lists "
    "their titles. Discover the existing shared workspace Store key and title field from the shared data "
    "summary without being given names. Include a Refresh button that reloads the items from shared Store "
    "so items added by another open tool appear without restarting."
)


def read_json(p: Path):
    try:
        return json.loads(p.read_text())
    except Exception:
        return None


def labels_of(d):
    out = []

    def w(ns):
        for n in ns or []:
            if n.get("label"):
                out.append(str(n["label"]))
            w(n.get("children", []))

    w((d or {}).get("a11y", []))
    return out


def write_atomic(p: Path, text: str):
    tmp = p.with_suffix(p.suffix + f".tmp{os.getpid()}")
    tmp.write_text(text)
    os.replace(tmp, p)


class OsClient:
    def __init__(self, cwd: Path, out_dir: Path, pkg_dir: Path, env: dict):
        self.cwd = cwd
        self.out_dir = out_dir
        self.pkg_dir = pkg_dir
        self.env = env
        self.dbg = out_dir / "debug.json"
        self.inj = out_dir / "inject.json"

    def sig(self, name, default=None):
        d = read_json(self.dbg) or {}
        for s in d.get("signals", []):
            if s.get("name") == name:
                return s.get("value")
        return default

    def data(self):
        return read_json(self.dbg)

    def send(self, events):
        prev = self.dbg.stat().st_mtime_ns if self.dbg.exists() else 0
        doc = json.dumps({"v": 1, "kind": "inject", "nonce": str(time.time_ns()), "events": events})
        write_atomic(self.inj, doc)
        deadline = time.time() + 20
        while time.time() < deadline:
            if self.dbg.exists() and self.dbg.stat().st_mtime_ns > prev:
                return self.data()
            time.sleep(0.15)
        raise RuntimeError(f"no fresh debug dump after inject {events}: {self.dbg}")

    def quit(self):
        write_atomic(self.inj, json.dumps({"v": 1, "kind": "inject", "nonce": str(time.time_ns()), "events": [{"op": "quit"}]}))

    def tap(self, label):
        taps = (self.data() or {}).get("taps", [])
        t = next((x for x in taps if x.get("label") == label), None)
        if t is None:
            raise RuntimeError(f"no tap label={label!r}: {[(x.get('i'), x.get('label')) for x in taps]}")
        return self.send([{"op": "tap", "i": t["i"]}, {"op": "pump", "k": 3}])

    def tap_label(self, label):
        return self.tap(label=label)

    def set_label_field_text(self, label, text):
        fields = (self.data() or {}).get("fields", [])
        f = next((x for x in fields if x.get("label") == label), None)
        if f is None:
            raise RuntimeError(f"field {label!r} not in {[x.get('label') for x in fields]}")
        self.send([
            {"op": "text", "i": f["i"], "value": text},
            {"op": "pump", "k": 2},
        ])

    def focus_role_and_type(self, roles, text):
        fields = (self.data() or {}).get("fields", [])
        if not fields:
            raise RuntimeError("no fields in debug.json")
        self.send([
            {"op": "type", "i": fields[0]["i"], "value": text},
            {"op": "pump", "k": 2},
        ])

    def wait_for(self, pred, timeout=30.0, desc="condition"):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            last = self.data()
            try:
                if pred(last, self):
                    return last
            except Exception:
                pass
            time.sleep(0.4)
        raise RuntimeError(f"timeout waiting for {desc}; stage={self.sig('stage')} diagnostic={self.sig('diagnostic')} labels={labels_of(last)[:25]}")


def catalog_tools():
    return (read_json(ws / ".scuzz/os/tools.json") or {}).get("tools", [])


def tool_procs():
    r = subprocess.run(["ps", "-axo", "pid,args"], capture_output=True, text=True, timeout=10)
    pids = set()
    for line in r.stdout.splitlines()[1:]:
        parts = line.strip().split(None, 1)
        if len(parts) == 2 and parts[1].strip().endswith("./build/tool"):
            pids.add(int(parts[0]))
    return pids


def gen_and_accept(os_client: OsClient, prompt: str, prior_ids: set):
    before = set(prior_ids)
    os_client.set_label_field_text("Message", prompt)
    os_client.wait_for(lambda d, c: (c.sig("draft") == prompt) or (prompt in str(d)), 20, "draft prompt in composer")
    os_client.tap("Create tool")
    t0 = time.time()
    os_client.wait_for(lambda d, c: c.sig("stage") is not None and c.sig("stage") != 1, 300, "candidate gate")
    if os_client.sig("stage") != 2:
        rej = (os_client.out_dir / "rejection.txt").read_text(errors="replace")[-2000:] if (os_client.out_dir / "rejection.txt").exists() else ""
        raise RuntimeError(f"candidate failed gate: diagnostic={os_client.sig('diagnostic')} rejection={rej}")
    print(f"generated candidate in {time.time() - t0:.1f}s: {os_client.sig('summary')}", flush=True)
    os_client.tap("Accept")
    os_client.wait_for(lambda d, c: c.sig("stage") == 3 and len([t for t in catalog_tools() if t.get("id") not in before]) == 1, 60, "accepted catalog entry")
    tools = [t for t in catalog_tools() if t.get("id") not in before]
    return tools[0]


def main():
    if not os.environ.get("KIMI_API_KEY"):
        raise RuntimeError("KIMI_API_KEY is required")
    if ws.exists():
        shutil.rmtree(ws)
    (ws / ".scuzz").mkdir(parents=True)
    (ws / ".scuzz/store.json").write_text(json.dumps({"os.provider": "1"}))

    for p in (bdir / "debug.json", bdir / "inject.json"):
        if p.exists():
            p.unlink()

    env = dict(os.environ, SCUZZ=str(cli), SCUZZ_EXECUTABLE=str(cli), SCUZZ_HOME=str(root))
    os_proc = subprocess.Popen([str(cli), "run", "--target", "headless", str(pkg)], cwd=str(ws), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
    os_client = OsClient(ws, bdir, pkg, env)
    children = []

    try:
        os_client.wait_for(lambda d, c: c.sig("count") is not None, 60, "OS startup")
        if os_client.sig("provider") != 1:
            raise RuntimeError(f"expected Kimi provider 1, got {os_client.sig('provider')}")

        writer = gen_and_accept(os_client, WRITER_PROMPT, set())
        reader = gen_and_accept(os_client, READER_PROMPT, {writer["id"]})
        print(f"accepted tools: writer={writer} reader={reader}", flush=True)

        # Open both tool windows concurrently through the Apps launcher.
        base_pids = tool_procs()
        os_client.tap("Apps")
        os_client.wait_for(lambda d, c: f"Open {writer['summary']}" in labels_of(d), 20, "launcher Open writer")
        os_client.tap(f"Open {writer['summary']}")
        os_client.wait_for(lambda d, c: c.sig("stage") == 4 and c.sig("page") == 2 and len(c.sig("openWindows", [])) == 1, 120, "first window open on launcher")

        os_client.tap("Apps")
        os_client.wait_for(lambda d, c: f"Open {reader['summary']}" in labels_of(d), 20, "launcher Open reader")
        os_client.tap(f"Open {reader['summary']}")
        os_client.wait_for(lambda d, c: c.sig("stage") == 4 and len(tool_procs() - base_pids) >= 2, 120, "both Desktop windows open")
        opened = tool_procs() - base_pids
        print(f"two tool windows open concurrently pids={sorted(opened)}", flush=True)

        os_client.tap("Chat")
        os_client.wait_for(lambda d, c: c.sig("page") == 0 and "Close" in labels_of(d), 20, "workspace visible before Close")
        os_client.tap("Close")
        os_client.wait_for(lambda d, c: c.sig("stage") != 4 and c.sig("openWindows", []) == [] and not (tool_procs() & opened), 30, "Close stops all child tool processes")
        print("Close stopped both tool windows", flush=True)

        # Run both built tools concurrently as Headless server windows on the same shared Store file.
        shared_file = (ws.resolve() / ".scuzz/os/shared-store.json")
        sessions = []
        for entry in (writer, reader):
            tdir = (ws / ".scuzz/os/tools" / entry["id"]).resolve()
            tbuild = tdir / "build"
            tbuild.mkdir(exist_ok=True)
            for name in ("debug.json", "inject.json"):
                p = tbuild / name
                if p.exists():
                    p.unlink()
            tenv = {k: v for k, v in env.items() if not (k.startswith("SCUZZ_UI_") or k == "SCUZZ_LIVE_FRAMES")}
            tenv.update(
                SCUZZ_UI_RUNTIME="headless",
                SCUZZ_UI_SERVE="1",
                SCUZZ_UI_WIDTH="640",
                SCUZZ_UI_HEIGHT="720",
                SCUZZ_UI_SCALE="1.0",
                SCUZZ_UI_INJECT=str(tbuild / "inject.json"),
                SCUZZ_UI_DEBUG_DUMP=str(tbuild / "debug.json"),
                SCUZZ_OS_SHARED_STORE=str(shared_file),
            )
            logf = open(tbuild / "live-server.log", "wb")
            proc = subprocess.Popen([str(tbuild / "tool")], cwd=str(tdir), env=tenv, stdout=logf, stderr=logf, start_new_session=True)
            client = OsClient(tdir, tbuild, tdir, tenv)
            children.append(proc)
            client.wait_for(lambda d, c: len(c.data().get("taps", [])) > 0, 30, f"tool window startup {entry['summary']}")
            sessions.append(client)

        wcl, rcl = sessions
        item1 = f"OatMilk{int(time.time()) % 100000}"
        item2 = f"RiceCake{int(time.time()) % 100000}"

        wcl.focus_role_and_type({"textfield", "field", "editor"}, item1)
        add_label = next((t.get("label") for t in (wcl.data() or {}).get("taps", []) if re.fullmatch(r"(?i)add( item| to wishlist)?", str(t.get("label", "")))), None)
        if add_label is None:
            add_label = next((t.get("label") for t in (wcl.data() or {}).get("taps", []) if str(t.get("label", "")).lower().startswith("add")), None)
        if not add_label:
            raise RuntimeError(f"no Add button in writer taps: {(wcl.data() or {}).get('taps')}")
        wcl.tap_label(add_label)

        def shared_has(item):
            raw = shared_file.read_text() if shared_file.exists() else ""
            return item in raw

        deadline = time.time() + 20
        while time.time() < deadline and not shared_has(item1):
            time.sleep(0.3)
        assert shared_has(item1), f"{item1} not written to shared Store"

        # Reader stays stale until Refresh after item2 is saved.
        wcl.focus_role_and_type({"textfield", "field", "editor"}, item2)
        wcl.tap_label(add_label)
        deadline = time.time() + 20
        while time.time() < deadline and not shared_has(item2):
            time.sleep(0.3)
        assert shared_has(item2), f"{item2} not written to shared Store"

        r_labels_before = labels_of(rcl.data())
        assert item2 not in str(r_labels_before), f"reader unexpectedly updated before Refresh: {r_labels_before}"

        refresh_label = next((t.get("label") for t in (rcl.data() or {}).get("taps", []) if "refresh" in str(t.get("label", "")).lower() or "reload" in str(t.get("label", "")).lower()), None)
        if not refresh_label:
            raise RuntimeError(f"reader has no Refresh button: {(rcl.data() or {}).get('taps')}")
        rcl.tap_label(refresh_label)

        deadline = time.time() + 20
        r_labels_after = []
        while time.time() < deadline:
            r_labels_after = labels_of(rcl.data())
            if item1 in str(r_labels_after) and item2 in str(r_labels_after):
                break
            time.sleep(0.3)
        assert item1 in str(r_labels_after) and item2 in str(r_labels_after), f"reader missing items after Refresh: {r_labels_after}"

        for client in (wcl, rcl, os_client):
            client.quit()
        time.sleep(1.0)
        os_proc.wait(timeout=15)
        print("LIVE_WORKSPACE_CROSS_WINDOW_OK", {"writer": writer["summary"], "reader": reader["summary"], "readerBefore": r_labels_before, "readerAfter": r_labels_after}, flush=True)
    finally:
        for p in children:
            if p.poll() is None:
                p.terminate()
        if os_proc.poll() is None:
            os_proc.terminate()
        for p in children + [os_proc]:
            try:
                p.wait(timeout=8)
            except Exception:
                p.kill()
        stray = (tool_procs() - base_pids) if "base_pids" in locals() else set()
        for p in stray:
            try:
                os.kill(p, 9)
            except Exception:
                pass
        for p in (bdir / "inject.json", bdir / "debug.json"):
            if p.exists():
                p.unlink()
        shutil.rmtree(ws, ignore_errors=True)


if __name__ == "__main__":
    main()
