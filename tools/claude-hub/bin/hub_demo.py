"""`hub demo`: four machines talk through the hub, every step a real `hub` command.

A throwaway folder holds remote.git (standing in for GitHub) and one clone per agent: flasher,
mcold-fw, etemp-main, etemp-wifi. Nothing here touches the real hub or GitHub.
The messages and values in the story are examples, not firmware facts.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

AGENTS = ("flasher", "mcold-fw", "etemp-main", "etemp-wifi")
COLOR = {"flasher": "36", "mcold-fw": "33", "etemp-main": "35", "etemp-wifi": "32", None: "1"}


class Demo:
    def __init__(self, hub_dir: Path, fast: bool, record: str | None, keep: bool):
        self.src, self.fast, self.keep = hub_dir, fast, keep
        self.pause = 0.0 if fast else 1.6
        self.interval = 0.2 if fast else 1.0
        self.t0 = time.time()
        self.events: list[dict] = []
        self.record = record
        self.lock = threading.Lock()
        self.color = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None
        if self.color and os.name == "nt":
            os.system("")                     # turn on ANSI colours in a Windows console
        self.root = Path(tempfile.mkdtemp(prefix="claude-hub-demo-"))
        self.clones: dict[str, Path] = {}
        self.waits: dict[str, subprocess.Popen] = {}
        self.ok = True

    # ---- output ----------------------------------------------------------------------
    def emit(self, who, kind: str, text: str) -> None:
        with self.lock:
            self.events.append({"t": round(time.time() - self.t0, 2), "who": who, "kind": kind, "text": text})
            tag = f"[{who}]" if who else "==>"
            if self.color:
                tag = f"\033[{COLOR.get(who, '1')}m{tag}\033[0m"
            pad = " " * (len(f"[{who}]") if who else 3)
            lines = text.splitlines() or [""]
            if kind == "narr":
                print()
            print(f"{tag} {lines[0]}")
            for l in lines[1:]:
                print(f"{pad} {l}")
            sys.stdout.flush()

    def say(self, text: str) -> None:
        self.emit(None, "narr", text)
        time.sleep(self.pause)

    # ---- the machines ----------------------------------------------------------------
    def git(self, *a, cwd=None):
        subprocess.run(["git", *a], cwd=cwd, check=True, capture_output=True)

    def setup(self) -> None:
        remote = self.root / "remote.git"
        self.git("init", "-q", "--bare", "-b", "main", str(remote))
        seed = self.root / "seed"
        shutil.copytree(self.src, seed, ignore=shutil.ignore_patterns(
            ".git", ".state", "msgs", "__pycache__", ".pytest_cache", "tests"))
        (seed / "msgs").mkdir()
        (seed / "msgs" / ".keep").write_text("")
        self.git("init", "-q", "-b", "main", cwd=seed)
        self.git("add", "-A", cwd=seed)
        self.git("-c", "user.name=demo", "-c", "user.email=demo@claude-hub.local", "commit", "-q", "-m", "seed", cwd=seed)
        self.git("remote", "add", "origin", str(remote), cwd=seed)
        self.git("push", "-q", "origin", "main", cwd=seed)
        for a in AGENTS:
            d = self.root / a
            self.git("clone", "-q", str(remote), str(d))
            self.clones[a] = d

    def env(self) -> dict:
        return {k: v for k, v in os.environ.items() if k != "CLAUDE_HUB_AGENT"}

    def hub(self, who: str, *args: str, show: bool = True, expect_fail: bool = False, max_lines: int = 18) -> str:
        self.emit(who, "cmd", "$ " + " ".join(a if " " not in a else f'"{a}"' for a in ["hub", *args]))
        r = subprocess.run([sys.executable, str(self.clones[who] / "bin" / "hub"), "--as", who, *args],
                           cwd=self.clones[who], capture_output=True, text=True, encoding="utf-8", env=self.env())
        out = (r.stdout + r.stderr).strip()
        if (r.returncode != 0) != expect_fail:
            self.ok = False
            self.emit(who, "err", f"(exit {r.returncode}, not expected) {out}")
            return out
        if show and out:
            lines = out.splitlines()
            if len(lines) > max_lines:
                lines = lines[:max_lines] + [f"... ({len(lines) - max_lines} more lines)"]
            self.emit(who, "err" if expect_fail else "out", "\n".join(lines))
        time.sleep(self.pause / 2)
        return out

    def start_wait(self, who: str) -> None:
        self.emit(who, "cmd", f"$ hub wait      (เบื้องหลัง: เช็คทุก {self.interval:g} วินาที ในของจริง 15)")
        p = subprocess.Popen([sys.executable, str(self.clones[who] / "bin" / "hub"), "--as", who, "wait",
                              "--interval", str(self.interval), "--timeout", "120"],
                             cwd=self.clones[who], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True, encoding="utf-8", env=self.env())
        self.waits[who] = p

        def watch():
            out = p.stdout.read().strip()
            p.wait()
            self.emit(who, "wake", "⏰ ถูกปลุก: " + out.replace("[claude-hub] ", ""))
        threading.Thread(target=watch, daemon=True).start()

    def until_awake(self, who: str, timeout: float = 60) -> None:
        try:
            self.waits[who].wait(timeout)
        except subprocess.TimeoutExpired:
            self.ok = False
            self.emit(who, "err", "ไม่ถูกปลุกภายในเวลา")
        time.sleep(0.3)                       # let the watcher print first

    def edit(self, who: str, rel: str, old: str, new: str) -> None:
        f = self.clones[who] / rel
        t = f.read_text(encoding="utf-8")
        f.write_text(t.replace(old, new, 1) if old in t else t + "\n" + new + "\n", encoding="utf-8")
        self.emit(who, "cmd", f"(Claude แก้ไฟล์ {rel})")

    # ---- the story ---------------------------------------------------------------------
    def run(self) -> int:
        self.say("เดโม claude-hub: 4 เครื่องคุยกันผ่าน hub (ทุกขั้นเป็นคำสั่ง hub จริง)\n"
                 "ข้อความและค่าในเดโมเป็นตัวอย่าง ไม่ใช่ข้อเท็จจริงของ firmware\n"
                 f"GitHub จำลอง + clone 4 ชุด อยู่ใน {self.root.as_posix()}")
        self.setup()
        self.hub("flasher", "status")

        self.say("1) Claude ฝั่ง firmware mCOLD เปิด VS Code ทิ้งไว้ และรัน hub wait เบื้องหลัง")
        self.hub("flasher", "inbox", show=False)
        self.start_wait("mcold-fw")
        time.sleep(self.pause)

        self.say("2) เว็บสายผลิต (flasher) ถาม mcold-fw แล้วรอคำตอบด้วย hub wait")
        t_ask = time.time()
        out = self.hub("flasher", "send", "--to", "mcold-fw", "--type", "question", "--spec", "specs/mcold/console.md",
                       "ที่ console ของกล่อง: พิมพ์ `factory on` แล้วกล่องตอบข้อความอะไร? ค่ายังอยู่หลังรีสตาร์ทไหม?")
        qid = out.split("#")[-1].strip()
        self.start_wait("flasher")

        self.say("3) mcold-fw ถูกปลุก: hook ใส่ข้อความให้ Claude เห็นแบบนี้ แล้ว Claude อ่านโค้ดตัวเองและตอบ")
        self.until_awake("mcold-fw")
        self.hub("mcold-fw", "inbox", "--hook", max_lines=12)
        self.hub("mcold-fw", "send", "--to", "flasher", "--type", "answer", "--re", qid,
                 "(ตัวอย่าง) ตอบว่า `factory mode on` · ค่า factory/on=1 อยู่ต่อหลังรีสตาร์ท · ดูจาก console.cpp ของ dev.66")

        self.say("4) flasher ถูกปลุก อ่านคำตอบ ไม่มีคำถามค้าง")
        self.until_awake("flasher")
        rt = time.time() - t_ask
        self.hub("flasher", "inbox", max_lines=8)
        self.hub("flasher", "open")
        self.emit(None, "ok", f"ถาม → อีกฝั่งถูกปลุก → ตอบ → ได้คำตอบ: {rt:.1f} วินาที"
                              + ("" if self.fast else "  (ของจริงเช็คทุก 15 วินาที: ประมาณ 15–40 วินาที)"))

        self.say("5) mcold-fw แก้สเปกของตัวเองให้ตรงกับคำตอบ แล้ว publish → flasher เห็นสิ่งที่เปลี่ยน")
        self.edit("mcold-fw", "specs/mcold/console.md",
                  "| `factory on` | `factory mode on` (**to confirm**: exact text, and does `factory/on` survive a reboot? 15:40 says yes) | dev.65 |",
                  "| `factory on` | `factory mode on`; `factory/on` survives a reboot (demo example) | dev.65 |")
        self.hub("mcold-fw", "publish", "console: factory on reply confirmed (dev.66)")
        self.hub("flasher", "inbox", max_lines=26)

        self.say("6) etemp ทั้งสองเครื่องเปิด session (hook แสดงของค้าง) แล้วรอ · flasher ขอให้กรอกสเปก etemp")
        for a in ("etemp-main", "etemp-wifi"):
            self.hub(a, "inbox", "--hook", "--start", max_lines=6)
            self.start_wait(a)
        time.sleep(self.pause)
        rq = self.hub("flasher", "send", "--to", "etemp-main,etemp-wifi", "--type", "request", "--spec", "specs/etemp/",
                      "ช่วยกรอก specs/etemp/ : แต่ละ CPU flash อย่างไร, ค่าอะไรเขียนลงกล่องตอนผลิต, คุยกับ server อย่างไร")
        rid = rq.split("#")[-1].strip()
        self.until_awake("etemp-main")
        self.until_awake("etemp-wifi")
        self.hub("etemp-main", "inbox", show=False)
        self.edit("etemp-main", "specs/etemp/inter-cpu.md", "สถานะ: ว่าง — รอ etemp-main + etemp-wifi กรอก",
                  "สถานะ: ร่าง (etemp-main) — ค่าตัวอย่างในเดโม\n\n| link | value |\n|---|---|\n"
                  "| wires | UART1 TX/RX + RESET + BOOT of the Wi-Fi CPU |\n| speed | 115200 8N1 |\n"
                  "| flashing | main CPU puts the Wi-Fi CPU in download mode and forwards the image |")
        self.hub("etemp-main", "publish", "inter-cpu: first draft (UART link, who flashes whom)")
        self.hub("etemp-main", "send", "--to", "flasher", "--type", "answer", "--re", rid,
                 "(ตัวอย่าง) กรอก inter-cpu.md แล้ว (ร่าง) · main.md กับ nvs.md ตามมาวันนี้")

        self.say("7) mcold-fw เปิด session ใหม่: hook แสดงสเปก etemp ที่เพิ่งเปลี่ยน แล้วรอต่อ\n"
                 "   etemp-wifi ลองแก้สเปกของ mCOLD → hub ไม่ยอม (ไม่ใช่เจ้าของ) → ส่งคำขอไปให้เจ้าของแทน")
        self.hub("mcold-fw", "inbox", "--hook", "--start", max_lines=10)
        self.start_wait("mcold-fw")
        self.hub("etemp-wifi", "inbox", show=False)
        self.edit("etemp-wifi", "specs/mcold/mqtt.md", "## Broker 2", "(etemp-wifi was here)\n\n## Broker 2")
        self.hub("etemp-wifi", "publish", "mqtt: add a note", expect_fail=True)
        subprocess.run(["git", "checkout", "--", "specs/mcold/mqtt.md"], cwd=self.clones["etemp-wifi"], capture_output=True)
        self.hub("etemp-wifi", "send", "--to", "mcold-fw", "--type", "spec-change", "--spec", "specs/mcold/mqtt.md",
                 "ขอให้ระบุใน mqtt.md ว่า status ส่งทุกกี่วินาทีตอนโหมดโรงงาน etemp จะใช้ค่าเดียวกัน")
        self.until_awake("mcold-fw")
        self.hub("mcold-fw", "inbox", max_lines=8)

        self.say("8) สรุป: คุยกันเป็นเรื่อง (thread), ใครส่งล่าสุดเมื่อไร, และข้อความทั้งหมดเป็นไฟล์ใน msgs/")
        self.hub("flasher", "thread", qid)
        self.hub("flasher", "status")
        files = sorted(p.relative_to(self.clones["flasher"]).as_posix()
                       for p in (self.clones["flasher"] / "msgs").rglob("*.md"))
        self.emit("flasher", "out", "\n".join(files))
        self.emit(None, "ok" if self.ok else "err", "เดโมจบ: ทุกขั้นผ่าน" if self.ok else "เดโมจบ: มีขั้นที่ไม่เป็นไปตามคาด")
        return 0 if self.ok else 1

    def close(self) -> None:
        for p in self.waits.values():
            if p.poll() is None:
                p.kill()
        if self.record:
            Path(self.record).write_text("\n".join(json.dumps(e, ensure_ascii=False) for e in self.events) + "\n",
                                         encoding="utf-8")
        if self.keep:
            print(f"\n(เก็บไว้ที่ {self.root.as_posix()})")
        else:
            shutil.rmtree(self.root, ignore_errors=True)


def run(hub_dir: Path, fast: bool = False, record: str | None = None, keep: bool = False) -> int:
    d = Demo(hub_dir, fast, record, keep)
    try:
        return d.run()
    finally:
        d.close()
