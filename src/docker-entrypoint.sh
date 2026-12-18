#!/bin/sh
# Runs the payload as the unprivileged 'app' user (uid 10001). Every entry in
# the runtime images goes through this script so the main process never runs
# as root, while host-mounted writable dirs (/root/logs, /memory-logs,
# /profiles, /crash-dumps) can still be re-owned on each start (their uid is
# the host's, visible in the container without CAP_CHOWN only after a chown
# done by root at boot).
set -eu

# TSan (GCC) requires a low-ASLR personality: its shadow memory needs a huge
# contiguous virtual range, and with high mmap_rnd_bits the runtime fails with
# "incompatible memory layout ... unable to disable ASLR". setarch -R sets
# ADDR_NO_RANDOMIZE for this process only (no root needed), which resolves it.
# Enabled only for TSan builds via L2_DISABLE_ASLR=true in the runtime-tsan
# stage; the release/ASan/profiler images leave it unset.
DISABLE_ASLR="${L2_DISABLE_ASLR:-false}"
if [ "$DISABLE_ASLR" = "true" ]; then
  # setarch is present in the runtime images (binutils dependency).
  ASLR_WRAP="setarch $(uname -m) -R"
else
  ASLR_WRAP=""
fi

if [ "$(id -u)" = "0" ]; then
  chown -R app:app /root /memory-logs /profiles /crash-dumps /spider 2>/dev/null || true
  if [ -n "$ASLR_WRAP" ]; then
    exec $ASLR_WRAP setpriv --reuid 10001 --regid 10001 --clear-groups "$@"
  fi
  exec setpriv --reuid 10001 --regid 10001 --clear-groups "$@"
fi

if [ -n "$ASLR_WRAP" ]; then
  exec $ASLR_WRAP "$@"
fi

exec "$@"
