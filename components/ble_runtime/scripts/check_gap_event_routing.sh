#!/bin/sh

set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
source_path="$script_dir/../src/ble_nimble_port.c"

if [ ! -f "$source_path" ]; then
    echo "BLE runtime source missing: $source_path" >&2
    exit 1
fi

awk '
    /^static int _ble_nimble_port_gap_connection_event\(/ { owner = "connection" }
    /^static int _ble_nimble_port_gap_event\(/ { owner = "listener" }
    /^}/ { owner = "" }
    owner && $1 == "case" { event = $2; handled[owner, event] = 1 }
    owner == "listener" && event == "BLE_GAP_EVENT_CONN_UPDATE:" {
        if (/_ble_nimble_port_log_params\(/) params = 1
        if (/_ble_nimble_port_link_diag_maybe_log\(/) summary = 1
    }
    END {
        split("IDENTITY_RESOLVED REPEAT_PAIRING PASSKEY_ACTION", events, " ")
        for (i in events) {
            label = "BLE_GAP_EVENT_" events[i] ":"
            if (!handled["connection", label] || handled["listener", label]) {
                print label " expected only in the connection callback" > "/dev/stderr"
                exit 1
            }
        }
        if (!handled["listener", "BLE_GAP_EVENT_CONNECT:"]) {
            print "Missing global GAP connect handler" > "/dev/stderr"
            exit 1
        }
        if (!params || !summary) {
            print "GAP updates must feed parameter logging and the throttled link summary" > "/dev/stderr"
            exit 1
        }
    }
' "$source_path"

echo "BLE GAP connection callback routing verified"
