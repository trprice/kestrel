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
#     -o, --output FILE    write resolved TU paths to FILE
#     -i, --input FILE     read TU paths from FILE instead of diffing git
#     -h, --help           print this help and exit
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
        git diff --name-only --diff-filter=ACMR "${rev}...HEAD"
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

tu_list=()
if [[ -n "$input_file" ]]; then
    mapfile -t tu_list < <(grep -v '^[[:space:]]*$' "$input_file" || true)
else
    [[ -n "$base" ]] || base=$(detect_base)
    if [[ -n "$base" ]]; then
        mapfile -t tu_list < <(collect_tus "$base")
    fi
fi

count=${#tu_list[@]}
if [[ -n "$output_file" ]]; then
    if (( count > 0 )); then
        printf '%s\n' "${tu_list[@]}" > "$output_file"
    else
        : > "$output_file"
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

if [[ -n "$docker_image" ]]; then
    # Mount at /work/kestrel so .clang-tidy's HeaderFilterRegex
    # (.*/kestrel/(include|src|app|tests)/.*) matches project headers, and fail
    # on any warning or error in /work/kestrel (ignoring spdlog's bundled fmt
    # static-analyzer false positive noted in .clang-tidy).
    printf '%s\n' "${tu_list[@]}" | \
        docker run -i --rm --network none -e TIDY_JOBS="$jobs" \
            -v "$repo_root":/work/kestrel:ro -w /work/kestrel \
            --entrypoint bash "$docker_image" -c '
                set -euo pipefail
                cat > /tmp/tidy-files.txt
                cmake -S /work/kestrel -B /tidy -G Ninja \
                    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
                mkdir -p /tmp/tidy-out
                rc=0
                nl -ba -n rz -w4 -s" " /tmp/tidy-files.txt | \
                    xargs -r -P"$TIDY_JOBS" -L1 bash -c '\''
                        idx="$1"
                        tu="$2"
                        clang-tidy -p /tidy -quiet "/work/kestrel/$tu" \
                            > "/tmp/tidy-out/${idx}.log" 2>&1
                    '\'' _ || rc=$?
                cat /tmp/tidy-out/*.log > /tmp/tidy.log 2>/dev/null || true
                cat /tmp/tidy.log
                if grep -E ": error:" /tmp/tidy.log >/dev/null ||
                   grep -E "^/work/kestrel/.*: (warning|error):" \
                       /tmp/tidy.log >/dev/null ||
                   (( rc != 0 )); then
                    echo "clang-tidy reported diagnostics in Kestrel" \
                         "sources." >&2
                    exit 1
                fi
            '
    exit 0
fi

if [[ ! -f "${build_dir}/compile_commands.json" ]]; then
    echo "missing ${build_dir}/compile_commands.json" \
         "(configure CMake first or pass --docker kestrel-test)" >&2
    exit 2
fi

tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT
printf '%s\n' "${tu_list[@]}" > "$tmp_dir/files.txt"
mkdir -p "$tmp_dir/out"

rc=0
nl -ba -n rz -w4 -s" " "$tmp_dir/files.txt" | \
    xargs -r -P"$jobs" -L1 bash -c '
        build_dir="$1"
        repo_root="$2"
        out_dir="$3"
        idx="$4"
        tu="$5"
        clang-tidy -p "$build_dir" -quiet "$repo_root/$tu" \
            > "$out_dir/${idx}.log" 2>&1
    ' _ "$build_dir" "$repo_root" "$tmp_dir/out" || rc=$?

cat "$tmp_dir"/out/*.log > "$tmp_dir/tidy.log" 2>/dev/null || true
cat "$tmp_dir/tidy.log"

root_esc=$(printf '%s' "$repo_root" | sed 's/[.[\\*^$()+?{|]/\\&/g')
if grep -E ": error:" "$tmp_dir/tidy.log" >/dev/null ||
   grep -E "^${root_esc}/(include|src|app|tests)/.*: (warning|error):" \
       "$tmp_dir/tidy.log" >/dev/null ||
   (( rc != 0 )); then
    echo "clang-tidy reported diagnostics in Kestrel sources." >&2
    exit 1
fi
