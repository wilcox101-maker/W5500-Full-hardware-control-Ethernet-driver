# W5500-Full-hardware-control-Ethernet-driver: rules for agents

ESP-IDF driver for the WIZnet W5500 (`components/w5500_native`). Owner: the owner (`wilcox101-maker`).
Overseer: **Claudius Maximus** (repo `wilcox101-maker/Claudius-Maximus`). Working role here: **DRIVER**
(ESP32 Driver Engineer). Consumer: Poseidon Node:Buoy (PSPE owns that integration). Rules shared by every project (order of work,
evidence, letters, git, sessions, lessons learned): Claudius-Maximus `docs/agent-rules.md`; these rules win.

## Hard rules
1. **No secrets, ever.** No tokens, keys, passwords or Wi-Fi credentials in source; use an untracked
   `secrets.h`. `tools/check.py`, the pre-tool hook and CI enforce this (`SECURITY.md`).
2. **No personal information.** Stay pseudonymous as `wilcox101-maker`.
3. **No binaries.** No `.bin`/`.elf`/build output in git.
4. **Source first** (the owner, 2026-12-13): before any test, bench step, fix or design choice, read the primary source
   (W5500 datasheet, WIZnet ioLibrary, ESP-IDF source) and check how other drivers (e.g. espressif/esp-eth-drivers)
   solved it; cite both in `docs/VERIFICATION.md` or the PR. Nothing that rests on a guess runs.
5. **The owner decides**, as a plain yes/no: anything irreversible (deletions, force-push, history rewrites,
   firmware or device writes, security or account changes, spending) and changes to `AGENTS.md`/`CLAUDE.md`.

## Workflow
- One topic per branch, small PRs with evidence (build output, host tests, bench result). Never push to `main`.
- Run `python3 tools/check.py` before every push; git rules in agent-rules §6.
- Claudius merges after green CI and review.
- Code is complete and runnable; state the ESP-IDF versions it builds on and flag version breakage.
- Nothing is "verified" until it has run on hardware; record bench results in `docs/VERIFICATION.md`.
