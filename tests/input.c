// Portable checks for the input translation shared by macOS and Windows.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../src/input.h"

static double mx, my, wv, wh;
static int clicks[5], keys, last_key, last_down;
static void out_key(int code, int down) { keys++; last_key = code; last_down = down; }
static void out_button(int b, int down) { clicks[b] += down ? 1 : 100; }
static void out_move(double x, double y) { mx += x; my += y; }
static void out_scroll(double v, double h, int touch) { (void)touch; wv += v; wh += h; }
static void reset(void) { mx = my = wv = wh = keys = 0; memset(clicks, 0, sizeof clicks); }

static uint64_t now = 1000000000;
static struct sink s;
static void send(int type, int code, int value) {
    struct event e = {{0}, type, code, value};
    assert(sink_write(&s, now, &e, sizeof e) == sizeof e);
}
static void frame(void) { send(EV_SYN, 0, 0); now += 8000000; }
static void touch(int slot, int id, int x, int y) {
    send(EV_ABS, MT_SLOT, slot); send(EV_ABS, MT_ID, id);
    send(EV_ABS, MT_X, x); send(EV_ABS, MT_Y, y);
}
static void lift(int slot) { send(EV_ABS, MT_SLOT, slot); send(EV_ABS, MT_ID, -1); }
static void pad(void) {
    sink_init(&s); reset();
    int32_t range[] = {0, 0, 4000, 0, 0, 40}; // 100 mm at 40 units per mm
    sink_bit(&s, EV_ABS, MT_X);
    assert(!sink_axis(&s, MT_X, range, 6) && !sink_axis(&s, MT_Y, range, 6));
}

int main(void) {
    // Every code, and every Windows scan code, names exactly one key.
    for (int i = 0; i < KEYMAP; i++) for (int j = 0; j < i; j++) {
        assert(keymap[i].code != keymap[j].code);
        assert(!keymap[i].win || keymap[i].win != keymap[j].win);
    }
    // The Mac keys repeat only where F13 to F15 share a position.
    int shared = 0;
    for (int i = 0; i < KEYMAP; i++) for (int j = 0; j < i; j++)
        if (keymap[i].mac != NO_KEY && keymap[i].mac == keymap[j].mac) {
            assert(keymap[j].code >= 183 && keymap[j].code <= 185);
            shared++;
        }
    assert(shared == 3);

    // The descriptions satisfy the sender's keyboard and mouse tests.
    uint8_t all[KEY_BYTES] = {0}, out[KEY_BYTES], rel[2];
    for (int i = 0; i < KEYMAP; i++) set_bit(all, keymap[i].code, 1);
    assert(!source_query(0, EV_KEY, "k", all, out, KEY_BYTES));
    assert(get_bit(out, 16) && get_bit(out, 30) && get_bit(out, 44) && get_bit(out, 57) && !get_bit(out, BTN_L));
    assert(!source_query(1, EV_KEY, "p", all, out, KEY_BYTES) && get_bit(out, BTN_L) && !get_bit(out, 30));
    assert(!source_query(1, EV_REL, "p", all, rel, 2) && (rel[0] & 3) == 3);

    // Detents accumulate, and reset when the direction changes.
    struct event e[3];
    int acc = 0;
    assert(wheel_events(e, &acc, 0, 60) == 1 && wheel_events(e, &acc, 0, 60) == 2 && e[1].value == 1);
    assert(wheel_events(e, &acc, 0, 90) == 1 && wheel_events(e, &acc, 0, -60) == 1 && acc == -60);

    // A mouse frame is delivered once, without counting a detent twice.
    sink_init(&s); reset();
    sink_bit(&s, EV_REL, REL_WHEEL_HI);
    send(EV_REL, REL_X, 5); send(EV_REL, REL_Y, -3); send(EV_REL, REL_WHEEL_HI, 120); send(EV_REL, REL_WHEEL, 1);
    assert(mx == 0);
    frame();
    assert(mx == 5 && my == -3 && wv == 120);
    sink_init(&s); reset();
    send(EV_REL, REL_WHEEL, -2); frame();
    assert(wv == -240);

    // Closing a device releases what it held.
    send(EV_KEY, 30, 1); frame();
    assert(keys == 1);
    sink_release(&s, now);
    assert(keys == 2 && last_key == 30 && !last_down);
    sink_release(&s, now);
    assert(keys == 2);

    // One finger moves. Landing far from the last contact does not jump.
    pad(); touch(0, 1, 1000, 1000); frame();
    for (int i = 1; i <= 10; i++) { touch(0, 1, 1000, 1000); send(EV_ABS, MT_X, 1000); frame(); }
    lift(0); frame();
    pad(); touch(0, 1, 1000, 1000); frame();
    for (int i = 1; i <= 10; i++) { send(EV_ABS, MT_X, 1000 + i * 40); frame(); }
    assert(mx > 60 && mx < 250 && my == 0);
    lift(0); frame();
    assert(!clicks[0]);
    double before = mx;
    touch(0, 2, 3000, 3000); frame();
    assert(mx == before);
    lift(0); frame();
    assert(clicks[0] == 101); // and that short touch was a tap

    // A second finger landing does not move or scroll. Then both scroll.
    pad(); touch(0, 1, 1000, 1000); frame();
    touch(1, 2, 2000, 1000); frame();
    assert(mx == 0 && wv == 0);
    for (int i = 1; i <= 20; i++) {
        send(EV_ABS, MT_SLOT, 0); send(EV_ABS, MT_Y, 1000 + i * 40);
        send(EV_ABS, MT_SLOT, 1); send(EV_ABS, MT_Y, 1000 + i * 40); frame();
    }
    assert(my == 0 && wv > 200 && wv < 320); // 20 mm, 15 units each
    lift(0); frame(); lift(1); frame();
    assert(!clicks[0] && !clicks[1]);

    // A two-finger tap is a right click, a long touch is nothing.
    pad(); touch(0, 1, 1000, 1000); touch(1, 2, 2000, 1000); frame(); lift(0); frame(); lift(1); frame();
    assert(clicks[1] == 101 && !clicks[0]);
    pad(); touch(0, 1, 1000, 1000); frame(); now += 500000000; lift(0); frame();
    assert(!clicks[0]);

    // Pressing with two fingers right-clicks, even if one lifts first. The
    // press does not also count as a tap.
    pad(); touch(0, 1, 1000, 1000); touch(1, 2, 2000, 1000); send(EV_KEY, BTN_L, 1); frame();
    lift(1); frame(); send(EV_KEY, BTN_L, 0); frame(); lift(0); frame();
    assert(clicks[1] == 101 && !clicks[0]);

    // Hold one finger on the button and drag with another.
    pad(); touch(0, 1, 1000, 3500); send(EV_KEY, BTN_L, 1); frame();
    touch(1, 2, 2000, 1000); frame();
    for (int i = 1; i <= 5; i++) { send(EV_ABS, MT_X, 2000 + i * 40); frame(); }
    assert(mx > 30 && wv == 0 && clicks[0] == 1);

    // Ignore slots beyond the supported range.
    touch(40, 9, 1, 1); frame();
    assert(sink_write(&s, now, "x", 1) == -1);
    puts("input translation ok");
    return 0;
}
