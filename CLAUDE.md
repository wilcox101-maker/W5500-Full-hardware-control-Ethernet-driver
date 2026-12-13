# Claude: session rules for W5500-Full-hardware-control-Ethernet-driver

@AGENTS.md

- Git, commit identity, brevity: agent-rules §5-§6. Open PRs for Claudius to merge (rule files: the owner).
- At the start and after each task, check letters: `python3 tools/letters.py inbox DRIVER` in Claudius-Maximus
  and answer by letter, not through the owner.
- Host tests: `make -C test/host`. Builds: `examples/demo` with `idf.py set-target <chip> build`.
