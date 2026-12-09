# Claude: session rules for W5500-Full-hardware-control-Ethernet-driver

@AGENTS.md

- Commit as the default `Claude <noreply@anthropic.com>` and end each message with
  `Co-Authored-By: wilcox101-maker <262863930+wilcox101-maker@users.noreply.github.com>`.
- Push with `git -c push.negotiate=true push -u origin <branch>`; open PRs for Claudius to merge.
- At the start and after each task, check letters: `python3 tools/letters.py inbox DRIVER` in Claudius-Maximus.
- Host tests: `make -C test/host`. Builds: `examples/demo` with `idf.py set-target <chip> build`.
