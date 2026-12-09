#!/usr/bin/env python3
"""Tests for tools/hooks/*.py. Run: python3 tools/test_hooks.py (CI runs it too).

Exit 0 if every case behaves as expected. Python 3.9+, standard library only.
"""
import json
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PRE = ROOT / "tools" / "hooks" / "pre_tool.py"


def run(script, payload):
    data = payload if isinstance(payload, str) else json.dumps(payload)
    return subprocess.run([sys.executable, str(script)], input=data, capture_output=True,
                          text=True, cwd=ROOT).returncode


def bash(cmd):
    return {"tool_name": "Bash", "tool_input": {"command": cmd}}


def write(path):
    return {"tool_name": "Write", "tool_input": {"file_path": str(path)}}


CASES = [
    ("git add -A blocked", bash("git add -A"), 2),
    ("git add . blocked", bash("git add ."), 2),
    ("git add explicit allowed", bash("git add src/w5500.c"), 0),
    ("force-push blocked", bash("git push --force origin main"), 2),
    ("force-with-lease blocked", bash("git push --force-with-lease"), 2),
    ("+refspec push blocked", bash("git push origin +a:main"), 2),
    ("force-push with the owner's yes allowed", bash("ALLOW_FORCE_PUSH=1 git push --force origin x"), 0),
    ("normal push allowed when check passes", bash("git -c push.negotiate=true push"), 0),
    ("push of a topic branch allowed", bash("git -c push.negotiate=true push -u origin claude/x"), 0),
    ("'main' in a commit message doesn't count", bash("git commit -m 'sync with main' && git push -u origin x"), 0),
    ("'main' in a comment doesn't count", bash("git push -u origin x  # rebased on main"), 0),
    ("'main' in a chained log doesn't count", bash("git push origin x; git log main..x"), 0),
    ("-f in a commit message doesn't count", bash("git commit -m 'drop -f flag' && git push -u origin x"), 0),
    ("rm -f after a push doesn't count", bash("git push -u origin x && rm -f /tmp/a"), 0),
    ("feature branch named like main allowed", bash("git push origin feature/main"), 0),
    ("+refspec without colon blocked", bash("git push origin +x"), 2),
    ("combined -uf blocked", bash("git push -uf origin x"), 2),
    ("force in a chained command blocked", bash("git fetch && git push --force origin x"), 2),
    ("git add . in a chain blocked", bash("cd src && git add ."), 2),
    ("git add ./components allowed", bash("git add ./components"), 0),
    ("sudo git push -f blocked", bash("sudo git push -f origin x"), 2),
    ("env git push -f blocked", bash("env git push -f origin x"), 2),
    ("subshell force-push blocked", bash("(git push -f origin x)"), 2),
    ("$( ) force-push blocked", bash("echo $(git push -f origin x)"), 2),
    ("xargs force-push blocked", bash("echo x | xargs git push -f"), 2),
    ("bash -c force-push blocked", bash("bash -c 'git push -f origin x'"), 2),
    ("--git-dir force-push blocked", bash("git --git-dir .git push --force"), 2),
    ("git add -Av blocked", bash("git add -Av"), 2),
    ("sudo git push of a branch allowed", bash("sudo git push -u origin x"), 0),
    ("bash -c ordinary push allowed", bash("bash -c 'git push -u origin x'"), 0),
    ("force-push after then blocked", bash("if true; then git push -f; fi"), 2),
    ("force-push in a loop blocked", bash("for b in x; do git push -f o $b; done"), 2),
    ("force-push in while blocked", bash("while true; do git push -f; done"), 2),
    ("eval force-push blocked", bash('eval "git push -f"'), 2),
    ("sudo -u root force-push blocked", bash("sudo -u root git push -f"), 2),
    ("non-git command allowed", bash("ls -la"), 0),
    ("people/ write blocked", write(ROOT / "docs" / "people" / "x.md"), 2),
    ("private/ write blocked", write(ROOT / "private" / "x.md"), 2),
    ("driver source edit allowed", write(ROOT / "src" / "w5500.c"), 0),
    ("secrets.h write blocked", write(ROOT / "include" / "secrets.h"), 2),
    (".env write blocked", write(ROOT / ".env"), 2),
    ("ssh key write blocked", write(ROOT / "id_ed25519"), 2),
    ("header edit allowed", {"tool_name": "Edit", "tool_input": {"file_path": str(ROOT / "include" / "w5500.h")}}, 0),
    ("write outside repo ignored", write("/tmp/.env"), 0),
    ("malformed input ignored", "not json", 0),
]


def main() -> int:
    failed = 0
    for name, payload, want in CASES:
        got = run(PRE, payload)
        ok = got == want
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name} (want {want}, got {got})")
    print(f"{len(CASES) - failed}/{len(CASES)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
