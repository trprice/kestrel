#!/usr/bin/env bash
# Runs clang-tidy on C++ translation units changed since a base git revision,
# including translation units that #include a changed Kestrel header.
#
# Locally, point -p at a CMake build directory with compile_commands.json
# (written by default), or pass --docker kestrel-test to run inside the
# hermetic test image. CI calls --list-only first to skip building the image
# when no C++ files changed, then runs --docker kestrel-test --input FILE.
#
#   scripts/ci_clang_tidy.sh [options]
#     -p, --build-dir DIR  build dir with compile_commands.json (default: build)
#     -b, --base REV       base git revision to diff (default: auto-detect)
#     -j, --jobs N         parallel clang-tidy workers (default: 4)
#     --docker IMAGE       run inside Docker IMAGE mounted at /work/kestrel
#     --list-only          only list TUs (writes count=N to GITHUB_OUTPUT)
#     -o, --output FILE    write resolved TU paths to FILE (and the changed
#                          lines to FILE.lines)
#     -i, --input FILE     read TU paths from FILE (and changed lines from
#                          FILE.lines) instead of diffing git
#     -h, --help           print this help and exit
#
# Only diagnostics on lines changed since the base fail the check, so code
# that predates it does not block a change; the rest are listed as ignored.
# Errors outside the repository (clang's consteval error inside the system
# spdlog/fmt headers) are ignored too: the build job catches real compile
# errors. With --input and no FILE.lines, any diagnostic in Kestrel fails.
set -euo pipefail

build_dir=build
base=""
jobs=4
docker_image=""
list_only=0
output_file=""
input_file=""

while [[ $# -gt 0 ]]; do
    case $1 in
        -p|--build-dir) build_dir=$2; shift 2 ;;
        -b|--base) base=$2; shift 2 ;;
        -j|--jobs) jobs=$2; shift 2 ;;
        --docker) docker_image=$2; shift 2 ;;
        --list-only) list_only=1; shift ;;
        -o|--output) output_file=$2; shift 2 ;;
        -i|--input) input_file=$2; shift 2 ;;
        -h|--help)
            sed -n '2,/^set -e/p' "$0" | sed '$d;s/^# \{0,1\}//'
            exit 0
            ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

repo_root=$(cd "$(dirname "$0")/.." && pwd)
cd "$repo_root"

detect_base() {
    local event=${EVENT_NAME:-}
    local pr_base=${PR_BASE_SHA:-}
    local before=${PUSH_BEFORE_SHA:-}
    local def_branch=${DEFAULT_BRANCH:-main}

    if [[ "$event" == "pull_request" && -n "$pr_base" ]]; then
        echo "$pr_base"
    elif [[ "$event" == "push" && -n "$before" &&
            "$before" != "0000000000000000000000000000000000000000" ]] &&
         git cat-file -e "${before}^{commit}" 2>/dev/null; then
        echo "$before"
    elif git rev-parse --verify "origin/${def_branch}" >/dev/null 2>&1 &&
         [[ "$(git rev-parse HEAD)" != \
            "$(git rev-parse "origin/${def_branch}")" ]]; then
        git merge-base HEAD "origin/${def_branch}"
    elif git rev-parse --verify "${def_branch}" >/dev/null 2>&1 &&
         [[ "$(git rev-parse HEAD)" != \
            "$(git rev-parse "${def_branch}")" ]]; then
        git merge-base HEAD "${def_branch}"
    elif git rev-parse --verify HEAD~1 >/dev/null 2>&1; then
        echo "HEAD~1"
    fi
}

collect_tus() {
    local rev=$1
    mapfile -t changed_files < <(
        git diff --name-only --diff-filter=ACMR "$(git merge-base "$rev" HEAD)"
    )
    declare -A tus=()
    for f in "${changed_files[@]}"; do
        [[ -f "$f" ]] || continue
        if [[ "$f" =~ ^(src|app|tests)/.*\.cpp$ ]]; then
            tus["$f"]=1
        fi
    done
    for f in "${changed_files[@]}"; do
        [[ -f "$f" ]] || continue
        if [[ "$f" =~ ^include/.*\.hpp$ ]]; then
            local inc="\"${f#include/}\""
            while IFS= read -r cpp; do
                [[ -n "$cpp" ]] || continue
                (( ${#tus[@]} >= 24 )) && break
                tus["$cpp"]=1
            done < <(
                grep -rlF "$inc" src app tests --include='*.cpp' | head -n 4 \
                    || true
            )
        elif [[ "$f" =~ ^(src|app|tests)/.*\.hpp$ ]]; then
            local top=${f%%/*}
            local rel=${f#*/}
            local hdr
            hdr=$(basename "$f")
            local hdr_esc=${hdr//./\\.}
            local rel_esc=${rel//./\\.}
            local search_dirs=("$top")
            [[ "$top" == "src" ]] && search_dirs=(src tests)
            local pat
            if [[ "$rel" == */* ]]; then
                pat="(\"${rel_esc}\"|\"${hdr_esc}\")"
            else
                pat="(\"|/)${hdr_esc}\""
            fi
            while IFS= read -r cpp; do
                [[ -n "$cpp" ]] || continue
                (( ${#tus[@]} >= 24 )) && break
                tus["$cpp"]=1
            done < <(
                grep -rlE "$pat" "${search_dirs[@]}" --include='*.cpp' \
                    | head -n 4 || true
            )
        fi
    done
    if (( ${#tus[@]} > 0 )); then
        printf '%s\n' "${!tus[@]}" | sort
    fi
}

# Lines added or changed since `rev`'s merge base, working tree included, as
# "path<TAB>line".
collect_lines() {
    local rev=$1
    git diff -U0 --no-color --no-ext-diff "$(git merge-base "$rev" HEAD)" |
        awk '
            /^\+\+\+ / { path = substr($0, 7); next }
            /^@@ / {
                split($3, r, ",")
                start = substr(r[1], 2) + 0
                n = (r[2] == "") ? 1 : r[2] + 0
                for (i = 0; i < n; i++) print path "\t" start + i
            }'
}

lines_file=""
tu_list=()
if [[ -n "$input_file" ]]; then
    [[ -f "${input_file}.lines" ]] && lines_file="${input_file}.lines"
    mapfile -t tu_list < <(grep -v '^[[:space:]]*$' "$input_file" || true)
else
    [[ -n "$base" ]] || base=$(detect_base)
    if [[ -n "$base" ]]; then
        mapfile -t tu_list < <(collect_tus "$base")
        lines_tmp=$(mktemp)
        trap 'rm -f "$lines_tmp"' EXIT
        collect_lines "$base" > "$lines_tmp"
        lines_file=$lines_tmp
    fi
fi

count=${#tu_list[@]}
if [[ -n "$output_file" ]]; then
    if (( count > 0 )); then
        printf '%s\n' "${tu_list[@]}" > "$output_file"
    else
        : > "$output_file"
    fi
    if [[ -n "$lines_file" ]]; then
        cp "$lines_file" "${output_file}.lines"
    fi
fi
if [[ -n "${GITHUB_OUTPUT:-}" ]]; then
    echo "count=${count}" >> "$GITHUB_OUTPUT"
fi

if (( count == 0 )); then
    echo "No C++ translation units changed${base:+ since $base};" \
         "skipping clang-tidy."
    exit 0
fi

echo "Checking ${count} translation unit(s):"
printf '  %s\n' "${tu_list[@]}"

if (( list_only )); then
    exit 0
fi

# Fails on a diagnostic in a Kestrel source on a changed line (any Kestrel
# diagnostic when no lines file is given); lists the rest as ignored.
check_log() {
    local log=$1 root=$2
    python3 -I - "$log" "$root" "${lines_file:-}" <<'PY'
import re, sys
log, root, lines_path = sys.argv[1], sys.argv[2].rstrip('/') + '/', sys.argv[3]
changed = None
if lines_path:
    changed = set()
    with open(lines_path) as f:
        for row in f:
            path, _, line = row.rstrip('\n').partition('\t')
            if line:
                changed.add((path, int(line)))
diag = re.compile(r'^(.*?):(\d+):\d+: (warning|error): ')
failing, ignored = [], 0
seen = set()
with open(log, errors='replace') as f:
    for text in f:
        m = diag.match(text)
        if not m or text in seen:
            continue
        seen.add(text)
        path, line = m.group(1), int(m.group(2))
        rel = path[len(root):] if path.startswith(root) else None
        ours = rel is not None and re.match(r'(include|src|app|tests)/', rel)
        if ours and (changed is None or (rel, line) in changed):
            failing.append(text.rstrip('\n'))
        else:
            ignored += 1
print(f"clang-tidy: {len(failing)} diagnostic(s) on changed lines, "
      f"{ignored} elsewhere ignored")
for text in failing:
    print("  " + text)
sys.exit(1 if failing else 0)
PY
}

tidy_dir=$(mktemp -d)
trap 'rm -rf "$tidy_dir" "${lines_tmp:-}"' EXIT
printf '%s\n' "${tu_list[@]}" > "$tidy_dir/files.txt"

if [[ -n "$docker_image" ]]; then
    # Mount at /work/kestrel so .clang-tidy's HeaderFilterRegex
    # (.*/kestrel/(include|src|app|tests)/.*) matches project headers.
    docker run -i --rm --network none -e TIDY_JOBS="$jobs" \
        -v "$repo_root":/work/kestrel:ro -w /work/kestrel \
        --entrypoint bash "$docker_image" -c '
            set -euo pipefail
            cat > /tmp/tidy-files.txt
            cmake -S /work/kestrel -B /tidy -G Ninja \
                -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >&2
            mkdir -p /tmp/tidy-out
            nl -ba -n rz -w4 -s" " /tmp/tidy-files.txt | \
                xargs -r -P"$TIDY_JOBS" -L1 bash -c '\''
                    clang-tidy -p /tidy -quiet "/work/kestrel/$2" \
                        > "/tmp/tidy-out/$1.log" 2>&1 || true
                '\'' _
            cat /tmp/tidy-out/*.log 2>/dev/null || true
        ' < "$tidy_dir/files.txt" > "$tidy_dir/tidy.log"
    root=/work/kestrel
else
    if [[ ! -f "${build_dir}/compile_commands.json" ]]; then
        echo "missing ${build_dir}/compile_commands.json" \
             "(configure CMake first or pass --docker kestrel-test)" >&2
        exit 2
    fi
    mkdir -p "$tidy_dir/out"
    nl -ba -n rz -w4 -s" " "$tidy_dir/files.txt" | \
        xargs -r -P"$jobs" -L1 bash -c '
            clang-tidy -p "$1" -quiet "$2/$5" > "$3/$4.log" 2>&1 || true
        ' _ "$build_dir" "$repo_root" "$tidy_dir/out"
    cat "$tidy_dir"/out/*.log > "$tidy_dir/tidy.log" 2>/dev/null || true
    root=$repo_root
fi

cat "$tidy_dir/tidy.log"
check_log "$tidy_dir/tidy.log" "$root"
