// Shared by the macOS and Windows backends. Linux uses the kernel's own
// devices. The other systems present a virtual keyboard and mouse which speak
// the same 24-byte evdev records, so the Blood code and protocol do not change.
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { EV_SYN, EV_KEY, EV_REL, EV_ABS, EV_MSC };
enum { REL_X = 0, REL_Y = 1, REL_HWHEEL = 6, REL_WHEEL = 8, REL_WHEEL_HI = 11, REL_HWHEEL_HI = 12 };
enum { MT_SLOT = 47, MT_X = 53, MT_Y = 54, MT_ID = 57 };
enum { KEY_CAPS = 58, KEY_NUMLOCK = 69, KEY_SYSRQ = 99, KEY_PAUSE = 119, KEY_FN = 464,
       BTN_L = 272, BTN_R, BTN_M, BTN_SIDE_, BTN_EXTRA_, BTN_FORWARD_, BTN_BACK_ };
enum { KEY_BYTES = 96, NO_KEY = 0xff };

struct event { uint64_t time[2]; uint16_t type, code; int32_t value; };
_Static_assert(sizeof(struct event) == 24, "evdev record layout");

// evdev code, macOS virtual key, PC set 1 scan code (0xE0xx when extended).
// The first match wins when translating back to evdev.
static const struct { uint16_t code; uint8_t mac; uint16_t win; } keymap[] = {
    {1,53,0x01},{2,18,0x02},{3,19,0x03},{4,20,0x04},{5,21,0x05},{6,23,0x06},{7,22,0x07},
    {8,26,0x08},{9,28,0x09},{10,25,0x0a},{11,29,0x0b},{12,27,0x0c},{13,24,0x0d},{14,51,0x0e},
    {15,48,0x0f},{16,12,0x10},{17,13,0x11},{18,14,0x12},{19,15,0x13},{20,17,0x14},{21,16,0x15},
    {22,32,0x16},{23,34,0x17},{24,31,0x18},{25,35,0x19},{26,33,0x1a},{27,30,0x1b},{28,36,0x1c},
    {29,59,0x1d},{30,0,0x1e},{31,1,0x1f},{32,2,0x20},{33,3,0x21},{34,5,0x22},{35,4,0x23},
    {36,38,0x24},{37,40,0x25},{38,37,0x26},{39,41,0x27},{40,39,0x28},{41,50,0x29},{42,56,0x2a},
    {43,42,0x2b},{44,6,0x2c},{45,7,0x2d},{46,8,0x2e},{47,9,0x2f},{48,11,0x30},{49,45,0x31},
    {50,46,0x32},{51,43,0x33},{52,47,0x34},{53,44,0x35},{54,60,0x36},{55,67,0x37},{56,58,0x38},
    {57,49,0x39},{58,57,0x3a},{59,122,0x3b},{60,120,0x3c},{61,99,0x3d},{62,118,0x3e},{63,96,0x3f},
    {64,97,0x40},{65,98,0x41},{66,100,0x42},{67,101,0x43},{68,109,0x44},
    {71,89,0x47},{72,91,0x48},{73,92,0x49},{74,78,0x4a},{75,86,0x4b},{76,87,0x4c},{77,88,0x4d},
    {78,69,0x4e},{79,83,0x4f},{80,84,0x50},{81,85,0x51},{82,82,0x52},{83,65,0x53},
    {86,10,0x56},{87,103,0x57},{88,111,0x58},
    // F13 to F24. These precede Print Screen, Scroll Lock and Pause, which
    // share the Mac keys F13 to F15 in the other direction.
    {183,105,0x64},{184,107,0x65},{185,113,0x66},{186,106,0x67},{187,64,0x68},{188,79,0x69},
    {189,80,0x6a},{190,90,0x6b},{191,NO_KEY,0x6c},{192,NO_KEY,0x6d},{193,NO_KEY,0x6e},{194,NO_KEY,0x76},
    {KEY_NUMLOCK,71,0xe045},{70,107,0x46},{KEY_SYSRQ,105,0xe037},{KEY_PAUSE,113,0x45},
    {89,94,0x73},{92,NO_KEY,0x79},{93,NO_KEY,0x70},{94,NO_KEY,0x7b},{121,95,0x7e},
    {122,104,0xf2},{123,102,0xf1},{124,93,0x7d},{117,81,0x59},
    {96,76,0xe01c},{97,62,0xe01d},{98,75,0xe035},{100,61,0xe038},{102,115,0xe047},{103,126,0xe048},
    {104,116,0xe049},{105,123,0xe04b},{106,124,0xe04d},{107,119,0xe04f},{108,125,0xe050},
    {109,121,0xe051},{110,114,0xe052},{111,117,0xe053},{125,55,0xe05b},{126,54,0xe05c},{127,110,0xe05d},
    {113,NO_KEY,0xe020},{114,NO_KEY,0xe02e},{115,NO_KEY,0xe030},{140,NO_KEY,0xe021},
    {155,NO_KEY,0xe06c},{156,NO_KEY,0xe066},{158,NO_KEY,0xe06a},{159,NO_KEY,0xe069},
    {163,NO_KEY,0xe019},{164,NO_KEY,0xe022},{165,NO_KEY,0xe010},{166,NO_KEY,0xe024},
    {172,NO_KEY,0xe032},{173,NO_KEY,0xe067},{217,NO_KEY,0xe065},{KEY_FN,63,0},
};
enum { KEYMAP = sizeof keymap / sizeof *keymap };

static inline void set_bit(uint8_t *bits, unsigned code, int on) {
    if (code >= KEY_BYTES * 8) return;
    if (on) bits[code / 8] |= 1u << (code % 8);
    else bits[code / 8] &= ~(1u << (code % 8));
}
static inline int get_bit(const uint8_t *bits, unsigned code) {
    return code < KEY_BYTES * 8 && (bits[code / 8] >> (code % 8) & 1);
}
static inline int any_bit(const uint8_t *bits) {
    for (int i = 0; i < KEY_BYTES; i++) if (bits[i]) return 1;
    return 0;
}

// ---- Sender: describe the two virtual sources ------------------------------

// Same queries as the evdev ioctls. Device 0 is the keyboard, 1 the pointer.
static inline int source_query(int pointer, int kind, const char *name, const uint8_t *keys,
                               uint8_t *buf, size_t n) {
    memset(buf, 0, n);
    if (kind == -1) {
        size_t len = strlen(name);
        memcpy(buf, name, len < n ? len : n - 1);
    } else if (kind == -2) {
        if (n != 8) return -1;
        buf[0] = 6; buf[2] = 1; buf[4] = 1 + pointer; buf[6] = 1; // BUS_VIRTUAL
    } else if (kind == EV_SYN) {
        buf[0] = pointer ? 1 << EV_KEY | 1 << EV_REL : 1 << EV_KEY;
    } else if (kind == EV_KEY) {
        if (n != KEY_BYTES) return -1;
        if (pointer) for (int c = BTN_L; c <= BTN_EXTRA_; c++) set_bit(buf, c, 1);
        else memcpy(buf, keys, KEY_BYTES);
    } else if (kind == EV_REL && pointer) {
        if (n != 2) return -1;
        buf[0] = 1 << REL_X | 1 << REL_Y | 1 << REL_HWHEEL;
        buf[1] = 1 << (REL_WHEEL - 8) | 1 << (REL_WHEEL_HI - 8) | 1 << (REL_HWHEEL_HI - 8);
    }
    return 0;
}

// Like the kernel, report high-resolution steps and whole detents together.
static inline int wheel_events(struct event *e, int *acc, int horizontal, int v120) {
    if (!v120) return 0;
    int n = 0;
    e[n++] = (struct event){.type = EV_REL, .code = horizontal ? REL_HWHEEL_HI : REL_WHEEL_HI, .value = v120};
    if ((*acc > 0) != (v120 > 0)) *acc = 0;
    *acc += v120;
    if (*acc / 120) {
        e[n++] = (struct event){.type = EV_REL, .code = horizontal ? REL_HWHEEL : REL_WHEEL, .value = *acc / 120};
        *acc %= 120;
    }
    return n;
}

// ---- Receiver: turn evdev events into native input -------------------------

// Provided by each backend. Scroll amounts use 120 units per wheel detent.
// Touch scrolling follows the fingers: positive moves towards the top/right.
static void out_key(int code, int down);
static void out_button(int button, int down); // 0 left, 1 right, 2 middle, 3 back, 4 forward
static void out_move(double dx, double dy);
static void out_scroll(double vertical, double horizontal, int touch);

struct axis { int32_t min, max, res; };
struct contact { int down; double x, y, px, py; int fresh; };
enum { SLOTS = 16 };

// Neither system lets an ordinary program create a touchpad, so interpret the
// contacts here: one finger moves, two scroll, taps and presses click.
struct sink {
    int used, hires;
    uint8_t held[KEY_BYTES];
    double dx, dy, wheel, hwheel;
    // Touchpad state
    int touch, slot, fingers, peak, pressed, clicked;
    struct axis ax, ay;
    struct contact c[SLOTS];
    uint64_t began, last;
    double travel;
};

static inline double per_mm(struct axis a) {
    if (a.res > 0) return a.res;
    double span = (double)a.max - a.min;
    return span > 0 ? span / 100 : 40; // assume a 100 mm pad without a resolution
}

static inline void touch_frame(struct sink *s, uint64_t now) {
    int count = 0;
    double mx = 0, my = 0, best = -1, sx = 0, sy = 0;
    int moved = 0;
    for (int i = 0; i < SLOTS; i++) {
        struct contact *c = &s->c[i];
        if (!c->down) continue;
        count++;
        // A new contact has no previous position, so it never causes a jump.
        double dx = c->fresh ? 0 : (c->x - c->px) / per_mm(s->ax);
        double dy = c->fresh ? 0 : (c->y - c->py) / per_mm(s->ay);
        c->px = c->x; c->py = c->y; c->fresh = 0;
        double d = hypot(dx, dy);
        if (d > best) { best = d; mx = dx; my = dy; }
        sx += dx; sy += dy; moved++;
    }
    if (count && !s->fingers) {
        s->began = now; s->travel = 0; s->peak = 0; s->clicked = s->pressed >= 0;
    }
    if (count > s->peak) s->peak = count;
    if (best > 0) s->travel += best;
    // Ignore the frame in which fingers land or lift. Their centroid jumps.
    if (count && count == s->fingers) {
        // The wire carries no timestamps. Limit the effect of bunched packets.
        double dt = (now - s->last) / 1e9;
        if (dt < 0.007) dt = 0.007;
        if (dt > 0.05) dt = 0.05;
        if (count == 1 || s->pressed >= 0) {
            double gain = 7 + 0.05 * hypot(mx, my) / dt;
            if (gain > 24) gain = 24;
            if (mx || my) out_move(mx * gain, my * gain);
        } else if (count == 2 && s->travel > 1) {
            sx /= moved; sy /= moved;
            if (sx || sy) out_scroll(sy * 15, -sx * 15, 1); // 8 mm per detent
        }
    }
    if (!count && s->fingers && !s->clicked && s->peak <= 3 && s->travel < 1.5 &&
        now - s->began < 200000000) {
        int button = s->peak - 1; // one, two or three fingers
        out_button(button, 1);
        out_button(button, 0);
    }
    s->fingers = count;
    s->last = now;
}

static inline void sink_init(struct sink *s) {
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->pressed = -1;
}

static inline void sink_event(struct sink *s, uint64_t now, int type, int code, int32_t v) {
    if (type == EV_KEY) {
        if (code >= BTN_L && code <= BTN_BACK_) {
            static const int map[] = {0, 1, 2, 3, 4, 4, 3};
            int button = map[code - BTN_L];
            if (s->touch && code == BTN_L) {
                // Clickpads report one button. Choose it by finger count, and
                // release the same one even if the count changes meanwhile.
                if (v) {
                    int count = 0;
                    for (int i = 0; i < SLOTS; i++) count += s->c[i].down;
                    s->pressed = button = count == 2 ? 1 : count == 3 ? 2 : 0;
                    s->clicked = 1;
                } else {
                    if (s->pressed < 0) return;
                    button = s->pressed;
                    s->pressed = -1;
                }
            }
            set_bit(s->held, code, v);
            out_button(button, !!v);
        } else if (code < 256 || code == KEY_FN) {
            // Codes from 256 are buttons and touch tools without an equivalent.
            set_bit(s->held, code, v);
            out_key(code, !!v);
        }
    } else if (type == EV_REL) {
        if (code == REL_X) s->dx += v;
        else if (code == REL_Y) s->dy += v;
        else if (code == REL_WHEEL_HI) s->wheel += v;
        else if (code == REL_HWHEEL_HI) s->hwheel += v;
        else if (code == REL_WHEEL && !s->hires) s->wheel += 120.0 * v;
        else if (code == REL_HWHEEL && !s->hires) s->hwheel += 120.0 * v;
    } else if (type == EV_ABS && s->touch) {
        if (code == MT_SLOT) { s->slot = v; return; }
        if (s->slot < 0 || s->slot >= SLOTS) return;
        struct contact *c = &s->c[s->slot];
        if (code == MT_ID) { c->down = v != -1; c->fresh = 1; }
        else if (code == MT_X) c->x = v;
        else if (code == MT_Y) c->y = v;
    } else if (type == EV_SYN && code == 0) {
        if (s->dx || s->dy) out_move(s->dx, s->dy);
        if (s->wheel || s->hwheel) out_scroll(s->wheel, s->hwheel, 0);
        s->dx = s->dy = s->wheel = s->hwheel = 0;
        if (s->touch) touch_frame(s, now);
    }
}

// Mirror the capability calls used to build a uinput device.
static inline int sink_bit(struct sink *s, int type, int code) {
    if (type == EV_REL && code == REL_WHEEL_HI) s->hires = 1;
    if (type == EV_ABS && code == MT_X) s->touch = 1;
    return 0;
}
static inline int sink_axis(struct sink *s, int code, const int32_t *v, size_t n) {
    if (n != 6) return -1;
    struct axis a = {v[1], v[2], v[5]};
    if (code == MT_X) s->ax = a;
    if (code == MT_Y) s->ay = a;
    return 0;
}
static inline void sink_release(struct sink *s, uint64_t now) {
    for (int i = 0; i < KEY_BYTES * 8; i++)
        if (get_bit(s->held, i)) sink_event(s, now, EV_KEY, i, 0);
}
static inline int sink_write(struct sink *s, uint64_t now, const void *buf, size_t size) {
    struct event e;
    if (size % sizeof e) return -1;
    for (size_t at = 0; at < size; at += sizeof e) {
        memcpy(&e, (const char *)buf + at, sizeof e);
        sink_event(s, now, e.type, e.code, e.value);
    }
    return (int)size;
}

// Modifiers and lock keys never repeat.
static inline int repeats(int code) {
    return code && code < 256 && code != 29 && code != 42 && code != 54 && code != 56 &&
           code != 97 && code != 100 && code != 125 && code != 126 && code != KEY_CAPS &&
           code != KEY_NUMLOCK && code != 70 && code != 113 && code != 164 && code != KEY_PAUSE;
}
