#!/usr/bin/env bash
# cppcheck the native (portduino) build, which the check matrix never covers: every
# native env is board_level = extra, and `pio check -e native` abandons each file at
# a #error. Usage: check-native.sh <file-list> | --all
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
# src/mesh/generated/ is skipped: its *:path suppression would also hide a parse failure. For wider cover, keep
# every *:path entry out of supp.txt instead and drop findings in those paths from the defects after the run.
if ((all)); then
  mapfile -t src < <(
    { find src -name '*.cpp' | grep -v '^src/platform/'; find src/platform/portduino -name '*.cpp'; } |
      grep -v '^src/platform/portduino/wasm/' | grep -v '^src/nimble/' | grep -v '^src/mesh/wifi/' |
      grep -v '^src/mesh/http/' | grep -v '^src/mesh/eth/' | grep -v '^src/modules/esp32/' |
      grep -v '^src/mesh/generated/' | sort -u
  )
  filter=("${src[@]}")
else
  mapfile -t filter < <(grep -E '^src/.*\.(cpp|h)$' "$list" | grep -v '^src/mesh/generated/' |
    while read -r f; do [[ -f $f ]] && echo "$f"; done)
  mapfile -t src < <(printf '%s\n' "${filter[@]}" | grep -E '\.cpp$' || true)
  (( ${#src[@]} )) || src=("${filter[@]}")
fi
(( ${#src[@]} )) || { echo "RESULT: CLEAN (no files)"; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# Native-only artefacts go in bin/suppressions-native.txt. No list may suppress an abandonment id,
# which would hide a file cppcheck never analysed.
ID='(preprocessorErrorDirective|syntaxError|toomanyconfigs|internalAstError|unknownMacro)'
cat suppressions.txt bin/suppressions-native.txt 2>/dev/null | grep -Ev "^$ID(:|$)" > "$tmp/supp.txt"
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
nice -n 10 "$CC" "${jobs[@]}" "${args[@]}" "${src[@]}" > "$tmp/out" 2>&1
status=$?
grep -q '^cppcheck: error:' "$tmp/out" && { cat "$tmp/out"; exit 2; }
grep -E ": [a-z]+ $ID:" "$tmp/out" > "$tmp/abandoned"
grep -E ': (error|warning|style|performance|portability) ' "$tmp/out" |
  grep -Ev ": [a-z]+ $ID:" > "$tmp/defects"
: > "$tmp/report"
for f in "${filter[@]}"; do grep -F "$f:" "$tmp/defects" >> "$tmp/report" || true; done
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
