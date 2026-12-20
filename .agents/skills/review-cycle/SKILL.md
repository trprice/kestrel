---
name: review-cycle
description: Review, fix, review a change with a different model in a fresh
  context (the reviewer subagent). Run after every change to Kestrel, once
  verify passes, before calling the change done or offering to commit.
---

# Review, fix, review

Every change gets this, without being asked: code, config, scripts and
docs. The reviewer is a subagent that starts with no context, so it sees
the change as a newcomer would. Its instructions are in
`.agents/review-instructions.md`.

## Pick the reviewer

It must run on a different model from the one that made the change:

| You are working in | Reviewer |
|---|---|
| Claude Code | `reviewer` (`.claude/agents/`, Sonnet). If you are Sonnet yourself, start it with the model set to Opus (the Agent tool's `model` parameter overrides the file's). |
| Antigravity, on Gemini | `reviewer-flash` (`.agents/agents/`, Gemini Flash) by default: sessions usually run on Gemini Pro, and the prompt may not say which model you are. Use `reviewer` (Gemini Pro) if you know you are on Flash. |
| Antigravity, on Claude | `reviewer` (`.agents/agents/`, Gemini Pro). |

If the person you're working for names a model, use that one.

## The cycle

1. **Run `verify` first**, so the review isn't spent on what the checks
   catch.
2. **Start the reviewer.** Give it only:
   - the `git diff` command for the change (e.g. `git diff HEAD` for
     uncommitted work, `git diff <base>..HEAD` for commits), and the new
     files `git status --short` lists;
   - one or two lines on what the change is for.
   Don't give it your reasoning, your doubts or a summary of the code:
   that's the context it must not have.
3. **Check each finding against the code.** Fix the real ones, with a test
   where a test could have caught it. Write down each rejected finding and
   why.
4. **Re-review.** Send the same reviewer what was fixed, where, and what
   was rejected and why, if your tool can message a subagent that has
   finished. If it can't, start a new reviewer with the diff plus that
   list. If the fixes were large (new functions, changed design), also
   start a new reviewer on the whole diff.
5. **Stop** when a round has no important findings. After 3 rounds, stop
   and report what's still open instead of going on.
6. **Run `verify` again** after the last fix.
7. **Report** each finding: fixed, rejected (why) or open. Name the model
   and the rounds, e.g. "Sonnet, 2 rounds: 3 fixed, 1 rejected".

Skip only when told to for this change, and say it was skipped. A review
someone else ran (notes pasted from another tool) doesn't replace this; it
is handled the same way: check, fix, then have the reviewer check the
fixes.
