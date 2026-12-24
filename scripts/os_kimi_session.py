#!/usr/bin/env python3
"""Run an unseeded Kimi chat-to-tool session on Headless OS and restore the workspace."""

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


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", default="", help="scuzz CLI binary (default: examples/cli/build/cli)")
    ap.add_argument("--wish", default=WISH, help="user wish sent to chat before Use for tool")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    cli = Path(args.cli) if args.cli else root / "examples/cli/build/cli"
    if not os.environ.get("KIMI_API_KEY"):
        raise SystemExit("Set KIMI_API_KEY to run the live Kimi session proof.")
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
        store.write_text("{}")
        if catalog.exists():
            catalog.unlink()

        runner.start()
        if runner.sig("provider") != 1:
            runner.exec("tap", "id:outlined:Settings")
            runner.exec("tap", "id:combobox:Provider")
            runner.exec("key", "End")
            runner.exec("key", "Enter")
            runner.exec("tap", "id:outlined:Back")
        assert runner.sig("provider") == 1
        print("provider selected: Kimi", flush=True)

        runner.exec("type", args.wish)
        assert runner.sig("draft") == args.wish, runner.sig("draft")
        runner.exec("tap", "id:iconleading:Send", wait=0.5)
        deadline = time.time() + 120
        while time.time() < deadline:
            if runner.sig("count") == 1 and runner.sig("status") == "" and len(runner.sig("turns", [])) == 2:
                break
            time.sleep(1.0)
        else:
            raise RuntimeError("Kimi did not answer the chat request")
        turns = runner.sig("turns")
        proposal = turn_text(turns[1])
        print(f"live Kimi proposal: {proposal}", flush=True)
        assert runner.count_label("Use for tool") == 1, "expected one Use for tool button on live reply"

        runner.exec("tap", "id:outlined:Use for tool", wait=0.6)
        draft = runner.sig("draft")
        assert draft and runner.sig("count") == 1, (draft, runner.sig("count"))
        print("Use for tool placed live proposal into draft", flush=True)

        t0 = time.time()
        runner.exec("tap", "id:iconleading:Create tool", wait=1.0)
        deadline = time.time() + 280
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
            raise RuntimeError(f"Kimi candidate failed: {runner.sig('diagnostic')}")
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
        assert runner.sig("selectedGenLabel") == "Generated by Kimi"
        accepted_source = runner.sig("acceptedSource")
        assert catalog.exists()
        cat_obj = json.loads(catalog.read_text())
        assert cat_obj["tools"][0].get("gen") == "Kimi"
        print("accepted Kimi tool with provenance and catalog entry", flush=True)

        runner.stop()
        runner.start()
        assert runner.sig("provider") == 1
        assert runner.sig("savedCount") == 1 and runner.sig("acceptedSource") == accepted_source
        texts_after = [turn_text(t) for t in (runner.sig("turns", []) or [])]
        assert args.wish in texts_after and proposal in texts_after and runner.sig("count") > 0, texts_after
        assert runner.has_label("Generated by Kimi")
        print(f"second session restored chat turns, Kimi provider, and accepted tool (total {time.time() - started:.1f}s)", flush=True)
        runner.stop()

        for sp in (store, catalog):
            if sp.exists():
                raw = sp.read_text()
                assert runner.key not in raw and runner.key[:12] not in raw
        print("OS_KIMI_SESSION_PROOF_PASSED")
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
