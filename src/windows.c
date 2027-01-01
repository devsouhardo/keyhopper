// Windows backend. Low-level hooks capture local input, SendInput injects it.
// Small integers stand in for descriptors, since handles are not pollable.
#define WIN32_LEAN_AND_MEAN
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include "input.h"

#ifndef MAGIC
#define MAGIC 0x6b686f70 // "khop" marks our own events
#endif

enum kind { FREE, STREAM, SOURCE, SINK, PROCESS, LOCK, WATCH, SIGNALS };
enum { FIRST = 3, OBJECTS = 320, CHUNK = 65536 };
struct stream {
    HANDLE in, out;
    OVERLAPPED rd, wr;
    DWORD have, at;
    int eof, broken;
    char rbuf[CHUNK], wbuf[CHUNK];
};
static struct object {
    enum kind kind;
    HANDLE h;
    struct stream *stream;
    struct sink sink;
    int source, remote;
} objects[OBJECTS];

static struct object *get(int fd, enum kind kind) {
    return fd >= FIRST && fd < OBJECTS && objects[fd].kind == kind ? &objects[fd] : NULL;
}
static int put(enum kind kind, HANDLE h) {
    for (int i = FIRST; i < OBJECTS; i++) if (objects[i].kind == FREE) {
        objects[i] = (struct object){.kind = kind, .h = h};
        return i;
    }
    return -1;
}

static WCHAR *wide(const char *text, size_t len) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text, (int)len, NULL, 0);
    WCHAR *w = calloc((size_t)n + 1, sizeof *w);
    if (w) MultiByteToWideChar(CP_UTF8, 0, text, (int)len, w, n);
    return w;
}

uint64_t kh_now(void) {
    static LARGE_INTEGER rate;
    LARGE_INTEGER t;
    if (!rate.QuadPart) QueryPerformanceFrequency(&rate);
    QueryPerformanceCounter(&t);
    uint64_t f = (uint64_t)rate.QuadPart, n = (uint64_t)t.QuadPart;
    return n / f * 1000000000 + n % f * 1000000000 / f;
}
void kh_sleep(uint32_t us) { Sleep((us + 999) / 1000); }
void kh_no_sigpipe(void) { SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); }

// Locks are named kernel objects here, so this only prefixes their names.
int kh_runtime(char *buf, size_t size) {
    if (size < 5) return -1;
    memcpy(buf, "Local", 5);
    return 5;
}

// ---- Receiver stdin --------------------------------------------------------

// sshd supplies a pipe that cannot be waited on. Read it directly for one-shot
// sessions. The first wait moves reading to a thread, which then owns it.
static struct {
    int started, eof;
    HANDLE ready;
    SRWLOCK lock;
    CONDITION_VARIABLE space;
    size_t at, have;
    char buf[CHUNK * 2];
} input = {.lock = SRWLOCK_INIT, .space = CONDITION_VARIABLE_INIT};

static DWORD WINAPI stdin_main(void *context) {
    (void)context;
    static char buf[CHUNK];
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(h, buf, sizeof buf, &n, NULL)) n = 0;
        AcquireSRWLockExclusive(&input.lock);
        while (n && sizeof input.buf - input.have < n)
            SleepConditionVariableSRW(&input.space, &input.lock, INFINITE, 0);
        size_t end = (input.at + input.have) % sizeof input.buf;
        size_t first = n < sizeof input.buf - end ? n : sizeof input.buf - end;
        memcpy(input.buf + end, buf, first);
        memcpy(input.buf, buf + first, n - first);
        input.have += n;
        if (!n) input.eof = 1;
        SetEvent(input.ready);
        ReleaseSRWLockExclusive(&input.lock);
        if (!n) return 0;
    }
}

static HANDLE stdin_event(void) {
    if (!input.started) {
        input.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
        HANDLE t = input.ready ? CreateThread(NULL, 0, stdin_main, NULL, 0, NULL) : NULL;
        if (!t) return NULL;
        SetThreadPriority(t, THREAD_PRIORITY_HIGHEST);
        CloseHandle(t);
        input.started = 1;
    }
    return input.ready;
}

static int stdin_read(void *buf, size_t size) {
    if (!input.started) {
        DWORD n = 0;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, (DWORD)size, &n, NULL))
            return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
        return (int)n;
    }
    WaitForSingleObject(input.ready, INFINITE);
    AcquireSRWLockExclusive(&input.lock);
    size_t n = input.have < size ? input.have : size;
    size_t first = n < sizeof input.buf - input.at ? n : sizeof input.buf - input.at;
    memcpy(buf, input.buf + input.at, first);
    memcpy((char *)buf + first, input.buf, n - first);
    input.at = (input.at + n) % sizeof input.buf;
    input.have -= n;
    if (!input.have && !input.eof) ResetEvent(input.ready);
    WakeConditionVariable(&input.space);
    ReleaseSRWLockExclusive(&input.lock);
    return (int)n;
}

// ---- SSH stream ------------------------------------------------------------

// Overlapped pipes keep the sender on one thread: no extra wakeups per event.
static void begin_read(struct stream *s) {
    s->have = s->at = 0;
    if (ReadFile(s->in, s->rbuf, CHUNK, NULL, &s->rd) || GetLastError() == ERROR_IO_PENDING) return;
    s->eof = 1;
    SetEvent(s->rd.hEvent);
}

static int stream_read(struct stream *s, void *buf, size_t size) {
    if (s->eof) return 0;
    if (!s->have) {
        DWORD n = 0;
        if (!GetOverlappedResult(s->in, &s->rd, &n, FALSE)) {
            if (GetLastError() == ERROR_IO_INCOMPLETE) return -2;
            s->eof = 1;
            return 0;
        }
        if (!n) { begin_read(s); return -2; }
        s->have = n;
    }
    DWORD n = s->have - s->at;
    if (n > size) n = (DWORD)size;
    memcpy(buf, s->rbuf + s->at, n);
    s->at += n;
    if (s->at == s->have) begin_read(s);
    return (int)n;
}

static int stream_write(struct stream *s, const void *buf, size_t size) {
    DWORD n = 0;
    if (s->broken) return -1;
    if (!GetOverlappedResult(s->out, &s->wr, &n, FALSE)) {
        if (GetLastError() == ERROR_IO_INCOMPLETE) return -2;
        s->broken = 1;
        return -1;
    }
    if (size > CHUNK) size = CHUNK;
    memcpy(s->wbuf, buf, size); // must outlive this call while pending
    if (!WriteFile(s->out, s->wbuf, (DWORD)size, NULL, &s->wr) && GetLastError() != ERROR_IO_PENDING) {
        s->broken = 1;
        return -1;
    }
    return (int)size;
}

static void stream_close(struct stream *s) {
    DWORD n;
    if (s->out && !s->broken) WaitForSingleObject(s->wr.hEvent, 200); // let a final write leave
    if (s->out) { CancelIoEx(s->out, NULL); GetOverlappedResult(s->out, &s->wr, &n, TRUE); CloseHandle(s->out); }
    if (s->in) {
        if (!s->eof) { CancelIoEx(s->in, NULL); GetOverlappedResult(s->in, &s->rd, &n, TRUE); }
        CloseHandle(s->in);
    }
    if (s->rd.hEvent) CloseHandle(s->rd.hEvent);
    if (s->wr.hEvent) CloseHandle(s->wr.hEvent);
    free(s);
}

// Create a one-way pipe. Our end is overlapped, the child's is not.
static int make_pipe(HANDLE *ours, HANDLE *theirs, int reading) {
    static LONG serial;
    WCHAR name[96];
    swprintf(name, 96, L"\\\\.\\pipe\\keyhopper-ssh-%lu-%lu-%llu", GetCurrentProcessId(),
             InterlockedIncrement(&serial), (unsigned long long)kh_now());
    *ours = CreateNamedPipeW(name, (reading ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
                             FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                             PIPE_REJECT_REMOTE_CLIENTS, 1, CHUNK, CHUNK, 0, NULL);
    if (*ours == INVALID_HANDLE_VALUE) { *ours = NULL; return 0; }
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    *theirs = CreateFileW(name, reading ? GENERIC_WRITE : GENERIC_READ, 0, &inherit, OPEN_EXISTING, 0, NULL);
    if (*theirs == INVALID_HANDLE_VALUE) { *theirs = NULL; return 0; }
    return 1;
}

// ---- Child processes -------------------------------------------------------

static struct { int pid; HANDLE h; } children[16];

// Quote one argument as the C runtime parses it back.
static WCHAR *quote(WCHAR *out, const WCHAR *arg) {
    *out++ = '"';
    for (;;) {
        size_t slashes = 0;
        while (*arg == '\\') { arg++; slashes++; }
        if (!*arg || *arg == '"') slashes *= 2;
        while (slashes--) *out++ = '\\';
        if (!*arg) break;
        if (*arg == '"') *out++ = '\\';
        *out++ = *arg++;
    }
    *out++ = '"';
    *out++ = ' ';
    return out;
}

int kh_spawn(const char *args, size_t len, int connected, int *child) {
    if (!len || args[len - 1] || !connected) return -1;
    size_t slot = 0;
    while (slot < 16 && children[slot].h) slot++;
    if (slot == 16) return -1;
    WCHAR *w = wide(args, len), *line = calloc(len * 4 + 16, sizeof *line), *end = line;
    struct stream *s = calloc(1, sizeof *s);
    HANDLE in = NULL, out = NULL, err = NULL;
    LPPROC_THREAD_ATTRIBUTE_LIST list = NULL;
    int fd = -1;
    if (!w || !line || !s) goto done;
    int count = 0;
    for (size_t i = 0; i < len; i++) if (!args[i]) count++;
    for (const WCHAR *a = w; count--; a += wcslen(a) + 1) end = quote(end, a);
    s->rd.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    s->wr.hEvent = CreateEventW(NULL, TRUE, TRUE, NULL);
    if (!s->rd.hEvent || !s->wr.hEvent || !make_pipe(&s->in, &out, 1) || !make_pipe(&s->out, &in, 0)) goto done;
    HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, GetStdHandle(STD_ERROR_HANDLE), self, &err, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
        err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    }
    // Inherit exactly these three handles.
    HANDLE handles[] = {in, out, err};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    list = malloc(bytes);
    if (!list || !InitializeProcThreadAttributeList(list, 1, 0, &bytes)) { free(list); list = NULL; goto done; }
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles, NULL, NULL))
        goto done;
    STARTUPINFOEXW si = {.StartupInfo = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES,
                         .hStdInput = in, .hStdOutput = out, .hStdError = err}, .lpAttributeList = list};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                        NULL, NULL, &si.StartupInfo, &pi)) goto done;
    CloseHandle(pi.hThread);
    children[slot].pid = *child = (int)pi.dwProcessId;
    children[slot].h = pi.hProcess;
    fd = put(STREAM, NULL);
    if (fd < 0) { TerminateProcess(pi.hProcess, 1); goto done; }
    // Mark the idle write as complete, so the first one is accepted.
    s->wr.Internal = 0;
    begin_read(s);
    objects[fd].stream = s;
    s = NULL;
done:
    if (list) { DeleteProcThreadAttributeList(list); free(list); }
    if (in) CloseHandle(in);
    if (out) CloseHandle(out);
    if (err && err != INVALID_HANDLE_VALUE) CloseHandle(err);
    if (s) { s->eof = 1; stream_close(s); }
    free(w);
    free(line);
    return fd;
}

static int child_slot(int pid) {
    for (int i = 0; i < 16; i++) if (children[i].h && children[i].pid == pid) return i;
    return -1;
}

int kh_pidfd(int pid) {
    int i = child_slot(pid);
    HANDLE h, self = GetCurrentProcess();
    if (i < 0 || !DuplicateHandle(self, children[i].h, self, &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -1;
    int fd = put(PROCESS, h);
    if (fd < 0) CloseHandle(h);
    return fd;
}

int kh_wait(int pid, int force) {
    int i = child_slot(pid);
    DWORD code = 1;
    if (i < 0) return -1;
    if (force) TerminateProcess(children[i].h, 1);
    if (WaitForSingleObject(children[i].h, force ? 5000 : 0) != WAIT_OBJECT_0 && !force) return 0;
    GetExitCodeProcess(children[i].h, &code);
    CloseHandle(children[i].h);
    children[i].h = NULL;
    return code ? -1 : 1;
}

// ---- Session control -------------------------------------------------------

static HANDLE stop_event, resume_event;

static BOOL WINAPI on_console(DWORD type) {
    (void)type;
    SetEvent(stop_event);
    return TRUE;
}

int kh_signals(void) {
    stop_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    resume_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!stop_event || !resume_event || !SetConsoleCtrlHandler(on_console, TRUE)) return -1;
    return put(SIGNALS, NULL);
}

// The mapping's existence is the lock. The kernel removes it with its owner.
int kh_toggle(const char *path, size_t len, const char *target, size_t size, int stop) {
    (void)path; (void)len;
    if (size >= 4096) return -1;
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4104, L"Local\\keyhopper-session");
    if (!map) return -1;
    int running = GetLastError() == ERROR_ALREADY_EXISTS, result = -1;
    uint32_t *view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    HANDLE end = CreateEventW(NULL, FALSE, FALSE, L"Local\\keyhopper-stop");
    HANDLE resume = CreateEventW(NULL, FALSE, FALSE, L"Local\\keyhopper-resume");
    if (!view || !end || !resume) goto done;
    if (!running) {
        if (stop) { result = -2; goto done; }
        memcpy(view + 2, target, size);
        view[1] = (uint32_t)size;
        MemoryBarrier();
        view[0] = 1;
        ResetEvent(end);
        ResetEvent(resume);
        HANDLE old = stop_event;
        stop_event = end;
        CloseHandle(old);
        CloseHandle(resume_event);
        resume_event = resume;
        UnmapViewOfFile(view);
        result = put(LOCK, map);
        if (result < 0) CloseHandle(map);
        return result;
    }
    if (!stop && size) {
        for (int i = 0; i < 20 && !view[0]; i++) Sleep(5); // the owner is still writing
        if (view[1] != size || memcmp(view + 2, target, size)) { result = -3; goto done; }
        result = SetEvent(resume) ? -2 : -1;
    } else {
        result = SetEvent(end) ? -2 : -1;
    }
done:
    if (view) UnmapViewOfFile(view);
    if (end) CloseHandle(end);
    if (resume) CloseHandle(resume);
    CloseHandle(map);
    return result;
}

// Ask the previous receiver to clean up, then wait until it has.
int kh_lease(const char *name, size_t len, int *watch) {
    if (!len || len > 128 || memchr(name, '\\', len) || memchr(name, 0, len)) return -1;
    WCHAR *w = wide(name, len), path[200];
    if (!w) return -1;
    swprintf(path, 200, L"Local\\keyhopper-recv-%ls-stop", w);
    HANDLE stop = CreateEventW(NULL, TRUE, FALSE, path);
    swprintf(path, 200, L"Local\\keyhopper-recv-%ls-lease", w);
    HANDLE mutex = CreateMutexW(NULL, FALSE, path);
    free(w);
    DWORD rc = WAIT_TIMEOUT;
    if (stop && mutex) rc = WaitForSingleObject(mutex, 0);
    for (uint64_t until = kh_now() + 350000000; rc == WAIT_TIMEOUT && stop && mutex && kh_now() < until;) {
        SetEvent(stop); // repeat in case another replacement cleared it
        rc = WaitForSingleObject(mutex, 10);
    }
    if (rc == WAIT_OBJECT_0 || rc == WAIT_ABANDONED) {
        ResetEvent(stop);
        int lease = put(LOCK, mutex);
        objects[lease].source = 1; // a mutex
        *watch = put(WATCH, stop);
        return lease;
    }
    if (stop) CloseHandle(stop);
    if (mutex) CloseHandle(mutex);
    return -1;
}

// ---- Sender: capture -------------------------------------------------------

enum { RING = 4096 };
static SRWLOCK hook_lock = SRWLOCK_INIT;
static struct {
    int open, grabbed, lost;
    HANDLE ready;
    unsigned head, count;
    struct event ring[RING];
    uint8_t held[KEY_BYTES], owed[KEY_BYTES];
} dev[2];
static HANDLE hook_thread, hook_started;
static DWORD hook_id;
static int hook_ok, hook_closing;
static int wheel_acc[2];

static void emit(int d, struct event *e, int n) {
    if (!dev[d].open || !n) return;
    e[n++] = (struct event){.type = EV_SYN};
    if (dev[d].count + n > RING) { dev[d].lost = 1; return; }
    for (int i = 0; i < n; i++) dev[d].ring[(dev[d].head + dev[d].count++) % RING] = e[i];
    SetEvent(dev[d].ready);
}

static int draining(void) { return any_bit(dev[0].owed) || any_bit(dev[1].owed); }

// Record one transition. Return whether the local system must not see it.
static int transition(int d, int code, int down) {
    int hide = dev[d].grabbed || get_bit(dev[d].owed, code);
    int repeat = down && get_bit(dev[d].held, code);
    if (!repeat && code) {
        struct event e[2] = {{.type = EV_KEY, .code = (uint16_t)code, .value = down}};
        set_bit(dev[d].held, code, down);
        set_bit(dev[d].owed, code, down && dev[d].grabbed);
        emit(d, e, 1);
        if (!down && hook_closing && !draining()) PostQuitMessage(0);
    }
    return hide;
}

static int from_scan(unsigned scan) {
    for (int i = 0; i < KEYMAP; i++) if (keymap[i].win == scan && scan) return keymap[i].code;
    return 0;
}

static int from_hook(DWORD vk, DWORD scan, int extended) {
    if (vk == VK_NUMLOCK) return KEY_NUMLOCK;
    if (vk == VK_PAUSE || vk == VK_CANCEL) return KEY_PAUSE;
    if (vk == VK_RSHIFT) return 54;
    if (vk == VK_SNAPSHOT) return KEY_SYSRQ;
    unsigned full = (scan & 0xff) | (extended ? 0xe000 : 0);
    int code = from_scan(full);
    // Software and some media keys omit the scan code.
    return code ? code : from_scan(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX));
}

static LRESULT CALLBACK on_key(int action, WPARAM message, LPARAM param) {
    KBDLLHOOKSTRUCT *k = (KBDLLHOOKSTRUCT *)param;
    if (action == HC_ACTION && k->dwExtraInfo != MAGIC) {
        AcquireSRWLockExclusive(&hook_lock);
        int hide;
        if (k->scanCode & 0x200) hide = dev[0].grabbed; // the false Ctrl that precedes AltGr
        else hide = transition(0, from_hook(k->vkCode, k->scanCode, k->flags & LLKHF_EXTENDED),
                               message == WM_KEYDOWN || message == WM_SYSKEYDOWN);
        ReleaseSRWLockExclusive(&hook_lock);
        if (hide) return 1;
    }
    return CallNextHookEx(NULL, action, message, param);
}

static LRESULT CALLBACK on_mouse(int action, WPARAM message, LPARAM param) {
    MSLLHOOKSTRUCT *m = (MSLLHOOKSTRUCT *)param;
    if (action == HC_ACTION && m->dwExtraInfo != MAGIC) {
        struct event e[3];
        int n = 0, hide, high = (short)HIWORD(m->mouseData);
        POINT at;
        AcquireSRWLockExclusive(&hook_lock);
        hide = dev[1].grabbed;
        switch (message) {
        case WM_MOUSEMOVE:
            // A hidden move leaves the cursor in place, so this is the delta.
            if (GetCursorPos(&at)) {
                if (m->pt.x != at.x) e[n++] = (struct event){.type = EV_REL, .code = REL_X, .value = m->pt.x - at.x};
                if (m->pt.y != at.y) e[n++] = (struct event){.type = EV_REL, .code = REL_Y, .value = m->pt.y - at.y};
            }
            if (hide) emit(1, e, n);
            break;
        case WM_MOUSEWHEEL: n = wheel_events(e, &wheel_acc[0], 0, high); if (hide) emit(1, e, n); break;
        case WM_MOUSEHWHEEL: n = wheel_events(e, &wheel_acc[1], 1, high); if (hide) emit(1, e, n); break;
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: hide = transition(1, BTN_L, message == WM_LBUTTONDOWN); break;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: hide = transition(1, BTN_R, message == WM_RBUTTONDOWN); break;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: hide = transition(1, BTN_M, message == WM_MBUTTONDOWN); break;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            hide = transition(1, high == XBUTTON1 ? BTN_SIDE_ : BTN_EXTRA_, message == WM_XBUTTONDOWN); break;
        }
        ReleaseSRWLockExclusive(&hook_lock);
        if (hide) return 1;
    }
    return CallNextHookEx(NULL, action, message, param);
}

// Key state according to the system. Hidden presses never reach it.
static void hardware(int d, uint8_t *bits) {
    static const int buttons[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    memset(bits, 0, KEY_BYTES);
    if (d) {
        for (int i = 0; i < 5; i++) if (GetAsyncKeyState(buttons[i]) & 0x8000) set_bit(bits, BTN_L + i, 1);
        return;
    }
    for (int vk = 8; vk < 255; vk++) {
        // The sided codes that follow already cover these three.
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || !(GetAsyncKeyState(vk) & 0x8000)) continue;
        UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
        // Match the hook's translation. It marks navigation keys as extended.
        int extended = scan >> 8 == 0xe0 || (vk >= VK_PRIOR && vk <= VK_DOWN) || vk == VK_INSERT || vk == VK_DELETE;
        set_bit(bits, from_hook(vk, scan & 0xff, extended), 1);
    }
}

static DWORD WINAPI hook_main(void *context) {
    MSG m;
    PeekMessageW(&m, NULL, WM_USER, WM_USER, PM_NOREMOVE); // create the queue
    HMODULE module = GetModuleHandleW(NULL);
    HHOOK key = SetWindowsHookExW(WH_KEYBOARD_LL, on_key, module, 0);
    HHOOK mouse = context ? SetWindowsHookExW(WH_MOUSE_LL, on_mouse, module, 0) : NULL;
    hook_ok = key && (mouse || !context);
    SetEvent(hook_started);
    while (hook_ok && GetMessageW(&m, NULL, 0, 0) > 0) {}
    if (key) UnhookWindowsHookEx(key);
    if (mouse) UnhookWindowsHookEx(mouse);
    return 0;
}

static int start_hook(void) {
    AcquireSRWLockExclusive(&hook_lock);
    int reuse = hook_thread && (!hook_closing || draining());
    if (reuse) hook_closing = 0; // resumed before the old keys were released
    ReleaseSRWLockExclusive(&hook_lock);
    if (reuse) return 1;
    if (hook_thread) { WaitForSingleObject(hook_thread, INFINITE); CloseHandle(hook_thread); }
    hook_closing = 0;
    for (int d = 0; d < 2; d++) hardware(d, dev[d].held);
    if (!hook_started) hook_started = CreateEventW(NULL, FALSE, FALSE, NULL);
    hook_thread = CreateThread(NULL, 0, hook_main, dev[1].open ? (void *)1 : NULL, 0, &hook_id);
    if (!hook_thread) return 0;
    // Every local event waits for this thread, so keep it responsive.
    SetThreadPriority(hook_thread, THREAD_PRIORITY_TIME_CRITICAL);
    WaitForSingleObject(hook_started, INFINITE);
    if (hook_ok) return 1;
    WaitForSingleObject(hook_thread, INFINITE);
    CloseHandle(hook_thread);
    hook_thread = NULL;
    return 0;
}

int kh_event(const char *name, size_t len) {
    if (len != 6 || memcmp(name, "event", 5) || name[5] < '0' || name[5] > '1') return -1;
    int d = name[5] - '0';
    if (dev[d].open) return -1;
    if (!dev[d].ready) dev[d].ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    int fd = dev[d].ready ? put(SOURCE, dev[d].ready) : -1;
    if (fd < 0) return -1;
    objects[fd].source = d;
    AcquireSRWLockExclusive(&hook_lock);
    dev[d].open = 1;
    dev[d].head = dev[d].count = dev[d].lost = 0;
    ResetEvent(dev[d].ready);
    ReleaseSRWLockExclusive(&hook_lock);
    return fd;
}

static int source_read(int d, void *buf, size_t size) {
    AcquireSRWLockExclusive(&hook_lock);
    unsigned n = (unsigned)(size / sizeof(struct event));
    if (dev[d].lost && dev[d].grabbed && n) {
        // Report lost input like the kernel does. The sender then stops.
        struct event lost = {.type = EV_SYN, .code = 3};
        memcpy(buf, &lost, sizeof lost);
        dev[d].head = dev[d].count = dev[d].lost = 0;
        n = 1;
    } else {
        if (n > dev[d].count) n = dev[d].count;
        for (unsigned i = 0; i < n; i++)
            ((struct event *)buf)[i] = dev[d].ring[(dev[d].head + i) % RING];
        dev[d].head = (dev[d].head + n) % RING;
        dev[d].count -= n;
        if (!dev[d].grabbed) dev[d].lost = 0;
    }
    if (!dev[d].count) ResetEvent(dev[d].ready);
    ReleaseSRWLockExclusive(&hook_lock);
    return n ? (int)(n * sizeof(struct event)) : -2;
}

int kh_query(int fd, int kind, void *buf, size_t n) {
    struct object *o = get(fd, SOURCE);
    if (!o) return -1;
    int d = o->source;
    if (kind == -4) {
        if (n != KEY_BYTES || !start_hook()) return -1;
        uint8_t now[KEY_BYTES];
        hardware(d, now);
        AcquireSRWLockExclusive(&hook_lock);
        // The hook sees a release first. Before a grab, the system state
        // corrects a release that happened while the hook was starting.
        if (!dev[d].grabbed) for (int i = 0; i < KEY_BYTES; i++) dev[d].held[i] &= now[i];
        memcpy(buf, dev[d].held, KEY_BYTES);
        ReleaseSRWLockExclusive(&hook_lock);
        return 0;
    }
    uint8_t keys[KEY_BYTES] = {0};
    for (int i = 0; i < KEYMAP; i++) if (keymap[i].win) set_bit(keys, keymap[i].code, 1);
    return source_query(d, kind, d ? "Windows pointer" : "Windows keyboard", keys, buf, n);
}

int kh_axis(int fd, uint16_t code, int32_t *values, size_t n) {
    (void)fd; (void)code; (void)values; (void)n;
    return -1;
}

int kh_grab(int fd, int on) {
    struct object *o = get(fd, SOURCE);
    if (!o || (on && !start_hook())) return -1;
    AcquireSRWLockExclusive(&hook_lock);
    dev[o->source].grabbed = on;
    ReleaseSRWLockExclusive(&hook_lock);
    return 0;
}

static void source_close(int d) {
    AcquireSRWLockExclusive(&hook_lock);
    dev[d].open = dev[d].grabbed = 0;
    // Remove the hooks once the shortcut's own keys are up again.
    if (!dev[0].open && !dev[1].open && hook_thread && !hook_closing) {
        hook_closing = 1;
        if (!draining()) PostThreadMessageW(hook_id, WM_QUIT, 0, 0);
    }
    ReleaseSRWLockExclusive(&hook_lock);
}

// ---- Receiver: inject ------------------------------------------------------

static SRWLOCK send_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE repeat_changed = CONDITION_VARIABLE_INIT;
static int repeat_code;
static uint64_t repeat_at, repeat_delay, repeat_rate;

static void send_mouse(DWORD flags, int dx, int dy, DWORD data) {
    INPUT i = {.type = INPUT_MOUSE, .mi = {dx, dy, data, flags, 0, MAGIC}};
    SendInput(1, &i, sizeof i);
}

static void send_key(int code, int down) {
    unsigned scan = 0;
    for (int i = 0; i < KEYMAP; i++) if (keymap[i].code == code) scan = keymap[i].win;
    if (!scan) return;
    INPUT i = {.type = INPUT_KEYBOARD, .ki = {.dwExtraInfo = MAGIC, .dwFlags = down ? 0 : KEYEVENTF_KEYUP}};
    // Scan codes follow the active layout. These few need virtual keys.
    WORD vk = code == KEY_PAUSE ? VK_PAUSE : code == KEY_NUMLOCK ? VK_NUMLOCK : code == KEY_SYSRQ ? VK_SNAPSHOT
            : code == 113 ? VK_VOLUME_MUTE : code == 114 ? VK_VOLUME_DOWN : code == 115 ? VK_VOLUME_UP
            : code == 163 ? VK_MEDIA_NEXT_TRACK : code == 164 ? VK_MEDIA_PLAY_PAUSE
            : code == 165 ? VK_MEDIA_PREV_TRACK : code == 166 ? VK_MEDIA_STOP : 0;
    i.ki.wVk = vk;
    i.ki.wScan = scan & 0xff;
    if (!vk) i.ki.dwFlags |= KEYEVENTF_SCANCODE;
    if (scan >> 8) i.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    SendInput(1, &i, sizeof i);
}

// Only hardware keys repeat by themselves. Sleep unless a key is held.
static DWORD WINAPI repeat_main(void *context) {
    (void)context;
    AcquireSRWLockExclusive(&send_lock);
    while (1) {
        if (!repeat_code) { SleepConditionVariableSRW(&repeat_changed, &send_lock, INFINITE, 0); continue; }
        uint64_t now = kh_now();
        if (now < repeat_at) {
            SleepConditionVariableSRW(&repeat_changed, &send_lock, (DWORD)((repeat_at - now) / 1000000 + 1), 0);
            continue;
        }
        send_key(repeat_code, 1);
        repeat_at = now + repeat_rate;
    }
    return 0;
}

static int start_repeat(void) {
    static int started;
    if (started) return 1;
    int delay = 1;
    DWORD speed = 31;
    SystemParametersInfoW(SPI_GETKEYBOARDDELAY, 0, &delay, 0);
    SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &speed, 0);
    repeat_delay = (uint64_t)(delay + 1) * 250000000;
    repeat_rate = (uint64_t)(1e9 / (2.5 + speed * 27.5 / 31)); // 2.5 to 30 per second
    HANDLE t = CreateThread(NULL, 0, repeat_main, NULL, 0, NULL);
    if (!t) return 0;
    CloseHandle(t);
    return started = 1;
}

static void out_key(int code, int down) {
    send_key(code, down);
    if (down && repeats(code)) {
        repeat_code = code;
        repeat_at = kh_now() + repeat_delay;
        WakeConditionVariable(&repeat_changed);
    } else if (!down && repeat_code == code) {
        repeat_code = 0;
    }
}

static void out_button(int button, int down) {
    static const DWORD flags[] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN,
                                  MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
    DWORD f = flags[button];
    send_mouse(down ? f : f << 1, 0, 0, button == 3 ? XBUTTON1 : button == 4 ? XBUTTON2 : 0);
}

// Windows applies the receiver's pointer speed to relative motion.
static void out_move(double dx, double dy) {
    static double rx, ry;
    rx += dx; ry += dy;
    int ix = (int)rx, iy = (int)ry;
    rx -= ix; ry -= iy;
    if (ix || iy) send_mouse(MOUSEEVENTF_MOVE, ix, iy, 0);
}

static void out_scroll(double vertical, double horizontal, int touch) {
    static double rest[2];
    (void)touch;
    rest[0] += vertical; rest[1] += horizontal;
    int v = (int)rest[0], h = (int)rest[1];
    rest[0] -= v; rest[1] -= h;
    if (v) send_mouse(MOUSEEVENTF_WHEEL, 0, 0, (DWORD)v);
    if (h) send_mouse(MOUSEEVENTF_HWHEEL, 0, 0, (DWORD)h);
}

static int inject(struct sink *s, const void *buf, size_t size) {
    AcquireSRWLockExclusive(&send_lock);
    int n = sink_write(s, kh_now(), buf, size);
    ReleaseSRWLockExclusive(&send_lock);
    return n;
}

static void release_sink(struct sink *s) {
    AcquireSRWLockExclusive(&send_lock);
    sink_release(s, kh_now());
    ReleaseSRWLockExclusive(&send_lock);
}

// ---- Input agent -----------------------------------------------------------

// Windows runs sshd in session 0, which cannot reach the desktop. A process in
// the signed-in session injects for it. The pipe admits only the same user.

struct setup { int32_t hires, touch; struct axis ax, ay; };

#ifdef KH_TEST
static int test_remote;
#endif
static int on_desktop(void) {
#ifdef KH_TEST
    if (test_remote) return 0;
#endif
    USEROBJECTFLAGS f = {0};
    DWORD n;
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &f, sizeof f, &n) && (f.dwFlags & WSF_VISIBLE);
}

// Return the user's SID in an allocation, and its text when asked.
static PSID user_sid(void **memory, WCHAR **text) {
    HANDLE token;
    DWORD n = 0;
    TOKEN_USER *user = NULL;
    *memory = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return NULL;
    GetTokenInformation(token, TokenUser, NULL, 0, &n);
    user = malloc(n);
    int ok = user && GetTokenInformation(token, TokenUser, user, n, &n) &&
             (!text || ConvertSidToStringSidW(user->User.Sid, text));
    CloseHandle(token);
    if (!ok) { free(user); return NULL; }
    *memory = user;
    return user->User.Sid;
}

static int agent_name(WCHAR *name, size_t size, WCHAR *sddl, size_t room) {
    void *memory;
    WCHAR *sid;
    if (!user_sid(&memory, &sid)) return 0;
    swprintf(name, size, L"\\\\.\\pipe\\keyhopper-input-%ls", sid);
    if (sddl) swprintf(sddl, room, L"O:%lsD:P(A;;GA;;;%ls)", sid, sid);
    LocalFree(sid);
    free(memory);
    return 1;
}

static int read_all(HANDLE h, void *buf, DWORD size) {
    for (DWORD at = 0, n; at < size; at += n)
        if (!ReadFile(h, (char *)buf + at, size - at, &n, NULL) || !n) return 0;
    return 1;
}

static DWORD WINAPI agent_client(void *h) {
    struct setup setup;
    struct sink sink;
    struct event events[64];
    DWORD n, have = 0;
    sink_init(&sink);
    if (read_all(h, &setup, sizeof setup)) {
        sink.hires = setup.hires; sink.touch = setup.touch;
        sink.ax = setup.ax; sink.ay = setup.ay;
        WriteFile(h, "K", 1, &n, NULL);
        while (ReadFile(h, (char *)events + have, sizeof events - have, &n, NULL) && n) {
            have += n;
            DWORD whole = have / sizeof *events * sizeof *events;
            if (whole) inject(&sink, events, whole);
            have -= whole;
            memmove(events, (char *)events + whole, have);
        }
        release_sink(&sink); // also when sshd was killed
    }
    CloseHandle(h);
    return 0;
}

int kh_agent(void) {
    WCHAR name[300], sddl[500];
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, FALSE};
    if (!on_desktop() || !agent_name(name, 300, sddl, 500) || !start_repeat() ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
        return -1;
    DWORD first = FILE_FLAG_FIRST_PIPE_INSTANCE;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (;;) {
        HANDLE next = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | first, PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES, CHUNK, CHUNK, 0, &sa);
        if (next == INVALID_HANDLE_VALUE) {
            if (first) return -1; // another agent serves this user
            Sleep(100);
            continue;
        }
        if (first) FreeConsole();
        first = 0;
        // Listen again before serving, so clients always find the pipe.
        if (pipe != INVALID_HANDLE_VALUE) {
            HANDLE t = CreateThread(NULL, 0, agent_client, pipe, 0, NULL);
            if (t) { SetThreadPriority(t, THREAD_PRIORITY_HIGHEST); CloseHandle(t); }
            else CloseHandle(pipe);
        }
        pipe = next;
        if (!ConnectNamedPipe(pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
    }
}

static HANDLE agent_connect(void) {
    WCHAR name[300];
    void *memory;
    PSID owner = NULL, self;
    PSECURITY_DESCRIPTOR sd = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!agent_name(name, 300, NULL, 0)) return NULL;
    for (int i = 0; i < 20; i++) {
        h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
        WaitNamedPipeW(name, 100);
    }
    if (h == INVALID_HANDLE_VALUE) return NULL;
    // Never type into a pipe that another account created under this name.
    int ok = 0;
    if ((self = user_sid(&memory, NULL))) {
        ok = !GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) &&
             owner && EqualSid(owner, self);
        if (sd) LocalFree(sd);
        free(memory);
    }
    if (ok) return h;
    CloseHandle(h);
    return NULL;
}

int kh_uinput(void) {
    HANDLE pipe = NULL;
    int remote = !on_desktop();
    if (remote && !(pipe = agent_connect())) return -1;
    int fd = put(SINK, pipe);
    if (fd < 0) { if (pipe) CloseHandle(pipe); return -1; }
    objects[fd].remote = remote;
    sink_init(&objects[fd].sink);
    return fd;
}
int kh_bit(int fd, int kind, uint16_t code) {
    struct object *o = get(fd, SINK);
    return o ? sink_bit(&o->sink, kind, code) : -1;
}
int kh_set_axis(int fd, uint16_t code, const int32_t *v, size_t n) {
    struct object *o = get(fd, SINK);
    return o ? sink_axis(&o->sink, code, v, n) : -1;
}
int kh_create(int fd, const char *name, size_t len, const uint16_t *id, size_t n) {
    (void)name; (void)len; (void)id; (void)n;
    struct object *o = get(fd, SINK);
    if (!o) return -1;
    if (!o->remote) return start_repeat() ? 0 : -1;
    struct setup setup = {o->sink.hires, o->sink.touch, o->sink.ax, o->sink.ay};
    DWORD done;
    char ack;
    return WriteFile(o->h, &setup, sizeof setup, &done, NULL) && read_all(o->h, &ack, 1) && ack == 'K' ? 0 : -1;
}

// ---- Descriptor operations -------------------------------------------------

int kh_read(int fd, void *buf, size_t size) {
    struct object *o;
    if (fd == 0) return stdin_read(buf, size);
    if ((o = get(fd, STREAM))) return stream_read(o->stream, buf, size);
    if ((o = get(fd, SOURCE))) return source_read(o->source, buf, size);
    return -1;
}

int kh_write(int fd, const void *buf, size_t size) {
    struct object *o = NULL;
    DWORD n = 0;
    if ((o = get(fd, STREAM))) return stream_write(o->stream, buf, size);
    if ((o = get(fd, SINK)) && !o->remote) return inject(&o->sink, buf, size);
    HANDLE h = o ? o->h : fd == 1 ? GetStdHandle(STD_OUTPUT_HANDLE) : NULL;
    return h && WriteFile(h, buf, (DWORD)size, &n, NULL) ? (int)n : -1;
}

void kh_close(int fd) {
    if (fd < FIRST || fd >= OBJECTS) return;
    struct object *o = &objects[fd];
    switch (o->kind) {
    case STREAM: stream_close(o->stream); break;
    case SOURCE: source_close(o->source); break;
    case SINK: if (o->remote) CloseHandle(o->h); else release_sink(&o->sink); break;
    case LOCK: if (o->source) ReleaseMutex(o->h); CloseHandle(o->h); break;
    case PROCESS: case WATCH: CloseHandle(o->h); break;
    default: break;
    }
    o->kind = FREE;
}
void kh_destroy(int fd) { kh_close(fd); }

// Slot zero is SSH or stdin. Return readable and writable bits like poll().
int kh_poll(const int *fds, size_t count, unsigned char *ready, size_t n, int signals, int writing, int timeout) {
    HANDLE h[MAXIMUM_WAIT_OBJECTS];
    int slot[MAXIMUM_WAIT_OBJECTS];
    DWORD used = 0;
    if (count != n || count + 3 > MAXIMUM_WAIT_OBJECTS) return -1;
    if (signals >= 0) { h[used++] = stop_event; h[used++] = resume_event; }
    DWORD base = used;
    for (size_t i = 0; i < count; i++) {
        ready[i] = 0;
        if (fds[i] < 0) continue;
        struct object *o = fds[i] >= FIRST && fds[i] < OBJECTS ? &objects[fds[i]] : NULL;
        HANDLE e = fds[i] == 0 ? stdin_event() : !o ? NULL : o->kind == STREAM ? o->stream->rd.hEvent : o->h;
        if (!e) return -1;
        slot[used] = (int)i; h[used++] = e;
        if (!i && writing && o && o->kind == STREAM) { slot[used] = -1; h[used++] = o->stream->wr.hEvent; }
    }
    DWORD rc = WaitForMultipleObjects(used, h, FALSE, timeout < 0 ? INFINITE : (DWORD)timeout);
    if (rc == WAIT_TIMEOUT) return 0;
    if (rc >= used) return -1;
    if (base && rc == 0) return -2;
    if (base && rc == 1) return -3;
    int found = 0;
    for (DWORD i = base; i < used; i++) {
        if (WaitForSingleObject(h[i], 0) != WAIT_OBJECT_0) continue;
        if (slot[i] < 0) ready[0] |= 2; else ready[slot[i]] |= 1;
        found++;
    }
    return found;
}

// ---- Notifications ---------------------------------------------------------

static NOTIFYICONDATAW icon;
static uint64_t notified;

// The tray icon stays for the life of the session.
int kh_notify(const char *text, size_t len, int critical) {
    WCHAR *w = wide(text, len);
    if (!w) return -1;
    int first = !icon.cbSize;
    if (first) {
        icon.cbSize = sizeof icon;
        icon.hWnd = CreateWindowExW(0, L"STATIC", L"keyhopper", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
        icon.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
        wcscpy(icon.szTip, L"keyhopper");
        wcscpy(icon.szInfoTitle, L"keyhopper");
    }
    icon.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
    icon.dwInfoFlags = (critical ? NIIF_ERROR : NIIF_INFO) | NIIF_NOSOUND;
    wcsncpy(icon.szInfo, w, 255);
    free(w);
    notified = kh_now();
    return Shell_NotifyIconW(first ? NIM_ADD : NIM_MODIFY, &icon) ? 0 : -1;
}

void kh_finish(void) {
    if (hook_thread) {
        WaitForSingleObject(hook_thread, 1000);
        CloseHandle(hook_thread);
        hook_thread = NULL;
    }
    if (!icon.cbSize) return;
    // Removing the icon also removes its message. Leave time to read it.
    uint64_t age = (kh_now() - notified) / 1000000;
    if (age < 2000) Sleep((DWORD)(2000 - age));
    Shell_NotifyIconW(NIM_DELETE, &icon);
}
