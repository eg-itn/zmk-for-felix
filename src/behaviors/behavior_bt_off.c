/*
 * Bluetooth profile off behaviors.
 *
 * &bt BT_DISC only drops the connection once. ZMK then restarts connectable advertising, so a
 * bonded phone or tablet reconnects right away. &bt_off N toggles a block on profile N: turning it
 * on disconnects the profile and keeps that host from reconnecting. Pressing the key again, or
 * switching to profile N, lifts the block.
 *
 * ZMK's advertising state is private, so bt_le_adv_start/stop are wrapped at link time (see
 * CMakeLists.txt) to apply the blocks: no advertising while the active profile is blocked, and an
 * accept list that leaves out blocked hosts while another profile is blocked. A connection dropped
 * on arrival is not enough: each retry stalls key input for about 75ms just before it completes.
 * An open (unpaired) active profile has to accept anyone, so a blocked host can still connect
 * then and is dropped on arrival.
 *
 * With select-profile set (&bt_sel N), the key instead unblocks profile N and selects it, like
 * &bt BT_SEL N. If the profile being left is connected, it is blocked and disconnected, so only
 * one host is connected at a time. Pressing it on the already active, blocked profile reconnects.
 *
 * &bt_off_all blocks and disconnects every profile, e.g. before putting the keyboard away.
 * &bt_sel N brings back one profile.
 *
 * Blocks are saved to settings, so they survive a reboot or waking from deep sleep.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

BUILD_ASSERT(ZMK_BLE_PROFILE_COUNT <= ATOMIC_BITS, "bt_off: too many BLE profiles");

/* Bit N is set while profile N is blocked. Written from the keymap, read from the BT thread. */
static atomic_t blocked_profiles = ATOMIC_INIT(0);

/* Last saved value of blocked_profiles, so unchanged values are not written to flash again. */
static atomic_val_t saved_blocked_profiles;

/* Active profile as of the last profile switch. Set when settings are loaded. */
static int last_active_profile = -1;

static void bt_off_save(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    atomic_val_t blocked = atomic_get(&blocked_profiles);

    if (blocked == saved_blocked_profiles) {
        return;
    }
    saved_blocked_profiles = blocked;

    int err = settings_save_one("bt_off/blocked", &blocked, sizeof(blocked));
    if (err) {
        LOG_ERR("Failed to save blocked profiles: %d", err);
    }
#endif
}

int __real_bt_le_adv_start(const struct bt_le_adv_param *param, const struct bt_data *ad,
                           size_t ad_len, const struct bt_data *sd, size_t sd_len);
int __real_bt_le_adv_stop(void);

/* ZMK starts and stops advertising from both the BT thread and the system work queue. */
static K_MUTEX_DEFINE(adv_lock);

/* The advertising ZMK last asked for. ZMK keeps it for the lifetime of the firmware. */
static bool adv_wanted;
static struct bt_le_adv_param adv_param;
static const struct bt_data *adv_ad, *adv_sd;
static size_t adv_ad_len, adv_sd_len;

/* What the running advertising was set up for, so it only restarts when one of these changes. */
static int adv_applied_active = -1;
static atomic_val_t adv_applied_blocked;
static bool adv_applied_open;

static int bt_off_adv_set_accept_list(void) {
    int err = bt_le_filter_accept_list_clear();

    for (int i = 0; !err && i < ZMK_BLE_PROFILE_COUNT; i++) {
        if (!atomic_test_bit(&blocked_profiles, i) && !zmk_ble_profile_is_open(i)) {
            err = bt_le_filter_accept_list_add(zmk_ble_profile_address(i));
        }
    }
    return err;
}

/* Restarts ZMK's advertising with the current blocks applied. Call with adv_lock held. */
static int bt_off_adv_apply(void) {
    struct bt_le_adv_param param = adv_param;

    adv_applied_active = zmk_ble_active_profile_index();
    adv_applied_blocked = atomic_get(&blocked_profiles);
    adv_applied_open = zmk_ble_active_profile_is_open();

    int err = __real_bt_le_adv_stop();
    if (err) {
        return err;
    }

    if (atomic_test_bit(&blocked_profiles, adv_applied_active)) {
        LOG_DBG("Not advertising, active profile %d is blocked", adv_applied_active);
        return 0;
    }

    if (adv_applied_blocked && !adv_applied_open) {
        err = bt_off_adv_set_accept_list();
        if (err) {
            LOG_ERR("Failed to set advertising accept list: %d", err);
            return err;
        }
        param.options |= BT_LE_ADV_OPT_FILTER_CONN;
    }

    return __real_bt_le_adv_start(&param, adv_ad, adv_ad_len, adv_sd, adv_sd_len);
}

int __wrap_bt_le_adv_start(const struct bt_le_adv_param *param, const struct bt_data *ad,
                           size_t ad_len, const struct bt_data *sd, size_t sd_len) {
    if (param->peer) {
        return __real_bt_le_adv_start(param, ad, ad_len, sd, sd_len);
    }

    k_mutex_lock(&adv_lock, K_FOREVER);
    adv_wanted = true;
    adv_param = *param;
    adv_ad = ad;
    adv_ad_len = ad_len;
    adv_sd = sd;
    adv_sd_len = sd_len;

    int err = bt_off_adv_apply();
    k_mutex_unlock(&adv_lock);
    return err;
}

int __wrap_bt_le_adv_stop(void) {
    k_mutex_lock(&adv_lock, K_FOREVER);
    adv_wanted = false;

    int err = __real_bt_le_adv_stop();
    k_mutex_unlock(&adv_lock);
    return err;
}

/* ZMK sees no reason to touch advertising when only a block changes, so this does it instead.
 * The connected check mirrors update_advertising(), since adv_wanted stays set after a connection
 * ends one-time advertising. */
static void bt_off_adv_update(void) {
    k_mutex_lock(&adv_lock, K_FOREVER);

    bool open = zmk_ble_active_profile_is_open();

    if (adv_wanted && (open || !zmk_ble_active_profile_is_connected()) &&
        (adv_applied_active != zmk_ble_active_profile_index() ||
         adv_applied_blocked != atomic_get(&blocked_profiles) || adv_applied_open != open)) {
        int err = bt_off_adv_apply();
        if (err) {
            LOG_ERR("Failed to update advertising: %d", err);
        }
    }
    k_mutex_unlock(&adv_lock);
}

#if IS_ENABLED(CONFIG_SETTINGS)

static int bt_off_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                               void *cb_arg) {
    const char *next;

    if (!settings_name_steq(name, "blocked", &next) || next) {
        return -ENOENT;
    }
    if (len != sizeof(atomic_val_t)) {
        return -EINVAL;
    }

    atomic_val_t blocked;
    int err = read_cb(cb_arg, &blocked, sizeof(blocked));
    if (err <= 0) {
        LOG_ERR("Failed to read blocked profiles: %d", err);
        return err;
    }

    atomic_set(&blocked_profiles, blocked);
    saved_blocked_profiles = blocked;
    return 0;
}

static int bt_off_settings_commit(void) {
    /* ZMK has loaded the active profile by now. Without this, the first profile changed event
     * after boot (e.g. the blocked active host reconnecting) would look like a switch. */
    last_active_profile = zmk_ble_active_profile_index();
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(bt_off, "bt_off", NULL, bt_off_settings_set, bt_off_settings_commit,
                               NULL);

#endif // IS_ENABLED(CONFIG_SETTINGS)

static void bt_off_connected(struct bt_conn *conn, uint8_t err) {
    struct bt_conn_info info;

    if (err || bt_conn_get_info(conn, &info) || info.role != BT_CONN_ROLE_PERIPHERAL) {
        return;
    }

    int profile = zmk_ble_profile_index(bt_conn_get_dst(conn));
    if (profile < 0 || !atomic_test_bit(&blocked_profiles, profile)) {
        return;
    }

    LOG_DBG("Dropping connection from blocked profile %d", profile);
    bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_POWER_OFF);
}

BT_CONN_CB_DEFINE(bt_off_conn_callbacks) = {
    .connected = bt_off_connected,
};

/* ZMK also raises this event when the active profile connects or disconnects, with the same
 * index. Only a real switch (e.g. &bt BT_SEL N) lifts the block, so a blocked host that keeps
 * reconnecting does not unblock itself. */
static int bt_off_profile_changed_listener(const zmk_event_t *eh) {
    const struct zmk_ble_active_profile_changed *ev = as_zmk_ble_active_profile_changed(eh);

    if (ev->index != last_active_profile) {
        last_active_profile = ev->index;
        if (atomic_test_and_clear_bit(&blocked_profiles, ev->index)) {
            LOG_DBG("Profile %d unblocked by profile switch", ev->index);
            bt_off_save();
        }
    }
    bt_off_adv_update();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_bt_off, bt_off_profile_changed_listener);
ZMK_SUBSCRIPTION(behavior_bt_off, zmk_ble_active_profile_changed);

static int on_bt_off_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

/* &bt_off N and &bt_sel N */

#define DT_DRV_COMPAT zmk_behavior_bt_off

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_parameter_value_metadata param1_values[] = {
    {
        .display_name = "Profile",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_RANGE,
        .range = {.min = 0, .max = ZMK_BLE_PROFILE_COUNT - 1},
    },
};

static const struct behavior_parameter_metadata_set param_metadata_set[] = {{
    .param1_values = param1_values,
    .param1_values_len = ARRAY_SIZE(param1_values),
}};

static const struct behavior_parameter_metadata metadata = {
    .sets_len = ARRAY_SIZE(param_metadata_set),
    .sets = param_metadata_set,
};

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

struct behavior_bt_off_config {
    bool select;
};

static int bt_off_select(uint32_t profile) {
    int prev = zmk_ble_active_profile_index();
    /* Block the profile being left before switching, so the listener only unblocks the new one. */
    bool block_prev = prev != profile && zmk_ble_profile_is_connected(prev);

    atomic_clear_bit(&blocked_profiles, profile);
    if (block_prev) {
        atomic_set_bit(&blocked_profiles, prev);
    }
    bt_off_save();

    int err = zmk_ble_prof_select(profile);

    if (block_prev) {
        LOG_DBG("Profile %d blocked by switch to %d", prev, profile);
        zmk_ble_prof_disconnect(prev);
    }
    bt_off_adv_update();
    return err;
}

static int on_bt_off_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_bt_off_config *cfg = dev->config;
    uint32_t profile = binding->param1;

    if (profile >= ZMK_BLE_PROFILE_COUNT) {
        return -ERANGE;
    }

    if (cfg->select) {
        return bt_off_select(profile);
    }

    if (atomic_test_and_clear_bit(&blocked_profiles, profile)) {
        LOG_DBG("Profile %d unblocked", profile);
        bt_off_save();
        bt_off_adv_update();
        return ZMK_BEHAVIOR_OPAQUE;
    }

    atomic_set_bit(&blocked_profiles, profile);
    bt_off_save();
    LOG_DBG("Profile %d blocked", profile);
    /* -ENODEV just means the profile is not connected right now. */
    zmk_ble_prof_disconnect(profile);
    bt_off_adv_update();
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_bt_off_driver_api = {
    .binding_pressed = on_bt_off_binding_pressed,
    .binding_released = on_bt_off_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

#define BT_OFF_INST(n)                                                                             \
    static const struct behavior_bt_off_config behavior_bt_off_config_##n = {                      \
        .select = DT_INST_PROP(n, select_profile),                                                 \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_bt_off_config_##n, POST_KERNEL,         \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_bt_off_driver_api);

DT_INST_FOREACH_STATUS_OKAY(BT_OFF_INST)

/* &bt_off_all */

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT zmk_behavior_bt_off_all

static int on_bt_off_all_binding_pressed(struct zmk_behavior_binding *binding,
                                         struct zmk_behavior_binding_event event) {
    for (int i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        atomic_set_bit(&blocked_profiles, i);
    }
    bt_off_save();
    LOG_DBG("All profiles blocked");

    for (int i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        if (zmk_ble_profile_is_connected(i)) {
            zmk_ble_prof_disconnect(i);
        }
    }
    bt_off_adv_update();
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_bt_off_all_driver_api = {
    .binding_pressed = on_bt_off_all_binding_pressed,
    .binding_released = on_bt_off_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

#define BT_OFF_ALL_INST(n)                                                                         \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_bt_off_all_driver_api);

DT_INST_FOREACH_STATUS_OKAY(BT_OFF_ALL_INST)
