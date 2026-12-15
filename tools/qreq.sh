#!/usr/bin/env bash
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="$HERE/../"

# fixing up path env
export PATH=$ROOT/Build/irecovery/bin:$ROOT/eBoot/Build/tools:$PATH

retry()
{
    attempts=0

    until irecovery "$@"; do
        if ! kill -0 "$VM_PID" 2>/dev/null; then
            echo "qreq: VM terminated unexpectedly" >&2
            exit 1
        fi

        attempts=$((attempts + 1))

        if [ "$attempts" -ge 120 ]; then
            echo "qreq: device timeout" >&2
            exit 1
        fi

        sleep 1
    done
}

log()
{
    printf '\033[1;94m=> %s\033[0m\n' "$*"
}

# check if it is in recovery already
INFO="$(retry -q)"
SRTG="$(awk -F': *' '/^SRTG?:/ {print $2}' <<< "$INFO" | tr -d '\r')"

if [[ "$SRTG" == "N/A" ]]; then
    log "rebooting device into DFU"
    retry -c "reboot"
fi

# we need ECID and NONC
INFO="$(retry -q)"

ECID="$(awk -F': *' '/^ECID:/ {print $2}' <<< "$INFO" | tr -d '\r')"
NONCE="$(awk -F': *' '/^NONCE?:/ {print $2}' <<< "$INFO" | tr -d '\r')"
SRTG="$(awk -F': *' '/^SRTG?:/ {print $2}' <<< "$INFO" | tr -d '\r')"

if [[ -z "$ECID" || -z "$NONCE" || "$NONCE" == "N/A" ]]; then
    echo "Error: Could not read ECID or NONC from device" >&2
    exit 1
fi

log "ECID: $ECID"
log "NONCE: $NONCE"
log "SRTG: $SRTG"

# need some writing space
mkdir -p "$ROOT/tmp"

# need to make a new manifest
img4 --ecid $ECID --nonce $NONCE manifest "$HOME/.emexlabs/img4" "$ROOT/tmp/recovery.im4m" "$ROOT/eBoot/Build/im4p/ebss.im4p" "$ROOT/eBoot/Build/im4p/ebec.im4p" "$ROOT/eBoot/Build/im4p/emexlogo.im4p"
log "created IM4M at '$ROOT/tmp/recovery.im4m'"

# now using the manifest we make amazing new IMG4's
img4 --ecid $ECID --nonce $NONCE stitch "$HOME/.emexlabs/img4" "$ROOT/eBoot/Build/im4p/ebss.im4p" "$ROOT/tmp/recovery.im4m" "$ROOT/tmp/ebss.img4"
log "created EBSS IMG4 container at '$ROOT/tmp/ebss.img4'"
img4 --ecid $ECID --nonce $NONCE stitch "$HOME/.emexlabs/img4" "$ROOT/eBoot/Build/im4p/ebec.im4p" "$ROOT/tmp/recovery.im4m" "$ROOT/tmp/ebec.img4"
log "created EBEC IMG4 container at '$ROOT/tmp/ebec.img4'"
img4 --ecid $ECID --nonce $NONCE stitch "$HOME/.emexlabs/img4" "$ROOT/eBoot/Build/im4p/emexlogo.im4p" "$ROOT/tmp/recovery.im4m" "$ROOT/tmp/emexlogo.img4"
log "created LOGO IMG4 container at '$ROOT/tmp/emexlogo.img4'"

# booting into recovery environment
log "booting into recovery"
retry -f "$ROOT/tmp/ebss.img4"
retry -f "$ROOT/tmp/ebec.img4"
retry -f "$ROOT/tmp/emexlogo.img4"
retry -c "setpicture 0"

# cleaning up
rm -rf "$ROOT/tmp"
