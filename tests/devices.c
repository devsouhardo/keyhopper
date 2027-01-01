// Only loaded inside tests/lab.py's private /dev namespace. FIFOs provide
// real reads and writes. Supply the missing kernel input ioctls here.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/uinput.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>

static void bit(uint8_t *buf, int code) { buf[code / 8] |= 1u << (code % 8); }

int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (_IOC_TYPE(request) == 'U') {
        if (request == UI_ABS_SETUP) {
            struct uinput_abs_setup *a = arg;
            if (a->code != ABS_MT_POSITION_X || a->absinfo.maximum != 1024) return -1;
        }
        return 0;
    }
    if (_IOC_TYPE(request) != 'E') return syscall(SYS_ioctl, fd, request, arg);
    char path[64], name[256];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    ssize_t len = readlink(path, name, sizeof name - 1);
    if (len < 0) return -1;
    name[len] = 0;
    int pad = strstr(name, "event1") != NULL;
    int mouse = strstr(name, "event2") != NULL;
    if (request == EVIOCGRAB) {
        const char *log = getenv("KH_GRABS");
        if (log) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            FILE *f = fopen(log, "a");
            if (!f) return -1;
            fprintf(f, "%d %d %lld\n", pad, !!arg, ts.tv_sec * 1000000000LL + ts.tv_nsec);
            fclose(f);
        }
        return 0;
    }
    memset(arg, 0, _IOC_SIZE(request));
    if (request == EVIOCGKEY(96) && !mouse && !pad) {
        const char *held = getenv("KH_HELD");
        if (held) {
            // Snapshot state atomically with respect to the release report.
            int state = open(held, O_RDONLY);
            if (state < 0) return -1;
            if (flock(state, LOCK_SH)) { close(state); return -1; }
            int down = lseek(state, 0, SEEK_END) > 0;
            close(state);
            if (down) {
                bit(arg, KEY_K);
                FILE *f = fopen(getenv("KH_QUERY"), "a");
                if (!f) return -1;
                fclose(f);
            }
        }
    }
    if (request == EVIOCGNAME(256))
        strcpy(arg, pad ? "Test pad" : mouse ? "Test mouse" : "Test keyboard");
    if (request == EVIOCGBIT(0,4)) {
        bit(arg, EV_KEY);
        if (pad) bit(arg, EV_ABS);
        if (mouse) bit(arg, EV_REL);
    }
    if (request == EVIOCGBIT(EV_REL,2) && mouse) {
        bit(arg, REL_X); bit(arg, REL_Y); bit(arg, REL_WHEEL);
    }
    if (request == EVIOCGBIT(EV_KEY,96)) {
        if (pad) bit(arg, BTN_TOOL_FINGER);
        else if (mouse) { bit(arg, BTN_LEFT); bit(arg, BTN_RIGHT); }
        else {
            bit(arg, KEY_Q); bit(arg, KEY_A); bit(arg, KEY_Z); bit(arg, KEY_SPACE);
            bit(arg, KEY_LEFTCTRL); bit(arg, KEY_LEFTMETA); bit(arg, KEY_K);
        }
    }
    if (request == EVIOCGBIT(EV_ABS,8)) bit(arg, ABS_MT_POSITION_X);
    if (request == EVIOCGABS(ABS_MT_POSITION_X))
        *(struct input_absinfo *)arg = (struct input_absinfo){0, -100, 1024, 0, 0, 5};
    return 0;
}
