# Working on Kestrel

Rules for anyone changing this repository, people and AI agents alike.
Details live in `docs/`; this file is the short list that always applies.

## The project

- C++23 trading framework: CMake, GoogleTest, TimescaleDB. Read
  `docs/design.md` before changing how the parts fit together, and
  `docs/writing-strategies.md` before writing a strategy.
- Data sources, venues and strategies are virtual interfaces chosen by
  config at run time (`src/factory.cpp`). A new one implements the
  interface; it doesn't add special cases to callers.

## Code

- **Errors:** a recoverable failure returns `types::Result<T>`
  (`std::expected<T, types::Error>`). Exceptions are for programming
  errors only. Never drop a `Result` unchecked.
- **Money:** prices and quantities are `Decimal`, never floating point.
- **Threads:** only the runner's Run() thread calls a strategy, so a
  strategy needs no locks and must not start threads. WebSocket callbacks
  only enqueue. See "Threads" in `docs/design.md`.
- **Venue writes are never retried blindly:** the first attempt may have
  taken effect.
- No raw owning pointers, no C-style casts. Match the naming and style of
  the file you are in; `.clang-format` sets the layout.
- Every change comes with tests. A bug fix gets a test that fails without
  the fix.
- Docs change with the code: `docs/configuration.md` for a new setting,
  `docs/design.md` for a new part or thread.

## Checks before a change is done

All of these must pass, after every change and before it is called done
or offered for commit. Skip one only when told to for that change, and say
so. The `verify` skill (or `scripts/verify.sh`) runs 1–4; the
`review-cycle` skill runs 5.

1. The normal build and its tests, database tests included
   (`docs/testing.md`).
2. The ASan/UBSan and TSan builds and their tests
   (`docs/building.md#sanitizers`).
3. clang-tidy with no diagnostics on changed lines
   (`scripts/ci_clang_tidy.sh`).
4. `git clang-format` on the changed files.
5. A review by a different model that starts with no context: it gets
   only the diff, this file and the docs it names. Fix what it finds and
   have it review again, until it reports nothing important. Say which
   findings were not fixed, and why. This applies to every change: code,
   config, scripts and docs.

CI builds with warnings as errors, so a new warning fails it.

## Secrets and safety

- Never print, log, commit or paste API keys, tokens, passwords, account
  numbers or balances. Don't open credential files (`*secrets*.toml`,
  `*_tokens.json`, live configs); read only the non-secret keys you need.
- The repository is public. Keep machine paths, account details and
  personal information out of it.
- Never point the database tests at a real database: the test database's
  name must end in `_test` (`docs/testing.md`).
- Don't place real orders, or start a live or paper run, unless the person
  you're working for asks for that specific run.
- **IBKR:** never commit Interactive Brokers' `.proto` files, code
  generated from them, or text copied from their comments. The TWS API is
  GPLv3 and Kestrel is MIT; only facts about the wire format go in.
- Never commit `kraken_data/` or database dumps. Add files to git by name.

## Skills and the reviewer

Procedures with steps are skills, in `.agents/skills/<name>/SKILL.md`
(`.claude/skills` links to the same folder):

- `verify`: build, tests, sanitizers, clang-tidy, clang-format.
- `review-cycle`: review, fix, review with a different model in a fresh
  context.
- `strategy-test`: plan, run and record a pre-registered test.

The reviewer subagent's instructions are in
`.agents/review-instructions.md`; each tool has a short definition that
points there (`.claude/agents/reviewer.md`, `.agents/agents/reviewer*.md`).
Asking for a change is a standing request to run the reviewer; no further
go-ahead is needed.

## Strategy tests

A strategy's merit is judged only by a test written down and pushed
before it runs: `docs/strategy-tests.md`, with the `strategy-test` skill
for the steps. Don't tune a strategy on the data it will be judged on.
