# Security and repo protection

This repo is private. GitHub branch protection and rulesets need GitHub Pro for a private repo,
so protection here is enforced in three layers instead:

1. **Claude Code hooks** (`.claude/settings.json`, `tools/hooks/pre_tool.py`), active in every Claude
   session in this repo. They block `git add -A` / `git add .`, force-push without the owner's
   explicit yes, commits or pushes while `tools/check.py` fails, writes to secret-bearing files or
   `people/` / `private/` folders, and direct pushes to `main` that change rules, tools or CI.
2. **`tools/check.py`**, run by the hook and by CI on every push and PR: no tokens, keys or
   passwords in tracked files, no secret-bearing files, no committed build outputs or firmware images.
3. **`.gitignore`** keeps `secrets.h`, `.env`, keys and build outputs out of git (to be extended once PR #1 lands).

Wi-Fi or network credentials for testing go in an untracked `secrets.h` (ignored), never in source.

Changes to this file, `tools/`, `.claude/` and `.github/` go through a pull request.
Report a security problem to the owner privately, not in a public issue.
