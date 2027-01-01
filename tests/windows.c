// Native Windows checks. They use real hooks, pipes and injected input, so run
// them on a spare desktop: the pointer and a few keys move.
#define KH_TEST
#include "../src/windows.c"

#define CHECK(x) do { if (!(x)) { printf("failed line %d: %s (error %lu)\n", __LINE__, #x, GetLastError()); \
                                  fflush(stdout); ExitProcess(1); } } while (0)

static char self[MAX_PATH];
static int start(const char *mode, int *pid) {
    char args[MAX_PATH + 200];
    size_t n = (size_t)snprintf(args, 200 + MAX_PATH, "%s%c%s%ca \"b\\\" c\\%c", self, 0, mode, 0, 0);
    return kh_spawn(args, n, 1, pid);
}
static int next(int fd, char *buf, size_t size, int timeout) {
    unsigned char ready[1];
    if (kh_poll(&fd, 1, ready, 1, -1, 0, timeout) <= 0) return 0;
    return kh_read(fd, buf, size);
}

static void raw_key(WORD scan, DWORD flags) {
    INPUT i = {.type = INPUT_KEYBOARD, .ki = {.wScan = scan, .dwFlags = KEYEVENTF_SCANCODE | flags}};
    CHECK(SendInput(1, &i, sizeof i) == 1);
}
static void raw_mouse(DWORD flags, int x, int y, int data) {
    INPUT i = {.type = INPUT_MOUSE, .mi = {x, y, (DWORD)data, flags, 0, 0}};
    CHECK(SendInput(1, &i, sizeof i) == 1);
}
// Wait for one record of this type and code.
static int expect(int fd, int type, int code) {
    struct event e[64];
    for (uint64_t until = kh_now() + 2000000000; kh_now() < until;) {
        unsigned char ready[1];
        if (kh_poll(&fd, 1, ready, 1, -1, 0, 200) <= 0) continue;
        int n = kh_read(fd, e, sizeof e) / (int)sizeof *e;
        for (int i = 0; i < n; i++) if (e[i].type == type && e[i].code == code) return e[i].value;
    }
    return -9999;
}

static int seen_keys, seen_wheel, seen_move;
static LRESULT CALLBACK watch_key(int action, WPARAM w, LPARAM l) {
    KBDLLHOOKSTRUCT *k = (void *)l;
    if (action == HC_ACTION && w == WM_KEYDOWN && k->scanCode == 0x1e) InterlockedIncrement((LONG *)&seen_keys);
    return CallNextHookEx(NULL, action, w, l);
}
static LRESULT CALLBACK watch_mouse(int action, WPARAM w, LPARAM l) {
    MSLLHOOKSTRUCT *m = (void *)l;
    if (action == HC_ACTION && w == WM_MOUSEWHEEL) InterlockedExchangeAdd((LONG *)&seen_wheel, (short)HIWORD(m->mouseData));
    POINT at;
    if (action == HC_ACTION && w == WM_MOUSEMOVE && m->dwExtraInfo == MAGIC && GetCursorPos(&at))
        InterlockedExchangeAdd((LONG *)&seen_move, m->pt.x - at.x);
    return CallNextHookEx(NULL, action, w, l);
}
static DWORD WINAPI watcher(void *ready) {
    MSG m;
    SetWindowsHookExW(WH_KEYBOARD_LL, watch_key, GetModuleHandleW(NULL), 0);
    SetWindowsHookExW(WH_MOUSE_LL, watch_mouse, GetModuleHandleW(NULL), 0);
    SetEvent(ready);
    while (GetMessageW(&m, NULL, 0, 0) > 0) {}
    return 0;
}
static DWORD WINAPI agent(void *context) { (void)context; kh_agent(); return 0; }

static void inject_test(void) {
    int32_t axis[] = {0, 0, 4000, 0, 0, 40};
    uint16_t id[4] = {0};
    struct event down[] = {{{0}, EV_KEY, 30, 1}, {{0}, 0, 0, 0}}, up[] = {{{0}, EV_KEY, 30, 0}, {{0}, 0, 0, 0}};
    struct event wheel[] = {{{0}, EV_REL, REL_WHEEL_HI, 40}, {{0}, 0, 0, 0}};
    struct event move[] = {{{0}, EV_REL, REL_X, 7}, {{0}, 0, 0, 0}};
    int fd = kh_uinput();
    CHECK(fd >= FIRST && !kh_bit(fd, EV_REL, REL_WHEEL_HI) && !kh_set_axis(fd, MT_X, axis, 6));
    CHECK(!kh_create(fd, "x", 1, id, 4));
    seen_keys = seen_wheel = seen_move = 0;
    SetCursorPos(200, 200);
    CHECK(kh_write(fd, move, sizeof move) == sizeof move);
    CHECK(kh_write(fd, wheel, sizeof wheel) == sizeof wheel);
    CHECK(kh_write(fd, down, sizeof down) == sizeof down);
    Sleep((DWORD)(repeat_delay / 1000000) + 300);
    CHECK(seen_move > 0 && seen_move < 40 && seen_wheel == 40);
    CHECK(seen_keys > 2);                     // the held key repeats
    CHECK(GetAsyncKeyState('A') & 0x8000);
    CHECK(kh_write(fd, up, sizeof up) == sizeof up);
    Sleep(100);
    int count = seen_keys;
    Sleep(200);
    CHECK(count == seen_keys && !(GetAsyncKeyState('A') & 0x8000));
    kh_write(fd, down, sizeof down);
    Sleep(50);
    CHECK(GetAsyncKeyState('A') & 0x8000);
    kh_destroy(fd);                           // an abandoned device lets go
    Sleep(100);
    CHECK(!(GetAsyncKeyState('A') & 0x8000));
}

int main(int argc, char **argv) {
    GetModuleFileNameA(NULL, self, sizeof self);
    char buf[70000];
    int pid;
    if (argc > 1) {
        if (!strcmp(argv[1], "echo")) {
            CHECK(argc == 3 && !strcmp(argv[2], "a \"b\\\" c\\")); // quoting survives
            int zero = 0, n;
            unsigned char ready[1];
            while (kh_poll(&zero, 1, ready, 1, -1, 0, 5000) > 0 && (n = kh_read(0, buf, sizeof buf)) > 0)
                for (int at = 0; at < n;) at += kh_write(1, buf + at, (size_t)(n - at));
            return 0;
        }
        if (!strcmp(argv[1], "stall")) { Sleep(20000); return 0; }
        if (!strcmp(argv[1], "resume")) return kh_toggle("", 0, "host", 4, 0) == -2 ? 0 : 1;
        if (!strcmp(argv[1], "other")) return kh_toggle("", 0, "else", 4, 0) == -3 ? 0 : 1;
        if (!strcmp(argv[1], "stop")) return kh_toggle("", 0, "", 0, 1) == -2 ? 0 : 1;
        if (!strcmp(argv[1], "lease")) {
            int watch, lease = kh_lease("laptop", 6, &watch);
            CHECK(lease >= 0);
            kh_write(1, "L", 1);
            unsigned char ready[1];
            CHECK(kh_poll(&watch, 1, ready, 1, -1, 0, 5000) == 1);
            kh_close(watch); kh_close(lease);
            return 0;
        }
        return 2;
    }

    // Streams: echo, backpressure, exit notification and status.
    int fd = start("echo", &pid);
    CHECK(fd >= FIRST && kh_read(fd, buf, 10) == -2);
    uint64_t total = 0, worst = 0;
    for (int i = 0; i < 500; i++) {
        uint64_t t = kh_now();
        CHECK(kh_write(fd, "0123456789", 10) == 10 && next(fd, buf, 32, 2000) == 10 && !memcmp(buf, "0123456789", 10));
        t = kh_now() - t;
        total += t;
        if (t > worst) worst = t;
    }
    printf("pipe round trip: mean %.1f us, max %.1f us\n", total / 500e3, worst / 1e3);
    int child = kh_pidfd(pid);
    CHECK(child >= FIRST && kh_wait(pid, 0) == 0);
    kh_close(fd);
    unsigned char ready[2];
    CHECK(kh_poll(&child, 1, ready, 1, -1, 0, 5000) == 1 && kh_wait(pid, 0) == 1);
    kh_close(child);
    fd = start("stall", &pid);
    memset(buf, 1, sizeof buf);
    int accepted = 0, rc;
    while ((rc = kh_write(fd, buf, sizeof buf)) > 0 && accepted++ < 10) {}
    CHECK(rc == -2 && accepted < 10 && kh_poll(&fd, 1, ready, 1, -1, 1, 50) == 0);
    kh_close(fd);
    CHECK(kh_wait(pid, 1) == -1);

    // Session lock: resume, mismatch, stop, and reuse after release.
    int signals = kh_signals();
    int lock = kh_toggle("", 0, "host", 4, 0), none = -1;
    CHECK(signals >= FIRST && lock >= FIRST);
    const char *modes[] = {"resume", "other", "stop"};
    int wanted[] = {-3, 0, -2};
    for (int i = 0; i < 3; i++) {
        fd = start(modes[i], &pid);
        CHECK(kh_poll(&none, 1, ready, 1, signals, 0, wanted[i] ? 5000 : 500) == wanted[i]);
        next(fd, buf, 1, 5000);
        for (rc = 0; !rc; Sleep(5)) rc = kh_wait(pid, 0);
        CHECK(rc == 1);
        kh_close(fd);
    }
    kh_close(lock);
    CHECK(kh_toggle("", 0, "", 0, 1) == -2);
    lock = kh_toggle("", 0, "host", 4, 0);
    CHECK(lock >= FIRST);
    kh_close(lock);

    // A replacement receiver takes over from a live one.
    fd = start("lease", &pid);
    CHECK(next(fd, buf, 1, 5000) == 1 && buf[0] == 'L');
    int watch, lease = kh_lease("laptop", 6, &watch);
    CHECK(lease >= FIRST && kh_poll(&watch, 1, ready, 1, -1, 0, 50) == 0);
    kh_close(watch); kh_close(lease); kh_close(fd);
    for (rc = 0; !rc; Sleep(5)) rc = kh_wait(pid, 0);

    // Capture: pass through before the grab, hide during it.
    int keys = kh_event("event0", 6), mouse = kh_event("event1", 6);
    uint8_t held[KEY_BYTES];
    CHECK(keys >= FIRST && mouse >= FIRST && !kh_query(keys, -4, held, KEY_BYTES) && !any_bit(held));
    raw_key(0x1e, 0);
    CHECK(expect(keys, EV_KEY, 30) == 1);
    Sleep(50);
    CHECK((GetAsyncKeyState('A') & 0x8000) && !kh_query(keys, -4, held, KEY_BYTES) && get_bit(held, 30));
    raw_key(0x1e, KEYEVENTF_KEYUP);
    CHECK(expect(keys, EV_KEY, 30) == 0 && !kh_query(keys, -4, held, KEY_BYTES) && !any_bit(held));
    while (kh_read(keys, buf, 1536) > 0) {}
    CHECK(!kh_grab(keys, 1) && !kh_grab(mouse, 1));
    raw_key(0x1e, 0);
    CHECK(expect(keys, EV_KEY, 30) == 1 && !(GetAsyncKeyState('A') & 0x8000));
    raw_key(0x1e, 0);                                          // autorepeat is dropped
    raw_key(0x1e, KEYEVENTF_KEYUP);
    CHECK(expect(keys, EV_KEY, 30) == 0);
    raw_key(0x48, KEYEVENTF_EXTENDEDKEY); raw_key(0x48, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP);
    CHECK(expect(keys, EV_KEY, 103) == 1);
    POINT a, b;
    SetCursorPos(300, 300);
    while (kh_read(mouse, buf, 1536) > 0) {}
    GetCursorPos(&a);
    raw_mouse(MOUSEEVENTF_MOVE, 9, 0, 0);
    int dx = expect(mouse, EV_REL, REL_X);
    GetCursorPos(&b);
    CHECK(dx > 0 && dx < 40 && a.x == b.x && a.y == b.y);
    raw_mouse(MOUSEEVENTF_WHEEL, 0, 0, -30);
    CHECK(expect(mouse, EV_REL, REL_WHEEL_HI) == -30);
    raw_mouse(MOUSEEVENTF_RIGHTDOWN, 0, 0, 0);
    CHECK(expect(mouse, EV_KEY, BTN_R) == 1);
    raw_mouse(MOUSEEVENTF_RIGHTUP, 0, 0, 0);
    // A key still down when control returns stays hidden until it is released.
    raw_key(0x25, 0);
    CHECK(expect(keys, EV_KEY, 37) == 1);
    kh_grab(keys, 0); kh_grab(mouse, 0); kh_close(keys); kh_close(mouse);
    raw_key(0x25, 0);
    Sleep(50);
    CHECK(!(GetAsyncKeyState('K') & 0x8000) && hook_thread && WaitForSingleObject(hook_thread, 0) == WAIT_TIMEOUT);
    raw_key(0x25, KEYEVENTF_KEYUP);
    CHECK(WaitForSingleObject(hook_thread, 2000) == WAIT_OBJECT_0);
    // Hooks return for the next activation.
    keys = kh_event("event0", 6);
    CHECK(keys >= FIRST && !kh_query(keys, -4, held, KEY_BYTES) && !kh_grab(keys, 1));
    raw_key(0x30, 0); raw_key(0x30, KEYEVENTF_KEYUP);
    CHECK(expect(keys, EV_KEY, 48) == 1);
    kh_grab(keys, 0); kh_close(keys);

    // Injection, directly and through the desktop agent.
    HANDLE up = CreateEventW(NULL, FALSE, FALSE, NULL);
    CreateThread(NULL, 0, watcher, up, 0, NULL);
    WaitForSingleObject(up, INFINITE);
    inject_test();
    CHECK(!agent_connect());
    CreateThread(NULL, 0, agent, NULL, 0, NULL);
    Sleep(300);
    test_remote = 1;
    inject_test();
    inject_test();
    puts("windows backend ok");
    fflush(stdout);
    ExitProcess(0);
}
