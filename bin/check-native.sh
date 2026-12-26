#!/usr/bin/env bash
# cppcheck the native (portduino) build, which the check matrix never covers: every
# native env is board_level = extra, and `pio check -e native` abandons each file at
# a #error. Usage: check-native.sh <file-list> | --all
# CPPCHECK_BUILD_DIR keeps per-file results: a rerun re-analyses only files whose code or includes changed.
# Exit: 0 clean, 1 defects, 2 setup error, 3 a file was not analysed or the canary missed.
set -uo pipefail
root=$(git rev-parse --show-toplevel) || exit 2
cd "$root" || exit 2
CC=${CPPCHECK:-$(command -v cppcheck || echo "$HOME/.platformio/packages/tool-cppcheck/cppcheck")}
[[ -x $CC ]] || { echo "no cppcheck at $CC (set CPPCHECK)" >&2; exit 2; }
if [[ ${1:-} == --all ]]; then
  all=1
else
  all=0
  list=${1:?usage: check-native.sh <file-list> | --all}
  [[ -f $list && -r $list ]] || { echo "cannot read the file list $list" >&2; exit 2; }
fi
# Keep only the native tree. src/mesh/generated/ is skipped too: every finding in it is suppressed anyway.
native() {
  grep -Ev '^src/(nimble|mesh/(wifi|http|eth|generated)|modules/esp32|platform/portduino/wasm)/' |
    awk '!/^src\/platform\// || /^src\/platform\/portduino\//'
}
if ((all)); then
  mapfile -t src < <(find src -name '*.cpp' | native | sort -u)
  filter=("${src[@]}")
else
  mapfile -t filter < <(grep -E '^src/.*\.(cpp|h)$' "$list" | native |
    while read -r f; do [[ -f $f ]] && echo "$f"; done)
  mapfile -t src < <(printf '%s\n' "${filter[@]}" | grep -E '\.cpp$' || true)
  (( ${#src[@]} )) || src=("${filter[@]}")
fi
(( ${#src[@]} )) || { echo "RESULT: CLEAN (no files)"; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# No suppression may hide an abandonment (a file cppcheck never analysed, even via an included header): abandonment
# ids are dropped, and every-id path entries (*:path) are kept out of cppcheck and applied to defects only, below.
ID='(preprocessorErrorDirective|syntaxError|toomanyconfigs|internalAstError|unknownMacro)'
cat suppressions.txt bin/suppressions-native.txt 2>/dev/null | grep -Ev "^$ID(:|$)" | grep -v '^\*:' > "$tmp/supp.txt"
mapfile -t quiet < <(cat suppressions.txt bin/suppressions-native.txt 2>/dev/null | sed -n 's/^\*:\(.*\)$/\1/p')
args=(--quiet --language=c++ --std=c++20
  --enable=warning,style,performance,portability,information
  --template='{file}:{line}: {severity} {id}: {message}' --inline-suppr
  --suppressions-list="$tmp/supp.txt"
  --suppress=missingInclude --suppress=missingIncludeSystem
  --suppress=checkersReport --suppress=unmatchedSuppression
  -DAPP_VERSION=1.0.0 -DPROGMEM= -DARCH_PORTDUINO -DPORTDUINO_LINUX_HARDWARE
  -Isrc -Isrc/mesh -Isrc/mesh/generated -Isrc/platform/portduino -Ivariants/native/portduino)
fw="$HOME/.platformio/packages/framework-portduino/cores/portduino"
[[ -d $fw ]] && args+=(-I"$fw")
pb=0
for d in .pio/libdeps/native/Nanopb; do
  [[ -f $d/pb.h ]] && { args+=(-I"$d"); pb=1; }
done
((pb)) || args+=(-DPB_PROTO_HEADER_VERSION=40)
cp src/mesh/Router.cpp "$tmp/canary.cpp"
printf '\nint cppcheckCanary(){ int a[4]; a[4]=1; int *p=nullptr; return *p+a[0]; }\n' >> "$tmp/canary.cpp"
nice -n 10 "$CC" "${args[@]}" "$tmp/canary.cpp" > "$tmp/canary.out" 2>&1
grep -q arrayIndexOutOfBounds "$tmp/canary.out" && grep -q nullPointer "$tmp/canary.out" ||
  { echo "RESULT: CANARY MISSED (the check is hollow)"; exit 3; }
jobs=()
(( ${#src[@]} > 1 )) && jobs=(-j"${CPPCHECK_JOBS:-2}")
cache=()
[[ -n ${CPPCHECK_BUILD_DIR:-} ]] && { mkdir -p "$CPPCHECK_BUILD_DIR" || exit 2; cache=(--cppcheck-build-dir="$CPPCHECK_BUILD_DIR"); }
nice -n 10 "$CC" "${jobs[@]}" "${cache[@]}" "${args[@]}" "${src[@]}" > "$tmp/out" 2>&1
status=$?
grep -q '^cppcheck: error:' "$tmp/out" && { cat "$tmp/out"; exit 2; }
grep -E ": [a-z]+ $ID:" "$tmp/out" > "$tmp/abandoned"
grep -E ': (error|warning|style|performance|portability) ' "$tmp/out" |
  grep -Ev ": [a-z]+ $ID:" | while IFS= read -r line; do
    # shellcheck disable=SC2053 # q is a glob on purpose
    for q in "${quiet[@]}"; do [[ ${line%%:*} == $q ]] && continue 2; done
    printf '%s\n' "$line"
  done > "$tmp/defects"
: > "$tmp/report"
# --all reports every defect in our tree, headers included; a file list reports only its own files.
if ((all)); then grep -E '^(src|variants)/' "$tmp/defects" > "$tmp/report" || true
else for f in "${filter[@]}"; do grep -F "$f:" "$tmp/defects" >> "$tmp/report" || true; done; fi
sort -u "$tmp/report"
if (( $(wc -l < "$tmp/report") > 0 )); then
  echo "RESULT: $(wc -l < "$tmp/report") defect(s); $(wc -l < "$tmp/abandoned") not analysed"
  exit 1
fi
if (( $(wc -l < "$tmp/abandoned") > 0 )); then
  cat "$tmp/abandoned"
  echo "RESULT: NOT ANALYSED"; exit 3
fi
if ((status != 0)) && [[ ! -s "$tmp/defects" && ! -s "$tmp/abandoned" ]]; then
  cat "$tmp/out"
  echo "RESULT: cppcheck exited $status without a recognised diagnostic"; exit 2
fi
echo "RESULT: CLEAN (${#src[@]} file(s))"
