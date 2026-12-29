#ifndef DRIVERS_HID_H
#define DRIVERS_HID_H

#include <arch/types.h>

//HID protocol values (matches USB_HID_PROTO_*)
#define HID_PROTO_KEYBOARD  1
#define HID_PROTO_MOUSE     2

//parsed report layout for a single keyboard or mouse report stream
typedef struct {
    bool   valid;
    bool   has_report_id;
    uint8  report_id;
    uint16 report_len;      //expected payload length (including report ID byte if any)

    //keyboard fields
    bool   kbd_layout_valid;
    bool   kbd_mods_valid;
    uint16 kbd_mods_off;
    uint8  kbd_mods_bits;
    bool   kbd_keys_valid;
    uint16 kbd_keys_off;
    uint8  kbd_keys_count;

    //mouse fields
    bool   mouse_layout_valid;
    bool   mouse_buttons_valid;
    uint16 mouse_buttons_off;
    uint8  mouse_buttons_bits;
    bool   mouse_x_valid;
    uint16 mouse_x_off;
    uint8  mouse_x_bits;
    bool   mouse_x_is_abs;
    int32  mouse_x_min;
    int32  mouse_x_max;
    bool   mouse_y_valid;
    uint16 mouse_y_off;
    uint8  mouse_y_bits;
    bool   mouse_y_is_abs;
    int32  mouse_y_min;
    int32  mouse_y_max;
    bool   mouse_wheel_valid;
    uint16 mouse_wheel_off;
    uint8  mouse_wheel_bits;
} hid_report_profile_t;

//per-endpoint HID state (supports devices carrying keyboard, mouse, or both)
typedef struct {
    bool                 initialized;
    bool                 use_boot_protocol;
    uint8                boot_proto;        //HID_PROTO_KEYBOARD / HID_PROTO_MOUSE / 0
    bool                 has_kbd;
    bool                 has_mouse;
    hid_report_profile_t kbd_profile;
    hid_report_profile_t mouse_profile;
    uint8                prev_kbd_report[64];
    uint8                prev_kbd_len;
    uint8                prev_mouse_buttons;
    bool                 has_prev_mouse;
    bool                 abs_prev_valid;
    int32                abs_prev_x;
    int32                abs_prev_y;
} hid_device_state_t;

//per-device API used by xHCI
void hid_state_init(hid_device_state_t *state, uint8 boot_proto);
bool hid_state_parse_descriptor(hid_device_state_t *state, const void *desc, uint32 len);
void hid_state_report_received(hid_device_state_t *state, const void *report, uint32 len);

//legacy single-profile API (kept for compatibility)
void hid_report_received(uint8 proto, const void *report, uint32 len);
bool hid_parse_report_descriptor(const void *desc, uint32 len,
                                 uint8 *proto_out,
                                 uint8 *report_id_out,
                                 uint16 *report_len_out);

//true once USB HID traffic has been observed for the given class
//used to suppress legacy PS/2 paths when USB HID is active
bool hid_usb_keyboard_active(void);
bool hid_usb_mouse_active(void);
void hid_usb_keyboard_detached(void);
void hid_usb_mouse_detached(void);

#endif
