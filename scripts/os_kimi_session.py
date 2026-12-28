#!/usr/bin/env python3
"""Run an unseeded chat-to-tool session on Headless OS and restore the workspace. Supports Kimi or Local and optional behavior, persistence, and revision-undo checks."""

import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time

WISH = (
    "I want a small water intake tracker tool with one button to add a glass and a button to reset. "
    "Propose one concrete simple UI tool in one or two short sentences without code."
)


def descendants(pid: int) -> list[int]:
    out = subprocess.run(["ps", "-axo", "pid=,ppid="], capture_output=True, text=True).stdout
    children: dict[int, list[int]] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2:
            p, pp = int(parts[0]), int(parts[1])
            children.setdefault(pp, []).append(p)
    found = []
    stack = [pid]
    while stack:
        cur = stack.pop()
        for nxt in children.get(cur, []):
            found.append(nxt)
            stack.append(nxt)
    return found


def turn_text(t) -> str:
    if isinstance(t, dict) and "payload" in t:
        return t.get("payload", ["", ""])[1]
    if isinstance(t, dict):
        return t.get("text", "")
    return str(t)


def turn_role(t) -> str:
    if isinstance(t, dict) and "payload" in t:
        return str(t.get("payload", ["", ""])[0])
    if isinstance(t, dict):
        return str(t.get("role", ""))
    return ""

def set_os_draft(runner: "SessionRunner", text: str, wait: float = 0.5):
    d = runner.read() or {}
    fields = d.get("fields", [])
    f = next((x for x in fields if x.get("label") == "Message"), None)
    if f is None:
        raise RuntimeError(f"OS chat Message field missing in dump: {[x.get('label') for x in fields]}")
    return runner.exec("textAt", str(f["i"]), text, wait=wait)


class SessionRunner:
    def __init__(self, root: Path, cli: Path):
        self.root = root
        self.pkg = root / "examples/os"
        self.bdir = self.pkg / "build"
        self.cli = str(cli)
        self.env = dict(os.environ, SCUZZ=self.cli, SCUZZ_EXECUTABLE=self.cli)
        self.key = os.environ.get("KIMI_API_KEY", "")
        self.dbg = self.bdir / "debug.json"
        self.inject = self.bdir / "inject.json"
        self.proc = None

    def check_dump(self) -> str:
        raw = self.dbg.read_text() if self.dbg.exists() else ""
        if self.key and (self.key in raw or self.key[:12] in raw):
            raise RuntimeError("API key appeared in UI dump")
        return raw

    def read(self) -> dict | None:
        self.check_dump()
        try:
            return json.loads(self.dbg.read_text())
        except Exception:
            return None

    def sig(self, name: str, default=None):
        d = self.read() or {}
        for s in d.get("signals", []):
            if s.get("name") == name:
                return s.get("value")
        return default

    def start(self):
        for p in (self.dbg, self.inject):
            if p.exists():
                p.unlink()
        self.proc = subprocess.Popen(
            [self.cli, "run", "--target", "headless", "examples/os"],
            cwd=self.root,
            env=self.env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            start_new_session=True,
        )
        deadline = time.time() + 60
        while time.time() < deadline:
            if self.proc.poll() is not None:
                out, err = self.proc.communicate(timeout=2)
                raise RuntimeError(f"OS exited early: {out[-500:]!r} {err[-500:]!r}")
            if self.read() is not None and self.sig("count") is not None:
                return
            time.sleep(0.4)
        raise RuntimeError("OS did not write debug.json")

    def exec(self, *args: str, wait: float = 1.0):
        r = subprocess.run(
            [self.cli, "exec", "--out-dir", str(self.bdir), "examples/os", *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=40,
        )
        if r.returncode != 0:
            raise RuntimeError(f"scuzz exec {args} failed: {r.stdout} {r.stderr}")
        time.sleep(wait)
        d = self.read()
        if d is None:
            raise RuntimeError("debug.json unreadable after exec")
        return d

    def has_label(self, text: str) -> bool:
        def walk(node):
            if isinstance(node, dict):
                if node.get("label") == text:
                    return True
                return any(walk(c) for c in node.get("children", []))
            if isinstance(node, list):
                return any(walk(x) for x in node)
            return False
        return walk((self.read() or {}).get("a11y", []))

    def count_label(self, label: str) -> int:
        def walk(node):
            if isinstance(node, dict):
                n = 1 if node.get("label") == label else 0
                return n + sum(walk(c) for c in node.get("children", []))
            if isinstance(node, list):
                return sum(walk(x) for x in node)
            return 0
        return walk((self.read() or {}).get("a11y", []))

    def stop(self):
        p = self.proc
        self.proc = None
        if p is None:
            return
        kids = descendants(p.pid)
        if p.poll() is None:
            try:
                self.exec("quit", wait=0.5)
            except Exception:
                pass
            try:
                p.wait(timeout=15)
            except Exception:
                pass
        kids += descendants(p.pid)
        for pid in sorted(set(kids), reverse=True):
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        if p.poll() is None:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def make_headless_runner(root: Path, cli: Path, tool_dir: Path):
    if not tool_dir.is_absolute():
        tool_dir = root / tool_dir
    env = {k: v for k, v in os.environ.items() if not k.startswith("SCUZZ_UI_")}
    env.update(SCUZZ_HOME=str(root), SCUZZ=str(cli), SCUZZ_EXECUTABLE=str(cli))
    bdir = tool_dir / "build"

    def run_ops(events, name: str) -> dict:
        script = bdir / f"{name}.ops.json"
        script.parent.mkdir(parents=True, exist_ok=True)
        script.write_text(json.dumps({"v": 1, "kind": "inject", "events": events}))
        dump_p = bdir / f"{name}.json"
        if dump_p.exists():
            dump_p.unlink()
        r = subprocess.run(
            [str(cli), "run", "--target", "headless", "--exec", f"build/{script.name}", "--dump", f"build/{name}.json", "."],
            cwd=tool_dir,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        if r.returncode != 0:
            raise RuntimeError(f"Headless check run failed: {r.stderr[-400:]}")
        return json.loads(dump_p.read_text())

    return run_ops, tool_dir


def non_tab_taps(d: dict) -> list[dict]:
    tab_labels = set()
    def walk(ns):
        for n in ns:
            if n.get("role") == "tab" and n.get("label"):
                tab_labels.add(n["label"])
            walk(n.get("children", []))
    walk(d.get("a11y", []))
    taps = d.get("taps", [])
    non_tab = [t for t in taps if t.get("label") not in tab_labels]
    return non_tab or taps


def run_input_check(root: Path, cli: Path, tool_dir: Path, spec: str, must_label: str = "") -> list[str]:
    if "=" not in spec:
        raise ValueError("--input-check expects VALUE=EXPECT")
    value, expect = spec.split("=", 1)
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None
    try:
        init = run_ops([{"op": "pump", "k": 2}], "input-init")
        fields = init.get("fields", [])
        taps = non_tab_taps(init)
        if not fields or not taps:
            raise RuntimeError(f"--input-check needs a text field and button: fields={len(fields)} taps={len(taps)}")
        skip = ("reset", "clear", "close")
        btn = next((t["i"] for t in taps if not any(s in t.get("label", "").lower() for s in skip)), taps[0]["i"])
        fi = fields[0]["i"]
        after = run_ops([
            {"op": "select", "i": fi, "start": 0, "end": 99},
            {"op": "type", "i": fi, "value": value},
            {"op": "tap", "i": btn},
            {"op": "pump", "k": 3},
        ], "input-after")
        labels: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("label"):
                    labels.append(str(n["label"]))
                walk(n.get("children", []))
        walk(after.get("a11y", []))
        joined = "\n".join(labels)
        print(f"input check value={value!r} expect={expect!r} labels={labels}", flush=True)
        assert expect in joined, f"{expect!r} not found in labels after input: {labels}"
        if must_label:
            assert must_label in labels, f"{must_label!r} not found in labels: {labels}"
        print("INPUT_CHECK_OK", flush=True)
        return labels
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def tap_label_by_index(runner: SessionRunner, label: str, wait: float = 1.5):
    runner.exec("pump", "3", wait=0.5)
    d = runner.read() or {}
    entry = next((t for t in d.get("taps", []) if t.get("label") == label), None)
    if entry is None:
        raise RuntimeError(f"tap label {label!r} not found in current taps")
    runner.exec("tap", str(entry["i"]), wait=wait)


def run_editor_check(root: Path, cli: Path, tool_dir: Path, text: str):
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None
    try:
        store_p.parent.mkdir(parents=True, exist_ok=True)
        store_p.write_text("{}")
        init = run_ops([{"op": "pump", "k": 2}], "ed-init")
        eds = init.get("editors", [])
        assert eds, "no View.editor found in editors dump"
        roles: list[str] = []
        def walk(ns):
            for n in ns:
                roles.append(str(n.get("role", "")))
                walk(n.get("children", []))
        walk(init.get("a11y", []))
        assert "editor" in roles, f"no editor role in a11y roles: {roles}"
        ed_a11y_idx = roles.index("editor")
        taps = init.get("taps", [])
        assert taps, "no button tap target in editor tool"
        btn_idx = taps[0]["i"]
        after = run_ops([
            {"op": "accessibility", "i": ed_a11y_idx, "action": "focus"},
            {"op": "type", "value": text},
            {"op": "pump", "k": 2},
            {"op": "tap", "i": btn_idx},
            {"op": "pump", "k": 3},
        ], "ed-typed")
        eds_after = after.get("editors", [])
        assert eds_after and text in eds_after[0].get("value", ""), (text, eds_after[:1] if eds_after else [])
        stored = store_p.read_text() if store_p.exists() else ""
        assert text in stored or json_escaped_in(text, stored), f"typed text not found in Store after button tap: {stored[:200]}"
        fresh = run_ops([{"op": "pump", "k": 3}], "ed-fresh")
        eds_fresh = fresh.get("editors", [])
        assert eds_fresh and text in eds_fresh[0].get("value", ""), (text, eds_fresh[:1] if eds_fresh else [])
        print(f"EDITOR_CHECK_OK editor_value={eds_fresh[0]['value'][:60]!r} store_len={len(stored)}", flush=True)
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def json_escaped_in(needle: str, hay: str) -> bool:
    return json.dumps(needle)[1:-1] in hay


def run_persist_input_check(root: Path, cli: Path, tool_dir: Path, spec: str):
    if "=" not in spec:
        raise ValueError("--persist-input-check expects VALUE=SUBSTR")
    value, expect = spec.split("=", 1)
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None

    def text_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("role") == "text" and n.get("label"):
                    out.append(n["label"])
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    try:
        init = run_ops([{"op": "pump", "k": 2}], "pic-init")
        labels0 = text_labels(init)
        fields = init.get("fields", [])
        taps = init.get("taps", [])
        assert fields and taps, f"needs field and taps: fields={len(fields)} taps={len(taps)}"
        skip = ("reset", "clear", "close", "remove", "delete")
        btn = next((t["i"] for t in taps if not any(x in t.get("label", "").lower() for x in skip)), taps[0]["i"])
        fi = fields[0]["i"]
        after = run_ops([
            {"op": "select", "i": fi, "start": 0, "end": 99},
            {"op": "type", "i": fi, "value": value},
            {"op": "tap", "i": btn},
            {"op": "pump", "k": 3},
        ], "pic-after")
        labels1 = text_labels(after)
        j1 = "\n".join(labels1)
        assert expect in j1, f"{expect!r} missing after input+taps: {labels1}"
        assert labels1 != labels0, (labels0, labels1)
        fresh = run_ops([{"op": "pump", "k": 3}], "pic-fresh")
        labels2 = text_labels(fresh)
        j2 = "\n".join(labels2)
        assert expect in j2, f"{expect!r} missing after fresh process restart: {labels2}"
        print(f"PERSIST_INPUT_CHECK_OK value={value!r} before={labels0} after={labels1} fresh={labels2}", flush=True)
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def run_select_check(root: Path, cli: Path, tool_dir: Path):
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None
    try:
        init = run_ops([{"op": "pump", "k": 2}], "sel-init")
        sels = init.get("selects", [])
        assert sels and sels[0].get("count", 0) >= 2, f"no select with >=2 options in dump: {sels}"
        sel0 = sels[0]
        sel_label = str(sel0.get("label", ""))
        v0 = sel0.get("value", 0)
        select_tap = next((t["i"] for t in init.get("taps", []) if t.get("label") == sel_label), None)
        assert select_tap is not None, f"select tap label {sel_label!r} not in taps"
        # Prefer a non-select action button via a11y role button
        btn_roles = []
        def walk(ns):
            for n in ns:
                if n.get("role") in ("button", "outlined", "iconleading") and n.get("label"):
                    btn_roles.append(str(n["label"]))
                walk(n.get("children", []))
        walk(init.get("a11y", []))
        btn_idx = next((t["i"] for t in init.get("taps", []) if t.get("label") in btn_roles and t.get("label") != sel_label), None)
        events = [{"op": "tap", "i": select_tap}, {"op": "key", "key": "ArrowDown"}, {"op": "key", "key": "Enter"}, {"op": "pump", "k": 2}]
        if btn_idx is not None:
            events.append({"op": "tap", "i": btn_idx})
        events.append({"op": "pump", "k": 3})
        after = run_ops(events, "sel-after")
        after_sels = after.get("selects", [])
        assert after_sels and after_sels[0].get("value") != v0, (v0, after_sels)
        assert after.get("a11y"), "empty a11y after select interaction"
        print(f"SELECT_CHECK_OK value {v0} -> {after_sels[0].get('value')} button_tapped={btn_idx is not None}", flush=True)
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def run_checkbox_check(root: Path, cli: Path, tool_dir: Path):
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None

    def text_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("role") == "text" and n.get("label"):
                    out.append(n["label"])
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    try:
        init = run_ops([{"op": "pump", "k": 2}], "cb-init")
        a11y = init.get("a11y", [])
        roles_by_label: dict[str, str] = {}
        def walk_roles(ns):
            for n in ns:
                if n.get("label"):
                    roles_by_label.setdefault(str(n["label"]), str(n.get("role", "")))
                walk_roles(n.get("children", []))
        walk_roles(a11y)
        taps = init.get("taps", [])
        cb_indices = [t["i"] for t in taps if roles_by_label.get(str(t.get("label"))) == "checkbox"]
        btn_indices = [t["i"] for t in taps if roles_by_label.get(str(t.get("label"))) not in ("checkbox", "textfield", "switch")]
        if not cb_indices:
            raise RuntimeError(f"--checkbox-check found no checkbox in taps: {taps}")
        save_idx = next((t["i"] for t in taps if "save" in t.get("label", "").lower() and t["i"] in btn_indices), btn_indices[0] if btn_indices else None)
        if save_idx is None:
            raise RuntimeError(f"--checkbox-check found no save/action button: {taps}")
        run_ops([{"op": "tap", "i": save_idx}, {"op": "pump", "k": 3}], "cb-base")
        base_dump = run_ops([{"op": "pump", "k": 1}], "cb-base-read")
        base_labels = text_labels(base_dump)
        toggled = run_ops([{"op": "tap", "i": cb_indices[0]}, {"op": "pump", "k": 2}, {"op": "tap", "i": save_idx}, {"op": "pump", "k": 3}], "cb-toggle")
        toggled_labels = text_labels(toggled)
        assert toggled_labels != base_labels, (base_labels, toggled_labels)
        saved_store = store_p.read_text() if store_p.exists() else ""
        assert saved_store.strip() not in ("", "{}"), "checkbox save wrote no Store data"
        fresh = run_ops([{"op": "tap", "i": save_idx}, {"op": "pump", "k": 3}], "cb-fresh")
        fresh_labels = text_labels(fresh)
        assert fresh_labels == toggled_labels, (fresh_labels, toggled_labels)
        print(f"CHECKBOX_CHECK_OK labels base={base_labels} toggled={toggled_labels} fresh_save={fresh_labels} store={saved_store}", flush=True)
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def run_persistence_check(root: Path, cli: Path, tool_dir: Path):
    run_ops, _ = make_headless_runner(root, cli, tool_dir)

    def text_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("role") == "text" and n.get("label"):
                    out.append(n["label"])
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    init = run_ops([{"op": "pump", "k": 2}], "persist-init")
    labels0 = text_labels(init)
    taps = non_tab_taps(init)
    fields = init.get("fields", [])
    skip = ("reset", "clear", "remove", "delete", "close")
    primary = next(
        (t["i"] for t in taps if not any(s in t.get("label", "").lower() for s in skip)),
        taps[0]["i"] if taps else None,
    )
    events = []
    if fields and primary is not None:
        fi = fields[0]["i"]
        events += [
            {"op": "select", "i": fi, "start": 0, "end": 99},
            {"op": "type", "i": fi, "value": "persist-sample"},
        ]
    if primary is not None:
        events += [{"op": "tap", "i": primary} for _ in range(3)]
    events.append({"op": "pump", "k": 3})
    after = run_ops(events, "persist-after")
    labels1 = text_labels(after)
    fresh = run_ops([{"op": "pump", "k": 2}], "persist-fresh")
    labels2 = text_labels(fresh)
    print(f"persistence labels initial={labels0} after_taps={labels1} fresh={labels2}", flush=True)
    assert labels1 == labels2, (labels1, labels2)
    print(f"HEADLESS_PERSIST_CHECK_OK changed={labels1 != labels0}", flush=True)


def run_dice_check(root: Path, cli: Path, tool_dir: Path):
    run_ops, _ = make_headless_runner(root, cli, tool_dir)

    def text_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("role") == "text" and n.get("label"):
                    out.append(n["label"])
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    init = run_ops([{"op": "pump", "k": 2}], "dice-init")
    l0 = text_labels(init)
    taps = init.get("taps", [])
    assert taps, f"dice check needs a button: {init}"
    roll = next((t for t in taps if "roll" in t.get("label", "").lower()), taps[0])
    results: list[list[str]] = []
    for k in range(10):
        after = run_ops([
            {"op": "pump", "k": 2},
            {"op": "tap", "i": roll["i"]},
            {"op": "pump", "k": 3},
        ], f"dice-roll-{k}")
        results.append(text_labels(after))
    changed = sum(1 for r in results if r != l0)
    distinct = {tuple(r) for r in results}
    print(f"dice check initial={l0} sample={results[:3]} changed={changed}/10 distinct={len(distinct)}", flush=True)
    assert changed >= 8, f"Roll tap did not update labels in enough runs: {results}"
    assert len(distinct) >= 2, f"Roll produced only one outcome in 10 runs: {results}"
    print("DICE_CHECK_OK", flush=True)


def run_stopwatch_check(root: Path, cli: Path, tool_dir: Path):
    if not tool_dir.is_absolute():
        tool_dir = root / tool_dir
    cli_s = str(cli.resolve())
    bdir = tool_dir / "build"
    bdir.mkdir(parents=True, exist_ok=True)
    dbg = bdir / "debug.json"
    inj = bdir / "inject.json"
    for p in (dbg, inj):
        if p.exists():
            p.unlink()
    env = {k: v for k, v in os.environ.items() if not k.startswith("SCUZZ_UI_")}
    env.update(SCUZZ_HOME=str(root), SCUZZ=cli_s, SCUZZ_EXECUTABLE=cli_s)
    proc = subprocess.Popen(
        [cli_s, "run", "--target", "headless", "."],
        cwd=tool_dir,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        start_new_session=True,
    )

    def read() -> dict | None:
        try:
            return json.loads(dbg.read_text())
        except Exception:
            return None

    def text_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("role") == "text" and n.get("label"):
                    out.append(n["label"])
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    def ex(*args: str, wait: float = 0.4):
        r = subprocess.run(
            [cli_s, "exec", "--out-dir", str(bdir), str(tool_dir), *args],
            cwd=tool_dir, env=env, capture_output=True, text=True, timeout=40,
        )
        if r.returncode != 0:
            raise RuntimeError(f"stopwatch exec {args} failed: {r.stdout} {r.stderr}")
        time.sleep(wait)
        return read()

    try:
        if not wait_for(lambda: bool((read() or {}).get("taps")), 60.0, 0.3):
            raise RuntimeError("stopwatch tool Headless session did not publish taps")
        d0 = read()
        l0 = text_labels(d0)
        taps0 = d0["taps"]
        st = next((t for t in taps0 if "start" in t.get("label", "").lower()), taps0[0])
        d1 = ex("tap", str(st["i"]), wait=0.3)
        ex("pump", "5", wait=0.3)
        taps1 = (read() or d1)["taps"]
        sp = next((t for t in taps1 if "stop" in t.get("label", "").lower()), None)
        if sp is None:
            raise RuntimeError(f"no Stop button after Start: taps={taps1} labels={text_labels(read() or d1)}")
        ex("pump", "5", wait=0.2)
        d2 = ex("tap", str(sp["i"]), wait=0.5)
        l2 = text_labels(d2)
        print(f"stopwatch labels initial={l0} after_start={text_labels(d1)} after_stop={l2}", flush=True)
        assert l2 != l0, f"stopwatch labels did not change after Start/Stop: {l0} vs {l2}"
        for lab in l2:
            low = lab.lower()
            assert "nan" not in low and "inf" not in low, f"bad elapsed label: {lab}"
        print("STOPWATCH_CHECK_OK", flush=True)
    finally:
        try:
            ex("quit", wait=0.3)
        except Exception:
            pass
        try:
            proc.wait(timeout=10)
        except Exception:
            proc.kill()
            proc.wait()


def run_checklist_check(root: Path, cli: Path, tool_dir: Path):
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None

    def text_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("role") == "text" and n.get("label"):
                    out.append(n["label"])
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    try:
        init = run_ops([{"op": "pump", "k": 2}], "cl-init")
        assert init.get("fields") and init.get("taps"), f"checklist check needs field and buttons: {init}"
        fi = init["fields"][0]["i"]
        add_t = next((t for t in init["taps"] if "add" in t.get("label", "").lower()), init["taps"][0])
        after_add = run_ops([
            {"op": "select", "i": fi, "start": 0, "end": 99},
            {"op": "type", "i": fi, "value": "Milk"},
            {"op": "tap", "i": add_t["i"]},
            {"op": "pump", "k": 4},
        ], "cl-add")
        la = text_labels(after_add)
        assert "Milk" in la, f"adding task did not show Milk: {la}"
        skip = ("add", "clear", "reset", "remove", "delete", "save")
        cand = [t for t in after_add["taps"] if not any(w in t.get("label", "").lower() for w in skip)]
        assert cand, f"no row toggle button after add: taps={after_add['taps']} labels={la}"
        toggles = [t for t in cand if "toggle" in t.get("label", "").lower()] or cand
        before_tog = run_ops([{"op": "pump", "k": 2}], "cl-before-tog")
        lb = text_labels(before_tog)
        tog_i = next((t["i"] for t in before_tog["taps"] if t["i"] in {c["i"] for c in cand}), cand[0]["i"])
        after_tog = run_ops([
            {"op": "pump", "k": 2},
            {"op": "tap", "i": tog_i},
            {"op": "pump", "k": 4},
        ], "cl-after-tog")
        lt = text_labels(after_tog)
        fresh = run_ops([{"op": "pump", "k": 2}], "cl-fresh")
        lf = text_labels(fresh)
        print(f"checklist labels added={la} before_tog={lb} after_tog={lt} fresh={lf}", flush=True)
        assert lt != lb, f"toggling task did not change labels: {lb} vs {lt}"
        assert "Milk" in lt, f"task missing after toggle: {lt}"
        assert lf == lt, f"toggle state did not survive fresh process: after={lt} fresh={lf}"
        print("CHECKLIST_CHECK_OK", flush=True)
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def expand_headless_events(init: dict, events: list) -> list:
    fields = init.get("fields", [])
    taps = init.get("taps", [])
    out: list = []
    for ev in events:
        if "tap_label" in ev:
            want = ev["tap_label"]
            t = next((x for x in taps if x.get("label") == want), None) or next((x for x in taps if want.lower() in x.get("label", "").lower()), None)
            if t is None:
                raise RuntimeError(f"no tap button matching {want!r}: taps={taps}")
            out += [{"op": "tap", "i": t["i"]}, {"op": "pump", "k": 3}]
        elif "type_index" in ev:
            idx = ev["type_index"]
            f = next((x for x in fields if x.get("i") == idx), None) or fields[idx]
            out += [{"op": "select", "i": f["i"], "start": 0, "end": 99}, {"op": "type", "i": f["i"], "value": ev["value"]}, {"op": "pump", "k": 2}]
        elif "type_label" in ev:
            want = ev["type_label"]
            f = next((x for x in fields if x.get("label") == want), None) or next((x for x in fields if want.lower() in x.get("label", "").lower()), None)
            if f is None:
                raise RuntimeError(f"no field matching {want!r}: fields={fields}")
            out += [{"op": "select", "i": f["i"], "start": 0, "end": 99}, {"op": "type", "i": f["i"], "value": ev["value"]}, {"op": "pump", "k": 2}]
        else:
            out.append(ev)
            if ev.get("op") not in ("pump", "quit"):
                out.append({"op": "pump", "k": 2})
    out.append({"op": "pump", "k": 4})
    return out


def run_custom_headless_check(root: Path, cli: Path, tool_dir: Path, events_json: str, expect: str, fresh_expect: str):
    parsed = json.loads(events_json)
    events = parsed["events"] if isinstance(parsed, dict) else parsed
    assert isinstance(events, list) and events, f"--headless-events needs a non-empty list of events: {events_json}"
    run_ops, tdir = make_headless_runner(root, cli, tool_dir)
    store_p = tdir / ".scuzz/store.json"
    had_store = store_p.exists()
    prior_store = store_p.read_bytes() if had_store else None

    def all_labels(d: dict) -> list[str]:
        out: list[str] = []
        def walk(ns):
            for n in ns:
                if n.get("label"):
                    out.append(str(n["label"]))
                walk(n.get("children", []))
        walk(d.get("a11y", []))
        return out

    try:
        init = run_ops([{"op": "pump", "k": 2}], "custom-init")
        after = run_ops(expand_headless_events(init, events), "custom-after")
        labels1 = all_labels(after)
        joined1 = "\n".join(labels1)
        print(f"custom headless after labels={labels1} expect={expect!r}", flush=True)
        assert expect in joined1, f"{expect!r} missing after custom events: {labels1}"
        if fresh_expect:
            fresh = run_ops([{"op": "pump", "k": 2}], "custom-fresh")
            labels2 = all_labels(fresh)
            print(f"custom headless fresh labels={labels2} fresh_expect={fresh_expect!r}", flush=True)
            assert fresh_expect in "\n".join(labels2), f"{fresh_expect!r} missing in fresh process: {labels2}"
        print("CUSTOM_HEADLESS_CHECK_OK", flush=True)
    finally:
        if had_store and prior_store is not None:
            store_p.parent.mkdir(parents=True, exist_ok=True)
            store_p.write_bytes(prior_store)
        elif store_p.exists():
            store_p.unlink()


def wait_for(pred, timeout_s: float, step: float = 2.0) -> bool:
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        if pred():
            return True
        time.sleep(step)
    return pred()


def create_and_accept_draft(runner: SessionRunner, provider: int, draft_text: str):
    set_os_draft(runner, draft_text)
    assert runner.sig("draft") == draft_text, runner.sig("draft")
    runner.exec("tap", "id:iconleading:Create tool", wait=1.0)
    ok = wait_for(lambda: runner.sig("stage") != 1, 480.0 if provider == 0 else 280.0)
    if not ok or runner.sig("stage") != 2:
        raise RuntimeError(f"direct Create did not reach stage 2: stage={runner.sig('stage')} diag={runner.sig('diagnostic')}")
    print(f"direct candidate gated: {runner.sig('summary')!r}", flush=True)
    runner.exec("tap", "id:button:Accept", wait=2.0)
    assert runner.sig("stage") == 3


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", default="", help="scuzz CLI binary (default: examples/cli/build/cli)")
    ap.add_argument("--wish", default=WISH, help="user wish sent to chat before Use for tool")
    ap.add_argument("--persist-check", action="store_true", help="check Headless labels survive a fresh process after taps")
    ap.add_argument("--dice-check", action="store_true", help="Headless-check a dice Roll button updates labels and yields varied outcomes")
    ap.add_argument("--checklist-check", action="store_true", help="Headless-check add task, toggle done, and restart restore")
    ap.add_argument("--headless-events", default="", help="JSON list of Headless inject events to run on accepted tool")
    ap.add_argument("--headless-expect", default="", help="SUBSTR required in a11y labels after --headless-events")
    ap.add_argument("--headless-fresh-expect", default="", help="optional SUBSTR required in a fresh Headless process after --headless-events")
    ap.add_argument("--revise-headless-events", default="", help="Headless events run on revised tool after accept and before Undo (needs --revise-wish and --revise-headless-expect)")
    ap.add_argument("--revise-headless-expect", default="", help="SUBSTR required after --revise-headless-events")
    ap.add_argument("--revise-headless-fresh-expect", default="", help="optional SUBSTR required in fresh Headless process after --revise-headless-events")
    ap.add_argument("--stopwatch-check", action="store_true", help="live Headless Start then Stop tap check on a manual stopwatch")
    ap.add_argument("--provider", choices=["kimi", "local"], default="kimi", help="chat and tool provider (default: kimi)")
    ap.add_argument("--select-check", action="store_true", help="Headless-check a View.select changes selected index via ArrowDown+Enter and stays responsive")
    ap.add_argument("--checkbox-check", action="store_true", help="Headless-check checkbox toggle changes label after action button and persists across restart")
    ap.add_argument("--editor-check", default="", help="TEXT: focus View.editor on Headless, type TEXT, tap first button, require TEXT in editor and Store and in fresh process editor")
    ap.add_argument("--persist-input-check", default="", help="VALUE=SUBSTR: type VALUE into field 0, tap primary action on Headless, require SUBSTR in labels then also in a fresh process")
    ap.add_argument("--input-check", default="", help="VALUE=EXPECT: type VALUE into first field, tap primary button on Headless, expect EXPECT in labels")
    ap.add_argument("--revise-wish", default="", help="revise accepted tool via UI Revise tool button, accept, then Undo before session 2")
    ap.add_argument("--revise-input-check", default="", help="VALUE=EXPECT input check on accepted revision before Undo")
    ap.add_argument("--revise-must-label", default="", help="label expected in revision and absent after Undo (used with revise-input-check)")
    ap.add_argument("--two-tools-check", action="store_true", help="create a second tool, revise the first by name, test cross-tool LIFO Undo and restore")
    ap.add_argument("--second-wish", default="A kilometers to miles converter tool with a text field and a Convert button that shows the miles value. Keep it small.", help="draft request for the second tool in --two-tools-check")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    cli = Path(args.cli) if args.cli else root / "examples/cli/build/cli"
    if args.provider == "kimi" and not os.environ.get("KIMI_API_KEY"):
        raise SystemExit("Set KIMI_API_KEY to run the live Kimi session proof.")
    prov_idx = 1 if args.provider == "kimi" else 0
    gen_label = "Kimi" if args.provider == "kimi" else "Local"
    cli_abs = str(cli.resolve())

    store = root / ".scuzz/store.json"
    catalog = root / ".scuzz/os/tools.json"
    prior_store = store.read_bytes() if store.exists() else None
    prior_cat = catalog.read_bytes() if catalog.exists() else None
    tools_root = root / ".scuzz/os/tools"
    base_dirs = {p.resolve() for p in tools_root.iterdir() if p.is_dir()} if tools_root.is_dir() else set()

    runner = SessionRunner(root, Path(cli_abs))
    started = time.time()
    try:
        store.parent.mkdir(parents=True, exist_ok=True)
        store.write_text(json.dumps({"os.provider": str(prov_idx)}))
        if catalog.exists():
            catalog.unlink()

        runner.start()
        assert runner.sig("provider") == prov_idx, runner.sig("provider")
        print(f"provider selected from Store: {gen_label}", flush=True)

        set_os_draft(runner, args.wish)
        assert runner.sig("draft") == args.wish, runner.sig("draft")
        runner.exec("tap", "id:iconleading:Send", wait=0.5)
        deadline = time.time() + (180 if args.provider == "local" else 120)
        while time.time() < deadline:
            if runner.sig("count") == 1 and runner.sig("status") == "" and len(runner.sig("turns", [])) == 2:
                break
            time.sleep(1.0)
        else:
            raise RuntimeError(f"{gen_label} did not answer the chat request: status={runner.sig('status')!r}")
        turns = runner.sig("turns")
        assert turns and turn_role(turns[-1]) == "scuzz" and not any(turn_role(t) == "error" for t in turns), f"chat failed instead of proposing a tool: {turns}"
        proposal = turn_text(turns[-1])
        print(f"live {gen_label} proposal: {proposal}", flush=True)
        assert runner.count_label("Use for tool") == 1, "expected one Use for tool button on live reply"

        runner.exec("tap", "id:outlined:Use for tool", wait=0.6)
        draft = runner.sig("draft")
        assert draft and runner.sig("count") == 1, (draft, runner.sig("count"))
        print("Use for tool placed live proposal into draft", flush=True)

        t0 = time.time()
        runner.exec("tap", "id:iconleading:Create tool", wait=1.0)
        deadline = time.time() + (480 if args.provider == "local" else 280)
        last = ""
        while time.time() < deadline:
            stage = runner.sig("stage")
            diag = str(runner.sig("diagnostic", ""))
            note = f"stage={stage} diag={diag[:100]}"
            if note != last:
                print(note, flush=True)
                last = note
            if stage == 2:
                break
            time.sleep(2.0)
        if runner.sig("stage") != 2:
            raise RuntimeError(f"{gen_label} candidate failed: {runner.sig('diagnostic')}")
        print(f"candidate gated in {time.time() - t0:.1f}s summary={runner.sig('summary')!r}", flush=True)

        d = runner.exec("tap", "id:outlined:View source", wait=0.8)
        src_signal = next(s.get("value") for s in d["signals"] if s.get("name") == "sourceText")
        assert "@main def main" in src_signal
        runner.exec("tap", "id:outlined:Hide source", wait=0.6)
        assert runner.sig("sourceText") == ""
        print("source preview opened and hid cleanly", flush=True)

        runner.exec("tap", "id:outlined:Open", wait=6.0)
        assert runner.sig("stage") == 4, f"Open failed: {runner.sig('diagnostic')}"
        runner.exec("tap", "id:outlined:Close", wait=2.0)
        assert runner.sig("stage") == 2
        print("candidate Open (Desktop) and Close succeeded", flush=True)

        runner.exec("tap", "id:button:Accept", wait=1.5)
        assert runner.sig("stage") == 3 and runner.sig("savedCount") == 1
        assert runner.sig("selectedGenLabel") == f"Generated by {gen_label}", runner.sig("selectedGenLabel")
        accepted_source = runner.sig("acceptedSource")
        assert catalog.exists()
        cat_obj = json.loads(catalog.read_text())
        assert cat_obj["tools"][0].get("gen") == gen_label, cat_obj
        print(f"accepted {gen_label} tool with provenance and catalog entry", flush=True)

        if args.persist_check:
            run_persistence_check(root, cli, Path(runner.sig("acceptedDir")))

        if args.dice_check:
            run_dice_check(root, cli, Path(runner.sig("acceptedDir")))

        if args.checklist_check:
            run_checklist_check(root, cli, Path(runner.sig("acceptedDir")))

        if args.headless_events:
            if not args.headless_expect:
                raise SystemExit("--headless-events requires --headless-expect")
            run_custom_headless_check(root, cli, Path(runner.sig("acceptedDir")), args.headless_events, args.headless_expect, args.headless_fresh_expect)

        if args.stopwatch_check:
            run_stopwatch_check(root, cli, Path(runner.sig("acceptedDir")))

        if args.select_check:
            run_select_check(root, cli, Path(runner.sig("acceptedDir")))

        if args.checkbox_check:
            run_checkbox_check(root, cli, Path(runner.sig("acceptedDir")))

        if args.editor_check:
            run_editor_check(root, cli, Path(runner.sig("acceptedDir")), args.editor_check)

        if args.persist_input_check:
            run_persist_input_check(root, cli, Path(runner.sig("acceptedDir")), args.persist_input_check)

        if args.input_check:
            run_input_check(root, cli, Path(runner.sig("acceptedDir")), args.input_check)

        if args.revise_wish:
            orig_source = runner.sig("acceptedSource")
            set_os_draft(runner, args.revise_wish)
            assert runner.sig("draft") == args.revise_wish, runner.sig("draft")
            runner.exec("tap", "id:outlined:Revise tool", wait=1.0)
            rdead = time.time() + (480 if args.provider == "local" else 280)
            last = ""
            while time.time() < rdead:
                stage = runner.sig("stage")
                diag = str(runner.sig("diagnostic", ""))
                note = f"revise stage={stage} diag={diag[:100]}"
                if note != last:
                    print(note, flush=True)
                    last = note
                if stage != 1:
                    break
                time.sleep(2.0)
            if runner.sig("stage") != 2:
                raise RuntimeError(f"{gen_label} revision did not reach stage 2: {runner.sig('diagnostic')}")
            assert runner.sig("undoAvailable") == 0, "undoAvailable must be 0 before revision accept"
            print("revision candidate gated at stage 2", flush=True)
            runner.exec("tap", "id:button:Accept", wait=3.0)
            assert runner.sig("stage") == 3 and runner.sig("undoAvailable") == 1, (runner.sig("stage"), runner.sig("undoAvailable"))
            revised_source = runner.sig("acceptedSource")
            assert revised_source != orig_source, "accepted revision must change accepted source"
            print(f"revision accepted ({len(orig_source)} -> {len(revised_source)} chars); undo available", flush=True)
            if args.revise_input_check:
                run_input_check(root, cli, Path(runner.sig("acceptedDir")), args.revise_input_check, args.revise_must_label)
            if args.revise_headless_events:
                if not args.revise_headless_expect:
                    raise SystemExit("--revise-headless-events requires --revise-headless-expect")
                run_custom_headless_check(root, cli, Path(runner.sig("acceptedDir")), args.revise_headless_events, args.revise_headless_expect, args.revise_headless_fresh_expect)
            tap_label_by_index(runner, "Undo revision", 2.5)
            assert runner.sig("undoAvailable") == 0, runner.sig("undoAvailable")
            assert runner.sig("diagnostic") == "Undid last accepted revision.", runner.sig("diagnostic")
            assert runner.sig("acceptedSource") == orig_source, "Undo did not restore original accepted source"
            print("Undo restored original accepted source after live revision", flush=True)
            if args.input_check:
                labs_undo = run_input_check(root, cli, Path(runner.sig("acceptedDir")), args.input_check)
                if args.revise_must_label:
                    assert args.revise_must_label not in labs_undo, (args.revise_must_label, labs_undo)

        expected_count = 1
        expected_selected = None
        expected_source_after = accepted_source
        other_id = None
        other_source = None
        first_source_orig = accepted_source

        if args.two_tools_check:
            first_id = runner.sig("selectedId")
            first_source_orig = runner.sig("acceptedSource")
            first_summary = str(runner.sig("summary"))
            create_and_accept_draft(runner, prov_idx, args.second_wish)
            assert runner.sig("savedCount") == 2, runner.sig("savedCount")
            second_id = runner.sig("selectedId")
            assert second_id != first_id, (first_id, second_id)
            second_summary = str(runner.sig("summary"))
            second_source = runner.sig("acceptedSource")
            second_main = root / ".scuzz/os/tools" / second_id / "src/Main.scuzz"
            first_main = root / ".scuzz/os/tools" / first_id / "src/Main.scuzz"
            assert second_main.read_text() == second_source
            assert second_summary != first_summary
            print(f"two saved tools: A={first_summary!r} B={second_summary!r}", flush=True)

            rev_draft = f"In {first_summary}, add a small text label saying Updated note and keep existing controls working."
            assert second_summary.lower() not in rev_draft.lower()
            set_os_draft(runner, rev_draft)
            assert runner.sig("draft") == rev_draft
            runner.exec("tap", "id:outlined:Revise tool", wait=1.0)
            switched = wait_for(lambda: runner.sig("selectedId") == first_id, 20.0, 0.5)
            assert switched, ("named revision did not select A", runner.sig("selectedId"))
            assert runner.sig("acceptedSource") == first_source_orig
            print("named revision switched selection to A before generation", flush=True)
            assert wait_for(lambda: runner.sig("stage") != 1, 280.0), "revision timed out"
            assert runner.sig("stage") == 2, runner.sig("diagnostic")
            runner.exec("tap", "id:button:Accept", wait=2.5)
            assert runner.sig("stage") == 3 and runner.sig("undoAvailable") == 1 and runner.sig("savedCount") == 2
            a_rev_source = runner.sig("acceptedSource")
            a_rev_summary = str(runner.sig("summary"))
            assert a_rev_source != first_source_orig and a_rev_summary != ""
            assert first_main.read_text() == a_rev_source and second_main.read_text() == second_source
            uj = json.loads((root / ".scuzz/os/undo.json").read_text())
            assert len(uj["items"]) == 1 and uj["items"][0]["id"] == first_id
            print("accepted A revision: A files updated, B files untouched, undo top is A", flush=True)

            tap_label_by_index(runner, second_summary, 1.5)
            assert wait_for(lambda: runner.sig("selectedId") == second_id, 10.0, 0.5)
            assert runner.sig("undoAvailable") == 0, ("Undo must hide on B when A is stack top", runner.sig("undoAvailable"))
            tap_label_by_index(runner, a_rev_summary, 1.5)
            assert wait_for(lambda: runner.sig("selectedId") == first_id, 10.0, 0.5)
            assert runner.sig("undoAvailable") == 1, ("Undo must reappear on A with A on stack top", runner.sig("undoAvailable"))
            print("cross-tool LIFO Undo gating verified on B then A selection", flush=True)

            tap_label_by_index(runner, "Undo revision", 2.0)
            assert wait_for(lambda: runner.sig("undoAvailable") == 0, 15.0, 0.5)
            assert runner.sig("acceptedSource") == first_source_orig
            assert first_main.read_text() == first_source_orig and second_main.read_text() == second_source
            assert not (root / ".scuzz/os/undo.json").exists()
            print("Undo restored A and left B unchanged", flush=True)

            expected_count = 2
            expected_selected = second_id
            expected_source_after = second_source
            other_id = first_id
            other_source = first_source_orig

        runner.stop()
        runner.start()
        assert runner.sig("provider") == prov_idx
        assert runner.sig("savedCount") == expected_count, runner.sig("savedCount")
        if expected_selected is not None:
            assert runner.sig("selectedId") == expected_selected, (runner.sig("selectedId"), expected_selected)
        assert runner.sig("acceptedSource") == expected_source_after
        if other_id is not None:
            other_main = root / ".scuzz/os/tools" / other_id / "src/Main.scuzz"
            assert other_main.read_text() == other_source
        texts_after = [turn_text(t) for t in (runner.sig("turns", []) or [])]
        assert args.wish in texts_after and proposal in texts_after and runner.sig("count") > 0, texts_after
        assert runner.has_label(f"Generated by {gen_label}")
        print(f"second session restored chat turns, {gen_label} provider, and accepted tool (total {time.time() - started:.1f}s)", flush=True)
        runner.stop()

        for sp in (store, catalog):
            if sp.exists() and runner.key:
                raw = sp.read_text()
                assert runner.key not in raw and runner.key[:12] not in raw
        print("OS_KIMI_SESSION_PROOF_PASSED" if args.provider == "kimi" else "OS_LOCAL_SESSION_PROOF_PASSED")
        return 0
    finally:
        runner.stop()
        for p in tools_root.iterdir() if tools_root.is_dir() else []:
            if p.is_dir() and p.resolve() not in base_dirs:
                shutil.rmtree(p, ignore_errors=True)
        if prior_cat is None:
            if catalog.exists():
                catalog.unlink()
        else:
            catalog.write_bytes(prior_cat)
        if prior_store is None:
            if store.exists():
                store.unlink()
        else:
            store.write_bytes(prior_store)


if __name__ == "__main__":
    raise SystemExit(main())
