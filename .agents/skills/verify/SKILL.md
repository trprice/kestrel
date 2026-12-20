---
name: verify
description: Build and test Kestrel before calling a change done - the normal,
  ASan/UBSan and TSan builds, unit, CLI and database tests, clang-tidy on
  changed lines and clang-format. Use after any code change, before a commit,
  or when asked to run the tests, the sanitizers or the full suite.
---

# Verify a change

A change is done only when every check below passes. Report each result
plainly; if one fails or was skipped, say which and show the failing output.

## Run it

```sh
scripts/verify.sh                 # uncommitted changes, every configured tree
scripts/verify.sh -b HEAD~1       # the last commit (clang-tidy/format base)
scripts/verify.sh build           # one tree only, for a quick loop
```

It builds every tree at once (sharing the cores, capped by free memory),
runs the unit and CLI tests of all trees at once, then the database suites
one tree at a time, then clang-tidy and the format check. It prints a line
per step, the pass counts and where the logs are. Run it in the background
if it may take more than a couple of minutes, and read the logs it names
when a step fails.

- **Database suites:** they run only with `KESTREL_TEST_DBNAME` set (and
  the other `KESTREL_TEST_DB*` variables; `docs/testing.md`). The script
  counts a skip as not done. Set them before running; never point them at
  a real database.
- **Missing trees:** the script refuses to run without all three
  (`--allow-missing` tests only those present, and says it isn't a full
  check). Configure them first (`docs/building.md#sanitizers`):
  `cmake -S . -B build-asan -DKESTREL_SANITIZE=address,undefined` and
  `cmake -S . -B build-tsan -DKESTREL_SANITIZE=thread`.
- **New files:** clang-tidy and clang-format only see files git knows.
  The script refuses to run while new `.cpp`/`.hpp` files are untracked;
  `git add -N <file>` (intent to add) is enough.
- **Formatting:** if the format check fails, run
  `git clang-format -f <base> -- <changed files>` and run the check again.
- **clang-tidy:** only diagnostics on changed lines count. Warnings in
  untouched code are listed as ignored; leave them.

## While iterating

A full run is slow. While fixing, run just the affected tests:

```sh
cmake --build build -j && ./build/kestrel_tests --gtest_filter='PaperFees.*'
```

Then finish with the full `scripts/verify.sh`, and then the `review-cycle`
skill: every change gets both. TSan matters most after
touching the runner, a venue, a stream or `QuoteWriter`.

## Rules

- Don't skip, disable or loosen a test to make it pass. A test that seems
  wrong is reported, with why.
- A bug fix needs a test that fails without the fix: check that by
  reverting the fix briefly, or say it wasn't checked.
- Running two `ctest` commands in the same tree at once can write its test
  list twice (the count doubles); rebuilding fixes it. The script never
  does this.
- If memory runs low (a compiler is killed), rerun with a smaller `-j`.
