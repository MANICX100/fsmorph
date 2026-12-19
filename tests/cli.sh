#!/bin/sh
set -eu
tmp=$(mktemp -d)
trap 'rm -f "$tmp/table" "$tmp/result" "$tmp/input"; rmdir "$tmp"' EXIT
printf '%s\n' '# sample' 'UUID=e19dc586-210e-4e57-ba5f-617377d13299 /data xfs inode64,nodev 0 2 # sample' >"$tmp/table"
cp "$tmp/table" "$tmp/input"
./fsmorph plan /data zfs tank/data --fstab "$tmp/table" >"$tmp/result"
case "$(tail -1 "$tmp/result")" in
    'tank/data /data zfs nodev,x-systemd.requires=zfs-import.target 0 0 # sample') ;;
    *) exit 1 ;;
esac
cmp "$tmp/table" "$tmp/input"
if ./fsmorph schedule /data zfs tank/data 2>/dev/null; then exit 1; fi
if ./fsmorph schedule /data zfs tank/data --fstab "$tmp/table" --accept-data-loss 2>/dev/null; then exit 1; fi
./fsmorph plan /data zfs --fstab "$tmp/table" >"$tmp/result"
case "$(cat "$tmp/result")" in
    *"FULL REWRITE:"*"fsmorph-import@"*) ;;
    *) exit 1 ;;
esac
if ./fsmorph zfs "$tmp/table" 2>/dev/null; then exit 1; fi
cmp "$tmp/table" "$tmp/input"
