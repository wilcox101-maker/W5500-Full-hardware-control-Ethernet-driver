#!/usr/bin/env python3
"""Repo rule checks. Run before every push; CI and the pre-tool hook run the same thing.

Checks:
  1. No secrets in any tracked or staged text file (tokens, keys, quoted Wi-Fi or other
     passwords, passwords in sdkconfig). Untracked files (local build output) are not checked.
  2. No secret-bearing files tracked (.env, *.pem, *.key, secrets.h, credentials.h, SSH keys).
  3. No build outputs or firmware images tracked (.bin, .elf, .hex, .map, .o, .a, .uf2).
  4. .claude/settings.json is valid JSON.
Exit code 0 = pass, 1 = fail. Python 3.9+, standard library only.
"""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

SECRET_PATTERNS = {
    "GitHub token": re.compile(r"\b(gh[pousr]_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{40,})\b"),
    "OpenAI/Anthropic-style key": re.compile(r"\bsk-(ant-)?[A-Za-z0-9_-]{20,}\b"),
    "AWS access key": re.compile(r"\bAKIA[0-9A-Z]{16}\b"),
    "Slack token": re.compile(r"\bxox[abpr]-[A-Za-z0-9-]{10,}\b"),
    "Private key": re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----"),
    "Password assignment": re.compile(r"(?i)\b\w*(password|passwd|pwd|psk)\w*\s*[:=]\s*[\"'][^\s\"']{4,}[\"']"),
    "Password in sdkconfig": re.compile(r"(?i)^CONFIG_\w*(PASS|PSK|SECRET|TOKEN|API_?KEY)\w*=\"[^\"]{4,}\"", re.M),
    "Password #define": re.compile(r"(?i)#define\s+\w*(PASS|PASSWORD|PSK|SECRET|TOKEN|API_?KEY)\w*\s+\"[^\"]{4,}\""),
    "Card-like number": re.compile(r"(?<![\w-])\d{4}([ -]?)\d{4}\1\d{4}\1\d{3,4}(?![\w-])"),
}
TEXT_EXT = {".md", ".py", ".yml", ".yaml", ".json", ".txt", ".toml", ".cfg", ".ini", ".c", ".h",
            ".cc", ".cpp", ".hpp", ".ino", ".s", ".S", ".cmake", ".sh", ".ps1", ".defaults", ""}
SECRET_FILE = re.compile(r"(^|/)(\.env(\..*)?|id_(rsa|ed25519|ecdsa)(\.pub)?|secrets?\.h|credentials?\.h|.*\.(pem|key|p12|pfx))$", re.I)
BINARY_EXT = {".bin", ".elf", ".hex", ".map", ".o", ".a", ".uf2", ".img"}


def tracked_files() -> list:
    try:
        out = subprocess.run(["git", "ls-files", "-c"], cwd=ROOT,
                             capture_output=True, text=True, check=True).stdout
        return [f for f in out.splitlines() if f]
    except (subprocess.CalledProcessError, FileNotFoundError):
        return [p.relative_to(ROOT).as_posix() for p in ROOT.rglob("*")
                if p.is_file() and ".git" not in p.parts]


def main() -> int:
    errors = []
    settings = ROOT / ".claude" / "settings.json"
    if settings.exists():
        try:
            json.loads(settings.read_text(encoding="utf-8"))
        except json.JSONDecodeError as e:
            errors.append(f".claude/settings.json is not valid JSON: {e}")

    for rel in tracked_files():
        f = ROOT / rel
        if SECRET_FILE.search(rel):
            errors.append(f"{rel} looks like a secret-bearing file; keep it out of git")
        if f.suffix.lower() in BINARY_EXT:
            errors.append(f"{rel} is a build output or firmware image; don't commit binaries")
        if f.name.startswith("sdkconfig"):
            pass  # sdkconfig, sdkconfig.defaults, sdkconfig.ci.*: always scan
        elif f.suffix not in TEXT_EXT and f.suffix.lower() not in TEXT_EXT:
            continue
        if not f.exists() or rel == "tools/check.py":
            continue
        try:
            body = f.read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue
        for label, rx in SECRET_PATTERNS.items():
            for m in rx.finditer(body):
                line_no = body.count("\n", 0, m.start()) + 1
                errors.append(f"possible {label} in {rel}:{line_no}")

    if errors:
        print("check.py: FAIL")
        for e in errors:
            print(f"  - {e}")
        return 1
    print("check.py: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
