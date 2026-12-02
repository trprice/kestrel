#!/usr/bin/env python3
"""Turns the open items in TODO.md into GitHub issues.

Reads the open `- [ ]` items under In progress and Projects (Known
limitations and Done are left alone) and makes one issue of each: the item's
text as the body, a title from its bold lead or first sentence (or TITLES),
and labels from its section (SECTION_LABELS) and the Priorities list
(PRIORITIES).

A dry run by default: it writes a Markdown preview and a JSON plan of the
issues it would create, and creates nothing. With --create it creates the
labels and then the issues with `gh`, skipping any whose title an issue in
the repository already has, and writes each created issue's number and URL
to the results file as it goes, so an interrupted run can be resumed.

  scripts/todo_to_issues.py [--todo FILE] [--repo OWNER/NAME]
                            [--preview FILE] [--plan FILE]
                            [--create] [--results FILE] [--delay SECONDS]
"""

import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

STOP_HEADING = "## Known limitations"

# (top-level heading, section heading) -> labels.
SECTION_LABELS = {
    ("In progress", "Schwab data source"): ["in-progress", "venue: schwab"],
    ("In progress", "Kraken trading venue"): ["in-progress", "venue: kraken"],
    ("Projects", "Risk"): ["risk"],
    ("Projects", "Venues"): ["venues"],
    ("Projects", "Operations"): ["operations"],
    ("Projects", "Backtesting and research"): ["research"],
    ("Projects", "Strategies"): ["strategies"],
    ("Projects", "Engineering"): ["engineering"],
}

# name -> (colour, description)
LABELS = {
    "in-progress": ("fbca04", "Being worked on (TODO.md: In progress)"),
    "venue: schwab": ("1d76db", "Schwab data source and trading venue"),
    "venue: kraken": ("5319e7", "Kraken trading venue"),
    "risk": ("b60205", "Risk gate and P&L"),
    "venues": ("0e8a16", "Trading venues and their streams"),
    "operations": ("c5def5", "Running, recording and deploying Kestrel"),
    "research": ("bfdadc", "Backtesting and research"),
    "strategies": ("f9d0c4", "Strategies and indicators"),
    "engineering": ("d4c5f9", "Build, tests and code structure"),
}

# (priority, start of the item's text). Each must match exactly one item, so
# an edit to TODO.md that breaks the link fails loudly instead of dropping it.
PRIORITIES = [
    (1, "Finish checking the trading venue on a real account"),
    (1, "The rest of the real-account check"),
    (2, "Tests: `Migrate()`'s failure paths"),
    (2, "**Quote retention by venue.**"),
    (3, "Record crypto quotes continuously"),
    (4, "Check the backtest against more live runs"),
    (4, "Parameter sweeps and walk-forward testing"),
    (4, "A pair scanner"),
]
LABELS.update({
    f"priority: {n}": ("e99695", f"Step {n} of the Priorities list")
    for n in sorted({n for n, _ in PRIORITIES})
})

# Start of the item's text -> title, where the first sentence makes a poor one.
TITLES = {
    "When it happens, note Schwab's error body":
        "Schwab: note the error bodies for a revoked token and "
        "`STOP_STREAMING`",
    "Finish checking the trading venue on a real account":
        "Schwab: finish the real-account checks, then default "
        "`live_trading` on",
    "The rest of the real-account check":
        "Kraken: finish the real-account checks, then default "
        "`live_trading` on",
    "`CancelOrder` answers `kCancelled` when Kraken":
        "Kraken: `CancelOrder` reports cancelled on `pending: true`",
    "The unknown-outcome lookup reads only the first page":
        "Kraken: the unknown-outcome lookup reads one page of `ClosedOrders`",
    "Batch cancels in `KrakenTradingVenue::CancelAll`":
        "Kraken: batch cancels in `CancelAll` via `CancelOrderBatch`",
    "FIFO and specific-lot P&L options":
        "FIFO and specific-lot P&L options in `PnlTracker`",
    "Order-side latency":
        "Order-side latency: acks, cancels, fill visibility, clock skew",
    "Record crypto quotes continuously":
        "Record crypto quotes continuously under systemd",
    "Sync `account_fills` now and then":
        "Sync `account_fills` during live runs and check runs against it",
    "Roll out migration 14":
        "Roll out migration 14 on `cpp-dev` and backfill older orders",
    "Persist orders' final state":
        "Persist orders' final state and strategy decisions",
    "Health checks":
        "Health checks: stream reconnect counts and a clock-skew warning",
    "Quote `seq` is numbered per process":
        "Quote `seq` is numbered per process, so two recorders interleave",
    "Review the paper runs":
        "Review the paper runs once each has a few weeks of trades",
    "Schwab `pricehistory` refuses a start":
        "Schwab `pricehistory` refuses a start before a symbol's listing",
    "Bad prints":
        "Bad prints: finish the `bar_flags` rollout and check bars at import",
    "A random-entry baseline": "A random-entry baseline for backtests",
    "Agent access": "Agent access: decide what it should look like",
    "Volatility squeeze breakout": "Volatility squeeze breakout strategy",
    "Pairs trading": "Pairs trading strategy",
    "`mean_reversion`: keep the position":
        "`mean_reversion`: keep the position across a restart, resting stop",
    "Position sizing helpers": "Volatility-targeted position sizing helpers",
    "`breakout`: a chandelier":
        "`breakout`: a chandelier trailing stop (`trail_atr`)",
    "Indicators:":
        "Indicators: `Keltner`, `Adx`, `Supertrend`, `SessionVwap`",
    "`breakout`, intraday on a market that closes":
        "`breakout`: a target due at an intraday close is forgotten",
    "`breakout` with `flatten_at_close`":
        "`breakout` with `flatten_at_close` misses orders still out at the "
        "hook",
    "`breakout`: if a market `Exit` fails":
        "`breakout`: an unanswered exit can be sent twice",
    "`momentum_rotation` on stock daily bars":
        "`momentum_rotation`: the lookback can land on a weekend on stock "
        "bars",
    "`mean_reversion`: the RSI exit":
        "`mean_reversion`: allow turning the RSI exit off",
    "`market_maker`: an exit the venue answers":
        "`market_maker`: a lost exit and a lost quote fill can double-count",
    "`market_maker`: `ReconcileUnconfirmed`":
        "`market_maker`: `ReconcileUnconfirmed` checks one fill per quote",
    "Stream callbacks": "Stream callbacks that cannot throw",
    "Tests: `Migrate()`'s failure paths": "Test `Migrate()`'s failure paths",
    "Exercise the cpr FetchContent fallback":
        "Exercise the cpr FetchContent fallback",
    "Sanitize the Docker image's build":
        "Sanitize the Docker image's build and run TSan on a long paper run",
    "Paper shorting": "Paper shorting: a borrow fee and a margin call",
    "MSVC": "MSVC: a fallback for `Decimal`'s `__int128`",
}

MAX_TITLE = 80


def dedent(line, width=6):
    stripped = line.lstrip(" ")
    return line[min(width, len(line) - len(stripped)):]


def parse_items(text):
    """Returns the open items before STOP_HEADING, each with its headings,
    1-based line number and raw lines (the first without its checkbox)."""
    items = []
    heads = {2: None, 3: None, 4: None}
    current = None  # an open item, or {"done": True} while skipping one

    def flush():
        nonlocal current
        if current and not current.get("done"):
            items.append(current)
        current = None

    for number, line in enumerate(text.splitlines(), start=1):
        if line.startswith(STOP_HEADING):
            break
        heading = re.match(r"^(#{2,4}) (.*)", line)
        if heading:
            flush()
            level = len(heading.group(1))
            heads[level] = heading.group(2).strip()
            for deeper in range(level + 1, 5):
                heads[deeper] = None
            continue
        item = re.match(r"^- \[( |x)\] (.*)", line)
        if item:
            flush()
            if item.group(1) == "x":
                current = {"done": True}
            else:
                current = {
                    "top": heads[2],
                    "section": heads[3],
                    "subsection": heads[4],
                    "line": number,
                    "lines": [item.group(2)],
                }
            continue
        if current is not None and line.startswith(" "):
            if not current.get("done"):
                current["lines"].append(line)
            continue
        flush()  # a blank line or other text ends an item
    flush()
    return items


def body_blocks(lines):
    """Joins hard-wrapped lines into paragraphs and bullets (GitHub renders
    each newline in an issue as a line break)."""
    blocks = []  # [kind, indent, marker, text]
    for n, raw in enumerate(lines):
        line = raw if n == 0 else dedent(raw)
        stripped = line.lstrip(" ")
        indent = len(line) - len(stripped)
        bullet = re.match(r"^(- (?:\[[ x]\] )?)(.*)", stripped)
        if n > 0 and bullet:
            blocks.append(["bullet", indent, bullet.group(1), bullet.group(2)])
        elif n > 0 and indent == 0 and blocks and blocks[-1][0] == "bullet":
            blocks.append(["para", 0, "", stripped])
        elif blocks:
            blocks[-1][3] += " " + stripped
        else:
            blocks.append(["para", 0, "", stripped])
    return blocks


def render_body(blocks, repo):
    out = []
    previous = None
    for kind, indent, marker, text in blocks:
        text = re.sub(
            r"\]\((?!https?://|#)([^)]+)\)",
            rf"](https://github.com/{repo}/blob/main/\1)",
            text,
        )
        if kind == "para":
            if out:
                out.append("")
            out.append(text)
        else:
            if previous == "para":
                out.append("")
            out.append(" " * indent + marker + text)
        previous = kind
    return "\n".join(out)


def split_outside_code(text, separators):
    """Index of the first separator outside backticks, or -1."""
    in_code = False
    for i, ch in enumerate(text):
        if ch == "`":
            in_code = not in_code
        elif not in_code:
            for sep in separators:
                if text.startswith(sep, i):
                    return i
    return -1


def make_title(text):
    for prefix, title in TITLES.items():
        if text.startswith(prefix):
            return title
    bold = re.match(r"\*\*(.+?)\*\*", text)
    if bold:
        title = bold.group(1)
    else:
        cut = split_outside_code(text, [". ", ": ", "; "])
        title = text if cut < 0 else text[:cut]
    title = title.strip().rstrip(".:")
    if len(title) > MAX_TITLE:
        cut = title.rfind(" ", 0, MAX_TITLE - 1)
        title = title[: cut if cut > 0 else MAX_TITLE - 1].rstrip(",;(") + "…"
    return title


def build_plan(items, repo, source):
    plan = []
    for item in items:
        blocks = body_blocks(item["lines"])
        first_text = blocks[0][3]
        key = (item["top"], item["section"])
        if key not in SECTION_LABELS:
            sys.exit(f"TODO.md line {item['line']}: no labels for section {key}")
        labels = list(SECTION_LABELS[key])
        trail = " › ".join(
            h for h in (item["top"], item["section"], item["subsection"]) if h
        )
        body = render_body(blocks, repo)
        body += (
            f"\n\n---\nFrom [`TODO.md` line {item['line']}]"
            f"(https://github.com/{repo}/blob/{source}/TODO.md#L{item['line']})"
            f", under {trail}."
        )
        plan.append(
            {
                "line": item["line"],
                "text": first_text,
                "title": make_title(first_text),
                "labels": labels,
                "body": body,
            }
        )
    for priority, prefix in PRIORITIES:
        matches = [p for p in plan if p["text"].startswith(prefix)]
        if len(matches) != 1:
            sys.exit(
                f"priority {priority} '{prefix}' matches {len(matches)} items"
            )
        matches[0]["labels"].append(f"priority: {priority}")
    titles = [p["title"] for p in plan]
    duplicates = {t for t in titles if titles.count(t) > 1}
    if duplicates:
        sys.exit(f"duplicate titles (add TITLES entries): {sorted(duplicates)}")
    for p in plan:
        del p["text"]
    return plan


def write_preview(plan, path, repo, source):
    used = sorted({label for p in plan for label in p["labels"]})
    out = [
        "# TODO.md → GitHub issues: preview",
        "",
        f"{len(plan)} issues for `{repo}`, from `TODO.md` at `{source[:7]}`. "
        "Nothing has been created.",
        "",
        "Labels (created if missing): " + ", ".join(f"`{l}`" for l in used),
        "",
        "## Summary",
        "",
        "| # | Title | Labels | Line |",
        "|---|---|---|---|",
    ]
    for n, p in enumerate(plan, start=1):
        labels = ", ".join(p["labels"])
        title = p["title"].replace("|", "\\|")
        out.append(f"| {n} | {title} | {labels} | {p['line']} |")
    out += ["", "## Issues", ""]
    for n, p in enumerate(plan, start=1):
        out += [
            f"### {n}. {p['title']}",
            "",
            "Labels: " + ", ".join(f"`{l}`" for l in p["labels"]),
            "",
            p["body"],
            "",
            "<br>",
            "",
        ]
    Path(path).write_text("\n".join(out))


def gh(args, stdin=None):
    return subprocess.run(
        ["gh", *args], input=stdin, check=True, capture_output=True, text=True
    ).stdout


def create(plan, repo, results_path, delay):
    results = []
    if Path(results_path).exists():
        results = json.loads(Path(results_path).read_text())
    existing = {
        issue["title"]
        for issue in json.loads(
            gh(["issue", "list", "--repo", repo, "--state", "all",
                "--limit", "1000", "--json", "title"])
        )
    }
    used = sorted({label for p in plan for label in p["labels"]})
    for name in used:
        colour, description = LABELS[name]
        gh(["label", "create", name, "--repo", repo, "--color", colour,
            "--description", description, "--force"])
    created = skipped = 0
    for p in plan:
        if p["title"] in existing:
            skipped += 1
            continue
        args = ["issue", "create", "--repo", repo, "--title", p["title"],
                "--body-file", "-"]
        for label in p["labels"]:
            args += ["--label", label]
        url = gh(args, stdin=p["body"]).strip()
        number = int(url.rstrip("/").rsplit("/", 1)[-1])
        results.append({"line": p["line"], "title": p["title"],
                        "number": number, "url": url})
        Path(results_path).write_text(json.dumps(results, indent=2) + "\n")
        created += 1
        print(f"#{number} {p['title']}")
        time.sleep(delay)
    print(f"created {created}, skipped {skipped} already present")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--todo", default="TODO.md")
    parser.add_argument("--repo", default="trprice/kestrel")
    parser.add_argument("--preview", default="todo-issues-preview.md")
    parser.add_argument("--plan", default="todo-issues-plan.json")
    parser.add_argument("--create", action="store_true",
                        help="create the labels and issues (default: dry run)")
    parser.add_argument("--results", default="todo-issues-created.json")
    parser.add_argument("--delay", type=float, default=3.0,
                        help="seconds between issues (GitHub's secondary "
                             "rate limit on creating content)")
    args = parser.parse_args()

    todo = Path(args.todo)
    if subprocess.run(["git", "diff", "--quiet", "--", str(todo)]).returncode:
        print(f"warning: {todo} has uncommitted changes; the line links "
              "point at the last commit that changed it", file=sys.stderr)
    source = subprocess.run(
        ["git", "log", "-1", "--format=%H", "--", str(todo)],
        check=True, capture_output=True, text=True,
    ).stdout.strip()

    plan = build_plan(parse_items(todo.read_text()), args.repo, source)
    Path(args.plan).write_text(json.dumps(plan, indent=2) + "\n")
    write_preview(plan, args.preview, args.repo, source)
    print(f"{len(plan)} issues planned; preview in {args.preview}, "
          f"plan in {args.plan}")
    if args.create:
        create(plan, args.repo, args.results, args.delay)


if __name__ == "__main__":
    main()
