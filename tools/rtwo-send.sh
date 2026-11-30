#!/bin/bash
# rtwo-send.sh HEAD IMAGE : stage a `mkpayload.py --head-only` payload and its RAM
# disk into the rtwo shim (Git Bash, Windows fastboot) and boot it.
#
# Fastboot sizes are 32-bit, so: `oem reserve <total>`, the head, then the image
# in 1 GiB parts that the shim appends. Before every part the shim reports how
# much of the reservation arrived (`getvar reserve` = "<got>/<total>"), so a part
# that failed, hung or whose OKAY the PC missed is resent from exactly the right
# offset and never counted twice (two such misses on 2026-11-29). RTWO_RESUME=1
# continues a reservation of the same size left by an earlier run.
set -euo pipefail
head=$1 img=$2 FB=${FASTBOOT:-/c/Users/Vik/Documents/android/platform-tools/fastboot.exe}
PART=${RTWO_PART:-$((1 << 30))}	# RTWO_PART: smaller parts for tests
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# The shim waits for a stalled transfer until its 300 s idle limit: keep asking.
reserve() {
	local r i
	for ((i = 0; i < 40; i++)); do
		r=$(timeout 30 "$FB" getvar reserve 2>&1 | sed -n 's/^reserve: //p')
		[[ $r == */* ]] && { echo "$r"; return; }
		sleep 10
	done
	echo "the shim does not answer" >&2
	exit 1
}

timeout 30 "$FB" getvar product 2>&1 | grep -q 'product: rtwo-shim' || { echo "the device is not the rtwo shim" >&2; exit 1; }
hsize=$(stat -c%s "$head")
size=$(stat -c%s "$img")
total=$((hsize + size))
r=$(reserve)
if [[ ${RTWO_RESUME:-} != 1 || $((16#${r#*/})) -ne $total ]]; then
	# Trust the shim's state, not the reply: Windows fastboot missed this OKAY too (23:09).
	for ((i = 0; ; i++)); do
		timeout 30 "$FB" oem reserve "$(printf %x "$total")" || true
		r=$(reserve)
		[[ $r == "0000000000000000/$(printf %016x "$total")" ]] && break
		((i < 3)) || { echo "the shim did not take the reservation ($r)" >&2; exit 1; }
	done
fi

fails=0
while :; do
	r=$(reserve)
	got=$((16#${r%/*}))
	((got != total)) || break
	if ((got < hsize)); then
		((got == 0)) || { echo "head only partly staged ($got bytes)" >&2; exit 1; }
		src=$head len=$hsize
	else
		off=$((got - hsize))
		len=$((size - off < PART ? size - off : PART))
		dd if="$img" of="$tmp/part" bs=4M iflag=skip_bytes,count_bytes skip="$off" count="$len" status=none
		src=$tmp/part
	fi
	echo "$(date +%T) $((got >> 20)) of $((total >> 20)) MiB staged, sending $((len >> 20)) MiB"
	if ! timeout 180 "$FB" stage "$(cygpath -w "$src")"; then
		((++fails <= 5)) || { echo "too many failed parts" >&2; exit 1; }
		echo "part failed, asking the shim what arrived"
		sleep 3
	fi
done
# The shim boots XNU right after this reply; a missed OKAY changes nothing.
timeout 30 "$FB" oem boot || echo "(no reply to oem boot; the shim may have booted anyway)"
echo "oem boot sent at $(date +%T)"
