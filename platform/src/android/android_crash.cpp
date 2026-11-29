/*
 * Android crash and log capture, for users who only have the phone.
 *
 * MayhemActivity sets MAYHEM_LOG_DIR (the app's external files folder) before
 * libmain.so is loaded. As early as possible during the library load this file:
 *   - sends stdout/stderr to MAYHEM_LOG_DIR/mayhem-log.txt (the host and the
 *     firmware port report everything on stderr; Android discards it),
 *   - installs handlers for fatal signals that write MAYHEM_LOG_DIR/crash.txt:
 *     signal, fault address, thread name and a backtrace with library offsets
 *     and exported symbol names, then hand the signal on to Android's own
 *     handler (so the normal crash report in logcat still happens).
 * On the next start MayhemActivity shows crash.txt (and the end of the log) in
 * a dialog that can be copied.
 *
 * The handler only uses write(2)-style output into a static buffer.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <unwind.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

char g_crash_path[512];
struct sigaction g_old[32];
constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};

/* ---- tiny async-signal-safe formatting ---------------------------------- */

struct Out {
    char buf[16384];
    size_t len{0};
    void str(const char* s) {
        while (s && *s && len < sizeof(buf) - 1) buf[len++] = *s++;
    }
    void hex(uintptr_t v) {
        char t[2 + 16];
        int n = 0;
        do {
            t[n++] = "0123456789abcdef"[v & 0xf];
            v >>= 4;
        } while (v && n < 16);
        str("0x");
        while (n > 0 && len < sizeof(buf) - 1) buf[len++] = t[--n];
    }
    void dec(long v) {
        char t[24];
        int n = 0;
        bool neg = v < 0;
        unsigned long u = neg ? -static_cast<unsigned long>(v) : static_cast<unsigned long>(v);
        do {
            t[n++] = static_cast<char>('0' + u % 10);
            u /= 10;
        } while (u && n < 22);
        if (neg) t[n++] = '-';
        while (n > 0 && len < sizeof(buf) - 1) buf[len++] = t[--n];
    }
};

Out g_out;

const char* signame(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS: return "SIGBUS";
        case SIGILL: return "SIGILL";
        case SIGFPE: return "SIGFPE";
        case SIGABRT: return "SIGABRT";
        case SIGTRAP: return "SIGTRAP";
        default: return "signal";
    }
}

struct Frames {
    uintptr_t pc[48];
    int n{0};
};

_Unwind_Reason_Code unwind_cb(_Unwind_Context* ctx, void* arg) {
    auto* f = static_cast<Frames*>(arg);
    const uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc != 0 && f->n < 48) f->pc[f->n++] = pc;
    return f->n < 48 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void handler(int sig, siginfo_t* info, void* uctx) {
    Out& o = g_out;
    o.len = 0;
    o.str("Mayhem Port crash\nsignal: ");
    o.str(signame(sig));
    o.str(" (");
    o.dec(sig);
    o.str("), code ");
    o.dec(info ? info->si_code : 0);
    o.str(", fault address ");
    o.hex(info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0);
    char tname[32] = {0};
    prctl(PR_GET_NAME, tname, 0, 0, 0);
    o.str("\nthread: ");
    o.str(tname);
    o.str("\nbacktrace:\n");

    Frames frames;
    _Unwind_Backtrace(unwind_cb, &frames);
    for (int i = 0; i < frames.n; ++i) {
        Dl_info di{};
        o.str("  #");
        o.dec(i);
        o.str(" pc ");
        if (dladdr(reinterpret_cast<void*>(frames.pc[i]), &di) && di.dli_fname) {
            o.hex(frames.pc[i] - reinterpret_cast<uintptr_t>(di.dli_fbase));
            o.str(" ");
            const char* base = std::strrchr(di.dli_fname, '/');
            o.str(base ? base + 1 : di.dli_fname);
            if (di.dli_sname) {
                o.str(" (");
                o.str(di.dli_sname);
                o.str("+");
                o.hex(frames.pc[i] - reinterpret_cast<uintptr_t>(di.dli_saddr));
                o.str(")");
            }
        } else {
            o.hex(frames.pc[i]);
        }
        o.str("\n");
    }

    if (g_crash_path[0]) {
        const int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            (void)!write(fd, o.buf, o.len);
            close(fd);
        }
    }
    (void)!write(STDERR_FILENO, o.buf, o.len);
    __android_log_write(ANDROID_LOG_FATAL, "mayhem", o.buf);

    /* Hand over to the previous (Android) handler: restore it and return, so
     * the faulting instruction (or abort()'s re-raise) runs into it. */
    sigaction(sig, &g_old[sig], nullptr);
    (void)uctx;
}

__attribute__((constructor(100))) void install() {
    const char* dir = std::getenv("MAYHEM_LOG_DIR");
    if (dir == nullptr || *dir == '\0') return;

    const size_t n = std::strlen(dir);
    if (n + 16 >= sizeof(g_crash_path)) return;
    std::memcpy(g_crash_path, dir, n);
    std::memcpy(g_crash_path + n, "/crash.txt", 11);

    char log_path[512];
    std::memcpy(log_path, dir, n);
    std::memcpy(log_path + n, "/mayhem-log.txt", 16);
    const int fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
    }

    struct sigaction sa {};
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : kSignals) sigaction(sig, &sa, &g_old[sig]);
}

}  // namespace
