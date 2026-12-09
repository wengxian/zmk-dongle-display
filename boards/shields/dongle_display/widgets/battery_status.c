/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/services/bas.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/split/central.h>
#include <zmk/display.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/event_manager.h>
#include <zmk/usb.h>

#include "battery_status.h"

#define DETECT_BATTERY_SIDE_FROM_KEY \
    (IS_ENABLED(CONFIG_SHIELD_VELVET_DONGLE) || \
     IS_ENABLED(CONFIG_SHIELD_EYELASH_SOFLE_CENTRAL_DONGLE) || \
     IS_ENABLED(CONFIG_SHIELD_EYESLASH_SOFLE_CENTRAL_DONGLE))

#if DETECT_BATTERY_SIDE_FROM_KEY
#include <dt-bindings/zmk/matrix_transform.h>
#include <zephyr/sys/atomic.h>
#include <zmk/events/position_state_changed.h>

BUILD_ASSERT(ZMK_SPLIT_BLE_PERIPHERAL_COUNT == 2);
static atomic_t left_slot = ATOMIC_INIT(-1);
static const uint16_t matrix_positions[] = DT_PROP(DT_NODELABEL(default_transform), map);

/* The supported Velvet and Sofle transforms start the right half at column 7. */
static int left_slot_for_key(const struct zmk_position_state_changed *key) {
    if (!key->state || key->source >= 2 || key->position >= ARRAY_SIZE(matrix_positions)) {
        return -1;
    }
    return KT_COL(matrix_positions[key->position]) < 7 ? key->source : 1 - key->source;
}
#endif

#if IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_DONGLE_BATTERY)
    #define SOURCE_OFFSET 1
#else
    #define SOURCE_OFFSET 0
#endif

#ifndef ZMK_SPLIT_BLE_PERIPHERAL_COUNT
#  define ZMK_SPLIT_BLE_PERIPHERAL_COUNT 0
#endif

#define BUFFER_SIZE LV_CANVAS_BUF_SIZE(5, 8, LV_COLOR_FORMAT_GET_BPP(LV_COLOR_FORMAT_L8), LV_DRAW_BUF_STRIDE_ALIGN)

/* Six 8-pixel characters with 1-pixel spacing, then a gap and the 5-pixel icon. */
#define LABEL_WIDTH 53
#define ICON_X (LABEL_WIDTH + 2)
#define ROW_HEIGHT 10

struct battery_state {
    uint8_t levels[ZMK_SPLIT_BLE_PERIPHERAL_COUNT + SOURCE_OFFSET];
    bool usb_present;
};

struct battery_object {
    lv_obj_t *symbol;
    lv_obj_t *label;
} battery_objects[ZMK_SPLIT_BLE_PERIPHERAL_COUNT + SOURCE_OFFSET];
    
static lv_color_t battery_image_buffer[ZMK_SPLIT_BLE_PERIPHERAL_COUNT + SOURCE_OFFSET][BUFFER_SIZE];

static void draw_battery(lv_obj_t *canvas, uint8_t level, bool usb_present) {
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_COVER);
    
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);

    lv_draw_rect_dsc_t rect_fill_dsc;
    lv_draw_rect_dsc_init(&rect_fill_dsc);
    rect_fill_dsc.bg_color = lv_color_white();

    if (usb_present) {
        rect_fill_dsc.bg_opa = LV_OPA_TRANSP;
        rect_fill_dsc.border_color = lv_color_white();
        rect_fill_dsc.border_width = 1;
    }

    lv_canvas_set_px(canvas, 0, 0, lv_color_white(), LV_OPA_COVER);
    lv_canvas_set_px(canvas, 4, 0, lv_color_white(), LV_OPA_COVER);

    lv_area_t rect_coords;
    bool rect_draw = true;
    
    if (level <= 10 || usb_present) {
        rect_coords = (lv_area_t){1, 2, 3, 6};
    } else if (level <= 30) {
        rect_coords = (lv_area_t){1, 2, 3, 5};
    } else if (level <= 50) {
        rect_coords = (lv_area_t){1, 2, 3, 4};
    } else if (level <= 70) {
        rect_coords = (lv_area_t){1, 2, 3, 3};
    } else if (level <= 90) {
        rect_coords = (lv_area_t){1, 2, 3, 2};
    } else {
        rect_draw = false;
    }

    if (rect_draw) {
        lv_draw_rect(&layer, &rect_fill_dsc, &rect_coords);
    }

    lv_canvas_finish_layer(canvas, &layer);
}

static char battery_indicator(uint8_t row) {
#if IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_DONGLE_BATTERY)
    if (row == 0) {
        return 'C';
    }
#endif
    uint8_t slot = row - SOURCE_OFFSET;
    return slot == 0 ? 'L' : slot == 1 ? 'R' : '1' + slot;
}

static void battery_status_update_cb(struct battery_state state) {
    for (uint8_t row = 0; row < ARRAY_SIZE(battery_objects); row++) {
        const bool central = SOURCE_OFFSET && row == 0;
        const uint8_t level = state.levels[row];
        struct battery_object *obj = &battery_objects[row];
        if (!central && level == 0) {
            /* ZMK clears a peripheral's cached level to zero on disconnect. */
            lv_label_set_text_fmt(obj->label, "%c  --%%", battery_indicator(row));
            lv_obj_add_flag(obj->symbol, LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        lv_label_set_text_fmt(obj->label, "%c %3u%%", battery_indicator(row), (unsigned)level);
        draw_battery(obj->symbol, level, central && state.usb_present);
        lv_obj_clear_flag(obj->symbol, LV_OBJ_FLAG_HIDDEN);
    }
}

static struct battery_state battery_status_get_state(const zmk_event_t *eh) {
    struct battery_state state = {0};
#if IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_DONGLE_BATTERY)
    state.levels[0] = zmk_battery_state_of_charge();
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    state.usb_present = zmk_usb_is_powered();
#endif
#endif
#if DETECT_BATTERY_SIDE_FROM_KEY
    const int left = atomic_get(&left_slot);
    if (left < 0) {
        return state; /* Keep both peripheral rows at --% until a physical key identifies them. */
    }
#endif
    for (uint8_t side = 0; side < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; side++) {
        uint8_t slot = side;
#if DETECT_BATTERY_SIDE_FROM_KEY
        slot = side == 0 ? left : 1 - left;
#endif
        zmk_split_central_get_peripheral_battery_level(slot, &state.levels[side + SOURCE_OFFSET]);
    }
    return state;
}

ZMK_DISPLAY_WIDGET_LISTENER(widget_dongle_battery_status, struct battery_state,
                            battery_status_update_cb, battery_status_get_state)

ZMK_SUBSCRIPTION(widget_dongle_battery_status, zmk_peripheral_battery_state_changed);

#if DETECT_BATTERY_SIDE_FROM_KEY
static int identify_battery_side(const zmk_event_t *eh) {
    const int left = left_slot_for_key(as_zmk_position_state_changed(eh));
    if (left >= 0 && atomic_get(&left_slot) != left) {
        atomic_set(&left_slot, left);
        /* Refresh cached readings on the display queue as soon as a side is known. */
        widget_dongle_battery_status_cb(eh);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(velvet_battery_side, identify_battery_side);
ZMK_SUBSCRIPTION(velvet_battery_side, zmk_position_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_DONGLE_BATTERY)
#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

ZMK_SUBSCRIPTION(widget_dongle_battery_status, zmk_battery_state_changed);
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
ZMK_SUBSCRIPTION(widget_dongle_battery_status, zmk_usb_conn_state_changed);
#endif /* IS_ENABLED(CONFIG_USB_DEVICE_STACK) */
#endif /* !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) */
#endif /* IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_DONGLE_BATTERY) */

int zmk_widget_dongle_battery_status_init(struct zmk_widget_dongle_battery_status *widget, lv_obj_t *parent) {
    widget->obj = lv_obj_create(parent);

    lv_obj_remove_style_all(widget->obj);
    lv_obj_set_size(widget->obj, ICON_X + 5, ARRAY_SIZE(battery_objects) * ROW_HEIGHT);

    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT + SOURCE_OFFSET; i++) {
        lv_obj_t *image_canvas = lv_canvas_create(widget->obj);
        lv_obj_t *battery_label = lv_label_create(widget->obj);

        lv_canvas_set_buffer(image_canvas, battery_image_buffer[i], 5, 8, LV_COLOR_FORMAT_L8);

        lv_obj_set_pos(image_canvas, ICON_X, i * ROW_HEIGHT);
        lv_obj_set_pos(battery_label, 0, i * ROW_HEIGHT);
        lv_obj_set_width(battery_label, LABEL_WIDTH);
        lv_label_set_long_mode(battery_label, LV_LABEL_LONG_MODE_CLIP);

        battery_objects[i] = (struct battery_object){
            .symbol = image_canvas,
            .label = battery_label,
        };
    }

    widget_dongle_battery_status_init();

    return 0;
}

lv_obj_t *zmk_widget_dongle_battery_status_obj(struct zmk_widget_dongle_battery_status *widget) {
    return widget->obj;
}
