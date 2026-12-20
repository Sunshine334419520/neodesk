# Branch & commit conventions

Read this before creating a branch or committing.

## Branches

- `main` is always releasable. Never commit directly to `main`; branch from it.
- Naming: `<type>/<short-kebab-summary>` using the same types as commit messages
  (e.g. `feat/neortc-session`, `fix/result-move-only`, `docs/agent-guidelines`).
- Rebase onto `main` before merging; keep `main` linear (squash/rebase merge); delete merged
  branches.

## Commits

Follow Conventional Commits: `<type>(<scope>): <summary>` (scope optional).

- Types: `feat`, `fix`, `docs`, `refactor`, `test`, `build`, `ci`, `chore`, `perf`.
- English, lowercase type, imperative summary, no trailing period, header ≤ 72 chars.
- Body (optional): explain why and notable trade-offs, wrapped around 72 chars.
- Breaking changes: add `!` after type/scope or a `BREAKING CHANGE:` footer.
- One logical change per commit; keep the tree buildable and tests passing.

Examples:

```text
feat(neortc): add session signaling primitives
fix(neobase): handle move-only Result error path
docs(adr): record test framework decision
```
