// Linux ABI for the Blood code. Slices arrive as pointer/length pairs.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(struct input_event) == 24 &&
               offsetof(struct input_event, type) == 16 &&
               __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "requires 64-bit LE evdev");

uint64_t kh_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

void kh_sleep(uint32_t us) { usleep(us); }
uint32_t kh_uid(void) { return getuid(); }
void kh_close(int fd) { close(fd); }

int kh_read(int fd, void *buf, size_t size) {
    ssize_t n;
    do n = read(fd, buf, size); while (n < 0 && errno == EINTR);
    return n < 0 && errno == EAGAIN ? -2 : (int)n;
}

int kh_write(int fd, const void *buf, size_t size) {
    ssize_t n;
    do n = write(fd, buf, size); while (n < 0 && errno == EINTR);
    return n < 0 && errno == EAGAIN ? -2 : (int)n;
}

int kh_event(const char *name, size_t len) {
    char path[300];
    if (len > 255 || memchr(name, '/', len)) return -1;
    snprintf(path, sizeof path, "/dev/input/%.*s", (int)len, name);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return fd < 0 && errno == EACCES ? -2 : fd;
}

int kh_query(int fd, int kind, void *buf, size_t n) {
    switch (kind) {
    case -1: return ioctl(fd, EVIOCGNAME(n), buf);
    case -2: return n == sizeof(struct input_id) ? ioctl(fd, EVIOCGID, buf) : -1;
    case -3: return ioctl(fd, EVIOCGPROP(n), buf);
    case -4: return ioctl(fd, EVIOCGKEY(n), buf);
    default: return kind >= 0 && kind <= EV_MAX ? ioctl(fd, EVIOCGBIT(kind, n), buf) : -1;
    }
}

int kh_axis(int fd, uint16_t code, int32_t *values, size_t n) {
    struct input_absinfo a;
    if (code > ABS_MAX || n != 6 || ioctl(fd, EVIOCGABS(code), &a) < 0) return -1;
    int32_t fields[] = {a.value, a.minimum, a.maximum, a.fuzz, a.flat, a.resolution};
    memcpy(values, fields, sizeof fields);
    return 0;
}

int kh_grab(int fd, int on) { return ioctl(fd, EVIOCGRAB, on); }
int kh_uinput(void) { return open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC); }

int kh_bit(int fd, int type, uint16_t code) {
    unsigned long cmd;
    switch (type) {
    case -1: cmd = UI_SET_PROPBIT; break;
    case 0: cmd = UI_SET_EVBIT; break;
    case EV_KEY: cmd = UI_SET_KEYBIT; break;
    case EV_REL: cmd = UI_SET_RELBIT; break;
    case EV_ABS: cmd = UI_SET_ABSBIT; break;
    case EV_MSC: cmd = UI_SET_MSCBIT; break;
    default: return -1;
    }
    return ioctl(fd, cmd, code);
}

int kh_set_axis(int fd, uint16_t code, const int32_t *v, size_t n) {
    if (code > ABS_MAX || n != 6) return -1;
    struct uinput_abs_setup a = {.code = code, .absinfo = {v[0],v[1],v[2],v[3],v[4],v[5]}};
    return ioctl(fd, UI_ABS_SETUP, &a);
}

int kh_create(int fd, const char *name, size_t len, const uint16_t *id, size_t n) {
    if (n != 4) return -1;
    struct uinput_setup u = {.id = {id[0], id[1], id[2], id[3]}};
    memcpy(u.name, name, len < sizeof u.name ? len : sizeof u.name - 1);
    if (ioctl(fd, UI_DEV_SETUP, &u) < 0) return -1;
    return ioctl(fd, UI_DEV_CREATE);
}

void kh_destroy(int fd) { ioctl(fd, UI_DEV_DESTROY); close(fd); }

// Keep kernel lock ownership authoritative. Only issue a resume signal for
// the same persistent host and device mode. Other launches can only stop.
int kh_toggle(const char *path, size_t len, const char *target, size_t size, int stop) {
    char *name = strndup(path, len);
    if (!name) return -1;
    int fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    free(name);
    if (fd < 0) return -1;
    struct flock lk = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int result = -1;
    char current[4096];
    if (size >= sizeof current) goto done;
    if (fcntl(fd, F_SETLK, &lk) == 0) {
        if (stop) { result = -2; goto done; }
        if (ftruncate(fd, 0) || (size && write(fd, target, size) != (ssize_t)size)) goto done;
        return fd;
    }
    if (fcntl(fd, F_GETLK, &lk) || lk.l_type == F_UNLCK || lk.l_pid <= 0) goto done;
    int sig = SIGTERM;
    if (!stop && size) {
        if (pread(fd, current, sizeof current, 0) != (ssize_t)size ||
            memcmp(current, target, size)) { result = -3; goto done; }
        sig = SIGUSR1;
    }
    if (kill(lk.l_pid, sig) == 0) result = -2;
done:
    close(fd);
    return result;
}

// The authenticated replacement requests cleanup, then waits for exclusive
// ownership. Keep the lock until the previous uinput devices are destroyed.
// The file is inside the user's private runtime directory and contains no input.
int kh_lease(const char *name, size_t len, int *watch) {
    if (!len || len > 128 || memchr(name, '/', len) || memchr(name, 0, len)) return -1;
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[4096], runtime[64];
    if (!dir || !*dir) {
        snprintf(runtime, sizeof runtime, "/run/user/%u", getuid());
        dir = runtime;
    }
    struct stat st;
    if (stat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 0022)) return -1;
    if (snprintf(path, sizeof path, "%s/keyhopper-recv-%.*s.lock", dir, (int)len, name)
        >= (int)sizeof path) return -1;
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
    int events = -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
        st.st_nlink != 1) goto fail;
    uint64_t until = kh_now() + 350000000;
    while (flock(fd, LOCK_EX | LOCK_NB)) {
        if (errno != EWOULDBLOCK || kh_now() >= until) goto fail;
        // Repeat in case the owner was still installing its watch.
        if (pwrite(fd, "S", 1, 0) != 1) goto fail;
        usleep(10000);
    }
    events = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (events < 0 || inotify_add_watch(events, path, IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF) < 0)
        goto fail;
    *watch = events;
    return fd;
fail:
    if (events >= 0) close(events);
    close(fd);
    return -1;
}

int kh_signals(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &set, NULL) < 0) return -1;
    return signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
}

// Slot zero is SSH. Return readable/writable bits, treating hangup as readable.
int kh_poll(const int *fds, size_t count, unsigned char *ready, size_t n,
            int signals, int writing, int timeout) {
    if (count > 257 || count != n) return -1;
    struct pollfd p[258];
    for (size_t i = 0; i < count; ++i)
        p[i] = (struct pollfd){.fd = fds[i], .events = POLLIN};
    if (writing && count) p[0].events |= POLLOUT;
    p[count] = (struct pollfd){.fd = signals, .events = POLLIN};
    int rc = poll(p, count + 1, timeout);
    if (rc < 0) return -1;
    if (p[count].revents) {
        struct signalfd_siginfo info;
        if (read(signals, &info, sizeof info) != sizeof info) return -1;
        return info.ssi_signo == SIGUSR1 ? -3 : -2;
    }
    for (size_t i = 0; i < count; ++i)
        ready[i] = !!(p[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) |
                   ((p[i].revents & POLLOUT) ? 2 : 0);
    return rc;
}

// Pass argv directly, without a local shell. A socketpair gives SSH a full
// duplex stdio stream. Notifications inherit neither the stream nor input fds.
int kh_spawn(const char *args, size_t len, int connected, int *child) {
    if (!len || args[len-1]) return -1;
    // A persistent owner can outlive many short-lived notification helpers.
    static pid_t notifications[16];
    size_t slot = 16;
    if (!connected) {
        for (size_t i = 0; i < 16; i++) {
            if (notifications[i] && waitpid(notifications[i], NULL, WNOHANG) != 0)
                notifications[i] = 0;
            if (!notifications[i]) slot = i;
        }
        if (slot == 16) return -1;
    }
    char **argv = calloc(len + 1, sizeof(*argv));
    if (!argv) return -1;
    for (size_t i = 0, j = 0; i < len; i += strlen(args + i) + 1)
        argv[j++] = (char *)args + i;
    int pair[2] = {-1, -1}, result = -1;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions)) goto done;
    if (posix_spawnattr_init(&attr)) goto drop_actions;
    sigset_t empty;
    sigemptyset(&empty);
    if (posix_spawnattr_setsigmask(&attr, &empty) ||
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK)) goto cleanup;
    if (connected) {
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) ||
            fcntl(pair[0], F_SETFL, O_NONBLOCK) ||
            posix_spawn_file_actions_adddup2(&actions, pair[1], STDIN_FILENO) ||
            posix_spawn_file_actions_adddup2(&actions, pair[1], STDOUT_FILENO)) goto cleanup;
    } else {
        for (int i = 0; i < 3; ++i)
            if (posix_spawn_file_actions_addopen(&actions, i, "/dev/null", O_RDWR, 0)) goto cleanup;
    }
    if (!posix_spawnp(child, argv[0], &actions, &attr, argv, environ)) {
        if (!connected) notifications[slot] = *child;
        result = connected ? pair[0] : 0;
        pair[0] = -1;
    }
cleanup:
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    posix_spawnattr_destroy(&attr);
drop_actions:
    posix_spawn_file_actions_destroy(&actions);
done:
    free(argv);
    return result;
}

void kh_no_sigpipe(void) { signal(SIGPIPE, SIG_IGN); }
int kh_pidfd(int pid) {
#ifdef SYS_pidfd_open
    return syscall(SYS_pidfd_open, pid, 0);
#else
    (void)pid;
    return -1;
#endif
}

int kh_wait(int pid, int force) {
    int status;
    if (force) kill(pid, SIGKILL);
    int rc = waitpid(pid, &status, force ? 0 : WNOHANG);
    if (rc == 0) return 0;
    return rc > 0 && WIFEXITED(status) && !WEXITSTATUS(status) ? 1 : -1;
}
