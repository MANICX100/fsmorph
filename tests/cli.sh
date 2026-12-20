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
./fsmorph plan /data FAT32 --cluster-size 64KiB --fstab "$tmp/table" >"$tmp/result" 2>&1
case "$(cat "$tmp/result")" in
    *'Warning: 65536 byte clusters'*'Requested cluster size: 65536 bytes'*' /data vfat nodev 0 0 # sample') ;;
    *) exit 1 ;;
esac
./fsmorph plan /data HFS+ --fstab "$tmp/table" --cluster-size=4096 >"$tmp/result" 2>&1
case "$(tail -1 "$tmp/result")" in
    *' /data hfsplus nodev 0 0 # sample') ;;
    *) exit 1 ;;
esac
for size in 0 -1 511 513 4junk 18446744073709551616 18446744073709551615M; do
    if ./fsmorph plan /data exfat --cluster-size "$size" --fstab "$tmp/table" >/dev/null 2>&1; then
        exit 1
    fi
done
if ./fsmorph plan /data ntfs UUID=ABCD1234ABCD1234 --cluster-size 4096 --fstab "$tmp/table" >/dev/null 2>&1; then
    exit 1
fi
cmp "$tmp/table" "$tmp/input"
