#!/usr/bin/env bash
# usgh-rec against simulated units (out/usgh-rec-mock, from tests/build-tests.sh): lists them,
# records a few seconds from a simulated 416H and 1216H, and checks that the simulated stream's
# counter arrived with no gap (no microframe lost) and that the SET_CUR request went out.
set -euo pipefail
cd "$(dirname "$0")/.."
secs=${1:-3}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
MOCK_LAYOUT=416h out/usgh-rec-mock -l
for layout in 416h 1216h; do
  MOCK_LAYOUT=$layout out/usgh-rec-mock -v -t "$secs" -o "$tmp/$layout.usgr" 2>"$tmp/$layout.log" || { cat "$tmp/$layout.log"; exit 1; }
  cat "$tmp/$layout.log"
  want=$([ $layout = 416h ] && echo '90 d0 03 47 01' || echo '90 d0 03 47 0c')
  grep -q "class OUT rt 22 req 01 val 0100 idx 0082 len 5: $want" "$tmp/$layout.log"
  python3 tools/usgr.py info "$tmp/$layout.usgr"
  python3 tools/usgr.py check-counter "$tmp/$layout.usgr"
done
echo "usgh-rec: simulated 416H and 1216H recorded with no gap"
