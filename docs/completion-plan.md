# Completion engine plan

Status (2026-12-22): plan recorded, Phase 1 and the core of Phase 2 done.
Landed: filesystem/directory Tab completion, executable completion from
PATH, inline history suggestions, Up/Down history recall, persisted session
history, in-memory trie command index, usage statistics and ranked
candidates, implicit directory navigation (a dropdown of matching
directories; Enter changes into one, Tab completes it, Esc closes it).
Not started: behavior learning, documentation search, fuzzy matching;
SQLite storage is excluded.

## Next

- Command dropdown at the prompt, like the directory one: matching
  executables from the PATH trie (plus router builtins) listed under the
  line, ranked by usage, with Up/Down/Tab/Esc and Enter running the
  selection.

## Goal

Build a lightweight, offline-first completion engine that provides
intelligent command suggestions, contextual autocomplete, command
documentation and usage-based ranking.

## 1. Architecture

Separate the system into independent modules:

- **Command Registry:** Maintains installed commands, aliases, subcommands and metadata.
- **Completion Engine:** Generates suggestions based on the current input and cursor position.
- **Trie Index:** Provides fast prefix-based lookup.
- **Ranking Engine:** Ranks suggestions using frequency, recency, context and match quality.
- **History Engine:** Tracks executed commands and their outcomes.
- **Behavior Engine:** Learns command sequences and suggests likely next commands.
- **Documentation Engine:** Stores and searches local command help/manuals.

## 2. Storage

Use SQLite as the persistent source of truth.

Use SQLite FTS5 for searchable documentation.

Use in-memory Trie indexes for fast prefix lookup.

Store:

- Command metadata and executable paths.
- Subcommands and arguments.
- Flags and descriptions.
- Completion specifications.
- Command history and execution results.
- Command transition statistics.
- Documentation and examples.

Avoid loading the entire database into RAM.

## 3. Completion Providers

Support independent providers:

1. Command and executable completion.
2. Filesystem and directory completion.
3. Command-specific subcommand completion.
4. Flag and argument completion.
5. History-based completion.
6. Contextual next-command suggestions.
7. Fuzzy matching.

All providers must return a common suggestion structure.

## 4. Suggestion Ranking

Rank candidates using:

- Prefix/exact match quality.
- Usage frequency.
- Recency.
- Current command context.
- Execution success rate.
- Project and working-directory relevance.

Allow provider-specific ranking adjustments.

Deduplicate candidates before rendering.

## 5. Behavioral Learning

Track command transitions.

Example:

`git add → git commit → git push`

Use command transition frequency and recency to suggest likely next
commands.

Support project-specific and global command history.

Do not automatically execute suggested commands.

## 6. Automatic Command Discovery

Discover installed executables from PATH and supported command locations.

Extract available help using safe, command-specific help probes.

Parse and cache:

- Command descriptions.
- Subcommands.
- Flags.
- Usage information.
- Examples.

Support manually defined completion specifications when automatic
extraction fails.

Refresh stale metadata without repeatedly scanning every executable.

## 7. UI Behavior

Support:

- Inline autosuggestions.
- Dropdown completion menu.
- Arrow-key navigation.
- Tab completion.
- Fuzzy matching.
- Context-aware descriptions.
- Directory-aware completion.

Preserve normal terminal input behavior and never execute a suggestion
without explicit user confirmation.

## 8. Performance Requirements

- C-native implementation.
- Offline-first.
- SQLite-backed persistence.
- In-memory prefix indexes.
- Non-blocking input loop.
- Asynchronous dynamic completion providers.
- Cache filesystem and command metadata.
- Configurable suggestion limits and provider timeouts.

## 9. Implementation Phases

**Phase 1:** Filesystem, command and executable completion.

**Phase 2:** Trie indexing, history and ranking.

**Phase 3:** Command-specific completion specifications.

**Phase 4:** Documentation indexing and searchable help.

**Phase 5:** Command transition learning and contextual suggestions.

## Design Principle

SQLite is the persistent source of truth. Trie is the fast in-memory
lookup structure. Completion providers generate candidates. The ranking
engine decides their order.

Keep all modules independent of the command execution engine so the system
can support CMD, PowerShell, Git, npm and custom CLI tools without tightly
coupling completion logic to execution.

## Open decisions

- SQLite was tried and removed (2026-12-22): the amalgamation cost about
  710 KiB of binary for two small counters. State stays in plain files
  under `config\`, the index in memory.
- Where command metadata is extracted from (`where`, PATH scan, per-command
  `--help` probes) and how aggressively it runs at startup.
