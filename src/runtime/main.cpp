// Twin Snakes Recomp: boots the recompiled game.
//
//   mgs_snakes.exe [--disc <GGSEA4.iso>] [--trace] [--import-dolphin[=saves,textures,codes]]
//
// Environment: R2_IO_LOG=1 (every hardware register access), R2_DVD_LOG=1, R2_DSP_LOG=1,
// R2_ARAM_LOG=1, R2_TRACE=1 (record guest function entries; ring dumped on fatal errors).
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <dbghelp.h>
#else
#include <cxxabi.h>
#include <dirent.h>
#ifdef __ANDROID__
// Android: SDL's Java activity loads libmain.so and calls SDL_main (main below, renamed)
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <unwind.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_system.h>
#else
#include <execinfo.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <pthread.h>
#include <cstdint>
static long gettid() {  // (macOS has no gettid: the thread's system-wide id)
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return long(id);
}
#endif
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <climits>
#include <ctime>
#endif

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_messagebox.h>

#include <algorithm>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <exception>
#include <filesystem>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "gfx/gx_bridge.h"
#include "hw/gx_fifo.h"
#include "mods.h"
#include "achievements.h"
#include "cpu_speed.h"
#ifdef __ANDROID__
#include "android_performance.h"
#endif
#include "discord.h"
#include "runtime.h"
#include "update.h"
#include "settings.h"
#include "../common/disc_image.h"
#include "hw/ax_dsp.h"
#include "log_writer.h"
#include "sysinfo.h"
#include "hw/musyx_dsp.h"
#include "savestate.h"
#include "save_sync.h"
#include "table.h"
#include "code_patch.h"
#include "file_mods.h"

#if !defined(_WIN32)
// This program's file (Linux: /proc/self/exe; macOS: the loader's, inside Twin Snakes Recomp.app;
// Android: libmain.so, the process itself being the system's app_process)
static std::string selfExe() {
#if defined(__ANDROID__)
    Dl_info info{};
    return dladdr(reinterpret_cast<void*>(&selfExe), &info) && info.dli_fname ? info.dli_fname : "";
#elif defined(__APPLE__)
    char buf[PATH_MAX];
    uint32_t size = sizeof buf;
    if (_NSGetExecutablePath(buf, &size) != 0) return {};
    char real[PATH_MAX];
    return realpath(buf, real) ? real : buf;
#else
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, size_t(n)) : std::string();
#endif
}
#endif

namespace rt {
void logf(const char* tag, const char* fmt, ...);

// HDR on Vulkan (Linux, the Steam Deck; Windows when Vulkan is used): the port's own Vulkan layer
// (src/vk_hdr_layer, its manifest tsr_hdr_layer.json next to the program) gives Dawn's swap chain
// the HDR color space. The Vulkan loader is pointed at it before Dawn creates its instance, as an
// implicit layer enabled by TSR_HDR_LAYER=1 in this process only (VK_ADD_IMPLICIT_LAYER_PATH: the
// program's folder). Implicit, and found first: it has to sit above gamescope's WSI layer (also
// implicit), which offers the HDR formats - as an explicit layer it sat below and never saw them.
// R2_NO_HDR_LAYER=1 leaves it out.
static void vkHdrLayerSetup() {
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    if (getenv("R2_NO_HDR_LAYER") && *getenv("R2_NO_HDR_LAYER") == '1') return;
    namespace fs = std::filesystem;
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    const fs::path dir = fs::path(std::wstring(buf, n)).parent_path();
    const char sep = ';';
#else
    const fs::path dir = fs::path(selfExe()).parent_path();
    const char sep = ':';
#endif
    std::error_code ec;
    if (!fs::exists(dir / "tsr_hdr_layer.json", ec)) return;
    const std::u8string u8 = dir.u8string();
    const std::string d(u8.begin(), u8.end());
    const auto append = [&](const char* name, const std::string& value) {
        const char* old = getenv(name);
        const std::string v = old && *old ? std::string(old) + sep + value : value;
#ifdef _WIN32
        _putenv_s(name, v.c_str());
#else
        setenv(name, v.c_str(), 1);
#endif
    };
    append("VK_ADD_IMPLICIT_LAYER_PATH", d);
#ifdef _WIN32
    _putenv_s("TSR_HDR_LAYER", "1");
#else
    setenv("TSR_HDR_LAYER", "1", 1);
#endif
#endif
}

// --- logging ----------------------------------------------------------------------------
static std::mutex s_logMu;
static u64 s_t0Tb = 0;

void logf(const char* tag, const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard lk(s_logMu);
    const double t = double(tbNow() - s_t0Tb) / double(kTbClock);
    fprintf(stderr, "[%9.3f %-6s] %s\n", t, tag, buf);
    fflush(stderr);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "TwinSnakesRecomp", "[%9.3f %-6s] %s", t, tag, buf);  // (adb logcat)
#endif
}

void fatal(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n[%9.3f] FATAL: %s\n", double(tbNow() - s_t0Tb) / double(kTbClock), buf);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_FATAL, "TwinSnakesRecomp", "FATAL: %s", buf);
#endif
    fprintf(stderr, "%s", guestBacktrace().c_str());
    if (g_trace) {
        fprintf(stderr, "recent guest functions (oldest first):\n");
        printTraceRing(stderr, 40);
    }
    fflush(stderr);
    quit(1);
}

// Ends the process at once. ExitProcess runs DLL teardown (Dawn/D3D12, SDL) while other host
// threads may hold locks, which can leave a dead, unclosable window behind.
void quit(int code) {
    fflush(stdout);
    rt::cpuspeed::restore(false);  // (SteamOS: the CPU governor found at start)
    if (code == 0) rt::gfx::msaaCheckCleanExit();  // (issue #14: no freeze at the game's first pictures)
    if (logw::active()) logw::finish(code);  // the last line ("exit <code> after h:mm:ss"), all of it in the file
    fflush(stderr);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), UINT(code));
#else
    _exit(code);  // (the same reason: no atexit teardown of Dawn / SDL)
#endif
}

#ifndef _WIN32
// Linux: main() keeps its arguments for a restart (the same program image, the same process)
static char** s_argv = nullptr;
#endif

static std::string s_restartProgram;  // an update put a new program in place: restart into it
void setRestartProgram(const std::string& path) { s_restartProgram = path; }

#ifdef __ANDROID__
// Android: static methods of the activity (android/java/io/github/gminustwo/mgssnakes/TwinSnakesRecompActivity.java), called on
// this thread (SDL attaches it to the Java VM).
namespace android {
struct Call {
    JNIEnv* env = nullptr;
    jclass cls = nullptr;
    jmethodID m = nullptr;
    Call(const char* name, const char* sig) {
        env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        jobject act = static_cast<jobject>(SDL_GetAndroidActivity());
        if (!env || !act) return;
        cls = env->GetObjectClass(act);
        env->DeleteLocalRef(act);
        if (cls) m = env->GetStaticMethodID(cls, name, sig);
        if (!m) {
            env->ExceptionClear();
            logf("main", "Android: the activity has no method %s %s", name, sig);
        }
    }
    ~Call() {
        if (env && env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (env && cls) env->DeleteLocalRef(cls);
    }
    std::string str(jstring s) {
        if (!s) return {};
        const char* c = env->GetStringUTFChars(s, nullptr);
        std::string r = c ? c : "";
        if (c) env->ReleaseStringUTFChars(s, c);
        env->DeleteLocalRef(s);
        return r;
    }
};
// (each on the SDL thread's own stack: the menu calls them on a guest fiber, threads.cpp callOnHostStack)
std::string callString(const char* name) {
    std::string r;
    onHostStack([&] {
        Call c(name, "()Ljava/lang/String;");
        if (c.m) r = c.str(static_cast<jstring>(c.env->CallStaticObjectMethod(c.cls, c.m)));
    });
    return r;
}
int callIntWithString(const char* name, const std::string& arg) {
    int r = -1;
    onHostStack([&] {
        Call c(name, "(Ljava/lang/String;)I");
        if (!c.m) return;
        jstring a = c.env->NewStringUTF(arg.c_str());
        const int v = c.env->CallStaticIntMethod(c.cls, c.m, a);
        c.env->DeleteLocalRef(a);
        r = c.env->ExceptionCheck() ? -1 : v;
    });
    return r;
}
void callVoidWithString(const char* name, const std::string& arg) {
    onHostStack([&] {
        Call c(name, "(Ljava/lang/String;)V");
        if (!c.m) return;
        jstring a = c.env->NewStringUTF(arg.c_str());
        c.env->CallStaticVoidMethod(c.cls, c.m, a);
        c.env->DeleteLocalRef(a);
    });
}
bool callVoid(const char* name) {
    bool ok = false;
    onHostStack([&] {
        Call c(name, "()V");
        if (!c.m) return;
        c.env->CallStaticVoidMethod(c.cls, c.m);
        ok = !c.env->ExceptionCheck();
    });
    return ok;
}

std::string pickDocument() { return callString("pickDisc"); }
std::string openDocument(const std::string& uri) {
    const int fd = uri.empty() ? -1 : callIntWithString("openUriFd", uri);
    return fd >= 0 ? "fd:" + std::to_string(fd) : std::string();
}
void rememberDisc(int number, const std::string& uri) {
    callVoidWithString(number == 1 ? "saveDisc2Uri" : "saveDiscUri", uri);
    logf("disc", "disc %d remembered: %s", number + 1, uri.c_str());
}
}  // namespace android
#endif

void quitToDesktop() {
#ifdef __ANDROID__
    diagPause(true);        // write a partial gameplay window before the session log closes
#endif
    state::finishWrites();  // a save state still being written
    cardFlushNow();         // (written once a retrace: the last one's writes may be pending)
    rt::savesync::finish();  // and up to the save server, if one is set up (a few seconds at most)
    quit(0);
}

// After a save import: the game read its save at boot, so a new instance (same program, same
// arguments, same working folder) takes over and this one quits.
void restartGame(bool toLauncher) {
    // the new instance: straight into the game (a reset, a save import) or to the launcher
#ifdef _WIN32
    _putenv(toLauncher ? "R2_LAUNCHER=1" : "R2_LAUNCHER=0");
#else
    setenv("R2_LAUNCHER", toLauncher ? "1" : "0", 1);
#endif
#if defined(__ANDROID__)
    // Android: a small activity in a process of its own ends this one and starts the game
    // again (RestartActivity.java); this thread waits for the end.
    logf("main", "restarting");
    fflush(stderr);
    if (!android::callVoid("restartApp")) {
        logf("main", "restart failed");
        return;
    }
    std::this_thread::sleep_for(std::chrono::seconds(10));
    quit(0);
#elif !defined(_WIN32)
    // Linux: the process replaces itself (same PID: Steam, gamescope and an AppImage's mount
    // stay with it). Its other threads and windows go with the old image.
    logf("main", "restarting");
    fflush(stderr);
    // The new image would inherit every descriptor not marked close-on-exec: the window
    // system's socket (the old window would stay until the new process ends), the GPU's and
    // input devices. Those close; pipes stay (an AppImage's runtime keeps its mount alive
    // through one), and so do files (the log).
    if (DIR* d = opendir("/proc/self/fd")) {
        std::vector<int> close;
        while (dirent* e = readdir(d)) {
            const int fd = atoi(e->d_name);
            if (fd <= 2 || fd == dirfd(d)) continue;
            char target[256];
            const ssize_t n = readlinkat(dirfd(d), e->d_name, target, sizeof target - 1);
            if (n <= 0) continue;
            target[n] = 0;
            if (!strncmp(target, "socket:", 7) || !strncmp(target, "/dev/", 5)) close.push_back(fd);
        }
        closedir(d);
        for (int fd : close) ::close(fd);
    }
    rt::cpuspeed::restore(true);  // (the new image gives the CPU governor back when it quits)
    if (s_argv && !s_restartProgram.empty()) {  // (an updated AppImage: the new file, not this mount)
        std::vector<char*> args;
        args.push_back(const_cast<char*>(s_restartProgram.c_str()));
        for (char** a = s_argv + 1; *a; a++) args.push_back(*a);
        args.push_back(nullptr);
        execv(s_restartProgram.c_str(), args.data());
    }
    if (s_argv) execv(selfExe().c_str(), s_argv);
    logf("main", "restart failed (errno %d)", errno);
    return;
#else
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    if (!s_restartProgram.empty())  // (an update: the new mgs_snakes.exe; this one is now mgs_snakes.exe.old)
        MultiByteToWideChar(CP_UTF8, 0, s_restartProgram.c_str(), -1, exe, MAX_PATH);
    std::wstring cmd = GetCommandLineW();
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        logf("main", "restart failed (error %lu)", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    logf("main", "restarting");
    quit(0);
#endif
}

// The menu's reset, like the console's reset button: the game starts over from the boot screen
// in a new instance (as after a save import); the memory card's last writes and a save state
// still being written reach their files first.
void resetGame(bool toLauncher) {
    state::finishWrites();
    cardFlushNow();
    restartGame(toLauncher);
}

#ifndef _WIN32
#ifdef __ANDROID__
// Android: the host call stack through the unwinder, names from the libraries' dynamic symbol
// tables (dladdr), demangled; offsets into each library for addr2line / ndk-stack.
void printHostStack(FILE* f, int skip) {
    struct Walk {
        void** cur;
        void** end;
    };
    void* frames[48];
    Walk w{frames, frames + 48};
    _Unwind_Backtrace(
        [](_Unwind_Context* ctx, void* arg) -> _Unwind_Reason_Code {
            auto* s = static_cast<Walk*>(arg);
            const uintptr_t pc = _Unwind_GetIP(ctx);
            if (pc) {
                if (s->cur == s->end) return _URC_END_OF_STACK;
                *s->cur++ = reinterpret_cast<void*>(pc);
            }
            return _URC_NO_REASON;
        },
        &w);
    const int n = int(w.cur - frames);
    fprintf(f, "host call stack (thread %ld):\n", long(gettid()));
    for (int i = skip + 1; i < n; i++) {
        Dl_info di{};
        const uintptr_t pc = uintptr_t(frames[i]);
        if (!dladdr(frames[i], &di) || !di.dli_fname) {
            fprintf(f, "  %p\n", frames[i]);
            continue;
        }
        std::string name = di.dli_sname ? di.dli_sname : "?";
        int status = 0;
        if (char* dm = di.dli_sname ? abi::__cxa_demangle(di.dli_sname, nullptr, nullptr, &status) : nullptr) {
            if (status == 0) name = dm;
            free(dm);
        }
        const char* lib = strrchr(di.dli_fname, '/');
        fprintf(f, "  %s+0x%lx (%s+0x%lx)\n", name.c_str(), (unsigned long)(pc - uintptr_t(di.dli_saddr)),
                lib ? lib + 1 : di.dli_fname, (unsigned long)(pc - uintptr_t(di.dli_fbase)));
        __android_log_print(ANDROID_LOG_ERROR, "TwinSnakesRecomp", "  %s+0x%lx (%s+0x%lx)", name.c_str(),
                            (unsigned long)(pc - uintptr_t(di.dli_saddr)), lib ? lib + 1 : di.dli_fname,
                            (unsigned long)(pc - uintptr_t(di.dli_fbase)));
    }
}
#else
// Linux: the host call stack through the C library's backtrace (names from the exe's dynamic
// symbol table: linked with -rdynamic), demangled. macOS: the same, from the image's symbols.
void printHostStack(FILE* f, int skip) {
    void* frames[48];
    const int n = backtrace(frames, 48);
    char** names = backtrace_symbols(frames, n);
    fprintf(f, "host call stack (thread %ld):\n", long(gettid()));
    for (int i = skip + 1; i < n; i++) {
        std::string line = names ? names[i] : "?";
#ifdef __APPLE__
        // "3   Twin Snakes Recomp   0x0000000100c0f5e4 _ZN2rt3fooEv + 52": the name between the address and " + "
        const size_t addr = line.find(" 0x"), open = addr == std::string::npos ? addr : line.find(' ', addr + 1),
                     plus = line.rfind(" + ");
#else
        // "exe(_ZN2rt3fooEv+0x12) [0x...]": demangle the name between '(' and '+'
        const size_t open = line.find('('), plus = line.find('+', open);
#endif
        if (open != std::string::npos && plus != std::string::npos && plus > open + 1) {
            int status = 0;
            char* dm = abi::__cxa_demangle(line.substr(open + 1, plus - open - 1).c_str(), nullptr, nullptr, &status);
            if (dm && status == 0) line = line.substr(0, open + 1) + dm + line.substr(plus);
            free(dm);
        }
        fprintf(f, "  %s\n", line.c_str());
    }
    free(names);
}
#endif

#ifdef __ANDROID__
// Android crash reports. The unwinder cannot be trusted on a guest fiber's stack (it faulted
// there), so: the interrupted pc and lr from the signal frame, then the frame-pointer chain read
// with process_vm_readv (a bad pointer is an error, not another fault). Then this process's own
// logcat lines: abort()'s reason (the allocator, FORTIFY, ART, the C++ library) is written
// there and nowhere else.
static bool safeRead(uintptr_t a, void* out, size_t n) {
    iovec local{out, n}, remote{reinterpret_cast<void*>(a), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == ssize_t(n);
}
static void printAddr(FILE* f, const char* what, uintptr_t pc) {
    Dl_info di{};
    if (pc && dladdr(reinterpret_cast<void*>(pc), &di) && di.dli_fname) {
        const char* lib = strrchr(di.dli_fname, '/');
        std::string name = di.dli_sname ? di.dli_sname : "?";
        int status = 0;
        if (char* dm = di.dli_sname ? abi::__cxa_demangle(di.dli_sname, nullptr, nullptr, &status) : nullptr) {
            if (status == 0) name = dm;
            free(dm);
        }
        fprintf(f, "  %s %s+0x%lx (%s+0x%lx)\n", what, name.c_str(), (unsigned long)(pc - uintptr_t(di.dli_saddr)),
                lib ? lib + 1 : di.dli_fname, (unsigned long)(pc - uintptr_t(di.dli_fbase)));
    } else {
        fprintf(f, "  %s %p\n", what, reinterpret_cast<void*>(pc));
    }
}
static void androidCrashReport(FILE* f, const void* ucv) {
    if (ucv) {
        const auto& m = static_cast<const ucontext_t*>(ucv)->uc_mcontext;
        fprintf(f, "host registers: pc %llx lr %llx sp %llx fp %llx\n", (unsigned long long)m.pc, (unsigned long long)m.regs[30],
                (unsigned long long)m.sp, (unsigned long long)m.regs[29]);
        printAddr(f, "at", uintptr_t(m.pc));
        printAddr(f, "from", uintptr_t(m.regs[30]));
        uintptr_t fp = uintptr_t(m.regs[29]);
        for (int i = 0; i < 40 && fp && !(fp & 15); i++) {
            uintptr_t rec[2];
            if (!safeRead(fp, rec, sizeof rec)) break;
            printAddr(f, "called from", rec[1]);
            if (rec[0] <= fp || rec[0] - fp > (64u << 20)) break;
            fp = rec[0];
        }
    }
    fflush(f);
    char pid[32];
    snprintf(pid, sizeof pid, "--pid=%d", int(getpid()));
    fprintf(f, "logcat, this process's last lines:\n");
    fflush(f);
    const pid_t child = fork();
    if (child == 0) {
        dup2(fileno(f), STDOUT_FILENO);
        dup2(fileno(f), STDERR_FILENO);
        execl("/system/bin/logcat", "logcat", "-d", "-t", "60", pid, static_cast<char*>(nullptr));
        _exit(127);
    }
    if (child > 0) {
        int status = 0;
        for (int i = 0; i < 300 && waitpid(child, &status, WNOHANG) == 0; i++) usleep(10000);
    }
    fflush(f);
}
#endif

// A crash outside guest memory (memory.cpp's SIGSEGV handler passes those on), SIGILL, SIGFPE.
void hostCrash(int sig, void* info, void* uc) {
    (void)uc;
    static volatile sig_atomic_t reporting = 0;  // (a crash in here: end, not again)
    if (reporting) _exit(3);
    reporting = 1;
    const siginfo_t* si = static_cast<const siginfo_t*>(info);
    fprintf(stderr, "\nFATAL: host signal %d (%s) at address %p\n", sig, strsignal(sig), si ? si->si_addr : nullptr);
#ifdef __ANDROID__
    androidCrashReport(stderr, uc);
#else
    printHostStack(stderr, 0);
#endif
    if (g_trace) printTraceRing(stderr, 40);
    quit(3);
}
#else
// An address as module + offset ("mgs_snakes.exe+0x1a2b3c"): what a crash log can be read with when
// the PDB is not next to the program (the release downloads leave it out; each release's is kept)
static std::string moduleOffset(const void* a) {
    HMODULE mod = nullptr;
    char text[MAX_PATH + 32];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(a), &mod) &&
        mod) {
        char path[MAX_PATH] = "?";
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* name = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
        snprintf(text, sizeof text, "%s+0x%llx", name,
                 (unsigned long long)(reinterpret_cast<uintptr_t>(a) - reinterpret_cast<uintptr_t>(mod)));
    } else {
        snprintf(text, sizeof text, "%p", a);
    }
    return text;
}

// The host call stack, symbolized from the PDB if it is there, else as module + offset (fatal errors only).
void printHostStack(FILE* f, int skip) {
    void* frames[48];
    const USHORT n = CaptureStackBackTrace(DWORD(skip + 1), 48, frames, nullptr);
    const HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, nullptr, TRUE);  // fails harmlessly if the profiler already did it
    fprintf(f, "host call stack (thread %lu):\n", GetCurrentThreadId());
    for (USHORT i = 0; i < n; i++) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        const DWORD64 a = DWORD64(frames[i]);
        if (SymFromAddr(proc, a, &disp, si)) {
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof line;
            DWORD ldisp = 0;
            if (SymGetLineFromAddr64(proc, a, &ldisp, &line))
                fprintf(f, "  %s+0x%llx (%s:%lu) [%s]\n", si->Name, (unsigned long long)disp, line.FileName, line.LineNumber,
                        moduleOffset(frames[i]).c_str());
            else
                fprintf(f, "  %s+0x%llx [%s]\n", si->Name, (unsigned long long)disp, moduleOffset(frames[i]).c_str());
        } else {
            fprintf(f, "  %s\n", moduleOffset(frames[i]).c_str());
        }
    }
}

static LONG WINAPI onHostCrash(EXCEPTION_POINTERS* ep) {
    fprintf(stderr, "\nFATAL: host exception %08lX at %p (%s)\n", ep->ExceptionRecord->ExceptionCode,
            ep->ExceptionRecord->ExceptionAddress, moduleOffset(ep->ExceptionRecord->ExceptionAddress).c_str());
    if (g_trace) printTraceRing(stderr, 40);
    quit(3);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// abort() (Aurora's and the C++ library's last resort, std::terminate) ends the process through
// __fastfail, past the unhandled-exception filter: say where it came from first.
static void onAbortAt(const void* uc) {
    fprintf(stderr, "\n[%9.3f] FATAL: abort() called\n", double(tbNow() - s_t0Tb) / double(kTbClock));
#ifdef __ANDROID__
    androidCrashReport(stderr, uc);
#else
    (void)uc;
    printHostStack(stderr, 1);
#endif
    fprintf(stderr, "%s", guestBacktrace().c_str());
    if (g_trace) {
        fprintf(stderr, "recent guest functions (oldest first):\n");
        printTraceRing(stderr, 40);
    }
    quit(4);
}
static void onAbort(int) { onAbortAt(nullptr); }

bool envFlag(const char* name) {
    const char* v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

const char* symName(u32 addr) {
    for (const SymName* s = g_symNames; s->name; s++)
        if (s->addr == addr) return s->name;
    return nullptr;
}

std::string describeAddr(u32 addr) {
    char buf[96];
    if (const char* n = symName(addr)) snprintf(buf, sizeof buf, "%08X (%s)", addr, n);
    else snprintf(buf, sizeof buf, "%08X", addr);
    return buf;
}

// --- disc -----------------------------------------------------------------------------

// The disc: an ISO/GCM, RVZ/WIA or GCZ image (src/common/disc_image.cpp).
static std::unique_ptr<disc::Image> s_image;
static std::mutex s_imageMutex;  // (the drive reads on the game thread; a swap may come from the menu's)

// The two discs: the game starts from disc 1 and asks for disc 2 near the middle of the story
// (and for disc 1 again when a disc-1 save is loaded from disc 2). Both images are found without
// the player: disc 2 is the image next to disc 1 named like it with 2 for 1, else any Twin Snakes
// disc 2 image in that folder; the setting disc2_path wins when it names one.
static std::string s_discPaths[2];  // "" until known
static int s_discNow = 0;           // the disc in the drive (0 = disc 1)

bool discOpen(const std::string& path) {
    std::string err;
    auto img = disc::open(path, err);
    if (!img) {
        logf("disc", "%s", err.c_str());
        return false;
    }
    logf("disc", "%s image %s (%llu MiB)", img->kind(), path.c_str(), (unsigned long long)(img->size() >> 20));
    const bool ok = img->size() > 0x440;
    std::lock_guard lk(s_imageMutex);
    s_image = std::move(img);
    return ok;
}

bool discRead(u64 off, void* dst, u32 len) {
    std::lock_guard lk(s_imageMutex);
    return s_image && filemods::read(*s_image, s_discNow, off, dst, len);  // (the disc with the file mods' files)
}

// The disc number (0 = disc 1) of a Twin Snakes image this program runs (a release built into it,
// region.cpp; revision 0), or -1 for anything else. *idOut: its game ID (GGSEA4, GGSPA4, GGSJA4).
static int imageDiscNumber(const std::string& path, std::string* idOut = nullptr) {
    std::string err;
    const auto img = disc::open(path, err);
    u8 hdr[8] = {};
    if (!img || !img->read(0, hdr, sizeof hdr)) return -1;
    const std::string id(reinterpret_cast<const char*>(hdr), 6);
    if (!findRegion(id) || hdr[7] != 0 || hdr[6] > 1) return -1;
    if (idOut) *idOut = id;
    return hdr[6];
}

// The game ID of disc 1 (the one booted, else the one chosen on the launcher's disc page; "" if
// none yet): disc 2 has to be of the same release.
static std::string firstDiscPath() { return !s_discPaths[0].empty() ? s_discPaths[0] : settings::get().discPath; }
static bool s_booted = false;  // (bootDisc: the release is the running one from then on)
std::string firstDiscId() {
    static std::string lastPath, lastId;
    const std::string path = firstDiscPath();
    if (path != lastPath) {
        lastPath = path;
        lastId.clear();
        if (!path.empty()) imageDiscNumber(path, &lastId);
    }
    return lastId;
}

std::string currentGameId() {
    if (s_booted) return regionId();
    const std::string id = firstDiscId();
    return id.empty() ? std::string("GGSEA4") : id;
}

// The other disc of the set: the same name with the disc's digit changed ("(Disc 1)" -> "(Disc 2)",
// "disc1" -> "disc2", ...), else any image in the same folder that is that disc.
std::string discFindPartner(const std::string& path, int want) {
    namespace fs = std::filesystem;
    if (path.empty() || path.rfind("fd:", 0) == 0) return {};  // (Android: a picked document, no folder)
    const fs::path p = fs::path(std::u8string(path.begin(), path.end()));
    const std::u8string u8name = p.filename().u8string();
    const std::string name(u8name.begin(), u8name.end());
    std::string lower = name;
    for (char& c : lower) c = char(tolower(static_cast<unsigned char>(c)));
    std::string id;  // (the other disc of the same release)
    imageDiscNumber(path, &id);
    const auto tryPath = [&](const fs::path& cand) -> std::string {
        std::error_code ec;
        if (!fs::is_regular_file(cand, ec)) return {};
        const std::u8string u = cand.u8string();
        const std::string s(u.begin(), u.end());
        std::string cid;
        return imageDiscNumber(s, &cid) == want && (id.empty() || cid == id) ? s : std::string();
    };
    for (size_t at = lower.find("disc"); at != std::string::npos; at = lower.find("disc", at + 4)) {
        size_t d = at + 4;
        while (d < name.size() && (name[d] == ' ' || name[d] == '_' || name[d] == '-' || name[d] == '.')) d++;
        if (d >= name.size() || !isdigit(static_cast<unsigned char>(name[d]))) continue;
        std::string other = name;
        other[d] = char('1' + want);
        if (other == name) continue;
        if (std::string s = tryPath(p.parent_path() / fs::path(std::u8string(other.begin(), other.end()))); !s.empty()) return s;
    }
    std::error_code ec;
    for (fs::directory_iterator it(p.parent_path(), fs::directory_options::skip_permission_denied, ec), end; it != end;
         it.increment(ec)) {
        if (ec) break;
        std::string ext = it->path().extension().string();
        for (auto& c : ext) c = char(tolower(static_cast<unsigned char>(c)));
        if (ext != ".iso" && ext != ".gcm" && ext != ".rvz" && ext != ".wia" && ext != ".gcz") continue;
        if (std::string s = tryPath(it->path()); !s.empty()) return s;
    }
    return {};
}

int discNumber() { return s_discNow; }
std::string discPath(int number) { return number == 0 || number == 1 ? s_discPaths[number] : std::string(); }

// Disc 2 as the player chose it (the launcher's disc page; setting disc2_path): "" if it is disc 2
// (firstId: disc 1's game ID, "" if not known: disc 2 has to be of the same release)
static std::string secondProblem(const std::string& path, const std::string& first) {
    if (path.empty()) return "No disc image chosen.";
    std::string id;
    const int n = imageDiscNumber(path, &id);
    if (n == 1) {
        if (!first.empty() && id != first)
            return std::string("This is disc 2 of the ") + regionName(id) + " release (" + id + "), but disc 1 is of the " +
                   regionName(first) + " release (" + first + "): choose disc 2 of the same release.";
        return {};
    }
    if (n == 0) return "This is disc 1. Choose disc 2 here.";
    return discProblem(path).empty() ? "This is not disc 2." : discProblem(path);
}

std::string discSecondProblem(const std::string& path) { return secondProblem(path, firstDiscId()); }
bool discSetSecond(const std::string& path) {
    if (!discSecondProblem(path).empty()) return false;
    s_discPaths[1] = path;
    logf("disc", "disc 2: %s (chosen)", path.c_str());
    return true;
}

static void loadFst();
static bool logDiscIdentity(const u8* hdr);

// Put disc number (0 = disc 1) in the drive: false if that image is not known or cannot be opened.
bool discInsert(int number) {
    if (number < 0 || number > 1 || s_discPaths[number].empty()) return false;
    if (number == s_discNow) return true;
    if (!discOpen(s_discPaths[number])) return false;
    s_discNow = number;
    loadFst();  // (the debug listing of files: the other disc's)
    u8 hdr[0x60] = {};
    if (discRead(0, hdr, sizeof hdr)) logDiscIdentity(hdr);
    return true;
}

}  // namespace rt
static std::string findDisc(int number = 0, const std::string& gameId = {});  // (below, outside the namespace)
namespace rt {

// --disc2 <path>: disc 2 for this start (RecompLauncher's Disc 2), before the one chosen before.
static std::string s_disc2Given;

// Disc 2 for this disc 1: the one given with --disc2, else the one the player chose (setting
// disc2_path, any folder), else the image next to disc 1, else one in the usual folders (findDisc).
// *note: why the one given or chosen before is not used.
std::string discFindSecondFor(const std::string& first, std::string* note) {
    std::string firstId;
    imageDiscNumber(first, &firstId);
    const auto discSecondProblem = [&](const std::string& path) { return secondProblem(path, firstId); };
    if (!s_disc2Given.empty()) {
        const std::string problem = discSecondProblem(s_disc2Given);
        if (problem.empty()) return s_disc2Given;
        if (note) *note = "The disc 2 given with --disc2 (" + s_disc2Given + ") cannot be used: " + problem;
    }
    const std::string& chosen = settings::get().disc2Path;
    if (!chosen.empty()) {
        const std::string problem = discSecondProblem(chosen);
        if (problem.empty()) return chosen;
        if (note && note->empty()) *note = "The disc 2 chosen before (" + chosen + ") cannot be used now: " + problem;
    }
#ifdef __ANDROID__
    // the document picked as disc 2 before (the launcher's disc page): opened once per run
    {
        static std::string uri, path;
        const std::string saved = android::callString("savedDisc2Uri");
        if (!saved.empty() && saved != uri) {
            if (path.rfind("fd:", 0) == 0) close(atoi(path.c_str() + 3));
            uri = saved;
            path = android::openDocument(saved);
            if (path.empty()) logf("disc", "cannot open disc 2's document %s (moved or deleted?)", saved.c_str());
        }
        if (!path.empty()) {
            const std::string problem = discSecondProblem(path);
            if (problem.empty()) return path;
            if (note && note->empty()) *note = "The disc 2 picked before cannot be used now: " + problem;
        }
    }
#endif
    if (std::string s = discFindPartner(first, 1); !s.empty()) return s;
    return ::findDisc(1, firstId);
}

// The discs as given on the command line (RecompLauncher passes Disc 1 and Disc 2 as the player
// picked them): an image is taken as the disc it is, so swapped picks, or disc 2 alone, still work.
static void sortGivenDiscs(std::string& d1, std::string& d2) {
    const int n1 = d1.empty() ? -2 : imageDiscNumber(d1), n2 = d2.empty() ? -2 : imageDiscNumber(d2);
    if ((n1 == 1 && (n2 == 0 || n2 == -2)) || (n2 == 0 && n1 == -2)) {
        std::swap(d1, d2);
        logf("disc", "the image given as disc %d is disc %d: taken as that disc", n1 == 1 ? 1 : 2, n1 == 1 ? 2 : 1);
    }
}

// At boot: disc 2 (discFindSecondFor), logged.
static void discFindSecond() {
    std::string note;
    s_discPaths[1] = discFindSecondFor(s_discPaths[0], &note);
    if (!note.empty()) logf("disc", "%s", note.c_str());
    if (!s_discPaths[1].empty()) logf("disc", "disc 2: %s", s_discPaths[1].c_str());
    else logf("disc", "disc 2 not found: the game asks for it near the middle of the story (choose it on the launcher's disc page; any folder)");
}

std::string discProblem(const std::string& path, std::string* what, int* number) {
    if (number) *number = -1;
    if (path.empty()) return "No disc image chosen.";
    std::string err;
    const auto img = disc::open(path, err);
    if (!img) return "Cannot read it as a disc image (.iso, .gcm, .rvz, .wia or .gcz): " + err;
    u8 hdr[0x60] = {};
    if (!img->read(0, hdr, sizeof hdr)) return "Cannot read it: the file is too short or damaged.";
    // (the GameCube disc magic word at 0x1C)
    if (hdr[0x1C] != 0xC2 || hdr[0x1D] != 0x33 || hdr[0x1E] != 0x9F || hdr[0x1F] != 0x3D)
        return "This is not a GameCube disc image.";
    const std::string id(reinterpret_cast<const char*>(hdr), 6);
    std::string name(reinterpret_cast<const char*>(hdr + 0x20), strnlen(reinterpret_cast<const char*>(hdr + 0x20), 0x40));
    while (!name.empty() && (name.back() == ' ' || u8(name.back()) < 0x20)) name.pop_back();
    for (char& ch : name)
        if (u8(ch) < 0x20 || u8(ch) > 0x7E) ch = '?';
    if (what) {
        char size[32];
        snprintf(size, sizeof size, "%.2f GiB", double(img->size()) / double(1ull << 30));
        *what = (name.empty() ? std::string("a disc") : name) + " (" + id + (hdr[7] ? ", revision " + std::to_string(hdr[7]) : "") +
                "), " + img->kind() + " image, " + size;
    }
    if (findRegion(id)) {  // (a release built into this program: region.cpp)
        if (hdr[7] != 0) return "This is revision " + std::to_string(hdr[7]) + " of the disc; Twin Snakes Recomp was made from revision 0.";
        // (header byte 6: the disc number; the game starts from disc 1 and asks for disc 2 later)
        if (number && hdr[6] <= 1) *number = hdr[6];
        if (hdr[6] != 0) return "This is disc " + std::to_string(hdr[6] + 1) + ". Choose disc 1: the game starts from it.";
        return std::string();
    }
    if (id.compare(0, 3, "GGS") == 0)
        return "This is Twin Snakes for a region this build of Twin Snakes Recomp was not made with (" + id + "); it runs " +
               regionList() + ".";
    return "This is " + (name.empty() ? std::string("another game") : name) + " (" + id + "), not Metal Gear Solid: The Twin Snakes.";
}

static u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }

struct DiscFile {
    std::string path;
    u32 off, size;
};
static std::vector<DiscFile> s_files;

static void loadFst() {
    s_files.clear();
    u8 hdr[0x440];
    if (!discRead(0, hdr, sizeof hdr)) return;
    const u32 fstOff = be32(hdr + 0x424), fstSize = be32(hdr + 0x428);
    std::vector<u8> fst(fstSize);
    if (!discRead(fstOff, fst.data(), fstSize)) return;
    const u32 n = be32(&fst[8]);
    const char* names = reinterpret_cast<const char*>(&fst[n * 12]);
    std::vector<std::pair<std::string, u32>> dirs{{"", n}};
    for (u32 i = 1; i < n; i++) {
        while (dirs.size() > 1 && i >= dirs.back().second) dirs.pop_back();
        const u8* e = &fst[i * 12];
        const std::string name = names + (be32(e) & 0xFFFFFF);
        const std::string path = dirs.back().first + name;
        if (e[0]) dirs.push_back({path + "/", be32(e + 8)});
        else s_files.push_back({path, be32(e + 4), be32(e + 8)});
    }
}

bool discReadDolData(std::string& out, std::string& err) {
    if (!s_image) {
        err = "no disc";
        return false;
    }
    return disc::readDol(*s_image, out, err);
}
bool discReadFileData(const std::string& path, std::string& out, std::string& err) {
    if (!s_image) {
        err = "no disc";
        return false;
    }
    if (filemods::replacement(s_discNow, path, out)) return true;  // (the game loads a mod's file)
    return disc::readFile(*s_image, path, out, err);
}

std::string discFileAt(u64 off) {
    for (auto& f : s_files)
        if (off >= f.off && off < u64(f.off) + f.size) {
            char b[32];
            snprintf(b, sizeof b, "+0x%llX", (unsigned long long)(off - f.off));
            return f.path + b;
        }
    return "";
}

// --- guest thread dump (debugging; races with the guest, reads memory without faulting) ---
u32 peekGuest32(u32 a) {
    u8* p;
    if (isVm(a)) {
        p = g_vmRead[(a - kVmStart) >> 12];
        if (!p) return 0;
        p += a & 0xFFF;
    } else if (isMem1(a)) {
        p = hp(a);
    } else {
        return 0;
    }
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
}

void dumpThreads() {
    // OSThread: context 0x000, state u16 0x2C8, priority 0x2D0, queue 0x2DC, linkActive 0x2FC
    static const char* states[] = {"?", "ready", "running", "?", "waiting", "?", "?", "?", "moribund"};
    u32 t = peekGuest32(0x800000DC);
    for (int n = 0; t && n < 32; n++) {
        const u32 state = peekGuest32(t + 0x2C8) >> 16;
        std::string chain;
        u32 sp = peekGuest32(t + 4);
        for (int d = 0; d < 10 && sp; d++) {
            sp = peekGuest32(sp);
            const u32 lr = sp ? peekGuest32(sp + 4) : 0;
            if (!lr) break;
            char b[16];
            snprintf(b, sizeof b, " %08X", lr);
            chain += b;
        }
        logf("thread", "%08X %-8s prio %2u waits on %08X ctx lr %08X srr0 %08X | stack:%s", t,
             state < 9 ? states[state] : "?", peekGuest32(t + 0x2D0), peekGuest32(t + 0x2DC), peekGuest32(t + 0x84), peekGuest32(t + 0x198),
             chain.c_str());
        t = peekGuest32(t + 0x2FC);
    }
}

// --- frame hook -------------------------------------------------------------------------
static u32 s_frames = 0;
void viFrameHook() {
    static const bool noGfx = envFlag("R2_NO_GFX"), gxLog = envFlag("R2_GX_LOG");
    s_frames++;
    if (noGfx) input::poll();  // otherwise the renderer polls (Aurora pads)
    else gfx::vblank();
    state::scriptTick();  // R2_STATE_SCRIPT (tests)
    if (s_frames % 120 == 0) vmAramReport();
    // R2_WATCH_PTR=<addr>[,<offset>,<len>[,<from seconds>]] (hex): R2_WATCH on what the pointer at addr points to,
    // offset -0x20 len 0x20 by default (the game's heap block header: who corrupts it?)
    if (static const char* wp = getenv("R2_WATCH_PTR"); wp) {
        static u32 at = 0, last = 0;
        static s32 off = -0x20;
        static u32 len = 0x20;
        static double from = 0;  // ,<seconds>: start following then
        if (!at) {
            char* end;
            at = u32(strtoul(wp, &end, 16));
            if (*end == ',') off = s32(strtol(end + 1, &end, 16));
            if (*end == ',') len = u32(strtoul(end + 1, &end, 16));
            if (*end == ',') from = strtod(end + 1, &end);
        }
        const u32 p = double(tbNow() - s_t0Tb) / double(kTbClock) >= from ? peekGuest32(at) : 0;
        if (p != last) {
            last = p;
            extern void watchSet(u32 lo, u32 len);
            watchSet(p ? p + u32(off) : 0, p ? len : 0);
            logf("watch", "%08X now points to %08X: watching %08X+%X (header %08X %08X %08X %08X %08X %08X %08X %08X)", at, p,
                 p + u32(off), len, peekGuest32(p - 32), peekGuest32(p - 28), peekGuest32(p - 24), peekGuest32(p - 20),
                 peekGuest32(p - 16), peekGuest32(p - 12), peekGuest32(p - 8), peekGuest32(p - 4));
        }
    }
    extern void readTrapTick();
    readTrapTick();  // (R2_READ_TRAP: profiler.cpp)
    // R2_MEM_DUMP=<vblank>,<phys addr>,<len>[;...]: guest memory -> build/mem_<vblank>_<addr>.bin.
    static const char* memDump = getenv("R2_MEM_DUMP");
    for (const char* s = memDump; s && *s;) {
        char* end;
        const u32 at = u32(strtoul(s, &end, 10)), raw = u32(strtoul(end + 1, &end, 16)),
                  addr = isVm(raw) ? raw : raw & 0x1FFFFFFF, len = u32(strtoul(end + 1, &end, 16));
        if (at == s_frames && isVm(addr)) {
            // VM addresses: the pages mapped right now (others read as zero)
            std::vector<u8> buf(len & ~3u);
            for (u32 o = 0; o < buf.size(); o += 4) {
                const u32 w = peekGuest32(addr + o);
                buf[o] = u8(w >> 24), buf[o + 1] = u8(w >> 16), buf[o + 2] = u8(w >> 8), buf[o + 3] = u8(w);
            }
            char name[64];
            snprintf(name, sizeof name, "build/mem_%u_%08X.bin", at, addr);
            if (FILE* f = fopen(name, "wb")) {
                fwrite(buf.data(), 1, buf.size(), f);
                fclose(f);
                logf("dump", "wrote %s", name);
            }
        } else if (at == s_frames)
            if (const u8* p = physPtr(addr, len)) {
                char name[64];
                snprintf(name, sizeof name, "build/mem_%u_%08X.bin", at, addr);
                if (FILE* f = fopen(name, "wb")) {
                    fwrite(p, 1, len, f);
                    fclose(f);
                    logf("dump", "wrote %s", name);
                }
            }
        s = *end ? end + 1 : end;
    }
    // R2_PEEK=<addr>:<len>[,...] (hex; virtual VM addresses work while their page is mapped):
    // log those guest words every R2_PEEK_EVERY vblanks (default 30).
    static const char* peekSpec = getenv("R2_PEEK");
    static const u32 peekEvery = getenv("R2_PEEK_EVERY") ? u32(atoi(getenv("R2_PEEK_EVERY"))) : 30;
    if (peekSpec && peekEvery && s_frames % peekEvery == 0) {
        for (const char* s = peekSpec; *s;) {
            char* end;
            const u32 addr = u32(strtoul(s, &end, 16)), len = *end == ':' ? u32(strtoul(end + 1, &end, 16)) : 4;
            std::string line;
            for (u32 o = 0; o < len; o += 4) {
                char b[12];
                snprintf(b, sizeof b, "%s%08X", o % 32 ? " " : (o ? " | " : ""), peekGuest32(addr + o));
                line += b;
            }
            logf("peek", "v%u %08X: %s", s_frames, addr, line.c_str());
            s = *end ? end + 1 : end;
        }
    }
    if (gxLog && s_frames % 60 == 0) {
        const GxStats& g = gxStats();
        logf("gx", "vblank %u, presented %llu: fifo %llu bytes, %llu draws, %llu verts, %llu BP, %llu XF, %llu CP, %llu DL", s_frames,
             (unsigned long long)gfx::frames(),
             (unsigned long long)g.bytes, (unsigned long long)g.draws, (unsigned long long)g.vertices,
             (unsigned long long)g.bp, (unsigned long long)g.xf, (unsigned long long)g.cp, (unsigned long long)g.dl);
        logf("gx", "%s", gfx::stats().c_str());
        extern u64 g_viLateMaxTb, g_viLateSumTb;
        logf("gx", "retrace lateness: avg %.2f ms, max %.2f ms", double(g_viLateSumTb) * 1000.0 / 60.0 / double(kTbClock),
             double(g_viLateMaxTb) * 1000.0 / double(kTbClock));
        g_viLateMaxTb = g_viLateSumTb = 0;
        extern u64 g_safepoints, g_timerFlags, g_idleWaits;
        logf("gx", "safepoints %llu, timer flags %llu, idle waits %llu", (unsigned long long)g_safepoints,
             (unsigned long long)g_timerFlags, (unsigned long long)g_idleWaits);
        g_safepoints = g_timerFlags = g_idleWaits = 0;
        logf("gx", "dsp: %s", axDspActive() ? axDspStats().c_str() : musyxDspStats().c_str());
#ifdef _WIN32
        static const bool memLog = envFlag("R2_MEM_LOG");
        if (memLog) {  // large committed regions of this process
            MEMORY_BASIC_INFORMATION mbi;
            u64 privTotal = 0;
            for (u8* p = nullptr; VirtualQuery(p, &mbi, sizeof mbi) == sizeof mbi; p = static_cast<u8*>(mbi.BaseAddress) + mbi.RegionSize) {
                if (mbi.State != MEM_COMMIT) continue;
                if (mbi.Type == MEM_PRIVATE) privTotal += mbi.RegionSize;
                if (mbi.RegionSize >= (64u << 20))
                    logf("mem", "  %p %6llu MiB %s %s prot %lX", mbi.BaseAddress, (unsigned long long)(mbi.RegionSize >> 20),
                         mbi.Type == MEM_PRIVATE ? "private" : mbi.Type == MEM_MAPPED ? "mapped" : "image",
                         mbi.AllocationBase == mbi.BaseAddress ? "(alloc base)" : "", mbi.Protect);
            }
            logf("mem", "committed private total %llu MiB", (unsigned long long)(privTotal >> 20));
        }
#endif
    }
}

// --- boot -------------------------------------------------------------------------------
// The session log: which disc this is, and whether the recompiled code was made from it - the
// build records FNV-1a 64 hashes of main.dol and of each module it linked (gen/table.cpp).
static u64 fnv1a64(const u8* p, size_t n) {
    u64 h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
static bool logDiscIdentity(const u8* hdr) {
    const char region = char(hdr[3]);
    const char* rname = region == 'E' ? "USA" : region == 'P' ? "Europe" : region == 'J' ? "Japan" : region == 'K' ? "Korea" : "?";
    char title[0x41] = {};
    memcpy(title, hdr + 0x20, 0x40);
    logf("disc", "%.6s \"%s\", %s, disc %u, revision %u", reinterpret_cast<const char*>(hdr), title, rname, hdr[6] + 1u, hdr[7]);
    if (!s_image) return true;
    // (with file mods: the files the game loads, a mod's module included)
    std::string data, err, all = "main.dol", differ;
    if (!discReadDolData(data, err) || fnv1a64(reinterpret_cast<const u8*>(data.data()), data.size()) != g_dolHash)
        differ = "main.dol";
    for (const RelModule* m = g_relModules; m->path; m++) {
        all += std::string(", ") + m->path;
        if (!discReadFileData(m->path, data, err) || fnv1a64(reinterpret_cast<const u8*>(data.data()), data.size()) != m->hash)
            differ += (differ.empty() ? "" : ", ") + std::string(m->path);
    }
    if (differ.empty()) logf("disc", "the recompiled code was made from this disc (%s match)", all.c_str());
    else logf("disc", "this disc's %s %s not the one%s this build was made from%s%s: the functions that differ run in the "
                      "interpreter (a patched disc or a file mod?)",
              differ.c_str(), differ.find(',') == std::string::npos ? "is" : "are", differ.find(',') == std::string::npos ? "" : "s",
              err.empty() ? "" : ": ", err.c_str());
    return differ.empty();
}

// Load main.dol and set up low memory the way the IPL and apploader leave it.
static u32 bootDisc() {
    u8 hdr[0x440];
    if (!discRead(0, hdr, sizeof hdr)) fatal("cannot read the disc header");
    if (memcmp(hdr, regionId(), 6) != 0)
        fatal("this disc (game ID %.6s) is not the release selected for it (%s)", (const char*)hdr, regionId());
    if (hdr[7] != 0) fatal("unsupported disc revision %u (rev 0 is supported)", hdr[7]);
    // (R2_BOOT_DISC2: a test of the disc change the other way round - booted from disc 2, the game
    // asks for disc 1 when a new game starts at the dock)
    if (hdr[6] != s_discNow) fatal("this is disc %u of The Twin Snakes: the game starts from disc 1", hdr[6] + 1u);
    filemods::gameStarted();
    s_booted = true;
    codepatch::boot(logDiscIdentity(hdr));
    const u32 dolOff = be32(hdr + 0x420), fstOff = be32(hdr + 0x424), fstSize = be32(hdr + 0x428),
              fstMax = be32(hdr + 0x42C);

    u8 dh[0x100];
    discRead(dolOff, dh, sizeof dh);
    for (int i = 0; i < 18; i++) {
        const u32 off = be32(dh + 4 * i), addr = be32(dh + 0x48 + 4 * i), size = be32(dh + 0x90 + 4 * i);
        if (!size) continue;
        if (!discRead(dolOff + off, hp(addr), size)) fatal("cannot read DOL section %d", i);
    }
    const u32 bss = be32(dh + 0xD8), bssSize = be32(dh + 0xDC), entry = be32(dh + 0xE0);
    // bss is cleared by __init_data, but the sdata sections inside it were just loaded
    (void)bss;
    (void)bssSize;

    // FST at the top of MEM1, as the apploader puts it
    const u32 fstAddr = (0x81800000u - fstMax) & ~0x1Fu;
    if (!discRead(fstOff, hp(fstAddr), fstSize)) fatal("cannot read the FST");
    const u32 bi2Addr = (fstAddr - 0x2000) & ~0x1Fu;
    discRead(0x440, hp(bi2Addr), 0x2000);

    memcpy(hp(0x80000000), hdr, 0x20);  // disc ID
    wr32(0x80000020, 0x0D15EA5E);       // boot magic
    wr32(0x80000024, 1);
    wr32(0x80000028, kMem1Size);        // physical memory size
    wr32(0x8000002C, 3);                // console type: retail
    wr32(0x80000030, 0);                // arena low: from the linker symbol
    // arena high: below bi2/FST, less 16 KB the port keeps for its copies of game texts (game_text.cpp)
    g_textScratch = (bi2Addr - kTextScratchSize) & ~0x1Fu;
    wr32(0x80000034, g_textScratch);
    wr32(0x80000038, fstAddr);
    wr32(0x8000003C, fstMax);
    wr32(0x800000CC, 0);                // video mode: NTSC
    wr32(0x800000D0, 0x01000000);       // ARAM size
    wr32(0x800000EC, 0x81800000);       // debug monitor top (none)
    wr32(0x800000F0, kMem1Size);        // simulated memory size
    wr32(0x800000F4, bi2Addr);
    wr32(0x800000F8, u32(kBusClock));
    wr32(0x800000FC, u32(kCpuClock));
    logf("boot", "DOL entry %08X, FST at %08X, arena high %08X (the port's text copies above it)", entry, fstAddr, g_textScratch);
    return entry;
}

}  // namespace rt

// Every play session writes a log of its own: user\logs\mgs_snakes_<date>_<time>.log next to
// the program (an install without a user folder: the user data folder's logs), the newest 10
// kept, so a later start never overwrites the one with the problem. It is written whether the
// game was started from Steam, a desktop shortcut, a terminal or RecompLauncher: whatever stderr
// there was gets the same lines (log_writer.cpp, which also stamps, cleans and caps them).
// Automated test runs (R2_BACKGROUND / R2_HEADLESS / R2_INPUT) log only to their captured
// stderr, unless R2_LOG_DIR names a folder: they run from the build folder the player may also
// play from, and must not rotate the player's logs away.
static std::string s_sessionLog;

static bool automatedRun() { return getenv("R2_BACKGROUND") || getenv("R2_HEADLESS") || getenv("R2_INPUT"); }

#ifndef _WIN32
static void setupLogOutput(int, char**) {
    if (getenv("R2_LOG_STDERR")) return;
    std::string dir;
    if (const char* d = getenv("R2_LOG_DIR"); d && *d) {
        dir = d;
        mkdir(dir.c_str(), 0755);
    } else if (automatedRun()) {
        return;
    } else if (const std::string u = rt::mods::userDir(); !u.empty()) {
        dir = u + "logs";
        mkdir(dir.c_str(), 0755);
        struct stat st{};
        if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) dir.clear();
    }
    if (dir.empty()) {
        s_sessionLog = "mgs_snakes.log";
    } else {
        std::vector<std::string> old;
        if (DIR* d = opendir(dir.c_str())) {
            while (dirent* e = readdir(d))
                if (!strncmp(e->d_name, "mgs_snakes_", 11) && strstr(e->d_name, ".log")) old.push_back(e->d_name);
            closedir(d);
        }
        std::sort(old.begin(), old.end());
        for (size_t i = 0; i + 9 < old.size(); i++) unlink((dir + "/" + old[i]).c_str());
        const time_t t = time(nullptr);
        tm lt{};
        localtime_r(&t, &lt);
        char name[64];
        snprintf(name, sizeof name, "/mgs_snakes_%04d-%02d-%02d_%02d-%02d-%02d.log", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                 lt.tm_hour, lt.tm_min, lt.tm_sec);
        s_sessionLog = dir + name;
    }
    rt::logw::start(s_sessionLog);
}

static void logSessionHeader(int argc, char** argv) {
    using rt::logf;
    const std::string exePath = selfExe();
    const char* exe = exePath.c_str();
    std::string built = "?";
    struct stat st{};
    if (stat(exe, &st) == 0) {
        tm lt{};
        localtime_r(&st.st_mtime, &lt);
        char b[64];
        strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &lt);
        built = b;
    }
    const time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    char now[64];
    strftime(now, sizeof now, "%Y-%m-%d %H:%M:%S", &lt);
    std::string args;
    for (int i = 1; i < argc; i++) args += std::string(" ") + argv[i];
    char cwd[PATH_MAX] = "";
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    logf("session", "Twin Snakes Recomp %s started %s; exe %s (file written %s)%s", rt::update::version(), now, exe, built.c_str(), args.c_str());
    logf("session", "working directory %s%s%s%s%s", cwd, s_sessionLog.empty() ? "" : "; log ", s_sessionLog.c_str(),
         getenv("APPIMAGE") ? "; AppImage " : "", getenv("APPIMAGE") ? getenv("APPIMAGE") : "");
}
#else
static void setupLogOutput(int argc, char** argv) {
    bool console = false;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--console")) console = true;
    if (console && (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole())) {
        // (the console takes the plain lines, the session log the stamped ones)
        freopen("CONOUT$", "w", stderr);
        SetStdHandle(STD_ERROR_HANDLE, HANDLE(_get_osfhandle(_fileno(stderr))));
    }
    if (getenv("R2_LOG_STDERR")) return;
    std::string dir;
    if (const char* d = getenv("R2_LOG_DIR"); d && *d) {
        dir = d;
        CreateDirectoryA(dir.c_str(), nullptr);
    } else if (automatedRun()) {
        return;
    } else if (const std::string u = rt::mods::userDir(); !u.empty()) {  // (the portable folder or %APPDATA%\Twin Snakes Recomp)
        dir = u + "logs";
        CreateDirectoryA(dir.c_str(), nullptr);
        if (GetFileAttributesA(dir.c_str()) == INVALID_FILE_ATTRIBUTES) dir.clear();
    }
    if (dir.empty()) {
        s_sessionLog = "mgs_snakes.log";
    } else {
        // keep the newest 9 old ones, 10 with this one (names sort by time)
        std::vector<std::string> old;
        WIN32_FIND_DATAA fd;
        if (HANDLE f = FindFirstFileA((dir + "\\mgs_snakes_*.log").c_str(), &fd); f != INVALID_HANDLE_VALUE) {
            do old.push_back(fd.cFileName);
            while (FindNextFileA(f, &fd));
            FindClose(f);
        }
        std::sort(old.begin(), old.end());
        for (size_t i = 0; i + 9 < old.size(); i++) DeleteFileA((dir + "\\" + old[i]).c_str());
        SYSTEMTIME st;
        GetLocalTime(&st);
        char name[64];
        snprintf(name, sizeof name, "\\mgs_snakes_%04u-%02u-%02u_%02u-%02u-%02u.log", st.wYear, st.wMonth, st.wDay, st.wHour,
                 st.wMinute, st.wSecond);
        s_sessionLog = dir + name;
    }
    rt::logw::start(s_sessionLog);
}

// The session log's first lines: which build this is and how it was started (the settings
// follow from settings::load).
static void logSessionHeader(int argc, char** argv) {
    using rt::logf;
    char exe[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, exe, sizeof exe);
    std::string built = "?";
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExA(exe, GetFileExInfoStandard, &fa)) {
        FILETIME local;
        SYSTEMTIME st;
        FileTimeToLocalFileTime(&fa.ftLastWriteTime, &local);
        FileTimeToSystemTime(&local, &st);
        char b[64];
        snprintf(b, sizeof b, "%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        built = b;
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::string args;
    for (int i = 1; i < argc; i++) args += std::string(" ") + argv[i];
    char cwd[MAX_PATH] = "";
    GetCurrentDirectoryA(sizeof cwd, cwd);
    logf("session", "Twin Snakes Recomp %s started %04u-%02u-%02u %02u:%02u:%02u; exe %s (file written %s)%s", rt::update::version(), now.wYear,
         now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, exe, built.c_str(), args.c_str());
    logf("session", "working directory %s%s%s", cwd, s_sessionLog.empty() ? "" : "; log ", s_sessionLog.c_str());
}
#endif

// The disc image when none was given (--disc): the usual names in the working folder and
// orig/, then every .iso / .gcm / .rvz / .wia / .gcz in the folders a player keeps it in - this
// program's, the AppImage's, the user data folder (%APPDATA%\Twin Snakes Recomp, ~/.local/share/Twin Snakes Recomp),
// and on Linux EmuDeck's (~/Emulation/roms/gc) - a release built into this program (region.cpp;
// gameId: that one) whose disc number is `number` (0 = disc 1).
static std::string findDisc(int number, const std::string& gameId) {
    namespace fs = std::filesystem;
    if (number == 0)
        for (const char* p : {"orig/GGSEA4.iso", "orig/GGSEA4.rvz", "GGSEA4.rvz", "GGSEA4.iso"})
            if (FILE* f = fopen(p, "rb")) {
                fclose(f);
                return p;
            }
    std::vector<fs::path> dirs = {fs::current_path()};
    if (const char* base = SDL_GetBasePath()) dirs.push_back(fs::path(std::u8string(base, base + strlen(base))));
    if (const char* ai = getenv("APPIMAGE")) dirs.push_back(fs::path(ai).parent_path());
#ifdef __APPLE__
    // macOS: the folder holding Twin Snakes Recomp.app (the base path is its Contents/Resources/)
    if (const char* base = SDL_GetBasePath()) dirs.push_back(fs::path(base).parent_path().parent_path().parent_path().parent_path());
#endif
    // the user folder (the portable one; Android/data/<package>/files, reachable over USB)
    if (const std::string u = rt::mods::userDir(); !u.empty()) dirs.push_back(fs::path(std::u8string(u.begin(), u.end())));
#if !defined(_WIN32) && !defined(__ANDROID__)
    if (const char* home = getenv("HOME")) {
        dirs.push_back(fs::path(home) / "Emulation/roms/gc");
        dirs.push_back(fs::path(home) / "Emulation/roms/gamecube");
        dirs.push_back(fs::path(home) / "Games");
    }
#endif
    for (const fs::path& d : dirs) {
        std::error_code ec;
        for (fs::directory_iterator it(d, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            std::string ext = it->path().extension().string();
            for (auto& c : ext) c = char(tolower(static_cast<unsigned char>(c)));
            if (ext != ".iso" && ext != ".gcm" && ext != ".rvz" && ext != ".wia" && ext != ".gcz") continue;
            const std::u8string u8 = it->path().u8string();
            const std::string path(u8.begin(), u8.end());
            std::string err;
            auto img = disc::open(path, err);
            char id[8] = {};
            if (img && img->read(0, id, 8) && rt::findRegion(std::string(id, 6)) && id[6] == number && id[7] == 0 &&
                (gameId.empty() || gameId == std::string(id, 6)))
                return path;
        }
    }
    return {};
}

#ifdef __ANDROID__
// Android: the disc image picked in the system's document picker (any folder, a USB stick, a
// cloud drive) - the one picked before (its permission kept), else the picker. The image is
// read through the descriptor the picker's document gave ("fd:<n>", kept open).
static std::string androidDisc() {
    using rt::logf;
    std::string uri = rt::android::callString("savedDiscUri");
    bool asked = false;
    for (;;) {
        if (!uri.empty()) {
            const int fd = rt::android::callIntWithString("openUriFd", uri);
            if (fd >= 0) {
                const std::string path = "fd:" + std::to_string(fd);
                std::string err;
                auto img = disc::open(path, err);
                char id[8] = {};
                if (img && img->read(0, id, 8) && rt::findRegion(std::string(id, 6)) && id[7] == 0) {
                    rt::android::callVoidWithString("saveDiscUri", uri);
                    logf("disc", "the picked disc %s", uri.c_str());
                    return path;
                }
                close(fd);
                logf("disc", "%s is not Twin Snakes (%s; revision 0)%s%s", uri.c_str(), rt::regionList().c_str(), err.empty() ? "" : ": ",
                     err.c_str());
                if (asked)
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Twin Snakes Recomp",
                                             ("That file is not Metal Gear Solid: The Twin Snakes (" + rt::regionList() +
                                              ", revision 0). Choose your disc image (.iso, .gcm, .rvz, .wia or .gcz).")
                                                 .c_str(),
                                             nullptr);
            } else {
                logf("disc", "cannot open %s (moved or deleted?)", uri.c_str());
            }
        }
        if (!asked)
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Twin Snakes Recomp",
                                     ("Twin Snakes Recomp needs your own disc image of Metal Gear Solid: The Twin Snakes (" +
                                      rt::regionList() +
                                      ") as .iso, .gcm, .rvz, .wia or .gcz.\n\nChoose it on the next screen; Twin Snakes Recomp remembers it.")
                                         .c_str(),
                                     nullptr);
        asked = true;
        uri = rt::android::callString("pickDisc");
        if (uri.empty()) return {};  // canceled
    }
}
#endif

// RecompLauncher's setup step (recomplauncher.json "prepare", --prepare --disc1=<path> [--disc2=<path>]):
// checks the discs the player picked, remembers them (settings disc_path / disc2_path, for a start
// without the launcher too) and writes settings.ini, with this device's first-start defaults (a Steam
// Deck's) if it is new, before the launcher edits it. No window, no session log. stdout: "progress
// <0..1> <text>" and, for a disc that cannot be used, "wrong-input <disc1|disc2> <reason>". Exit 0
// ready, 1 a disc cannot be used or the settings cannot be written, 2 no disc given.
static int prepareForLauncher(std::string d1, std::string d2) {
    using namespace rt;
    const auto progress = [](double f, const char* text) {
        printf("progress %.2f %s\n", f, text);
        fflush(stdout);
    };
    const auto wrong = [](const char* id, const std::string& why) {
        printf("wrong-input %s %s\n", id, why.c_str());
        fflush(stdout);
        logf("setup", "%s: %s", id, why.c_str());
    };
    if (d1.empty() && d2.empty()) {
        fprintf(stderr, "--prepare needs your disc images: --disc1=<disc 1 image> [--disc2=<disc 2 image>]\n");
        return 2;
    }
    progress(0.1, "Checking your discs");
    const std::string pickedAsFirst = d1;
    sortGivenDiscs(d1, d2);
    if (d1.empty()) {  // (disc 2 alone: disc 1 next to it)
        d1 = discFindPartner(d2, 0);
        if (d1.empty()) {
            wrong("disc1", pickedAsFirst.empty() ? "Choose your disc 1 image." : "This is disc 2. Choose disc 1 here (disc 2 goes under Disc 2).");
            return 1;
        }
        logf("setup", "disc 1 found next to disc 2: %s", d1.c_str());
    }
    std::string what;
    if (const std::string problem = discProblem(d1, &what); !problem.empty()) {
        wrong("disc1", problem);
        return 1;
    }
    logf("setup", "disc 1: %s, %s", d1.c_str(), what.c_str());
    std::string id1;  // (disc 2 has to be of the same release)
    imageDiscNumber(d1, &id1);
    if (!d2.empty()) {
        if (const std::string problem = secondProblem(d2, id1); !problem.empty()) {
            wrong("disc2", problem);
            return 1;
        }
        logf("setup", "disc 2: %s", d2.c_str());
    } else if (const std::string next = discFindPartner(d1, 1); !next.empty()) {
        logf("setup", "disc 2 not chosen; found next to disc 1: %s", next.c_str());
    } else {
        logf("setup", "disc 2 not chosen: the game asks for it near the middle of the story (choose it in RecompLauncher)");
    }
    progress(0.6, "Saving your settings");
    settings::load();  // (none yet: this device's first-start defaults)
    settings::Settings& s = settings::get();
    s.discPath = d1;
    if (!d2.empty()) {
        s.disc2Path = d2;
    } else if (!s.disc2Path.empty() && !secondProblem(s.disc2Path, id1).empty()) {
        logf("setup", "the disc 2 chosen before (%s) does not go with this disc 1: forgotten", s.disc2Path.c_str());
        s.disc2Path.clear();  // (the one next to disc 1, or in the usual folders, is found at start)
    }
    if (!settings::save()) {
        printf("Cannot write the settings file in %s\n", mods::userDir().c_str());
        fflush(stdout);
        return 1;
    }
    progress(0.95, "Ready");
    return 0;
}

static bool hasArg(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], name)) return true;
    return false;
}

int main(int argc, char** argv) {
    using namespace rt;
    selectRegion(nullptr);  // (the first release built in until the disc decides: region.cpp)
#ifndef _WIN32
    s_argv = argv;
#endif
#ifdef __ANDROID__
    // relative paths (saves/, R2_* dumps) land in the app's shared storage folder
    if (const std::string u = mods::userDir(); !u.empty()) chdir(u.c_str());
    // the back button / gesture opens the menu (as F1) instead of closing the app
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
    // The command line: --disc <path> (or --disc1, --disc=, --disc1=: disc 1 for this start),
    // --disc2 <path> (disc 2), --play (straight into the game: RecompLauncher's Play,
    // gx_bridge launcherWanted), --prepare (RecompLauncher's setup step, above), --data <folder>
    // (everything of the player's there: mods::userDir; RecompLauncher passes RECOMPLAUNCHER_DATA),
    // --trace.
    const bool prepare = hasArg(argc, argv, "--prepare");
    std::string disc;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--data") && i + 1 < argc) mods::setDataDir(argv[++i]);
        else if (!strncmp(a, "--data=", 7)) mods::setDataDir(a + 7);
        else if ((!strcmp(a, "--disc") || !strcmp(a, "--disc1")) && i + 1 < argc) disc = argv[++i];
        else if (!strncmp(a, "--disc=", 7)) disc = a + 7;
        else if (!strncmp(a, "--disc1=", 8)) disc = a + 8;
        else if (!strcmp(a, "--disc2") && i + 1 < argc) s_disc2Given = argv[++i];
        else if (!strncmp(a, "--disc2=", 8)) s_disc2Given = a + 8;
        else if (!strcmp(a, "--trace")) g_trace = true;
    }
    if (!prepare) setupLogOutput(argc, argv);  // (the setup step: its lines go to RecompLauncher only)
    if (envFlag("R2_TRACE")) g_trace = true;
#ifndef _WIN32
    {
        struct sigaction sa{};
        sa.sa_sigaction = [](int, siginfo_t*, void* uc) { onAbortAt(uc); };
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGABRT, &sa, nullptr);
    }
    std::set_terminate([] { onAbort(SIGABRT); });
    signal(SIGINT, [](int) { quit(0); });
    signal(SIGTERM, [](int) { quit(0); });
    signal(SIGPIPE, SIG_IGN);  // (a closed log pipe must not end the game)
    {
        struct sigaction sa{};
        sa.sa_sigaction = [](int sig, siginfo_t* si, void* uc) { hostCrash(sig, si, uc); };
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGILL, &sa, nullptr);
        sigaction(SIGFPE, &sa, nullptr);
        sigaction(SIGSEGV, &sa, nullptr);  // (memory.cpp takes SIGSEGV over for guest memory)
    }
#else
    // A crash must end the process, not wait behind an error-reporting dialog.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    // A game: no EcoQoS. Windows 11 otherwise throttles the process (efficiency cores, coarse
    // timers) whenever its window is in the background or covered, e.g. on a second screen.
    {
        PROCESS_POWER_THROTTLING_STATE pt{};
        pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        pt.StateMask = 0;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
    }
    SetUnhandledExceptionFilter(onHostCrash);
    signal(SIGABRT, onAbort);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::set_terminate([] { onAbort(SIGABRT); });
    SetConsoleCtrlHandler([](DWORD) -> BOOL { quit(0); return TRUE; }, TRUE);  // Ctrl+C / console closed
#endif
    debugInit();
    if (const char* w = getenv("R2_WATCHDOG")) {
        const int secs = atoi(w) > 0 ? atoi(w) : 2;
        g_trace = true;
        std::thread([secs] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(secs));
                logf("watch", "%s", traceRing(12).c_str());
                dumpThreads();
            }
        }).detach();
    }
    traceFlagsApply();
    eventsInit();
    if (prepare) quit(prepareForLauncher(disc, s_disc2Given));
    logSessionHeader(argc, argv);
    rt::sysinfo::logStart();
    settings::load();  // after eventsInit: logging needs the time base
    // --import-dolphin[=saves,textures,codes]: bring this game's things over from Dolphin, exit
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--import-dolphin", 16) && (argv[i][16] == 0 || argv[i][16] == '='))
            quit(mods::importCommandLine(argv[i][16] ? argv[i] + 17 : ""));
    }
    mods::codesInit();  // cheat codes (codes.ini), applied every retrace
    filemods::init();   // file mods (user/mods): the disc's files they replace
    rt::update::init();  // a newer release on GitHub? (setting check_updates; a worker thread)
    rt::discord::init();  // Discord Rich Presence (setting discord_presence; a worker thread)
    rt::cpuspeed::init();  // SteamOS: full CPU speed while the game runs (setting full_cpu_speed)
    rt::savesync::init();  // save sync with a recomp-saves server (only with save_server.json; a worker thread)
    viSetRate(settings::appliedFps(settings::get().fps));
    profilerStart();
    diagStart();  // stall reports and perf lines in the log (profiler.cpp)
    s_t0Tb = tbNow();
    if (!memInit()) fatal("could not reserve the guest address space");
    // The disc: --disc, else the one chosen in the launcher before (setting disc_path), else the
    // usual places (findDisc: next to the program, the user folder, ...). None, or one that is not
    // Twin Snakes (USA, revision 0): the launcher (gfx::init) asks for it before anything boots.
    const bool gfxOn = !envFlag("R2_NO_GFX");
    std::string discNote;  // why the launcher asks
    sortGivenDiscs(disc, s_disc2Given);
    if (!disc.empty()) {
        if (const std::string problem = discProblem(disc); !problem.empty()) {
            logf("disc", "--disc %s: %s", disc.c_str(), problem.c_str());
            if (!gfxOn) fatal("--disc %s: %s", disc.c_str(), problem.c_str());
            discNote = "The disc image given with --disc (" + disc + ") cannot be used: " + problem;
            disc.clear();
        }
    } else if (const std::string saved = settings::get().discPath; !saved.empty()) {
        if (const std::string problem = discProblem(saved); problem.empty()) {
            disc = saved;
        } else {
            logf("disc", "the disc chosen before, %s: %s", saved.c_str(), problem.c_str());
            discNote = "The disc image chosen before (" + saved + ") cannot be used now: " + problem;
        }
    }
    if (disc.empty() && !s_disc2Given.empty() && discSecondProblem(s_disc2Given).empty())  // (only disc 2 given: disc 1 next to it)
        disc = discFindPartner(s_disc2Given, 0);
    if (disc.empty()) disc = findDisc();
    if (disc.empty())  // (only disc 2 chosen before: disc 1 next to it)
        if (const std::string d2 = settings::get().disc2Path; !d2.empty() && discSecondProblem(d2).empty())
            disc = discFindPartner(d2, 0);
#ifdef __ANDROID__
    if (disc.empty()) disc = androidDisc();
    if (disc.empty()) fatal("no disc image picked");
#endif
    if (disc.empty() && !gfxOn) fatal("no disc image: pass --disc <your Twin Snakes .iso or .rvz>");
    ra::init(disc);  // RetroAchievements: logs in meanwhile, hashes the disc once it is known (if enabled)
    // the window first: its launcher asks for the disc if there is none (and the game boots after it)
    if (gfxOn) {
        vkHdrLayerSetup();
        if (!gfx::init(argc, argv, disc, discNote) && disc.empty()) fatal("no window, and no disc image to start");
        ra::setDisc(disc);  // (the launcher's choice)
    } else {
        input::init(false);  // scripted input still works without a renderer
    }
    if (!discOpen(disc)) fatal("cannot open the disc image %s", disc.c_str());
    s_discPaths[0] = disc;
    // the release the disc is (region.cpp): its recompiled code, names and hooks
    {
        char id[7] = {};
        discRead(0, id, 6);
        const RegionCode* r = findRegion(id);
        if (!r) fatal("this disc (game ID %s) is not a release of The Twin Snakes this build was made with (%s)", id, regionList().c_str());
        selectRegion(r);
        debugRegionChosen();
        logf("disc", "release: %s (%s)", regionName(id), id);
        if (settings::palTiming()) {
            viSetRate(settings::appliedFps(settings::get().fps));
            logf("vi", "the European release counts 50 frames a second: it runs at 50 Hz, as on a PAL console");
        }
    }
    tableInit();
    // R2_CRASH_TEST=host|abort (tests): a crash right here, to see what the log says about one
    if (const char* c = getenv("R2_CRASH_TEST")) {
        if (!strcmp(c, "abort")) abort();
        if (!strcmp(c, "host")) *static_cast<volatile int*>(nullptr) = 1;
    }
    discFindSecond();
    // Disc at start (setting start_disc, GAME > GAMEPLAY; R2_BOOT_DISC2 in tests): disc 2 when its
    // image is found. The game asks for the other disc when it needs it (a save from disc 1, the story
    // moving on) and the drive gets it by itself (hle DVDChangeDiskAsync).
    if (envFlag("R2_BOOT_DISC2") || settings::get().startDisc == 2) {
        if (discInsert(1)) logf("disc", "starting from disc 2 (%s)", envFlag("R2_BOOT_DISC2") ? "R2_BOOT_DISC2" : "the setting Disc at start");
        else if (envFlag("R2_BOOT_DISC2")) fatal("R2_BOOT_DISC2: no disc 2 image");
        else logf("disc", "Disc at start is disc 2, but no disc 2 image was found: starting from disc 1");
    }
    loadFst();
    Ctx* boot = nullptr;
    threadsInit(boot);
    Ctx& c = *boot;
    const u32 entry = bootDisc();
    if (envFlag("R2_RESTART_TEST")) {  // the save importer's restart, once (the new instance runs on)
#ifdef _WIN32
        _putenv("R2_RESTART_TEST=");
#else
        unsetenv("R2_RESTART_TEST");
#endif
        restartGame();
    }
    audio::init();
    savesync::beforeBoot();  // a card the save server sent is in place before hwInit mounts it
    hwInit();
    c.msr = 0x2032;  // FP, IR, DR, RI; interrupts off until the OS enables them
    // the codes once before the game starts, as a Gecko loader applies them on the console (some
    // change code that runs before the first retrace), and the code they changed checked at once
    mods::codesBoot();
    codepatch::checkNow();
#ifdef __ANDROID__
    androidperf::startGameThread();
#endif
    logf("boot", "%u recompiled functions; jumping to %s", g_funcCount, describeAddr(entry).c_str());
    threadsRun(entry);  // the boot fiber runs the game; this thread only takes save states now
}
