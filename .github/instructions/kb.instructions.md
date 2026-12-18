---
applyTo: "docs/kb/**,utils/kb/**"
description: "How to maintain the DAOS knowledge base"
---
# Maintaining the DAOS knowledge base

- Never hand-edit `docs/kb/generated/*`; run `utils/kb/kb.py extract`.
- Every claim in a card must be checkable in code. Reference code as `<path>::<symbol>` or
  `<symbol>()`; no line numbers. `utils/kb/kb.py lint` verifies them.
- Cards start with frontmatter (`id`, `kind`, `depends_on`, `used_by`, `related`; lists in
  `[a, b]` form) that `extract` merges into `generated/graph.json`.
- Keep cards under ~200 lines with sections: Purpose, File map, Entry points, Key structures,
  Threading, Invariants and pitfalls, Tests, Where to look for. Flows are ordered hop lists plus a
  Mermaid sequence diagram.
- List every new card in `docs/kb/README.md`. Add a scoped `.github/instructions/*.instructions.md`
  only when it provides concise, actionable guidance worth automatically surfacing for its
  `applyTo` scope (for example, critical invariants, change coupling, or relevant tests). Don't add
  an instruction just to point at or restate a card, and don't require one instruction per card or
  flow; use broader scopes when the same guidance applies across related files.
- Run `utils/kb/kb.py check` before committing.
