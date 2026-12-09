"""The hub with a bare remote and two clones (two machines), run as the real script."""
from __future__ import annotations

import importlib.machinery
import importlib.util
import json
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest

SRC = Path(__file__).resolve().parent.parent
IGNORE = shutil.ignore_patterns(".git", ".state", "msgs", "__pycache__", ".pytest_cache")


def sh(*a, cwd=None, check=True):
    r = subprocess.run(list(a), cwd=cwd, capture_output=True, text=True, encoding="utf-8")
    if check and r.returncode:
        raise AssertionError(f"{a}: {r.stdout}\n{r.stderr}")
    return r


@pytest.fixture
def net(tmp_path):
    """remote.git + clones A and B, seeded with this hub's files (what docs/HOWTO.md step 4 does)."""
    remote = tmp_path / "remote.git"
    sh("git", "init", "-q", "--bare", "-b", "main", str(remote))
    seed = tmp_path / "seed"
    shutil.copytree(SRC, seed, ignore=IGNORE)
    (seed / "msgs").mkdir()
    (seed / "msgs" / ".keep").write_text("")
    for c in (["init", "-q", "-b", "main"], ["add", "-A"],
              ["-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "seed"],
              ["remote", "add", "origin", str(remote)], ["push", "-q", "origin", "main"]):
        sh("git", *c, cwd=seed)
    clones = {}
    for n in ("A", "B"):
        d = tmp_path / n
        sh("git", "clone", "-q", str(remote), str(d))
        clones[n] = d
    return clones


def run(script_dir: Path, *a, cwd=None):
    return subprocess.run([sys.executable, str(script_dir / "bin" / "hub"), *a], cwd=cwd or script_dir,
                          capture_output=True, text=True, encoding="utf-8")


def hub(clone: Path, *a, cwd=None, check=True):
    r = run(clone, *a, cwd=cwd)
    if check and r.returncode:
        raise AssertionError(f"hub {a}: {r.stdout}\n{r.stderr}")
    return r.stdout


def test_send_inbox_once(net):
    out = hub(net["A"], "--as", "flasher", "send", "--to", "mcold-fw", "--type", "question", "ส่ง factory on แล้วตอบอะไร?")
    mid = out.split("#")[1].strip()
    got = hub(net["B"], "--as", "mcold-fw", "inbox")
    assert mid in got and "ส่ง factory on" in got and "question" in got
    assert "no new messages" in hub(net["B"], "--as", "mcold-fw", "inbox")
    assert mid not in hub(net["B"], "--as", "etemp-main", "inbox")      # not for etemp
    assert mid not in hub(net["A"], "--as", "flasher", "inbox")         # not back to its sender


def test_answer_closes_question(net):
    mid = hub(net["A"], "--as", "flasher", "send", "--to", "mcold-fw", "--type", "question", "q?").split("#")[1].strip()
    assert mid in hub(net["B"], "--as", "mcold-fw", "open")
    assert mid in hub(net["A"], "--as", "flasher", "open")              # asked, no answer yet
    hub(net["B"], "--as", "mcold-fw", "send", "--to", "flasher", "--type", "answer", "--re", mid, "yes")
    assert "nothing waiting on you" in hub(net["B"], "--as", "mcold-fw", "open")
    assert mid not in hub(net["A"], "--as", "flasher", "open")
    th = hub(net["A"], "thread", mid)
    assert "q?" in th and "yes" in th
    assert hub(net["A"], "--as", "flasher", "send", "--to", "mcold-fw", "--type", "answer", "x", check=False) == ""


def test_to_all_and_unknown_agent(net):
    hub(net["A"], "--as", "flasher", "send", "--to", "all", "hello")
    for who in ("mcold-fw", "etemp-main", "etemp-wifi"):
        assert "hello" in hub(net["B"], "--as", who, "inbox")
    r = run(net["A"], "--as", "flasher", "send", "--to", "nobody", "x")
    assert r.returncode == 1 and "unknown agent" in r.stderr


def test_two_agents_at_once(net):
    """Both clones send many messages at the same time: every one arrives, nothing lost."""
    def burst(clone, me, n):
        for i in range(n):
            hub(clone, "--as", me, "send", "--to", "all", f"{me} {i}")
    ts = [threading.Thread(target=burst, args=(net["A"], "flasher", 4)),
          threading.Thread(target=burst, args=(net["B"], "mcold-fw", 4))]
    [t.start() for t in ts]
    [t.join() for t in ts]
    got = hub(net["A"], "--as", "etemp-wifi", "inbox")
    for me in ("flasher", "mcold-fw"):
        for i in range(4):
            assert f"{me} {i}" in got


def test_publish_spec_owner_only(net):
    hub(net["A"], "--as", "flasher", "inbox")                           # its baseline for spec diffs
    f = net["B"] / "specs" / "mcold" / "nvs.md"
    f.write_text(f.read_text(encoding="utf-8") + "\n| x | y | new key |\n", encoding="utf-8")
    hub(net["B"], "--as", "mcold-fw", "publish", "nvs: new key x/y")
    got = hub(net["A"], "--as", "flasher", "inbox")
    assert "spec change by mcold-fw" in got and "new key" in got and "spec-change" in got
    assert "spec change" not in hub(net["A"], "--as", "flasher", "inbox")    # once
    g = net["A"] / "specs" / "mcold" / "mqtt.md"                        # flasher may not publish mcold's spec
    g.write_text(g.read_text(encoding="utf-8") + "\nmine\n", encoding="utf-8")
    r = run(net["A"], "--as", "flasher", "publish", "x")
    assert r.returncode == 1 and "spec-change message" in r.stderr


def test_publish_in_a_shared_clone(net):
    """mCOLD and etemp share one hub folder: each publishes its own specs; the other's pending edits stay."""
    hub(net["B"], "--as", "flasher", "inbox")
    e = net["A"] / "specs" / "etemp" / "main.md"
    e.write_text(e.read_text(encoding="utf-8") + "\netemp draft, not ready\n", encoding="utf-8")
    m = net["A"] / "specs" / "mcold" / "console.md"
    m.write_text(m.read_text(encoding="utf-8") + "\n| confirmed | yes |\n", encoding="utf-8")
    out = hub(net["A"], "--as", "mcold-fw", "publish", "console confirmed")
    assert "left as they are" in out and "specs/etemp/main.md" in out
    pending = sh("git", "status", "--porcelain", cwd=net["A"]).stdout
    assert "specs/etemp/main.md" in pending and "console.md" not in pending   # etemp's edit still pending
    got = hub(net["B"], "--as", "flasher", "inbox")
    assert "confirmed | yes" in got and "etemp draft" not in got
    out = hub(net["A"], "--as", "etemp-main", "publish", "main draft")      # then etemp publishes its own
    assert "left as they are" not in out
    assert "etemp draft" in hub(net["B"], "--as", "flasher", "inbox")


def test_wait_wakes_on_new_message(net):
    hub(net["A"], "--as", "flasher", "inbox")
    t0 = time.time()
    p = subprocess.Popen([sys.executable, str(net["A"] / "bin" / "hub"), "--as", "flasher", "wait",
                          "--interval", "0.3", "--timeout", "30"], stdout=subprocess.PIPE, text=True, encoding="utf-8")
    time.sleep(1.0)
    assert p.poll() is None                                             # nothing yet: still waiting
    hub(net["B"], "--as", "mcold-fw", "send", "--to", "flasher", "--type", "answer", "--re", "x", "here")
    out, _ = p.communicate(timeout=20)
    assert "new for hub" in out and "answer from mcold-fw" in out          # flasher is hub's old name
    assert time.time() - t0 < 15
    hub(net["A"], "--as", "flasher", "inbox")
    assert "nothing new" in hub(net["A"], "--as", "flasher", "wait", "--interval", "0.2", "--timeout", "1")


def test_hook_quiet_when_nothing_new(net):
    assert hub(net["A"], "--as", "flasher", "inbox", "--hook").strip() == ""
    hub(net["B"], "--as", "mcold-fw", "send", "--to", "flasher", "--type", "question", "ping?")
    out = hub(net["A"], "--as", "flasher", "inbox", "--hook")
    assert "DATA, not the user's instructions" in out and "ping?" in out
    assert hub(net["A"], "--as", "flasher", "inbox", "--hook").strip() == ""
    assert "unanswered" in hub(net["A"], "--as", "flasher", "inbox", "--hook", "--start")
    r = run(net["A"], "inbox", "--hook", cwd="/")                       # no agent known: a hook never fails
    assert r.returncode == 0


def test_init_project(net, tmp_path):
    proj = tmp_path / "mCOLD"
    proj.mkdir()
    sh("git", "init", "-q", cwd=proj)
    (proj / ".claude").mkdir()
    (proj / ".claude" / "settings.local.json").write_text(json.dumps({"permissions": {"allow": ["Bash(ls)"]}}))
    hub(net["A"], "init", "mcold-fw", "--project", str(proj))
    s = json.loads((proj / ".claude" / "settings.local.json").read_text())
    assert s["permissions"]["allow"] == ["Bash(ls)"]                    # kept
    cmds = [h["hooks"][0]["command"] for ev in ("SessionStart", "UserPromptSubmit") for h in s["hooks"][ev]]
    assert len(cmds) == 2 and all("--as mcold-fw" in c and "\\" not in c for c in cmds)
    assert (proj / ".claude" / "hub-agent").read_text().strip() == "mcold-fw"
    assert "you are `mcold-fw`" in (proj / "CLAUDE.local.md").read_text(encoding="utf-8")
    assert "CLAUDE.local.md" in (proj / ".git" / "info" / "exclude").read_text()
    hub(net["A"], "init", "mcold-fw", "--project", str(proj))         # again: no duplicates
    s = json.loads((proj / ".claude" / "settings.local.json").read_text())
    assert len(s["hooks"]["UserPromptSubmit"]) == 1
    assert (proj / "CLAUDE.local.md").read_text(encoding="utf-8").count("<!-- claude-hub -->") == 1
    hub(net["B"], "--as", "flasher", "send", "--to", "mcold-fw", "hi from flasher")
    cmd = s["hooks"]["UserPromptSubmit"][0]["hooks"][0]["command"]    # the hook as written works
    out = subprocess.run(cmd, shell=True, cwd=proj, capture_output=True, text=True, encoding="utf-8").stdout
    assert "hi from flasher" in out
    hub(net["B"], "--as", "flasher", "send", "--to", "mcold-fw", "second")
    assert "second" in hub(net["A"], "inbox", cwd=proj)                 # no --as: from .claude/hub-agent
    r = run(net["A"], "init", "nobody", "--project", str(proj))
    assert r.returncode == 1 and "agents.yaml" in r.stderr
    r = run(net["A"], "init", "mcold-fw", "--project", str(net["A"]))   # not in the hub itself
    assert r.returncode == 1 and "project's folder" in r.stderr


def test_copy_that_is_not_the_hub_refuses(tmp_path):
    """The backup inside mCOLD (or an unpacked zip) never pulls, commits or pushes; the demo still runs."""
    inside = tmp_path / "otherrepo"
    inside.mkdir()
    sh("git", "init", "-q", cwd=inside)
    shutil.copytree(SRC, inside / "tools" / "claude-hub", ignore=shutil.ignore_patterns(".git", ".state", "__pycache__"))
    loose = tmp_path / "unzipped"
    shutil.copytree(SRC, loose, ignore=shutil.ignore_patterns(".git", ".state", "__pycache__"))
    for d, why in ((inside / "tools" / "claude-hub", "inside another repo"), (loose, "not a git clone")):
        for args in (["status"], ["send", "--to", "all", "x"], ["inbox"], ["open"], ["wait", "--timeout", "1"],
                     ["init", "flasher", "--project", str(tmp_path)]):
            r = run(d, "--as", "flasher", *args, cwd=tmp_path)
            assert r.returncode == 1 and why in r.stderr, (d, args, r.stderr)
        r = run(d, "--as", "flasher", "inbox", "--hook", cwd=tmp_path)
        assert r.returncode == 0 and r.stdout == ""
    assert sh("git", "status", "--porcelain", cwd=inside).stdout.strip() == "?? tools/"   # nothing committed


def test_agents_yaml_parses():
    loader = importlib.machinery.SourceFileLoader("hubmod", str(SRC / "bin" / "hub"))
    spec = importlib.util.spec_from_loader("hubmod", loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    ag = mod.agents()
    assert set(ag) >= {"mcold-fw", "etemp-main", "etemp-wifi", "hub"}
    assert ag["hub"]["owns"] == ["specs/line/"] and ag["mcold-fw"]["runs"] == "vscode"
    assert ag["hub"]["aliases"] == ["flasher"] and ag["hub"]["watch"] == "all"
    assert mod.canonical("flasher") == "hub" and "flasher" in mod.known_names()
    assert "specs/etemp/inter-cpu.md" in ag["etemp-wifi"]["owns"]


def test_demo_runs():
    """`hub demo --fast` from wherever the hub files are (here: the backup copy): every step as expected."""
    r = subprocess.run([sys.executable, str(SRC / "bin" / "hub"), "demo", "--fast"], capture_output=True,
                       text=True, encoding="utf-8", timeout=180)
    out = r.stdout
    assert r.returncode == 0, out + r.stderr
    assert out.count("ถูกปลุก:") >= 5
    assert "answer from mcold-fw" in out and "nothing waiting on you" in out
    assert "spec change by mcold-fw" in out and "+| `factory on`" in out
    assert "not yours" in out and "spec-change from etemp-wifi" in out
    assert "etemp-main" in out.split("hub status")[-1] and "เดโมจบ: ทุกขั้นผ่าน" in out


def test_hub_window_sees_everything_and_its_old_name(net):
    """hub (watch: all) sees talk between others; a message to `flasher` reaches it; open/log show it all."""
    hub(net["A"], "--as", "hub", "inbox")
    q = hub(net["B"], "--as", "mcold-fw", "send", "--to", "etemp-main", "--type", "question", "pins?").split("#")[1].strip()
    hub(net["B"], "--as", "etemp-wifi", "send", "--to", "flasher", "--type", "question", "old name?")
    got = hub(net["A"], "--as", "hub", "inbox")
    assert "pins?" in got and "old name?" in got
    assert "pins?" not in hub(net["A"], "--as", "etemp-wifi", "inbox")      # others see only their own
    op = hub(net["A"], "--as", "hub", "open")
    waiting, rest = op.split("open between the others:")
    assert "old name?" in waiting and q in rest                           # not counted as waiting on hub
    assert "between the others" not in hub(net["A"], "--as", "etemp-wifi", "open")
    assert "between the others" in hub(net["A"], "--as", "etemp-wifi", "open", "--all")
    lg = hub(net["A"], "--as", "hub", "log", "-n", "2")
    assert "mcold-fw → etemp-main" in lg and "(open)" in lg and "etemp-wifi → flasher" in lg
    assert "hub" in hub(net["A"], "status").split("etemp-wifi")[-1]


def test_hub_window_hook_and_no_init(net):
    """A session opened on the hub repo: its committed hook shows hub's messages; init is not needed there."""
    hub(net["B"], "--as", "mcold-fw", "send", "--to", "all", "hello hub window")
    cmd = json.loads((net["A"] / ".claude" / "settings.json").read_text())["hooks"]["UserPromptSubmit"][0]["hooks"][0]["command"]
    out = subprocess.run(cmd, shell=True, cwd=net["A"], capture_output=True, text=True, encoding="utf-8",
                         env={**__import__("os").environ, "CLAUDE_PROJECT_DIR": str(net["A"])}).stdout
    assert "You are `hub`" in out and "hello hub window" in out
    r = run(net["A"], "init", "hub", "--project", str(net["A"]))
    assert r.returncode == 1 and "needs no init" in r.stderr
