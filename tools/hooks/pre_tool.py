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


SEPARATORS = {"&&", "||", ";", "|", "&", "(", ")", "\n"}
WRAPPERS = {"sudo", "env", "command", "builtin", "time", "nohup", "exec", "xargs", "nice",
            "timeout", "stdbuf", "doas"}
KEYWORDS = {"if", "then", "else", "elif", "do", "while", "until", "!", "{"}
VALUE_FLAGS = {"-u", "-g", "-C", "-h", "-p", "-U", "-r", "-t", "-s"}  # sudo/doas/env options with a value
SHELLS = {"sh", "bash", "zsh", "dash", "ksh"}
GIT_VALUE_OPTS = {"-c", "-C", "--git-dir", "--work-tree", "--namespace", "--exec-path",
                  "--super-prefix", "--config-env"}


def segments(cmd: str) -> list:
    """Split a shell command into simple commands, with quotes and comments removed.

    Text inside quotes (commit messages) and after # never counts as a git argument;
    ( ) and $( ) are split like ; so subshells are checked too."""
    try:
        lex = shlex.shlex(cmd.replace("\n", " ; "), posix=True, punctuation_chars=";&|()")
        lex.whitespace_split = True
        lex.commenters = "#"
        tokens = list(lex)
    except ValueError:  # unbalanced quotes: fall back to a plain split
        tokens = cmd.replace("(", " ( ").replace(")", " ) ").split()
    out, cur = [], []
    for t in tokens:
        t = t.strip("`")
        if t in SEPARATORS or (t and set(t) <= set(";&|()")):
            if cur:
                out.append(cur)
            cur = []
        elif t and t not in ("$", "!", "{", "}"):
            cur.append(t.lstrip("$"))
    if cur:
        out.append(cur)
    return out


def git_calls(cmd: str, depth: int = 0):
    """Yield (env, subcommand, args) for every git command in cmd, looking through
    wrappers (sudo, env, xargs, time ...) and `sh -c '...'` strings."""
    for seg in segments(cmd):
        i, env = 0, []
        while i < len(seg):
            w = seg[i]
            if re.match(r"^[A-Za-z_]\w*=", w):
                env.append(w)
                i += 1
            elif w in KEYWORDS:
                i += 1
            elif pathlib.PurePath(w).name in WRAPPERS:
                i += 1
                while i < len(seg) and seg[i].startswith("-"):
                    i += 2 if seg[i] in VALUE_FLAGS else 1
                if pathlib.PurePath(w).name == "timeout" and i < len(seg):
                    i += 1  # duration
            else:
                break
        if i >= len(seg):
            continue
        name = pathlib.PurePath(seg[i]).name
        if name == "eval" and depth < 3:
            yield from git_calls(" ".join(seg[i + 1:]), depth + 1)
            continue
        if name in SHELLS and depth < 3:
            rest = seg[i + 1:]
            for j, a in enumerate(rest):
                if a.startswith("-") and "c" in a[1:] and not a.startswith("--") and j + 1 < len(rest):
                    yield from git_calls(rest[j + 1], depth + 1)
                    break
            continue
        if name != "git":
            continue
        i += 1
        while i < len(seg) and seg[i].startswith("-"):
            i += 2 if seg[i] in GIT_VALUE_OPTS else 1
        if i < len(seg):
            yield env, seg[i], seg[i + 1:]


def adds_everything(args: list) -> bool:
    return any(a in ("--all", ".", "./") or re.match(r"^-[a-zA-Z]*A", a) for a in args)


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
    for env, sub, args in git_calls(cmd):
        if sub == "add" and adds_everything(args):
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
