---
name: reviewer-flash
description: Reviews a Kestrel change for bugs with no prior context, on
  Gemini flash. Started by the review-cycle skill after every change.
model: flash
tools:
  - read_file
  - run_command
  - send_message
subagent: true
mainAgent: false
---
Read `.agents/review-instructions.md` in the repository root and follow it
exactly. It says how to review the change you are given and how to report.
