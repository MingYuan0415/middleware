#!/bin/sh

set -eu

if [ -z "${IDF_PATH:-}" ]; then
    echo "IDF_PATH is required" >&2
    exit 1
fi

version="$($IDF_PATH/tools/idf.py --version)"
if [ "$version" != "ESP-IDF v6.1.1" ]; then
    echo "ESP-IDF baseline changed: expected ESP-IDF v6.1.1, got $version" >&2
    exit 1
fi

check_source()
{
    relative_path="$1"
    expected_hash="$2"
    source_path="$IDF_PATH/$relative_path"
    if [ ! -f "$source_path" ]; then
        echo "ESP-IDF source missing: $relative_path" >&2
        exit 1
    fi
    actual_hash="$(sha256sum "$source_path" | awk '{print $1}')"
    if [ "$actual_hash" != "$expected_hash" ]; then
        echo "ESP-IDF source changed; manual BLE runtime review required: $relative_path" >&2
        exit 1
    fi
}

check_contains()
{
    relative_path="$1"
    expected_text="$2"
    source_path="$IDF_PATH/$relative_path"
    if ! grep -F "$expected_text" "$source_path" >/dev/null; then
        echo "ESP-IDF assumption missing in $relative_path: $expected_text" >&2
        exit 1
    fi
}

NIMBLE="components/bt/host/nimble/nimble"
NIMBLE_HOST="$NIMBLE/nimble/host"

check_source \
    "$NIMBLE_HOST/include/host/ble_gatt.h" \
    "526f33672b12ffe46ef6cb15801a92585a7fb9c317e912903bf0e4acaa7102dc"
check_source \
    "$NIMBLE_HOST/include/host/ble_gap.h" \
    "92012bd86839472c12e131cf710df6176aceefdeaefda218c6cbfdec69d65b80"
check_source \
    "$NIMBLE_HOST/src/ble_gap.c" \
    "5ac0f49729bb05389348dec7eb698a18876b62ffb1a4d25ac4a701315a416f9a"
check_source \
    "$NIMBLE_HOST/src/ble_hs_pvcy.c" \
    "da7d6a5c7fd08914287acf4e533b7aa15840d3418219ceda3484d37fcef16419"
check_source \
    "$NIMBLE_HOST/src/ble_store.c" \
    "20e33ddbf0bf19671e1fabbd3cf12512013555f7ca0828b1025cee422655c2fd"
check_source \
    "$NIMBLE_HOST/src/ble_hs_conn.c" \
    "27a3d815e5b7b71a27757f5409192650249c4af08f0de734e8f3cc956819e01d"
check_source \
    "$NIMBLE_HOST/src/ble_store_util.c" \
    "2ba950c46b83b7411a00033406c044441a594d8fb614965487e16e5f195f1b5f"
check_source \
    "$NIMBLE_HOST/store/config/src/ble_store_config.c" \
    "08f750e582c48b271a9280926386bf7676d2d6a8bd9091d2f0682f85de11237b"
check_source \
    "$NIMBLE_HOST/store/config/src/ble_store_nvs.c" \
    "8cc38037557375fd75af1c3cacaa2cc36da3c12c1dd9efe7a9ffa4a13cdb2441"
check_source \
    "$NIMBLE_HOST/src/ble_gatts.c" \
    "f47e5827ee25beef8adadc4cf08e453586b6dda0209bc353726d7fa45d2ededd"
check_source \
    "$NIMBLE_HOST/src/ble_gattc.c" \
    "8a1e30497f4c632ef407d30cb92748e90657c57ee947d3efb62978ed1943eae5"
check_source \
    "$NIMBLE_HOST/src/ble_att_svr.c" \
    "e025a45415a3356c0ebe9d1316847dd50d3f1ce650a3a0893c7eb4925f385afd"
check_source \
    "$NIMBLE_HOST/src/ble_sm.c" \
    "6f00074f6b4225cc21833f3340e82582629aed185647f49400947bdf76bf5eef"
check_source \
    "$NIMBLE/porting/nimble/src/nimble_port.c" \
    "da06b59f6354dc564444b1cb259692170b2b52716fdfa9df3d1b692aabc82d61"
check_source \
    "$NIMBLE_HOST/src/ble_hs.c" \
    "54e9d6b0c93a1bd1ad6218bfe667b8a2c39b9824c22f84987794d70416c46682"
check_source \
    "$NIMBLE_HOST/src/ble_hs_cfg.c" \
    "5d0dedb23d5e7c1ca7512d95fd81bc2804c52cc51e291f0ed9903376c4163f3b"
check_source \
    "$NIMBLE_HOST/src/ble_hs_startup.c" \
    "18ad00c11d52f22aa8bf948ba01d8e06feb7172ba319d6acee5f047df2403ea5"
check_source \
    "$NIMBLE_HOST/src/ble_hs_mbuf.c" \
    "a4c4caec4990adb35c1fc3b3a16d13674988ec040b4b930e428d6ea87e2255a8"
check_source \
    "$NIMBLE_HOST/include/host/ble_att.h" \
    "a97eca1a502bbf4d1f91a0ce6ff0996c74dc68606e13e8e67f7fcfd676e6c9c7"
check_source \
    "components/bt/host/nimble/port/include/esp_nimble_cfg.h" \
    "8f30517605c773514025a9e824953e4e4c5caa49ff3f507fcf5aab0384d6e5c8"
check_source \
    "components/bt/host/nimble/Kconfig.in" \
    "ca665471f9ebc76b4b1cbcc6878b1ff4eae45fcc3473a72339f6459ce412632b"

# Privacy startup installs the config store on first initialization. After
# a host reset, sync may see the existing guard or a reinstalled writer.
check_contains \
    "$NIMBLE/porting/nimble/src/nimble_port.c" \
    "ble_transport_hs_init();"
check_contains \
    "$NIMBLE_HOST/src/ble_hs.c" \
    "rc = ble_hs_startup_go();"
check_contains \
    "$NIMBLE_HOST/src/ble_hs.c" \
    "rc = ble_hs_sync();"
check_contains \
    "$NIMBLE_HOST/src/ble_hs.c" \
    "    ble_hs_sync();"
check_contains \
    "$NIMBLE_HOST/src/ble_hs.c" \
    "ble_hs_cfg.sync_cb();"
check_contains \
    "$NIMBLE_HOST/src/ble_hs_startup.c" \
    "ble_hs_pvcy_set_default_irk();"
check_contains \
    "$NIMBLE_HOST/src/ble_hs_pvcy.c" \
    "if (!ble_hs_pvcy_ctx->pvcy_started)"
check_contains \
    "$NIMBLE_HOST/src/ble_hs_pvcy.c" \
    "ble_store_config_init();"
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_config.c" \
    "ble_hs_cfg.store_write_cb = ble_store_config_write;"
check_contains \
    "$NIMBLE_HOST/src/ble_hs_pvcy.c" \
    "ble_hs_pvcy_remove_entry(uint8_t addr_type, const uint8_t *addr)"

# ESP32-S3 uses controller privacy, not ESP32-only host privacy. Therefore the
# persisted schema contains the six public store families below and no private
# p_dev_rec family. The compiled NVS implementation discards restore errors;
# the runtime's pre-reconciliation audit is the fail-closed boundary.
check_contains \
    "components/bt/host/nimble/Kconfig.in" \
    "depends on BT_NIMBLE_ENABLED && BT_NIMBLE_HS_PVCY && IDF_TARGET_ESP32"
check_contains \
    "components/bt/host/nimble/port/include/esp_nimble_cfg.h" \
    "#define MYNEWT_VAL_BLE_HOST_BASED_PRIVACY (0)"
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_nvs.c" \
    "#define NIMBLE_NVS_NAMESPACE                     \"nimble_bond\""
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_nvs.c" \
    "err = ble_nvs_restore_sec_keys();"
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_nvs.c" \
    "ESP_LOGE(TAG, \"NVS operation failed, can't retrieve the bonding info\");"

# The PEER_ADDR iterator accepts BLE_ADDR_ANY. Exact lookups by either
# address still support targeted restore, revoke and reset verification.
check_contains \
    "$NIMBLE_HOST/src/ble_store.c" \
    "key.rpa_rec.peer_rpa_addr = *BLE_ADDR_ANY;"
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_config.c" \
    "if (ble_addr_cmp(&key->peer_rpa_addr, BLE_ADDR_ANY))"
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_config.c" \
    "ble_addr_cmp(&rpa_rec->peer_rpa_addr, &key->peer_rpa_addr) &&"
check_contains \
    "$NIMBLE_HOST/store/config/src/ble_store_config.c" \
    "ble_addr_cmp(&rpa_rec->peer_addr, &key->peer_rpa_addr)"

# The Mosaico build intercepts these call sites in specific SDK translation
# units. A moved call can silently bypass an adapter even when it compiles.
BLUEDROID="components/bt/host/bluedroid"
L2CAP="$BLUEDROID/stack/l2cap"
check_contains "components/bt/common/btc/core/btc_task.c" \
    "osi_thread_post(btc_thread, btc_thread_handler, msg, 0, timeout)"
check_contains "$BLUEDROID/btc/profile/std/gatt/btc_gatts.c" \
    "btc_transfer_context(&msg, p_data, btc_gatts_cb_event_param_len(event)"
check_contains "$BLUEDROID/btc/profile/std/ble_l2cap/btc_ble_l2cap.c" \
    "btc_transfer_context(&msg, param, sizeof(esp_ble_l2cap_cb_param_t)"
check_contains "$BLUEDROID/api/esp_gatts_api.c" \
    "l2ble_update_att_acl_pkt_num(L2CA_ADD_BTC_NUM, NULL)"
check_contains "$L2CAP/l2c_api.c" "btsnd_hcic_disconnect (p_lcb->handle, HCI_ERR_PEER_USER)"
check_contains "$L2CAP/l2c_main.c" "l2c_ble_le_coc_data_ind(p_ccb, p_msg)"
check_contains "$L2CAP/l2c_ble.c" "l2cu_send_peer_ble_flow_control_credit(p_ccb, credit_value)"
check_contains "$L2CAP/l2c_link.c" "list_append(p_lcb->link_xmit_data_q, p_buf)"

# The port keeps congested indications pending, observes Service Changed
# acknowledgements and accounts for one manual credit per received K-frame.
check_contains "$BLUEDROID/stack/gatt/gatt_api.c" \
    "cmd_status == GATT_SUCCESS || cmd_status == GATT_CONGESTED"
check_contains "$BLUEDROID/stack/gatt/gatt_sr.c" \
    "(*gatt_cb.cb_info.p_srv_chg_callback)(GATTS_SRV_CHG_CMD_UPDATE_CLIENT, &req, NULL)"
check_contains "$L2CAP/l2c_ble_le_coc.c" "p_ccb->le_coc_rx_manual_owed++"
check_contains "$L2CAP/l2c_ble_le_coc.c" "p_ccb->le_coc_tx_sdu = (BT_HDR *)fixed_queue_dequeue"

echo "ESP-IDF BLE runtime baseline assumptions verified"
