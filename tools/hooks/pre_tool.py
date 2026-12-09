#!/usr/bin/env python3
"""PreToolUse hook: turn the repo's hard rules into enforcement.

Claude Code pipes the tool call as JSON on stdin. Exit 0 allows it; exit 2 blocks it and
the stderr text goes back to Claude as the reason.

Blocks:
  Bash  - `git push` or `git commit` while tools/check.py fails
        - `git add -A`, `git add .`, `git add --all` (stage explicit paths only)
        - force-push (`--force`, `-f`, `--force-with-lease`) unless the command starts with
          ALLOW_FORCE_PUSH=1, which Claude may add only after the owner's explicit yes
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
import shlex
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SECRET_NAMES = re.compile(r"(^|/)(\.env(\..*)?|id_(rsa|ed25519|ecdsa)(\.pub)?|.*\.(pem|key|p12|pfx)|secrets?\.h|credentials?\.h)$", re.I)


def block(reason: str) -> int:
    print(f"Blocked by W5500 repo hook: {reason}", file=sys.stderr)
    return 2


SEPARATORS = {"&&", "||", ";", "|", "&", "\n"}


def segments(cmd: str) -> list:
    """Split a shell command into simple commands, with quotes and comments removed.

    Text inside quotes (commit messages) and after # never counts as a git argument."""
    try:
        lex = shlex.shlex(cmd.replace("\n", " ; "), posix=True, punctuation_chars=";&|")
        lex.whitespace_split = True
        lex.commenters = "#"
        tokens = list(lex)
    except ValueError:  # unbalanced quotes: fall back to a plain split
        tokens = cmd.split()
    out, cur = [], []
    for t in tokens:
        if t in SEPARATORS or set(t) <= set(";&|"):
            if cur:
                out.append(cur)
            cur = []
        else:
            cur.append(t)
    if cur:
        out.append(cur)
    return out


def git_sub(seg: list):
    """Return (env, subcommand, args) for a `git ...` segment, else None."""
    i = 0
    env = []
    while i < len(seg) and re.match(r"^[A-Za-z_]\w*=", seg[i]):
        env.append(seg[i])
        i += 1
    if i >= len(seg) or pathlib.PurePath(seg[i]).name != "git":
        return None
    i += 1
    while i < len(seg) and seg[i].startswith("-"):
        i += 2 if seg[i] in ("-c", "-C") else 1
    if i >= len(seg):
        return None
    return env, seg[i], seg[i + 1:]


def is_force(args: list) -> bool:
    for a in args:
        if a.startswith("--force") or a == "--mirror":
            return True
        if re.match(r"^-[a-zA-Z]*f[a-zA-Z]*$", a):
            return True
        if a.startswith("+"):
            return True
    return False


def targets_main(args: list) -> bool:
    pos = [a for a in args if not a.startswith("-")]
    refspecs = pos[1:]
    if not refspecs:
        return git("rev-parse", "--abbrev-ref", "HEAD") == "main"
    for r in refspecs:
        dst = r.lstrip("+").split(":")[-1]
        if dst in ("main", "refs/heads/main"):
            return True
        if ":" not in r and dst == "HEAD" and git("rev-parse", "--abbrev-ref", "HEAD") == "main":
            return True
    return False


def check_bash(cmd: str) -> int:
    if not re.search(r"\bgit\b", cmd):
        return 0
    pushes, commits = [], False
    for seg in segments(cmd):
        g = git_sub(seg)
        if not g:
            continue
        env, sub, args = g
        if sub == "add" and any(a in ("-A", "--all", ".") for a in args):
            return block("stage explicit paths, never `git add -A` / `git add .` (SECURITY.md).")
        if sub == "push":
            if is_force(args) and "ALLOW_FORCE_PUSH=1" not in env:
                return block("force-push needs the owner's explicit yes; then prefix the git "
                             "command with ALLOW_FORCE_PUSH=1.")
            pushes.append(args)
        if sub == "commit":
            commits = True
    if pushes or commits:
        r = subprocess.run([sys.executable, str(ROOT / "tools" / "check.py")],
                           capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            return block("tools/check.py failed; fix these first:\n" + r.stdout.strip())
    if any(targets_main(a) for a in pushes):
        guarded = [f for f in unpushed_files() if GUARDED.match(f)]
        if guarded:
            return block("rules, tools, hooks and CI change only through a PR, not a push to main: "
                         + ", ".join(guarded[:5]))
    return 0


GUARDED = re.compile(r"^(AGENTS\.md|CLAUDE\.md|SECURITY\.md|tools/|\.claude/|\.github/)")


def git(*args) -> str:
    r = subprocess.run(["git", *args], capture_output=True, text=True, cwd=ROOT)
    return r.stdout.strip() if r.returncode == 0 else ""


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
