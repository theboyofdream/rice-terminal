# Agent notes

## Commits

Follow [Conventional Commits](https://www.conventionalcommits.org):

    <type>(<scope>)!: <description>

- Imperative mood, lowercase description, no trailing period.
- Types: `feat`, `fix`, `docs`, `style`, `refactor`, `perf`, `test`, `build`,
  `ci`, `chore`, `revert`.
- Scopes are free: `prompt`, `help`, `session`, `cli`, `gui`, ...
- `!` after the type/scope, or a `BREAKING CHANGE:` footer, marks a breaking
  change.
- One logical change per commit; the body explains why, not what.

The `.githooks/commit-msg` hook enforces the subject. Enable it once per
clone:

    git config core.hooksPath .githooks
