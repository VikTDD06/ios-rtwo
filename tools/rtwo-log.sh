#!/bin/bash
# rtwo-log.sh [OUT] : fetch the console log (last 4 MiB) from the running iOS
# kernel over USB (patch 0088: the phone is fastboot device "rtwo-xnu").
# Default output: dumps/rtwo-log-HHMMSS.txt (dumps/ is not in git).
set -euo pipefail
FB=${FASTBOOT:-/c/Users/Vik/Documents/android/platform-tools/fastboot.exe}
out=${1:-$(dirname "$0")/../dumps/rtwo-log-$(date +%H%M%S).txt}
mkdir -p "$(dirname "$out")"
timeout 30 "$FB" getvar product 2>&1 | grep -q 'product: rtwo-xnu' || { echo "iOS (rtwo-xnu) is not on USB" >&2; exit 1; }
timeout 30 "$FB" oem log
timeout 60 "$FB" get_staged "$(cygpath -w "$out")"
echo "$out: $(wc -c < "$out") bytes, $(wc -l < "$out") lines"
