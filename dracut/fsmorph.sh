#!/bin/sh
# Sourced by dracut after oldroot teardown. Never retry a failed conversion.
if [ "${ACTION:-}" = reboot ] && [ -f /fsmorph.job ]; then
    /usr/bin/fsmorph _shutdown || echo 'fsmorph FAILED. Check filesystems and fstab before use.' >&2
fi
true
