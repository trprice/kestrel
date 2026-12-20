#!/usr/bin/env bash
# Builds and tests Kestrel the way a change must pass before it is done:
# every build tree given (default: build, build-asan and build-tsan, all
# three required), the non-database tests of all trees at once, the
# database suites one tree at a time (they share one database), then
# clang-tidy on changed lines and a clang-format check.
#
#   scripts/verify.sh [options] [BUILD_DIR...]
#     -b, --base REV     base revision for clang-tidy and clang-format
#                        (default: HEAD, i.e. uncommitted changes)
#     -j, --jobs N       total compile jobs shared by the trees (default:
#                        nproc, capped at one job per 1.5 GB available;
#                        at least one per tree)
#     --allow-missing    with no BUILD_DIR, test only the default trees that
#                        are configured (not a full check)
#     --no-tidy          skip clang-tidy and the format check
#     --no-build         test the trees as they are
#     -h, --help         print this help and exit
#
# Configure missing trees first (docs/building.md). New .cpp/.hpp files
# must be known to git (git add -N is enough), or clang-tidy and
# clang-format would not see them; the script refuses to run otherwise.
# The database suites run
# only when KESTREL_TEST_DBNAME is set (docs/testing.md); otherwise they are
# skipped and this script says so. Logs go to a temporary directory, which
# is printed at the end.
set -euo pipefail

base=HEAD
jobs=""
tidy=1
build=1
allow_missing=0
dirs=()

while [[ $# -gt 0 ]]; do
    case $1 in
        -b|--base) base=$2; shift 2 ;;
        -j|--jobs) jobs=$2; shift 2 ;;
        --no-tidy) tidy=0; shift ;;
        --no-build) build=0; shift ;;
        --allow-missing) allow_missing=1; shift ;;
        -h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; exit 0 ;;
        -*) echo "unknown option: $1" >&2; exit 2 ;;
        *) dirs+=("$1"); shift ;;
    esac
done

cd "$(git rev-parse --show-toplevel)"

partial=0
if [[ ${#dirs[@]} -eq 0 ]]; then
    missing=()
    for d in build build-asan build-tsan; do
        if [[ -f $d/CMakeCache.txt ]]; then dirs+=("$d"); else missing+=("$d"); fi
    done
    if (( ${#missing[@]} )); then
        if (( ! allow_missing )); then
            echo "not configured: ${missing[*]} (see docs/building.md#sanitizers," >&2
            echo "or pass --allow-missing for a partial check)" >&2
            exit 2
        fi
        partial=1
    fi
else
    partial=1
fi
if [[ ${#dirs[@]} -eq 0 ]]; then
    echo "no configured build trees; see docs/building.md" >&2
    exit 2
fi
for d in "${dirs[@]}"; do
    [[ -f $d/CMakeCache.txt ]] || { echo "$d is not configured" >&2; exit 2; }
done

if [[ -z $jobs ]]; then
    jobs=$(nproc)
    avail_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
    mem_jobs=$(( avail_kb / 1500000 ))
    (( mem_jobs < 1 )) && mem_jobs=1
    (( jobs > mem_jobs )) && jobs=$mem_jobs
fi
if (( tidy )); then
    untracked=$(git ls-files -o --exclude-standard -- '*.cpp' '*.hpp' '*.h' '*.cc')
    if [[ -n $untracked ]]; then
        echo "untracked C++ files that clang-tidy and clang-format would miss:" >&2
        sed 's/^/  /' <<<"$untracked" >&2
        echo "run 'git add -N' on them (or pass --no-tidy)" >&2
        exit 2
    fi
    command -v clang-tidy >/dev/null ||
        { echo "clang-tidy is not installed (or pass --no-tidy)" >&2; exit 2; }
    git clang-format -h >/dev/null 2>&1 ||
        { echo "git clang-format is not installed (or pass --no-tidy)" >&2; exit 2; }
fi
tidy_dir=${dirs[0]}
for d in "${dirs[@]}"; do [[ $d == build ]] && tidy_dir=build; done

per_tree=$(( jobs / ${#dirs[@]} ))
(( per_tree < 1 )) && per_tree=1

# The database suites, read from the filter CMakeLists.txt registers them with.
# Every string() line from the CONCAT up to the first gtest_discover_tests.
db_suites=$(sed -n '/string(CONCAT _kestrel_db_test_filter/,/gtest_discover_tests(/p' CMakeLists.txt |
    grep -oE '[A-Za-z0-9]+Test\.\*' | sed 's/\.\*$//' | sort -u | paste -sd'|' || true)
if [[ -z $db_suites ]]; then
    echo "could not read the database suites from CMakeLists.txt" >&2
    exit 2
fi
db_regex="^([A-Za-z0-9_]+/)?(${db_suites})\\."

logs=$(mktemp -d "${TMPDIR:-/tmp}/kestrel-verify.XXXXXX")
failed=()

# Runs "$@" for each tree at once, logging to $logs/<step>-<tree>.log.
in_parallel() {
    local step=$1; shift
    local pids=() d
    for d in "${dirs[@]}"; do
        local tmp="$logs/tmp-${d//\//_}"
        mkdir -p "$tmp"
        TMPDIR=$tmp "$@" "$d" >"$logs/$step-${d//\//_}.log" 2>&1 &
        pids+=($!)
    done
    local i
    for i in "${!pids[@]}"; do
        if wait "${pids[$i]}"; then
            echo "  ok    $step ${dirs[$i]}"
        else
            echo "  FAIL  $step ${dirs[$i]} ($logs/$step-${dirs[$i]//\//_}.log)"
            failed+=("$step ${dirs[$i]}")
        fi
    done
}

build_tree() { cmake --build "$1" -j "$per_tree"; }
unit_tests() {
    ctest --test-dir "$1" -j "$per_tree" -E "$db_regex" --output-on-failure
}

if (( build )); then
    echo "Building ${dirs[*]} ($per_tree jobs each)"
    in_parallel build build_tree
    if (( ${#failed[@]} )); then
        echo "Build failed; not testing. Logs: $logs"
        exit 1
    fi
fi

echo "Unit and CLI tests"
in_parallel unit unit_tests

if [[ -z ${KESTREL_TEST_DBNAME:-} ]]; then
    echo "  SKIP  database suites: KESTREL_TEST_DBNAME is not set"
    failed+=("database suites skipped")
else
    echo "Database suites, one tree at a time"
    for d in "${dirs[@]}"; do
        log="$logs/db-${d//\//_}.log"
        if ctest --test-dir "$d" -R "$db_regex" --output-on-failure >"$log" 2>&1; then
            echo "  ok    db $d"
        else
            echo "  FAIL  db $d ($log)"
            failed+=("db $d")
        fi
    done
fi

if (( tidy )); then
    echo "clang-tidy on lines changed since $base"
    log="$logs/clang-tidy.log"
    if scripts/ci_clang_tidy.sh -p "$tidy_dir" -b "$base" >"$log" 2>&1; then
        count=$(grep -oE '[0-9]+ diagnostic\(s\) on changed lines' "$log" | tail -1 || true)
        echo "  ok    clang-tidy (${count:-no C++ changed})"
    else
        echo "  FAIL  clang-tidy ($log)"
        failed+=("clang-tidy")
    fi
    echo "clang-format on files changed since $base"
    log="$logs/clang-format.log"
    git clang-format --diff "$base" >"$log" 2>&1 || true
    if grep -q '^diff --git' "$log"; then
        echo "  FAIL  clang-format: run 'git clang-format -f $base' ($log)"
        failed+=("clang-format")
    elif [[ ! -s $log ]] || grep -qE 'no modified files|did not modify' "$log"; then
        echo "  ok    clang-format"
    else
        echo "  FAIL  clang-format: unexpected output ($log)"
        failed+=("clang-format")
    fi
fi

for d in "${dirs[@]}"; do
    grep -hE 'tests passed|tests failed' "$logs"/unit-"${d//\//_}".log \
        "$logs"/db-"${d//\//_}".log 2>/dev/null | sed "s|^|  $d: |" || true
done

echo "Logs: $logs"
if (( ${#failed[@]} )); then
    printf 'Not done: %s\n' "${failed[@]}"
    exit 1
fi
if (( partial )); then
    echo "Passed on ${dirs[*]} only: not a full check."
    exit 0
fi
echo "All checks passed."
