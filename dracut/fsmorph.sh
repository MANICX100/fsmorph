#!/bin/sh
# Sourced by dracut after oldroot teardown. Never retry a failed conversion.
if [ "${ACTION:-}" = reboot ] && [ -f /fsmorph.job ]; then
    if ! /usr/bin/fsmorph _shutdown; then
        echo 'fsmorph FAILED. Check filesystems and fstab before use. Rebooting in 30 seconds.' >&2
        sleep 30
    fi
fi
true
