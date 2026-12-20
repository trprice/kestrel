---
name: strategy-test
description: Plan, run or record a pre-registered strategy test in
  docs/strategy-tests.md. Use for any new backtest or paper-run hypothesis,
  a follow-up of an earlier lead, or when adding results, verdicts or the
  summary row for a test.
---

# Strategy tests

Every judged test is written down in full and pushed **before** it runs,
so the result can't shape the rules. The file is `docs/strategy-tests.md`.
Its rules for tests planned from Dec 15 2026 (the bold paragraph under
"## Pre-registered tests") govern; read them before planning.

## 1. Plan

1. Read the earlier tests on the same strategy or market (search the file
   and the Summary table). Note every data set they used: that data is
   "seen" and can't judge the new test.
2. Write the plan under "## Upcoming tests", after any tests already
   there. If the section starts "None planned (<date>). ", remove just
   that prefix and keep the rest of the sentence. Use the heading
   `### <What is tested> (planned <Mon D YYYY>)` and the layout in
   [template.md](template.md).
3. **Family and threshold:** count the tests in the family (those pending
   at the same time; for a follow-up, the batch that made the lead and
   every earlier follow-up). The threshold is one-sided p ≤ 0.05 divided
   by that count. Write the count, p and its z.
4. **Power check:** state the expected effect (the published or earlier
   figure, the smaller if several) and the smallest detectable effect,
   (z of the threshold + 0.84) × standard error, where z is 1.645 at
   p 0.05. Take the error from comparable data already used, scaled for
   volatility and counts. A check that needs the new data may use only
   counts and unconditional price volatility and correlation, never the
   strategy's returns. If the
   detectable effect is larger than the expected one, the test is not run
   as a backtest: it gets more data, or becomes a paper run, or stops.
5. **Pass rule:** significance always, plus any Sharpe, fall or period
   conditions. Periods are judged pooled: a period fails the test only if
   its estimate is below zero with t ≤ −1.
6. List what is only reported. Reported results can't pass anything; they
   stay leads until tested on data of their own.
7. The plan must be committed and pushed before anything reads the judged
   returns. If you haven't been asked to commit, stop here and ask the
   person you're working for to let you push it (or push it themselves);
   don't run the test until it is pushed.

## 2. Run

- Run the power check first, from counts and prices only. Stop if it fails.
- Use the settings exactly as written. If something in the plan turns out
  impossible or ambiguous, don't change the rule quietly: write what was
  found and what was done under "Found while running", and say whether it
  could favour the result.
- Keep the scripts; name them in the results.

## 3. Record

In one edit, with a script that asserts each anchor occurs exactly once:

1. Add `**Found while running (<date>):**` (if anything was) and
   `**Results (<date>): <verdict>.**` with a table of the judged figures
   against the pass rule, then the reported figures, then what follows
   (a paper run, a follow-up, or closed).
2. Move the whole section from "Upcoming tests" to the end of
   "Pre-registered tests", just before "## Summary". Change the heading's
   date to `(planned and run <date>)`, or `(planned <date>, run <date>)`
   if the days differ.
3. Add a row to the Summary table: strategy, market and period, verdict
   in one or two sentences with the key figures.
4. If no other tests remain under "## Upcoming tests", put back the
   Upcoming text:
   `None planned (<date>). A new test is written here in full, with its data, settings and pass rules, and pushed before it runs; once it has run, its results are added and it moves to [Pre-registered tests](#pre-registered-tests).`
5. Check that every `#anchor` link in the file still resolves (headings
   that changed date change their anchors).

## Writing

- Plain words and short sentences; numbers with units (bps, %, R) and
  their t or p.
- Report a fail as a fail. Don't call a result a pass, an edge or a lead
  beyond what the plan's rule says.
- Say what was not run and why.
