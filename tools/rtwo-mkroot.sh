#!/bin/bash
# rtwo-mkroot.sh: build the trimmed iOS RAM root in WSL. Run with sudo.
# Needs ~/ipsw-20H392/{extract/*.dmg,os-files.list,os-loctables.list,hfsplus.ko}
# and apfs-fuse in ~/.local/bin. Output: ~/ipsw-20H392/ios-rtwo-root.img.
set -euo pipefail
user=${SUDO_USER:?run with sudo}
D=$(getent passwd "$user" | cut -d: -f6)/ipsw-20H392
X=$D/extract
R=$(dirname "$(realpath "$0")")
export PATH=$(dirname "$D")/.local/bin:/usr/sbin:/usr/bin:/sbin:/bin
out=$D/ios-rtwo-root.img
# resume: copy done, continue mkiosroot from the logd step. finish: mkiosroot done.
step=${1:-}
[[ $step != resume ]] || export RTWO_RESUME=1

# WSL's kernel has no HFS+: load the module built from the matching source
# (forced: built without Module.symvers; gone again when WSL restarts).
grep -qw hfsplus /proc/filesystems || insmod -f "$D/hfsplus.ko"

if [[ $step != finish ]]; then
	RTWO_LIST=$D/os-files.list RTWO_LOCLIST=$D/os-loctables.list \
		bash "$R/mkiosroot.sh" "$X/087-86698-044.dmg" "$X/087-86593-047.dmg" "$X/087-86715-047.dmg" "$out" 7400M
fi

mnt=$(mktemp -d)
mount -t hfsplus -o loop,force "$out" "$mnt"
trap 'umount "$mnt"; rmdir "$mnt"' EXIT
python3 "$R/rtwo-trim.py" prune "$mnt"
python3 "$R/sweet-root-tweaks.py" "$mnt"
df -h "$mnt"
umount "$mnt"
rmdir "$mnt"
trap - EXIT
fsck.hfsplus -f -y "$out" | grep -v 'Illegal name' || true
fsck.hfsplus -f -n "$out" || fsck.hfsplus -f -y "$out"
chown "$user": "$out"
chmod 644 "$out"
echo "done: $out"
