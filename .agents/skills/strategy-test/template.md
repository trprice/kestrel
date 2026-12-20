# Layout of a planned test

Copy under "## Upcoming tests" and fill in. Drop a line that doesn't apply;
keep the order.

```markdown
### <What is tested, on what> (planned <Mon D YYYY>)

<Why: the earlier result or published claim this follows, with links to
its section, and what a pass would earn (a paper run, a follow-up, money
is never the direct result).>

**Family:** <which tests it is counted with>: <n>, so **one-sided
p ≤ <0.05/n>** (z = <z>).

**Prior:** <strong / weak, and why, in two or three sentences.>

- **Data (judged):** <source, symbols, bar size, dates; data not used by
  the lead. Warm-up bars.>
- **The rule:** <entries, exits, sizing, exactly as the code or script
  will run them; config file if Kestrel runs it.>
- **Costs:** <fees and slippage a side and a round trip; the reported
  alternatives.>
- **Measure:** <the statistic judged and how its t is computed
  (clustering, overlap).>
- **Power check, before any trade is simulated.** Counts and price
  behaviour only:
  - **Expected effect:** <figure and where it comes from>.
  - **Standard error:** <how, from what data>.
  - If (<z> + 0.84) × SE is over <expected>, the test stops there,
    untested.
- **Pass:** <significance at the threshold, plus any other conditions;
  periods judged pooled (fails only below zero with t ≤ −1).>
- **Periods:** <the sub-periods reported>.
- **Reported:** <side results, not judged>.

**Seen before:** <which of these data earlier tests used, and how>. Not
run: <what is deliberately left out>.
```

After the run, add below it:

```markdown
**Found while running (<date>):**
- **<Finding>.** <What, what was done, whether it could favour the result.>

**Results (<date>): <passes / fails / stopped at the power check>.**
Script: `<name>`.

| | <period> |
|---|---|
| <judged figure> | <value> |

- <What it means, in a sentence or two.>
- <What follows: paper run, follow-up, or closed.>
```
