#!/usr/bin/env python3
"""PreToolUse hook: turn the repo's hard rules into enforcement.

Claude Code pipes the tool call as JSON on stdin. Exit 0 allows it; exit 2 blocks it and
the stderr text goes back to Claude as the reason.

Blocks:
  Bash  - `git push` or `git commit` while tools/check.py fails
        - `git add -A`, `git add .`, `git add --all` (stage explicit paths only)
        - force-push (`--force`, `-f`, `--force-with-lease`) unless the command starts with
          ALLOW_FORCE_PUSH=1, which Claude may add only after Dale's explicit yes
        - a push to main that carries rule, tool, hook or CI changes (AGENTS.md, CLAUDE.md, SECURITY.md,
          tools/, .claude/, .github/): those go through a PR (SECURITY.md)
  Write/Edit/MultiEdit/NotebookEdit
        - anything under a people/ or private/ folder (no personal information)
        - secret-bearing files: .env, *.pem, *.key, id_rsa*, id_ed25519*, secrets.h, credentials.h
Python 3.9+, standard library only.
"""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SECRET_NAMES = re.compile(r"(^|/)(\.env(\..*)?|id_(rsa|ed25519|ecdsa)(\.pub)?|.*\.(pem|key|p12|pfx)|secrets?\.h|credentials?\.h)$", re.I)


def block(reason: str) -> int:
    print(f"Blocked by W5500 repo hook: {reason}", file=sys.stderr)
    return 2


def check_bash(cmd: str) -> int:
    # Only police git commands that act on this repo.
    if not re.search(r"\bgit\b", cmd):
        return 0
    if re.search(r"\bgit\s+add\s+(-A\b|--all\b|\.(\s|$))", cmd):
        return block("stage explicit paths, never `git add -A` / `git add .` (SECURITY.md).")
    is_push = re.search(r"\bgit\b[^|;&]*\bpush\b", cmd)
    if is_push and re.search(r"(\s--force(-with-lease)?\b|\s-f\b|\s\+\S+:)", cmd):
        if not re.match(r"\s*ALLOW_FORCE_PUSH=1\s", cmd):
            return block("force-push needs Dale's explicit yes; then prefix the command with "
                         "ALLOW_FORCE_PUSH=1.")
    if is_push or re.search(r"\bgit\b[^|;&]*\bcommit\b", cmd):
        r = subprocess.run([sys.executable, str(ROOT / "tools" / "check.py")],
                           capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            return block("tools/check.py failed; fix these first:\n" + r.stdout.strip())
    if is_push and pushes_to_main(cmd):
        guarded = [f for f in unpushed_files() if GUARDED.match(f)]
        if guarded:
            return block("rules, tools, hooks and CI change only through a PR, not a push to main: "
                         + ", ".join(guarded[:5]))
    return 0


GUARDED = re.compile(r"^(AGENTS\.md|CLAUDE\.md|SECURITY\.md|tools/|\.claude/|\.github/)")


def git(*args) -> str:
    r = subprocess.run(["git", *args], capture_output=True, text=True, cwd=ROOT)
    return r.stdout.strip() if r.returncode == 0 else ""


def pushes_to_main(cmd: str) -> bool:
    if re.search(r"(\s|:)(refs/heads/)?main(\s|$)", cmd):
        return True
    explicit = re.search(r"\bpush\b(?:\s+-\S+)*\s+\S+\s+\S+", cmd)
    return not explicit and git("rev-parse", "--abbrev-ref", "HEAD") == "main"


def unpushed_files() -> list:
    out = git("diff", "--name-only", "origin/main...HEAD")
    return [f for f in out.splitlines() if f]


def check_path(path: str) -> int:
    if not path:
        return 0
    p = pathlib.Path(path)
    try:
        rel = p.resolve().relative_to(ROOT).as_posix()
    except ValueError:
        return 0  # outside this repo: not ours to police
    if re.search(r"(^|/)(people|private)(/|$)", rel):
        return block("no personal information in this repo, ever (SECURITY.md).")
    if SECRET_NAMES.search(rel):
        return block(f"{rel} looks like a secret-bearing file (SECURITY.md).")
    return 0


def main() -> int:
    try:
        event = json.load(sys.stdin)
    except json.JSONDecodeError:
        return 0  # not a tool event we understand; don't get in the way
    tool = event.get("tool_name", "")
    ti = event.get("tool_input") or {}
    if tool == "Bash":
        return check_bash(ti.get("command", ""))
    if tool in ("Write", "Edit", "MultiEdit", "NotebookEdit"):
        return check_path(ti.get("file_path") or ti.get("notebook_path") or "")
    return 0


if __name__ == "__main__":
    sys.exit(main())
