#include <drivers/hid.h>
#include <drivers/fb.h>
#include <drivers/keyboard.h>
#include <drivers/keyboard_protocol.h>
#include <drivers/mouse_protocol.h>
#include <drivers/usb/usb.h>
#include <ipc/channel.h>
#include <obj/namespace.h>
#include <obj/object.h>
#include <mm/kheap.h>
#include <proc/event.h>
#include <proc/wait.h>
#include <lib/io.h>
#include <lib/string.h>
#include <arch/types.h>
#include <arch/interrupts.h>

//USB HID modifier byte bits (keyboard report byte 0)
#define HID_MOD_LEFT_CTRL   (1 << 0)
#define HID_MOD_LEFT_SHIFT  (1 << 1)
#define HID_MOD_LEFT_ALT    (1 << 2)
#define HID_MOD_LEFT_GUI    (1 << 3)
#define HID_MOD_RIGHT_CTRL  (1 << 4)
#define HID_MOD_RIGHT_SHIFT (1 << 5)
#define HID_MOD_RIGHT_ALT   (1 << 6)
#define HID_MOD_RIGHT_GUI   (1 << 7)

//USB HID usage code -> ASCII (unshifted, printable range only)
//index = USB HID usage code; value = ASCII character or 0
static const char hid_keycode_to_ascii[256] = {
    //0x00-0x03: reserved / error
    0, 0, 0, 0,
    //0x04-0x1D: a-z
    'a','b','c','d','e','f','g','h','i','j','k','l','m',
    'n','o','p','q','r','s','t','u','v','w','x','y','z',
    //0x1E-0x27: 1-9, 0
    '1','2','3','4','5','6','7','8','9','0',
    //0x28-0x38: enter, esc, backspace, tab, space, symbols
    '\n', 27, '\b', '\t', ' ',
    '-', '=', '[', ']', '\\', 0, ';', '\'', '`', ',', '.', '/',
    //0x39: caps lock
    0,
    //0x3A-0x45: F1-F12
    0,0,0,0,0,0,0,0,0,0,0,0,
    //0x46-0x4F: print screen, scroll lock, pause, insert, home, pgup, del, end, pgdn, right
    0,0,0,0,0,0,0,0,0,0,
    //0x50-0x52: left, down, up (arrows)
    0,0,0,
    //0x53: num lock
    0,
    //0x54-0x63: numpad / * - + enter 1-9 0 .
    '/','*','-','+','\n',
    '1','2','3','4','5','6','7','8','9','0','.',
    //0x64-0xFF: the rest are 0
};

//shifted equivalents for the symbols above
static const char hid_keycode_to_ascii_shift[256] = {
    0, 0, 0, 0,
    'A','B','C','D','E','F','G','H','I','J','K','L','M',
    'N','O','P','Q','R','S','T','U','V','W','X','Y','Z',
    '!','@','#','$','%','^','&','*','(',')',
    '\n', 27, '\b', '\t', ' ',
    '_', '+', '{', '}', '|', 0, ':', '"', '~', '<', '>', '?',
    0,
    0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,
    0,0,0,
    0,
    '/','*','-','+','\n',
    '1','2','3','4','5','6','7','8','9','0','.',
};

//mouse channel endpoint resolved lazily and kept referenced
static object_t *s_mouse_obj = NULL;
static channel_endpoint_t *s_mouse_ep = NULL;

static volatile bool s_usb_kbd_active = false;
static volatile bool s_usb_mouse_active = false;
static bool s_ps2_kbd_masked = false;
static bool s_ps2_mouse_masked = false;

static hid_device_state_t s_legacy_states[3];

//HID report descriptor item types/tags (USB HID 1.11 §6.2.2)
#define HID_ITEM_TYPE_MAIN   0
#define HID_ITEM_TYPE_GLOBAL 1
#define HID_ITEM_TYPE_LOCAL  2

#define HID_MAIN_INPUT          8
#define HID_MAIN_OUTPUT         9
#define HID_MAIN_COLLECTION     10
#define HID_MAIN_FEATURE        11
#define HID_MAIN_END_COLLECTION 12

#define HID_GLOBAL_USAGE_PAGE   0
#define HID_GLOBAL_LOGICAL_MIN  1
#define HID_GLOBAL_LOGICAL_MAX  2
#define HID_GLOBAL_REPORT_SIZE  7
#define HID_GLOBAL_REPORT_ID    8
#define HID_GLOBAL_REPORT_COUNT 9
#define HID_GLOBAL_PUSH         10
#define HID_GLOBAL_POP          11

#define HID_LOCAL_USAGE         0
#define HID_LOCAL_USAGE_MIN     1
#define HID_LOCAL_USAGE_MAX     2

#define HID_COLLECTION_APPLICATION 1

#define HID_USAGE_PAGE_GENERIC_DESKTOP 0x01U
#define HID_USAGE_PAGE_KEYBOARD        0x07U
#define HID_USAGE_PAGE_BUTTON          0x09U

#define HID_USAGE_POINTER  0x01U
#define HID_USAGE_MOUSE    0x02U
#define HID_USAGE_KEYBOARD 0x06U
#define HID_USAGE_KEYPAD   0x07U

#define HID_USAGE_X     0x30U
#define HID_USAGE_Y     0x31U
#define HID_USAGE_WHEEL 0x38U

#define HID_GLOBAL_STACK_DEPTH 8
#define HID_COL_STACK_DEPTH    16
#define HID_MAX_LOCAL_USAGES   32
#define HID_MAX_REPORT_CANDS   32

typedef struct {
    uint16 usage_page;
    int32  logical_min;
    int32  logical_max;
    uint32 report_size;
    uint32 report_count;
    uint8  report_id;
    bool   has_report_id;
} hid_global_state_t;

typedef struct {
    uint32 usages[HID_MAX_LOCAL_USAGES];
    uint32 usage_count;
    uint32 usage_min;
    uint32 usage_max;
    bool   have_usage_min;
    bool   have_usage_max;
} hid_local_state_t;

typedef struct {
    bool                 used;
    uint8                report_id;
    uint32               total_input_bits;
    hid_report_profile_t mouse;
    hid_report_profile_t kbd;
} hid_report_cand_t;

static uint32 hid_read_bits_checked(const uint8 *report, uint32 report_bytes,
                                    uint32 bit_off, uint8 bits) {
    if (!report || bits == 0 || report_bytes == 0) return 0;
    if (bits > 32) bits = 32;
    uint32 total_bits = report_bytes * 8U;
    if (bit_off >= total_bits) return 0;
    uint32 avail = total_bits - bit_off;
    uint8 n = (bits <= avail) ? bits : (uint8)avail;

    if (n == 1) {
        return (report[bit_off >> 3] >> (bit_off & 7U)) & 1U;
    }
    if ((bit_off & 7U) == 0) {
        uint32 b = bit_off >> 3;
        if (n == 8) return report[b];
        if (n == 16) return (uint32)report[b] | ((uint32)report[b + 1] << 8);
        if (n == 24) return (uint32)report[b] | ((uint32)report[b + 1] << 8) |
                            ((uint32)report[b + 2] << 16);
        if (n == 32) return (uint32)report[b] | ((uint32)report[b + 1] << 8) |
                            ((uint32)report[b + 2] << 16) | ((uint32)report[b + 3] << 24);
    }

    uint32 value = 0;
    for (uint8 i = 0; i < n; i++) {
        uint32 bit = bit_off + i;
        if (report[bit >> 3] & (1U << (bit & 7))) {
            value |= (1U << i);
        }
    }
    return value;
}

static int32 hid_read_signed_bits_checked(const uint8 *report, uint32 report_bytes,
                                          uint32 bit_off, uint8 bits) {
    if (!report || bits == 0 || report_bytes == 0) return 0;
    if (bits > 32) bits = 32;
    uint32 total_bits = report_bytes * 8U;
    if (bit_off > total_bits || (uint32)bits > total_bits - bit_off) return 0;
    uint32 value = hid_read_bits_checked(report, report_bytes, bit_off, bits);
    if (bits < 32 && (value & (1U << (bits - 1U)))) {
        value |= ~((1U << bits) - 1U);
    }
    return (int32)value;
}

static uint32 hid_item_uval(const uint8 *data, uint8 bytes) {
    switch (bytes) {
    case 0: return 0;
    case 1: return data[0];
    case 2: return (uint32)data[0] | ((uint32)data[1] << 8);
    case 4: return (uint32)data[0] | ((uint32)data[1] << 8) |
                   ((uint32)data[2] << 16) | ((uint32)data[3] << 24);
    default: return 0;
    }
}

static int32 hid_item_sval(const uint8 *data, uint8 bytes) {
    switch (bytes) {
    case 0: return 0;
    case 1: return (int32)(int8)data[0];
    case 2: return (int32)(int16)((uint16)data[0] | ((uint16)data[1] << 8));
    case 4: return (int32)hid_item_uval(data, 4);
    default: return 0;
    }
}

static void hid_local_reset(hid_local_state_t *loc) {
    loc->usage_count = 0;
    loc->usage_min = 0;
    loc->usage_max = 0;
    loc->have_usage_min = false;
    loc->have_usage_max = false;
}

static uint32 hid_local_usage_for_idx(const hid_local_state_t *loc, uint32 idx) {
    if (loc->usage_count > 0) {
        return (idx < loc->usage_count)
            ? loc->usages[idx]
            : loc->usages[loc->usage_count - 1U];
    }
    if (loc->have_usage_min && loc->have_usage_max && loc->usage_min <= loc->usage_max) {
        uint32 span = loc->usage_max - loc->usage_min;
        return (idx <= span) ? (loc->usage_min + idx) : loc->usage_max;
    }
    return 0;
}

static uint32 hid_encode_usage(uint16 usage_page, uint32 raw_val, uint8 bytes) {
    if (bytes == 4) return raw_val;
    return ((uint32)usage_page << 16) | (raw_val & 0xFFFFU);
}

static hid_report_cand_t *hid_get_cand(hid_report_cand_t *cands, uint8 report_id) {
    for (uint32 i = 0; i < HID_MAX_REPORT_CANDS; i++) {
        if (cands[i].used && cands[i].report_id == report_id) {
            return &cands[i];
        }
        if (!cands[i].used) {
            cands[i].used = true;
            cands[i].report_id = report_id;
            return &cands[i];
        }
    }
    return NULL;
}

static uint32 hid_bits_end(uint16 off, uint8 bits) {
    return (uint32)off + (uint32)bits;
}

static void hid_finalize_mouse_profile(const hid_report_cand_t *cand,
                                       hid_report_profile_t *out) {
    *out = cand->mouse;
    uint32 payload_bytes = (cand->total_input_bits + 7U) / 8U;
    out->has_report_id = (cand->report_id != 0);
    out->report_id = cand->report_id;
    out->report_len = (uint16)(payload_bytes + (out->has_report_id ? 1U : 0U));
    out->mouse_layout_valid = (out->mouse_buttons_valid &&
                               out->mouse_x_valid && out->mouse_y_valid);
    out->valid = out->mouse_layout_valid;
}

static void hid_finalize_kbd_profile(const hid_report_cand_t *cand,
                                     hid_report_profile_t *out) {
    *out = cand->kbd;
    uint32 payload_bytes = (cand->total_input_bits + 7U) / 8U;
    out->has_report_id = (cand->report_id != 0);
    out->report_id = cand->report_id;
    out->report_len = (uint16)(payload_bytes + (out->has_report_id ? 1U : 0U));
    out->kbd_layout_valid = (out->kbd_mods_valid || out->kbd_keys_valid);
    out->valid = out->kbd_layout_valid;
}

static void hid_parse_input_item(hid_report_cand_t *cand,
                                 uint8 cur_proto,
                                 const hid_global_state_t *g,
                                 const hid_local_state_t *loc,
                                 uint32 flags,
                                 uint32 field_bit_off) {
    if (!cand) return;

    //Constant items (padding) advance bit offsets without describing active fields
    if (flags & 0x01U) return;

    bool is_var = (flags & 0x02U) != 0;
    bool is_abs = (flags & 0x04U) == 0;

    if (cur_proto == HID_PROTO_KEYBOARD) {
        hid_report_profile_t *kp = &cand->kbd;
        if (is_var && g->report_size == 1 && g->report_count > 0 && !kp->kbd_mods_valid) {
            uint32 first_u = hid_local_usage_for_idx(loc, 0);
            uint32 last_u  = hid_local_usage_for_idx(loc, g->report_count - 1U);
            uint16 first_page = (uint16)(first_u >> 16);
            uint32 first_id   = first_u & 0xFFFFU;
            uint16 last_page  = (uint16)(last_u >> 16);
            uint32 last_id    = last_u & 0xFFFFU;
            if (first_page == HID_USAGE_PAGE_KEYBOARD &&
                last_page  == HID_USAGE_PAGE_KEYBOARD &&
                first_id >= 0xE0U && last_id <= 0xE7U) {
                kp->kbd_mods_valid = true;
                kp->kbd_mods_off   = (uint16)field_bit_off;
                kp->kbd_mods_bits  = (g->report_count <= 8U) ? (uint8)g->report_count : 8;
            }
        } else if (!is_var && g->report_size == 8 && g->report_count > 0 && !kp->kbd_keys_valid) {
            uint32 first_u = hid_local_usage_for_idx(loc, 0);
            uint16 first_page = (uint16)(first_u >> 16);
            uint32 first_id   = first_u & 0xFFFFU;
            if (first_page == HID_USAGE_PAGE_KEYBOARD || g->usage_page == HID_USAGE_PAGE_KEYBOARD) {
                if (first_id <= 0xE7U) {
                    kp->kbd_keys_valid = true;
                    kp->kbd_keys_off   = (uint16)field_bit_off;
                    kp->kbd_keys_count = (g->report_count <= 16U) ? (uint8)g->report_count : 16;
                }
            }
        }
        return;
    }

    if (cur_proto == HID_PROTO_MOUSE) {
        hid_report_profile_t *mp = &cand->mouse;
        if (is_var && g->report_size == 1 && g->report_count > 0 && !mp->mouse_buttons_valid) {
            uint32 first_u = hid_local_usage_for_idx(loc, 0);
            uint16 first_page = (uint16)(first_u >> 16);
            if (first_page == HID_USAGE_PAGE_BUTTON || g->usage_page == HID_USAGE_PAGE_BUTTON) {
                mp->mouse_buttons_valid = true;
                mp->mouse_buttons_off   = (uint16)field_bit_off;
                mp->mouse_buttons_bits  = (g->report_count <= 8U) ? (uint8)g->report_count : 8;
            }
        }

        if (is_var && g->report_size > 0 && g->report_count > 0) {
            uint32 max_scan = (g->report_count <= 64U) ? g->report_count : 64U;
            for (uint32 i = 0; i < max_scan; i++) {
                uint32 u = hid_local_usage_for_idx(loc, i);
                uint16 page = (uint16)(u >> 16);
                uint32 id   = u & 0xFFFFU;
                uint32 bit  = field_bit_off + i * g->report_size;
                if (page != HID_USAGE_PAGE_GENERIC_DESKTOP) continue;
                uint8 bits_u8 = (g->report_size <= 32U) ? (uint8)g->report_size : 32;
                if (id == HID_USAGE_X && !mp->mouse_x_valid) {
                    mp->mouse_x_valid  = true;
                    mp->mouse_x_off    = (uint16)bit;
                    mp->mouse_x_bits   = bits_u8;
                    mp->mouse_x_is_abs = is_abs;
                    mp->mouse_x_min    = g->logical_min;
                    mp->mouse_x_max    = g->logical_max;
                } else if (id == HID_USAGE_Y && !mp->mouse_y_valid) {
                    mp->mouse_y_valid  = true;
                    mp->mouse_y_off    = (uint16)bit;
                    mp->mouse_y_bits   = bits_u8;
                    mp->mouse_y_is_abs = is_abs;
                    mp->mouse_y_min    = g->logical_min;
                    mp->mouse_y_max    = g->logical_max;
                } else if (id == HID_USAGE_WHEEL && !mp->mouse_wheel_valid) {
                    mp->mouse_wheel_valid = true;
                    mp->mouse_wheel_off   = (uint16)bit;
                    mp->mouse_wheel_bits  = bits_u8;
                }
            }
        }
    }
}

void hid_state_init(hid_device_state_t *state, uint8 boot_proto) {
    if (!state) return;
    memset(state, 0, sizeof(*state));
    state->initialized = true;
    state->boot_proto  = boot_proto;
    state->use_boot_protocol = (boot_proto == HID_PROTO_KEYBOARD ||
                                boot_proto == HID_PROTO_MOUSE);
}

bool hid_state_parse_descriptor(hid_device_state_t *state, const void *desc, uint32 len) {
    if (!state || !desc || len == 0) return false;
    if (!state->initialized) {
        hid_state_init(state, 0);
    }

    const uint8 *p   = (const uint8 *)desc;
    const uint8 *end = p + len;

    hid_global_state_t g;
    memset(&g, 0, sizeof(g));
    hid_global_state_t gstack[HID_GLOBAL_STACK_DEPTH];
    uint8 gsp = 0;

    hid_local_state_t loc;
    hid_local_reset(&loc);

    uint8 col_proto_stack[HID_COL_STACK_DEPTH];
    memset(col_proto_stack, 0, sizeof(col_proto_stack));
    uint32 col_depth = 0;
    uint8  cur_proto = 0;

    hid_report_cand_t cands[HID_MAX_REPORT_CANDS];
    memset(cands, 0, sizeof(cands));

    while (p < end) {
        uint8 prefix = *p++;
        if (prefix == 0xFEU) {
            if ((uint32)(end - p) < 2U) break;
            uint32 data_len = p[0];
            if ((uint32)(end - p) < 2U + data_len) break;
            p += 2U + data_len;
            continue;
        }

        uint8 size_code  = prefix & 0x03U;
        uint8 data_bytes = (size_code == 3U) ? 4U : size_code;
        uint8 type       = (prefix >> 2) & 0x03U;
        uint8 tag        = (prefix >> 4) & 0x0FU;

        if ((uint32)(end - p) < data_bytes) break;

        uint32 uval = hid_item_uval(p, data_bytes);
        int32  sval = hid_item_sval(p, data_bytes);
        p += data_bytes;

        switch (type) {
        case HID_ITEM_TYPE_GLOBAL:
            switch (tag) {
            case HID_GLOBAL_USAGE_PAGE:
                g.usage_page = (uint16)(uval & 0xFFFFU);
                break;
            case HID_GLOBAL_LOGICAL_MIN:
                g.logical_min = sval;
                break;
            case HID_GLOBAL_LOGICAL_MAX:
                g.logical_max = sval;
                break;
            case HID_GLOBAL_REPORT_SIZE:
                g.report_size = uval;
                break;
            case HID_GLOBAL_REPORT_ID:
                if (uval != 0U) {
                    g.report_id = (uint8)uval;
                    g.has_report_id = true;
                }
                break;
            case HID_GLOBAL_REPORT_COUNT:
                g.report_count = uval;
                break;
            case HID_GLOBAL_PUSH:
                if (gsp < HID_GLOBAL_STACK_DEPTH) {
                    gstack[gsp++] = g;
                }
                break;
            case HID_GLOBAL_POP:
                if (gsp > 0) {
                    g = gstack[--gsp];
                }
                break;
            default:
                break;
            }
            break;

        case HID_ITEM_TYPE_LOCAL:
            switch (tag) {
            case HID_LOCAL_USAGE:
                if (loc.usage_count < HID_MAX_LOCAL_USAGES) {
                    loc.usages[loc.usage_count++] =
                        hid_encode_usage(g.usage_page, uval, data_bytes);
                }
                break;
            case HID_LOCAL_USAGE_MIN:
                loc.usage_min = hid_encode_usage(g.usage_page, uval, data_bytes);
                loc.have_usage_min = true;
                break;
            case HID_LOCAL_USAGE_MAX:
                loc.usage_max = hid_encode_usage(g.usage_page, uval, data_bytes);
                loc.have_usage_max = true;
                break;
            default:
                break;
            }
            break;

        case HID_ITEM_TYPE_MAIN:
            switch (tag) {
            case HID_MAIN_COLLECTION:
                if (col_depth < HID_COL_STACK_DEPTH) {
                    col_proto_stack[col_depth] = cur_proto;
                }
                col_depth++;
                if (uval == HID_COLLECTION_APPLICATION) {
                    uint32 col_u = (loc.usage_count > 0)
                        ? loc.usages[0]
                        : (loc.have_usage_min ? loc.usage_min : 0);
                    uint16 page = (uint16)(col_u >> 16);
                    uint32 id   = col_u & 0xFFFFU;
                    if (page == HID_USAGE_PAGE_GENERIC_DESKTOP) {
                        if (id == HID_USAGE_MOUSE || id == HID_USAGE_POINTER) {
                            cur_proto = HID_PROTO_MOUSE;
                        } else if (id == HID_USAGE_KEYBOARD || id == HID_USAGE_KEYPAD) {
                            cur_proto = HID_PROTO_KEYBOARD;
                        } else {
                            cur_proto = 0;
                        }
                    } else {
                        cur_proto = 0;
                    }
                }
                hid_local_reset(&loc);
                break;

            case HID_MAIN_END_COLLECTION:
                if (col_depth > 0) {
                    col_depth--;
                    if (col_depth < HID_COL_STACK_DEPTH) {
                        cur_proto = col_proto_stack[col_depth];
                    } else {
                        cur_proto = 0;
                    }
                }
                hid_local_reset(&loc);
                break;

            case HID_MAIN_INPUT: {
                uint8 rid = g.has_report_id ? g.report_id : 0;
                hid_report_cand_t *cand = hid_get_cand(cands, rid);
                if (cand && g.report_size > 0 && g.report_count > 0) {
                    uint32 field_bits = g.report_size * g.report_count;
                    uint32 field_off  = cand->total_input_bits;
                    hid_parse_input_item(cand, cur_proto, &g, &loc, uval, field_off);
                    cand->total_input_bits += field_bits;
                }
                hid_local_reset(&loc);
                break;
            }

            case HID_MAIN_OUTPUT:
            case HID_MAIN_FEATURE:
                hid_local_reset(&loc);
                break;

            default:
                hid_local_reset(&loc);
                break;
            }
            break;

        default:
            break;
        }
    }

    //pick the best mouse and keyboard report profiles across discovered Report IDs
    state->has_mouse = false;
    state->has_kbd   = false;
    memset(&state->mouse_profile, 0, sizeof(state->mouse_profile));
    memset(&state->kbd_profile, 0, sizeof(state->kbd_profile));

    int best_mouse_idx = -1;
    int best_kbd_idx   = -1;
    int best_kbd_score = 0;

    for (uint32 i = 0; i < HID_MAX_REPORT_CANDS; i++) {
        if (!cands[i].used) break;

        if (best_mouse_idx < 0 &&
            cands[i].mouse.mouse_buttons_valid &&
            cands[i].mouse.mouse_x_valid &&
            cands[i].mouse.mouse_y_valid) {
            best_mouse_idx = (int)i;
        }

        int kscore = (cands[i].kbd.kbd_mods_valid ? 1 : 0) +
                     (cands[i].kbd.kbd_keys_valid ? 2 : 0);
        if (kscore > best_kbd_score && cands[i].kbd.kbd_keys_valid) {
            best_kbd_score = kscore;
            best_kbd_idx   = (int)i;
        }
    }

    if (best_mouse_idx >= 0) {
        hid_finalize_mouse_profile(&cands[best_mouse_idx], &state->mouse_profile);
        state->has_mouse = state->mouse_profile.valid;
    }
    if (best_kbd_idx >= 0) {
        hid_finalize_kbd_profile(&cands[best_kbd_idx], &state->kbd_profile);
        state->has_kbd = state->kbd_profile.valid;
    }

    if (state->has_mouse || state->has_kbd) {
        state->use_boot_protocol = false;
        return true;
    }

    //descriptor lacked a decodable Report-Protocol layout: retain Boot Protocol if supported
    state->use_boot_protocol = (state->boot_proto == HID_PROTO_KEYBOARD ||
                                state->boot_proto == HID_PROTO_MOUSE);
    return false;
}

static channel_endpoint_t *get_mouse_ep(void) {
    if (s_mouse_ep) return s_mouse_ep;
    object_t *obj = ns_lookup("$devices/mouse/channel");
    if (!obj) return NULL;
    channel_endpoint_t *client_ep = (channel_endpoint_t *)obj->data;
    if (!client_ep || !client_ep->channel) {
        object_deref(obj);
        return NULL;
    }
    s_mouse_obj = obj;
    s_mouse_ep  = &client_ep->channel->endpoints[1 - client_ep->endpoint_id];
    channel_enable_fast_ring(s_mouse_ep);
    return s_mouse_ep;
}

static void hid_mark_kbd_active(void) {
    if (!s_usb_kbd_active) {
        s_usb_kbd_active = true;
        if (!s_ps2_kbd_masked) {
            interrupt_mask(1);
            s_ps2_kbd_masked = true;
        }
    }
}

static void hid_mark_mouse_active(void) {
    if (!s_usb_mouse_active) {
        s_usb_mouse_active = true;
        if (!s_ps2_mouse_masked) {
            interrupt_mask(12);
            s_ps2_mouse_masked = true;
        }
    }
}

static uint8 hid_mods_to_kbd_mods(uint8 hid_mod) {
    uint8 mods = 0;
    if (hid_mod & (HID_MOD_LEFT_SHIFT | HID_MOD_RIGHT_SHIFT)) mods |= KBD_MOD_SHIFT;
    if (hid_mod & (HID_MOD_LEFT_CTRL  | HID_MOD_RIGHT_CTRL))  mods |= KBD_MOD_CTRL;
    if (hid_mod & (HID_MOD_LEFT_ALT   | HID_MOD_RIGHT_ALT))   mods |= KBD_MOD_ALT;
    return mods;
}

static uint8 hid_ext_ps2_scancode(uint8 usage) {
    switch (usage) {
    case 0x49: return 0x52; //Insert
    case 0x4A: return 0x47; //Home
    case 0x4B: return 0x49; //PageUp
    case 0x4C: return 0x53; //Delete
    case 0x4D: return 0x4F; //End
    case 0x4E: return 0x51; //PageDown
    case 0x4F: return 0x4D; //Right
    case 0x50: return 0x4B; //Left
    case 0x51: return 0x50; //Down
    case 0x52: return 0x48; //Up
    default:   return 0;
    }
}

static void hid_push_key(uint8 keycode, uint8 mods, uint8 pressed) {
    bool shift = (mods & KBD_MOD_SHIFT) != 0;
    char ascii = pressed
        ? (shift ? hid_keycode_to_ascii_shift[keycode]
                 : hid_keycode_to_ascii[keycode])
        : 0;

    if (pressed && (mods & KBD_MOD_CTRL) && (ascii == 'c' || ascii == 'C')) {
        keyboard_queue_interrupt(proc_get_console_foreground_pid());
    }

    uint32 codepoint = 0;
    if (ascii != 0) {
        codepoint = (uint32)(unsigned char)ascii;
    } else {
        uint8 ext_sc = hid_ext_ps2_scancode(keycode);
        if (ext_sc != 0) {
            codepoint = 0xE000U | (uint32)ext_sc;
        }
    }

    keyboard_push_event(keycode, mods, pressed, codepoint);
}

static bool hid_profile_extract(const hid_report_profile_t *prof,
                                const uint8 *report, uint32 len,
                                const uint8 **payload_out, uint32 *plen_out) {
    if (!prof || !prof->valid || !report || len == 0) return false;
    if (prof->has_report_id) {
        if (report[0] != prof->report_id) return false;
        if (len <= 1U) return false;
        *payload_out = report + 1;
        *plen_out    = len - 1U;
    } else {
        *payload_out = report;
        *plen_out    = len;
    }
    return true;
}

static void hid_handle_kbd_payload(hid_device_state_t *state,
                                   const hid_report_profile_t *prof,
                                   const uint8 *payload, uint32 plen) {
    if (!payload || plen == 0) return;

    uint8 new_mod = 0;
    uint8 old_mod = 0;
    uint8 mods = 0;
    uint8 new_keys[16] = {0};
    uint8 old_keys[16] = {0};
    uint8 key_count = 0;

    if (prof && prof->valid && prof->kbd_layout_valid) {
        if (prof->kbd_keys_valid) {
            uint32 req_bits = hid_bits_end(prof->kbd_keys_off, (uint8)(prof->kbd_keys_count * 8U));
            if (plen * 8U < req_bits) return;
        }
        if (prof->kbd_mods_valid) {
            uint8 mbits = (prof->kbd_mods_bits > 8) ? 8 : prof->kbd_mods_bits;
            new_mod = (uint8)hid_read_bits_checked(payload, plen, prof->kbd_mods_off, mbits);
            if (state->prev_kbd_len > 0) {
                old_mod = (uint8)hid_read_bits_checked(state->prev_kbd_report, state->prev_kbd_len,
                                                       prof->kbd_mods_off, mbits);
            }
        }
        mods = hid_mods_to_kbd_mods(new_mod);

        if (prof->kbd_keys_valid) {
            key_count = (prof->kbd_keys_count > 16) ? 16 : prof->kbd_keys_count;
            for (uint8 i = 0; i < key_count; i++) {
                new_keys[i] = (uint8)hid_read_bits_checked(payload, plen,
                                                           prof->kbd_keys_off + (uint32)i * 8U, 8);
                if (state->prev_kbd_len > 0) {
                    old_keys[i] = (uint8)hid_read_bits_checked(state->prev_kbd_report, state->prev_kbd_len,
                                                               prof->kbd_keys_off + (uint32)i * 8U, 8);
                }
            }
        }
    } else {
        if (plen < 8U) return;
        new_mod = payload[0];
        if (state->prev_kbd_len >= 8U) {
            old_mod = state->prev_kbd_report[0];
        }
        mods = hid_mods_to_kbd_mods(new_mod);
        key_count = 6;
        for (uint8 i = 0; i < key_count; i++) {
            new_keys[i] = payload[2 + i];
            if (state->prev_kbd_len >= 8U) {
                old_keys[i] = state->prev_kbd_report[2 + i];
            }
        }
    }

    //ignore phantom rollover error reports
    if (key_count > 0 && new_keys[0] >= 0x01U && new_keys[0] <= 0x03U) {
        return;
    }

    hid_mark_kbd_active();

    uint8 old_mods = hid_mods_to_kbd_mods(old_mod);
    uint8 cur_mods = old_mods;
    for (uint8 i = 0; i < key_count; i++) {
        uint8 old_key = old_keys[i];
        if (old_key < 0x04U) continue;
        bool still_held = false;
        for (uint8 j = 0; j < key_count; j++) {
            if (new_keys[j] == old_key) {
                still_held = true;
                break;
            }
        }
        if (!still_held) {
            hid_push_key(old_key, old_mods, 0);
            cur_mods = old_mods;
        }
    }

    for (uint8 i = 0; i < key_count; i++) {
        uint8 new_key = new_keys[i];
        if (new_key < 0x04U) continue;
        bool was_held = false;
        for (uint8 j = 0; j < key_count; j++) {
            if (old_keys[j] == new_key) {
                was_held = true;
                break;
            }
        }
        if (!was_held) {
            hid_push_key(new_key, mods, 1);
            cur_mods = mods;
        }
    }

    //emit modifier-only transitions (e.g. Ctrl pressed to shoot while holding arrows)
    if (cur_mods != mods) {
        uint8 pressed_mod = ((mods & ~cur_mods) != 0) ? 1 : 0;
        keyboard_push_event(0, mods, pressed_mod, 0);
    }

    memset(state->prev_kbd_report, 0, sizeof(state->prev_kbd_report));
    uint32 copy = (plen < sizeof(state->prev_kbd_report)) ? plen : sizeof(state->prev_kbd_report);
    memcpy(state->prev_kbd_report, payload, copy);
    state->prev_kbd_len = (uint8)copy;
}

static int16 hid_clamp_i16(int32 val) {
    if (val > 32767) return 32767;
    if (val < -32768) return -32768;
    return (int16)val;
}

static void hid_handle_mouse_payload(hid_device_state_t *state,
                                     const hid_report_profile_t *prof,
                                     const uint8 *payload, uint32 plen) {
    if (!payload || plen == 0) return;

    uint8 btn_raw = 0;
    int32 raw_dx  = 0;
    int32 raw_dy  = 0;

    if (prof && prof->valid && prof->mouse_layout_valid &&
        prof->mouse_buttons_valid && prof->mouse_x_valid && prof->mouse_y_valid) {
        uint32 req_bits = hid_bits_end(prof->mouse_buttons_off, prof->mouse_buttons_bits);
        uint32 x_end    = hid_bits_end(prof->mouse_x_off, prof->mouse_x_bits);
        uint32 y_end    = hid_bits_end(prof->mouse_y_off, prof->mouse_y_bits);
        if (x_end > req_bits) req_bits = x_end;
        if (y_end > req_bits) req_bits = y_end;
        if (plen * 8U < req_bits) return;

        uint8 btn_bits = (prof->mouse_buttons_bits > 8U) ? 8U : prof->mouse_buttons_bits;
        btn_raw = (uint8)hid_read_bits_checked(payload, plen, prof->mouse_buttons_off, btn_bits);

        if (prof->mouse_x_is_abs || prof->mouse_y_is_abs) {
            int32 cur_x = (prof->mouse_x_min >= 0)
                ? (int32)hid_read_bits_checked(payload, plen, prof->mouse_x_off, prof->mouse_x_bits)
                : hid_read_signed_bits_checked(payload, plen, prof->mouse_x_off, prof->mouse_x_bits);
            int32 cur_y = (prof->mouse_y_min >= 0)
                ? (int32)hid_read_bits_checked(payload, plen, prof->mouse_y_off, prof->mouse_y_bits)
                : hid_read_signed_bits_checked(payload, plen, prof->mouse_y_off, prof->mouse_y_bits);

            uint32 sw = (fb_available() && fb_width() > 0)  ? fb_width()  : 1024U;
            uint32 sh = (fb_available() && fb_height() > 0) ? fb_height() : 768U;

            int64 x_span = (int64)prof->mouse_x_max - (int64)prof->mouse_x_min;
            int64 y_span = (int64)prof->mouse_y_max - (int64)prof->mouse_y_min;
            int32 px = (prof->mouse_x_is_abs && x_span > 0)
                ? (int32)(((int64)(cur_x - prof->mouse_x_min) * (int64)sw) / x_span)
                : cur_x;
            int32 py = (prof->mouse_y_is_abs && y_span > 0)
                ? (int32)(((int64)(cur_y - prof->mouse_y_min) * (int64)sh) / y_span)
                : cur_y;

            if (!state->abs_prev_valid) {
                state->abs_prev_x     = px;
                state->abs_prev_y     = py;
                state->abs_prev_valid = true;
                raw_dx = 0;
                raw_dy = 0;
            } else {
                raw_dx = prof->mouse_x_is_abs ? (px - state->abs_prev_x) : cur_x;
                raw_dy = prof->mouse_y_is_abs ? (py - state->abs_prev_y) : cur_y;
                state->abs_prev_x = px;
                state->abs_prev_y = py;
            }
        } else {
            raw_dx = hid_read_signed_bits_checked(payload, plen, prof->mouse_x_off, prof->mouse_x_bits);
            raw_dy = hid_read_signed_bits_checked(payload, plen, prof->mouse_y_off, prof->mouse_y_bits);
        }
    } else {
        if (plen < 3U) return;
        btn_raw = payload[0];
        raw_dx  = (int32)(int8)payload[1];
        raw_dy  = (int32)(int8)payload[2];
    }

    hid_mark_mouse_active();

    uint8 buttons   = btn_raw & 0x07U;
    uint8 prev_btns = state->has_prev_mouse ? state->prev_mouse_buttons : 0U;
    state->prev_mouse_buttons = buttons;
    state->has_prev_mouse     = true;
    if (raw_dx == 0 && raw_dy == 0 && buttons == prev_btns) {
        return;
    }

    channel_endpoint_t *ep = get_mouse_ep();
    if (!ep) return;

    mouse_event_t ev;
    ev.buttons = buttons;
    ev.dx      = hid_clamp_i16(raw_dx);
    ev.dy      = hid_clamp_i16(raw_dy);
    ev._pad[0] = ev._pad[1] = ev._pad[2] = 0;

    channel_push_fast(ep->channel, 1 - ep->endpoint_id, &ev, sizeof(ev));
}

void hid_state_report_received(hid_device_state_t *state, const void *report, uint32 len) {
    if (!state || !report || len == 0) return;

    const uint8 *r = (const uint8 *)report;

    if (state->use_boot_protocol) {
        if (state->boot_proto == HID_PROTO_KEYBOARD) {
            hid_handle_kbd_payload(state, NULL, r, len);
        } else if (state->boot_proto == HID_PROTO_MOUSE) {
            hid_handle_mouse_payload(state, NULL, r, len);
        }
        return;
    }

    const uint8 *payload = NULL;
    uint32 plen = 0;

    if (state->has_kbd &&
        hid_profile_extract(&state->kbd_profile, r, len, &payload, &plen)) {
        hid_handle_kbd_payload(state, &state->kbd_profile, payload, plen);
    }

    if (state->has_mouse &&
        hid_profile_extract(&state->mouse_profile, r, len, &payload, &plen)) {
        hid_handle_mouse_payload(state, &state->mouse_profile, payload, plen);
    }
}

bool hid_parse_report_descriptor(const void *desc, uint32 len,
                                 uint8 *proto_out,
                                 uint8 *report_id_out,
                                 uint16 *report_len_out) {
    if (proto_out)      *proto_out = 0;
    if (report_id_out)  *report_id_out = 0;
    if (report_len_out) *report_len_out = 0;

    hid_device_state_t tmp;
    hid_state_init(&tmp, 0);
    if (!hid_state_parse_descriptor(&tmp, desc, len)) return false;

    if (tmp.has_mouse) {
        s_legacy_states[HID_PROTO_MOUSE] = tmp;
        if (proto_out)      *proto_out = HID_PROTO_MOUSE;
        if (report_id_out)  *report_id_out = tmp.mouse_profile.has_report_id ? tmp.mouse_profile.report_id : 0;
        if (report_len_out) *report_len_out = tmp.mouse_profile.report_len;
    }
    if (tmp.has_kbd) {
        s_legacy_states[HID_PROTO_KEYBOARD] = tmp;
        if (!tmp.has_mouse) {
            if (proto_out)      *proto_out = HID_PROTO_KEYBOARD;
            if (report_id_out)  *report_id_out = tmp.kbd_profile.has_report_id ? tmp.kbd_profile.report_id : 0;
            if (report_len_out) *report_len_out = tmp.kbd_profile.report_len;
        }
    }
    return tmp.has_mouse || tmp.has_kbd;
}

void hid_report_received(uint8 proto, const void *report, uint32 len) {
    if (!report || len == 0) return;
    if (proto != HID_PROTO_KEYBOARD && proto != HID_PROTO_MOUSE) return;

    hid_device_state_t *st = &s_legacy_states[proto];
    if (!st->initialized) {
        hid_state_init(st, proto);
    }
    hid_state_report_received(st, report, len);
}

bool hid_usb_keyboard_active(void) {
    return s_usb_kbd_active;
}

bool hid_usb_mouse_active(void) {
    return s_usb_mouse_active;
}

void hid_usb_keyboard_detached(void) {
    s_usb_kbd_active = false;
    memset(&s_legacy_states[HID_PROTO_KEYBOARD], 0, sizeof(hid_device_state_t));

    if (s_ps2_kbd_masked) {
        interrupt_unmask(1);
        s_ps2_kbd_masked = false;
    }
}

void hid_usb_mouse_detached(void) {
    s_usb_mouse_active = false;
    memset(&s_legacy_states[HID_PROTO_MOUSE], 0, sizeof(hid_device_state_t));

    if (s_ps2_mouse_masked) {
        interrupt_unmask(12);
        s_ps2_mouse_masked = false;
    }
}
