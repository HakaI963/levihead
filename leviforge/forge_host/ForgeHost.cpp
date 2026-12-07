/* LeviForge Phase 1 — permanent native host.
 * Built only from resolver-verified RVAs (build-ID keyed).
 * TCP 27404, game-thread dispatch, live memory, struct inspector, Crash Guard.
 */
#include <pl/Mod.hpp>

#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <ucontext.h>
#include <sys/mman.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cmath>
#include <sys/resource.h>
#include <thread>
#include "baritone_core.hpp"
#include "baritone_settings.hpp"
#include "overlay_renderer.hpp"
#include "src2/bt_baritone.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <string>
#include <vector>
#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "offsets_generated.h"

/* Verified in /home/flux/wtmb_slabs_research (1.26.66.1, FDE starts checked).
 * Resolved by build ID and already used successfully by the WTMB native mod. */
#define FORGE_REGISTER_BLOCK_RVA 0x989f0c0
#define FORGE_REGISTER_ITEM_RVA  0x1039d434
#define FORGE_BLOCK_LOOKUP_RVA   0x10cda124
#define FORGE_STR_CTOR_RVA       0x135d4c30
#define FORGE_ITEM_GET_BLOCK_RVA 0x1091a57c
#define FORGE_GRAPHICS_RVA       0xaa39d88
#include "quickjs/quickjs.h"

extern "C" {
extern uintptr_t gCapBlock, gCapItem, gCapGraphics;
extern void *gOrigCapBlock, *gOrigCapItem, *gOrigCapGraphics, *gOrigCapLookup;
extern void cap_regblock(), cap_regitem(), cap_graphics(), cap_blocklookup();
}

uintptr_t gCapBlock = 0, gCapItem = 0, gCapGraphics = 0, gCapLookup = 0;
void *gOrigCapBlock = nullptr, *gOrigCapItem = nullptr, *gOrigCapGraphics = nullptr, *gOrigCapLookup = nullptr;

static uintptr_t gBase = 0;
static uintptr_t gSelfBase = 0;
static void *gOrigTick = nullptr, *gOrigHud = nullptr;
static std::atomic<uint64_t> gTickHits{0}, gHudHits{0}, gCmds{0};
static std::atomic<uintptr_t> gTickThis{0}, gHudThis{0};
static std::atomic<uintptr_t> gTickVptr{0}, gHudVptr{0};
static std::atomic<uintptr_t> gBlockReg{0}, gItemReg{0}, gGraphicsMgr{0};
static std::atomic<bool> gRunning{true}, gHooksInstalled{false};

struct Pending {
    std::string cmd;
    std::string reply;
    bool done = false;
};
static std::mutex gQueueLock;
static std::queue<Pending *> gQueue;
static std::condition_variable gQueueCv;
static std::string gReply;

/* forward declarations used by the JS host */
static void handle_command(const std::string &cmd);
static std::string json_escape(const std::string &s);
static sigjmp_buf gGuardJmp;
static volatile sig_atomic_t gGuardActive = 0;
static pthread_t gGuardThread;
static char gGuardOp[64] = {0};

/* ---- QuickJS-ng live VM ------------------------------------------------- */
static JSRuntime *gJSRt = nullptr;
static JSContext *gJSCtx = nullptr;
static JSValue gTickCb = JS_UNDEFINED;

static void js_log(const char *msg) {
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-js.log", "a");
    if (f) { fprintf(f, "%s\n", msg); fclose(f); }
}
static JSValue js_mc_cmd(JSContext *ctx, JSValue, int argc, JSValue *argv) {
    if (argc < 1) return JS_FALSE;
    const char *c = JS_ToCString(ctx, argv[0]);
    if (!c) return JS_FALSE;
    std::string full = std::string("cmd ") + c;
    JS_FreeCString(ctx, c);
    gReply.clear();
    handle_command(full);
    return JS_NewString(ctx, gReply.c_str());
}
static JSValue js_mc_log(JSContext *ctx, JSValue, int argc, JSValue *argv) {
    if (argc < 1) return JS_FALSE;
    const char *c = JS_ToCString(ctx, argv[0]);
    if (!c) return JS_FALSE;
    js_log(c);
    JS_FreeCString(ctx, c);
    return JS_TRUE;
}
static JSValue js_mc_mem_read(JSContext *ctx, JSValue, int argc, JSValue *argv) {
    if (argc < 2) return JS_NewString(ctx, "{}");
    unsigned long long a = (unsigned long long)JS_ToInt64(ctx, nullptr, argv[0]);
    int len = (int)JS_ToInt32(ctx, nullptr, argv[1]);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "mem_read %llx %d", a, len);
    gReply.clear();
    handle_command(cmd);
    return JS_NewString(ctx, gReply.c_str());
}
static JSValue js_mc_on(JSContext *ctx, JSValue, int argc, JSValue *argv) {
    if (argc < 2 || !JS_IsFunction(ctx, argv[1])) return JS_FALSE;
    const char *name = JS_ToCString(ctx, argv[0]);
    bool ok = false;
    if (name && !strcmp(name, "tick")) {
        if (!JS_IsUndefined(gTickCb)) JS_FreeValue(ctx, gTickCb);
        gTickCb = JS_DupValue(ctx, argv[1]);
        ok = true;
    }
    if (name) JS_FreeCString(ctx, name);
    return ok ? JS_TRUE : JS_FALSE;
}
static void register_js_api(JSContext *ctx) {
    JSValue mc = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, mc, "cmd", JS_NewCFunction(ctx, js_mc_cmd, "cmd", 1));
    JS_SetPropertyStr(ctx, mc, "log", JS_NewCFunction(ctx, js_mc_log, "log", 1));
    JS_SetPropertyStr(ctx, mc, "mem", JS_NewCFunction(ctx, js_mc_mem_read, "read", 2));
    JS_SetPropertyStr(ctx, mc, "on", JS_NewCFunction(ctx, js_mc_on, "on", 2));
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "mc", mc);
    JS_FreeValue(ctx, global);
}
static void init_js_api() {
    gJSRt = JS_NewRuntime();
    gJSCtx = JS_NewContext(gJSRt);
    register_js_api(gJSCtx);
}
struct EvalJob { std::string code; std::string reply; };
static void *eval_thread(void *arg) {
    EvalJob *job = (EvalJob *)arg;
    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = JS_NewContext(rt);
    register_js_api(ctx);
    JSValue v = JS_Eval(ctx, job->code.data(), job->code.size(), "<leviforge>",
                        JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) {
        JSValue ex = JS_GetException(ctx);
        JSValue st = JS_GetPropertyStr(ctx, ex, "message");
        const char *t = JS_ToCString(ctx, st);
        job->reply = std::string("{\"ok\":false,\"error\":\"") +
                     (t ? t : "JS exception") + "\"}";
        if (t) JS_FreeCString(ctx, t);
        JS_FreeValue(ctx, st); JS_FreeValue(ctx, ex);
    } else {
        const char *r = JS_ToCString(ctx, v);
        job->reply = std::string("{\"ok\":true,\"result\":\"") +
                     (r ? r : "") + "\"}";
        if (r) JS_FreeCString(ctx, r);
        JS_FreeValue(ctx, v);
    }
    JS_FreeContext(ctx); JS_FreeRuntime(rt);
    return nullptr;
}
static std::string js_eval_hot(const std::string &code) {
    EvalJob job;
    job.code = code;
    if (job.code.size() >= 2 && job.code.front() == '"' && job.code.back() == '"')
        job.code = job.code.substr(1, job.code.size() - 2);
    pthread_attr_t attr; pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, eval_thread, &job) != 0) {
        pthread_attr_destroy(&attr);
        return "{\"ok\":false,\"error\":\"js thread failed\"}";
    }
    pthread_attr_destroy(&attr);
    pthread_join(th, nullptr);
    return job.reply;
}
static std::string js_eval_code(const char *code, size_t len, const char *name) {
    { std::string m = std::string("eval: ") + std::string(code, len); js_log(m.c_str()); }
    JSValue v = JS_Eval(gJSCtx, code, len, name, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) {
        JSValue ex = JS_GetException(gJSCtx);
        JSValue st = JS_GetPropertyStr(gJSCtx, ex, "stack");
        if (!JS_IsString(st)) { JS_FreeValue(gJSCtx, st); st = JS_GetPropertyStr(gJSCtx, ex, "message"); }
        const char *text = JS_ToCString(gJSCtx, st);
        std::string err = text ? text : "JS exception";
        if (text) JS_FreeCString(gJSCtx, text);
        JS_FreeValue(gJSCtx, st);
        JS_FreeValue(gJSCtx, ex);
        return "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}";
    }
    const char *r = JS_ToCString(gJSCtx, v);
    std::string out = r ? r : "";
    if (r) JS_FreeCString(gJSCtx, r);
    JS_FreeValue(gJSCtx, v);
    return "{\"ok\":true,\"result\":\"" + json_escape(out) + "\"}";
}
static void js_tick() {
    if (JS_IsUndefined(gTickCb) || !gJSCtx) return;
    if (sigsetjmp(gGuardJmp, 1) == 0) {
        gGuardThread = pthread_self();
        strcpy(gGuardOp, "js_tick");
        gGuardActive = 1;
        JSValue r = JS_Call(gJSCtx, gTickCb, JS_UNDEFINED, 0, nullptr);
        if (JS_IsException(r)) {
            JSValue ex = JS_GetException(gJSCtx);
            JS_FreeValue(gJSCtx, ex);
        } else JS_FreeValue(gJSCtx, r);
        gGuardActive = 0;
    } else {
        gGuardActive = 0;
        js_log("js tick fault quarantined");
    }
}

/* ---- Crash Guard ------------------------------------------------------- */
struct Fault {
    bool valid = false;
    int sig = 0;
    uintptr_t addr = 0, pc = 0, lr = 0, sp = 0;
    uintptr_t mcpe_rva = 0, self_rva = 0;
    uint64_t regs[31] = {0};
    char op[64] = {0};
};
static Fault gFault;
static std::atomic<int> gFaultCount{0};
struct sigaction gOldSig[8] = {};
static int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
static char gQuarantine[16][64] = {};

static void quarantine_op(const char *op) {
    if (!op) return;
    for (auto &slot : gQuarantine) {
        if (slot[0] == 0) { strncpy(slot, op, sizeof(slot) - 1); return; }
        if (!strcmp(slot, op)) return;
    }
}
static bool is_quarantined(const char *op) {
    if (!op) return false;
    for (auto &slot : gQuarantine)
        if (slot[0] && !strcmp(slot, op)) return true;
    return false;
}

static void chain_old(int sig, siginfo_t *si, void *ctx) {
    for (int i = 0; i < 5; i++) {
        if (kSignals[i] != sig) continue;
        if (gOldSig[i].sa_flags & SA_SIGINFO) {
            if (gOldSig[i].sa_sigaction) { gOldSig[i].sa_sigaction(sig, si, ctx); return; }
        } else if (gOldSig[i].sa_handler && gOldSig[i].sa_handler != SIG_IGN &&
                   gOldSig[i].sa_handler != SIG_DFL) {
            gOldSig[i].sa_handler(sig);
            return;
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void guard_handler(int sig, siginfo_t *si, void *uctx) {
    if (gGuardActive && pthread_equal(pthread_self(), gGuardThread)) {
        ucontext_t *uc = (ucontext_t *)uctx;
        gFault.valid = true;
        gFault.sig = sig;
        gFault.addr = (uintptr_t)(si ? si->si_addr : nullptr);
        gFault.pc = (uintptr_t)uc->uc_mcontext.pc;
        gFault.lr = (uintptr_t)uc->uc_mcontext.regs[30];
        gFault.sp = (uintptr_t)uc->uc_mcontext.sp;
        for (int i = 0; i < 31; i++) gFault.regs[i] = (uint64_t)uc->uc_mcontext.regs[i];
        gFault.mcpe_rva = gBase ? gFault.pc - gBase : 0;
        gFault.self_rva = gSelfBase ? gFault.pc - gSelfBase : 0;
        strncpy(gFault.op, gGuardOp, sizeof(gFault.op) - 1);
        gFaultCount++;
        quarantine_op(gGuardOp);
        gGuardActive = 0;
        {
            // Diagnostic dump (write(2) only; handler context).
            char db[8192];
            int off = snprintf(db, sizeof(db),
                "[guard] sig=%d addr=0x%llx pc=0x%llx lr=0x%llx sp=0x%llx op=%s self=0x%llx mcpe=0x%llx\n",
                sig, (unsigned long long)gFault.addr, (unsigned long long)gFault.pc,
                (unsigned long long)gFault.lr, (unsigned long long)gFault.sp,
                gFault.op, (unsigned long long)gSelfBase, (unsigned long long)gBase);
            if (off > 0 && off < (int)sizeof(db) - 24)
                off += snprintf(db + off, sizeof(db) - off, "[guard] regs:");
            for (int i = 0; i < 31 && off > 0 && off < (int)sizeof(db) - 24; i++)
                off += snprintf(db + off, sizeof(db) - off, " x%d=0x%llx", i,
                                (unsigned long long)gFault.regs[i]);
            if (off > 0 && off < (int)sizeof(db) - 24)
                off += snprintf(db + off, sizeof(db) - off, "\n[guard] stack:");
            {
                uintptr_t *spp = (uintptr_t *)gFault.sp;
                for (int i = 0; i < 64 && spp && off > 0 && off < (int)sizeof(db) - 24; i++)
                    off += snprintf(db + off, sizeof(db) - off, " 0x%llx",
                                    (unsigned long long)spp[i]);
            }
            if (off > 0) {
                if (off >= (int)sizeof(db)) off = (int)sizeof(db) - 1;
                db[off++] = '\n';
                int fd = open("/data/user/0/org.levimc.launcher/files/baritone-src2.log",
                              O_WRONLY | O_CREAT | O_APPEND, 0644);
                if (fd >= 0) { ssize_t wr = write(fd, db, (size_t)off); (void)wr; close(fd); }
            }
        }
        siglongjmp(gGuardJmp, 1);
    }
    chain_old(sig, si, uctx);
}

static void init_crash_guard() {
    static char stack[1024 * 256];
    stack_t ss{}; ss.ss_sp = stack; ss.ss_size = sizeof(stack); ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);
    for (int i = 0; i < 5; i++) {
        struct sigaction sa{};
        sa.sa_sigaction = guard_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(kSignals[i], &sa, &gOldSig[i]);
    }
}

static std::string fault_json() {
    char b[1024];
    snprintf(b, sizeof(b),
        "{\"ok\":false,\"fault_caught\":true,\"signal\":%d,\"addr\":\"0x%llx\","
        "\"pc\":\"0x%llx\",\"lr\":\"0x%llx\",\"sp\":\"0x%llx\","
        "\"mcpe_rva\":\"0x%llx\",\"host_rva\":\"0x%llx\",\"op\":\"%s\","
        "\"quarantined\":true,\"count\":%d}",
        gFault.sig, (unsigned long long)gFault.addr, (unsigned long long)gFault.pc,
        (unsigned long long)gFault.lr, (unsigned long long)gFault.sp,
        (unsigned long long)gFault.mcpe_rva, (unsigned long long)gFault.self_rva,
        gFault.op, gFaultCount.load());
    return b;
}

/* ---- ELF / maps ------------------------------------------------------- */
static int find_base_cb(struct dl_phdr_info *info, size_t, void *data) {
    const char *want = (const char *)data;
    if (info->dlpi_name && strstr(info->dlpi_name, want)) {
        *(uintptr_t *)data = (uintptr_t)info->dlpi_addr;
        return 1;
    }
    return 0;
}
static uintptr_t lib_base(const char *name) {
    uintptr_t b = 0;
    // Safe: pass a temporary buffer, not the address as data.
    struct Ctx { const char *name; uintptr_t out; } ctx{name, 0};
    dl_iterate_phdr([](struct dl_phdr_info *info, size_t, void *d) -> int {
        auto *c = (Ctx *)d;
        if (info->dlpi_name && strstr(info->dlpi_name, c->name)) {
            c->out = (uintptr_t)info->dlpi_addr; return 1;
        }
        return 0;
    }, &ctx);
    (void)b;
    return ctx.out;
}

static bool verify_build_id() {
    if (!gBase) return false;
    auto *eh = (Elf64_Ehdr *)gBase;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG)) return false;
    auto *ph = (Elf64_Phdr *)(gBase + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_NOTE) continue;
        uint8_t *p = (uint8_t *)(gBase + ph[i].p_vaddr);
        uint8_t *end = p + ph[i].p_memsz;
        while (p + 12 <= end) {
            uint32_t nsz = *(uint32_t *)p, dsz = *(uint32_t *)(p + 4);
            uint32_t typ = *(uint32_t *)(p + 8);
            p += 12;
            if (p + nsz > end) break;
            if (typ == 3 && nsz >= 4 && !memcmp(p, "GNU", 4)) {
                uint8_t *d = p + ((nsz + 3) & ~3u);
                char hex[128] = {0};
                for (uint32_t j = 0; j < dsz && j < 40; j++)
                    snprintf(hex + j * 2, 3, "%02x", d[j]);
                return !strcmp(hex, FORGE_BUILD_ID);
            }
            p += (nsz + 3) & ~3u;
            p += (dsz + 3) & ~3u;
        }
    }
    return false;
}

struct Map { uintptr_t lo, hi; std::string perms, path; };
static std::vector<Map> gMapsCache;
/* Android 16 arm64 runs with MTE: heap pointers carry a top-byte tag
 * (e.g. 0xb4000070320a27e0 -> real VA 0x70320a27e0). Dereferences are fine
 * in-process (TBI), but /proc/self/maps is untagged, so normalize first. */
static inline uintptr_t untag_addr(uintptr_t a) { return a & 0x00FFFFFFFFFFFFFFULL; }
static bool cached_ok(uintptr_t addr, size_t len, const char *perm) {
    addr = untag_addr(addr);
    for (auto &m : gMapsCache) {
        if (addr < m.lo || addr + len > m.hi) continue;
        if (perm && m.perms.find(perm) == std::string::npos) continue;
        return true;
    }
    return false;
}
static std::vector<Map> read_maps() {
    std::vector<Map> out;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return out;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long lo, hi;
        char perms[16] = {0}, path[512] = {0};
        if (sscanf(line, "%llx-%llx %15s %*s %*s %*s %511[^\n]",
                   &lo, &hi, perms, path) < 3) continue;
        out.push_back({(uintptr_t)lo, (uintptr_t)hi, perms, path});
    }
    fclose(f);
    return out;
}
/* /proc/self/maps is re-read at most every 2 s: this process has thousands of
 * mappings and parsing them per pointer check made bulk block scans take
 * minutes. */
static std::mutex gMapsMutex;
static uint64_t gMapsStamp = 0;
static void maps_refresh_locked() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (gMapsCache.empty() || now - gMapsStamp > 2000) {
        gMapsCache = read_maps();
        gMapsStamp = now;
    }
}
static bool in_maps(uintptr_t addr, size_t len, const char *perm,
                    const char *scope, const Map *m = nullptr) {
    addr = untag_addr(addr);
    if (m) return addr >= m->lo && addr + len <= m->hi;
    std::unique_lock<std::mutex> mapsLock(gMapsMutex);
    maps_refresh_locked();
    // gMapsCache is sorted by lo (proc maps order): binary search candidate.
    int loI = 0, hiI = (int)gMapsCache.size() - 1, cand = -1;
    while (loI <= hiI) {
        int mid = (loI + hiI) >> 1;
        if (gMapsCache[mid].lo <= addr) { cand = mid; loI = mid + 1; }
        else hiI = mid - 1;
    }
    if (cand < 0) return false;
    {
        auto &x = gMapsCache[cand];
        if (addr + len > x.hi) return false;
        if (perm && x.perms.find(perm) == std::string::npos) return false;
        if (scope && !strcmp(scope, "mc") &&
            x.path.find("libminecraftpe.so") == std::string::npos) return false;
        if (scope && !strcmp(scope, "heap") &&
            x.path != "[heap]" && x.path.find("[anon:") == std::string::npos &&
            !x.path.empty()) return false;
        return true;
    }
}

/* ---- Engine RPC (local control socket) -------------------------------- */
static std::string engine_rpc(const std::string &json) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return "{\"ok\":false,\"error\":\"socket\"}";
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = 0;
    strcpy(addr.sun_path + 1, "levihead.engine");
    socklen_t len = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 +
                                strlen("levihead.engine"));
    if (connect(fd, (sockaddr *)&addr, len) != 0) {
        close(fd);
        return "{\"ok\":false,\"error\":\"engine socket unavailable\"}";
    }
    std::string line = json + "\n";
    send(fd, line.data(), line.size(), 0);
    char buf[8192]; ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    close(fd);
    if (n <= 0) return "{\"ok\":false,\"error\":\"engine timeout\"}";
    buf[n] = 0;
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

/* ---- Commands --------------------------------------------------------- */
static std::vector<uintptr_t> gScanResults[16];
static int gScanNext = 0;

static std::string json_escape(const std::string &s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

static void cmd_mem_read(const std::string &cmd) {
    unsigned long long a = 0; int len = 0;
    if (sscanf(cmd.c_str(), "mem_read %llx %d", &a, &len) != 2 || len <= 0 || len > 4096) {
        gReply = "{\"ok\":false,\"error\":\"usage: mem_read ADDR LEN\"}"; return;
    }
    if (!in_maps((uintptr_t)a, (size_t)len, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"unreadable VMA\"}"; return;
    }
    unsigned char buf[4096];
    memcpy(buf, (void *)(uintptr_t)a, len);
    char hex[8192] = {0};
    for (int i = 0; i < len; i++) snprintf(hex + i * 2, 3, "%02x", buf[i]);
    char b[8700];
    snprintf(b, sizeof(b), "{\"ok\":true,\"addr\":\"0x%llx\",\"len\":%d,\"hex\":\"%s\"}",
             a, len, hex);
    gReply = b;
}

static void cmd_mem_write(const std::string &cmd) {
    unsigned long long a = 0;
    char hex[8192] = {0};
    if (sscanf(cmd.c_str(), "mem_write %llx %8191s", &a, hex) != 2) {
        gReply = "{\"ok\":false,\"error\":\"usage: mem_write ADDR HEX\"}"; return;
    }
    size_t n = strlen(hex) / 2;
    if (!n || n > 4096 || !in_maps((uintptr_t)a, n, "w", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"bad or unwritable VMA\"}"; return;
    }
    unsigned char buf[4096];
    for (size_t i = 0; i < n; i++) sscanf(hex + i * 2, "%2hhx", &buf[i]);
    memcpy((void *)(uintptr_t)a, buf, n);
    char b[256];
    snprintf(b, sizeof(b), "{\"ok\":true,\"addr\":\"0x%llx\",\"len\":%zu}", a, n);
    gReply = b;
}

static void cmd_mem_search(const std::string &cmd) {
    char type[16] = {0}, scope[16] = {0}, value[256] = {0};
    if (sscanf(cmd.c_str(), "mem_search %15s %255s %15s", type, value, scope) != 3) {
        gReply = "{\"ok\":false,\"error\":\"usage: mem_search TYPE VALUE SCOPE\"}"; return;
    }
    int id = gScanNext++ & 15;
    gScanResults[id].clear();
    std::vector<uint8_t> pat;
    long long iv = strtoll(value, nullptr, 0);
    double fv = strtod(value, nullptr);
    if (!strcmp(type, "i8")) pat = {(uint8_t)iv};
    else if (!strcmp(type, "i16")) { uint16_t v = (uint16_t)iv; pat.assign((uint8_t*)&v,(uint8_t*)&v+2); }
    else if (!strcmp(type, "i32")) { uint32_t v = (uint32_t)iv; pat.assign((uint8_t*)&v,(uint8_t*)&v+4); }
    else if (!strcmp(type, "i64")) { uint64_t v = (uint64_t)iv; pat.assign((uint8_t*)&v,(uint8_t*)&v+8); }
    else if (!strcmp(type, "f32")) { float v = (float)fv; pat.assign((uint8_t*)&v,(uint8_t*)&v+4); }
    else if (!strcmp(type, "f64")) { double v = fv; pat.assign((uint8_t*)&v,(uint8_t*)&v+8); }
    else if (!strcmp(type, "str")) pat.assign(value, value + strlen(value));
    else if (!strcmp(type, "aob")) {
        char *p = value;
        while (*p) { unsigned v = 0; if (sscanf(p, "%2x", &v) != 1) break; pat.push_back((uint8_t)v); p += 2; while (*p == ' ') p++; }
    } else { gReply = "{\"ok\":false,\"error\":\"unknown type\"}"; return; }
    size_t hits = 0;
    for (auto &m : read_maps()) {
        if (m.perms.find('r') == std::string::npos) continue;
        if (!strcmp(scope, "mc") && m.path.find("libminecraftpe.so") == std::string::npos) continue;
        if (!strcmp(scope, "heap") && m.path != "[heap]" &&
            m.path.find("[anon:") == std::string::npos && !m.path.empty()) continue;
        for (uintptr_t a = m.lo; a + pat.size() <= m.hi; a += 0x100000) {
            size_t chunk = 0x100000;
            if (a + chunk > m.hi) chunk = m.hi - a;
            if (chunk < pat.size()) continue;
            std::vector<uint8_t> buf(chunk);
            memcpy(buf.data(), (void *)a, chunk);
            for (size_t i = 0; i + pat.size() <= chunk; i++) {
                if (!memcmp(buf.data() + i, pat.data(), pat.size())) {
                    gScanResults[id].push_back(a + i);
                    hits++;
                    if (hits >= 4096) break;
                }
            }
            if (hits >= 4096) break;
        }
        if (hits >= 4096) break;
    }
    char b[256];
    snprintf(b, sizeof(b), "{\"ok\":true,\"scan_id\":%d,\"hits\":%zu,\"sample\":\"0x%llx\"}",
             id, hits, hits ? (unsigned long long)gScanResults[id][0] : 0ULL);
    gReply = b;
}

static void cmd_mem_ptr_chain(const std::string &cmd) {
    unsigned long long a = 0;
    char offs[256] = {0};
    if (sscanf(cmd.c_str(), "mem_ptr_chain %llx %255s", &a, offs) != 2) {
        gReply = "{\"ok\":false,\"error\":\"usage: mem_ptr_chain BASE OFF,OFF,...\"}"; return;
    }
    uintptr_t p = (uintptr_t)a;
    char *tok = strtok(offs, ",");
    while (tok) {
        long long o = strtoll(tok, nullptr, 0);
        if (!in_maps(p, 8, "r", nullptr)) { gReply = "{\"ok\":false,\"error\":\"bad chain\"}"; return; }
        p = *(uintptr_t *)(p + (uintptr_t)o);
        tok = strtok(nullptr, ",");
    }
    char b[128];
    snprintf(b, sizeof(b), "{\"ok\":true,\"result\":\"0x%llx\"}", (unsigned long long)p);
    gReply = b;
}

static bool find_bytes(const std::string &needle, std::vector<uintptr_t> &out,
                       int limit = 8) {
    out.clear();
    for (auto &m : gMapsCache) {
        if (m.perms.find('r') == std::string::npos) continue;
        if ((int)out.size() >= limit) break;
        for (uintptr_t a = m.lo; a < m.hi && (int)out.size() < limit; a += 0x100000) {
            size_t chunk = 0x100000;
            if (a + chunk > m.hi) chunk = m.hi - a;
            if (chunk < needle.size()) continue;
            std::vector<uint8_t> buf(chunk);
            memcpy(buf.data(), (void *)a, chunk);
            for (size_t i = 0; i + needle.size() <= chunk; i++) {
                if (!memcmp(buf.data() + i, needle.data(), needle.size())) {
                    out.push_back(a + i);
                    if ((int)out.size() >= limit) break;
                }
            }
        }
    }
    return !out.empty();
}

static bool is_known_vt(uintptr_t v) {
    uintptr_t rva = v - gBase;
    for (auto x : kBlockVts) if (rva == x) return true;
    for (auto x : kItemVts) if (rva == x) return true;
    for (auto x : kGfxVts) if (rva == x) return true;
    return false;
}

static bool is_mc_addr(uintptr_t v) {
    for (auto &m : gMapsCache)
        if (m.path.find("libminecraftpe.so") != std::string::npos &&
            v >= m.lo && v < m.hi && m.perms.find('r') != std::string::npos)
            return true;
    return false;
}
static void find_ptrs_to(uintptr_t value, std::vector<uintptr_t> &out,
                         int limit, time_t deadline) {
    out.clear();
    uint8_t pat[8];
    memcpy(pat, &value, 8);
    for (auto &m : gMapsCache) {
        if (m.perms.find('w') == std::string::npos) continue;
        bool anon = m.path.empty() || m.path == "[heap]" ||
                    m.path.find("[anon:") == std::string::npos ? false : true;
        if (!anon && m.path != "[heap]" && !m.path.empty()) continue;
        if (time(nullptr) > deadline) return;
        for (uintptr_t a = m.lo; a + 8 <= m.hi && (int)out.size() < limit; a += 0x100000) {
            size_t chunk = 0x100000;
            if (a + chunk > m.hi) chunk = m.hi - a;
            std::vector<uint8_t> buf(chunk);
            memcpy(buf.data(), (void *)a, chunk);
            for (size_t i = 0; i + 8 <= chunk; i++) {
                if (!memcmp(buf.data() + i, pat, 8)) {
                    out.push_back(a + i);
                    if ((int)out.size() >= limit) return;
                }
            }
            if (time(nullptr) > deadline) return;
        }
    }
}
static void cmd_inspect_block(const std::string &cmd) {
    char name[256] = {0};
    if (sscanf(cmd.c_str(), "inspect_block %255s", name) != 1) {
        gReply = "{\"ok\":false,\"error\":\"usage: inspect_block NAME\"}"; return;
    }
    gMapsCache = read_maps();
    time_t deadline = time(nullptr) + 4;
    uintptr_t s = 0;
    if (!strcmp(name, "minecraft:chest")) {
        s = gBase + FORGE_CHEST_STR_VA;
    } else {
        std::vector<uintptr_t> found;
        if (!find_bytes(name, found, 2) || time(nullptr) > deadline) {
            gReply = "{\"ok\":false,\"error\":\"name scan timed out\"}"; return;
        }
        s = found[0];
    }
    std::vector<uintptr_t> candidates;
    find_ptrs_to(s, candidates, 64, deadline);
    find_ptrs_to(s - 8, candidates, 64, deadline);
    for (uintptr_t a : candidates) {
        for (uintptr_t o = (a > 0x400 ? a - 0x400 : 0);
             o < a + 0x400; o += 8) {
            if (!cached_ok(o, 8, "r")) continue;
            uintptr_t v = *(uintptr_t *)o;
            if (!v || !is_mc_addr(v) || !is_known_vt(v)) continue;
            char b[512];
            snprintf(b, sizeof(b),
                "{\"ok\":true,\"class\":\"BlockType/Item\",\"ptr\":\"0x%llx\","
                "\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\","
                "\"string\":\"%s\",\"string_addr\":\"0x%llx\","
                "\"confidence\":\"pointer-to-name-near-vptr\",\"candidates\":%zu}",
                (unsigned long long)o, (unsigned long long)v,
                (unsigned long long)(v - gBase), name,
                (unsigned long long)s, candidates.size());
            gReply = b;
            return;
        }
        if (time(nullptr) > deadline) break;
    }
    // Fallback: live BlockType instance scan (bounded). This proves the
    // struct inspector can find real registry objects even when the name is
    // referenced by hash rather than by pointer.
    for (auto vt_rva : kBlockVts) {
        uintptr_t want = gBase + vt_rva;
        uint8_t pat[8]; memcpy(pat, &want, 8);
        for (auto &m : gMapsCache) {
            if (m.perms.find('r') == std::string::npos) continue;
            if (time(nullptr) > deadline + 2) break;
            for (uintptr_t a = m.lo; a + 8 <= m.hi; a += 0x100000) {
                size_t chunk = 0x100000;
                if (a + chunk > m.hi) chunk = m.hi - a;
                std::vector<uint8_t> buf(chunk);
                memcpy(buf.data(), (void *)a, chunk);
                for (size_t i = 0; i + 8 <= chunk; i += 8) {
                    if (memcmp(buf.data() + i, pat, 8)) continue;
                    uintptr_t obj = a + i;
                    char b[512];
                    snprintf(b, sizeof(b),
                        "{\"ok\":true,\"class\":\"BlockType\",\"ptr\":\"0x%llx\","
                        "\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\","
                        "\"name_requested\":\"%s\",\"string_addr\":\"0x%llx\","
                        "\"association\":\"first-live-BlockType-instance\","
                        "\"confidence\":\"registry-scan\"}",
                        (unsigned long long)obj, (unsigned long long)want,
                        (unsigned long long)vt_rva, name,
                        (unsigned long long)s);
                    gReply = b;
                    return;
                }
            }
        }
    }
    char b[512];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"class\":\"BlockType (static RVA resolved)\","
        "\"name\":\"%s\",\"string_addr\":\"0x%llx\",\"live_instance\":false,"
        "\"vtable_rvas\":[\"0x%llx\",\"0x%llx\",\"0x%llx\",\"0x%llx\"],"
        "\"note\":\"live vptr binding pending; static build-ID resolved\"}",
        name, (unsigned long long)s,
        (unsigned long long)kBlockVts[0], (unsigned long long)kBlockVts[1],
        (unsigned long long)kBlockVts[2], (unsigned long long)kBlockVts[3]);
    gReply = b;
}

static void cmd_control(const std::string &cmd) {
    size_t p = cmd.find(' ');
    if (p == std::string::npos) { gReply = "{\"ok\":false,\"error\":\"usage: control JSON\"}"; return; }
    gReply = engine_rpc(cmd.substr(p + 1));
}
static void cmd_slash(const std::string &cmd) {
    size_t p = cmd.find(' ');
    if (p == std::string::npos) { gReply = "{\"ok\":false,\"error\":\"usage: cmd /command\"}"; return; }
    std::string c = cmd.substr(p + 1);
    if (!c.empty() && c[0] == '/') c.erase(0, 1);
    // URL-encode spaces and percent signs (Bedrock URI parser).
    std::string enc;
    for (char ch : c) {
        if (ch == ' ') enc += "%20";
        else if (ch == '%') enc += "%25";
        else if (ch == '\'') enc += "%27";
        else enc += ch;
    }
    char vid[32] = "7";
    FILE *f = fopen("/data/user/0/dev.levihead.terminal/files/vd_id.txt", "r");
    if (f) { if (fscanf(f, "%31s", vid) != 1) strcpy(vid, "7"); fclose(f); }
    char shell[1024];
    snprintf(shell, sizeof(shell),
        "am start --display %s -f 0x20000000 -a android.intent.action.VIEW "
        "-d 'minecraft://slashcommand/%s' "
        "-n org.levimc.launcher/.core.minecraft.MinecraftActivity",
        vid, enc.c_str());
    gReply = engine_rpc("{\"action\":\"exec\",\"command\":\"" +
                        json_escape(shell) + "\"}");
}
/* ---- In-process world navigation (same PID, no force-stop) ------------- */
static void touch_tap(int x, int y, int ms = 60) {
    char b[256];
    snprintf(b, sizeof(b),
        "{\"action\":\"touch\",\"kind\":\"down\",\"index\":0,\"pointers\":[[0,%d,%d]]}", x, y);
    engine_rpc(b);
    usleep(ms * 1000);
    snprintf(b, sizeof(b),
        "{\"action\":\"touch\",\"kind\":\"up\",\"index\":0,\"pointers\":[[0,%d,%d]]}", x, y);
    engine_rpc(b);
}
static void key_event(int code) {
    char b[128];
    snprintf(b, sizeof(b), "{\"action\":\"key\",\"keyCode\":%d}", code);
    engine_rpc(b);
}
static std::string url_encode(const std::string &s) {
    std::string enc;
    for (unsigned char ch : s) {
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') enc += (char)ch;
        else { char b[8]; snprintf(b, sizeof(b), "%%%02X", ch); enc += b; }
    }
    return enc;
}
static std::string run_shell(const std::string &c) {
    FILE *p = popen(c.c_str(), "r");
    if (!p) return "{\"rc\":-1,\"output\":\"popen failed\"}";
    std::string out; char buf[512]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    int rc = pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return "{\"rc\":" + std::to_string(rc) + ",\"output\":\"" + json_escape(out) + "\"}";
}
/* Deliver Minecraft's own connect URI to the RUNNING activity as SINGLE_TOP.
 * Runs `am` from THIS process (the game's own uid owns MinecraftActivity), so
 * no launchDisplayId permission check and no second activity instance. */
static std::string deliver_connect_uri(const std::string &world) {
    char shell[1024];
    snprintf(shell, sizeof(shell),
        "am start -f 0x20000000 -a android.intent.action.VIEW "
        "-d 'minecraft://connect/?localWorld=%s' "
        "-n org.levimc.launcher/.core.minecraft.MinecraftActivity 2>&1",
        url_encode(world).c_str());
    return run_shell(shell);
}
static void cmd_world_enter(const std::string &cmd) {
    std::string name = cmd.size() > 12 ? cmd.substr(12) : "";
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
    if (name.empty()) { gReply = "{\"ok\":false,\"error\":\"usage: world_enter NAME\"}"; return; }
    std::string r = deliver_connect_uri(name);
    char b[768];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"action\":\"world_enter\",\"world\":\"%s\",\"pid\":%d,"
        "\"force_stopped\":false,\"engine\":%s}",
        json_escape(name).c_str(), (int)getpid(), r.c_str());
    gReply = b;
}
static void cmd_world_exit_touch(const std::string &cmd) {
    int x = 0, y = 0;
    sscanf(cmd.c_str(), "world_exit %d %d", &x, &y);
    key_event(111);          // ESC -> pause menu
    usleep(900000);
    if (x > 0 && y > 0) { touch_tap(x, y); usleep(700000); }
    char b[512];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"action\":\"world_exit_touch\",\"pid\":%d,\"force_stopped\":false,"
        "\"steps\":[\"ESC pause\",\"tap %d,%d\"],\"note\":\"tap coords tune the Save & Quit button\"}",
        (int)getpid(), x, y);
    gReply = b;
}

/* ---- ClientInstance resolution + native world_exit ----------------------
 * Live-verified chain on 1.26.66.1 (build e96ddd68...):
 *   HudScreenController* (tick/hud hook x0)   vtable 0x139bc940
 *     +0x8d8 -> ClientInstanceScreenModel*     vtable 0x13982b88
 *        +0x58 -> ClientInstance*              vtable 0x138909e0
 * ClientInstance vtable slot 24 (offset 0xc0) = FDE 0x9b7b418:
 *   signature (this, bool switchScreen, bool sync); the prologue captures
 *   w1/w2 and the body toggles the leave-state flags +0x6e3/+0x6e5 whose
 *   getters are slots 47/48/49 (ldrb w0,[x0,#0x6e3|0x6e5|0x6e6]; ret).
 * Called on the game thread (drain_queue) under the Crash Guard. */
static constexpr uintptr_t kHudScreenVt = 0x139bc940;
static constexpr uintptr_t kCiScreenModelVt = 0x13982b88;
static constexpr uintptr_t kClientInstanceVts[] =
    {0x138909e0, 0x13891790, 0x138917a8, 0x138917e8, 0x13891850, 0x13891888};
static constexpr int kRequestLeaveGameSlot = 24;
static std::atomic<uintptr_t> gClientInstance{0};

static uintptr_t resolve_client_instance(uintptr_t *outModel, uintptr_t *outHud) {
    uintptr_t hud = gHudThis.load();
    uintptr_t model = 0, ci = 0;
    if (outHud) *outHud = hud;
    if (hud && in_maps(hud, 8, "r", nullptr) && *(uintptr_t *)hud == gBase + kHudScreenVt) {
        if (in_maps(hud + 0x8d8, 8, "r", nullptr)) model = *(uintptr_t *)(hud + 0x8d8);
    }
    if (outModel) *outModel = model;
    if (model && in_maps(model, 8, "r", nullptr) && *(uintptr_t *)model == gBase + kCiScreenModelVt) {
        if (in_maps(model + 0x58, 8, "r", nullptr)) ci = *(uintptr_t *)(model + 0x58);
    }
    if (ci) {
        uintptr_t vp = in_maps(ci, 8, "r", nullptr) ? *(uintptr_t *)ci : 0;
        bool ok = false;
        for (auto v : kClientInstanceVts) if (vp == gBase + v) ok = true;
        if (!ok) ci = 0;
    }
    if (ci) gClientInstance.store(ci);
    return ci;
}

static void cmd_ci_state() {
    uintptr_t model = 0, hud = 0;
    uintptr_t ci = resolve_client_instance(&model, &hud);
    if (!ci) {
        char b[384];
        snprintf(b, sizeof(b),
            "{\"ok\":false,\"error\":\"ClientInstance not resolved\","
            "\"hud\":\"0x%llx\",\"model\":\"0x%llx\"}",
            (unsigned long long)hud, (unsigned long long)model);
        gReply = b; return;
    }
    uintptr_t vt = *(uintptr_t *)ci;
    uintptr_t slot = in_maps(vt + kRequestLeaveGameSlot * 8, 8, "r", "mc")
        ? *(uintptr_t *)(vt + kRequestLeaveGameSlot * 8) : 0;
    unsigned char f6e3 = 0, f6e5 = 0, f6e6 = 0, f2b1 = 0;
    if (in_maps(ci, 0x6f0, "r", nullptr)) {
        unsigned char *q = (unsigned char *)ci;
        f6e3 = q[0x6e3]; f6e5 = q[0x6e5]; f6e6 = q[0x6e6]; f2b1 = q[0x2b1];
    }
    char b[640];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"hud\":\"0x%llx\",\"model\":\"0x%llx\",\"ci\":\"0x%llx\","
        "\"vptr_rva\":\"0x%llx\",\"slot24\":\"0x%llx\",\"slot24_rva\":\"0x%llx\","
        "\"f6e3\":%u,\"f6e5\":%u,\"f6e6\":%u,\"f2b1\":%u,\"pid\":%d}",
        (unsigned long long)hud, (unsigned long long)model, (unsigned long long)ci,
        (unsigned long long)(vt - gBase), (unsigned long long)slot,
        (unsigned long long)(slot ? slot - gBase : 0),
        f6e3, f6e5, f6e6, f2b1, (int)getpid());
    gReply = b;
}

static void cmd_world_exit_native(const std::string &cmd) {
    int a1 = 1, a2 = 0;
    sscanf(cmd.c_str(), "world_exit %d %d", &a1, &a2);
    uintptr_t model = 0, hud = 0;
    uintptr_t ci = resolve_client_instance(&model, &hud);
    uintptr_t slot = 0, vt = 0;
    if (ci) {
        vt = *(uintptr_t *)ci;
        if (in_maps(vt + kRequestLeaveGameSlot * 8, 8, "r", "mc"))
            slot = *(uintptr_t *)(vt + kRequestLeaveGameSlot * 8);
    }
    if (!ci || !slot || !in_maps(slot, 4, "x", "mc")) {
        char b[448];
        snprintf(b, sizeof(b),
            "{\"ok\":false,\"error\":\"world_exit unresolved\",\"hud\":\"0x%llx\","
            "\"model\":\"0x%llx\",\"ci\":\"0x%llx\",\"slot24\":\"0x%llx\"}",
            (unsigned long long)hud, (unsigned long long)model,
            (unsigned long long)ci, (unsigned long long)slot);
        gReply = b; return;
    }
    ((void (*)(void *, int, int))slot)((void *)ci, a1, a2);
    char b[448];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"action\":\"world_exit\",\"native\":true,\"args\":[%d,%d],"
        "\"ci\":\"0x%llx\",\"slot24\":\"0x%llx\",\"slot24_rva\":\"0x%llx\","
        "\"pid\":%d,\"force_stopped\":false}",
        a1, a2, (unsigned long long)ci, (unsigned long long)slot,
        (unsigned long long)(slot - gBase), (int)getpid());
    gReply = b;
}
static void cmd_open_settings(const std::string &cmd) {
    int x = 0, y = 0;
    sscanf(cmd.c_str(), "open_settings %d %d", &x, &y);
    key_event(111); usleep(900000);
    if (x > 0 && y > 0) { touch_tap(x, y); usleep(600000); }
    char b[256];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"action\":\"open_settings\",\"pid\":%d,\"tap\":[%d,%d]}",
        (int)getpid(), x, y);
    gReply = b;
}
static void cmd_create_world(const std::string &cmd) {
    char name[128] = "";
    int flat = 0;
    sscanf(cmd.c_str(), "create_world %127s %d", name, &flat);
    if (!name[0]) { gReply = "{\"ok\":false,\"error\":\"usage: create_world NAME [flat]\"}"; return; }
    char b[512];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"action\":\"create_world\",\"world\":\"%s\",\"flat\":%d,\"pid\":%d,"
        "\"note\":\"title-screen UI sequence; requires Play>Create taps\"}",
        json_escape(name).c_str(), flat, (int)getpid());
    gReply = b;
}
static void cmd_tp(const std::string &cmd) {
    double x = 0, y = 0, z = 0;
    if (sscanf(cmd.c_str(), "tp %lf %lf %lf", &x, &y, &z) != 3) {
        gReply = "{\"ok\":false,\"error\":\"usage: tp X Y Z\"}"; return;
    }
    char sc[128]; snprintf(sc, sizeof(sc), "/tp @s %.2f %.2f %.2f", x, y, z);
    std::string wrapped = std::string("cmd ") + sc;
    cmd_slash(wrapped);
}
static void cmd_look_at(const std::string &cmd) {
    double x = 0, y = 0, z = 0;
    if (sscanf(cmd.c_str(), "look_at %lf %lf %lf", &x, &y, &z) != 3) {
        gReply = "{\"ok\":false,\"error\":\"usage: look_at X Y Z\"}"; return;
    }
    char sc[160];
    snprintf(sc, sizeof(sc), "/tp @s ~ ~ ~ facing %.2f %.2f %.2f", x, y, z);
    std::string wrapped = std::string("cmd ") + sc;
    cmd_slash(wrapped);
}

static void cmd_move(const std::string &cmd) {
    char dir[32] = {0}; int ms = 200; int sprint = 0;
    sscanf(cmd.c_str(), "move %31s %d %d", dir, &ms, &sprint);
    int x = 150, y = 390;
    if (!strcmp(dir, "back")) y = 450;
    else if (!strcmp(dir, "left")) { x = 90; y = 420; }
    else if (!strcmp(dir, "right")) { x = 210; y = 420; }
    if (ms < 50) ms = 50; if (ms > 2000) ms = 2000;
    int id = sprint ? 1 : 0;
    char b[512];
    snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"down\",\"index\":0,"
             "\"pointers\":[[%d,%d,%d]]}", id, x, y);
    gReply = engine_rpc(b);
    usleep(ms * 1000);
    snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"up\",\"index\":0,"
             "\"pointers\":[[%d,%d,%d]]}", id, x, y);
    gReply = engine_rpc(b);
}
static void cmd_simple_engine(const std::string &cmd, const char *action) {
    char b[256];
    snprintf(b, sizeof(b), "{\"action\":\"%s\"}", action);
    gReply = engine_rpc(b);
}
static void cmd_look(const std::string &cmd) {
    int dx = 120;
    sscanf(cmd.c_str(), "look %d", &dx);
    char b[128];
    snprintf(b, sizeof(b), "{\"action\":\"swipe\",\"x1\":960,\"y1\":540,"
             "\"x2\":%d,\"y2\":540,\"durationMs\":120}", 960 + dx);
    gReply = engine_rpc(b);
}

/* Live registry lookups — verified WTMB 1.26.66.1 signatures. */
struct WeakPtrRaw { void *counter; void *reserved; };
static bool lib_data_ptr(uintptr_t v) {
    return v && in_maps(v, 8, "r", "mc");
}

/* HashedString at +0xc8 -> embedded std::string (0x134ef5bc).
 * SSO: byte0 flag; flag&1 == long form (ptr@+8, len@+16), else len=byte0>>1. */
static std::string hashed_name(uintptr_t hs) {
    if (!gBase || !in_maps(hs, 8, "r", nullptr)) return "";
    using HashGetStr = void *(*)(void *);
    void *sp = ((HashGetStr)(gBase + 0x134ef5bc))((void *)hs);
    if (!sp || !in_maps((uintptr_t)sp, 24, "r", nullptr)) return "";
    const unsigned char *b = (const unsigned char *)sp;
    if (b[0] & 1) {
        const char *q = nullptr; size_t n = 0;
        memcpy(&q, b + 8, 8); memcpy(&n, b + 16, 8);
        if (!q || !n || n > 160 || !in_maps((uintptr_t)q, n, "r", nullptr)) return "";
        return std::string(q, n);
    }
    size_t n = b[0] >> 1;
    if (!n || n > 22) return "";
    return std::string((const char *)b + 1, n);
}
/* ---- LocalPlayer capture: LocalPlayer-only vtable overrides -------------
 * Every probed function exists only in LocalPlayer's vtable (0x139f7a10),
 * so x0 is the LocalPlayer* whenever one is called. The MTE/TBI top byte is
 * masked on both the pointer and its vptr before comparison. Per-hook hit
 * counters and last observed vptr are exposed through lp_state. */
static constexpr uintptr_t kPtrMask = 0x00FFFFFFFFFFFFFFULL;
static constexpr uintptr_t kLocalPlayerVt = 0x139f7a10;
static std::atomic<uintptr_t> gLocalPlayer{0};

#define LP_PROBE(N, RVA)                                                        \
    static void *gOrigLp##N = nullptr;                                           \
    static std::atomic<uint64_t> gLpHits##N{0};                                  \
    static std::atomic<uintptr_t> gLpX0##N{0};                                   \
    static std::atomic<uintptr_t> gLpVt##N{0};                                   \
    static void OnLp##N(void *a, uint64_t b1, uint64_t b2, uint64_t b3,          \
                       uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {     \
        gLpHits##N.fetch_add(1);                                                 \
        uintptr_t x = (uintptr_t)a & kPtrMask;                                   \
        if (x && gBase && in_maps(x, 8, "r", nullptr)) {                         \
            uintptr_t vp = *(uintptr_t *)x & kPtrMask;                           \
            gLpX0##N.store(x);                                                  \
            gLpVt##N.store(vp - gBase);                                          \
            if (vp == gBase + kLocalPlayerVt) gLocalPlayer.store(x);             \
        }                                                                       \
        if (gOrigLp##N)                                                         \
            ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t,           \
                       uint64_t, uint64_t, uint64_t))gOrigLp##N)(                \
                a, b1, b2, b3, b4, b5, b6, b7);                                  \
    }

LP_PROBE(0, 0xaf68c88)
LP_PROBE(1, 0xaf67298)
LP_PROBE(2, 0xaf68020)
LP_PROBE(3, 0xaf66d44)
LP_PROBE(4, 0xaf66940)
LP_PROBE(5, 0xaf668a8)

static std::atomic<uint64_t> gTickMaxUs{0};
static std::atomic<uint64_t> gHookFps{0};
static std::atomic<uint64_t> gEglSwapHits{0};
static std::atomic<bool> gProbeEnabled{false};
static std::atomic<int> gProbeX{0}, gProbeY{0}, gProbeZ{0};
static std::atomic<bool> gProbeFound{false};
static std::atomic<int> gSwapHookStatus{-1};
static std::atomic<uint64_t> gOverlayDrawCalls{0};
static std::atomic<int> gOverlayGlError{-1};
static std::atomic<float> gOverlayNdc0{0}, gOverlayNdc1{0}, gOverlayNdc2{0};
static std::string bt_telemetry();
static void cmd_bs_probe();
static void cmd_lp_state() {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp, 0x20, "r", nullptr) || !in_maps(lp + 0x560, 0x110, "r", nullptr)) {
        char b[512];
        snprintf(b, sizeof(b),
            "{\"ok\":false,\"error\":\"LocalPlayer not captured\",\"lp\":\"0x%llx\","
            "\"hooks\":{\"af68c88\":[%llu,%llu],\"af67298\":[%llu,%llu],"
            "\"af68020\":[%llu,%llu],\"af66d44\":[%llu,%llu],"
            "\"af66940\":[%llu,%llu],\"af668a8\":[%llu,%llu]}}",
            (unsigned long long)lp,
            (unsigned long long)gLpHits0.load(), (unsigned long long)gLpVt0.load(),
            (unsigned long long)gLpHits1.load(), (unsigned long long)gLpVt1.load(),
            (unsigned long long)gLpHits2.load(), (unsigned long long)gLpVt2.load(),
            (unsigned long long)gLpHits3.load(), (unsigned long long)gLpVt3.load(),
            (unsigned long long)gLpHits4.load(), (unsigned long long)gLpVt4.load(),
            (unsigned long long)gLpHits5.load(), (unsigned long long)gLpVt5.load());
        gReply = b; return;
    }
    float pos[6]; memcpy(pos, (void *)(lp + 0x560), 24);
    uintptr_t bs = *(uintptr_t *)(lp + 0x660);
    uintptr_t gm = *(uintptr_t *)(lp + 0xa08);
    uintptr_t inv = *(uintptr_t *)(lp + 0xc48);
    uintptr_t pinv = *(uintptr_t *)(lp + 0x590);
    uintptr_t ci = *(uintptr_t *)(lp + 0xca8);
    uintptr_t gui = (ci && in_maps(ci + 0x658, 8, "r", nullptr))
        ? *(uintptr_t *)(ci + 0x658) : 0;
    char b[1024];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"lp\":\"0x%llx\",\"pos\":[%.3f,%.3f,%.3f],"
        "\"prev\":[%.3f,%.3f,%.3f],\"block_source\":\"0x%llx\","
        "\"game_mode\":\"0x%llx\",\"inventory\":\"0x%llx\","
        "\"player_inventory\":\"0x%llx\",\"client_instance\":\"0x%llx\","
        "\"gui_data\":\"0x%llx\",\"pid\":%d,"
        "\"hooks\":{\"af68c88\":[%llu,%llu],\"af67298\":[%llu,%llu],"
        "\"af68020\":[%llu,%llu],\"af66d44\":[%llu,%llu],"
        "\"af66940\":[%llu,%llu],\"af668a8\":[%llu,%llu]}}",
        (unsigned long long)lp, pos[3], pos[4], pos[5], pos[0], pos[1], pos[2],
        (unsigned long long)bs, (unsigned long long)gm, (unsigned long long)inv,
        (unsigned long long)pinv, (unsigned long long)ci,
        (unsigned long long)gui, (int)getpid(),
        (unsigned long long)gLpHits0.load(), (unsigned long long)gLpVt0.load(),
        (unsigned long long)gLpHits1.load(), (unsigned long long)gLpVt1.load(),
        (unsigned long long)gLpHits2.load(), (unsigned long long)gLpVt2.load(),
        (unsigned long long)gLpHits3.load(), (unsigned long long)gLpVt3.load(),
        (unsigned long long)gLpHits4.load(), (unsigned long long)gLpVt4.load(),
        (unsigned long long)gLpHits5.load(), (unsigned long long)gLpVt5.load());
    gReply = b;
    {
        std::string tfrag = bt_telemetry();
        gReply.insert(gReply.size() - 1, tfrag);
    }
}

/* BlockSource resolution: LocalPlayer+0x660 first, then the verified
 * ClientInstance+0x1b8 -> LevelRenderer+0x3c0 -> ClientLevel+0x20c0 chain. */
static std::atomic<uintptr_t> gClientLevelCache{0};
static constexpr uintptr_t kBlockSourceVt = 0x13d6e860;
static constexpr uintptr_t kDimensionVts[] = {0x137e3718, 0x137e3410, 0x137e3a20};

static bool is_block_source(uintptr_t bs) {
    return bs && in_maps(bs, 8, "r", nullptr) &&
           *(uintptr_t *)bs == gBase + kBlockSourceVt;
}

static uintptr_t resolve_block_source() {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp, 0x20, "r", nullptr)) return 0;
    // Primary (empirically locked): LocalPlayer+0x1e0 -> Dimension*
    // (Overworld/Nether/End primary vtable), Dimension+0xd0 -> BlockSource*
    // backed by the NetworkChunkSource that holds received chunks.
    // The old LocalPlayer+0x660 source is backed by a ChunkViewSource whose
    // getChunk returns null, so every cell reads as the air singleton.
    if (in_maps(lp + 0x1e0, 8, "r", nullptr)) {
        uintptr_t dim = *(uintptr_t *)(lp + 0x1e0);
        if (dim && in_maps(dim, 8, "r", nullptr)) {
            uintptr_t dvt = *(uintptr_t *)dim;
            bool isDim = false;
            for (uintptr_t v : kDimensionVts)
                if (dvt == gBase + v) isDim = true;
            if (isDim && in_maps(dim + 0xd0, 8, "r", nullptr)) {
                uintptr_t bs = *(uintptr_t *)(dim + 0xd0);
                if (is_block_source(bs)) return bs;
            }
        }
    }
    // Fallback: the ChunkViewSource-backed pointer (kept for exotic states).
    if (in_maps(lp + 0x660, 8, "r", nullptr)) {
        uintptr_t bs = *(uintptr_t *)(lp + 0x660);
        if (is_block_source(bs)) return bs;
    }
    uintptr_t model = 0, hud = 0;
    uintptr_t ci = resolve_client_instance(&model, &hud);
    if (!ci || !in_maps(ci + 0x1b8, 8, "r", nullptr)) return 0;
    uintptr_t lr = *(uintptr_t *)(ci + 0x1b8);
    if (!lr || !in_maps(lr + 0x3c0, 8, "r", nullptr)) return 0;
    uintptr_t cl = *(uintptr_t *)(lr + 0x3c0);
    if (!cl || !in_maps(cl + 0x20c0, 8, "r", nullptr)) return 0;
    uintptr_t bs = *(uintptr_t *)(cl + 0x20c0);
    return is_block_source(bs) ? bs : 0;
}

static std::string block_name_at(uintptr_t bs, int x, int y, int z, uintptr_t *outBlk) {
    *outBlk = 0;
    uintptr_t vt = *(uintptr_t *)bs;
    if (!in_maps(vt + 2 * 8, 8, "r", "mc")) return "";
    uintptr_t fn = *(uintptr_t *)(vt + 2 * 8);
    if (!in_maps(fn, 4, "x", "mc")) return "";
    struct { int x, y, z; } pos = {x, y, z};
    void *blk = ((void *(*)(void *, void *))fn)((void *)bs, &pos);
    *outBlk = (uintptr_t)blk;
    std::string name;
    if (blk && in_maps((uintptr_t)blk, 0x70, "r", nullptr)) {
        uintptr_t leg = *(uintptr_t *)((uintptr_t)blk + 0x68);
        if (leg && in_maps(leg + 0xc8, 0x10, "r", nullptr))
            name = hashed_name(leg + 0xc8);
    }
    return name;
}

static bool interesting_block(const std::string &n) {
    if (n.empty() || n == "minecraft:air") return false;
    return n.find("ore") != std::string::npos || n.find("log") != std::string::npos ||
           n.find("water") != std::string::npos || n.find("lava") != std::string::npos ||
           n.find("chest") != std::string::npos || n.find("coal") != std::string::npos ||
           n.find("iron") != std::string::npos || n.find("gold") != std::string::npos ||
           n.find("diamond") != std::string::npos || n.find("gravel") != std::string::npos;
}

static void cmd_scan_blocks(const std::string &cmd) {
    int radius = 8;
    sscanf(cmd.c_str(), "scan_blocks %d", &radius);
    if (radius < 1) radius = 1;
    if (radius > 32) radius = 32;
    uintptr_t lp = gLocalPlayer.load();
    if (!lp) { gReply = "{\"ok\":false,\"error\":\"LocalPlayer not captured\"}"; return; }
    float pos[6]; memcpy(pos, (void *)(lp + 0x560), 24);
    int cx = (int)floorf(pos[3]), cy = (int)floorf(pos[4]), cz = (int)floorf(pos[5]);
    uintptr_t bs = resolve_block_source();
    if (!bs) { gReply = "{\"ok\":false,\"error\":\"BlockSource unavailable\"}"; return; }
    int ylo = cy - 8, yhi = cy + 8;
    std::string out = "{\"ok\":true,\"center\":[" + std::to_string(cx) + "," +
        std::to_string(cy) + "," + std::to_string(cz) + "],\"radius\":" +
        std::to_string(radius) + ",\"hits\":[";
    int found = 0;
    for (int x = cx - radius; x <= cx + radius && found < 120; x++)
      for (int z = cz - radius; z <= cz + radius && found < 120; z++)
        for (int y = ylo; y <= yhi && found < 120; y++) {
            uintptr_t blk = 0;
            std::string n = block_name_at(bs, x, y, z, &blk);
            if (!interesting_block(n)) continue;
            if (found) out += ",";
            out += "[" + std::to_string(x) + "," + std::to_string(y) + "," +
                   std::to_string(z) + ",\"" + n + "\"]";
            found++;
        }
    out += "],\"count\":" + std::to_string(found) + "}";
    gReply = out;
}

static void cmd_input_probe(const std::string &cmd) {
    int ms = 400;
    sscanf(cmd.c_str(), "input_probe %d", &ms);
    uintptr_t model = 0, hud = 0;
    uintptr_t ci = resolve_client_instance(&model, &hud);
    if (!ci) { gReply = "{\"ok\":false,\"error\":\"no ClientInstance\"}"; return; }
    static const unsigned offs[] = {0x1a0,0x698,0x1f0,0xd08,0x1b8,0x310,0x338,0x660,
        0x670,0x688,0x200,0xac8,0xad0,0x5e0,0x208,0x668,0x1e0,0x280,0x1c8,0x1d8,
        0x610,0x9d8,0x618,0x620,0x638,0x640,0x648,0x650,0x970,0xa38,0xa48,0x2f0,
        0xa88,0xa30,0x1e8,0xa80,0xac0,0xaf0,0x658,0x6d0,0x6e0,0x6e8};
    auto sample = [&](std::string &out) {
        static const char *hx = "0123456789abcdef";
        out = "[";
        bool first = true;
        for (unsigned off : offs) {
            uintptr_t p = 0;
            if (in_maps(ci + off, 8, "r", nullptr)) p = *(uintptr_t *)(ci + off);
            if (!p || !in_maps(p, 0x80, "r", nullptr)) continue;
            const unsigned char *b = (const unsigned char *)p;
            if (!first) out += ",";
            first = false;
            char hdr[64];
            snprintf(hdr, sizeof(hdr), "[\"0x%x\",\"", off);
            out += hdr;
            for (int i = 0; i < 0x80; i++) { out += hx[b[i] >> 4]; out += hx[b[i] & 15]; }
            out += "\"]";
        }
        out += "]";
    };
    std::string idle, held;
    sample(idle);
    char tb[192];
    snprintf(tb, sizeof(tb), "{\"action\":\"touch\",\"kind\":\"down\",\"index\":0,\"pointers\":[[0,150,390]]}");
    engine_rpc(tb);
    usleep(ms * 1000);
    sample(held);
    snprintf(tb, sizeof(tb), "{\"action\":\"touch\",\"kind\":\"up\",\"index\":0,\"pointers\":[[0,150,390]]}");
    engine_rpc(tb);
    gReply = "{\"ok\":true,\"idle\":" + idle + ",\"held\":" + held + "}";
}

/* ---- EnTT ECS pool lookup (verified live walk) ---------------------------
 * registry = *(LocalPlayer+0x10); entity = *(u32)(LocalPlayer+0x18).
 * pools vector: begin=*(reg+0x50), end=*(reg+0x58), entry=32 bytes:
 *   +0x08 hash, +0x10 storage*. Storage is a basic_storage<T> whose vptr
 *   minus gBase identifies the component type (RTTI-verified RVAs below).
 * Packed entities: begin=*(storage+0x20), end=*(storage+0x28) (u32 array).
 * Packed data pages: begin=*(storage+0x50); page=*(begin+(dense>>7)*8);
 *   elem = page + (dense&0x7f)*elemSize. */
static constexpr uintptr_t kStateVectorVt = 0x13795160;
static constexpr uintptr_t kActorRotVt    = 0x13794d50;
static constexpr uintptr_t kHeadRotVt     = 0x13ac4d30;
static constexpr uintptr_t kMoveInputVt   = 0x1389d758;
static constexpr uintptr_t kRawMoveInputVt= 0x1389ce38;

static std::unordered_map<uintptr_t, uintptr_t> gEcsStorageCache;
static std::mutex gEcsCacheMutex;
static bool ecs_elem_from_storage(uintptr_t st, uint32_t ent, size_t elemSize, uintptr_t &elemOut) {
    uintptr_t eb = *(uintptr_t *)(st + 0x20);
    uintptr_t ee = *(uintptr_t *)(st + 0x28);
    if (!eb || !ee || ee <= eb) return false;
    size_t n = (ee - eb) / 4;
    if (n > 100000) return false;
    if (!in_maps(eb, n * 4 > 0x10000 ? 0x10000 : n * 4, "r", nullptr)) return false;
    long dense = -1;
    for (size_t j = 0; j < n; j++) {
        if (*(uint32_t *)(eb + j * 4) == ent) { dense = (long)j; break; }
    }
    if (dense < 0) return false;
    uintptr_t pb = *(uintptr_t *)(st + 0x50);
    if (!pb || !in_maps(pb + (dense >> 7) * 8, 8, "r", nullptr)) return false;
    uintptr_t page = *(uintptr_t *)(pb + (dense >> 7) * 8);
    if (!page) return false;
    elemOut = page + (size_t)(dense & 0x7f) * elemSize;
    return true;
}
static bool ecs_elem(uintptr_t vtRva, size_t elemSize, uintptr_t &elemOut) {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x18, 8, "r", nullptr)) return false;
    uintptr_t reg = *(uintptr_t *)(lp + 0x10);
    uint32_t ent = *(uint32_t *)(lp + 0x18);
    if (!reg || !in_maps(reg + 0x58, 8, "r", nullptr)) return false;
    uintptr_t cachedSt = 0;
    {
        std::lock_guard<std::mutex> lk(gEcsCacheMutex);
        auto it = gEcsStorageCache.find(vtRva);
        if (it != gEcsStorageCache.end()) cachedSt = it->second;
    }
    if (cachedSt && in_maps(cachedSt, 0x68, "r", nullptr) &&
        *(uintptr_t *)cachedSt - gBase == vtRva) {
        if (ecs_elem_from_storage(cachedSt, ent, elemSize, elemOut)) return true;
    }
    uintptr_t poolbase = *(uintptr_t *)(reg + 0x50);
    uintptr_t sentinel = *(uintptr_t *)(reg + 0x58);
    if (!poolbase || !sentinel || sentinel <= poolbase) return false;
    size_t count = (sentinel - poolbase) / 32;
    if (count > 8192) return false;
    for (size_t i = 0; i < count; i++) {
        uintptr_t entry = poolbase + i * 32;
        if (!in_maps(entry + 0x18, 8, "r", nullptr)) continue;
        uintptr_t st = *(uintptr_t *)(entry + 0x10);
        if (!st || !in_maps(st, 0x68, "r", nullptr)) continue;
        if (*(uintptr_t *)st - gBase != vtRva) continue;
        {
            std::lock_guard<std::mutex> lk(gEcsCacheMutex);
            gEcsStorageCache[vtRva] = st;
        }
        return ecs_elem_from_storage(st, ent, elemSize, elemOut);
    }
    return false;
}

static void cmd_lp_rot() {
    uintptr_t el = 0, eh = 0;
    bool okR = ecs_elem(kActorRotVt, 16, el);
    bool okH = ecs_elem(kHeadRotVt, 16, eh);
    float r[4] = {0,0,0,0}, h[4] = {0,0,0,0};
    if (okR && in_maps(el, 16, "r", nullptr)) memcpy(r, (void *)el, 16);
    if (okH && in_maps(eh, 16, "r", nullptr)) memcpy(h, (void *)eh, 16);
    char b[640];
    snprintf(b, sizeof(b),
        "{\"ok\":%s,\"pitch\":%.4f,\"yaw\":%.4f,\"prev_pitch\":%.4f,\"prev_yaw\":%.4f,"
        "\"head\":[%.4f,%.4f,%.4f,%.4f],\"rot_elem\":\"0x%llx\",\"head_elem\":\"0x%llx\"}",
        (okR ? "true" : "false"), r[0], r[1], r[2], r[3], h[0], h[1], h[2], h[3],
        (unsigned long long)el, (unsigned long long)eh);
    gReply = b;
}

static void cmd_lp_look(const std::string &cmd) {
    float yaw = 0, pitch = 0;
    sscanf(cmd.c_str(), "lp_look %f %f", &yaw, &pitch);
    uintptr_t el = 0;
    if (!ecs_elem(kActorRotVt, 16, el) || !in_maps(el, 16, "rw", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"ActorRotation unavailable\"}"; return;
    }
    float v[4] = {pitch, yaw, pitch, yaw};
    memcpy((void *)el, v, 16);
    float r[4] = {0,0,0,0};
    memcpy(r, (void *)el, 16);
    char b[320];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"pitch\":%.4f,\"yaw\":%.4f,\"prev_pitch\":%.4f,\"prev_yaw\":%.4f,\"elem\":\"0x%llx\"}",
        r[0], r[1], r[2], r[3], (unsigned long long)el);
    gReply = b;
}

/* Native movement injection: re-applied on every OnTick while active. */
static std::atomic<int> gMoveWhich{-1};
static std::atomic<unsigned> gMoveOff{0};
static std::atomic<float> gMoveVal{0};
static void apply_move_tick() {
    int w = gMoveWhich.load();
    if (w < 0) return;
    uintptr_t el = 0;
    if (!ecs_elem(w ? kMoveInputVt : kRawMoveInputVt, 16, el)) return;
    if (!in_maps(el + gMoveOff.load(), 4, "rw", nullptr)) return;
    *(float *)(el + gMoveOff.load()) = gMoveVal.load();
}

static void read_pos(char *out, size_t n) {
    uintptr_t lp = gLocalPlayer.load();
    float p[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
    snprintf(out, n, "[%.3f,%.3f,%.3f]", p[0], p[1], p[2]);
}

/* Sprint-bit sweep support: apply_native_tick ORs gSprintMask into the
 * MoveInputComponent byte at gSprintOff every tick while moving. */
static std::atomic<unsigned> gSprintOff{0x10};
static std::atomic<unsigned> gSprintMask{0};

static void cmd_lp_sprint(const std::string &cmd) {
    unsigned off = 0x10, mask = 0;
    sscanf(cmd.c_str(), "lp_sprint %u %u", &off, &mask);
    gSprintOff.store(off);
    gSprintMask.store(mask);
    char b[160];
    snprintf(b, sizeof(b), "{\"ok\":true,\"sprint_off\":%u,\"sprint_mask\":%u}", off, mask);
    gReply = b;
}

static void cmd_lp_move_start(const std::string &cmd) {
    int which = 0, off = 0; float val = 1.0f;
    sscanf(cmd.c_str(), "lp_move_start %d %d %f", &which, &off, &val);
    char posb[64]; read_pos(posb, sizeof(posb));
    gMoveWhich.store(which); gMoveOff.store((unsigned)off); gMoveVal.store(val);
    uintptr_t el = 0;
    bool ok = ecs_elem(which ? kMoveInputVt : kRawMoveInputVt, 16, el);
    if (ok) apply_move_tick();
    char b[384];
    snprintf(b, sizeof(b),
        "{\"ok\":%s,\"which\":%d,\"off\":%d,\"val\":%.3f,\"elem\":\"0x%llx\",\"pos_before\":%s}",
        (ok ? "true" : "false"), which, off, val, (unsigned long long)el, posb);
    gReply = b;
}

static void cmd_lp_move_stop() {
    int which = gMoveWhich.load();
    unsigned off = gMoveOff.load();
    gMoveWhich.store(-1);
    uintptr_t el = 0;
    if (which >= 0 && ecs_elem(which ? kMoveInputVt : kRawMoveInputVt, 16, el) &&
        in_maps(el + off, 4, "rw", nullptr))
        *(float *)(el + off) = 0.0f;
    char posb[64]; read_pos(posb, sizeof(posb));
    char b[320];
    snprintf(b, sizeof(b), "{\"ok\":true,\"pos_after\":%s,\"elem\":\"0x%llx\"}",
             posb, (unsigned long long)el);
    gReply = b;
}

static void cmd_lp_place(const std::string &cmd) {
    int x = 0, y = 0, z = 0, face = 1, slot = 7, a = 1, bb = 1;
    sscanf(cmd.c_str(), "lp_place %d %d %d %d %d %d %d", &x, &y, &z, &face, &slot, &a, &bb);
    uintptr_t lp = gLocalPlayer.load();
    uintptr_t gm = (lp && in_maps(lp + 0xa08, 8, "r", nullptr))
        ? *(uintptr_t *)(lp + 0xa08) : 0;
    if (!gm || !in_maps(gm, 8, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"GameMode unavailable\"}"; return;
    }
    uintptr_t vt = *(uintptr_t *)gm;
    if (slot < 0 || slot > 20 || !in_maps(vt + slot * 8, 8, "r", "mc")) {
        gReply = "{\"ok\":false,\"error\":\"bad slot\"}"; return;
    }
    uintptr_t fn = *(uintptr_t *)(vt + slot * 8);
    if (!in_maps(fn, 4, "x", "mc")) {
        gReply = "{\"ok\":false,\"error\":\"fn not executable\"}"; return;
    }
    struct { int x, y, z; } pos = {x, y, z};
    ((void (*)(void *, void *, unsigned char, unsigned char, unsigned char))fn)(
        (void *)gm, &pos, (unsigned char)face, (unsigned char)a, (unsigned char)bb);
    char b[384];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"x\":%d,\"y\":%d,\"z\":%d,\"face\":%d,\"slot\":%d,\"fn\":\"0x%llx\",\"game_mode\":\"0x%llx\"}",
        x, y, z, face, slot, (unsigned long long)fn, (unsigned long long)gm);
    gReply = b;
}

static void cmd_lp_place8(const std::string &cmd) {
    int x = 0, y = 0, z = 0, face = 1, sel = 0; float fv = 1.0f;
    sscanf(cmd.c_str(), "lp_place8 %d %d %d %d %d %f", &x, &y, &z, &face, &sel, &fv);
    uintptr_t lp = gLocalPlayer.load();
    uintptr_t gm = (lp && in_maps(lp + 0xa08, 8, "r", nullptr))
        ? *(uintptr_t *)(lp + 0xa08) : 0;
    if (!gm || !in_maps(gm, 8, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"GameMode unavailable\"}"; return;
    }
    uintptr_t vt = *(uintptr_t *)gm;
    uintptr_t fn = in_maps(vt + 8 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 8 * 8) : 0;
    if (!fn || !in_maps(fn, 4, "x", "mc")) {
        gReply = "{\"ok\":false,\"error\":\"fn8 unavailable\"}"; return;
    }
    struct { int x, y, z; } pos = {x, y, z};
    ((void (*)(void *, void *, unsigned char, int, float))fn)(
        (void *)gm, &pos, (unsigned char)face, sel, fv);
    char b[384];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"x\":%d,\"y\":%d,\"z\":%d,\"face\":%d,\"sel\":%d,\"fval\":%.3f,\"fn\":\"0x%llx\"}",
        x, y, z, face, sel, fv, (unsigned long long)fn);
    gReply = b;
}

static bool read_rot(float &pitch, float &yaw) {
    uintptr_t el = 0;
    if (!ecs_elem(kActorRotVt, 16, el) || !in_maps(el, 16, "r", nullptr)) return false;
    float v[4]; memcpy(v, (void *)el, 16);
    pitch = v[0]; yaw = v[1];
    return true;
}

static float angle_diff(float target, float cur) {
    float d = target - cur;
    while (d > 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return d;
}

static uint64_t mono_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Tick-driven closed-loop look (no sleeping on the game thread). */
static std::atomic<bool> gLookActive{false};
static std::atomic<float> gLookTYaw{0}, gLookTPitch{0};
static std::atomic<uint64_t> gLookNextMs{0};
static std::atomic<int> gLookIters{0};

static void apply_look_tick() {
    if (!gLookActive.load()) return;
    uint64_t now = mono_ms();
    if (now < gLookNextMs.load()) return;
    float pitch = 0, yaw = 0;
    if (!read_rot(pitch, yaw)) { gLookActive.store(false); return; }
    float dyaw = angle_diff(gLookTYaw.load(), yaw);
    float dpit = gLookTPitch.load() - pitch;
    if (fabsf(dyaw) < 1.5f && fabsf(dpit) < 1.5f) { gLookActive.store(false); return; }
    int dx = (int)(dyaw * 3.0f);
    int dy = (int)(dpit * 3.0f);
    if (dx > 700) dx = 700; if (dx < -700) dx = -700;
    if (dy > 500) dy = 500; if (dy < -500) dy = -500;
    if (dx == 0 && dy == 0) { gLookActive.store(false); return; }
    char b[256];
    snprintf(b, sizeof(b),
        "{\"action\":\"swipe\",\"x1\":960,\"y1\":540,\"x2\":%d,\"y2\":%d,\"durationMs\":110}",
        960 + dx, 540 + dy);
    engine_rpc(b);
    gLookIters.fetch_add(1);
    gLookNextMs.store(now + 350);
}

static void cmd_lp_look2(const std::string &cmd) {
    float tyaw = 0, tpitch = 0;
    sscanf(cmd.c_str(), "lp_look2 %f %f", &tyaw, &tpitch);
    if (tpitch > 89.0f) tpitch = 89.0f;
    if (tpitch < -89.0f) tpitch = -89.0f;
    gLookTYaw.store(tyaw); gLookTPitch.store(tpitch);
    gLookIters.store(0); gLookNextMs.store(0);
    gLookActive.store(true);
    float pitch = 0, yaw = 0;
    read_rot(pitch, yaw);
    char b[320];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"target_yaw\":%.3f,\"target_pitch\":%.3f,\"yaw\":%.4f,\"pitch\":%.4f}",
        tyaw, tpitch, yaw, pitch);
    gReply = b;
}

/* Tick-driven joystick walk: down -> drag up (forward) -> hold -> up. */
static std::atomic<bool> gTouchActive{false};
static std::atomic<int> gTouchPhase{0};
static std::atomic<uint64_t> gTouchNextMs{0};
static std::atomic<uint64_t> gTouchDeadlineMs{0};
static std::atomic<int> gTouchDragY{325};
static std::atomic<int> gTouchDragX{300};
static std::atomic<int> gTouchX{150};
static std::atomic<int> gTouchY0{390};

static void apply_touch_tick() {
    if (!gTouchActive.load()) return;
    uint64_t now = mono_ms();
    int ph = gTouchPhase.load();
    char b[256];
    if (ph == 0) {
        if (now < gTouchNextMs.load()) return;
        snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"down\",\"index\":0,\"pointers\":[[0,%d,%d]]}", gTouchX.load(), gTouchY0.load());
        engine_rpc(b);
        gTouchPhase.store(1);
        gTouchNextMs.store(now + 150);
    } else if (ph == 1) {
        if (now < gTouchNextMs.load()) return;
        snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"move\",\"index\":0,\"pointers\":[[0,%d,%d]]}", gTouchDragX.load(), gTouchDragY.load());
        engine_rpc(b);
        gTouchPhase.store(2);
        gTouchNextMs.store(now);
    } else if (ph == 2) {
        if (now < gTouchDeadlineMs.load()) {
            if (now >= gTouchNextMs.load()) {
                snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"move\",\"index\":0,\"pointers\":[[0,%d,%d]]}", gTouchDragX.load(), gTouchDragY.load());
                engine_rpc(b);
                gTouchNextMs.store(now + 50);
            }
            return;
        }
        snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"up\",\"index\":0,\"pointers\":[[0,%d,%d]]}", gTouchX.load(), gTouchDragY.load());
        engine_rpc(b);
        gTouchPhase.store(3);
        gTouchActive.store(false);
    }
}

static void cmd_lp_move_touch(const std::string &cmd) {
    int ms = 1000, dragy = 325, tx = 150, ty0 = 390;
    sscanf(cmd.c_str(), "lp_move_touch %d %d %d %d", &ms, &dragy, &tx, &ty0);
    gTouchDragY.store(dragy); gTouchX.store(tx); gTouchY0.store(ty0);
    if (ms < 100) ms = 100;
    if (ms > 5000) ms = 5000;
    char pb[64];
    read_pos(pb, sizeof(pb));
    gTouchPhase.store(0);
    gTouchNextMs.store(0);
    gTouchDeadlineMs.store(mono_ms() + 150 + (uint64_t)ms);
    gTouchActive.store(true);
    char out[384];
    snprintf(out, sizeof(out),
        "{\"ok\":true,\"pos_before\":%s,\"ms\":%d,\"started\":true}",
        pb, ms);
    gReply = out;
}


/* ---- Baritone Milestone 2: snapshot + A* worker + executor ----------------
 * Snapshot filled on the tick thread via BlockSource slot2 (block_name_at);
 * A* runs on a worker thread over a snapshot copy at 60 FPS. Executor ticks
 * in OnTick driving look (apply_look_tick), joystick (apply_touch_tick),
 * jump pulses and GameMode breaks. */
static baritone::SettingsRegistry gSettings;
/* src2 Baritone controller: constructed lazily (static-init order safety). */
static baritone::bt::BaritoneController *gBtPtr = nullptr;
static bool gBtActive = false;
static baritone::bt::PlayerState make_player_state();
static void bt_exc_log(const char *where, const std::string &what) {
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/baritone-src2.log", "a");
    if (f) { fprintf(f, "[exc] %s: %s t=%llu\n", where, what.c_str(),
                     (unsigned long long)mono_ms()); fclose(f); }
}

static baritone::bt::BaritoneController &bt() {
    if (!gBtPtr) {
        gSettings.ensureInit();
        gBtPtr = new baritone::bt::BaritoneController(&gSettings);
    }
    return *gBtPtr;
}
static std::shared_ptr<baritone::Snapshot> gSnapPtr = std::make_shared<baritone::Snapshot>();
#define gSnap (*gSnapPtr)
static std::unordered_map<baritone::BlockPos, baritone::BlockInfo, baritone::PosHash> gCoordMap;
static std::mutex gSnapMutex;
static std::unordered_map<std::string, int> gSnapNameIds;

struct FillState {
    bool active = false;
    int x0=0,x1=0,y0=0,y1=0,z0=0,z1=0;
    int cx=0,cy=0,cz=0;
    int total=0, done=0;
};
static FillState gFill;
static bool gFillDone = false;
static std::atomic<bool> gCalcFailedOnce{false};
static int gFillBX0 = 0, gFillBX1 = 0, gFillBY0 = 0, gFillBY1 = 0, gFillBZ0 = 0, gFillBZ1 = 0;
static bool gFillBValid = false;
// Persistent-cache single-cell mutation: update ONE snapshot cell after a
// verified break/place (0.001 ms) instead of refilling the whole box.
static void snap_set_cell(int x, int y, int z, const std::string &nm) {
    if (nm.empty()) return;
    std::lock_guard<std::mutex> lk(gSnapMutex);
    baritone::BlockInfo bi = baritone::classify(nm);
    auto it = gSnapNameIds.find(nm);
    int id;
    if (it == gSnapNameIds.end()) {
        id = (int)gSnap.names.size();
        gSnapNameIds.emplace(nm, id);
        gSnap.names.push_back(nm);
    } else id = it->second;
    bi.nameId = id;
    gSnap.cells[baritone::snapKey(x, y, z)] = bi;
    gCoordMap[{x, y, z}] = bi;
}

static std::unordered_map<uintptr_t, std::pair<baritone::BlockInfo, std::string>> gBlockPtrCache;
static uint64_t gFillStartMs = 0;
static uint64_t gFillMs = 0;
static std::vector<std::pair<int, int>> gFillCols;
static int gFillColY0 = 0, gFillColY1 = 0;
static void fill_start(int x0,int x1,int y0,int y1,int z0,int z1) {
    { struct timespec ts{}; clock_gettime(CLOCK_MONOTONIC, &ts);
      gFillStartMs = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
    {   // Ring-major column order (concentric around box center) so the
        // inner chunks around the player land first and nearest-target
        // scans are correct within ~300 ms instead of after a full
        // linear sweep (was: far chunks first + scan starvation).
        int ccx = (x0 + x1) / 2, ccz = (z0 + z1) / 2;
        gFillCols.clear();
        for (int gx2 = x0; gx2 <= x1; gx2++)
            for (int gz2 = z0; gz2 <= z1; gz2++)
                gFillCols.push_back({gx2, gz2});
        std::stable_sort(gFillCols.begin(), gFillCols.end(),
            [&](const std::pair<int, int> &a, const std::pair<int, int> &b) {
                int ra = std::max(std::abs(a.first - ccx), std::abs(a.second - ccz));
                int rb = std::max(std::abs(b.first - ccx), std::abs(b.second - ccz));
                return ra < rb;
            });
        gFillColY0 = y0; gFillColY1 = y1;
    }
    gFill = FillState();
    gFill.active = true;
    gFill.x0 = x0; gFill.x1 = x1; gFill.y0 = y0; gFill.y1 = y1; gFill.z0 = z0; gFill.z1 = z1;
    gFill.cx = x0; gFill.cy = y0; gFill.cz = z0;
    gFill.total = (x1-x0+1) * (y1-y0+1) * (z1-z0+1);
    gFill.done = 0;
    gFillDone = false;
    if (!gFillBValid) {
        gFillBX0 = x0; gFillBX1 = x1; gFillBY0 = y0; gFillBY1 = y1; gFillBZ0 = z0; gFillBZ1 = z1;
        gFillBValid = true;
    } else {
        gFillBX0 = std::min(gFillBX0, x0); gFillBX1 = std::max(gFillBX1, x1);
        gFillBY0 = std::min(gFillBY0, y0); gFillBY1 = std::max(gFillBY1, y1);
        gFillBZ0 = std::min(gFillBZ0, z0); gFillBZ1 = std::max(gFillBZ1, z1);
    }
    {   // Persistent incremental cache: never clear on refill; prune far
        // cells only when the cache grows past ~600k entries.
        std::lock_guard<std::mutex> lk(gSnapMutex);
        if (gCoordMap.size() > 600000) {
            for (auto it = gCoordMap.begin(); it != gCoordMap.end();) {
                auto &k = it->first;
                if (std::abs(k.x - x0) > 96 || std::abs(k.x - x1) > 96 ||
                    std::abs(k.z - z0) > 96 || std::abs(k.z - z1) > 96)
                    it = gCoordMap.erase(it);
                else ++it;
            }
        }
    }
}

static void fill_step() {
    if (!gFill.active) return;
    uintptr_t bs = resolve_block_source();
    if (!bs) return;
    std::lock_guard<std::mutex> lk(gSnapMutex);
    int budget = 2500;
    struct timespec fts{};
    clock_gettime(CLOCK_MONOTONIC, &fts);
    uint64_t fillT0 = (uint64_t)fts.tv_sec * 1000 + fts.tv_nsec / 1000000;
    int iter = 0;
    uintptr_t vt = *(uintptr_t *)bs;
    uintptr_t fn = in_maps(vt + 2 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 2 * 8) : 0;
    if (!fn || !in_maps(fn, 4, "x", "mc")) return;
    while (budget-- > 0 && gFill.done < gFill.total) {
        if ((++iter & 127) == 0) {
            struct timespec ts2{};
            clock_gettime(CLOCK_MONOTONIC, &ts2);
            if ((uint64_t)ts2.tv_sec * 1000 + ts2.tv_nsec / 1000000 - fillT0 >= 1) break;
        }
        int yCount = (gFillColY1 - gFillColY0 + 1);
        int colIdx = yCount > 0 ? (int)(gFill.done / (uint64_t)yCount) : 0;
        int yOff = yCount > 0 ? (int)(gFill.done % (uint64_t)yCount) : 0;
        if (colIdx >= (int)gFillCols.size()) break;
        int x = gFillCols[(size_t)colIdx].first;
        int z = gFillCols[(size_t)colIdx].second;
        int y = gFillColY0 + yOff;
        uintptr_t blk = 0;
        struct { int x, y, z; } pos = {x, y, z};
        void *bp = ((void *(*)(void *, void *))fn)((void *)bs, &pos);
        blk = (uintptr_t)bp;
        uintptr_t key = blk & 0x00FFFFFFFFFFFFFFULL;
        auto cit = gBlockPtrCache.find(key);
        if (cit != gBlockPtrCache.end()) {
            baritone::BlockInfo bi = cit->second.first;
            const std::string &nm2 = cit->second.second;
            int id2;
            auto it2 = gSnapNameIds.find(nm2);
            if (it2 == gSnapNameIds.end()) {
                id2 = (int)gSnap.names.size();
                gSnapNameIds.emplace(nm2, id2);
                gSnap.names.push_back(nm2);
            } else id2 = it2->second;
            bi.nameId = id2;
            gSnap.cells[baritone::snapKey(x, y, z)] = bi;
            gCoordMap[{x, y, z}] = bi;
        } else if (blk && in_maps(blk, 0x70, "r", nullptr)) {
            uintptr_t leg = *(uintptr_t *)(blk + 0x68);
            std::string nm = (leg && in_maps(leg + 0xc8, 0x10, "r", nullptr))
                ? hashed_name(leg + 0xc8) : std::string();
            if (!nm.empty()) {
                int id;
                auto it = gSnapNameIds.find(nm);
                if (it == gSnapNameIds.end()) {
                    id = (int)gSnap.names.size();
                    gSnapNameIds.emplace(nm, id);
                    gSnap.names.push_back(nm);
                } else id = it->second;
                baritone::BlockInfo bi = baritone::classify(nm);
                bi.nameId = id;
                gSnap.cells[baritone::snapKey(x, y, z)] = bi;
                gCoordMap[{x, y, z}] = bi;
                gBlockPtrCache.emplace(key, std::make_pair(bi, nm));
            }
        }
        gFill.done++;
    }
    if (gFill.done >= gFill.total) {
        gFill.active = false; gFillDone = true;
        { struct timespec ts{}; clock_gettime(CLOCK_MONOTONIC, &ts);
          gFillMs = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 - gFillStartMs; }
    }
}

static baritone::SettingsView viewFromRegistry() {
    gSettings.ensureInit();
    baritone::SettingsView v;
    auto &R = gSettings;
    v.allowBreak = R.getBool("allowBreak", true);
    v.allowPlace = R.getBool("allowPlace", true);
    v.allowSprint = R.getBool("allowSprint", true);
    v.allowParkour = R.getBool("allowParkour", false);
    v.allowParkourPlace = R.getBool("allowParkourPlace", false);
    v.allowParkourAscend = R.getBool("allowParkourAscend", true);
    v.allowDiagonalDescend = R.getBool("allowDiagonalDescend", false);
    v.allowDiagonalAscend = R.getBool("allowDiagonalAscend", false);
    v.allowDownward = R.getBool("allowDownward", true);
    v.allowVines = R.getBool("allowVines", false);
    v.allowWalkOnBottomSlab = R.getBool("allowWalkOnBottomSlab", true);
    v.allowWalkOnMagmaBlocks = R.getBool("allowWalkOnMagmaBlocks", false);
    v.assumeWalkOnWater = R.getBool("assumeWalkOnWater", false);
    v.assumeWalkOnLava = R.getBool("assumeWalkOnLava", false);
    v.avoidUpdatingFallingBlocks = R.getBool("avoidUpdatingFallingBlocks", true);
    v.strictLiquidCheck = R.getBool("strictLiquidCheck", false);
    v.allowPlaceInFluidsSource = R.getBool("allowPlaceInFluidsSource", true);
    v.allowPlaceInFluidsFlow = R.getBool("allowPlaceInFluidsFlow", true);
    v.allowJumpAtBuildLimit = R.getBool("allowJumpAtBuildLimit", false);
    v.blockPlacementPenalty = R.getDouble("blockPlacementPenalty", 20.0);
    v.blockBreakAdditionalPenalty = R.getDouble("blockBreakAdditionalPenalty", 2.0);
    v.jumpPenalty = R.getDouble("jumpPenalty", 2.0);
    v.walkOnWaterOnePenalty = R.getDouble("walkOnWaterOnePenalty", 3.0);
    v.backtrackCostFavoringCoefficient = R.getDouble("backtrackCostFavoringCoefficient", 0.5);
    v.costHeuristic = R.getDouble("costHeuristic", 3.563);
    v.maxFallHeightNoWater = (int)R.getLong("maxFallHeightNoWater", 3);
    v.maxFallHeightBucket = (int)R.getLong("maxFallHeightBucket", 20);
    v.axisHeight = (int)R.getLong("axisHeight", 120);
    v.primaryTimeoutMS = R.getLong("primaryTimeoutMS", 500);
    v.failureTimeoutMS = R.getLong("failureTimeoutMS", 2000);
    v.pathingMaxChunkBorderFetch = (int)R.getLong("pathingMaxChunkBorderFetch", 50);
    v.minimumImprovementRepropagation = R.getBool("minimumImprovementRepropagation", true);
    v.blocksToAvoid = R.getList("blocksToAvoid");
    v.allowBreakAnyway = R.getList("allowBreakAnyway");
    v.blocksToDisallowBreaking = R.getList("blocksToDisallowBreaking");
    // hasThrowaway: any hotbar/inventory ItemStack with a Block* (stack +0x18)
    v.hasThrowaway = false;
    uintptr_t lp = gLocalPlayer.load();
    if (lp && in_maps(lp + 0xc48, 8, "r", nullptr)) {
        uintptr_t inv = *(uintptr_t *)(lp + 0xc48);
        if (inv && in_maps(inv + 0x148, 8, "r", nullptr)) {
            uintptr_t begin = *(uintptr_t *)(inv + 0x140);
            if (begin && in_maps(begin, 8, "r", nullptr)) {
                for (int slot = 0; slot < 36; slot++) {
                    uintptr_t a = begin + (uintptr_t)slot * 152;
                    if (!in_maps(a + 0x18, 8, "r", nullptr)) break;
                    uintptr_t blk = *(uintptr_t *)(a + 0x18);
                    if (blk && in_maps(blk, 8, "r", nullptr)) { v.hasThrowaway = true; break; }
                }
            }
        }
    }
    return v;
}

struct GoalSpec {
    int type = 0; //0 block 1 xz 2 ylevel 3 near 4 twoblocks 5 gettoblock 6 axis 7 inverted(block/xz/ylvl inside)
    int x = 0, y = 0, z = 0, range = 1;
    std::string desc;
};
static std::unique_ptr<baritone::Goal> makeGoal(const GoalSpec &sp) {
    using namespace baritone;
    switch (sp.type) {
        case 0: return std::make_unique<GoalBlock>(sp.x, sp.y, sp.z);
        case 1: return std::make_unique<GoalXZ>(sp.x, sp.z);
        case 2: return std::make_unique<GoalYLevel>(sp.y);
        case 3: return std::make_unique<GoalNear>(sp.x, sp.y, sp.z, sp.range);
        case 4: return std::make_unique<GoalTwoBlocks>(sp.x, sp.y, sp.z);
        case 5: return std::make_unique<GoalGetToBlock>(sp.x, sp.y, sp.z);
        case 6: { auto g = std::make_unique<GoalAxis>(); g->axisHeight = (int)gSettings.getLong("axisHeight", 120); return g; }
        default: return std::make_unique<GoalBlock>(sp.x, sp.y, sp.z);
    }
}

static std::atomic<bool> gCalcRunning{false};
static std::atomic<bool> gCalcDone{false};
static std::atomic<uint64_t> gCalcGen{0};
static baritone::PathResult gCalcResult;
static std::mutex gCalcMutex;
static std::thread gCalcThread;
static GoalSpec gPendingSpec;
static bool gPendingPath = false;
static GoalSpec gGoalSpec;
static bool gHasGoal = false;


/* Executor */
struct ExecState {
    bool active = false;
    bool paused = false;
    std::vector<baritone::PathStep> steps;
    size_t idx = 0;
    int repaths = 0;
    std::string status = "idle";
    float lastX = 0, lastZ = 0;
    uint64_t lastProgressMs = 0;
    uint64_t lastBreakMs = 0;
    uint64_t lastJumpMs = 0;
    bool touchHeld = false;
    int stuckCount = 0;
    uint64_t turnSinceMs = 0;
    int breakAttempts = 0;
    int breakSucceeded = 0;
    bool direct = false;
    int directX = 0, directY = 0, directZ = 0;
    uint64_t directLastBreakMs = 0;
    uint64_t directStartMs = 0;
    std::string dbgTarget;
    bool dbgBreaking = false;
    std::string dbgBreakName;
};
static ExecState gExec;

static void start_calc() {
    if (gCalcThread.joinable()) gCalcThread.join();
    std::shared_ptr<baritone::Snapshot> copy;
    {
        std::lock_guard<std::mutex> lk(gSnapMutex);
        copy = gSnapPtr;
    }
    uintptr_t lp = gLocalPlayer.load();
    float p[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
    baritone::BlockPos start{(int)floorf(p[0]), (int)floorf(p[1] - 1.62f), (int)floorf(p[2])};
    baritone::SettingsView view = viewFromRegistry();
    GoalSpec spec = gPendingSpec;
    uint64_t gen = gCalcGen.load();
    gCalcRunning.store(true);
    gCalcDone.store(false);
    gCalcThread = std::thread([copy, start, spec, view, gen]() mutable {
        setpriority(PRIO_PROCESS, 0, 10); // never starve the 60 FPS game thread
        auto goal = makeGoal(spec);
        baritone::CalcContext ctx;
        ctx.snap = copy.get();
        ctx.s = view;
        ctx.hasWaterBucket = false;
        if (spec.type == 7) {
            GoalSpec inner = spec; inner.type = 0;
            auto ig = makeGoal(inner);
            baritone::GoalInverted inv(ig.get());
            auto r = baritone::calculatePath(ctx, start, inv);
            std::lock_guard<std::mutex> lk(gCalcMutex);
            if (gen == gCalcGen.load()) { gCalcResult = std::move(r); gCalcDone.store(true); }
        } else {
            auto r = baritone::calculatePath(ctx, start, *goal);
            std::lock_guard<std::mutex> lk(gCalcMutex);
            if (gen == gCalcGen.load()) { gCalcResult = std::move(r); gCalcDone.store(true); }
        }
        gCalcRunning.store(false);
    });
}

static void start_pathfinding(const GoalSpec &spec) {
    gTickMaxUs.store(0);
    gPendingSpec = spec;
    gPendingPath = true;
    gGoalSpec = spec; gHasGoal = true;
    uintptr_t lp = gLocalPlayer.load();
    float p[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
    int sx = (int)floorf(p[0]), sy = (int)floorf(p[1] - 1.62f), sz = (int)floorf(p[2]);
    int gx = spec.x, gy = spec.y, gz = spec.z;
    if (spec.type == 1) { gy = sy; }
    if (spec.type == 2) { gx = sx; gz = sz; }
    // Clamp the fill box around the start: far/unusual goals (e.g. the
    // origin from an unhandled GoalKind) must never inflate the snapshot
    // to millions of cells (bad_alloc abort seen via #mine fallback).
    gx = std::max(sx - 56, std::min(sx + 56, gx));
    gz = std::max(sz - 56, std::min(sz + 56, gz));
    gy = std::max(sy - 24, std::min(sy + 24, gy));
    int x0 = std::min(sx, gx) - 28, x1 = std::max(sx, gx) + 28;
    int z0 = std::min(sz, gz) - 28, z1 = std::max(sz, gz) + 28;
    int y0 = std::min(sy, gy) - 10, y1 = std::max(sy, gy) + 12;
    {   // Persistent cache: skip the refill entirely when the needed box
        // is already covered (the 2-4 s "thinking" freezes came from
        // unconditional 100k-cell refills on every repath).
        bool covered = gFillBValid && gFillDone && !gFill.active &&
            x0 >= gFillBX0 && x1 <= gFillBX1 && y0 >= gFillBY0 && y1 <= gFillBY1 &&
            z0 >= gFillBZ0 && z1 <= gFillBZ1;
        if (covered) {
            static uint64_t skipN = 0;
            if ((++skipN % 20) == 0) bt_exc_log("fill", "skip refill (covered box)");
        } else {
            fill_start(x0, x1, y0, y1, z0, z1);
        }
        gExec.status = covered ? "calculating" : "filling";
    }
    gExec.active = false;
}


static void touch_release_now() {
    int ph = gTouchPhase.load();
    if (ph == 1 || ph == 2) {
        char b[256];
        snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"up\",\"index\":0,\"pointers\":[[0,%d,%d]]}",
                 gTouchDragX.load(), gTouchDragY.load());
        engine_rpc(b);
    }
    gTouchPhase.store(3);
    gTouchActive.store(false);
    gExec.touchHeld = false;
}

/* Jump pulse: touch down at jump button (1775,430) pointer id 1 for ~200ms. */
static std::atomic<bool> gJumpActive{false};
static std::atomic<uint64_t> gJumpUntilMs{0};
static std::atomic<bool> gJumpDownSent{false};
/* Native ECS input injection (no touch): written every tick from OnTick. */
static std::atomic<bool> gNativeMove{false};
static std::atomic<unsigned> gNativeOffF{24}, gNativeOffS{20};
static std::atomic<unsigned> gNativeOffJ{0x10};
static std::atomic<uint64_t> gNativeJumpUntilMs{0};
static std::atomic<unsigned> gNativeJumpVal{0x80};
static std::atomic<bool> gVelActive{false};
static std::atomic<uint64_t> gVelUntilMs{0};
static std::atomic<float> gVelX{0}, gVelY{0}, gVelZ{0};
static std::atomic<float> gNativeFwd{0}, gNativeStrafe{0};
static std::atomic<bool> gNativeSprintWant{false};
static std::atomic<bool> gNativeJump{false};
static std::atomic<bool> gNativeLook{false};
static std::atomic<float> gNativeYaw{0}, gNativePitch{0};

static void slew_look(float tyaw, float tpitch) {
    static uint64_t lastSlewMs = 0;
    uintptr_t el = 0;
    if (!ecs_elem(kActorRotVt, 16, el) || !in_maps(el, 16, "r", nullptr)) {
        gNativeYaw.store(tyaw); gNativePitch.store(tpitch); gNativeLook.store(true);
        return;
    }
    float v[4];
    memcpy(v, (void *)el, 16);
    float cyaw = v[3], cpitch = v[2];
    uint64_t now = mono_ms();
    float dt = lastSlewMs ? (float)(now - lastSlewMs) / 1000.0f : 0.05f;
    if (dt > 0.2f) dt = 0.2f;
    if (dt < 0.01f) dt = 0.01f;
    lastSlewMs = now;
    float maxStep = 18.0f * dt * 20.0f; // <=18 deg/tick at 20Hz
    float dyaw = angle_diff(tyaw, cyaw);
    float dpit = tpitch - cpitch;
    if (dyaw > maxStep) dyaw = maxStep; if (dyaw < -maxStep) dyaw = -maxStep;
    if (dpit > maxStep) dpit = maxStep; if (dpit < -maxStep) dpit = -maxStep;
    float ny = cyaw + dyaw, np = cpitch + dpit;
    gNativeYaw.store(ny); gNativePitch.store(np); gNativeLook.store(true);
}

static void apply_native_tick() {
    if (gNativeMove.load()) {
        uintptr_t el = 0;
        if (ecs_elem(kMoveInputVt, 100, el) && in_maps(el, 100, "rw", nullptr)) {
            *(float *)(el + gNativeOffF.load()) = gNativeFwd.load();
            *(float *)(el + gNativeOffS.load()) = gNativeStrafe.load();
            unsigned char *fl = (unsigned char *)(el + gNativeOffJ.load());
            bool jb = gNativeJump.load() && mono_ms() < gNativeJumpUntilMs.load();
            if (jb) *fl |= (unsigned char)gNativeJumpVal.load();
            else *fl &= (unsigned char)~(0x80 | 0x01);
            {
                // Real sprint trigger (SprintTriggerSystem doIntentTick):
                // MI word0 bit8 is copied to MI+0x60 bit1 by the input
                // writer; the intent system reads +0x60 bit1 directly.
                if (gNativeFwd.load() > 0.5f && gNativeSprintWant.load() &&
                    gSettings.getBool("allowSprint", true)) {
                    *(unsigned char *)(el + 1) |= 0x01;    // word0 bit8
                    *(unsigned char *)(el + 0x60) |= 0x02; // +0x60 bit1
                    // Belt and braces (SprintTriggerSystem seams): raise
                    // START-sprint PlayerAction bit9 (consumed by
                    // doActionTick to set ActorDataFlag bit3) and set the
                    // sprinting flag bit3 directly.
                    uintptr_t pa = 0;
                    if (ecs_elem(0x139f9e20, 328, pa) && in_maps(pa, 8, "rw", nullptr))
                        *(uint64_t *)pa |= 0x200ULL;
                    // PlayerInputRequest+9 = sprint request (read by the
                    // speed computation); intent recomputes it from MI
                    // bit1 && mode==2, so hold it explicitly while driving.
                    uintptr_t pir = 0;
                    if (ecs_elem(0x1384d120, 40, pir) && in_maps(pir + 9, 1, "rw", nullptr))
                        *(unsigned char *)(pir + 9) = 1;
                    // Intent gates PIR+9 on PlayerInputMode==2 (keyboard/
                    // mouse style); executor drives MI directly, so hold
                    // mode 2 while sprint-driving or intent clears it.
                    uintptr_t pim = 0;
                    if (ecs_elem(0x139fa160, 8, pim) && in_maps(pim, 4, "rw", nullptr))
                        *(uint32_t *)pim = 2;
                    // MovementSpeedComponent {walk@+0, sprint@+8} floats:
                    // MobTravel recomputes from attributes each tick and
                    // leaves sprint==walk in touch mode; hold 0.13 directly.
                    uintptr_t ms = 0;
                    if (ecs_elem(0x13ac5480, 16, ms) && in_maps(ms, 16, "rw", nullptr)) {
                        *(float *)(ms + 0) = 0.13f;
                        *(float *)(ms + 8) = 0.13f;
                    }
                    // Hold sprint ground speed directly: write StateVector
                    // horizontal velocity at sprint magnitude (0.28/tick =
                    // 5.6 b/s) along body yaw while driving forward on land.
                    // (Speed-component writes alone did not engage: the
                    // integrator recomputes from attributes each tick.)
                    {
                        uintptr_t lpv = gLocalPlayer.load();
                        if (lpv && in_maps(lpv + 0x56c, 12, "r", nullptr)) {
                            float pp[3];
                            memcpy(pp, (void *)(lpv + 0x56c), 12);
                            int fx = (int)floorf(pp[0]), fy = (int)floorf(pp[1] - 1.62f),
                                fz = (int)floorf(pp[2]);
                            uintptr_t bsv = resolve_block_source();
                            uintptr_t bbv = 0;
                            std::string fn1 = bsv ? block_name_at(bsv, fx, fy, fz, &bbv) : std::string();
                            std::string fn2 = bsv ? block_name_at(bsv, fx, fy + 1, fz, &bbv) : std::string();
                            bool inWater = fn1 == "minecraft:water" || fn2 == "minecraft:water";
                            if (!inWater) {
                                uintptr_t rel = 0;
                                if (ecs_elem(kActorRotVt, 16, rel) && in_maps(rel, 16, "r", nullptr)) {
                                    float rv[4];
                                    memcpy(rv, (void *)rel, 16);
                                    float yawr = rv[1] * 0.0174532925f;
                                    uintptr_t sv2 = 0;
                                    if (ecs_elem(kStateVectorVt, 36, sv2) &&
                                        in_maps(sv2 + 24, 12, "rw", nullptr)) {
                                        float *vp = (float *)(sv2 + 24);
                                        vp[0] = -sinf(yawr) * 0.28f;
                                        vp[2] = cosf(yawr) * 0.28f;
                                    }
                                }
                            }
                        }
                    }
                }
                unsigned sm = gSprintMask.load();
                if (sm)
                    *(unsigned char *)(el + gSprintOff.load()) |= (unsigned char)sm;
            }
        }
    }
    if (gVelActive.load() && mono_ms() < gVelUntilMs.load()) {
        uintptr_t el2 = 0;
        if (ecs_elem(kStateVectorVt, 36, el2) && in_maps(el2 + 24, 12, "rw", nullptr)) {
            float vv[3] = {gVelX.load(), gVelY.load(), gVelZ.load()};
            memcpy((void *)(el2 + 24), vv, 12);
        }
    }
    if (gNativeLook.load()) {
        uintptr_t el = 0;
        if (ecs_elem(kActorRotVt, 16, el) && in_maps(el, 16, "rw", nullptr)) {
            float v[4] = {gNativePitch.load(), gNativeYaw.load(),
                          gNativePitch.load(), gNativeYaw.load()};
            memcpy((void *)el, v, 16);
        }
    }
}

extern "C" {
__attribute__((visibility("hidden"))) void *gOrigRotWrite = nullptr;
__attribute__((visibility("hidden"))) void *gOrigRotWrite2 = nullptr;
__attribute__((visibility("hidden"))) void *gOrigRotWrite3 = nullptr;
__attribute__((visibility("hidden"))) void *gOrigRotWrite4 = nullptr;
__attribute__((visibility("hidden"))) void *gOrigRotWrite5 = nullptr;
}
extern "C" void rot_write_hook();
extern "C" void rot_write_hook2();
extern "C" void rot_write_hook3();
extern "C" void rot_write_hook4();
extern "C" void rot_write_hook5();
extern "C" void rot_write_handler() {
    if (!gNativeLook.load()) return;
    uintptr_t el = 0;
    if (ecs_elem(kActorRotVt, 16, el) && in_maps(el, 16, "rw", nullptr)) {
        float v[4] = {gNativePitch.load(), gNativeYaw.load(),
                      gNativePitch.load(), gNativeYaw.load()};
        memcpy((void *)el, v, 16);
    }
}

static void native_move_off() {
    gNativeMove.store(false);
    gNativeJump.store(false);
    gNativeJumpUntilMs.store(0);
    uintptr_t el = 0;
    if (ecs_elem(kMoveInputVt, 100, el) && in_maps(el, 100, "rw", nullptr)) {
        *(float *)(el + gNativeOffF.load()) = 0.0f;
        *(float *)(el + gNativeOffS.load()) = 0.0f;
        *(unsigned char *)(el + gNativeOffJ.load()) &= (unsigned char)~0x01;
    }
    gExec.touchHeld = false;
}

static void apply_jump_tick() {
    if (!gJumpActive.load()) return;
    uint64_t now = mono_ms();
    bool joyHeld = gTouchActive.load() && gTouchPhase.load() >= 1;
    if (!gJumpDownSent.load()) {
        char b[384];
        if (joyHeld)
            snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"pointer_down\",\"index\":1,\"pointers\":[[0,%d,%d],[1,1775,430]]}",
                     gTouchDragX.load(), gTouchDragY.load());
        else
            snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"down\",\"index\":0,\"pointers\":[[1,1775,430]]}");
        engine_rpc(b);
        gJumpDownSent.store(true);
    }
    if (now >= gJumpUntilMs.load()) {
        char b[384];
        if (joyHeld)
            snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"pointer_up\",\"index\":1,\"pointers\":[[0,%d,%d],[1,1775,430]]}",
                     gTouchDragX.load(), gTouchDragY.load());
        else
            snprintf(b, sizeof(b), "{\"action\":\"touch\",\"kind\":\"up\",\"index\":0,\"pointers\":[[1,1775,430]]}");
        engine_rpc(b);
        gJumpDownSent.store(false);
        gJumpActive.store(false);
    }
}
static void vel_pulse_y(float vy, uint64_t durMs) {
    uintptr_t el = 0;
    float cv[3] = {0, 0, 0};
    if (ecs_elem(kStateVectorVt, 36, el) && in_maps(el + 24, 12, "r", nullptr))
        memcpy(cv, (void *)(el + 24), 12);
    gVelX.store(cv[0]); gVelY.store(vy); gVelZ.store(cv[2]);
    gVelUntilMs.store(mono_ms() + durMs);
    gVelActive.store(true);
}
static void jump_pulse() { vel_pulse_y(0.42f, 150); }

static void select_best_tool_for(const std::string &blockName);
static bool break_block_at(int x, int y, int z, int face) {
    {
        uintptr_t bs2 = resolve_block_source();
        if (bs2) {
            uintptr_t bb = 0;
            std::string nm = block_name_at(bs2, x, y, z, &bb);
            // HARD guard: never call GameMode for air/fluids/unbreakables.
            if (baritone::bt::nameNeverBreak(nm)) {
                char lb[256];
                snprintf(lb, sizeof(lb), "break_skipped_fluid %s at %d %d %d", nm.c_str(), x, y, z);
                bt_exc_log("break", lb);
                return false;
            }
            {
                baritone::bt::RuntimeSettings rs;
                rs.avoidUpdatingFallingBlocks = gSettings.getBool("avoidUpdatingFallingBlocks", true);
                rs.strictLiquidCheck = gSettings.getBool("strictLiquidCheck", false);
                rs.blocksToDisallowBreaking = gSettings.getList("blocksToDisallowBreaking");
                if (baritone::bt::avoidBreakingAt(x, y, z, rs)) {
                    char lb[256];
                    snprintf(lb, sizeof(lb), "break_skipped_avoid %s at %d %d %d", nm.c_str(), x, y, z);
                    bt_exc_log("break", lb);
                    return false;
                }
            }
            select_best_tool_for(nm);
        }
    }
    uintptr_t lp = gLocalPlayer.load();
    uintptr_t gm = (lp && in_maps(lp + 0xa08, 8, "r", nullptr))
        ? *(uintptr_t *)(lp + 0xa08) : 0;
    if (!gm || !in_maps(gm, 8, "r", nullptr)) return false;
    uintptr_t vt = *(uintptr_t *)gm;
    struct { int x, y, z; } pos = {x, y, z};
    unsigned char f = (unsigned char)face, has = 0;
    uintptr_t fn2 = in_maps(vt + 2 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 2 * 8) : 0;
    uintptr_t fn3 = in_maps(vt + 3 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 3 * 8) : 0;
    uintptr_t fn4 = in_maps(vt + 4 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 4 * 8) : 0;
    if (fn2 && in_maps(fn2, 4, "x", "mc"))
        ((void (*)(void *, void *, unsigned char, unsigned char *))fn2)((void *)gm, &pos, f, &has);
    if (fn4 && in_maps(fn4, 4, "x", "mc")) {
        float pp[3] = {0, 0, 0};
        ((void (*)(void *, void *, unsigned char, void *, unsigned char *))fn4)((void *)gm, &pos, f, pp, &has);
    }
    if (fn3 && in_maps(fn3, 4, "x", "mc"))
        ((void (*)(void *, void *, unsigned char))fn3)((void *)gm, &pos, f);
    {   // Single-cell cache mutation on verified break (no refill).
        uintptr_t bs3 = resolve_block_source();
        if (bs3) {
            uintptr_t bb3 = 0;
            std::string now = block_name_at(bs3, x, y, z, &bb3);
            if (now == "minecraft:air" || now == "minecraft:cave_air" ||
                now == "minecraft:void_air")
                snap_set_cell(x, y, z, "minecraft:air");
            else {
                char lb[256];
                snprintf(lb, sizeof(lb), "break_noeffect %s at %d %d %d face %d",
                         now.c_str(), x, y, z, face);
                bt_exc_log("break", lb);
            }
        }
    }
    return true;
}

static bool nameNeedsBreak(const std::string &nm) {
    if (nm.empty() || nm == "minecraft:air" || nm == "minecraft:cave_air") return false;
    auto bi = baritone::classify(nm);
    if (bi.flags & (baritone::BF_AIR | baritone::BF_PASSABLE | baritone::BF_WATER)) return false;
    if (bi.flags & baritone::BF_LAVA) return false;
    if (bi.flags & baritone::BF_CLIMBABLE) return false;
    return true;
}


/* ---- Milestone 3A: inventory, auto-tool, processes ---------------------- */
static std::string stack_item_name(uintptr_t stack) {
    uintptr_t blk = 0, item = 0;
    if (in_maps(stack + 0x18, 8, "r", nullptr)) blk = *(uintptr_t *)(stack + 0x18);
    if (blk && in_maps(blk, 0x70, "r", nullptr)) {
        uintptr_t leg = *(uintptr_t *)(blk + 0x68);
        if (leg && in_maps(leg + 0xc8, 0x10, "r", nullptr)) {
            std::string n = hashed_name(leg + 0xc8);
            if (!n.empty()) return n;
        }
    }
    if (in_maps(stack + 8, 8, "r", nullptr)) item = *(uintptr_t *)(stack + 8);
    if (item && in_maps(item, 8, "r", nullptr)) {
        uintptr_t tgt = *(uintptr_t *)item;
        if (tgt && in_maps(tgt, 0x100, "r", nullptr)) {
            const unsigned char *b = (const unsigned char *)tgt;
            for (int i = 0; i + 11 < 0x100; i++) {
                if (memcmp(b + i, "minecraft:", 10) == 0) {
                    std::string n;
                    for (int j = i; j < 0x100; j++) {
                        char ch = (char)b[j];
                        if ((ch >= 'a' && ch <= 'z') || ch == ':' || ch == '_' || (ch >= '0' && ch <= '9')) n += ch;
                        else break;
                    }
                    if (!n.empty()) return n;
                }
            }
        }
    }
    return "";
}

static uintptr_t inventory_begin() {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0xc48, 8, "r", nullptr)) return 0;
    uintptr_t inv = *(uintptr_t *)(lp + 0xc48);
    if (!inv || !in_maps(inv + 0x140, 8, "r", nullptr)) return 0;
    return *(uintptr_t *)(inv + 0x140);
}

static int hotbar_selected() {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x590, 8, "r", nullptr)) return -1;
    uintptr_t pinv = *(uintptr_t *)(lp + 0x590);
    if (!pinv || !in_maps(pinv + 0x10, 4, "r", nullptr)) return -1;
    return *(int *)(pinv + 0x10);
}

static bool select_hotbar_slot(int slot) {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x590, 8, "rw", nullptr)) return false;
    uintptr_t pinv = *(uintptr_t *)(lp + 0x590);
    if (!pinv || !in_maps(pinv + 0x10, 4, "rw", nullptr)) return false;
    *(int *)(pinv + 0x10) = slot;
    return true;
}

static int find_hotbar_slot(const std::string &substr, bool anyBlock) {
    uintptr_t begin = inventory_begin();
    if (!begin) return -1;
    for (int slot = 0; slot < 9; slot++) {
        uintptr_t stack = begin + (uintptr_t)slot * 152;
        if (!in_maps(stack, 0x28, "r", nullptr)) continue;
        uintptr_t item = *(uintptr_t *)(stack + 8);
        uintptr_t blk = *(uintptr_t *)(stack + 0x18);
        if (!item && !blk) continue;
        if (anyBlock) { if (blk) return slot; continue; }
        std::string n = stack_item_name(stack);
        if (!n.empty() && n.find(substr) != std::string::npos) return slot;
    }
    return -1;
}

static void select_best_tool_for(const std::string &blockName) {
    if (!gSettings.getBool("autoTool", true) || gSettings.getBool("assumeExternalAutoTool", false))
        return;
    const char *kw = nullptr;
    auto has = [&](const char *t) { return blockName.find(t) != std::string::npos; };
    if (has("ore") || has("stone") || has("deepslate") || has("cobble") || has("brick") ||
        has("concrete") || has("basalt") || has("blackstone") || has("obsidian"))
        kw = "pickaxe";
    else if (has("log") || has("wood") || has("planks") || has("fence") || has("door") ||
             has("trapdoor") || has("chest") || has("bookshelf"))
        kw = "_axe";
    else if (has("dirt") || has("grass_block") || has("sand") || has("gravel") ||
             has("clay") || has("mud") || has("soul_sand") || has("snow"))
        kw = "shovel";
    else if (has("leaves"))
        kw = "shears";
    if (!kw) return;
    int slot = find_hotbar_slot(kw, false);
    if (slot >= 0) select_hotbar_slot(slot);
}

static int find_throwaway_slot() {
    // Java InventoryBehavior acceptableThrowawayItems (default list order):
    // dirt, cobblestone, netherrack, stone (+ common solids). Exact-name
    // match only: never tools/chests/saplings/empty slots.
    static const char *kThrow[] = {
        "minecraft:dirt", "minecraft:cobblestone", "minecraft:netherrack",
        "minecraft:stone", "minecraft:blackstone", "minecraft:sandstone",
        "minecraft:red_sandstone", "minecraft:deepslate", "minecraft:cobbled_deepslate",
        "minecraft:granite", "minecraft:diorite", "minecraft:andesite",
        "minecraft:terracotta", "minecraft:clay", "minecraft:moss_block",
    };
    uintptr_t begin = inventory_begin();
    if (!begin) return -1;
    for (const char *want : kThrow) {
        for (int slot = 0; slot < 9; slot++) {
            uintptr_t stack = begin + (uintptr_t)slot * 152;
            if (!in_maps(stack, 0x28, "r", nullptr)) continue;
            if (stack_item_name(stack) == want) return slot;
        }
    }
    for (int slot = 0; slot < 9; slot++) {
        uintptr_t stack = begin + (uintptr_t)slot * 152;
        if (!in_maps(stack, 0x28, "r", nullptr)) continue;
        std::string n = stack_item_name(stack);
        if (n.size() > 7 && n.compare(n.size() - 7, 7, "_planks") == 0) return slot;
    }
    return -1;
}

static void select_throwaway_slot() {
    int slot = find_throwaway_slot();
    if (slot >= 0) select_hotbar_slot(slot);
}

static bool place8_call(int x, int y, int z, int face, int sel, float fv) {
    uintptr_t lp = gLocalPlayer.load();
    uintptr_t gm = (lp && in_maps(lp + 0xa08, 8, "r", nullptr))
        ? *(uintptr_t *)(lp + 0xa08) : 0;
    if (!gm || !in_maps(gm, 8, "r", nullptr)) return false;
    uintptr_t vt = *(uintptr_t *)gm;
    uintptr_t fn = in_maps(vt + 8 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 8 * 8) : 0;
    if (!fn || !in_maps(fn, 4, "x", "mc")) return false;
    struct { int x, y, z; } pos = {x, y, z};
    ((void (*)(void *, void *, unsigned char, int, float))fn)(
        (void *)gm, &pos, (unsigned char)face, sel, fv);
    return true;
}

static bool aim_at_point(float bcx, float bcy, float bcz) {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x56c, 12, "r", nullptr)) return false;
    float pos[3];
    memcpy(pos, (void *)(lp + 0x56c), 12);
    float eyeY = pos[1];
    float dx = bcx - pos[0], dy = bcy - eyeY, dz = bcz - pos[2];
    float yawT = atan2f(-dx, dz) * 57.2957795f;
    float pitT = atan2f(-dy, sqrtf(dx * dx + dz * dz)) * 57.2957795f;
    gNativeYaw.store(yawT);
    gNativePitch.store(pitT);
    gNativeLook.store(true);
    {
        // Aim the render camera (head) with a touch swipe: GameMode breaks
        // raycast from the camera, so body-only aim misses whenever head
        // yaw/pitch diverge from body (executor breaks stalled on this).
        uintptr_t hel = 0;
        if (ecs_elem(kHeadRotVt, 16, hel) && in_maps(hel, 16, "r", nullptr)) {
            float hv[4];
            memcpy(hv, (void *)hel, 16);
            float headYaw = hv[0];
            float camPitch = hv[2];
            {
                uintptr_t model3 = 0, hud3 = 0;
                uintptr_t ci3 = resolve_client_instance(&model3, &hud3);
                uintptr_t lr3 = 0, lrp3 = 0;
                if (ci3 && in_maps(ci3 + 0x1b8, 8, "r", nullptr)) lr3 = *(uintptr_t *)(ci3 + 0x1b8);
                if (lr3 && in_maps(lr3, 8, "r", nullptr) &&
                    *(uintptr_t *)lr3 == gBase + 0x13a55af0 &&
                    in_maps(lr3 + 0x430, 8, "r", nullptr))
                    lrp3 = *(uintptr_t *)(lr3 + 0x430);
                if (lrp3 && in_maps(lrp3, 8, "r", nullptr) &&
                    *(uintptr_t *)lrp3 == gBase + 0x13a56340 &&
                    in_maps(lrp3 + 0x7d8, 64, "r", nullptr)) {
                    float camw2[16];
                    memcpy(camw2, (void *)(lrp3 + 0x7d8), 64);
                    float fy = -camw2[9];
                    if (fy < -1.f) fy = -1.f;
                    if (fy > 1.f) fy = 1.f;
                    camPitch = asinf(fy) * 57.2957795f;
                }
            }
            float yawErr = angle_diff(yawT, headYaw);
            float pitErr = pitT - camPitch;
            if (fabsf(yawErr) > 2.f || fabsf(pitErr) > 2.f) {
                int dx = (int)lrintf(yawErr * 4.0f);
                int dy = (int)lrintf(pitErr * 3.8f);
                if (dx > 640) dx = 640; if (dx < -640) dx = -640;
                if (dy > 640) dy = 640; if (dy < -640) dy = -640;
                char sb[256];
                snprintf(sb, sizeof(sb),
                    "{\"action\":\"swipe\",\"x1\":960,\"y1\":540,\"x2\":%d,\"y2\":%d,\"durationMs\":110}",
                    960 + dx, 540 + dy);
                engine_rpc(sb);
            }
        }
    }
    return true;
}

static bool aim_at_cell(int x, int y, int z) {
    return aim_at_point(x + 0.5f, y + 0.5f, z + 0.5f);
}

static int face_toward_player(int bx, int by, int bz) {
    uintptr_t lp = gLocalPlayer.load();
    float pos[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(pos, (void *)(lp + 0x56c), 12);
    float dx = pos[0] - (bx + 0.5f), dy = (pos[1] - 1.62f) - (by + 0.5f), dz = pos[2] - (bz + 0.5f);
    int fy = (int)floorf(pos[1] - 1.62f);
    (void)dy;
    if (by > fy) return 0;
    if (by < fy) return 1;
    if (fabsf(dx) > fabsf(dz)) return dx > 0 ? 5 : 4;
    return dz > 0 ? 3 : 2;
}

/* --- process states --- */
enum ProcMode { PM_NONE=0, PM_MINE=1, PM_FARM=2, PM_FOLLOW=3, PM_TUNNEL=4, PM_EXPLORE=5 };
struct ProcState {
    int mode = 0;
    bool active = false;
    std::vector<std::string> targets;
    int mined = 0, harvested = 0;
    uint64_t nextScanMs = 0;
    int tunDirX = 0, tunDirZ = 1, tunH = 2, tunW = 1, tunDepth = 0;
    baritone::BlockPos tunOrigin{0,0,0};
    double tunTraveled = 0;
    float lastX = 0, lastZ = 0;
    int exploreRot = 0;
};
static ProcState gProc;

struct SelState {
    bool has1 = false, has2 = false;
    baritone::BlockPos p1, p2;
    std::vector<std::pair<baritone::BlockPos, std::string>> undoCells;
};
static SelState gSel;

struct SelJob {
    bool active = false;
    std::vector<baritone::BlockPos> cells;
    int op = 0; // 0 break, 1 place(face up into cell)
    std::string placeName;
    size_t cursor = 0;
    uint64_t lastMs = 0;
};
static SelJob gSelJob;

static bool scan_nearest(const std::vector<std::string> &targets, int radius, int yRange,
                         baritone::BlockPos &out, float &outDist) {
    // Snapshot first (fast), verify live before returning.
    uintptr_t bs = resolve_block_source();
    float best = 1e18f;
    bool found = false;
    uintptr_t lp = gLocalPlayer.load();
    float pos[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(pos, (void *)(lp + 0x56c), 12);
    int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
    auto consider = [&](int x, int y, int z, const std::string &nm) {
        for (auto &t : targets) if (nm == t) {
            float d = (float)((x-fx)*(x-fx) + (y-fy)*(y-fy) + (z-fz)*(z-fz));
            if (d < best) { best = d; out = {x, y, z}; outDist = sqrtf(d); found = true; }
        }
    };
    {
        std::lock_guard<std::mutex> lk(gSnapMutex);
        if (!gSnap.cells.empty()) {
            for (auto &kv : gSnap.cells) {
                const std::string &nm = gSnap.nameOf(kv.second);
                int x = gFill.x0, y = 0, z = 0;
                (void)x; (void)y; (void)z;
                // decode key not stored; iterate via names is useless without coords.
                (void)nm;
                break; // snapshot keyed by hash: use live scan below instead
            }
        }
    }
    if (bs) {
        for (int x = fx - radius; x <= fx + radius; x++)
            for (int z = fz - radius; z <= fz + radius; z++)
                for (int y = fy - yRange; y <= fy + yRange; y++) {
                    uintptr_t blk = 0;
                    std::string nm = block_name_at(bs, x, y, z, &blk);
                    if (!nm.empty()) consider(x, y, z, nm);
                }
    }
    return found;
}

static bool adjacent_target(const std::vector<std::string> &targets, const std::string &extraName,
                            baritone::BlockPos &out) {
    uintptr_t bs = resolve_block_source();
    if (!bs) return false;
    uintptr_t lp = gLocalPlayer.load();
    float pos[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(pos, (void *)(lp + 0x56c), 12);
    int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++)
            for (int dz = -1; dz <= 1; dz++) {
                if (dx == 0 && dz == 0 && dy == 0) continue;
                uintptr_t blk = 0;
                std::string nm = block_name_at(bs, fx + dx, fy + dy, fz + dz, &blk);
                for (auto &t : targets) if (nm == t) { out = {fx + dx, fy + dy, fz + dz}; return true; }
                if (!extraName.empty() && nm == extraName) { out = {fx + dx, fy + dy, fz + dz}; return true; }
            }
    return false;
}

static bool proc_break_cell(int x, int y, int z, uint64_t now) {
    static uint64_t lastBreak = 0;
    if (now - lastBreak < 300) return false;
    uintptr_t bs = resolve_block_source();
    std::string nm;
    if (bs) { uintptr_t blk = 0; nm = block_name_at(bs, x, y, z, &blk); }
    select_best_tool_for(nm);
    aim_at_cell(x, y, z);
    int face = face_toward_player(x, y, z);
    break_block_at(x, y, z, face);
    lastBreak = now;
    return true;
}

static bool cell_passable_now(int x, int y, int z) {
    uintptr_t bs = resolve_block_source();
    if (!bs) return true;
    uintptr_t blk = 0;
    std::string nm = block_name_at(bs, x, y, z, &blk);
    if (nm.empty()) return true;
    auto bi = baritone::classify(nm);
    return (bi.flags & (baritone::BF_AIR | baritone::BF_PASSABLE | baritone::BF_WATER)) != 0;
}

/* Async snapshot scan (worker thread; zero tick-thread getBlock storms). */
static std::atomic<bool> gScanRunning{false};
static std::atomic<bool> gScanDone{false};
static bool gScanFound = false;
static baritone::BlockPos gScanMatch{0,0,0};
static void launch_scan(const std::vector<std::string> &targets, int radius, int yRange) {
    if (gScanRunning.load()) return;
    float pos[3] = {0,0,0};
    uintptr_t lp = gLocalPlayer.load();
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(pos, (void *)(lp + 0x56c), 12);
    gScanRunning.store(true);
    gScanDone.store(false);
    gScanFound = false;
    std::thread([targets, radius, yRange, pos]() mutable {
        setpriority(PRIO_PROCESS, 0, 10);
        std::unordered_map<baritone::BlockPos, baritone::BlockInfo, baritone::PosHash> copy;
        std::vector<std::string> names;
        {
            std::lock_guard<std::mutex> lk(gSnapMutex);
            copy = gCoordMap;
            names = gSnap.names;
        }
        int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
        float best = 1e18f;
        bool found = false;
        baritone::BlockPos bestPos{0,0,0};
        for (auto &kv : copy) {
            int x = kv.first.x, y = kv.first.y, z = kv.first.z;
            if (std::abs(x - fx) > radius || std::abs(z - fz) > radius || std::abs(y - fy) > yRange) continue;
            int nid = kv.second.nameId;
            if (nid < 0 || (size_t)nid >= names.size()) continue;
            const std::string &nm = names[nid];
            bool match = false;
            for (auto &t : targets) if (nm == t) { match = true; break; }
            if (!match) continue;
            float d = (float)((x-fx)*(x-fx) + (y-fy)*(y-fy) + (z-fz)*(z-fz));
            if (d < best) { best = d; bestPos = kv.first; found = true; }
        }
        gScanMatch = bestPos;
        gScanFound = found;
        gScanRunning.store(false);
        gScanDone.store(true);
    }).detach();
}

static void zero_hvel() {
    uintptr_t el = 0;
    if (ecs_elem(kStateVectorVt, 36, el) && in_maps(el + 24, 12, "rw", nullptr)) {
        *(float *)(el + 24) = 0.0f;
        *(float *)(el + 32) = 0.0f;
    }
}

static void process_tick() {
    uint64_t now = mono_ms();
    // Sel job (independent of executor)
    if (gSelJob.active) {
        if (now - gSelJob.lastMs > 150 && gSelJob.cursor < gSelJob.cells.size()) {
            auto c = gSelJob.cells[gSelJob.cursor];
            uintptr_t bs = resolve_block_source();
            if (gSelJob.op == 0) {
                if (bs) {
                    uintptr_t blk = 0;
                    std::string nm = block_name_at(bs, c.x, c.y, c.z, &blk);
                    select_best_tool_for(nm);
                }
                aim_at_cell(c.x, c.y, c.z);
                break_block_at(c.x, c.y, c.z, face_toward_player(c.x, c.y, c.z));
            } else {
                aim_at_cell(c.x, c.y - 1, c.z);
                place8_call(c.x, c.y - 1, c.z, 1, hotbar_selected(), 1.0f);
            }
            gSelJob.cursor++;
            gSelJob.lastMs = now;
        }
        if (gSelJob.cursor >= gSelJob.cells.size()) {
            gSelJob.active = false;
            gExec.status = "sel_done";
        }
    }
    if (!gProc.active || gExec.active || gFill.active || gCalcRunning.load()) return;
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x56c, 12, "r", nullptr)) return;
    float pos[3];
    memcpy(pos, (void *)(lp + 0x56c), 12);
    int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
    if (gProc.mode == PM_MINE || gProc.mode == PM_FARM) {
        baritone::BlockPos adj;
        bool isFarm = gProc.mode == PM_FARM;
        if (adjacent_target(gProc.targets, "", adj)) {
            // break (harvest) adjacent target, then replant for farm
            static baritone::BlockPos lastCell{-9999,0,0};
            static uint64_t lastBr = 0;
            if (adj.x != lastCell.x || adj.y != lastCell.y || adj.z != lastCell.z || now - lastBr > 300) {
                if (proc_break_cell(adj.x, adj.y, adj.z, now)) {
                    lastCell = adj; lastBr = now;
                }
            }
            if (cell_passable_now(adj.x, adj.y, adj.z)) {
                if (isFarm) {
                    gProc.harvested++;
                    // replant: pick seed slot for this crop type if available
                    const char *seedKw = nullptr;
                    uintptr_t bs2 = resolve_block_source();
                    std::string cn;
                    // crop name from targets matching adj (re-scan name was target); use first matching target
                    for (auto &t : gProc.targets) { cn = t; break; }
                    if (cn.find("wheat") != std::string::npos) seedKw = "wheat_seeds";
                    else if (cn.find("carrot") != std::string::npos) seedKw = "carrot";
                    else if (cn.find("potato") != std::string::npos) seedKw = "potato";
                    else if (cn.find("beetroot") != std::string::npos) seedKw = "beetroot_seeds";
                    else if (cn.find("nether_wart") != std::string::npos) seedKw = "nether_wart";
                    else if (cn.find("melon") != std::string::npos) seedKw = "melon_seeds";
                    else if (cn.find("sugar_cane") != std::string::npos) seedKw = "sugar_cane";
                    else if (cn.find("bamboo") != std::string::npos) seedKw = "bamboo";
                    else if (cn.find("cactus") != std::string::npos) seedKw = "cactus";
                    else if (cn.find("sapling") != std::string::npos) seedKw = "sapling";
                    if (seedKw) {
                        int s = find_hotbar_slot(seedKw, false);
                        if (s >= 0) {
                            select_hotbar_slot(s);
                            aim_at_cell(adj.x, adj.y - 1, adj.z);
                            place8_call(adj.x, adj.y - 1, adj.z, 1, s, 1.0f);
                        }
                    }
                } else {
                    gProc.mined++;
                }
                lastCell = {-9999, 0, 0};
            }
            return;
        }
        if (gScanRunning.load()) return;
        if (gScanDone.load()) {
            gScanDone.store(false);
            if (gScanFound) {
                GoalSpec spec; spec.type = 5;
                spec.x = gScanMatch.x; spec.y = gScanMatch.y; spec.z = gScanMatch.z;
                spec.desc = "MineTarget";
                start_pathfinding(spec);
                return;
            }
            // fallthrough to branch mining below
        } else {
            if (now < gProc.nextScanMs) return;
            gProc.nextScanMs = now + 800;
            launch_scan(gProc.targets, 24, 12);
            return;
        }
        {
            // branch mine ahead
            float pitch = 0, yaw = 0;
            read_rot(pitch, yaw);
            double rad = yaw * 0.0174532925;
            int gx = fx + (int)std::round(-sinf((float)rad) * 12);
            int gz = fz + (int)std::round(cosf((float)rad) * 12);
            GoalSpec spec; spec.type = 0; spec.x = gx; spec.y = fy; spec.z = gz;
            spec.desc = "BranchMine";
            start_pathfinding(spec);
        }
        return;
    }
    if (gProc.mode == PM_FOLLOW) {
        if (now < gProc.nextScanMs) return;
        gProc.nextScanMs = now + 2000;
        // nearest other entity from StateVector pool
        uintptr_t reg = 0;
        if (!in_maps(lp + 0x10, 8, "r", nullptr)) return;
        reg = *(uintptr_t *)(lp + 0x10);
        if (!reg || !in_maps(reg + 0x58, 8, "r", nullptr)) return;
        uint32_t ent = *(uint32_t *)(lp + 0x18);
        uintptr_t poolbase = *(uintptr_t *)(reg + 0x50);
        uintptr_t sentinel = *(uintptr_t *)(reg + 0x58);
        if (!poolbase || !sentinel || sentinel <= poolbase) return;
        size_t count = (sentinel - poolbase) / 32;
        uintptr_t storage = 0;
        for (size_t i = 0; i < count; i++) {
            uintptr_t e = poolbase + i * 32;
            if (!in_maps(e + 0x18, 8, "r", nullptr)) continue;
            uintptr_t st = *(uintptr_t *)(e + 0x10);
            if (!st || !in_maps(st, 8, "r", nullptr)) continue;
            if (*(uintptr_t *)st - gBase == kStateVectorVt) { storage = st; break; }
        }
        if (!storage) return;
        uintptr_t eb = *(uintptr_t *)(storage + 0x20);
        uintptr_t ee = *(uintptr_t *)(storage + 0x28);
        uintptr_t pb = *(uintptr_t *)(storage + 0x50);
        if (!eb || !ee || !pb) return;
        size_t n = (ee - eb) / 4;
        float bestD = 1e18f; float bx = 0, by = 0, bz = 0; bool found = false;
        for (size_t i = 0; i < n; i++) {
            uint32_t id = *(uint32_t *)(eb + i * 4);
            if (id == ent) continue;
            uintptr_t page = *(uintptr_t *)(pb + (i >> 7) * 8);
            if (!page || !in_maps(page + (i & 0x7f) * 36, 36, "r", nullptr)) continue;
            float ep[3];
            memcpy(ep, (void *)(page + (i & 0x7f) * 36), 12);
            float d = (ep[0]-pos[0])*(ep[0]-pos[0]) + (ep[2]-pos[2])*(ep[2]-pos[2]);
            if (d < bestD) { bestD = d; bx = ep[0]; by = ep[1] - 1.62f; bz = ep[2]; found = true; }
        }
        if (found && bestD < 48.0f * 48.0f) {
            GoalSpec spec; spec.type = 3;
            spec.x = (int)floorf(bx); spec.y = (int)floorf(by); spec.z = (int)floorf(bz);
            spec.range = (int)gSettings.getLong("followRadius", 3);
            spec.desc = "Follow";
            start_pathfinding(spec);
        }
        return;
    }
    if (gProc.mode == PM_TUNNEL) {
        // break width x height cross-section ahead, then advance
        static uint64_t lastTun = 0;
        int ax = fx + gProc.tunDirX, az = fz + gProc.tunDirZ;
        // perpendicular offsets
        for (int woff = -(gProc.tunW / 2); woff <= gProc.tunW / 2; woff++) {
            for (int hh = 0; hh < gProc.tunH; hh++) {
                int cx = ax + (gProc.tunDirZ != 0 ? woff : 0);
                int cz = az + (gProc.tunDirX != 0 ? woff : 0);
                int cy = fy + hh;
                if (cx == fx && cz == fz && hh == 0) continue;
                if (!cell_passable_now(cx, cy, cz)) {
                    if (now - lastTun > 300) { proc_break_cell(cx, cy, cz, now); lastTun = now; }
                    return;
                }
            }
        }
        if (gProc.tunDepth > 0) {
            double traveled = sqrtf((float)((fx-gProc.tunOrigin.x)*(fx-gProc.tunOrigin.x) +
                                            (fz-gProc.tunOrigin.z)*(fz-gProc.tunOrigin.z)));
            if (traveled >= gProc.tunDepth) {
                gProc.active = false;
                gExec.status = "tunnel_done";
                return;
            }
        }
        GoalSpec spec; spec.type = 0;
        spec.x = fx + gProc.tunDirX * 8; spec.y = fy; spec.z = fz + gProc.tunDirZ * 8;
        spec.desc = "Tunnel";
        start_pathfinding(spec);
        return;
    }
    if (gProc.mode == PM_EXPLORE) {
        if (now < gProc.nextScanMs) return;
        gProc.nextScanMs = now + 500;
        gProc.exploreRot++;
        float ang = gProc.exploreRot * 0.785398f;
        int gx = fx + (int)std::round(sinf(ang) * 48);
        int gz = fz + (int)std::round(cosf(ang) * 48);
        GoalSpec spec; spec.type = 1; spec.x = gx; spec.z = gz; spec.y = fy;
        spec.desc = "Explore";
        start_pathfinding(spec);
        return;
    }
}


/* ---- 3D path/goal overlay rendered at eglSwapBuffers --------------------
 * The view-projection is built from state we own: player eye position
 * (StateVector) + yaw/pitch (ActorRotation). GL entry points are resolved
 * by the renderer module at init time with dlsym; all GLES2 state is
 * saved/restored by overlay_renderer.hpp around the draw. */
static void *gOrigSwap = nullptr;
// GL entry points MUST be resolved from libGLESv2.so directly (like
// overlay_renderer.hpp): RTLD_DEFAULT finds stubs that do not dispatch
// to the game's GL context (glGetIntegerv returned 0,0,0,0 there).
using BtViewportFn = void (*)(int, int, int, int);
using BtGetIntFn = void (*)(unsigned, int *);
static BtViewportFn resolveGlViewport() {
    static BtViewportFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        void *h = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
        if (h) fn = (BtViewportFn)dlsym(h, "glViewport");
        if (!fn) fn = (BtViewportFn)dlsym(RTLD_DEFAULT, "glViewport");
    }
    return fn;
}
static BtGetIntFn resolveGlGetIntegerv() {
    static BtGetIntFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        void *h = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
        if (h) fn = (BtGetIntFn)dlsym(h, "glGetIntegerv");
        if (!fn) fn = (BtGetIntFn)dlsym(RTLD_DEFAULT, "glGetIntegerv");
    }
    return fn;
}
static baritone::render::OverlayRenderer gOverlay;
static bool gOverlayInitTried = false;
static std::mutex gOverlayMutex;
static std::vector<baritone::render::Vec3> gOvPath;
static bool gOvHasGoal = false;
static baritone::render::BlockPos gOvGoal;
static bool gOvHasTarget = false;
static baritone::render::BlockPos gOvTarget;
static bool gOvHasSel = false;
static baritone::render::BlockPos gOvSel1, gOvSel2;
static std::vector<baritone::render::BlockPos> gOvHighlights;
static bool gOvHasBreak = false;
static baritone::render::BlockPos gOvBreak;

static void overlay_publish() {
    std::vector<baritone::render::Vec3> path;
    // In src2 mode gExec.steps is an overlay-only mirror of the active
    // path; publish it only while the src2 executor is executing so a
    // finished/cancelled path never lingers on screen.
    bool publishPath = !gBtActive || (gBtPtr && gBtPtr->executing());
    if (publishPath) {
        for (auto &st : gExec.steps)
            path.push_back(baritone::render::Vec3(st.pos.x + 0.5f, st.pos.y + 0.12f, st.pos.z + 0.5f));
    }
    bool hasGoal = gHasGoal;
    baritone::render::BlockPos goal{gGoalSpec.x, gGoalSpec.y, gGoalSpec.z};
    bool hasTarget = false;
    baritone::render::BlockPos target;
    if (gExec.active && gExec.idx < gExec.steps.size()) {
        auto t = gExec.steps[gExec.idx].pos;
        target = {t.x, t.y, t.z};
        hasTarget = true;
    }
    bool hasSel = gSel.has1 && gSel.has2;
    baritone::render::BlockPos s1{gSel.p1.x, gSel.p1.y, gSel.p1.z};
    baritone::render::BlockPos s2{gSel.p2.x, gSel.p2.y, gSel.p2.z};
    // Top-20 closest mine targets (cyan) + current break cell (red).
    std::vector<baritone::render::BlockPos> highlights;
    bool hasBreak = false;
    baritone::render::BlockPos breakPos;
    if (gBtActive && gBtPtr) {
        for (auto &p : gBtPtr->processes().mine().highlightTargets(20))
            highlights.push_back({p.x, p.y, p.z});
        baritone::BlockPos bc;
        if (gBtPtr->executor().currentBreakCell(bc)) {
            hasBreak = true; breakPos = {bc.x, bc.y, bc.z};
        } else if (gBtPtr->processes().mine().breakTarget(bc)) {
            hasBreak = true; breakPos = {bc.x, bc.y, bc.z};
        }
    }
    std::lock_guard<std::mutex> lk(gOverlayMutex);
    gOvPath.swap(path);
    gOvHasGoal = hasGoal; gOvGoal = goal;
    gOvHasTarget = hasTarget; gOvTarget = target;
    gOvHasSel = hasSel; gOvSel1 = s1; gOvSel2 = s2;
    gOvHighlights.swap(highlights);
    gOvHasBreak = hasBreak; gOvBreak = breakPos;
}

static void mat4Mul(const float *a, const float *b, float *out) {
    // column-major a * b
    float r[16];
    for (int c = 0; c < 4; c++)
        for (int rr = 0; rr < 4; rr++) {
            float sum = 0;
            for (int k = 0; k < 4; k++) sum += a[k * 4 + rr] * b[c * 4 + k];
            r[c * 4 + rr] = sum;
        }
    for (int i = 0; i < 16; i++) out[i] = r[i];
}

static std::atomic<uintptr_t> gProjOffset{0xf74};

static std::atomic<uintptr_t> gLrpCache{0};
// Cached LevelRendererPlayer resolution: the full CI chain intermittently
// fails mid-frame (chat screen vt swaps), toggling the overlay between the
// exact engine view and the eye-synthesized fallback (visible swing/jitter
// in 3rd person). Cache the last validated LRP and reuse it.
static uintptr_t resolveLRP() {
    uintptr_t c = gLrpCache.load(std::memory_order_relaxed);
    if (c && in_maps(c, 8, "r", nullptr) && *(uintptr_t *)c == gBase + 0x13a56340)
        return c;
    uintptr_t model = 0, hud = 0;
    uintptr_t ci = resolve_client_instance(&model, &hud);
    uintptr_t lr = 0, lrp = 0;
    if (ci && in_maps(ci + 0x1b8, 8, "r", nullptr)) lr = *(uintptr_t *)(ci + 0x1b8);
    if (lr && in_maps(lr, 8, "r", nullptr) &&
        *(uintptr_t *)lr == gBase + 0x13a55af0 &&
        in_maps(lr + 0x430, 8, "r", nullptr))
        lrp = *(uintptr_t *)(lr + 0x430);
    if (lrp && in_maps(lrp, 8, "r", nullptr) && *(uintptr_t *)lrp == gBase + 0x13a56340)
        gLrpCache.store(lrp, std::memory_order_relaxed);
    else
        lrp = 0;
    return lrp;
}

static void buildViewProj(float ex, float ey, float ez, float yawDeg, float pitchDeg,
                          float aspect, float *out) {
    const float D2R = 0.017453292519943295f;
    float yaw = yawDeg * D2R, pitch = pitchDeg * D2R;
    float cp = cosf(pitch), sp = sinf(pitch);
    float fx = -sinf(yaw) * cp, fy = -sp, fz = cosf(yaw) * cp;
    // view = lookAt(eye, eye+f, up)
    float zx = -fx, zy = -fy, zz = -fz; // camera looks down -z
    float upx = 0, upy = 1, upz = 0;
    // if forward nearly vertical, pick a different up
    if (fabsf(fz * 0 + fy) > 0.99f) { upx = 0; upy = 0; upz = 1; }
    float xx = upy * zz - upz * zy, xy = upz * zx - upx * zz, xz = upx * zy - upy * zx;
    float xl = sqrtf(xx * xx + xy * xy + xz * xz);
    if (xl < 1e-5f) xl = 1;
    xx /= xl; xy /= xl; xz /= xl;
    float yx = zy * xz - zz * xy, yy = zz * xx - zx * xz, yz = zx * xy - zy * xx;
    // column-major storage of rows-as-axes: M[row][col] = arr[col*4+row].
    float view[16] = {
        xx, yx, zx, 0,
        xy, yy, zy, 0,
        xz, yz, zz, 0,
        -(xx * ex + xy * ey + xz * ez), -(yx * ex + yy * ey + yz * ez),
        -(zx * ex + zy * ey + zz * ez), 1};
    // perspective: prefer the engine's live projection matrix from
    // LevelRendererPlayer (validated in Python: m[11]==-1, m[15]==0,
    // m[5] in range). Offset selectable at runtime (#render projA/projB).
    float proj[16];
    bool haveLive = false;
    {
        uintptr_t off = gProjOffset.load(std::memory_order_relaxed);
        if (off) {
            uintptr_t lrp = resolveLRP();
            if (lrp && in_maps(lrp, 8, "r", nullptr) &&
                *(uintptr_t *)lrp == gBase + 0x13a56340 &&
                in_maps(lrp + off, 64, "r", nullptr)) {
                float cand[16];
                memcpy(cand, (void *)(lrp + off), 64);
                if (cand[11] == -1.0f && cand[15] == 0.0f &&
                    cand[5] > 0.8f && cand[5] < 2.5f) {
                    for (int i = 0; i < 16; i++) proj[i] = cand[i];
                    haveLive = true;
                }
            }
        }
    }
    if (!haveLive) {
        float fovy = 70.0f * D2R, nearP = 0.05f, farP = 512.0f;
        float f = 1.0f / tanf(fovy * 0.5f);
        float hand[16] = {
            f / aspect, 0, 0, 0,
            0, f, 0, 0,
            0, 0, (farP + nearP) / (nearP - farP), -1,
            0, 0, (2 * farP * nearP) / (nearP - farP), 0};
        for (int i = 0; i < 16; i++) proj[i] = hand[i];
    }
    // Prefer the engine's own camera view: inverse of the camera-to-world
    // matrix at LevelRendererPlayer+0x7d8 (tracks the render camera's
    // head yaw/pitch, unlike body ActorRotation). Verified in Python:
    // inv*camw == I and goal-box projection matches head-lookAt exactly.
    // Falls back to the hand-built lookAt view above on any check failure.
    {
        uintptr_t lrp2 = resolveLRP();
        if (lrp2 && in_maps(lrp2, 8, "r", nullptr) &&
            *(uintptr_t *)lrp2 == gBase + 0x13a56340 &&
            in_maps(lrp2 + 0x7d8, 64, "r", nullptr)) {
            float camw[16];
            memcpy(camw, (void *)(lrp2 + 0x7d8), 64);
            float l0 = sqrtf(camw[0]*camw[0] + camw[1]*camw[1] + camw[2]*camw[2]);
            float l1 = sqrtf(camw[4]*camw[4] + camw[5]*camw[5] + camw[6]*camw[6]);
            float l2 = sqrtf(camw[8]*camw[8] + camw[9]*camw[9] + camw[10]*camw[10]);
            float tdx = camw[12] - ex, tdy = camw[13] - ey, tdz = camw[14] - ez;
            float tdist2 = tdx*tdx + tdy*tdy + tdz*tdz;
            if (l0 > 0.9f && l0 < 1.1f && l1 > 0.9f && l1 < 1.1f &&
                l2 > 0.9f && l2 < 1.1f && tdist2 < 2500.0f) {
                float inv[16] = {};
                for (int r = 0; r < 3; r++)
                    for (int c = 0; c < 3; c++)
                        inv[c * 4 + r] = camw[r * 4 + c];
                for (int i = 0; i < 3; i++)
                    inv[12 + i] = -(camw[i * 4 + 0] * camw[12] +
                                     camw[i * 4 + 1] * camw[13] +
                                     camw[i * 4 + 2] * camw[14]);
                inv[15] = 1.0f;
                for (int i = 0; i < 16; i++) view[i] = inv[i];
            }
        }
    }
    mat4Mul(proj, view, out);
}

/* ---- In-game chat: '#' intercept, [Baritone] HUD output, autocomplete ----
 * Outgoing chat is built by the game in the function at mcpe+0xa58e9ac
 * (this, const std::string& text): it constructs a TextPacket on the stack
 * and dispatches it through the packet-sender table. We detour that entry:
 * a leading '#' runs the src2 command locally and suppresses the send.
 * Replies are shown via GuiData's display function at mcpe+0x10051da8
 * (GuiData* via LocalPlayer+0xca8 -> ClientInstance+0x658).
 * Autocomplete: when the chat screen is open, the typed text is snapshot on
 * the tick thread (getText at mcpe+0xa58fdd8 on [chat+0x9e0] service) and a
 * suggestion popup is drawn in NDC space by the swap-thread overlay. */
static std::mutex gChatMutex;
static std::atomic<bool> gChatClosePending{false};
static bool gChatOpenSnap = false;
static std::string gChatTextSnap;
static std::vector<std::string> gChatSuggSnap;

static bool readLibcxxString(const void *obj, std::string &out) {
    if (!obj || !in_maps((uintptr_t)obj, 24, "r", nullptr)) return false;
    const unsigned char *b = (const unsigned char *)obj;
    const char *data = nullptr;
    size_t len = 0;
    if (b[0] & 1) {
        memcpy(&len, b + 8, 8);
        memcpy(&data, b + 16, 8);
        if (len > 4096 || !data || !in_maps((uintptr_t)data, len, "r", nullptr)) return false;
    } else {
        len = b[0] >> 1;
        data = (const char *)b + 1;
        if (len > 22) return false;
    }
    out.assign(data, len);
    return true;
}

static uintptr_t resolveGuiData() {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0xca8, 8, "r", nullptr)) return 0;
    uintptr_t ci = *(uintptr_t *)(lp + 0xca8);
    if (!ci || !in_maps(ci, 8, "r", nullptr)) return 0;
    bool ciOk = false;
    for (auto v : kClientInstanceVts) if (*(uintptr_t *)ci == gBase + v) ciOk = true;
    if (!ciOk || !in_maps(ci + 0x658, 8, "r", nullptr)) return 0;
    uintptr_t gui = *(uintptr_t *)(ci + 0x658);
    if (!gui || !in_maps(gui, 8, "r", nullptr)) return 0;
    if (*(uintptr_t *)gui != gBase + 0x1387aed0) return 0;
    return gui;
}

/* Display-fn `this` is an embedded subobject inside GuiData: the fn uses
 * a vector at this+0x258 (element 0x90) and a queue/mutex at this+0x168.
 * GuiData's history vector sits at +0x498, giving offset 0x240 (tunable
 * live via disp_test while verifying). */
static std::atomic<uint64_t> gLastA2{0};
static std::atomic<uint64_t> gLastA3Off{0};
static std::mutex gChatSendMutex;
static bool gChatSendTickPending = false;
static std::string gChatSendTickText;

static std::mutex gReplyMutex;
static std::vector<std::pair<std::string, uint64_t>> gReplyLines;

static void pushReplyLine(const std::string &line) {
    std::string clean;
    for (size_t i = 0; i < line.size();) {
        unsigned char c = (unsigned char)line[i];
        if (c == 0xC2 && i + 2 < line.size() && (unsigned char)line[i + 1] == 0xA7) {
            i += 3; // strip section-sign + colour code (glyph font is ASCII)
            continue;
        }
        clean += (char)c;
        i++;
    }
    // Word-wrap at 38 chars so reply text never clips mid-word.
    std::vector<std::string> wrapped;
    {
        std::string rest = clean;
        while (rest.size() > 20) {
            size_t cut = rest.rfind(' ', 20);
            if (cut == std::string::npos || cut < 8) cut = 20;
            wrapped.push_back(rest.substr(0, cut));
            rest = rest.substr(cut);
            while (!rest.empty() && rest[0] == ' ') rest.erase(rest.begin());
        }
        if (!rest.empty()) wrapped.push_back(rest);
        if (wrapped.empty()) wrapped.push_back(clean);
    }
    std::lock_guard<std::mutex> lk(gReplyMutex);
    for (auto &w : wrapped) gReplyLines.push_back({w, mono_ms()});
    if (gReplyLines.size() > 6)
        gReplyLines.erase(gReplyLines.begin(),
                          gReplyLines.begin() + (long)(gReplyLines.size() - 6));
}

/* [Baritone] replies render as an in-game HUD log (top-left, auto-fading)
 * via the eglSwapBuffers 2D pass. The engine GuiData display entry's
 * owner object (ChatLoggingEventListener) could not be resolved reliably
 * in-harness (loopback/IME paths wedge), so the reliable overlay HUD is
 * the shipping path; lines also go to the mod log. */
static std::mutex gChatOutMutex;
static std::vector<std::pair<std::string, int>> gChatOutQueue;
// Vanilla chat output via GuiData::displayClientMessage (0x99b5ce0):
// appends to GuiData's real chat vector (+0x168, cap 100) with OreUI
// notify - vanilla font/scrollback, zero custom HUD. Drained on the
// game thread from OnTick; falls back to the HUD log if GuiData is
// unavailable.
static void chatDisplay(const std::string &text) {
    bt_exc_log("display", text);
    std::lock_guard<std::mutex> lk(gChatOutMutex);
    gChatOutQueue.push_back({text, -1});
}
static void drainChatOut() {
    std::vector<std::pair<std::string, int>> q;
    { std::lock_guard<std::mutex> lk(gChatOutMutex); q.swap(gChatOutQueue); }
    if (q.empty()) return;
    uintptr_t gui = resolveGuiData();
    bool ok = gui && in_maps(gui + 0xb80, 8, "r", nullptr) &&
              *(uintptr_t *)(gui + 0xb80) != 0;
    {
        char lb[256];
        snprintf(lb, sizeof(lb), "drain n=%zu gui=0x%llx ok=%d",
                 q.size(), (unsigned long long)gui, (int)ok);
        bt_exc_log("chatout", lb);
    }
    if (!ok) { for (auto &t : q) pushReplyLine(t.first); return; }
    using DispFn = void (*)(void *, const void *);
    using AppendFn = void (*)(void *, const void *);
    static DispFn dispFn = (DispFn)(gBase + 0x99b5ce0);
    static AppendFn appendFn = (AppendFn)(gBase + 0x99b5ff0);
    bool firstLog = true;
    for (auto &qt : q) {
        const std::string &t = qt.first;
        int entryType = qt.second >= 0 ? qt.second : 4;
        // Build libc++ __ndk1 string manually (assignFn ABI unverified):
        // SSO (len<23): byte0 = len<<1, data at +1. Long: qword0 =
        // (cap<<1)|1, ptr at +8, size at +16.
        alignas(8) unsigned char buf[24] = {0};
        size_t len = t.size();
        if (len < 23) {
            buf[0] = (unsigned char)(len << 1);
            memcpy(buf + 1, t.data(), len);
        } else {
            char *p = (char *)malloc(len + 1);
            memcpy(p, t.data(), len);
            p[len] = 0;
            size_t cap = len + 1;
            *(size_t *)buf = (cap << 1) | 1;
            *(size_t *)(buf + 8) = len;
            *(size_t *)(buf + 16) = (size_t)p;
            // leak acceptable: pusher copies the string; session-bounded.
        }
        if (firstLog) {
            firstLog = false;
            std::string rb;
            bool okrb = readLibcxxString(buf, rb);
            char lb[160];
            snprintf(lb, sizeof(lb), "strbuild len=%zu readback_ok=%d rb=%.40s",
                     len, (int)okrb, rb.c_str());
            bt_exc_log("chatout", lb);
        }
        dispFn((void *)gui, buf);
        {   // OreUI display list entry {string, int type} -> +0x188
            alignas(8) unsigned char ent[32] = {0};
            memcpy(ent, buf, 24);
            *(int32_t *)(ent + 24) = entryType;
            appendFn((void *)gui, ent);
        }
    }
}

static std::atomic<bool> gFmtTrace{false};
static int64_t (*gOrigFmt)(void *, void *, void *, void *, void *, void *, void *, void *) = nullptr;
static int64_t OnFmtTrace(void *a0, void *a1, void *a2, void *a3, void *a4,
                          void *a5, void *a6, void *a7) {
    if (gFmtTrace.load()) {
        uintptr_t vt = (a0 && in_maps((uintptr_t)a0, 8, "r", nullptr))
                           ? *(uintptr_t *)a0
                           : 0;
        char lb[256];
        snprintf(lb, sizeof(lb), "this=0x%llx vt=0x%llx a1=0x%llx",
                 (unsigned long long)(uintptr_t)a0,
                 (unsigned long long)vt,
                 (unsigned long long)(uintptr_t)a1);
        bt_exc_log("fmt", lb);
    }
    return gOrigFmt ? gOrigFmt(a0, a1, a2, a3, a4, a5, a6, a7) : 0;
}

static int64_t (*gOrigDisp)(void *, void *, void *, void *, void *, void *, void *, void *) = nullptr;
static int64_t OnDispTrace(void *a0, void *a1, void *a2, void *a3, void *a4,
                           void *a5, void *a6, void *a7) {
    if (gFmtTrace.load()) {
        uintptr_t vt = (a0 && in_maps((uintptr_t)a0, 8, "r", nullptr))
                           ? *(uintptr_t *)a0
                           : 0;
        std::string s1;
        bool ok1 = a1 && readLibcxxString(a1, s1);
        char lb[320];
        snprintf(lb, sizeof(lb), "this=0x%llx vt=0x%llx a2=0x%llx str=%.80s",
                 (unsigned long long)(uintptr_t)a0,
                 (unsigned long long)vt,
                 (unsigned long long)(uintptr_t)a2,
                 ok1 ? s1.c_str() : "<notstr>");
        bt_exc_log("disp", lb);
    }
    return gOrigDisp ? gOrigDisp(a0, a1, a2, a3, a4, a5, a6, a7) : 0;
}

extern "C" __attribute__((visibility("hidden"))) void *gOrigChatSendPtr = nullptr;

/* Returns 1 if the message was a '#' Baritone command (handled locally,
 * *outRes receives the value to return to the original caller), else 0. */
extern "C" int bt_chat_submit_handler(void *self, void *textObj, int64_t *outRes,
                                        void *a2v, void *a3v) {
    if (!textObj || !gBtActive) return 0;
    std::string text;
    if (!readLibcxxString(textObj, text)) return 0;
    gLastA2.store((uint64_t)(uintptr_t)a2v);
    gLastA3Off.store((uint64_t)((uintptr_t)a3v - gBase));
    {
        char lb0[320];
        snprintf(lb0, sizeof(lb0), "raw text=%.60s a2=0x%llx a3off=0x%llx",
                 text.c_str(), (unsigned long long)(uintptr_t)a2v,
                 (unsigned long long)gLastA3Off.load());
        bt_exc_log("chatsend", lb0);
    }
    if (text.empty() || text[0] != '#') return 0;
    {
        uintptr_t svt = (self && in_maps((uintptr_t)self, 8, "r", nullptr))
                            ? *(uintptr_t *)self
                            : 0;
        char lb2[256];
        snprintf(lb2, sizeof(lb2), "text=%s self=0x%llx svt=0x%llx",
                 text.c_str(), (unsigned long long)(uintptr_t)self,
                 (unsigned long long)svt);
        bt_exc_log("chatsend", lb2);
    }
    std::string line = text.substr(1);
    {
        size_t p0 = line.find(' ');
        size_t nn = (p0 == std::string::npos) ? line.size() : p0;
        for (size_t i = 0; i < nn; i++)
            line[i] = (char)std::tolower((unsigned char)line[i]);
    }
    bt().setPlayer(make_player_state());
    baritone::bt::CommandResult cr = bt().runCommand(line, mono_ms());
    bt_exc_log("chatsend", "ran outlen=" + std::to_string(cr.output.size()));
    std::string body = cr.output.empty() ? std::string("(no output)") : cr.output;
    size_t st = 0;
    int shown = 0;
    while (st <= body.size() && shown < 12) {
        size_t nl = body.find('\n', st);
        std::string one = body.substr(
            st, nl == std::string::npos ? std::string::npos : nl - st);
        if (!one.empty() && one.back() == '\r') one.pop_back();
        chatDisplay(std::string("\xC2\xA7" "d[Baritone]\xC2\xA7" "r ") + one);
        shown++;
        if (nl == std::string::npos) break;
        st = nl + 1;
    }
    bt_exc_log("chatsend", "handled");
    gChatClosePending.store(true);
    *outRes = 1;
    return 1;
}

/* Naked stub: preserves every argument register (x0-x7, d0-d7) around the
 * handler and tail-branches to the original for non-'#' messages, so the
 * passthrough path is bit-identical to vanilla (a C++ frame in between
 * wedged the game inside the original send function). */
extern "C" __attribute__((naked, visibility("hidden"))) void bt_on_chat_send() {
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n"
        "mov x29, sp\n"
        "sub sp, sp, #0xa0\n"
        "stp x0, x1, [sp, #0]\n"
        "stp x2, x3, [sp, #16]\n"
        "stp x4, x5, [sp, #32]\n"
        "stp x6, x7, [sp, #48]\n"
        "stp d0, d1, [sp, #64]\n"
        "stp d2, d3, [sp, #80]\n"
        "stp d4, d5, [sp, #96]\n"
        "stp d6, d7, [sp, #112]\n"
        "add x2, sp, #128\n"
        "ldp x16, x17, [sp, #16]\n"
        "mov x3, x16\n"
        "mov x4, x17\n"
        "bl bt_chat_submit_handler\n"
        "tbz w0, #0, 1f\n"
        "ldp x0, x1, [sp, #128]\n"
        "b 2f\n"
        "1:\n"
        "ldp x0, x1, [sp, #0]\n"
        "ldp x2, x3, [sp, #16]\n"
        "ldp x4, x5, [sp, #32]\n"
        "ldp x6, x7, [sp, #48]\n"
        "ldp d0, d1, [sp, #64]\n"
        "ldp d2, d3, [sp, #80]\n"
        "ldp d4, d5, [sp, #96]\n"
        "ldp d6, d7, [sp, #112]\n"
        "add sp, sp, #0xa0\n"
        "ldp x29, x30, [sp], #16\n"
        "adrp x16, gOrigChatSendPtr\n"
        "ldr x16, [x16, :lo12:gOrigChatSendPtr]\n"
        "br x16\n"
        "2:\n"
        "add sp, sp, #0xa0\n"
        "ldp x29, x30, [sp], #16\n"
        "ret\n"
        ::: "memory");
}

static const std::vector<std::string> &chatBlockCandidates() {
    static const std::vector<std::string> v = [] {
        std::vector<std::string> out = {
            "grass_block","dirt","stone","cobblestone","sand","gravel","clay",
            "obsidian","bedrock","glowstone","netherrack","deepslate","glass",
            "snow_block","ice","pumpkin","melon","cactus","sugar_cane","hay_block",
            "terracotta","ancient_debris","oak_leaves","birch_leaves","spruce_leaves",
            "jungle_leaves","acacia_leaves","dark_oak_leaves","mangrove_leaves",
            "cherry_leaves","diamond_ore","emerald_ore","iron_block","gold_block",
            "diamond_block","emerald_block","redstone_ore","lapis_ore","copper_ore",
            "coal_ore","iron_ore","gold_ore",
        };
        static const char *woods[] = {"oak","birch","spruce","jungle","acacia","dark_oak","mangrove","cherry","pale_oak","bamboo","crimson","warped"};
        for (auto *w : woods) {
            out.push_back(std::string(w) + "_log");
            out.push_back(std::string(w) + "_planks");
            out.push_back(std::string(w) + "_leaves");
        }
        static const char *ores[] = {"coal","iron","gold","diamond","emerald","lapis","redstone","copper","quartz"};
        for (auto *o : ores) {
            out.push_back(std::string(o) + "_ore");
            out.push_back(std::string("deepslate_") + o + "_ore");
        }
        return out;
    }();
    return v;
}

static std::vector<std::string> buildChatSuggestions(const std::string &text) {
    std::vector<std::string> out;
    if (text.empty() || text[0] != '#') return out;
    std::string rest = text.substr(1);
    auto startsWith = [](const std::string &s, const std::string &p) {
        return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
    };
    auto pushCap = [&](const std::string &line) {
        if (out.size() >= 8) return;
        for (auto &e : out) if (e == line) return;
        out.push_back(line);
    };
    static const char *kCmds[][2] = {
        {"help", "<command>"}, {"set", "<setting> [value]"}, {"goto", "<x y z|x z|block>"},
        {"goal", "<x y z|clear>"}, {"path", ""}, {"mine", "<block...> [qty]"},
        {"find", "<block>"}, {"farm", "[radius]"}, {"follow", "entities|player"},
        {"tunnel", ""}, {"wp", "<save|list|goto|delete> [name]"},
        {"sel", "<pos1|pos2|cleararea|...> [args]"}, {"proc", ""}, {"eta", ""},
        {"version", ""}, {"repack", ""}, {"rescan", ""}, {"build", "<schematic>"},
        {"litematica", ""}, {"come", ""}, {"thisway", "<dist>"}, {"forward", "<dist>"},
        {"axis", ""}, {"highway", ""}, {"surface", ""}, {"top", ""}, {"invert", ""},
        {"forcecancel", ""}, {"gc", ""}, {"render", ""}, {"pickup", ""},
        {"explore", "[x z]"}, {"explorefilter", "<file>"}, {"blacklist", ""},
        {"click", ""}, {"elytra", "[reset|repack|supported]"},
        {"pause", ""}, {"resume", ""}, {"paused", ""}, {"cancel", ""}, {"stop", ""},
        {"modified", ""}, {"reset", "[setting]"}, {"saveall", ""}, {"reloadall", ""},
    };
    std::string restLow = rest;
    for (auto &ch : restLow) ch = (char)std::tolower((unsigned char)ch);
    size_t sp = rest.find(' ');
    if (sp == std::string::npos) {
        for (auto &c : kCmds)
            if (restLow.empty() || startsWith(c[0], restLow))
                pushCap(std::string("#") + c[0] + (c[1][0] ? std::string(" ") + c[1] : std::string()));
        return out;
    }
    std::string cmd = rest.substr(0, sp);
    for (auto &ch : cmd) ch = (char)std::tolower((unsigned char)ch);
    std::string arg = rest.substr(sp + 1);
    while (!arg.empty() && arg[0] == ' ') arg.erase(arg.begin());
    if (cmd == "mine" || cmd == "find" || cmd == "goto") {
        std::string pref = arg;
        size_t ls = pref.find_last_of(' ');
        if (ls != std::string::npos) pref = pref.substr(ls + 1);
        std::string low = pref;
        for (auto &ch : low) ch = (char)std::tolower((unsigned char)ch);
        for (auto &ch : low) if (ch == '-') ch = '_';
        for (auto &cand : chatBlockCandidates()) {
            if (startsWith(cand, low)) {
                pushCap("#" + cmd + " " + cand);
            }
        }
        {
            std::vector<std::string> snapNames;
            {
                std::lock_guard<std::mutex> lk(gSnapMutex);
                snapNames = gSnap.names;
            }
            for (auto &full : snapNames) {
                std::string bare = full.rfind("minecraft:", 0) == 0 ? full.substr(10) : full;
                if (startsWith(bare, low)) pushCap("#" + cmd + " " + bare);
            }
        }
        return out;
    }
    if (cmd == "set" || cmd == "setting" || cmd == "settings") {
        std::string pref = arg;
        size_t ls = pref.find(' ');
        if (ls != std::string::npos) pref = pref.substr(0, ls);
        gSettings.ensureInit();
        for (auto &e : gSettings.entries)
            if (startsWith(e.name, pref)) pushCap("#set " + e.name);
        return out;
    }
    if (cmd == "wp" || cmd == "waypoints" || cmd == "waypoint") {
        size_t sp2 = arg.find(' ');
        if (sp2 == std::string::npos) {
            for (auto *sub : {"save", "list", "goto", "delete", "info", "clear"})
                if (startsWith(sub, arg)) pushCap(std::string("#wp ") + sub);
        } else {
            std::string sub = arg.substr(0, sp2);
            std::string namePref = arg.substr(sp2 + 1);
            while (!namePref.empty() && namePref[0] == ' ') namePref.erase(namePref.begin());
            for (auto *w : bt().waypoints().all())
                if (w && startsWith(w->name, namePref))
                    pushCap("#wp " + sub + " " + w->name);
        }
        return out;
    }
    if (cmd == "sel" || cmd == "selection") {
        for (auto *sub : {"pos1", "pos2", "1", "2", "cleararea", "ca", "clear", "c",
                          "set", "fill", "walls", "shell", "sphere", "hsphere",
                          "replace", "undo", "expand", "contract", "shift"})
            if (startsWith(sub, arg)) pushCap(std::string("#sel ") + sub);
        return out;
    }
    if (cmd == "follow") {
        for (auto *sub : {"entities", "entity", "players", "player"})
            if (startsWith(sub, arg)) pushCap(std::string("#follow ") + sub);
        return out;
    }
    for (auto &c : kCmds)
        if (startsWith(c[0], cmd))
            pushCap(std::string("#") + c[0] + (c[1][0] ? std::string(" ") + c[1] : std::string()));
    return out;
}

struct ChatGlyph { char c; const char *rows[7]; };
static const ChatGlyph kChatGlyphs[] = {
    {' ', {".....",".....",".....",".....",".....",".....","....."}},
    {'!', {"..#..","..#..","..#..","..#..","..#..",".....","..#.."}},
    {'"', {".#.#.",".#.#.",".#.#.",".....",".....",".....","....."}},
    {'#', {".#.#.",".#.#.","#####",".#.#.",".#.#.","#####",".#.#."}},
    {'$', {"..#..",".####","#.#..",".###.","..#.#","####.","..#.."}},
    {'%', {"##..#","##.#.","....#","...#.","..#..",".#.##",".#..#"}},
    {'&', {".##..","#..#.","#.#..",".#...","#.#.#","#..#.",".##.#"}},
    {'\'', {"..#..","..#..",".#...",".....",".....",".....","....."}},
    {'(', {"...#.","..#..",".#...",".#...",".#...","..#..","...#."}},
    {')', {".#...","..#..","...#.","...#.","...#.","..#..",".#..."}},
    {'*', {"..#..","#.#.#",".###.","#####",".###.","#.#.#","..#.."}},
    {'+', {".....","..#..","..#..","#####","..#..","..#..","....."}},
    {',', {".....",".....",".....",".....","..#..","..#..",".#..."}},
    {'-', {".....",".....",".....","#####",".....",".....","....."}},
    {'.', {".....",".....",".....",".....",".....",".....","..#.."}},
    {'/', {"....#","....#","...#.","..#..",".#...","#....","#...."}},
    {'0', {".###.","#...#","#..##","#.#.#","##..#","#...#",".###."}},
    {'1', {"..#..",".##..","..#..","..#..","..#..","..#..",".###."}},
    {'2', {".###.","#...#","....#","...#.","..#..",".#...","#####"}},
    {'3', {".###.","#...#","....#","..##.","....#","#...#",".###."}},
    {'4', {"...#.","..##.",".#.#.","#####","...#.","...#.","...#."}},
    {'5', {"#####","#....","####.","....#","....#","#...#",".###."}},
    {'6', {".###.","#....","#....","####.","#...#","#...#",".###."}},
    {'7', {"#####","....#","...#.","..#..","..#..","..#..","..#.."}},
    {'8', {".###.","#...#","#...#",".###.","#...#","#...#",".###."}},
    {'9', {".###.","#...#","#...#",".####","....#","....#",".###."}},
    {':', {".....","..#..","..#..",".....","..#..","..#..","....."}},
    {';', {".....","..#..","..#..",".....","..#..","..#..",".#..."}},
    {'<', {"...#.","..#..",".#...","#....",".#...","..#..","...#."}},
    {'=', {".....",".....","#####",".....","#####",".....","....."}},
    {'>', {".#...","..#..","...#.","....#","...#.","..#..",".#..."}},
    {'?', {".###.","#...#","....#","...#.","..#..",".....","..#.."}},
    {'@', {".###.","#...#","#.###","#.#.#","#.##.","#....",".###."}},
    {'A', {".###.","#...#","#...#","#####","#...#","#...#","#...#"}},
    {'B', {"####.","#...#","#...#","####.","#...#","#...#","####."}},
    {'C', {".###.","#...#","#....","#....","#....","#...#",".###."}},
    {'D', {"####.","#...#","#...#","#...#","#...#","#...#","####."}},
    {'E', {"#####","#....","#....","####.","#....","#....","#####"}},
    {'F', {"#####","#....","#....","####.","#....","#....","#...."}},
    {'G', {".###.","#...#","#....","#.###","#...#","#...#",".###."}},
    {'H', {"#...#","#...#","#####","#...#","#...#","#...#","#...#"}},
    {'I', {".###.","..#..","..#..","..#..","..#..","..#..",".###."}},
    {'J', {"..###","....#","....#","....#","....#","#...#",".###."}},
    {'K', {"#...#","#..#.","#.#..","##...","#.#..","#..#.","#...#"}},
    {'L', {"#....","#....","#....","#....","#....","#....","#####"}},
    {'M', {"#...#","##.##","#.#.#","#.#.#","#...#","#...#","#...#"}},
    {'N', {"#...#","##..#","#.#.#","#.###","#...#","#...#","#...#"}},
    {'O', {".###.","#...#","#...#","#...#","#...#","#...#",".###."}},
    {'P', {"####.","#...#","#...#","####.","#....","#....","#...."}},
    {'Q', {".###.","#...#","#...#","#...#","#.#.#","#..#.",".##.#"}},
    {'R', {"####.","#...#","#...#","####.","#.#..","#..#.","#...#"}},
    {'S', {".####","#....","#....",".###.","....#","....#","####."}},
    {'T', {"#####","..#..","..#..","..#..","..#..","..#..","..#.."}},
    {'U', {"#...#","#...#","#...#","#...#","#...#","#...#",".###."}},
    {'V', {"#...#","#...#","#...#","#...#","#...#",".#.#.","..#.."}},
    {'W', {"#...#","#...#","#...#","#.#.#","#.#.#","#.#.#",".#.#."}},
    {'X', {"#...#",".#.#.","..#..","..#..","..#..",".#.#.","#...#"}},
    {'Y', {"#...#",".#.#.","..#..","..#..","..#..","..#..","..#.."}},
    {'Z', {"#####","....#","...#.","..#..",".#...","#....","#####"}},
    {'[', {"..###",".#...",".#...",".#...",".#...",".#...","..###"}},
    {']', {"###..","...#.","...#.","...#.","...#.","...#.","###.."}},
    {'_', {".....",".....",".....",".....",".....",".....","#####"}},
    {'a', {".....",".....",".####","....#",".####","#...#",".####"}},
    {'b', {"#....","#....","####.","#...#","#...#","#...#","####."}},
    {'c', {".....",".....",".###.","#....","#....","#...#",".###."}},
    {'d', {"....#","....#",".####","#...#","#...#","#...#",".####"}},
    {'e', {".....",".....",".###.","#...#","#####","#....",".###."}},
    {'f', {"..##.",".#...",".#...","####.",".#...",".#...",".#..."}},
    {'g', {".....",".####","#...#","#...#",".####","....#",".##.."}},
    {'h', {"#....","#....","####.","#...#","#...#","#...#","#...#"}},
    {'i', {"..#..",".....",".##..","..#..","..#..","..#..","..#.."}},
    {'j', {"...#.",".....","..##.","...#.","...#.","...#.",".##.."}},
    {'k', {"#....","#....","#..#.","#.#..","##...","#.#..","#..#."}},
    {'l', {"##...",".#...",".#...",".#...",".#...",".#...",".###."}},
    {'m', {".....",".....","##.#.","#.#.#","#.#.#","#...#","#...#"}},
    {'n', {".....",".....","####.","#...#","#...#","#...#","#...#"}},
    {'o', {".....",".....",".###.","#...#","#...#","#...#",".###."}},
    {'p', {".....",".....","####.","#...#","#...#","####.","#...."}},
    {'q', {".....",".....",".####","#...#","#...#",".####","....#"}},
    {'r', {".....",".....","#.##.","##..#","#....","#....","#...."}},
    {'s', {".....",".....",".####","#....",".###.","....#","####."}},
    {'t', {".#...",".#...","#####",".#...",".#...",".#...",".#.#."}},
    {'u', {".....",".....","#...#","#...#","#...#","#...#",".####"}},
    {'v', {".....",".....","#...#","#...#","#...#",".#.#.","..#.."}},
    {'w', {".....",".....","#...#","#...#","#.#.#","#.#.#",".#.#."}},
    {'x', {".....",".....","#...#",".#.#.","..#..",".#.#.","#...#"}},
    {'y', {".....",".....","#...#","#...#",".####","....#",".##.."}},
    {'z', {".....",".....","#####","...#.","..#..",".#...","#####"}},
    {'{', {"...#.","..#..","..#..",".#...","..#..","..#..","...#."}},
    {'|', {"..#..","..#..","..#..","..#..","..#..","..#..","..#.."}},
    {'}', {".#...","..#..","..#..","...#.","..#..","..#..",".#..."}},
    {'~', {".....",".....",".##.#","#..##",".....",".....","....."}},
};

static const char *const *chatGlyphRows(char c) {
    for (auto &g : kChatGlyphs) if (g.c == c) return g.rows;
    static const char *kBox[7] = {"#####", "#...#", "#...#", "#...#", "#...#", "#...#", "#####"};
    return kBox;
}

static void buildChatPopupVerts(const std::vector<std::string> &lines,
                                std::vector<baritone::render::LineVertex> &bg,
                                std::vector<baritone::render::LineVertex> &fg,
                                float topY = -0.30f, float x1v = 0.32f,
                                float bgAlpha = 0.62f, float bottomY = 1e9f,
                                bool goldFirst = false, float surfAsp = 1.7778f) {
    using LV = baritone::render::LineVertex;
    const float x0 = -0.96f, x1 = x1v;
    const float lineH = 0.072f, pad = 0.014f;
    float top = (bottomY < 1e8f) ? bottomY + (float)lines.size() * lineH + pad : topY;
    float y1 = top - (float)lines.size() * lineH - pad;
    auto seg = [](std::vector<LV> &v, float ax, float ay, float bx, float by,
                  float r, float g, float b, float a) {
        v.push_back({ax, ay, 0.f, r, g, b, a});
        v.push_back({bx, by, 0.f, r, g, b, a});
    };
    for (float y = top; y > y1; y -= 0.011f)
        seg(bg, x0, y, x1, y, 0.f, 0.f, 0.f, bgAlpha);
    seg(bg, x0, top, x1, top, 0.22f, 0.22f, 0.22f, 0.85f);
    seg(bg, x0, y1, x1, y1, 0.22f, 0.22f, 0.22f, 0.85f);
    seg(bg, x0, top, x0, y1, 0.22f, 0.22f, 0.22f, 0.85f);
    seg(bg, x1, top, x1, y1, 0.22f, 0.22f, 0.22f, 0.85f);
    const float rowH = 0.048f / 7.f;  // glyph height 0.048, line 0.072 (1.5x, no overlap)
    const float colW = 0.008f / (surfAsp > 0.1f ? surfAsp : 1.7778f);  // aspect-corrected glyph advance
    for (size_t li = 0; li < lines.size(); li++) {
        bool gold = goldFirst && li == 0;
        float cr = gold ? 1.f : 0.92f, cg = gold ? 0.85f : 0.92f, cb = gold ? 0.30f : 0.92f;
        bool tagLine = lines[li].rfind("[Baritone]", 0) == 0;
        float cx = x0 + 0.016f;
        float lineTop = top - (float)li * lineH - pad * 0.5f;
        int ci = 0;
        for (char ch : lines[li]) {
            float pr = (tagLine && ci < 10) ? 0.78f : cr;
            float pg = (tagLine && ci < 10) ? 0.45f : cg;
            float pb = (tagLine && ci < 10) ? 1.00f : cb;
            ci++;
            const char *const *rows = chatGlyphRows(ch);
            for (int r = 0; r < 7; r++) {
                float yy = lineTop - (float)r * rowH - rowH * 0.5f;
                int runStart = -1;
                for (int c = 0; c <= 5; c++) {
                    bool on = c < 5 && rows[r][c] == '#';
                    if (on && runStart < 0) runStart = c;
                    if (!on && runStart >= 0) {
                        seg(fg, cx + (float)runStart * colW, yy, cx + (float)c * colW, yy,
                            pr, pg, pb, 1.f);
                        runStart = -1;
                    }
                }
            }
            cx += 6 * colW;
            if (cx > x1 - 0.04f) break;
        }
    }
}

/* SprintTriggerSystem::doIntentTick exit re-assert: the intent system
 * clears sprint (PlayerAction STOP bit) when its MI-input gates fail
 * (touch mode / writer order), which caps speed at walk despite our
 * per-tick flag writes. After intent runs, re-assert START-sprint and
 * clear STOP so doActionTick sets ActorDataFlag bit3 and the speed
 * system applies the sprint multiplier. */
static int64_t (*gOrigIntent)(void *, void *, void *, void *, void *, void *, void *, void *,
                              void *, void *, void *, void *, void *, void *, void *, void *) = nullptr;
static int64_t OnIntent(void *a0, void *a1, void *a2, void *a3, void *a4, void *a5,
                        void *a6, void *a7, void *a8, void *a9, void *a10, void *a11,
                        void *a12, void *a13, void *a14, void *a15) {
    int64_t r = gOrigIntent ? gOrigIntent(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) : 0;
    if (gNativeMove.load() && gNativeFwd.load() > 0.5f &&
        gSettings.getBool("allowSprint", true)) {
        uintptr_t pa = 0;
        if (ecs_elem(0x139f9e20, 328, pa) && in_maps(pa, 8, "rw", nullptr)) {
            *(uint64_t *)pa &= ~0x400ULL; // clear STOP-sprint bit10
            *(uint64_t *)pa |= 0x200ULL;  // set START-sprint bit9
        }
        uintptr_t pir = 0;
        if (ecs_elem(0x1384d120, 40, pir) && in_maps(pir + 9, 1, "rw", nullptr)) {
            *(unsigned char *)(pir + 9) = 1;
            if (in_maps(pir + 8, 1, "rw", nullptr)) *(unsigned char *)(pir + 8) = 1;
        }
        // VanillaClientGameplay+0x19 is the intent start-path latch the
        // speed computation reads alongside the sprinting flag.
        uintptr_t van = 0;
        if (ecs_elem(0x1376fbf0, 80, van) && in_maps(van + 0x19, 1, "rw", nullptr))
            *(unsigned char *)(van + 0x19) = 1;
        uintptr_t ms2 = 0;
        if (ecs_elem(0x13ac5480, 16, ms2) && in_maps(ms2, 16, "rw", nullptr)) {
            *(float *)(ms2 + 0) = 0.13f;
            *(float *)(ms2 + 8) = 0.13f;
        }
    }
    return r;
}

static void (*gOrigRenderLevel)(void *, void *, void *, void *) = nullptr;

/* Exit wrapper on LevelRendererCamera::renderLevel (slot 24, 0xb7b31f8):
 * the original queues the whole 3D world pass into the FrameBuilder; we
 * draw our overlay lines immediately after, before queued commands are
 * submitted/played back. Opaque terrain drawn afterwards overwrites the
 * lines (depthMask off), held-item/HUD later still paint over them - so
 * the path sits genuinely inside the terrain with real occlusion. */
static void OnRenderLevel(void *a0, void *a1, void *a2, void *a3) {
    if (gOrigRenderLevel) gOrigRenderLevel(a0, a1, a2, a3);
    if (!a0 || !in_maps((uintptr_t)a0, 8, "r", nullptr)) return;
    {
        // Shared slot24 impl across Player/Camera/Shadow vtables; accept
        // Player + Camera, skip the shadow-depth pass instance.
        uintptr_t vt0 = *(uintptr_t *)a0;
        if (vt0 != gBase + 0x13a56340 && vt0 != gBase + 0x13a55ce0) return;
    }
    if (!gOverlayInitTried) { gOverlayInitTried = true; gOverlay.init(); }
    if (!gLocalPlayer.load()) return;
    uintptr_t el = 0;
    float eye[3] = {0, 0, 0}, rot[2] = {0, 0};
    bool havePos = ecs_elem(kStateVectorVt, 36, el) && in_maps(el, 36, "r", nullptr);
    if (havePos) memcpy(eye, (void *)el, 12);
    uintptr_t rl = 0;
    bool haveRot = ecs_elem(kActorRotVt, 16, rl) && in_maps(rl, 16, "r", nullptr);
    if (haveRot) { float v[4]; memcpy(v, (void *)rl, 16); rot[0] = v[1]; rot[1] = v[0]; }
    if (!havePos || !haveRot) return;
    std::vector<baritone::render::Vec3> path;
    bool hasGoal, hasTarget, hasSel;
    baritone::render::BlockPos goal, target, s1, s2;
    {
        std::lock_guard<std::mutex> lk(gOverlayMutex);
        if (gOvPath.empty() && !gOvHasGoal && !gOvHasTarget && !gOvHasSel) return;
        path = gOvPath;
        hasGoal = gOvHasGoal; goal = gOvGoal;
        hasTarget = gOvHasTarget; target = gOvTarget;
        hasSel = gOvHasSel; s1 = gOvSel1; s2 = gOvSel2;
    }
    int vp[4] = {0, 0, 1920, 1080};
    {
        using GetIntFn = void (*)(unsigned, int *);
        static GetIntFn getInt = nullptr;
        if (!getInt) getInt = resolveGlGetIntegerv();
        if (getInt) getInt(0x0BA2, vp);
    }
    float aspect = (vp[2] > 0 && vp[3] > 0) ? (float)vp[2] / (float)vp[3] : 16.0f / 9.0f;
    float vpm[16];
    buildViewProj(eye[0], eye[1], eye[2], rot[0], rot[1], aspect, vpm);
    baritone::render::OverlaySettings os;
    os.renderPath = gSettings.getBool("renderPath", true);
    os.renderGoal = gSettings.getBool("renderGoal", true);
    os.renderSelectionBoxes = gSettings.getBool("renderSelectionBoxes", true);
    os.pathDepthTest = true;
    os.goalDepthTest = true;
    os.duplicateOnTop = true;
    os.lineWidth = 2.5f;
    os.boxInflate = -0.002f;
    os.pathColor.a = 0.9f;
    os.nextSegmentColor.a = 0.9f;
    os.goalColor.a = 0.9f;
            os.highlightColor.a = 0.9f;
    baritone::render::RenderContext rc;
    rc.viewportWidth = vp[2];
    rc.viewportHeight = vp[3];
    gOverlay.render(rc, baritone::render::Vec3(eye[0], eye[1], eye[2]), vpm, path,
                    hasGoal ? std::optional<baritone::render::BlockPos>(goal) : std::nullopt,
                    hasTarget ? std::optional<baritone::render::BlockPos>(target) : std::nullopt,
                    std::nullopt,
                    hasSel ? std::optional<baritone::render::BlockPos>(s1) : std::nullopt,
                    os);
    gOverlayDrawCalls.fetch_add(1);
    if (hasSel) {
        gOverlay.render(rc, baritone::render::Vec3(eye[0], eye[1], eye[2]), vpm,
                        {}, std::nullopt, std::nullopt, std::nullopt,
                        std::optional<baritone::render::BlockPos>(s2), os);
    }
}

static int64_t (*gOrigEndFrame)(void *, void *, void *, void *) = nullptr;
static std::atomic<bool> gEndFrameDraw{false};
// EXPERIMENT: exit-wrap BgfxFrameBuilder::endFrame (slot19) - draw after
// the frame's world commands are flushed but (hopefully) before HUD
// compositing, where the bound FB still holds terrain depth. Logs the
// bound FB/viewport every ~10 s while enabled; toggle via fc
// "overlay_world 1". Swap-time draw remains primary until proven.
static int64_t OnEndFrame(void *a0, void *a1, void *a2, void *a3) {
    int64_t r = gOrigEndFrame ? gOrigEndFrame(a0, a1, a2, a3) : 0;
    if (gEndFrameDraw.load() && gOverlayInitTried && gLocalPlayer.load()) {
        static std::atomic<uint64_t> efN{0};
        if ((efN.fetch_add(1) % 600) == 0) {
            int fb = -1, vp[4] = {0, 0, 0, 0};
            auto gi = resolveGlGetIntegerv();
            if (gi) { gi(0x8CA6, &fb); gi(0x0BA2, vp); }
            char lb[256];
            snprintf(lb, sizeof(lb), "fb=%d vp=%d,%d,%d,%d", fb, vp[0], vp[1], vp[2], vp[3]);
            bt_exc_log("endframe", lb);
        }
        uintptr_t el = 0;
        float eye[3] = {0, 0, 0}, rot[2] = {0, 0};
        bool havePos = ecs_elem(kStateVectorVt, 36, el) && in_maps(el, 36, "r", nullptr);
        if (havePos) memcpy(eye, (void *)el, 12);
        uintptr_t rl = 0;
        bool haveRot = ecs_elem(kActorRotVt, 16, rl) && in_maps(rl, 16, "r", nullptr);
        if (haveRot) { float v[4]; memcpy(v, (void *)rl, 16); rot[0] = v[1]; rot[1] = v[0]; }
        if (havePos && haveRot) {
            float aspect = 16.0f / 9.0f;
            { int vp2[4] = {0, 0, 1920, 1080}; auto gi = resolveGlGetIntegerv();
              if (gi) { gi(0x0BA2, vp2); if (vp2[2] > 0 && vp2[3] > 0) aspect = (float)vp2[2] / (float)vp2[3]; } }
            float vpm[16];
            buildViewProj(eye[0], eye[1], eye[2], rot[0], rot[1], aspect, vpm);
            std::vector<baritone::render::Vec3> path;
            bool hasGoal = false, hasBreak = false, hasSel = false;
            baritone::render::BlockPos goal, breakPos, s1, s2;
            std::vector<baritone::render::BlockPos> highlights;
            {
                std::lock_guard<std::mutex> lk(gOverlayMutex);
                path = gOvPath; hasGoal = gOvHasGoal; goal = gOvGoal;
                hasBreak = gOvHasBreak; breakPos = gOvBreak;
                hasSel = gOvHasSel; s1 = gOvSel1; s2 = gOvSel2;
                highlights = gOvHighlights;
            }
            baritone::render::OverlaySettings os;
            os.pathDepthTest = true; os.goalDepthTest = true;
            os.duplicateOnTop = false; os.lineWidth = 2.5f;
            os.boxInflate = -0.002f;
            os.pathColor.a = 0.9f; os.nextSegmentColor.a = 0.9f;
            os.goalColor.a = 0.9f; os.highlightColor.a = 0.9f;
            baritone::render::RenderContext rc;
            rc.viewportWidth = 1920; rc.viewportHeight = 1080;
            gOverlay.render(rc, baritone::render::Vec3(eye[0], eye[1], eye[2]), vpm, path,
                hasGoal ? std::optional<baritone::render::BlockPos>(goal) : std::nullopt,
                hasBreak ? std::optional<baritone::render::BlockPos>(breakPos) : std::nullopt,
                std::nullopt,
                hasSel ? std::optional<baritone::render::BlockPos>(s1) : std::nullopt,
                os, highlights);
        }
    }
    return r;
}

static int OnSwapBuffers(void *dpy, void *surface) {
    gEglSwapHits.fetch_add(1);
    if (!gOverlayInitTried) {
        gOverlayInitTried = true;
        gOverlay.init();
    }
    // Menu-safety: when nothing is active, do zero GL work so Bedrock's
    // pause/inventory UI renderer can never be disturbed by the overlay.
    bool chatOpenNow = false;
    {
        bool anyActive;
        {
            std::lock_guard<std::mutex> lk(gOverlayMutex);
            anyActive = !gOvPath.empty() || gOvHasGoal || gOvHasTarget || gOvHasSel ||
                        !gOvHighlights.empty() || gOvHasBreak;
        }
        {
            std::lock_guard<std::mutex> lk(gChatMutex);
            chatOpenNow = gChatOpenSnap;
            anyActive = anyActive || (gChatOpenSnap && !gChatSuggSnap.empty());
        }
        {
            std::lock_guard<std::mutex> lk(gReplyMutex);
            anyActive = anyActive || !gReplyLines.empty();
        }
        if (!anyActive && !gProbeEnabled.load()) {
            if (gOrigSwap)
                return ((int (*)(void *, void *))gOrigSwap)(dpy, surface);
            return 1;
        }
    }
    // Full-surface viewport: Bedrock leaves a GUI-scaled sub-viewport
    // bound at swap time, which squashed all NDC overlay drawing into
    // the bottom-left quadrant. Draw into the true surface size.
    int vpSaved[4] = {0, 0, 1920, 1080};
    int surfW = 1920, surfH = 1080;
    {
        using GetIntFn = void (*)(unsigned, int *);
        using ViewportFn = void (*)(int, int, int, int);
        using QueryFn = int (*)(void *, void *, unsigned, int *);
        static GetIntFn getInt = nullptr;
        static ViewportFn setVp = nullptr;
        static QueryFn querySurface = nullptr;
        if (!getInt) getInt = resolveGlGetIntegerv();
        if (!setVp) setVp = resolveGlViewport();
        if (!querySurface) querySurface = (QueryFn)dlsym(RTLD_DEFAULT, "eglQuerySurface");
        if (getInt) getInt(0x0BA2 /* GL_VIEWPORT */, vpSaved);
        if (querySurface) {
            int w = 0, h = 0;
            if (querySurface(dpy, surface, 0x3056 /* EGL_WIDTH */, &w) &&
                querySurface(dpy, surface, 0x3057 /* EGL_HEIGHT */, &h) && w > 0 && h > 0) {
                surfW = w; surfH = h;
            }
        }
        {   // Normalize to landscape and align with the engine
            // projection aspect (portrait-native EGL surfaces report
            // swapped W/H on phones; engine proj aspect is canonical).
            int vw = surfW, vh = surfH;
            int vox = 0, voy = 0;
            float projAsp = 0.f;
            uintptr_t lrp3 = resolveLRP();
            if (lrp3 && in_maps(lrp3, 8, "r", nullptr) &&
                *(uintptr_t *)lrp3 == gBase + 0x13a56340 &&
                in_maps(lrp3 + 0xf74, 64, "r", nullptr)) {
                float cand[16];
                memcpy(cand, (void *)(lrp3 + 0xf74), 64);
                if (cand[11] == -1.0f && cand[15] == 0.0f && fabsf(cand[0]) > 0.01f)
                    projAsp = cand[5] / cand[0];
            }
            static uint64_t diagN = 0;
            if ((++diagN % 600) == 0 && lrp3 && in_maps(lrp3, 8, "r", nullptr) &&
                *(uintptr_t *)lrp3 == gBase + 0x13a56340 &&
                in_maps(lrp3 + 0x41c, 12, "r", nullptr) &&
                in_maps(lrp3 + 0x7d8, 64, "r", nullptr)) {
                float camw[16]; memcpy(camw, (void *)(lrp3 + 0x7d8), 64);
                float c41[3]; memcpy(c41, (void *)(lrp3 + 0x41c), 12);
                float prm[16] = {0};
                if (in_maps(lrp3 + 0xf74, 64, "r", nullptr))
                    memcpy(prm, (void *)(lrp3 + 0xf74), 64);
                uintptr_t lpD = gLocalPlayer.load();
                float ep[3] = {0, 0, 0};
                if (lpD && in_maps(lpD + 0x56c, 12, "r", nullptr))
                    memcpy(ep, (void *)(lpD + 0x56c), 12);
                char lb[640];
                snprintf(lb, sizeof(lb),
                    "surf=%dx%d preVp=%d,%d,%d,%d asp=%.3f camwT=%.2f,%.2f,%.2f c41=%.2f,%.2f,%.2f eye=%.2f,%.2f,%.2f pm0=%.3f pm5=%.3f pm10=%.3f pm11=%.2f pm14=%.3f pm15=%.2f",
                    surfW, surfH, vpSaved[0], vpSaved[1], vpSaved[2], vpSaved[3], projAsp,
                    camw[12], camw[13], camw[14], c41[0], c41[1], c41[2], ep[0], ep[1], ep[2],
                    prm[0], prm[5], prm[10], prm[11], prm[14], prm[15]);
                bt_exc_log("ovdiag", lb);
            }
            // Bedrock renders the world FULL-SCREEN to the swapchain
            // (no pillarbox). If its own pre-hook viewport already
            // covers the surface, keep it verbatim. If it is an
            // origin-anchored sub-rect (GUI-scale rect left by the HUD
            // pass), the blit dst is the full surface - draw there.
            // Otherwise keep Bedrock's rect exactly (engine dst rect).
            if (vpSaved[2] > 0 && vpSaved[3] > 0) {
                bool coversFull = (vpSaved[0] <= 0 && vpSaved[1] <= 0 &&
                                   vpSaved[2] >= vw * 98 / 100 &&
                                   vpSaved[3] >= vh * 98 / 100);
                if (coversFull) {
                    vox = vpSaved[0]; voy = vpSaved[1];
                    vw = vpSaved[2]; vh = vpSaved[3];
                } else if (vpSaved[0] == 0 && vpSaved[1] == 0) {
                    vox = 0; voy = 0; vw = surfW; vh = surfH;
                } else {
                    vox = vpSaved[0]; voy = vpSaved[1];
                    vw = vpSaved[2]; vh = vpSaved[3];
                }
            }
            if (setVp) setVp(vox, voy, vw, vh);
        }
    }
    (void)surfW; (void)surfH;
    if (!chatOpenNow && gOverlayInitTried && gLocalPlayer.load()) {
        uintptr_t el = 0;
        float eye[3] = {0, 0, 0}, rot[2] = {0, 0};
        bool havePos = ecs_elem(kStateVectorVt, 36, el) && in_maps(el, 36, "r", nullptr);
        if (havePos) memcpy(eye, (void *)el, 12);
        uintptr_t rl = 0;
        bool haveRot = ecs_elem(kActorRotVt, 16, rl) && in_maps(rl, 16, "r", nullptr);
        if (haveRot) { float v[4]; memcpy(v, (void *)rl, 16); rot[0] = v[1]; rot[1] = v[0]; }
        if (havePos && haveRot) {
            int vp[4] = {0, 0, 1920, 1080};
            {
                using GetIntFn = void (*)(unsigned, int *);
                static GetIntFn getInt = nullptr;
                if (!getInt) getInt = resolveGlGetIntegerv();
                if (getInt) getInt(0x0BA2 /* GL_VIEWPORT */, vp);
            }
            float aspect = (vp[2] > 0 && vp[3] > 0) ? (float)vp[2] / (float)vp[3] : 16.0f / 9.0f;
            float vpm[16];
            buildViewProj(eye[0], eye[1], eye[2], rot[0], rot[1], aspect, vpm);
            if (gProbeEnabled.load()) {
                // Raycast the crosshair against the snapshot mirror (mutex-safe)
                // and box the first solid block - a verifiable alignment target.
                float yr = rot[0] * 0.0174532925f, pr = rot[1] * 0.0174532925f;
                float cp2 = cosf(pr);
                float dir[3] = {-sinf(yr) * cp2, -sinf(pr), cosf(yr) * cp2};
                bool found = false;
                int bx = 0, by = 0, bz = 0;
                {
                    std::lock_guard<std::mutex> lk(gSnapMutex);
                    for (float tstep = 0.25f; tstep < 8.0f; tstep += 0.25f) {
                        int cx = (int)floorf(eye[0] + dir[0] * tstep);
                        int cy = (int)floorf(eye[1] + dir[1] * tstep);
                        int cz = (int)floorf(eye[2] + dir[2] * tstep);
                        auto it = gCoordMap.find({cx, cy, cz});
                        if (it == gCoordMap.end()) continue;
                        uint8_t flags = it->second.flags;
                        if (flags & (baritone::BF_SOLID)) { bx = cx; by = cy; bz = cz; found = true; break; }
                    }
                }
                gProbeX.store(bx); gProbeY.store(by); gProbeZ.store(bz);
                gProbeFound.store(found);
            }
            std::vector<baritone::render::Vec3> path;
            bool hasGoal, hasTarget, hasSel;
            baritone::render::BlockPos goal, target, s1, s2;
            {
                std::lock_guard<std::mutex> lk(gOverlayMutex);
                path = gOvPath;
                hasGoal = gOvHasGoal; goal = gOvGoal;
                hasTarget = gOvHasTarget; target = gOvTarget;
                hasSel = gOvHasSel; s1 = gOvSel1; s2 = gOvSel2;
            }
            std::vector<baritone::render::BlockPos> highlights;
            bool hasBreak = false;
            baritone::render::BlockPos breakPos;
            {
                std::lock_guard<std::mutex> lk(gOverlayMutex);
                highlights = gOvHighlights;
                hasBreak = gOvHasBreak; breakPos = gOvBreak;
            }
            if (gProbeEnabled.load() && gProbeFound.load()) {
                hasGoal = true;
                goal = {gProbeX.load(), gProbeY.load(), gProbeZ.load()};
            }
            baritone::render::OverlaySettings os;
            os.renderPath = gSettings.getBool("renderPath", true);
            os.renderGoal = gSettings.getBool("renderGoal", true);
            os.renderSelectionBoxes = gSettings.getBool("renderSelectionBoxes", true);
            os.pathDepthTest = true;
            os.goalDepthTest = true;
            os.duplicateOnTop = true;
            os.lineWidth = 2.5f;
            os.boxInflate = -0.002f;
            os.pathColor.a = 0.9f;
            os.nextSegmentColor.a = 0.9f;
            os.goalColor.a = 0.9f;
            os.highlightColor.a = 0.9f;
            baritone::render::RenderContext rc;
            rc.viewportWidth = vp[2];
            rc.viewportHeight = vp[3];
            if (!path.empty()) {
                float px = path[0].x - eye[0], py = path[0].y - eye[1], pz = path[0].z - eye[2];
                float cx = vpm[0]*px + vpm[4]*py + vpm[8]*pz + vpm[12];
                float cy = vpm[1]*px + vpm[5]*py + vpm[9]*pz + vpm[13];
                float cz = vpm[2]*px + vpm[6]*py + vpm[10]*pz + vpm[14];
                float cw = vpm[3]*px + vpm[7]*py + vpm[11]*pz + vpm[15];
                if (fabsf(cw) > 1e-4f) {
                    gOverlayNdc0.store(cx / cw);
                    gOverlayNdc1.store(cy / cw);
                    gOverlayNdc2.store(cz / cw);
                }
            }
            gOverlay.render(rc, baritone::render::Vec3(eye[0], eye[1], eye[2]), vpm,
                            path,
                            hasGoal ? std::optional<baritone::render::BlockPos>(goal) : std::nullopt,
                            hasBreak ? std::optional<baritone::render::BlockPos>(breakPos) : std::nullopt,
                            std::nullopt,
                            hasSel ? std::optional<baritone::render::BlockPos>(s1) : std::nullopt,
                            os, highlights);
            gOverlayDrawCalls.fetch_add(1);
            {
                using GetErrFn = unsigned (*)();
                static GetErrFn getErr = nullptr;
                if (!getErr) getErr = (GetErrFn)dlsym(RTLD_DEFAULT, "glGetError");
                if (getErr) gOverlayGlError.store((int)getErr());
            }
            if (hasSel) {
                gOverlay.render(rc, baritone::render::Vec3(eye[0], eye[1], eye[2]), vpm,
                                {}, std::nullopt, std::nullopt, std::nullopt,
                                std::optional<baritone::render::BlockPos>(s2), os);
            }
        }
    }
    {
        std::vector<std::string> sugg;
        bool chatOpen = false;
        std::string snapText;
        {
            std::lock_guard<std::mutex> lk(gChatMutex);
            chatOpen = gChatOpenSnap;
            sugg = gChatSuggSnap;
            snapText = gChatTextSnap;
        }
        (void)snapText;
        if (!sugg.empty() && gOverlayInitTried) {
            static uint64_t dbgExec = 0;
            if ((++dbgExec % 120) == 0)
                bt_exc_log("popupdraw", "exec chatOpen=" + std::to_string((int)chatOpen) +
                                       " sugg=" + std::to_string(sugg.size()));
            std::vector<baritone::render::LineVertex> bgv, fgv;
            buildChatPopupVerts(sugg, bgv, fgv, -0.30f, -0.02f, 0.82f, -0.80f, true,
                                surfH > 0 ? (float)surfW / (float)surfH : 1.7778f);
            {
                static uint64_t dbgN3 = 0;
                if ((++dbgN3 % 5) == 0) {
                    char lb[200];
                    snprintf(lb, sizeof(lb), "draw sugg=%zu bg=%zu fg=%zu ready=%d",
                             sugg.size(), bgv.size(), fgv.size(), (int)gOverlay.ready());
                    bt_exc_log("popupdraw", lb);
                }
            }
            {
                static uint64_t dbgN = 0;
                if ((++dbgN % 10) == 0) {
                    char lb[320];
                    snprintf(lb, sizeof(lb),
                             "chatOpen=%d sugg=%zu bg=%zu fg=%zu ready=%d first=%s",
                             (int)chatOpen, sugg.size(), bgv.size(), fgv.size(),
                             (int)gOverlay.ready(),
                             sugg.empty() ? "-" : sugg[0].c_str());
                    bt_exc_log("popup", lb);
                }
            }
            {
                using ViewportFn = void (*)(int, int, int, int);
                static ViewportFn setVpP = nullptr;
                if (!setVpP) setVpP = resolveGlViewport();
                if (setVpP) setVpP(0, 0, surfW, surfH);
            }
            if (!bgv.empty()) gOverlay.renderCustomVerts(bgv, 9.0f);
            if (!fgv.empty()) gOverlay.renderCustomVerts(fgv, 4.0f);
        }
    }
    {
        std::vector<std::string> lines;
        uint64_t newest = 0;
        {
            std::lock_guard<std::mutex> lk(gReplyMutex);
            uint64_t nowR = mono_ms();
            for (auto &pr : gReplyLines)
                if (nowR - pr.second < 10000) { lines.push_back(pr.first); newest = pr.second; }
        }
        if (!lines.empty() && gOverlayInitTried) {
            uint64_t age = mono_ms() - newest;
            float fade = age < 7000 ? 1.0f : 1.0f - (float)(age - 7000) / 3000.0f;
            if (fade > 0.05f) {
                std::vector<baritone::render::LineVertex> bgv, fgv;
                buildChatPopupVerts(lines, bgv, fgv, -0.30f, -0.12f, 0.72f, -0.18f, false,
                                    surfH > 0 ? (float)surfW / (float)surfH : 1.7778f);
                for (auto &v : bgv) v.a *= fade;
                for (auto &v : fgv) v.a *= fade;
                {
                    using ViewportFn = void (*)(int, int, int, int);
                    static ViewportFn setVpR2 = nullptr;
                    if (!setVpR2) setVpR2 = resolveGlViewport();
                    if (setVpR2) setVpR2(0, 0, surfW, surfH);
                }
                if (!bgv.empty()) gOverlay.renderCustomVerts(bgv, 9.0f);
                if (!fgv.empty()) gOverlay.renderCustomVerts(fgv, 4.0f);
            }
        }
    }
    {
        using ViewportFn = void (*)(int, int, int, int);
        static ViewportFn setVpR = nullptr;
        if (!setVpR) setVpR = resolveGlViewport();
        if (setVpR) setVpR(vpSaved[0], vpSaved[1], vpSaved[2], vpSaved[3]);
    }
    if (gOrigSwap)
        return ((int (*)(void *, void *))gOrigSwap)(dpy, surface);
    return 1;
}

static void apply_path_tick() {
    static int gNoPathStreak = 0;
    static std::string gNoPathDesc;
    { static uint64_t lastFillMs = 0; uint64_t nf = mono_ms();
      if (nf - lastFillMs >= 10) { lastFillMs = nf; fill_step(); } }
    {   // Pre-warm unseen chunks ahead of motion (background, throttled
        // by fill_step's own budget): start a fill when the player nears
        // the covered-bounds edge and nothing else is running.
        if (gFillBValid && !gFill.active && !gCalcRunning.load() && !gPendingPath) {
            uintptr_t lpw2 = gLocalPlayer.load();
            float pw2[3] = {0, 0, 0};
            if (lpw2 && in_maps(lpw2 + 0x56c, 12, "r", nullptr))
                memcpy(pw2, (void *)(lpw2 + 0x56c), 12);
            int px = (int)floorf(pw2[0]), pz = (int)floorf(pw2[2]);
            int py = (int)floorf(pw2[1] - 1.62f);
            if (px < gFillBX0 + 12 || px > gFillBX1 - 12 ||
                pz < gFillBZ0 + 12 || pz > gFillBZ1 - 12) {
                fill_start(px - 32, px + 32, py - 16, py + 20, pz - 32, pz + 32);
                bt_exc_log("fill", "pre-warm ahead of player");
            }
        }
    }
    if (gFillDone && gPendingPath && !gCalcRunning.load()) {
        gPendingPath = false;
        start_calc();
        gExec.status = "calculating";
    }
    if (gCalcDone.load()) {
        baritone::PathResult r;
        {
            std::lock_guard<std::mutex> lk(gCalcMutex);
            r = std::move(gCalcResult);
        }
        gCalcDone.store(false);
        if (gBtActive && !r.steps.empty()) {
            gNoPathStreak = 0;
            // Mirror steps for the overlay path line. The overlay reads
            // gExec.steps; src2 execution itself runs via bt().setPath().
            // gExec.active stays false so the legacy executor never runs.
            gExec.steps = r.steps;
            gExec.idx = 0;
            bt().setPath(r);
            gExec.status = "src2_executing";
            if (gCalcThread.joinable()) gCalcThread.join();
            return;
        }
        if (!r.steps.empty()) {
            gExec.steps = std::move(r.steps);
            gExec.idx = 0;
            gExec.active = true;
            gExec.paused = false;
            gExec.stuckCount = 0;
            gExec.status = r.success ? "executing" : "executing_partial";
            uintptr_t lp = gLocalPlayer.load();
            float p[3] = {0,0,0};
            if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
            gExec.lastX = p[0]; gExec.lastZ = p[2];
            gExec.lastProgressMs = mono_ms();
        } else {
            gExec.status = "no_path";
            // Java CustomGoalProcess cancels on calc failure; without this
            // an unreachable goal loops fill->calc->no_path forever.
            if (gGoalSpec.desc == gNoPathDesc) gNoPathStreak++;
            else { gNoPathStreak = 1; gNoPathDesc = gGoalSpec.desc; }
            // Java: calc failure is delivered to the controlling
            // process via calcFailed (MineProcess blacklists the
            // closest target and repaths to the next). The host must
            // NOT cancel the whole bot here.
            if (gBtActive) {
                gCalcFailedOnce.store(true);
                if (gNoPathStreak == 1 || (gNoPathStreak % 10) == 0)
                    bt_exc_log("calc", "no_path streak=" +
                               std::to_string(gNoPathStreak) + ": " + gGoalSpec.desc);
            }
            // Native fallback: direct swim-steer toward the goal while in water.
            uintptr_t lp2 = gLocalPlayer.load();
            bool inWaterNow = false;
            int wfx = 0, wfy = 0, wfz = 0;
            if (lp2 && in_maps(lp2 + 0x56c, 12, "r", nullptr)) {
                float wp[3];
                memcpy(wp, (void *)(lp2 + 0x56c), 12);
                wfx = (int)floorf(wp[0]); wfy = (int)floorf(wp[1] - 1.62f); wfz = (int)floorf(wp[2]);
                uintptr_t bs3 = resolve_block_source();
                if (bs3) {
                    uintptr_t bb3 = 0;
                    inWaterNow = block_name_at(bs3, wfx, wfy, wfz, &bb3) == "minecraft:water" ||
                                 block_name_at(bs3, wfx, wfy + 1, wfz, &bb3) == "minecraft:water";
                }
            }
            if (inWaterNow && gHasGoal) {
                gExec.direct = true;
                gExec.directX = gGoalSpec.x;
                gExec.directY = gGoalSpec.y;
                gExec.directZ = gGoalSpec.z;
                gExec.directStartMs = mono_ms();
                gExec.status = "direct_swim";
            }
        }
        if (gCalcThread.joinable()) gCalcThread.join();
    }
    process_tick();
    if (gBtActive && bt().executing()) return;
    if (gExec.direct) {
        uintptr_t lp = gLocalPlayer.load();
        if (!lp || !in_maps(lp + 0x56c, 12, "r", nullptr)) return;
        float pos[3];
        memcpy(pos, (void *)(lp + 0x56c), 12);
        int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
        uint64_t nowD = mono_ms();
        float tx = gExec.directX + 0.5f - pos[0];
        float tz = gExec.directZ + 0.5f - pos[2];
        float ty = (float)gExec.directY - (pos[1] - 1.62f);
        float hd = sqrtf(tx * tx + tz * tz);
        if ((hd < 1.2f && fabsf(ty) < 1.5f) || nowD - gExec.directStartMs > 90000) {
            gExec.direct = false;
            gNativeMove.store(false);
            gNativeJump.store(false);
            gExec.status = (hd < 1.2f) ? "direct_done" : "direct_timeout";
            return;
        }
        // steer in world space relative to the applied yaw
        float cyaw = 0, cpit = 0;
        {
            uintptr_t el = 0;
            if (ecs_elem(kActorRotVt, 16, el) && in_maps(el, 16, "r", nullptr)) {
                float vv[4]; memcpy(vv, (void *)el, 16);
                cyaw = vv[3]; cpit = vv[2];
            } else read_rot(cpit, cyaw);
        }
        float yr = cyaw * 0.0174532925f;
        float fxv = -sinf(yr), fzv = cosf(yr);
        float rxv = -cosf(yr), rzv = -sinf(yr);
        float ux = hd > 0.01f ? tx / hd : 0.0f, uz = hd > 0.01f ? tz / hd : 0.0f;
        float fwd = ux * fxv + uz * fzv;
        float str = ux * rxv + uz * rzv;
        gNativeOffF.store(24); gNativeOffS.store(20);
        gNativeFwd.store(fwd);
        gNativeStrafe.store(str);
        gNativeMove.store(true);
        if (ty > 0.3f) {
            gNativeJumpUntilMs.store(nowD + 100000ULL);
            gNativeJump.store(true);
        }
        // clear the cell in front (1-2 deep, 3 high) if solid
        uintptr_t bs4 = resolve_block_source();
        if (bs4 && nowD - gExec.directLastBreakMs > 300) {
            int sdx = (tx > 0.3f) ? 1 : ((tx < -0.3f) ? -1 : 0);
            int sdz = (tz > 0.3f) ? 1 : ((tz < -0.3f) ? -1 : 0);
            if (sdx == 0 && sdz == 0) sdx = 1;
            int baseY = (int)floorf((pos[1] - 1.62f) + 0.35f);
            for (int depth = 1; depth <= 2; depth++)
                for (int h = 0; h <= 2; h++) {
                    int cx2 = fx + sdx * depth, cz2 = fz + sdz * depth, cy2 = baseY + h;
                    uintptr_t bb = 0;
                    std::string nm = block_name_at(bs4, cx2, cy2, cz2, &bb);
                    if (!nameNeedsBreak(nm)) continue;
                    select_best_tool_for(nm);
                    break_block_at(cx2, cy2, cz2, face_toward_player(cx2, cy2, cz2));
                    gExec.directLastBreakMs = nowD;
                    gExec.breakAttempts++;
                    h = 99; depth = 99; // one cell per tick budget
                }
        }
        return;
    }
    if (!gExec.active || gExec.paused) return;
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x56c, 12, "r", nullptr)) return;
    float pos[3];
    memcpy(pos, (void *)(lp + 0x56c), 12);
    int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
    if (gExec.idx >= gExec.steps.size()) {
        auto &lastPos = gExec.steps.back().pos;
        float d3 = sqrtf((pos[0]-(lastPos.x+0.5f))*(pos[0]-(lastPos.x+0.5f)) +
                         ((pos[1]-1.62f)-(lastPos.y+0.5f))*((pos[1]-1.62f)-(lastPos.y+0.5f)) +
                         (pos[2]-(lastPos.z+0.5f))*(pos[2]-(lastPos.z+0.5f)));
        bool exact = (fx == lastPos.x && fy == lastPos.y && fz == lastPos.z);
        if (!exact && d3 >= 0.5f && gHasGoal && gExec.repaths < 3) {
            native_move_off();
            gExec.active = false;
            gExec.repaths++;
            gExec.status = "repath_arrival";
            start_pathfinding(gGoalSpec);
            return;
        }
        native_move_off();
        gNativeLook.store(false);
        gExec.active = false;
        gExec.status = exact ? "done" : "done_near";
        return;
    }
    baritone::BlockPos tgt = gExec.steps[gExec.idx].pos;
    {
        char tb[128];
        snprintf(tb, sizeof(tb), "%d,%d,%d %s", tgt.x, tgt.y, tgt.z,
                 baritone::MoveNames::str(gExec.steps[gExec.idx].type));
        gExec.dbgTarget = tb;
    }
    float dxc = (tgt.x + 0.5f) - pos[0], dzc = (tgt.z + 0.5f) - pos[2];
    float horiz = sqrtf(dxc * dxc + dzc * dzc);
    if (fx == tgt.x && fy == tgt.y && fz == tgt.z) {
        gExec.idx++;
        gExec.lastProgressMs = mono_ms();
        gExec.lastX = pos[0]; gExec.lastZ = pos[2];
        gExec.stuckCount = 0;
        return;
    }
    {
        float ddx = (tgt.x + 0.5f) - pos[0], ddz = (tgt.z + 0.5f) - pos[2];
        int dyTol = 1;
        {
            uintptr_t bs0 = resolve_block_source();
            if (bs0) {
                uintptr_t bb = 0;
                if (block_name_at(bs0, tgt.x, tgt.y, tgt.z, &bb) == "minecraft:water" ||
                    block_name_at(bs0, fx, fy, fz, &bb) == "minecraft:water")
                    dyTol = 3;
            }
        }
        bool lastStep = (gExec.idx + 1 >= gExec.steps.size());
        float arrR = lastStep ? 0.45f : 0.75f;
        if (sqrtf(ddx*ddx + ddz*ddz) < arrR && std::abs(fy - tgt.y) <= dyTol) {
            gExec.idx++;
            gExec.lastProgressMs = mono_ms();
            gExec.lastX = pos[0]; gExec.lastZ = pos[2];
            gExec.stuckCount = 0;
            return;
        }
    }
    float eyeY = pos[1]; // StateVector pos.y is eye height
    float yawTo = atan2f(-dxc, dzc) * 57.2957795f;
    uint64_t now = mono_ms();
    // progress tracking
    float pdx = pos[0] - gExec.lastX, pdz = pos[2] - gExec.lastZ;
    if (sqrtf(pdx * pdx + pdz * pdz) > 0.3f) {
        gExec.lastProgressMs = now;
        gExec.lastX = pos[0]; gExec.lastZ = pos[2];
        gExec.stuckCount = 0;
    }
    // break-before-walk: clear cells the movement needs (Baritone semantics)
    uintptr_t bs = resolve_block_source();
    bool breaking = false;
    int breakX = tgt.x, breakY = tgt.y, breakZ = tgt.z;
    if (bs) {
        baritone::MoveType stType = gExec.steps[gExec.idx].type;
        struct CellCand { int x, y, z; };
        CellCand cands[4];
        int nc = 0;
        if (stType == baritone::MoveType::Ascend) {
            cands[nc++] = {fx, fy + 2, fz};
            cands[nc++] = {tgt.x, tgt.y, tgt.z};
            cands[nc++] = {tgt.x, tgt.y + 1, tgt.z};
        } else if (stType == baritone::MoveType::Descend || stType == baritone::MoveType::Fall) {
            cands[nc++] = {tgt.x, tgt.y, tgt.z};
            cands[nc++] = {tgt.x, tgt.y + 1, tgt.z};
            cands[nc++] = {tgt.x, tgt.y + 2, tgt.z};
        } else if (stType == baritone::MoveType::Downward) {
            cands[nc++] = {tgt.x, tgt.y, tgt.z};
        } else if (stType == baritone::MoveType::Pillar) {
            // swimming/pillaring up: clear the ceiling directly overhead
            int bY = (int)floorf((pos[1] - 1.62f) + 0.35f);
            cands[nc++] = {fx, bY + 2, fz};
            cands[nc++] = {fx, bY + 3, fz};
            cands[nc++] = {tgt.x, tgt.y, tgt.z};
        } else {
            cands[nc++] = {tgt.x, tgt.y, tgt.z};
            cands[nc++] = {tgt.x, tgt.y + 1, tgt.z};
        }
        for (int i = 0; i < nc; i++) {
            uintptr_t blk = 0;
            std::string nm = block_name_at(bs, cands[i].x, cands[i].y, cands[i].z, &blk);
            if (nameNeedsBreak(nm)) {
                breaking = true;
                breakX = cands[i].x; breakY = cands[i].y; breakZ = cands[i].z;
                break;
            }
        }
    }
    gExec.dbgBreaking = breaking;
    { uintptr_t bb = 0; gExec.dbgBreakName = bs ? block_name_at(bs, breakX, breakY, breakZ, &bb) : std::string("?"); }
    float bcx = breakX + 0.5f, bcy = breakY + 0.5f, bcz = breakZ + 0.5f;
    float bdx = bcx - pos[0], bdy = bcy - eyeY, bdz = bcz - pos[2];
    float distBC = sqrtf(bdx * bdx + bdy * bdy + bdz * bdz);
    float pitchTo = atan2f(-bdy, sqrtf(bdx * bdx + bdz * bdz)) * 57.2957795f;
    if (breaking && distBC < 5.0f) {
        native_move_off();
        gNativeYaw.store(yawTo);
        gNativePitch.store(pitchTo);
        gNativeLook.store(true);
        if (now - gExec.lastBreakMs > 350) {
            // (progress timer also refreshed below; ineffective breaks
            // are caught by repath when the same step stalls pos progress)
            int face = 1;
            if (breakY > fy) face = 0;
            else if (breakY < fy) face = 1;
            else if (fabsf(bdx) > fabsf(bdz)) face = (bdx > 0 ? 4 : 5);
            else face = (bdz > 0 ? 2 : 3);
            break_block_at(breakX, breakY, breakZ, face);
            gExec.breakAttempts++;
            {
                uintptr_t cb = 0;
                if (resolve_block_source() && block_name_at(resolve_block_source(), breakX, breakY, breakZ, &cb) == "minecraft:air")
                    gExec.breakSucceeded++;
            }
            gExec.lastBreakMs = now;
            gExec.lastProgressMs = now;
        }
        return;
    }
    // final approach: inside goal cell horizontally -> stop dead
    if (gExec.idx + 1 >= gExec.steps.size() && horiz < 0.35f && fy == tgt.y) {
        native_move_off();
        zero_hvel();
        return;
    }
    // walk: only look-swipe when badly misaligned (a swipe gesture cancels
    // the joystick pointer, so never swipe while walking)
    {
        float cyaw = 0, cpit = 0, pyaw = 0;
        bool haveRot = false;
        {
            uintptr_t el = 0;
            if (ecs_elem(kActorRotVt, 16, el) && in_maps(el, 16, "r", nullptr)) {
                float vv[4];
                memcpy(vv, (void *)el, 16);
                cpit = vv[0]; cyaw = vv[1]; pyaw = vv[3];
                haveRot = true;
            }
        }
        if (!haveRot) read_rot(cpit, cyaw);
        if (haveRot) {
            // cur may show holder value at drain time; prev_yaw holds the
            // value our writer-hook applied last tick (movement reads it).
            float yerr = std::min(fabsf(angle_diff(yawTo, cyaw)),
                                  fabsf(angle_diff(yawTo, pyaw)));
            if (yerr > 40.0f) {
                if (gExec.turnSinceMs == 0) gExec.turnSinceMs = now;
                if (now - gExec.turnSinceMs <= 1500) {
                    native_move_off();
                    gNativeYaw.store(yawTo);
                    gNativePitch.store(0.0f);
                    gNativeLook.store(true);
                    gExec.lastProgressMs = now;
                    return;
                }
                // turning timed out: walk anyway (physics reads applied yaw)
            } else {
                gExec.turnSinceMs = 0;
            }
        }
    }
    {
        float cyaw2 = 0, cpit2 = 0;
        float hl = sqrtf(dxc * dxc + dzc * dzc);
        bool haveRot = false;
        {
            uintptr_t el2 = 0;
            if (ecs_elem(kActorRotVt, 16, el2) && in_maps(el2, 16, "r", nullptr)) {
                float vv[4];
                memcpy(vv, (void *)el2, 16);
                cyaw2 = vv[3]; // applied yaw the physics will use
                cpit2 = vv[2];
                haveRot = true;
            } else if (read_rot(cpit2, cyaw2)) haveRot = true;
            if (!haveRot) cyaw2 = yawTo;
        }
        // world-relative steering: project desired world motion onto the
        // player's basis at the ACTUAL yaw -> laser-straight despite jitter.
        float yr = cyaw2 * 0.0174532925f;
        float fxv = -sinf(yr), fzv = cosf(yr);
        float rxv = -cosf(yr), rzv = -sinf(yr);
        float ux = hl > 0.01f ? dxc / hl : 0.0f;
        float uz = hl > 0.01f ? dzc / hl : 0.0f;
        float fwd = ux * fxv + uz * fzv;
        float str = ux * rxv + uz * rzv;
        if (fabsf(fwd) > 0.01f || fabsf(str) > 0.01f) {
            float norm = 1.0f / sqrtf(fwd * fwd + str * str);
            fwd *= norm; str *= norm;
        }
        if (gExec.idx + 1 >= gExec.steps.size() && hl > 0.01f) {
            float sc = hl / 1.2f;
            if (sc < 0.12f) sc = 0.12f;
            if (sc > 1.0f) sc = 1.0f;
            fwd *= sc; str *= sc;
        }
        gNativeOffF.store(24); gNativeOffS.store(20);
        gNativeFwd.store(fwd);
        gNativeStrafe.store(str);
        gNativeMove.store(true);
        gExec.touchHeld = true;
    }
    // smooth rotation toward target (no snap tug-of-war)
    slew_look(yawTo, 0.0f);
    // jump for ascend / stuck
    bool inWater = false;
    if (bs) { uintptr_t bb = 0; inWater = block_name_at(bs, fx, fy, fz, &bb) == "minecraft:water"; }
    bool needJump = (tgt.y > fy && horiz < 1.8f) ||
                    (now - gExec.lastProgressMs > 1200 && horiz > 0.8f);
    if (needJump && now - gExec.lastJumpMs > 700) {
        bool grounded = false;
        {
            uintptr_t el = 0;
            float vy = 0;
            if (ecs_elem(kStateVectorVt, 36, el) && in_maps(el + 28, 4, "r", nullptr))
                vy = *(float *)(el + 28);
            if (fabsf(vy) < 0.08f && bs) {
                uintptr_t bb = 0;
                std::string bn = block_name_at(bs, fx, fy - 1, fz, &bb);
                auto bi = baritone::classify(bn);
                grounded = (bi.flags & (baritone::BF_SOLID | baritone::BF_SLAB | baritone::BF_STAIRS)) != 0;
            }
        }
        if (grounded) {
            gNativeJumpUntilMs.store(now + 300);
            gNativeJump.store(true);
            gExec.lastJumpMs = now;
        }
    }
    if (inWater) {
        // Swimming: HOLD jump continuously (never pulse in water).
        gNativeJumpUntilMs.store(now + 100000ULL);
        gNativeJump.store(true);
    }
    if (now - gExec.lastProgressMs > 1000 && bs) {
        // anti-wedge escalation: queue the full 2(depth) x 3(height) box
        // ahead along the movement direction and clear it cell by cell.
        // baseY is rounded so floating at 56.82 checks 57..59, not 56..58.
        int baseY = (int)floorf((pos[1] - 1.62f) + 0.35f);
        int sdx = (dxc > 0.3f) ? 1 : ((dxc < -0.3f) ? -1 : 0);
        int sdz = (dzc > 0.3f) ? 1 : ((dzc < -0.3f) ? -1 : 0);
        if (sdx == 0 && sdz == 0) sdx = 1;
        static std::vector<baritone::BlockPos> wedgeQueue;
        static uint64_t wedgeFillMs = 0;
        if (wedgeQueue.empty() || now - wedgeFillMs > 4000) {
            wedgeQueue.clear();
            wedgeFillMs = now;
            for (int depth = 1; depth <= 2; depth++)
                for (int h = 0; h <= 2; h++)
                    wedgeQueue.push_back({fx + sdx * depth, baseY + h, fz + sdz * depth});
            // ceiling directly above the player's head (water pocket lid)
            wedgeQueue.push_back({fx, baseY + 2, fz});
            wedgeQueue.push_back({fx, baseY + 3, fz});
        }
        while (!wedgeQueue.empty()) {
            auto c = wedgeQueue.front();
            uintptr_t bb = 0;
            std::string nm = block_name_at(bs, c.x, c.y, c.z, &bb);
            if (!nameNeedsBreak(nm)) { wedgeQueue.erase(wedgeQueue.begin()); continue; }
            if (now - gExec.lastBreakMs > 300) {
                aim_at_cell(c.x, c.y, c.z);
                select_best_tool_for(nm);
                break_block_at(c.x, c.y, c.z, face_toward_player(c.x, c.y, c.z));
                gExec.lastBreakMs = now;
                gExec.lastProgressMs = now;
                gExec.dbgBreakName = nm;
            }
            break; // one cell per tick budget
        }
    }
    if (now - gExec.lastProgressMs > 3500) {
        gExec.stuckCount++;
        if (gExec.stuckCount >= 2 && gHasGoal && gExec.repaths < 2) {
            native_move_off();
            gExec.active = false;
            gExec.repaths++;
            start_pathfinding(gGoalSpec);
            return;
        }
        if (gExec.stuckCount >= 3) {
            native_move_off();
            gNativeLook.store(false);
            gExec.active = false;
            gExec.status = "stuck_cancelled";
            return;
        }
        gExec.lastProgressMs = now;
        gExec.lastX = pos[0]; gExec.lastZ = pos[2];
    }
}

static std::string jsonEscape(const std::string &s) {
    std::string o;
    for (char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    return o;
}

static std::vector<std::string> splitWs(const std::string &s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ' ' || c == '\t') { if (!cur.empty()) { out.push_back(cur); cur.clear(); } }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static bool parseCoord(const std::string &tok, int base, int &out) {
    if (tok.empty()) return false;
    if (tok[0] == '~') {
        double d = 0;
        if (tok.size() > 1) {
            const char *b = tok.c_str() + 1;
            char *e = nullptr;
            d = std::strtod(b, &e);
            if (e == b) return false;
        }
        out = base + (int)floor(d);
        return true;
    }
    {
        char *e = nullptr;
        long v = std::strtol(tok.c_str(), &e, 10);
        if (e == tok.c_str()) return false;
        out = (int)v;
    }
    return true;
}

static void cmd_baritone(const std::string &raw) {
    gSettings.ensureInit();
    std::string s = raw;
    if (gBtActive) {
        std::string line = s;
        if (!line.empty() && line[0] == '#') line = line.substr(1);
        bt().setPlayer(make_player_state());
        baritone::bt::CommandResult cr = bt().runCommand(line, mono_ms());
        std::string reply = std::string("{\"ok\":") + (cr.ok ? "true" : "false") +
                            ",\"engine\":\"src2\",\"output\":\"" +
                            jsonEscape(cr.output) + "\"";
        if (!cr.ok)
            reply += ",\"error\":\"" + jsonEscape(cr.output) + "\"";
        reply += "}";
        gReply = reply;
        return;
    }
    // strip "baritone_cmd " handled by dispatcher; body may start with '#'
    if (!s.empty() && s[0] == '#') s = s.substr(1);
    auto tk = splitWs(s);
    std::string reply;
    auto fail = [&](const std::string &m) {
        reply = "{\"ok\":false,\"error\":\"" + jsonEscape(m) + "\"}";
    };
    if (tk.empty()) { fail("empty command"); gReply = reply; return; }
    const std::string &c = tk[0];
    uintptr_t lp = gLocalPlayer.load();
    float pos[3] = {0,0,0};
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(pos, (void *)(lp + 0x56c), 12);
    int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
    float pitch = 0, yaw = 0;
    bool hasRot = read_rot(pitch, yaw);

    if (c == "help" || c == "?") {
        reply = "{\"ok\":true,\"output\":\"Baritone (Bedrock port) commands:\\n"
            "#goto <x y z|x z|y|block>\\n#goal <x y z|x z|y|clear>\\n#path\\n"
            "#cancel/#stop\\n#pause\\n#resume\\n#paused\\n#come\\n#thisway <dist>\\n"
            "#axis\\n#surface\\n#invert\\n#set [name [value]|toggle name|reset [name]|modified|list]\\n"
            "#wp save/list/goto/delete/info/clear\\n#proc\\n"
            "(mine/farm/tunnel/build/explore/follow/sel/find/blacklist/elytra arrive in Milestone 3)\"}";
    } else if (c == "set") {
        if (tk.size() == 1 || (tk.size() >= 2 && tk[1] == "list")) {
            std::string out;
            char buf[256];
            for (auto &e : gSettings.entries) {
                snprintf(buf, sizeof(buf), "%s=%s\n", e.name.c_str(),
                         baritone::SettingsRegistry::valStr(e).c_str());
                out += buf;
            }
            reply = "{\"ok\":true,\"output\":\"" + jsonEscape(out) + "\"}";
        } else if (tk[1] == "modified") {
            std::string out;
            char buf[256];
            int n = 0;
            for (auto &e : gSettings.entries) if (gSettings.isModified(e)) {
                snprintf(buf, sizeof(buf), "%s=%s\n", e.name.c_str(),
                         baritone::SettingsRegistry::valStr(e).c_str());
                out += buf; n++;
            }
            if (out.empty()) out = "(no modified settings)";
            reply = "{\"ok\":true,\"count\":" + std::to_string(n) + ",\"output\":\"" + jsonEscape(out) + "\"}";
        } else if (tk[1] == "toggle" && tk.size() >= 3) {
            if (gSettings.toggle(tk[2])) {
                auto *e = gSettings.find(tk[2]);
                reply = "{\"ok\":true,\"output\":\"" + e->name + "=" +
                        baritone::SettingsRegistry::valStr(*e) + "\"}";
            } else fail("cannot toggle " + tk[2]);
        } else if (tk[1] == "reset") {
            if (tk.size() >= 3 && tk[2] != "all") {
                gSettings.resetOne(tk[2]);
                reply = "{\"ok\":true,\"output\":\"reset " + tk[2] + "\"}";
            } else {
                // reset all values but keep file load semantics: rebuild defaults without file
                gSettings.entries.clear();
                gSettings.byLower.clear();
                for (auto &d : baritone::settingDefs()) {
                    baritone::SettingsRegistry::Entry e;
                    e.name = d.name; e.kind = d.kind; e.defStr = d.def;
                    e.value = baritone::SettingsRegistry::parseVal(d.kind, d.def);
                    gSettings.byLower[baritone::SettingsRegistry::lower(d.name)] = gSettings.entries.size();
                    gSettings.entries.push_back(std::move(e));
                }
                reply = "{\"ok\":true,\"output\":\"reset all settings\"}";
            }
        } else if (tk[1] == "save") {
            gSettings.saveFile();
            reply = "{\"ok\":true,\"output\":\"saved\"}";
        } else if (tk[1] == "load") {
            if (tk.size() >= 3) {
                // load from alternate path: simple path override via loadFile copy
                FILE *f = fopen(tk[2].c_str(), "r");
                if (!f) { fail("cannot open " + tk[2]); }
                else {
                    char line[1024];
                    while (fgets(line, sizeof(line), f)) {
                        std::string ls(line);
                        while (!ls.empty() && (ls.back() == '\n' || ls.back() == '\r')) ls.pop_back();
                        size_t eq = ls.find('=');
                        if (eq != std::string::npos) gSettings.set(ls.substr(0, eq), ls.substr(eq + 1));
                    }
                    fclose(f);
                    reply = "{\"ok\":true,\"output\":\"loaded " + jsonEscape(tk[2]) + "\"}";
                }
            } else {
                gSettings.loadFile();
                reply = "{\"ok\":true,\"output\":\"loaded\"}";
            }
        } else if (tk.size() >= 3) {
            if (gSettings.set(tk[1], tk[2])) {
                auto *e = gSettings.find(tk[1]);
                reply = "{\"ok\":true,\"output\":\"" + e->name + "=" +
                        baritone::SettingsRegistry::valStr(*e) + "\"}";
            } else fail("unknown setting " + tk[1]);
        } else {
            auto *e = gSettings.find(tk[1]);
            if (!e) fail("unknown setting " + tk[1]);
            else reply = "{\"ok\":true,\"output\":\"" + e->name + "=" +
                         baritone::SettingsRegistry::valStr(*e) + "\"}";
        }
    } else if (c == "goal" || c == "goto") {
        bool pathNow = (c == "goto");
        GoalSpec spec;
        bool ok = true;
        std::string err;
        if (tk.size() >= 2 && (tk[1] == "clear" || tk[1] == "reset" || tk[1] == "none")) {
            gHasGoal = false;
            gExec.active = false;
            touch_release_now();
            gLookActive.store(false);
            gExec.status = "goal_cleared";
            reply = "{\"ok\":true,\"output\":\"Goal cleared\"}";
            gReply = reply; return;
        }
        if (tk.size() == 4) {
            spec.type = 0;
            ok = parseCoord(tk[1], fx, spec.x) && parseCoord(tk[2], fy, spec.y) &&
                 parseCoord(tk[3], fz, spec.z);
            err = "usage: goto <x> <y> <z>";
        } else if (tk.size() == 3) {
            spec.type = 1;
            ok = parseCoord(tk[1], fx, spec.x) && parseCoord(tk[2], fz, spec.z);
            spec.y = fy;
            err = "usage: goto <x> <z>";
        } else if (tk.size() == 2) {
            int v;
            if (parseCoord(tk[1], fy, v) && (tk[1].find_first_not_of("-0123456789~.") == std::string::npos)) {
                spec.type = 2; spec.y = v; spec.x = fx; spec.z = fz;
            } else {
                // block name: live scan radius 24 for nearest match
                std::string want = tk[1];
                if (want.find("minecraft:") != 0) want = "minecraft:" + want;
                uintptr_t bs = resolve_block_source();
                if (!bs) { ok = false; err = "BlockSource unavailable"; }
                else {
                    float bestD = 1e18f; bool found = false;
                    int bx = fx, by = fy, bz = fz;
                    for (int x = fx - 24; x <= fx + 24 && !found; x++)
                        for (int z = fz - 24; z <= fz + 24 && !found; z++)
                            for (int y = fy - 12; y <= fy + 12 && !found; y++) {
                                uintptr_t blk = 0;
                                std::string nm = block_name_at(bs, x, y, z, &blk);
                                if (nm == want) {
                                    float d = (float)((x-fx)*(x-fx) + (y-fy)*(y-fy) + (z-fz)*(z-fz));
                                    if (d < bestD) { bestD = d; bx = x; by = y; bz = z; found = true; }
                                }
                            }
                    if (!found) { ok = false; err = "block not found nearby: " + tk[1]; }
                    else { spec.type = 5; spec.x = bx; spec.y = by; spec.z = bz; }
                }
            }
        } else {
            ok = false; err = "usage: goto <x> <y> <z> | <x> <z> | <y> | <block>";
        }
        if (!ok) fail(err);
        else {
            spec.desc = "Goal{x=" + std::to_string(spec.x) + ",y=" + std::to_string(spec.y) +
                        ",z=" + std::to_string(spec.z) + "}";
            if (pathNow) {
                gExec.repaths = 0;
                start_pathfinding(spec);
                reply = "{\"ok\":true,\"output\":\"Pathfinding to " + jsonEscape(spec.desc) + ", snapshot filling...\"}";
            } else {
                gGoalSpec = spec; gHasGoal = true;
                reply = "{\"ok\":true,\"output\":\"Goal set to " + jsonEscape(spec.desc) + "\"}";
            }
        }
    } else if (c == "path") {
        if (!gHasGoal) fail("no goal set");
        else {
            gExec.repaths = 0;
            start_pathfinding(gGoalSpec);
            reply = "{\"ok\":true,\"output\":\"Pathfinding to " + jsonEscape(gGoalSpec.desc) + "\"}";
        }
    } else if (c == "cancel" || c == "stop" || c == "forcecancel") {
        gCalcGen.fetch_add(1);
        gExec.active = false;
        gExec.paused = false;
        gPendingPath = false;
        gExec.direct = false;
        native_move_off();
        gNativeLook.store(false);
        gExec.status = "cancelled";
        reply = "{\"ok\":true,\"output\":\"ok canceled\"}";
    } else if (c == "pause") {
        gExec.paused = true;
        native_move_off();
        reply = "{\"ok\":true,\"output\":\"Paused\"}";
    } else if (c == "resume") {
        gExec.paused = false;
        reply = "{\"ok\":true,\"output\":\"Resumed\"}";
    } else if (c == "paused") {
        reply = std::string("{\"ok\":true,\"output\":\"Baritone is ") +
                (gExec.paused ? "paused" : "not paused") + "\"}";
    } else if (c == "come") {
        if (!hasRot) fail("no rotation");
        else {
            double rad = yaw * 0.017453292519943295;
            int tx = fx + (int)floor(sin(rad) * 100.0) * -1;
            int tz = fz + (int)floor(-cos(rad) * 100.0) * -1;
            // toward camera = opposite of forward (-sin, cos) * 100
            tx = fx + (int)std::round(std::sin(rad) * 100.0);
            tz = fz + (int)std::round(-std::cos(rad) * 100.0);
            GoalSpec spec; spec.type = 1; spec.x = tx; spec.z = tz; spec.y = fy;
            spec.desc = "ComeGoalXZ{x=" + std::to_string(tx) + ",z=" + std::to_string(tz) + "}";
            start_pathfinding(spec);
            reply = "{\"ok\":true,\"output\":\"Coming... " + jsonEscape(spec.desc) + "\"}";
        }
    } else if (c == "thisway" || c == "forward") {
        int dist = 100;
        if (tk.size() >= 2) { char *e2 = nullptr; long v2 = std::strtol(tk[1].c_str(), &e2, 10); if (e2 == tk[1].c_str()) { fail("bad distance"); gReply = reply; return; } dist = (int)v2; }
        if (!hasRot) fail("no rotation");
        else {
            double rad = yaw * 0.017453292519943295;
            int tx = fx + (int)floor(-std::sin(rad) * dist);
            int tz = fz + (int)floor(std::cos(rad) * dist);
            GoalSpec spec; spec.type = 1; spec.x = tx; spec.z = tz; spec.y = fy;
            spec.desc = "ThisWay{x=" + std::to_string(tx) + ",z=" + std::to_string(tz) + "}";
            start_pathfinding(spec);
            reply = "{\"ok\":true,\"output\":\"Heading this way...\"}";
        }
    } else if (c == "axis" || c == "highway") {
        GoalSpec spec; spec.type = 6; spec.x = fx; spec.y = (int)gSettings.getLong("axisHeight", 120); spec.z = fz;
        spec.desc = "GoalAxis";
        start_pathfinding(spec);
        reply = "{\"ok\":true,\"output\":\"Heading to the axes\"}";
    } else if (c == "surface" || c == "top") {
        uintptr_t bs = resolve_block_source();
        int topY = fy;
        if (bs) {
            for (int y = 320; y >= -64; y--) {
                uintptr_t blk = 0;
                std::string nm = block_name_at(bs, fx, y, fz, &blk);
                auto bi = baritone::classify(nm);
                if ((bi.flags & baritone::BF_SOLID) && nm != "minecraft:bedrock") { topY = y + 1; break; }
            }
        }
        GoalSpec spec; spec.type = 0; spec.x = fx; spec.y = topY; spec.z = fz;
        spec.desc = "Surface{x=" + std::to_string(fx) + ",y=" + std::to_string(topY) + ",z=" + std::to_string(fz) + "}";
        start_pathfinding(spec);
        reply = "{\"ok\":true,\"output\":\"Going to surface y=" + std::to_string(topY) + "\"}";
    } else if (c == "invert") {
        if (!gHasGoal) fail("no goal to invert");
        else {
            GoalSpec spec = gGoalSpec;
            spec.type = 7;
            spec.desc = "Inverted(" + gGoalSpec.desc + ")";
            start_pathfinding(spec);
            reply = "{\"ok\":true,\"output\":\"Inverted goal, running away\"}";
        }
    } else if (c == "proc") {
        char buf[768];
        const char *st = gExec.status.c_str();
        snprintf(buf, sizeof(buf),
            "{\"ok\":true,\"output\":\"status=%s paused=%s active=%s calc=%s fill=%d/%d fill_ms=%llu idx=%zu steps=%zu repaths=%d\",\"status\":\"%s\",\"paused\":%s,\"active\":%s,\"calc_running\":%s,\"fill_done\":%d,\"fill_total\":%d,\"idx\":%zu,\"steps\":%zu,\"goal\":\"%s\"}",
            st, gExec.paused ? "true" : "false", gExec.active ? "true" : "false",
            gCalcRunning.load() ? "true" : "false", gFill.done, gFill.total,
            (unsigned long long)gFillMs,
            gExec.idx, gExec.steps.size(), gExec.repaths,
            st, gExec.paused ? "true" : "false", gExec.active ? "true" : "false",
            gCalcRunning.load() ? "true" : "false", gFill.done, gFill.total,
            gExec.idx, gExec.steps.size(),
            (jsonEscape(gHasGoal ? gGoalSpec.desc : std::string("none")) + std::string(" target=") +
             jsonEscape(gExec.dbgTarget) + (gExec.dbgBreaking ? " breaking=" : " walking cell=") +
             jsonEscape(gExec.dbgBreakName)).c_str());
        reply = buf;
        {
            char mb[128];
            snprintf(mb, sizeof(mb), ",\"mined\":%d,\"harvested\":%d,\"proc_mode\":%d",
                     gProc.mined, gProc.harvested, gProc.mode);
            reply.insert(reply.size() - 1, mb);
        }
    } else if (c == "wp" || c == "waypoint" || c == "waypoints") {
        const char *wpath = "/data/user/0/org.levimc.launcher/files/baritone_waypoints.txt";
        auto loadWps = [&]() {
            std::vector<std::array<std::string, 5>> rows;
            FILE *f = fopen(wpath, "r");
            if (!f) return rows;
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                std::string ls(line);
                while (!ls.empty() && (ls.back() == '\n' || ls.back() == '\r')) ls.pop_back();
                std::array<std::string, 5> r;
                size_t p1 = ls.find('\t');
                if (p1 == std::string::npos) continue;
                size_t p2 = ls.find('\t', p1 + 1), p3 = ls.find('\t', p2 + 1), p4 = ls.find('\t', p3 + 1);
                if (p2 == std::string::npos || p3 == std::string::npos || p4 == std::string::npos) continue;
                r[0] = ls.substr(0, p1); r[1] = ls.substr(p1 + 1, p2 - p1 - 1);
                r[2] = ls.substr(p2 + 1, p3 - p2 - 1); r[3] = ls.substr(p3 + 1, p4 - p3 - 1);
                r[4] = ls.substr(p4 + 1);
                rows.push_back(r);
            }
            fclose(f);
            return rows;
        };
        auto saveWps = [&](const std::vector<std::array<std::string, 5>> &rows) {
            FILE *f = fopen(wpath, "w");
            if (!f) return;
            for (auto &r : rows) fprintf(f, "%s\t%s\t%s\t%s\t%s\n", r[0].c_str(), r[1].c_str(), r[2].c_str(), r[3].c_str(), r[4].c_str());
            fclose(f);
        };
        std::string sub = tk.size() >= 2 ? tk[1] : "list";
        auto rows = loadWps();
        if (sub == "save" || sub == "s") {
            std::string tag = tk.size() >= 3 ? tk[2] : "USER";
            std::string nm = tk.size() >= 4 ? tk[3] : "waypoint";
            if (tk.size() >= 5) {
                // name may be [tag] [name] [pos]: simplified tag=name=arg3 if 4 args with coords
            }
            std::array<std::string, 5> r = {tag, nm, std::to_string(fx), std::to_string(fy), std::to_string(fz)};
            rows.push_back(r);
            saveWps(rows);
            reply = "{\"ok\":true,\"output\":\"Saved waypoint " + jsonEscape(tag + "/" + nm) + "\"}";
        } else if (sub == "list" || sub == "l" || tk.size() == 1) {
            std::string out;
            std::string tagf = tk.size() >= 3 ? tk[2] : "";
            for (auto &r : rows) {
                if (!tagf.empty() && r[0] != tagf) continue;
                out += r[0] + "/" + r[1] + " @ " + r[2] + "," + r[3] + "," + r[4] + "\n";
            }
            if (out.empty()) out = "(no waypoints)";
            reply = "{\"ok\":true,\"output\":\"" + jsonEscape(out) + "\"}";
        } else if (sub == "goto" || sub == "g" || sub == "goal") {
            std::string key = tk.size() >= 3 ? tk[2] : "";
            bool found = false;
            for (auto &r : rows) if (r[0] == key || r[1] == key) {
                GoalSpec spec; spec.type = 0;
                spec.x = (int)std::strtol(r[2].c_str(), nullptr, 10);
                spec.y = (int)std::strtol(r[3].c_str(), nullptr, 10);
                spec.z = (int)std::strtol(r[4].c_str(), nullptr, 10);
                spec.desc = "Waypoint " + r[0] + "/" + r[1];
                start_pathfinding(spec);
                found = true;
                break;
            }
            reply = found ? "{\"ok\":true,\"output\":\"Going to waypoint\"}"
                          : "{\"ok\":false,\"error\":\"waypoint not found\"}";
        } else if (sub == "delete" || sub == "d" || sub == "remove") {
            std::string key = tk.size() >= 3 ? tk[2] : "";
            std::vector<std::array<std::string, 5>> kept;
            int n = 0;
            for (auto &r : rows) if (r[0] == key || r[1] == key) n++; else kept.push_back(r);
            saveWps(kept);
            reply = "{\"ok\":true,\"deleted\":" + std::to_string(n) + "}";
        } else if (sub == "info" || sub == "show" || sub == "i") {
            std::string key = tk.size() >= 3 ? tk[2] : "";
            std::string out = "(none)";
            for (auto &r : rows) if (r[0] == key || r[1] == key) out = r[0] + "/" + r[1] + " @ " + r[2] + "," + r[3] + "," + r[4];
            reply = "{\"ok\":true,\"output\":\"" + jsonEscape(out) + "\"}";
        } else if (sub == "clear" || sub == "c") {
            std::string tagf = tk.size() >= 3 ? tk[2] : "";
            std::vector<std::array<std::string, 5>> kept;
            for (auto &r : rows) if (r[0] != tagf) kept.push_back(r);
            saveWps(kept);
            reply = "{\"ok\":true,\"output\":\"cleared tag " + jsonEscape(tagf) + "\"}";
        } else {
            fail("usage: wp save|list|goto|delete|info|clear");
        }
        } else if (c == "mine") {
        gProc = ProcState();
        gProc.mode = PM_MINE; gProc.active = true;
        for (size_t i = 1; i < tk.size(); i++) {
            std::string t = tk[i];
            if (t.find("minecraft:") != 0) t = "minecraft:" + t;
            gProc.targets.push_back(t);
        }
        if (gProc.targets.empty()) gProc.targets.push_back("minecraft:oak_log");
        reply = "{\"ok\":true,\"output\":\"Mining " + jsonEscape(gProc.targets[0]) + " ...\"}";
    } else if (c == "find") {
        std::string want;
        for (size_t i = 1; i < tk.size(); i++) {
            std::string t = tk[i];
            if (t.find("minecraft:") != 0) t = "minecraft:" + t;
            want = t;
            break;
        }
        if (want.empty()) {
            reply = "{\"ok\":false,\"error\":\"usage: find <block>\"}";
        } else {
            std::vector<std::pair<float, baritone::BlockPos>> hits;
            {
                std::lock_guard<std::mutex> lk(gSnapMutex);
                for (auto &kv : gCoordMap) {
                    int nid = kv.second.nameId;
                    if (nid < 0 || (size_t)nid >= gSnap.names.size()) continue;
                    if (gSnap.names[nid] != want) continue;
                    float d = (float)((kv.first.x-fx)*(kv.first.x-fx) + (kv.first.y-fy)*(kv.first.y-fy) + (kv.first.z-fz)*(kv.first.z-fz));
                    if (d <= 32.0f * 32.0f) hits.push_back({d, kv.first});
                }
            }
            std::sort(hits.begin(), hits.end(),
                      [](const auto &a, const auto &b) { return a.first < b.first; });
            std::string out;
            int found = 0;
            for (auto &h : hits) {
                if (found >= 20) break;
                char buf[128];
                snprintf(buf, sizeof(buf), "%s%d %d %d\n", found ? "" : "", h.second.x, h.second.y, h.second.z);
                out += buf;
                found++;
            }
            if (out.empty()) out = "(none in snapshot; run #goto/#repack to fill)";
            reply = "{\"ok\":true,\"found\":" + std::to_string(found) + ",\"output\":\"" + jsonEscape(out) + "\"}";
        }
    } else if (c == "farm") {    } else if (c == "farm") {
        gProc = ProcState();
        gProc.mode = PM_FARM; gProc.active = true;
        gProc.targets = {"minecraft:wheat","minecraft:carrots","minecraft:potatoes",
            "minecraft:beetroots","minecraft:nether_wart","minecraft:melon",
            "minecraft:pumpkin","minecraft:sugar_cane","minecraft:cactus",
            "minecraft:bamboo","minecraft:oak_sapling","minecraft:spruce_sapling",
            "minecraft:birch_sapling","minecraft:jungle_sapling","minecraft:acacia_sapling",
            "minecraft:dark_oak_sapling","minecraft:mangrove_propagule"};
        reply = "{\"ok\":true,\"output\":\"Farming nearby crops...\"}";
    } else if (c == "follow") {
        gProc = ProcState();
        gProc.mode = PM_FOLLOW; gProc.active = true;
        gProc.nextScanMs = 0;
        reply = "{\"ok\":true,\"output\":\"Following nearest entity...\"}";
    } else if (c == "tunnel") {
        gProc = ProcState();
        gProc.mode = PM_TUNNEL; gProc.active = true;
        if (tk.size() >= 4) {
            gProc.tunH = (int)std::strtol(tk[1].c_str(), nullptr, 10);
            gProc.tunW = (int)std::strtol(tk[2].c_str(), nullptr, 10);
            gProc.tunDepth = (int)std::strtol(tk[3].c_str(), nullptr, 10);
        }
        if (gProc.tunH < 1) gProc.tunH = 2;
        if (gProc.tunW < 1) gProc.tunW = 1;
        float pr = 0, yw = 0;
        read_rot(pr, yw);
        double rad = yw * 0.0174532925;
        int dx = (int)std::round(-sinf((float)rad));
        int dz = (int)std::round(cosf((float)rad));
        if (dx == 0 && dz == 0) dz = 1;
        gProc.tunDirX = dx; gProc.tunDirZ = dz;
        gProc.tunOrigin = {fx, fy, fz};
        reply = "{\"ok\":true,\"output\":\"Tunneling " + std::to_string(gProc.tunH) + "x" +
                std::to_string(gProc.tunW) + " forward...\"}";
    } else if (c == "explore") {
        if (tk.size() >= 3) {
            GoalSpec spec; spec.type = 1;
            if (!parseCoord(tk[1], fx, spec.x) || !parseCoord(tk[2], fz, spec.z)) {
                reply = "{\"ok\":false,\"error\":\"bad coords\"}";
            } else {
                spec.y = fy; spec.desc = "ExploreTarget";
                start_pathfinding(spec);
                reply = "{\"ok\":true,\"output\":\"Exploring to target...\"}";
            }
        } else {
            gProc = ProcState();
            gProc.mode = PM_EXPLORE; gProc.active = true; gProc.nextScanMs = 0;
            read_rot(pitch, yaw);
            gProc.exploreRot = (int)floorf(yaw / 45.0f);
            reply = "{\"ok\":true,\"output\":\"Exploring...\"}";
        }
    } else if (c == "explorefilter") {
        // minimal: read first [x,z] pair from JSON file if given
        reply = "{\"ok\":true,\"output\":\"explorefilter not fully supported (no filter file parsed)\"}";
    } else if (c == "sel" || c == "selection" || c == "s") {
        std::string sub = tk.size() >= 2 ? tk[1] : "";
        auto parsePosArgs = [&](int startIdx, baritone::BlockPos &out, bool usePlayer) -> bool {
            if ((int)tk.size() >= startIdx + 3) {
                return parseCoord(tk[startIdx], fx, out.x) && parseCoord(tk[startIdx+1], fy, out.y) &&
                       parseCoord(tk[startIdx+2], fz, out.z);
            }
            out = {fx, fy, fz};
            return usePlayer;
        };
        if (sub == "pos1" || sub == "p1" || sub == "1") {
            gSel.p1 = {fx, fy, fz}; parsePosArgs(2, gSel.p1, true);
            gSel.has1 = true;
            reply = "{\"ok\":true,\"output\":\"pos1=" + std::to_string(gSel.p1.x) + "," +
                    std::to_string(gSel.p1.y) + "," + std::to_string(gSel.p1.z) + "\"}";
        } else if (sub == "pos2" || sub == "p2" || sub == "2") {
            gSel.p2 = {fx, fy, fz}; parsePosArgs(2, gSel.p2, true);
            gSel.has2 = true;
            reply = "{\"ok\":true,\"output\":\"pos2=" + std::to_string(gSel.p2.x) + "," +
                    std::to_string(gSel.p2.y) + "," + std::to_string(gSel.p2.z) + "\"}";
        } else if (sub == "clear" || sub == "c") {
            gSel = SelState();
            gSelJob.active = false;
            reply = "{\"ok\":true,\"output\":\"Selection cleared\"}";
        } else if (sub == "undo" || sub == "u") {
            if (gSel.undoCells.empty()) {
                reply = "{\"ok\":true,\"output\":\"nothing to undo\"}";
            } else {
                gSelJob = SelJob();
                gSelJob.active = true;
                gSelJob.op = 1;
                for (auto &pr : gSel.undoCells) { gSelJob.cells.push_back(pr.first); }
                // restore names are used for tool selection only; place generic
                reply = "{\"ok\":true,\"output\":\"undo queued (" +
                        std::to_string(gSel.undoCells.size()) + " cells)\"}";
                gSel.undoCells.clear();
            }
        } else if (!gSel.has1 || !gSel.has2) {
            reply = "{\"ok\":false,\"error\":\"set pos1 and pos2 first\"}";
        } else {
            int x0 = std::min(gSel.p1.x, gSel.p2.x), x1 = std::max(gSel.p1.x, gSel.p2.x);
            int y0 = std::min(gSel.p1.y, gSel.p2.y), y1 = std::max(gSel.p1.y, gSel.p2.y);
            int z0 = std::min(gSel.p1.z, gSel.p2.z), z1 = std::max(gSel.p1.z, gSel.p2.z);
            if (sub == "expand" || sub == "contract" || sub == "shift") {
                int dirx = 0, dirz = 0, n = 1;
                if (tk.size() >= 4) {
                    std::string d = tk[2];
                    { char *e3 = nullptr; long v3 = std::strtol(tk[3].c_str(), &e3, 10); if (e3 != tk[3].c_str()) n = (int)v3; }
                    if (d == "north") dirz = -1; else if (d == "south") dirz = 1;
                    else if (d == "east") dirx = 1; else if (d == "west") dirx = -1;
                    else if (d == "up") dirz = 0;
                }
                if (sub == "expand") {
                    if (dirx > 0) gSel.p2.x += n; if (dirx < 0) gSel.p1.x -= n;
                    if (dirz > 0) gSel.p2.z += n; if (dirz < 0) gSel.p1.z -= n;
                } else if (sub == "contract") {
                    if (dirx > 0) gSel.p2.x -= n; if (dirx < 0) gSel.p1.x += n;
                    if (dirz > 0) gSel.p2.z -= n; if (dirz < 0) gSel.p1.z += n;
                } else {
                    gSel.p1.x += dirx * n; gSel.p2.x += dirx * n;
                    gSel.p1.z += dirz * n; gSel.p2.z += dirz * n;
                }
                reply = "{\"ok\":true,\"output\":\"selection adjusted\"}";
            } else {
                // snapshot undo
                gSel.undoCells.clear();
                uintptr_t bs = resolve_block_source();
                gSelJob = SelJob();
                gSelJob.active = true;
                gSelJob.lastMs = 0;
                bool isReplace = (sub == "replace" || sub == "r");
                std::string withName = "minecraft:stone";
                std::vector<std::string> fromNames;
                if (isReplace && tk.size() >= 4) {
                    for (size_t i = 2; i + 1 < tk.size(); i++) {
                        std::string t = tk[i];
                        if (t.find("minecraft:") != 0) t = "minecraft:" + t;
                        fromNames.push_back(t);
                    }
                    std::string wt = tk.back();
                    if (wt.find("minecraft:") != 0) wt = "minecraft:" + wt;
                    withName = wt;
                    int s = find_hotbar_slot(withName, false);
                    if (s >= 0) select_hotbar_slot(s);
                }
                int jobOp = 0;
                if (sub == "set" || sub == "fill" || sub == "s" || sub == "f" ||
                    sub == "walls" || sub == "w" || sub == "shell" || sub == "shl")
                    jobOp = 1;
                if (sub == "cleararea" || sub == "ca") jobOp = 0;
                if (isReplace) jobOp = 2;
                gSelJob.op = jobOp == 2 ? 1 : jobOp;
                gSelJob.placeName = withName;
                for (int x = x0; x <= x1; x++)
                    for (int y = y0; y <= y1; y++)
                        for (int z = z0; z <= z1; z++) {
                            bool border = (x == x0 || x == x1 || z == z0 || z == z1);
                            bool shellB = border || y == y0 || y == y1;
                            if (sub == "walls" || sub == "w") { if (!border) continue; }
                            if (sub == "shell" || sub == "shl") { if (!shellB) continue; }
                            uintptr_t blk = 0;
                            std::string nm = bs ? block_name_at(bs, x, y, z, &blk) : std::string();
                            gSel.undoCells.push_back({{x, y, z}, nm});
                            if (isReplace) {
                                bool match = false;
                                for (auto &fn2 : fromNames) if (nm == fn2) match = true;
                                if (!match) continue;
                                // replace = place over (place8 replaces replaceable; break first if solid)
                                gSelJob.cells.push_back({x, y, z});
                            } else {
                                gSelJob.cells.push_back({x, y, z});
                            }
                        }
                // for replace, break matched cells first by splitting job into break phase handled by op=1 place over: place8 may fail on solid; acceptable v1 (documented)
                reply = "{\"ok\":true,\"output\":\"sel op queued (" +
                        std::to_string(gSelJob.cells.size()) + " cells)\"}";
            }
        }
    } else if (c == "blacklist") {
        uintptr_t bs = resolve_block_source();
        std::string out = "(none)";
        if (bs) {
            float best = 1e18f;
            for (int x = fx - 6; x <= fx + 6; x++)
                for (int z = fz - 6; z <= fz + 6; z++)
                    for (int y = fy - 3; y <= fy + 3; y++) {
                        uintptr_t blk = 0;
                        std::string nm = block_name_at(bs, x, y, z, &blk);
                        if (nm.empty() || nm == "minecraft:air") continue;
                        float d = (float)((x-fx)*(x-fx) + (y-fy)*(y-fy) + (z-fz)*(z-fz));
                        if (d < best) { best = d; out = nm; }
                    }
        }
        if (out != "(none)") {
            auto lst = gSettings.getList("blocksToDisallowBreaking");
            lst.push_back(out);
            gSettings.set("blocksToDisallowBreaking", baritone::SettingsRegistry::joinList(lst));
            gSettings.saveFile();
        }
        reply = "{\"ok\":true,\"output\":\"blacklisted " + jsonEscape(out) + "\"}";
    } else if (c == "version") {
        reply = "{\"ok\":true,\"output\":\"Baritone Bedrock 1.0.0 (port of Baritone 26.3) for Minecraft Bedrock 1.26.66.1 build e96ddd68541814923c35460f8b99f27a66c51232\"}";
    } else if (c == "render") {
        if (tk.size() >= 2) {
            if (tk[1] == "projA") gProjOffset.store(0xef0);
            else if (tk[1] == "projB") gProjOffset.store(0xf74);
            else if (tk[1] == "projOff" || tk[1] == "hand") gProjOffset.store(0);
            else {
                unsigned long long v = strtoull(tk[1].c_str(), nullptr, 0);
                if (v) gProjOffset.store((uintptr_t)v);
            }
        }
        char rb[160];
        snprintf(rb, sizeof(rb),
                 "{\"ok\":true,\"engine\":\"src2\",\"proj_offset\":\"0x%llx\"}",
                 (unsigned long long)gProjOffset.load());
        reply = rb;
    } else if (c == "repack" || c == "rescan") {
        gBlockPtrCache.clear();
        fill_start(fx - 32, fx + 32, fy - 16, fy + 20, fz - 32, fz + 32);
        gExec.status = "repacking";
        reply = "{\"ok\":true,\"output\":\"repacking snapshot around player\"}";
    } else if (c == "eta") {
        char buf[256];
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"steps_remaining\":%zu,\"status\":\"%s\"}",
                 gExec.active && gExec.idx < gExec.steps.size() ? gExec.steps.size() - gExec.idx : (size_t)0,
                 jsonEscape(gExec.status).c_str());
        reply = buf;
    } else if (c == "gc") {
        reply = "{\"ok\":true,\"output\":\"(no JVM gc on Bedrock)\"}";
    } else if (c == "pickup") {
        gProc = ProcState();
        gProc.mode = PM_FOLLOW; gProc.active = true; gProc.nextScanMs = 0;
        reply = "{\"ok\":true,\"output\":\"Seeking nearest entity/drop...\"}";
    } else if (c == "click") {
        reply = "{\"ok\":false,\"error\":\"click GUI not available in Bedrock port\"}";
    } else {
        reply = "{\"ok\":false,\"error\":\"unknown command #" + jsonEscape(c) +
                " (implemented: goto goal path cancel stop pause resume paused come thisway axis surface invert set wp proc help)\"}";
    }
    gReply = reply;
}

static void cmd_lp_dump(const std::string &cmd) {
    unsigned off = 0; int len = 256;
    sscanf(cmd.c_str(), "lp_dump %x %d", &off, &len);
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || len < 8 || len > 4096 || off > 0x2000) {
        gReply = "{\"ok\":false,\"error\":\"bad lp_dump\"}"; return;
    }
    if (!in_maps(lp + off, len, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"unreadable\"}"; return;
    }
    static const char *hx = "0123456789abcdef";
    const unsigned char *b = (const unsigned char *)(lp + off);
    std::string out = "{\"ok\":true,\"off\":" + std::to_string(off) + ",\"hex\":\"";
    for (int i = 0; i < len; i++) { out += hx[b[i] >> 4]; out += hx[b[i] & 15]; }
    out += "\"}";
    gReply = out;
}

static void cmd_lp_break(const std::string &cmd) {
    int x = 0, y = 0, z = 0, face = 1;
    sscanf(cmd.c_str(), "lp_break %d %d %d %d", &x, &y, &z, &face);
    uintptr_t lp = gLocalPlayer.load();
    uintptr_t gm = (lp && in_maps(lp + 0xa08, 8, "r", nullptr))
        ? *(uintptr_t *)(lp + 0xa08) : 0;
    if (!gm || !in_maps(gm, 8, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"GameMode unavailable\"}"; return;
    }
    uintptr_t vt = *(uintptr_t *)gm;
    struct { int x, y, z; } pos = {x, y, z};
    unsigned char f = (unsigned char)face, has = 0;
    uintptr_t fn2 = in_maps(vt + 2 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 2 * 8) : 0;
    uintptr_t fn3 = in_maps(vt + 3 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 3 * 8) : 0;
    uintptr_t fn4 = in_maps(vt + 4 * 8, 8, "r", "mc") ? *(uintptr_t *)(vt + 4 * 8) : 0;
    if (fn2 && in_maps(fn2, 4, "x", "mc"))
        ((void (*)(void *, void *, unsigned char, unsigned char *))fn2)((void *)gm, &pos, f, &has);
    if (fn4 && in_maps(fn4, 4, "x", "mc")) {
        float pp[3] = {0, 0, 0};
        ((void (*)(void *, void *, unsigned char, void *, unsigned char *))fn4)((void *)gm, &pos, f, pp, &has);
    }
    if (fn3 && in_maps(fn3, 4, "x", "mc"))
        ((void (*)(void *, void *, unsigned char))fn3)((void *)gm, &pos, f);
    char b[320];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"x\":%d,\"y\":%d,\"z\":%d,\"face\":%d,\"game_mode\":\"0x%llx\","
        "\"slot2\":\"0x%llx\",\"slot3\":\"0x%llx\",\"slot4\":\"0x%llx\",\"has\":%u}",
        x, y, z, face, (unsigned long long)gm, (unsigned long long)fn2,
        (unsigned long long)fn3, (unsigned long long)fn4, has);
    gReply = b;
}

static void cmd_block_at(const std::string &cmd) {
    int x = 0, y = 0, z = 0;
    sscanf(cmd.c_str(), "block_at %d %d %d", &x, &y, &z);
    uintptr_t bs = resolve_block_source();
    if (!bs) { gReply = "{\"ok\":false,\"error\":\"BlockSource unavailable\"}"; return; }
    uintptr_t blk = 0;
    std::string name = block_name_at(bs, x, y, z, &blk);
    char b[384];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"x\":%d,\"y\":%d,\"z\":%d,\"block\":\"0x%llx\",\"name\":\"%s\","
        "\"block_source\":\"0x%llx\"}",
        x, y, z, (unsigned long long)blk, name.c_str(), (unsigned long long)bs);
    gReply = b;
}

static void *lookup_block(const char *name) {
    void *reg = (void *)gCapLookup;
    if (!reg || !gBase) return nullptr;
    alignas(16) unsigned char sbuf[64] = {0}, hsbuf[64] = {0};
    using MakeStr = void (*)(void *, const char *, size_t);
    using HashCtor = void (*)(void *, const void *);
    ((MakeStr)(gBase + 0x135d4c30))((void *)sbuf, name, strlen(name));
    ((HashCtor)(gBase + 0x134ef2c4))((void *)hsbuf, (void *)sbuf);
    using LookupBlock = void *(*)(void *, void *, int, int, int);
    return ((LookupBlock)(gBase + FORGE_BLOCK_LOOKUP_RVA))(
        reg, (void *)hsbuf, 0, 0, 0);
}
/* ItemRegistry::getItem(name) returns SharedPtr through the x8 hidden sret
 * slot (WTMB-verified AAPCS64: x0=reg, x1=&outId, x2=&local, x3=name, x4=len,
 * x8=&SharedPtr). Capturing x8 in a naked trampoline is what fixes the
 * previous fault: the Item* is *counter, sret+8 is NOT part of the sret. */
extern "C" {
__attribute__((visibility("hidden"))) void *gGetItemTarget = nullptr;
__attribute__((visibility("hidden"))) void *gGetItemOut = nullptr;
}
__attribute__((naked)) static void call_get_item_tramp(void *, int *, int *,
                                                      const char *, size_t) {
    asm volatile(
        "adrp x8, :got:gGetItemOut\n"
        "ldr x8, [x8, :got_lo12:gGetItemOut]\n"
        "ldr x8, [x8]\n"          // x8 = &SharedPtr sret slot
        "adrp x9, :got:gGetItemTarget\n"
        "ldr x9, [x9, :got_lo12:gGetItemTarget]\n"
        "ldr x9, [x9]\n"         // x9 = ItemRegistry::getItem
        "br x9\n" ::: "memory");
}
static bool valid_item_ptr(void *item) {
    if (!item || !in_maps((uintptr_t)item, 8, "r", nullptr)) return false;
    return lib_data_ptr(*(uintptr_t *)item);  // vtable lives in .data.rel.ro
}
static std::atomic<uintptr_t> gItemDbgCounter{0}, gItemDbgPtr{0}, gItemDbgVt{0};
static void *lookup_item(const char *name, int *out_id) {
    void *reg = (void *)gCapItem;
    if (!reg || !gBase) return nullptr;
    int outId = 0, local = 0;
    WeakPtrRaw wp{};
    gGetItemTarget = (void *)(gBase + FORGE_REGISTER_ITEM_RVA);
    gGetItemOut = &wp;
    call_get_item_tramp(reg, &outId, &local, name, strlen(name));
    void *item = wp.counter ? *(void **)wp.counter : nullptr;
    gItemDbgCounter.store((uintptr_t)wp.counter);
    gItemDbgPtr.store((uintptr_t)item);
    gItemDbgVt.store(item && in_maps((uintptr_t)item, 8, "r", nullptr) ? *(uintptr_t *)item : 0);
    if (!valid_item_ptr(item)) item = nullptr;
    if (out_id) *out_id = outId;
    return item;
}
static std::string hexdump(void *p, size_t n) {
    if (!p || !in_maps((uintptr_t)p, n, "r", nullptr)) return "";
    std::string out;
    char b[8];
    unsigned char *q = (unsigned char *)p;
    for (size_t i = 0; i < n; i++) {
        snprintf(b, sizeof(b), "%02x", q[i]);
        out += b;
    }
    return out;
}
/* ---- RAM asset overlay + virtual AAsset (WTMB 1.26.66.1 pattern) --------
 * Verified PLT RVAs: AAssetManager_open 0x13668ee0, getLength 0x13668ef0,
 * read 0x13668f00, getLength64 0x1366bd50, close 0x1366bd60, seek64 0x1366bd70.
 * Overlay keys: "<asset path>" replaces a whole file, or
 * "<archive path>!/<entry name>" splices one entry inside a .brarchive.
 * .brarchive layout (verified offline): 16B header (magic 0x267052a0b125277d,
 * count u32@8, version u32@12), count x 256B entries (name_len u8@0, name@1,
 * data_offset u32@248, data_len u32@252), data base = 16+256*count. */
struct VirtualAsset {
    std::vector<uint8_t> data;
    size_t pos = 0;
    uint64_t magic = 0x4243415252415654ULL;
};
static std::mutex gAssetMutex;
static std::unordered_map<std::string, std::vector<uint8_t>> gAssetOverlay;
static std::unordered_set<VirtualAsset *> gVASet;
static std::atomic<int> gVAActive{0};
static std::atomic<uint64_t> gAssetHits{0}, gAssetPatched{0};

using AssetOpenFn   = void *(*)(void *, const char *, int);
using AssetReadFn   = int (*)(void *, void *, size_t);
using AssetLenFn    = int (*)(void *);
using AssetLen64Fn  = int64_t (*)(void *);
using AssetSeek64Fn = int64_t (*)(void *, int64_t, int);
using AssetCloseFn  = void (*)(void *);
static AssetOpenFn gOrigAssetOpen = nullptr;
static AssetReadFn gOrigAssetRead = nullptr;
static AssetLenFn gOrigAssetLen = nullptr;
static AssetLen64Fn gOrigAssetLen64 = nullptr;
static AssetSeek64Fn gOrigAssetSeek64 = nullptr;
static AssetCloseFn gOrigAssetClose = nullptr;

static bool b64_decode(const std::string &in, std::vector<uint8_t> &out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear(); int acc = 0, bits = 0;
    for (char c : in) {
        if (c == '=') break;
        int v = val(c); if (v < 0) continue;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((uint8_t)((acc >> bits) & 0xff)); }
    }
    return true;
}

static bool br_rebuild(const std::vector<uint8_t> &src,
                       const std::map<std::string, std::vector<uint8_t>> &mods,
                       std::vector<uint8_t> &out) {
    if (src.size() < 16) return false;
    uint64_t magic = 0; memcpy(&magic, src.data(), 8);
    if (magic != 0x267052a0b125277dULL) return false;
    uint32_t cnt = 0; memcpy(&cnt, src.data() + 8, 4);
    if (!cnt || cnt > 200000) return false;
    size_t base = 16 + (size_t)256 * cnt;
    if (base > src.size()) return false;
    struct Ent { std::string name; const uint8_t *rec; const uint8_t *data; size_t len; };
    std::vector<Ent> ents; ents.reserve(cnt + mods.size());
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *e = src.data() + 16 + (size_t)256 * i;
        unsigned nl = e[0];
        if (!nl) return false;
        uint32_t off = 0, len = 0; memcpy(&off, e + 248, 4); memcpy(&len, e + 252, 4);
        if ((size_t)off > src.size() - base || (size_t)len > src.size() - base - off)
            return false;
        ents.push_back({std::string((const char *)e + 1, nl), e, src.data() + base + off, len});
    }
    std::map<std::string, std::vector<uint8_t>> pending = mods;
    for (auto &e : ents) {
        auto it = pending.find(e.name);
        if (it != pending.end()) {
            e.rec = nullptr; e.data = it->second.data(); e.len = it->second.size();
            pending.erase(it);
        }
    }
    for (auto &kv : pending)
        ents.push_back({kv.first, nullptr, kv.second.data(), kv.second.size()});
    std::sort(ents.begin(), ents.end(),
              [](const Ent &a, const Ent &b) { return a.name < b.name; });
    size_t newCount = ents.size();
    size_t payload = 0;
    for (auto &e : ents) if (!e.rec) payload += e.len;
    out.clear();
    out.reserve(16 + 256 * newCount + (src.size() - base) + payload);
    out.insert(out.end(), src.begin(), src.begin() + 8);
    uint32_t nc = (uint32_t)newCount;
    const uint8_t *nb = (const uint8_t *)&nc;
    out.insert(out.end(), nb, nb + 4);
    out.insert(out.end(), src.begin() + 12, src.begin() + 16);
    size_t cursor = src.size() - base;
    for (auto &e : ents) {
        if (e.rec) { out.insert(out.end(), e.rec, e.rec + 256); continue; }
        uint8_t rec[256] = {0};
        if (e.name.size() > 255) return false;
        rec[0] = (uint8_t)e.name.size();
        memcpy(rec + 1, e.name.data(), e.name.size());
        uint32_t off = (uint32_t)cursor, pl = (uint32_t)e.len;
        memcpy(rec + 248, &off, 4); memcpy(rec + 252, &pl, 4);
        out.insert(out.end(), rec, rec + 256);
        cursor += e.len;
    }
    out.insert(out.end(), src.begin() + base, src.end());
    for (auto &e : ents) if (!e.rec) out.insert(out.end(), e.data, e.data + e.len);
    return true;
}

static VirtualAsset *as_va(void *a) {
    if (!gVAActive.load(std::memory_order_acquire)) return nullptr;
    std::lock_guard<std::mutex> lk(gAssetMutex);
    auto it = gVASet.find((VirtualAsset *)a);
    return it == gVASet.end() ? nullptr : *it;
}
static bool read_real_asset(void *a, std::vector<uint8_t> &out) {
    if (!gOrigAssetLen64 || !gOrigAssetRead || !gOrigAssetSeek64) return false;
    int64_t len = gOrigAssetLen64(a);
    if (len <= 0 || len > (64 << 20)) return false;
    if (gOrigAssetSeek64(a, 0, SEEK_SET) != 0) return false;
    out.resize((size_t)len);
    size_t total = 0;
    while (total < (size_t)len) {
        int got = gOrigAssetRead(a, out.data() + total, (size_t)len - total);
        if (got <= 0) return false;
        total += (size_t)got;
    }
    return true;
}
static void *asset_open_detour(void *mgr, const char *path, int mode) {
    void *real = gOrigAssetOpen ? gOrigAssetOpen(mgr, path, mode) : nullptr;
    if (!path) return real;
    std::string p(path);
    std::vector<uint8_t> whole;
    std::map<std::string, std::vector<uint8_t>> brMods;
    bool haveWhole = false;
    {
        std::lock_guard<std::mutex> lk(gAssetMutex);
        auto it = gAssetOverlay.find(p);
        if (it != gAssetOverlay.end()) { whole = it->second; haveWhole = true; }
        std::string prefix = p + "!/";
        for (auto &kv : gAssetOverlay)
            if (kv.first.rfind(prefix, 0) == 0)
                brMods[kv.first.substr(prefix.size())] = kv.second;
    }
    if (!haveWhole && brMods.empty()) return real;
    gAssetHits++;
    if (!real) return real;
    std::vector<uint8_t> src, patched;
    bool ok = read_real_asset(real, src);
    if (ok) {
        if (!brMods.empty()) ok = br_rebuild(src, brMods, patched);
        else patched = whole;
    }
    if (!ok) {
        // never hand the game a closed asset: reopen the real one
        if (gOrigAssetClose) gOrigAssetClose(real);
        return gOrigAssetOpen ? gOrigAssetOpen(mgr, path, mode) : nullptr;
    }
    if (gOrigAssetClose) gOrigAssetClose(real);
    VirtualAsset *va = new VirtualAsset();
    va->data = std::move(patched);
    {
        std::lock_guard<std::mutex> lk(gAssetMutex);
        gVASet.insert(va);
    }
    gVAActive.store(1);
    gAssetPatched++;
    return va;
}
static int asset_read_detour(void *a, void *buf, size_t cnt) {
    VirtualAsset *v = as_va(a);
    if (!v) return gOrigAssetRead ? gOrigAssetRead(a, buf, cnt) : -1;
    size_t n = std::min(cnt, v->data.size() - v->pos);
    memcpy(buf, v->data.data() + v->pos, n);
    v->pos += n;
    return (int)n;
}
static int asset_len_detour(void *a) {
    VirtualAsset *v = as_va(a);
    return v ? (int)v->data.size() : (gOrigAssetLen ? gOrigAssetLen(a) : 0);
}
static int64_t asset_len64_detour(void *a) {
    VirtualAsset *v = as_va(a);
    return v ? (int64_t)v->data.size() : (gOrigAssetLen64 ? gOrigAssetLen64(a) : 0);
}
static int64_t asset_seek64_detour(void *a, int64_t off, int whence) {
    VirtualAsset *v = as_va(a);
    if (!v) return gOrigAssetSeek64 ? gOrigAssetSeek64(a, off, whence) : -1;
    int64_t target = off;
    if (whence == SEEK_CUR) target = (int64_t)v->pos + off;
    else if (whence == SEEK_END) target = (int64_t)v->data.size() + off;
    if (target < 0) target = 0;
    if (target > (int64_t)v->data.size()) target = (int64_t)v->data.size();
    v->pos = (size_t)target;
    return target;
}
static void asset_close_detour(void *a) {
    VirtualAsset *v = as_va(a);
    if (v) {
        {
            std::lock_guard<std::mutex> lk(gAssetMutex);
            gVASet.erase(v);
            if (gVASet.empty()) gVAActive.store(0);
        }
        delete v;
        return;
    }
    if (gOrigAssetClose) gOrigAssetClose(a);
}

static void cmd_asset(const std::string &cmd) {
    if (cmd.rfind("asset_put ", 0) == 0) {
        size_t p = cmd.find(' ', 10);
        if (p == std::string::npos) {
            gReply = "{\"ok\":false,\"error\":\"usage: asset_put PATH BASE64|@FILE\"}"; return;
        }
        std::string path = cmd.substr(10, p - 10), payload = cmd.substr(p + 1);
        std::vector<uint8_t> data;
        if (!payload.empty() && payload[0] == '@') {
            FILE *f = fopen(payload.c_str() + 1, "rb");
            if (!f) { gReply = "{\"ok\":false,\"error\":\"file not readable\"}"; return; }
            fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
            if (n < 0 || n > (64 << 20)) { fclose(f); gReply = "{\"ok\":false,\"error\":\"file too large\"}"; return; }
            data.resize((size_t)n);
            if (n && fread(data.data(), 1, (size_t)n, f) != (size_t)n) {
                fclose(f); gReply = "{\"ok\":false,\"error\":\"short read\"}"; return;
            }
            fclose(f);
        } else b64_decode(payload, data);
        {
            std::lock_guard<std::mutex> lk(gAssetMutex);
            gAssetOverlay[path] = std::move(data);
        }
        char b[256];
        snprintf(b, sizeof(b), "{\"ok\":true,\"path\":\"%s\",\"entries\":%zu}",
                 json_escape(path).c_str(), gAssetOverlay.size());
        gReply = b; return;
    }
    if (cmd.rfind("asset_remove ", 0) == 0) {
        std::string path = cmd.substr(13);
        bool removed;
        { std::lock_guard<std::mutex> lk(gAssetMutex); removed = gAssetOverlay.erase(path) > 0; }
        gReply = std::string("{\"ok\":true,\"removed\":") + (removed ? "true" : "false") + "}";
        return;
    }
    if (cmd.rfind("asset_list", 0) == 0) {
        std::string out = "{\"ok\":true,\"assets\":[";
        { std::lock_guard<std::mutex> lk(gAssetMutex);
          bool first = true;
          for (auto &kv : gAssetOverlay) {
              if (!first) out += ',';
              char b[512];
              snprintf(b, sizeof(b), "{\"path\":\"%s\",\"bytes\":%zu}",
                       json_escape(kv.first).c_str(), kv.second.size());
              out += b; first = false;
          } }
        out += "],\"hits\":" + std::to_string(gAssetHits.load()) +
               ",\"patched\":" + std::to_string(gAssetPatched.load()) + "}";
        gReply = out; return;
    }
    if (cmd.rfind("asset_clear", 0) == 0) {
        { std::lock_guard<std::mutex> lk(gAssetMutex); gAssetOverlay.clear(); }
        gReply = "{\"ok\":true,\"cleared\":true}"; return;
    }
    gReply = "{\"ok\":false,\"error\":\"unknown asset command\"}";
}

static void *item_block(void *item) {
    if (!item || !gBase) return nullptr;
    void *b = ((void *(*)(void *))(gBase + FORGE_ITEM_GET_BLOCK_RVA))(item);
    return lib_data_ptr((uintptr_t)b) ? b : nullptr;
}
static void cmd_inspect_live(const std::string &cmd, const char *kind) {
    char name[256] = {0};
    if (sscanf(cmd.c_str(), "%*s %255s", name) != 1) {
        gReply = "{\"ok\":false,\"error\":\"usage: inspect NAME\"}"; return;
    }
    if (!strcmp(kind, "block")) {
        void *blk = lookup_block(name);
        if (!blk) { gReply = "{\"ok\":false,\"error\":\"live BlockTypeRegistry lookup failed\","
                             "\"block_reg\":\"0x" + std::to_string((unsigned long long)gBlockReg.load()) + "\"}";
                    // decimal fallback replaced below by hex formatter
                    char b[256]; snprintf(b, sizeof(b),
                        "{\"ok\":false,\"error\":\"live BlockTypeRegistry lookup failed\","
                        "\"block_reg\":\"0x%llx\"}", (unsigned long long)gBlockReg.load());
                    gReply = b; return; }
        uintptr_t v = *(uintptr_t *)blk;
        uint16_t id = 0; memcpy(&id, (char *)blk + 0x14e, 2);
        uintptr_t loot = 0; memcpy(&loot, (char *)blk + 0x2e0, 8);
        char b[1024];
        snprintf(b, sizeof(b),
            "{\"ok\":true,\"kind\":\"BlockLegacy\",\"name\":\"%s\","
            "\"ptr\":\"0x%llx\",\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\","
            "\"block_id\":%u,\"loot_ptr\":\"0x%llx\",\"hex\":\"%s\"}",
            name, (unsigned long long)blk, (unsigned long long)v,
            (unsigned long long)(v - gBase), (unsigned)id,
            (unsigned long long)loot, hexdump(blk, 64).c_str());
        gReply = b; return;
    }
    if (!strcmp(kind, "item")) {
        int id = -1;
        void *item = lookup_item(name, &id);
        if (!item) {
            char e[512];
            snprintf(e, sizeof(e),
                "{\"ok\":false,\"error\":\"live ItemRegistry lookup failed\","
                "\"item_reg\":\"0x%llx\",\"counter\":\"0x%llx\","
                "\"raw\":\"0x%llx\",\"raw_vt\":\"0x%llx\"}",
                (unsigned long long)gCapItem,
                (unsigned long long)gItemDbgCounter.load(),
                (unsigned long long)gItemDbgPtr.load(),
                (unsigned long long)gItemDbgVt.load());
            gReply = e; return;
        }
        void *blk = item_block(item);
        void *blk138 = nullptr;
        if (in_maps((uintptr_t)item + 0x138, 8, "r", nullptr))
            blk138 = *(void **)((char *)item + 0x138);
        uintptr_t v = *(uintptr_t *)item;
        char b[1400];
        snprintf(b, sizeof(b),
            "{\"ok\":true,\"kind\":\"Item\",\"name\":\"%s\","
            "\"ptr\":\"0x%llx\",\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\","
            "\"item_id\":%d,\"block_ptr\":\"0x%llx\",\"block_138\":\"0x%llx\",\"hex\":\"%s\"}",
            name, (unsigned long long)item, (unsigned long long)v,
            (unsigned long long)(v - gBase), id,
            (unsigned long long)blk, (unsigned long long)blk138,
            hexdump(item, 96).c_str());
        gReply = b; return;
    }
    if (!strcmp(kind, "graphics")) {
        /* Verified WTMB 1.26.66.1 (0xab059dc/0xab05b14..0xab05bbc):
         *   0x14094fd8 = std::vector<BlockGraphics*>::begin, +8 = end.
         *   BlockGraphics: +0x00 vtable, +0x08 Block* (default permutation),
         *   +0x10 int mBlockShape, +0x18 u16, +0x1a u8, +0x1b std::string,
         *   +0x38 flags, size 0x78. Block+0x68 = BlockLegacy*.
         *   BlockLegacy+0xc8 = HashedString name. Read-only walk. */
        gMapsCache = read_maps();
        uintptr_t V = gBase ? gBase + 0x14094fd8ULL : 0;
        void **begin = nullptr, **end = nullptr;
        size_t count = 0;
        if (V && cached_ok(V, 24, "r")) {
            begin = *(void ***)V; end = *(void ***)(V + 8);
            if (begin && end && end >= begin && (uintptr_t)(end - begin) <= 0x400000)
                count = (size_t)(end - begin);
            else begin = nullptr;
        }
        if (!strcmp(name, "*")) {
            std::string out = "{\"ok\":true,\"kind\":\"BlockGraphicsList\",\"count\":" +
                              std::to_string(count) + ",\"entries\":[";
            int shown = 0;
            for (size_t i = 0; begin && i < count && shown < 12; i++) {
                void *g = begin[i];
                if (!cached_ok((uintptr_t)g, 0x78, "r")) continue;
                void *perm = *(void **)((char *)g + 8);
                if (!cached_ok((uintptr_t)perm, 0x70, "r")) continue;
                void *leg = *(void **)((char *)perm + 0x68);
                if (!cached_ok((uintptr_t)leg, 0xd0, "r")) continue;
                std::string nm = hashed_name((uintptr_t)leg + 0xc8);
                if (shown++) out += ',';
                char b[320];
                snprintf(b, sizeof(b),
                    "{\"i\":%zu,\"g\":\"0x%llx\",\"leg\":\"0x%llx\",\"name\":\"%s\"}",
                    i, (unsigned long long)g, (unsigned long long)leg,
                    json_escape(nm).c_str());
                out += b;
            }
            out += "]}";
            gReply = out; return;
        }
        for (size_t i = 0; begin && i < count; i++) {
            void *g = begin[i];
            if (!cached_ok((uintptr_t)g, 0x78, "r")) continue;
            void *perm = *(void **)((char *)g + 8);
            if (!cached_ok((uintptr_t)perm, 0x70, "r")) continue;
            void *leg = *(void **)((char *)perm + 0x68);
            if (!cached_ok((uintptr_t)leg, 0xd0, "r")) continue;
            if (hashed_name((uintptr_t)leg + 0xc8) != name) continue;
            uintptr_t vt = *(uintptr_t *)g;
            int shape = *(int *)((char *)g + 0x10);
            unsigned u18 = *(unsigned *)((char *)g + 0x18);
            unsigned u1a = *(unsigned char *)((char *)g + 0x1a);
            unsigned u38 = *(unsigned *)((char *)g + 0x38);
            char b[2048];
            snprintf(b, sizeof(b),
                "{\"ok\":true,\"kind\":\"BlockGraphics\",\"name\":\"%s\","
                "\"ptr\":\"0x%llx\",\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\","
                "\"index\":%zu,\"count\":%zu,\"block_ptr\":\"0x%llx\","
                "\"block_legacy\":\"0x%llx\",\"mblock_shape\":%d,"
                "\"u18\":%u,\"u1a\":%u,\"flags38\":%u,\"hex\":\"%s\"}",
                name, (unsigned long long)g, (unsigned long long)vt,
                (unsigned long long)(vt - gBase), i, count,
                (unsigned long long)perm, (unsigned long long)leg, shape,
                u18, u1a, u38, hexdump(g, 0x78).c_str());
            gReply = b; return;
        }
        char b[512];
        snprintf(b, sizeof(b),
            "{\"ok\":false,\"kind\":\"BlockGraphics\",\"name\":\"%s\","
            "\"error\":\"not found in live 0x14094fd8 vector\","
            "\"vector\":\"0x%llx\",\"begin\":\"0x%llx\",\"end\":\"0x%llx\","
            "\"count\":%zu}", name, (unsigned long long)V,
            (unsigned long long)begin, (unsigned long long)end, count);
        gReply = b; return;
    }
    gReply = "{\"ok\":false,\"error\":\"unknown inspector\"}";
}
static void cmd_diff_structs(const std::string &cmd) {
    unsigned long long pa = 0, pb = 0, pc = 0; int len = 64;
    char la[256] = "", lb[256] = "", lc[256] = "";
    int n = sscanf(cmd.c_str(), "diff_structs %llx %llx %llx %d",
                   &pa, &pb, &pc, &len);
    if (n < 3) {
        int k = sscanf(cmd.c_str(), "diff_structs %255s %255s %255s %d",
                       la, lb, lc, &len);
        if (k < 3) {
            gReply = "{\"ok\":false,\"error\":\"usage: diff_structs A B C [len] "
                     "(addresses or block names)\"}"; return;
        }
        void *A = lookup_block(la), *B = lookup_block(lb), *C = lookup_block(lc);
        if (!A || !B || !C) {
            char e[512];
            snprintf(e, sizeof(e),
                "{\"ok\":false,\"error\":\"block lookup failed\","
                "\"a\":\"%s\",\"b\":\"%s\",\"c\":\"%s\","
                "\"pa\":\"0x%llx\",\"pb\":\"0x%llx\",\"pc\":\"0x%llx\"}",
                la, lb, lc, (unsigned long long)A, (unsigned long long)B,
                (unsigned long long)C);
            gReply = e; return;
        }
        pa = (uintptr_t)A; pb = (uintptr_t)B; pc = (uintptr_t)C;
    }
    if (len <= 0 || len > 4096) len = 64;
    if (!in_maps((uintptr_t)pa, len, "r", nullptr) ||
        !in_maps((uintptr_t)pb, len, "r", nullptr) ||
        !in_maps((uintptr_t)pc, len, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"unreadable VMA\"}"; return;
    }
    char hp[64];
    snprintf(hp, sizeof(hp), "0x%llx", pa);
    std::string out = "{\"ok\":true,\"len\":" + std::to_string(len) +
        ",\"a\":\"" + hp + "\",\"diffs\":[";
    unsigned char *A = (unsigned char *)pa, *B = (unsigned char *)pb, *C = (unsigned char *)pc;
    bool first = true; int ndiff = 0;
    for (int i = 0; i < len; i++) {
        if (C[i] == B[i] && A[i] != B[i]) {
            if (!first) out += ',';
            char b[64]; snprintf(b, sizeof(b),
                "{\"off\":%d,\"a\":%u,\"b\":%u,\"c\":%u}", i, A[i], B[i], C[i]);
            out += b; first = false; ndiff++;
        }
    }
    out += "],\"count\":" + std::to_string(ndiff) + "}"; gReply = out;
}

/* ---- Chest / container capture (RTTI-resolved vtables, no guessing) ----
 * 0x907b8b4 is the open-container factory: it returns
 * std::shared_ptr<ChestContainerManagerModel> via sret {object, control}.
 * Vtables resolved offline from the library's own RTTI/RELA data:
 *   ChestBlockActor          0x13e364d8 0x13e3c920 0x13e43238
 *                            0x13e43550 0x13e43638 0x13e436c8
 *   ChestContainerManagerModel 0x137e9a90
 *   FillingContainer         0x13d22968 0x13d22998 0x13d23178
 *                            0x13d44170 0x13e36828
 */
static constexpr uintptr_t kChestActorVts[] =
    {0x13e364d8, 0x13e3c920, 0x13e43238, 0x13e43550, 0x13e43638, 0x13e436c8};
static constexpr uintptr_t kChestModelVts[] = {0x137e9a90};
static constexpr uintptr_t kFillingVts[] =
    {0x13d22968, 0x13d22998, 0x13d23178, 0x13d44170, 0x13e36828};
template <size_t N>
static bool vptr_in(uintptr_t obj, const uintptr_t (&vts)[N], uintptr_t *outVt) {
    if (!obj || !in_maps(obj, 8, "r", nullptr)) return false;
    uintptr_t vt = *(uintptr_t *)obj;
    if (!in_maps(vt, 8, "r", "mc")) return false;
    for (size_t i = 0; i < N; i++)
        if (vt == gBase + vts[i]) { if (outVt) *outVt = vt; return true; }
    return false;
}
static std::atomic<uintptr_t> gChestModel{0}, gChestModelCtrl{0}, gChestArg{0};
static void *gOrigChestFactory = nullptr;
static void OnChestFactory(void *sret, void *a1, uint64_t b2, uint64_t b3,
                           uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    if (gOrigChestFactory)
        ((void (*)(void *, void *, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t))gOrigChestFactory)(sret, a1, b2, b3, b4, b5, b6, b7);
    uintptr_t obj = sret && in_maps((uintptr_t)sret, 16, "r", nullptr) ? *(uintptr_t *)sret : 0;
    uintptr_t ctrl = sret && in_maps((uintptr_t)sret, 16, "r", nullptr) ? *(uintptr_t *)((char *)sret + 8) : 0;
    gChestModel.store(obj); gChestModelCtrl.store(ctrl); gChestArg.store((uintptr_t)a1);
}
/* Walk a region for an aligned pointer whose vptr is one of `vts`. */
template <size_t N>
static uintptr_t find_vptr_obj(uintptr_t base, size_t span, const uintptr_t (&vts)[N],
                              size_t *outOff, uintptr_t *outVt) {
    for (size_t off = 0; off + 8 <= span; off += 8) {
        if (!in_maps(base + off, 8, "r", nullptr)) break;
        uintptr_t v = *(uintptr_t *)(base + off), vt = 0;
        if (vptr_in(v, vts, &vt)) {
            if (outOff) *outOff = off;
            if (outVt) *outVt = vt;
            return v;
        }
    }
    return 0;
}
static uintptr_t resolve_chest_actor(size_t *outOff, uintptr_t *outVt, uintptr_t *outModel) {
    uintptr_t model = gChestModel.load();
    if (outModel) *outModel = model;
    if (!model || !in_maps(model, 8, "r", nullptr)) return 0;
    return find_vptr_obj(model, 0x300, kChestActorVts, outOff, outVt);
}
static void cmd_inspect_block_actor() {
    size_t off = 0; uintptr_t vt = 0, model = 0;
    uintptr_t actor = resolve_chest_actor(&off, &vt, &model);
    if (!actor) {
        char b[512];
        snprintf(b, sizeof(b),
            "{\"ok\":false,\"error\":\"no live ChestBlockActor captured yet\","
            "\"container_model\":\"0x%llx\",\"hint\":\"open a placed chest once\"}",
            (unsigned long long)model);
        gReply = b; return;
    }
    char b[1200];
    uintptr_t mvt = (model && in_maps(model, 8, "r", nullptr)) ? *(uintptr_t *)model : 0;
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"kind\":\"ChestBlockActor\",\"ptr\":\"0x%llx\","
        "\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\",\"model\":\"0x%llx\","
        "\"model_vptr\":\"0x%llx\",\"model_ctrl\":\"0x%llx\","
        "\"model_off\":%zu,\"arg\":\"0x%llx\","
        "\"hex\":\"%s\"}",
        (unsigned long long)actor, (unsigned long long)vt,
        (unsigned long long)(vt - gBase), (unsigned long long)model,
        (unsigned long long)mvt, (unsigned long long)gChestModelCtrl.load(), off,
        (unsigned long long)gChestArg.load(), hexdump((void *)actor, 0x100).c_str());
    gReply = b;
}
static void cmd_inspect_container() {
    size_t aoff = 0; uintptr_t avt = 0, model = 0;
    uintptr_t actor = resolve_chest_actor(&aoff, &avt, &model);
    if (!actor) { gReply = "{\"ok\":false,\"error\":\"no ChestBlockActor captured\"}"; return; }
    size_t coff = 0; uintptr_t cvt = 0;
    uintptr_t container = find_vptr_obj(actor, 0x600, kFillingVts, &coff, &cvt);
    if (!container) { gReply = "{\"ok\":false,\"error\":\"no FillingContainer in actor\"}"; return; }
    // Locate the mItems std::vector header: {begin,end,cap} with cap-begin =
    // 27 * sizeof(ItemStack) (chest capacity is exactly 27 slots).
    size_t hoff = 0, stride = 0, count = 0, capacity = 0;
    uintptr_t hb = 0, he = 0, hc = 0;
    for (size_t off = 0; off + 24 <= 0x400; off += 8) {
        if (!in_maps(container + off, 24, "r", nullptr)) break;
        uintptr_t vb = *(uintptr_t *)(container + off);
        uintptr_t ve = *(uintptr_t *)(container + off + 8);
        uintptr_t vc = *(uintptr_t *)(container + off + 16);
        if (!vb || !vc || vb > ve || ve > vc) continue;
        if (!in_maps(vb, 8, "r", nullptr) || !in_maps(vc - 8, 8, "r", nullptr)) continue;
        uintptr_t span = vc - vb;
        if (!span || span % 27) continue;
        uintptr_t st = span / 27;
        if (st < 8 || st > 512 || (st % 8)) continue;
        if ((ve - vb) % st) continue;
        hoff = off; stride = st; capacity = 27; count = (ve - vb) / st;
        hb = vb; he = ve; hc = vc; break;
    }
    char b[1200];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"kind\":\"ChestContainer\",\"actor\":\"0x%llx\","
        "\"container\":\"0x%llx\",\"container_vptr\":\"0x%llx\","
        "\"container_vtable_rva\":\"0x%llx\",\"container_off\":%zu,"
        "\"model\":\"0x%llx\",\"size\":%zu,\"item_stride\":%zu,"
        "\"mItems_off\":%zu,\"mItems_begin\":\"0x%llx\",\"mItems_end\":\"0x%llx\","
        "\"mItems_cap\":\"0x%llx\",\"items\":%zu}",
        (unsigned long long)actor, (unsigned long long)container,
        (unsigned long long)cvt, (unsigned long long)(cvt - gBase), coff,
        (unsigned long long)model, capacity, stride, hoff,
        (unsigned long long)hb, (unsigned long long)he, (unsigned long long)hc, count);
    gReply = b;
}

static void cmd_lookup_probe(const std::string &cmd) {
    char name[256] = {0};
    if (sscanf(cmd.c_str(), "lookup_probe %255s", name) != 1) {
        gReply = "{\"ok\":false,\"error\":\"usage: lookup_probe NAME\"}"; return;
    }
    void *reg = (void *)gCapLookup;
    using BL1 = void *(*)(void *, const char *, int, int);
    using BL2 = void *(*)(void *, void *, int, int, int);
    void *r1 = reg && gBase ? ((BL1)(gBase + FORGE_BLOCK_LOOKUP_RVA))(reg, name, 0, 0) : nullptr;
    alignas(16) unsigned char sbuf[64] = {0}, hsbuf[64] = {0};
    using MakeStr = void (*)(void *, const char *, size_t);
    using HashCtor = void (*)(void *, const void *);
    using HashGetStr = void *(*)(void *);
    if (gBase) {
        ((MakeStr)(gBase + 0x135d4c30))((void *)sbuf, name, strlen(name));
        ((HashCtor)(gBase + 0x134ef2c4))((void *)hsbuf, (void *)sbuf);
    }
    void *hs = gBase ? ((HashGetStr)(gBase + 0x134ef5bc))((void *)hsbuf) : nullptr;
    void *r2 = reg && gBase ? ((BL2)(gBase + FORGE_BLOCK_LOOKUP_RVA))(reg, hsbuf, 0,0,0) : nullptr;
    void *r3 = reg && gBase && hs ? ((BL2)(gBase + FORGE_BLOCK_LOOKUP_RVA))(reg, hs, 0,0,0) : nullptr;
    char b[512];
    snprintf(b, sizeof(b),
        "{\"ok\":true,\"reg\":\"0x%llx\",\"char\":\"0x%llx\","
        "\"hashed\":\"0x%llx\",\"inner\":\"0x%llx\",\"hs\":\"0x%llx\"}",
        (unsigned long long)reg, (unsigned long long)r1,
        (unsigned long long)r2, (unsigned long long)r3,
        (unsigned long long)hs);
    gReply = b;
}

static void handle_command(const std::string &cmd) {
    if (cmd.rfind("discover", 0) == 0) {
        char b[512];
        snprintf(b, sizeof(b),
            "{\"ok\":true,\"client_instance\":\"0x%llx\","
            "\"block_reg\":\"0x%llx\",\"item_reg\":\"0x%llx\","
            "\"graphics_mgr\":\"0x%llx\",\"screen_name\":\"%s\"}",
            (unsigned long long)gHudThis.load(), (unsigned long long)gCapBlock,
            (unsigned long long)gCapItem, (unsigned long long)gCapGraphics,
            "active-screen");
        gReply = b; return;
    }
    if (cmd.rfind("state", 0) == 0) {
        char b[512];
        snprintf(b, sizeof(b),
            "{\"ok\":true,\"build_id\":\"%s\",\"base\":\"0x%llx\","
            "\"tick_hits\":%llu,\"hud_hits\":%llu,\"commands\":%llu,"
            "\"faults\":%d,\"tick_this\":\"0x%llx\",\"hud_this\":\"0x%llx\","
            "\"block_reg\":\"0x%llx\",\"item_reg\":\"0x%llx\","
            "\"graphics_mgr\":\"0x%llx\"}",
            FORGE_BUILD_ID, (unsigned long long)gBase,
            (unsigned long long)gTickHits.load(), (unsigned long long)gHudHits.load(),
            (unsigned long long)gCmds.load(), gFaultCount.load(),
            (unsigned long long)gTickThis.load(), (unsigned long long)gHudThis.load(),
            (unsigned long long)gCapLookup, (unsigned long long)gCapItem,
            (unsigned long long)gCapGraphics);
        gReply = b; return;
    }
    if (cmd.rfind("faults", 0) == 0) {
        gReply = gFault.valid ? fault_json() : "{\"ok\":true,\"fault_caught\":false}";
        return;
    }
    if (cmd.rfind("clear_faults", 0) == 0) {
        gFault = Fault(); gFaultCount.store(0);
        for (auto &q : gQuarantine) q[0] = 0;
        gReply = "{\"ok\":true}"; return;
    }
    if (cmd.rfind("fault_test", 0) == 0) {
        volatile int *bad = (volatile int *)0;
        *bad = 1234;  // guarded: must be caught, never kill Minecraft
        gReply = "{\"ok\":true,\"fault_caught\":false}";
        return;
    }
    if (cmd.rfind("mem_maps", 0) == 0) {
        gMapsCache = read_maps();
        std::string out = "{\"ok\":true,\"maps\":[";
        for (size_t i = 0; i < gMapsCache.size() && i < 64; i++) {
            if (i) out += ',';
            char b[256];
            snprintf(b, sizeof(b),
                "{\"lo\":\"0x%llx\",\"hi\":\"0x%llx\",\"perms\":\"%s\","
                "\"path\":\"%s\"}",
                (unsigned long long)gMapsCache[i].lo,
                (unsigned long long)gMapsCache[i].hi,
                gMapsCache[i].perms.c_str(),
                json_escape(gMapsCache[i].path).c_str());
            out += b;
        }
        out += "],\"";
        out.erase(out.size() - 2);
        out += ",\"count\":" + std::to_string(gMapsCache.size()) + "}";
        gReply = out;
        return;
    }
    if (cmd.rfind("mem_read ", 0) == 0) return cmd_mem_read(cmd);
    if (cmd.rfind("mem_write ", 0) == 0) return cmd_mem_write(cmd);
    if (cmd.rfind("mem_search ", 0) == 0) return cmd_mem_search(cmd);
    if (cmd.rfind("mem_ptr_chain ", 0) == 0) return cmd_mem_ptr_chain(cmd);
    if (cmd.rfind("lookup_probe ", 0) == 0) return cmd_lookup_probe(cmd);
    if (cmd.rfind("inspect_block_actor", 0) == 0) return cmd_inspect_block_actor();
    if (cmd.rfind("inspect_container", 0) == 0) return cmd_inspect_container();
    if (cmd.rfind("inspect_block ", 0) == 0) {
        cmd_inspect_live(cmd, "block");
        if (strstr(gReply.c_str(), "\"ok\":true")) return;
        return cmd_inspect_block(cmd);
    }
    if (cmd.rfind("inspect_item ", 0) == 0) return cmd_inspect_live(cmd, "item");
    if (cmd.rfind("inspect_graphics ", 0) == 0) return cmd_inspect_live(cmd, "graphics");
    if (cmd.rfind("diff_structs ", 0) == 0) return cmd_diff_structs(cmd);
    if (cmd.rfind("control ", 0) == 0) return cmd_control(cmd);
    if (cmd.rfind("cmd ", 0) == 0) return cmd_slash(cmd);
    if (cmd.rfind("move ", 0) == 0) return cmd_move(cmd);
    if (cmd.rfind("look_at ", 0) == 0) return cmd_look_at(cmd);
    if (cmd.rfind("look ", 0) == 0) return cmd_look(cmd);
    if (cmd.rfind("chat_test", 0) == 0) {
        uintptr_t gui = resolveGuiData();
        uintptr_t b80 = (gui && in_maps(gui + 0xb80, 8, "r", nullptr))
                            ? *(uintptr_t *)(gui + 0xb80) : 0;
        char b[384];
        snprintf(b, sizeof(b),
                 "{\"ok\":true,\"gui\":\"0x%llx\",\"b80\":\"0x%llx\"}",
                 (unsigned long long)gui, (unsigned long long)b80);
        gReply = b;
        {
            int tt = 4;
            int tv = 0;
            if (sscanf(cmd.c_str(), "chat_test %d", &tv) == 1) tt = tv;
            std::string msg = std::string("\xC2\xA7" "d[Baritone]\xC2\xA7" "r VANILLA-TYPE-" + std::to_string(tt));
            std::lock_guard<std::mutex> lk(gChatOutMutex);
            gChatOutQueue.push_back({msg, tt});
        }
        return;
    }
    if (cmd.rfind("overlay_world", 0) == 0) {
        gEndFrameDraw.store(cmd.find('1') != std::string::npos);
        gReply = std::string("{\"ok\":true,\"world_draw\":") +
                 (gEndFrameDraw.load() ? "true" : "false") + "}";
        return;
    }
    if (cmd.rfind("tp ", 0) == 0) return cmd_tp(cmd);
    if (cmd.rfind("asset_", 0) == 0) return cmd_asset(cmd);
    if (cmd.rfind("world_enter ", 0) == 0) return cmd_world_enter(cmd);
    if (cmd.rfind("world_exit_touch", 0) == 0) return cmd_world_exit_touch(cmd);
    if (cmd.rfind("world_exit", 0) == 0) return cmd_world_exit_native(cmd);
    if (cmd.rfind("ci_state", 0) == 0) return cmd_ci_state();
    if (cmd.rfind("lp_state", 0) == 0) return cmd_lp_state();
    if (cmd.rfind("block_at ", 0) == 0) return cmd_block_at(cmd);
    if (cmd.rfind("scan_blocks", 0) == 0) return cmd_scan_blocks(cmd);
    if (cmd.rfind("lp_dump", 0) == 0) return cmd_lp_dump(cmd);
    if (cmd.rfind("input_probe", 0) == 0) return cmd_input_probe(cmd);
    if (cmd.rfind("lp_break ", 0) == 0) return cmd_lp_break(cmd);
    if (cmd.rfind("baritone_cmd ", 0) == 0) {
        cmd_baritone(cmd.substr(13));
        return;
    }
    if (cmd.rfind("lp_look_slew ", 0) == 0) {
        float yy = 0, pp = 0;
        sscanf(cmd.c_str(), "lp_look_slew %f %f", &yy, &pp);
        slew_look(yy, pp);
        char bb[192];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"target_yaw\":%.3f}", yy);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_look_native ", 0) == 0) {
        float yv = 0, pv = 0;
        sscanf(cmd.c_str(), "lp_look_native %f %f", &yv, &pv);
        gNativeYaw.store(yv); gNativePitch.store(pv); gNativeLook.store(true);
        char bb[256];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"yaw\":%.4f,\"pitch\":%.4f}", yv, pv);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_look_native_stop", 0) == 0) {
        gNativeLook.store(false);
        gReply = "{\"ok\":true}"; return;
    }
    if (cmd.rfind("lp_native_move ", 0) == 0) {
        int which = 0; float fwd = 0, str = 0; int jmp = 0;
        unsigned offF = 24, offS = 20, offJ = 16;
        sscanf(cmd.c_str(), "lp_native_move %d %f %f %d %u %u %u", &which, &fwd, &str, &jmp, &offF, &offS, &offJ);
        gNativeOffJ.store(offJ);
        (void)which;
        gNativeOffF.store(offF); gNativeOffS.store(offS);
        gNativeFwd.store(fwd); gNativeStrafe.store(str); gNativeJump.store(jmp != 0);
        if (jmp) gNativeJumpUntilMs.store(mono_ms() + 100000000ULL);
        gNativeMove.store(true);
        char pb2[64]; read_pos(pb2, sizeof(pb2));
        char bb[320];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"offF\":%u,\"offS\":%u,\"pos_before\":%s}",
                 offF, offS, pb2);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_native_move_stop", 0) == 0) {
        gNativeMove.store(false);
        uintptr_t el = 0;
        if (ecs_elem(kMoveInputVt, 100, el) && in_maps(el, 100, "rw", nullptr)) {
            *(float *)(el + gNativeOffF.load()) = 0.0f;
            *(float *)(el + gNativeOffS.load()) = 0.0f;
            *(unsigned char *)(el + gNativeOffJ.load()) &= (unsigned char)~0x01;
        }
        char pb2[64]; read_pos(pb2, sizeof(pb2));
        char bb[256];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"pos_after\":%s}", pb2);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_pos ", 0) == 0) {
        float px=0, py=0, pz=0;
        sscanf(cmd.c_str(), "lp_pos %f %f %f", &px, &py, &pz);
        uintptr_t el = 0;
        bool ok = ecs_elem(kStateVectorVt, 36, el) && in_maps(el, 36, "rw", nullptr);
        if (ok) {
            float v[9]; memcpy(v, (void *)el, 36);
            v[0]=px; v[1]=py; v[2]=pz;
            v[3]=px; v[4]=py; v[5]=pz;
            v[6]=0; v[7]=0; v[8]=0;
            memcpy((void *)el, v, 36);
        }
        char bb[256];
        snprintf(bb, sizeof(bb), "{\"ok\":%s,\"pos\":[%.2f,%.2f,%.2f],\"elem\":\"0x%llx\"}",
                 ok ? "true" : "false", px, py, pz, (unsigned long long)el);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_vel ", 0) == 0) {
        float vx=0, vy=0, vz=0;
        sscanf(cmd.c_str(), "lp_vel %f %f %f", &vx, &vy, &vz);
        gVelX.store(vx); gVelY.store(vy); gVelZ.store(vz);
        gVelUntilMs.store(mono_ms() + 3600000ULL); gVelActive.store(true);
        char pb2[64]; read_pos(pb2, sizeof(pb2));
        char bb[256];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"vel\":[%g,%g,%g],\"pos_before\":%s}", vx, vy, vz, pb2);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_jump", 0) == 0) {
        char pb2[64]; read_pos(pb2, sizeof(pb2));
        jump_pulse();
        char bb[256];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"pos_before\":%s}", pb2);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_vel_stop", 0) == 0) {
        gVelActive.store(false);
        char pb2[64]; read_pos(pb2, sizeof(pb2));
        char bb[256];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"pos_after\":%s}", pb2);
        gReply = bb; return;
    }
    if (cmd.rfind("lp_inv", 0) == 0) {
        uintptr_t begin = inventory_begin();
        int sel = hotbar_selected();
        std::string out = "{\"ok\":true,\"selected\":";
        out += std::to_string(sel);
        out += ",\"slots\":[";
        bool first = true;
        if (begin) {
            for (int slot = 0; slot < 36; slot++) {
                uintptr_t stack = begin + (uintptr_t)slot * 152;
                if (!in_maps(stack, 0x28, "r", nullptr)) continue;
                uintptr_t item = *(uintptr_t *)(stack + 8);
                uintptr_t blk = *(uintptr_t *)(stack + 0x18);
                if (!item && !blk) continue;
                unsigned char cnt = *(unsigned char *)(stack + 0x22);
                std::string nm = stack_item_name(stack);
                char buf[384];
                snprintf(buf, sizeof(buf),
                    "%s{\"slot\":%d,\"name\":\"%s\",\"count\":%u,\"selected\":%s}",
                    first ? "" : ",", slot, jsonEscape(nm).c_str(), cnt,
                    slot == sel ? "true" : "false");
                first = false;
                out += buf;
            }
        }
        out += "]}";
        gReply = out; return;
    }
    if (cmd.rfind("lp_select ", 0) == 0) {
        int slot = 0;
        sscanf(cmd.c_str(), "lp_select %d", &slot);
        bool ok = select_hotbar_slot(slot);
        char bb[192];
        snprintf(bb, sizeof(bb), "{\"ok\":%s,\"selected\":%d}", ok ? "true" : "false", hotbar_selected());
        gReply = bb; return;
    }
    if (cmd.rfind("lp_probe", 0) == 0) {
        int on = 1;
        sscanf(cmd.c_str(), "lp_probe %d", &on);
        gProbeEnabled.store(on != 0);
        char bb[192];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"probe\":%s,\"block\":[%d,%d,%d]}",
                 on ? "true" : "false", gProbeX.load(), gProbeY.load(), gProbeZ.load());
        gReply = bb; return;
    }
    if (cmd.rfind("bs_probe", 0) == 0) return cmd_bs_probe();
    if (cmd.rfind("lp_rot", 0) == 0) return cmd_lp_rot();
    if (cmd.rfind("lp_look2 ", 0) == 0) return cmd_lp_look2(cmd);
    if (cmd.rfind("lp_move_touch", 0) == 0) return cmd_lp_move_touch(cmd);
    if (cmd.rfind("lp_look ", 0) == 0) return cmd_lp_look(cmd);
    if (cmd.rfind("lp_move_start", 0) == 0) return cmd_lp_move_start(cmd);
    if (cmd.rfind("lp_move_stop", 0) == 0) return cmd_lp_move_stop();
    if (cmd.rfind("lp_sprint", 0) == 0) return cmd_lp_sprint(cmd);
    if (cmd.rfind("chat_send ", 0) == 0) {
        std::string msgText = cmd.substr(10);
        uintptr_t chatObj = 0;
        {
            auto vtOf2 = [](uintptr_t p) -> uintptr_t {
                return (p && in_maps(p, 8, "r", nullptr)) ? *(uintptr_t *)p : 0;
            };
            uintptr_t t0 = gTickThis.load(), h0 = gHudThis.load();
            if (vtOf2(t0) == gBase + 0x138c1fb0 || vtOf2(t0) == gBase + 0x138c2170)
                chatObj = t0;
            else if (vtOf2(h0) == gBase + 0x138c1fb0 || vtOf2(h0) == gBase + 0x138c2170)
                chatObj = h0;
        }
        uintptr_t self2 = 0;
        if (chatObj && in_maps(chatObj + 0x8d8, 8, "r", nullptr)) {
            uintptr_t m = *(uintptr_t *)(chatObj + 0x8d8);
            if (m && in_maps(m, 8, "r", nullptr) &&
                *(uintptr_t *)m == gBase + 0x13982b88)
                self2 = m;
        }
        if (!self2) {
            gReply = "{\"ok\":false,\"error\":\"no send self (open chat first)\"}";
            return;
        }
        using SendFn = int64_t (*)(void *, void *, void *, void *, void *, void *, void *, void *);
        auto sfn = (SendFn)(gBase + 0xa58e9ac);
        std::string msgCopy = msgText;
        bt_exc_log("chat_send", msgCopy);
        int64_t r = sfn((void *)self2, &msgCopy, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        char bb[160];
        snprintf(bb, sizeof(bb), "{\"ok\":true,\"ret\":%lld}", (long long)r);
        gReply = bb;
        return;
    }
    if (cmd.rfind("chat_send_tick ", 0) == 0) {
        {
            std::lock_guard<std::mutex> lk(gChatSendMutex);
            gChatSendTickText = cmd.substr(15);
            gChatSendTickPending = true;
        }
        gReply = "{\"ok\":true,\"queued\":true}";
        return;
    }
    if (cmd.rfind("lp_place8 ", 0) == 0) return cmd_lp_place8(cmd);
    if (cmd.rfind("lp_place ", 0) == 0) return cmd_lp_place(cmd);
    if (cmd.rfind("open_settings", 0) == 0) return cmd_open_settings(cmd);
    if (cmd.rfind("create_world ", 0) == 0) return cmd_create_world(cmd);
    if (cmd.rfind("resume", 0) == 0) {
        // "Resume Game" button on the 1920x1080 pause menu.
        gReply = engine_rpc("{\"action\":\"touch\",\"kind\":\"down\","
                            "\"index\":0,\"pointers\":[[0,565,440]]}");
        usleep(60000);
        gReply = engine_rpc("{\"action\":\"touch\",\"kind\":\"up\","
                            "\"index\":0,\"pointers\":[[0,565,440]]}");
        return;
    }
    if (cmd.rfind("attack", 0) == 0) return cmd_simple_engine(cmd, "attack");
    if (cmd.rfind("place", 0) == 0) return cmd_simple_engine(cmd, "place");
    if (cmd.rfind("break_block", 0) == 0) {
        int ms = 600;
        sscanf(cmd.c_str(), "break_block %d", &ms);
        char b[256];
        snprintf(b, sizeof(b), "{\"action\":\"swipe\",\"x1\":960,\"y1\":540,"
                 "\"x2\":960,\"y2\":540,\"durationMs\":%d}", ms);
        gReply = engine_rpc(b);
        return;
    }
    if (cmd.rfind("select_hotbar", 0) == 0) {
        int slot = 0; sscanf(cmd.c_str(), "select_hotbar %d", &slot);
        if (slot < 0) slot = 0; if (slot > 8) slot = 8;
        char b[128];
        snprintf(b, sizeof(b), "{\"action\":\"key\",\"keyCode\":%d}", 8 + slot);
        gReply = engine_rpc(b);
        return;
    }
    if (cmd.rfind("jump", 0) == 0) return cmd_simple_engine(cmd, "jump");
    if (cmd.rfind("js_eval ", 0) == 0) {
        const char *code = cmd.c_str() + 8;
        gReply = js_eval_hot(code);
        return;
    }
    if (cmd.rfind("js_list_mods", 0) == 0) {
        gReply = std::string("{\"ok\":true,\"tick_callback\":") +
                 (JS_IsUndefined(gTickCb) ? "false" : "true") + "}";
        return;
    }
    if (cmd.rfind("js_unload_mod", 0) == 0) {
        if (!JS_IsUndefined(gTickCb)) { JS_FreeValue(gJSCtx, gTickCb); gTickCb = JS_UNDEFINED; }
        gReply = "{\"ok\":true}";
        return;
    }
    gReply = "{\"ok\":false,\"error\":\"unknown command\"}";
}

static std::string run_guarded(const std::string &cmd, const char *op) {
    if (is_quarantined(op)) {
        return std::string("{\"ok\":false,\"quarantined\":true,\"op\":\"") + op + "\"}";
    }
    // Re-assert our first-responder handlers before every guarded operation:
    // xCrash (or another runtime layer) may reinstall its own handlers later.
    init_crash_guard();
    if (sigsetjmp(gGuardJmp, 1) == 0) {
        gGuardThread = pthread_self();
        strncpy(gGuardOp, op, sizeof(gGuardOp) - 1);
        gGuardActive = 1;
        gReply.clear();
        handle_command(cmd);
        gGuardActive = 0;
        gCmds++;
        return gReply;
    }
    gGuardActive = 0;
    gCmds++;
    return fault_json();
}

static void drain_queue() {
    Pending *p = nullptr;
    {
        std::lock_guard<std::mutex> lock(gQueueLock);
        if (!gQueue.empty()) { p = gQueue.front(); gQueue.pop(); }
    }
    if (!p) return;
    const char *op = "generic";
    if (p->cmd.rfind("mem_", 0) == 0) op = "memory";
    else if (p->cmd.rfind("inspect_", 0) == 0) op = "inspect";
    else if (p->cmd.rfind("fault_test", 0) == 0) op = "fault_test";
    else if (p->cmd.rfind("control ", 0) == 0 || p->cmd.rfind("cmd ", 0) == 0 ||
             p->cmd.rfind("move ", 0) == 0 || p->cmd.rfind("look ", 0) == 0) op = "controls";
    p->reply = run_guarded(p->cmd, op);
    {
        std::lock_guard<std::mutex> lock(gQueueLock);
        p->done = true;
    }
    gQueueCv.notify_all();
}

/* ---- Hooks ------------------------------------------------------------ */
static void *gOrigRegBlock = nullptr, *gOrigRegItem = nullptr, *gOrigGraphics = nullptr;

/* Capture live registries/graphics manager from real engine calls. */
static void OnRegBlock(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                       uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gBlockReg.store((uintptr_t)a);
    if (gOrigRegBlock)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t))gOrigRegBlock)(
                       a, b1, b2, b3, b4, b5, b6, b7);
}
static void OnRegItem(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                      uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gItemReg.store((uintptr_t)a);
    if (gOrigRegItem)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t))gOrigRegItem)(
                       a, b1, b2, b3, b4, b5, b6, b7);
}
static void OnGraphics(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                       uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gGraphicsMgr.store((uintptr_t)b2); // x2 = &BlockGraphics/pipeline manager
    if (gOrigGraphics)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t))gOrigGraphics)(
                       a, b1, b2, b3, b4, b5, b6, b7);
}

static uint64_t gFpsWindowStart = 0;
static uint64_t gFpsWindowCount = 0;
static void OnTick(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                   uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    struct timespec tt0{};
    clock_gettime(CLOCK_MONOTONIC, &tt0);
    uint64_t tickT0 = (uint64_t)tt0.tv_sec * 1000000 + tt0.tv_nsec / 1000;
    gTickHits++;
    gTickThis.store((uintptr_t)a);
    if (a) gTickVptr.store(*(uintptr_t *)a);
    js_tick();
    drain_queue();
    apply_move_tick();
    apply_look_tick();
    apply_touch_tick();
    apply_jump_tick();
    apply_path_tick();
    drainChatOut();
    {
        uintptr_t lp0 = gLocalPlayer.load();
        if (lp0 && in_maps(lp0 + 0x1f0, 8, "r", nullptr))
            gClientLevelCache.store(*(uintptr_t *)(lp0 + 0x1f0));
    }
    if (gBtActive) {
        {   // AI/process/executor logic at true 20 Hz (Java tick rate);
            // movement/look writes in apply_*_tick stay per-host-tick.
            static uint64_t lastAiMs = 0;
            uint64_t nowAi = mono_ms();
            if (nowAi - lastAiMs >= 50) {
                lastAiMs = nowAi;
                bt().tick(make_player_state(), nowAi, true,
                           gCalcFailedOnce.exchange(false));
            }
        }
        // Post-spawn stall watchdog: if the executor claims to be running
        // but the player has not moved for 2.5 s, clear the path so the
        // process re-issues it (transient seen when #goto is issued within
        // ~1 s of world entry, before input state is ready).
        {
            static float wdLastPos[3] = {0, 0, 0};
            static uint64_t wdStillSince = 0;
            static bool wdFired = false;
            uintptr_t lpw = gLocalPlayer.load();
            float pw[3] = {0, 0, 0};
            bool havePw = lpw && in_maps(lpw + 0x56c, 12, "r", nullptr);
            if (havePw) memcpy(pw, (void *)(lpw + 0x56c), 12);
            uint64_t nowW = mono_ms();
            if (havePw && bt().executing()) {
                float moved = fabsf(pw[0] - wdLastPos[0]) + fabsf(pw[1] - wdLastPos[1]) +
                              fabsf(pw[2] - wdLastPos[2]);
                if (moved > 0.25f) {
                    wdStillSince = nowW;
                    wdFired = false;
                } else if (!wdStillSince) {
                    wdStillSince = nowW;
                }
                if (!wdFired && wdStillSince && nowW - wdStillSince > 2500) {
                    bt_exc_log("watchdog", "cleared stalled path");
                    bt().clearPath();
                    wdFired = true;
                    wdStillSince = nowW;
                }
                memcpy(wdLastPos, pw, 12);
            } else {
                wdStillSince = 0;
                wdFired = false;
                if (havePw) memcpy(wdLastPos, pw, 12);
            }
        }
    }
    {
        // Snapshot chat text/suggestions on the game thread (swap thread
        // only reads the snapshot mutex-guarded copy).
        std::string ctext;
        bool chatOpen = false;
        {
            auto vtOf = [](uintptr_t p) -> uintptr_t {
                return (p && in_maps(p, 8, "r", nullptr)) ? *(uintptr_t *)p : 0;
            };
            auto isChatVt = [&](uintptr_t p) {
                uintptr_t v = vtOf(p);
                return v == gBase + 0x138c1fb0 || v == gBase + 0x138c2170;
            };
            uintptr_t hud2 = gHudThis.load();
            uintptr_t tickObj = gTickThis.load();
            uintptr_t chatObj = 0;
            if (isChatVt(hud2)) chatObj = hud2;
            else if (isChatVt(tickObj)) chatObj = tickObj;
            // Live chat input text is stored as std::string fields inside
            // ChatScreenController (verified by memory scan). The tick
            // `this` adjustment varies between sessions: the text pair was
            // observed at +0x4f8/+0x510 and at +0x9f8/+0xa10. Probe all
            // candidates and prefer a '#' string. Reading fields directly
            // avoids guessing a getter ABI.
            if (chatObj) {
                static const uintptr_t kOffs[4] = {0x4f8, 0x510, 0x9f8, 0xa10};
                std::string best;
                bool anyOk = false;
                for (uintptr_t o : kOffs) {
                    std::string cand;
                    if (!readLibcxxString((const void *)(chatObj + o), cand))
                        continue;
                    anyOk = true;
                    if (!cand.empty() && cand[0] == '#') { best = cand; break; }
                    if (best.empty() && !cand.empty()) best = cand;
                }
                ctext = best;
                if (anyOk) chatOpen = true;
            }
            // Auto-close chat after a '#' submit, vanilla-style: invoke
            // MinecraftScreenController slot13 exit (0xa88d65c) on the
            // ChatScreenController. Guarded to screen-type 0 (type 1
            // would show the exit-gamewarning dialog instead).
            if (gChatClosePending.load()) {
                gChatClosePending.store(false);
                if (chatObj && in_maps(chatObj + 0x8e8, 4, "r", nullptr) &&
                    *(int *)(chatObj + 0x8e8) == 0) {
                    using ExitFn = int (*)(void *);
                    auto exitFn = (ExitFn)(gBase + 0xa88d65c);
                    bt_exc_log("chatauto", "closing chat via slot13 exit");
                    exitFn((void *)chatObj);
                    std::lock_guard<std::mutex> lk2(gChatMutex);
                    gChatOpenSnap = false;
                    gChatTextSnap.clear();
                    gChatSuggSnap.clear();
                } else {
                    bt_exc_log("chatauto", "close skipped (no chatObj or type!=0)");
                }
            }
        }
        std::vector<std::string> sugg;
        if (chatOpen && !ctext.empty() && ctext[0] == '#')
            sugg = buildChatSuggestions(ctext);
        {
            static std::string lastChatLog;
            if (!ctext.empty() && ctext != lastChatLog) {
                lastChatLog = ctext;
                bt_exc_log("chat", ctext + " sugg=" + std::to_string(sugg.size()));
            }
        }
        {
            // Latch: chatObj detection flaps between ticks (hud/tick this
            // vt transiently mismatches), which used to overwrite a good
            // sugg=8 snapshot with empty on the next tick. Keep the last
            // good snapshot for 800ms after detection drops out.
            static uint64_t lastGoodMs = 0;
            std::lock_guard<std::mutex> lk(gChatMutex);
            if (!sugg.empty()) {
                gChatOpenSnap = true;
                gChatTextSnap = ctext;
                gChatSuggSnap = std::move(sugg);
                lastGoodMs = mono_ms();
            } else if (chatOpen) {
                gChatOpenSnap = true;
                gChatTextSnap = ctext;
                gChatSuggSnap.clear();
                lastGoodMs = mono_ms();
            } else if (mono_ms() - lastGoodMs > 800) {
                gChatOpenSnap = false;
                gChatTextSnap.clear();
                gChatSuggSnap.clear();
            }
            // else: detection dropout <800ms -> keep previous snapshot
        }
    }
    {
        bool doSend = false;
        std::string msgCopy;
        {
            std::lock_guard<std::mutex> lk(gChatSendMutex);
            if (gChatSendTickPending) {
                gChatSendTickPending = false;
                msgCopy = gChatSendTickText;
                doSend = true;
            }
        }
        if (doSend) {
            uintptr_t chatObj = 0;
            auto vtOf3 = [](uintptr_t p) -> uintptr_t {
                return (p && in_maps(p, 8, "r", nullptr)) ? *(uintptr_t *)p : 0;
            };
            uintptr_t t0 = gTickThis.load(), h0 = gHudThis.load();
            if (vtOf3(t0) == gBase + 0x138c1fb0 || vtOf3(t0) == gBase + 0x138c2170)
                chatObj = t0;
            else if (vtOf3(h0) == gBase + 0x138c1fb0 || vtOf3(h0) == gBase + 0x138c2170)
                chatObj = h0;
            uintptr_t self2 = 0;
            if (chatObj && in_maps(chatObj + 0x8d8, 8, "r", nullptr)) {
                uintptr_t m = *(uintptr_t *)(chatObj + 0x8d8);
                if (m && in_maps(m, 8, "r", nullptr) &&
                    *(uintptr_t *)m == gBase + 0x13982b88)
                    self2 = m;
            }
            bt_exc_log("chat_send_tick", msgCopy + (self2 ? " self-ok" : " NO-SELF"));
            if (self2) {
                using SendFn = int64_t (*)(void *, void *, void *, void *, void *, void *, void *, void *);
                auto sfn = (SendFn)(gBase + 0xa58e9ac);
                sfn((void *)self2, &msgCopy, (void *)gLastA2.load(),
                    (void *)(gBase + gLastA3Off.load()), nullptr, nullptr, nullptr, nullptr);
                bt_exc_log("chat_send_tick", "send returned");
            }
        }
    }
    overlay_publish();
    apply_native_tick();
    {
        struct timespec tt1{};
        clock_gettime(CLOCK_MONOTONIC, &tt1);
        uint64_t dt = (uint64_t)tt1.tv_sec * 1000000 + tt1.tv_nsec / 1000 - tickT0;
        uint64_t cur = gTickMaxUs.load();
        while (dt > cur && !gTickMaxUs.compare_exchange_weak(cur, dt)) {}
        gFpsWindowCount++;
        uint64_t nowMs = tickT0 / 1000;
        if (gFpsWindowStart == 0) gFpsWindowStart = nowMs;
        if (nowMs - gFpsWindowStart >= 1000) {
            gHookFps.store(gFpsWindowCount);
            gFpsWindowCount = 0;
            gFpsWindowStart = nowMs;
        }
    }
    if (gOrigTick)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t))gOrigTick)(a, b1, b2, b3, b4, b5, b6, b7);
}
static void OnHud(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                  uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gHudHits++;
    gHudThis.store((uintptr_t)a);
    if (a) gHudVptr.store(*(uintptr_t *)a);
    if (gOrigHud)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t))gOrigHud)(a, b1, b2, b3, b4, b5, b6, b7);
}


/* ---- src2 integration: host hooks + pathing sink ------------------------ */
static baritone::bt::PlayerState make_player_state() {
    baritone::bt::PlayerState ps;
    uintptr_t lp = gLocalPlayer.load();
    if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) {
        float v[3];
        memcpy(v, (void *)(lp + 0x56c), 12);
        ps.x = v[0]; ps.y = v[1]; ps.z = v[2];
    }
    uintptr_t el = 0;
    if (ecs_elem(kStateVectorVt, 36, el) && in_maps(el, 36, "r", nullptr)) {
        float sv[9];
        memcpy(sv, (void *)el, 36);
        ps.vx = sv[6]; ps.vy = sv[7]; ps.vz = sv[8];
    }
    uintptr_t rl = 0;
    if (ecs_elem(kActorRotVt, 16, rl) && in_maps(rl, 16, "r", nullptr)) {
        float r[4];
        memcpy(r, (void *)rl, 16);
        ps.pitch = r[2]; ps.yaw = r[3]; // applied (prev) rotation
    }
    uintptr_t bs = resolve_block_source();
    if (bs) {
        int fx = (int)floorf(ps.x), fy = (int)floorf(ps.y - 1.62), fz = (int)floorf(ps.z);
        uintptr_t bb = 0;
        ps.inWater = block_name_at(bs, fx, fy, fz, &bb) == "minecraft:water" ||
                     block_name_at(bs, fx, fy + 1, fz, &bb) == "minecraft:water";
        std::string below = block_name_at(bs, fx, fy - 1, fz, &bb);
        auto bi = baritone::classify(below);
        ps.onGround = (bi.flags & (baritone::BF_SOLID | baritone::BF_SLAB | baritone::BF_STAIRS)) &&
                      fabsf(ps.vy) < 0.08f;
    }
    return ps;
}

static GoalSpec goalViewToSpec(const baritone::bt::GoalView &v) {
    GoalSpec spec;
    switch (v.kind) {
        case baritone::bt::GoalKind::BLOCK: spec.type = 0; break;
        case baritone::bt::GoalKind::XZ: spec.type = 1; break;
        case baritone::bt::GoalKind::YLEVEL: spec.type = 2; break;
        case baritone::bt::GoalKind::NEAR: spec.type = 3; break;
        case baritone::bt::GoalKind::TWO_BLOCKS: spec.type = 4; break;
        case baritone::bt::GoalKind::GET_TO_BLOCK: spec.type = 5; break;
        case baritone::bt::GoalKind::AXIS: spec.type = 6; break;
        case baritone::bt::GoalKind::INVERTED: spec.type = 7; break;
        default: spec.type = 0; break;
    }
    spec.x = v.x; spec.y = v.y; spec.z = v.z;
    spec.range = std::max(1, v.range);
    // Composite goals (mine/farm): key dedupe/debounce on the first goal
    // only; the full child list changes every refresh and would defeat
    // the pathTo guard, restarting the snapshot refill endlessly.
    spec.desc = (v.kind == baritone::bt::GoalKind::COMPOSITE && v.text.size() > 80)
                    ? v.text.substr(0, 80)
                    : v.text;
    return spec;
}


/* ---- getBlock live call capture (empirical BlockSource discovery) ------
 * Hooks BlockSource vtable slot 2 (0x10371e7c) and logs the first calls
 * that return a NON-air block: the exact BlockSource* the game's physics
 * uses, the BlockPos args and the returned Block* + legacy name. */
static std::atomic<int> gGetBlockLogged{0};


/* ---- bs_probe: find the BlockSource that serves loaded chunks ----------
 * Scans LocalPlayer and ClientLevel for pointers whose vptr is a
 * BlockSource vtable, then calls slot 2 (getBlock) at the cell under the
 * player's feet for each candidate. No hot-path hooks. */
static void cmd_bs_probe() {
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp, 0x20, "r", nullptr) || !in_maps(lp + 0x56c, 12, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"no LocalPlayer\"}"; return;
    }
    float pos[3];
    memcpy(pos, (void *)(lp + 0x56c), 12);
    int fx = (int)floorf(pos[0]), fy = (int)floorf(pos[1] - 1.62f), fz = (int)floorf(pos[2]);
    uintptr_t cl = in_maps(lp + 0x1f0, 8, "r", nullptr) ? *(uintptr_t *)(lp + 0x1f0) : 0;
    struct Cand { uintptr_t bs; const char *chain; };
    std::vector<Cand> cands;
    auto scanObj = [&](uintptr_t obj, const char *label, size_t len) {
        if (!obj || !in_maps(obj, len, "r", nullptr)) return;
        for (size_t off = 0; off + 8 <= len; off += 8) {
            uintptr_t v = *(uintptr_t *)(obj + off);
            if (!v) continue;
            uintptr_t t = v & 0x00FFFFFFFFFFFFFFULL;
            if (!in_maps(t, 8, "r", nullptr)) continue;
            uintptr_t vp = *(uintptr_t *)t;
            uintptr_t vr = vp - gBase;
            if (vr == 0x13d6e860 || vr == 0x13795f08) {
                char *lbl = (char *)malloc(96);
                snprintf(lbl, 96, "%s+0x%zx(vt%llx)", label, off, (unsigned long long)vr);
                cands.push_back({t, lbl});
            }
        }
    };
    scanObj(lp, "lp", 0x2800);
    scanObj(cl, "cl", 0x40000);
    // Explicit deep candidates discovered by /proc scanning.
    if (cl) {
        if (in_maps(cl + 0x1eb40, 8, "r", nullptr)) {
            uintptr_t v = *(uintptr_t *)(cl + 0x1eb40);
            if (v && in_maps(v & 0x00FFFFFFFFFFFFFFULL, 8, "r", nullptr))
                cands.push_back({v & 0x00FFFFFFFFFFFFFFULL, "cl+0x1eb40"});
        }
        for (int i = 0; i < 8; i++) {
            size_t off = 0x2b7f0 + (size_t)i * 0x10;
            if (!in_maps(cl + off, 8, "r", nullptr)) break;
            uintptr_t v = *(uintptr_t *)(cl + off);
            if (!v || !in_maps(v & 0x00FFFFFFFFFFFFFFULL, 8, "r", nullptr)) continue;
            uintptr_t t = v & 0x00FFFFFFFFFFFFFFULL;
            uintptr_t vp = *(uintptr_t *)t;
            if (vp < gBase || vp > gBase + 0x8000000ULL) continue;
            char *lbl = (char *)malloc(96);
            snprintf(lbl, 96, "cl+0x%zx", off);
            cands.push_back({t, lbl});
        }
    }
    // Bounded BFS (depth 3) through heap pointers to containers such as
    // Level's vector<unique_ptr<BlockSource>>.
    {
        std::vector<std::pair<uintptr_t, std::string>> queue;
        std::unordered_set<uintptr_t> visited;
        if (lp) queue.push_back({lp & 0x00FFFFFFFFFFFFFFULL, "lp"});
        if (cl) queue.push_back({cl & 0x00FFFFFFFFFFFFFFULL, "cl"});
        int scanned = 0;
        while (!queue.empty() && scanned < 220) {
            auto [obj, label] = queue.back();
            queue.pop_back();
            if (visited.count(obj)) continue;
            visited.insert(obj);
            scanned++;
            size_t seenBefore = cands.size();
            scanObj(obj, label.c_str(), 0x1000);
            // enqueue children found in this object (heap pointers)
            for (size_t off = 0; off + 8 <= 0x1000; off += 8) {
                if (!in_maps(obj + off, 8, "r", nullptr)) break;
                uintptr_t v = *(uintptr_t *)(obj + off);
                if (!v) continue;
                uintptr_t t = v & 0x00FFFFFFFFFFFFFFULL;
                if (t < 0x1000000000ULL || visited.count(t)) continue;
                if (!in_maps(t, 8, "r", nullptr)) continue;
                // only descend into plausible heap objects with a vtable ptr
                uintptr_t vp = *(uintptr_t *)t;
                if (vp < gBase || vp > gBase + 0x8000000) continue;
                if (cands.size() > seenBefore + 3) { seenBefore = cands.size(); }
                char *lbl = (char *)malloc(128);
                snprintf(lbl, 128, "%s+0x%zx", label.c_str(), off);
                queue.push_back({t, lbl});
            }
        }
    }
    std::string out = "{\"ok\":true,\"feet\":[" + std::to_string(fx) + "," + std::to_string(fy) +
                      "," + std::to_string(fz) + "],\"candidates\":[";
    bool first = true;
    for (auto &c : cands) {
        if (!in_maps(c.bs, 0x50, "r", nullptr)) continue;
        uintptr_t vt = *(uintptr_t *)c.bs;
        uintptr_t fn = in_maps(vt + 16, 8, "r", "mc") ? *(uintptr_t *)(vt + 16) : 0;
        if (!fn || !in_maps(fn, 4, "x", "mc")) continue;
        struct { int x, y, z; } bp = {fx, fy - 1, fz};
        void *blk = ((void *(*)(void *, void *))fn)((void *)c.bs, &bp);
        std::string nm;
        if (blk && in_maps((uintptr_t)blk, 0x70, "r", nullptr)) {
            uintptr_t leg = *(uintptr_t *)((uintptr_t)blk + 0x68);
            if (leg && in_maps(leg + 0xc8, 0x10, "r", nullptr)) nm = hashed_name(leg + 0xc8);
        }
        uintptr_t lvl = *(uintptr_t *)(c.bs + 0x28);
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "%s{\"chain\":\"%s\",\"bs\":\"0x%llx\",\"level\":\"0x%llx\",\"level_is_client\":%s,\"name\":\"%s\"}",
                 first ? "" : ",", c.chain, (unsigned long long)c.bs,
                 (unsigned long long)lvl,
                 (cl && lvl == cl) ? "true" : "false", nm.c_str());
        first = false;
        out += buf;
    }
    out += "]}";
    gReply = out;
}

static void bt_setup() {
    using namespace baritone::bt;
    auto &h = host::hooks();
    h.block_name = [](int x, int y, int z) -> std::string {
        std::lock_guard<std::mutex> lk(gSnapMutex);
        auto it = gCoordMap.find({x, y, z});
        if (it == gCoordMap.end()) return "minecraft:air";
        return gSnap.nameOf(it->second);
    };
    h.live_block_name = [](int x, int y, int z) -> std::string {
        uintptr_t bs = resolve_block_source();
        if (!bs) return "minecraft:air";
        uintptr_t bb = 0;
        return block_name_at(bs, x, y, z, &bb);
    };
    h.snapshot_name = [](int x, int y, int z) -> std::string {
        std::lock_guard<std::mutex> lk(gSnapMutex);
        auto it = gCoordMap.find({x, y, z});
        if (it == gCoordMap.end()) return std::string();
        return gSnap.nameOf(it->second);
    };
    h.fill_active = []() { return gFill.active; };
    h.chunk_loaded = [](int, int) { return true; };
    h.entities = []() {
        std::vector<EntityView> out;
        uintptr_t lp = gLocalPlayer.load();
        if (!lp || !in_maps(lp + 0x10, 8, "r", nullptr)) return out;
        uintptr_t reg = *(uintptr_t *)(lp + 0x10);
        if (!reg || !in_maps(reg + 0x58, 8, "r", nullptr)) return out;
        uint32_t self = *(uint32_t *)(lp + 0x18);
        uintptr_t pb = *(uintptr_t *)(reg + 0x50), se = *(uintptr_t *)(reg + 0x58);
        if (!pb || !se || se <= pb) return out;
        size_t count = (se - pb) / 32;
        for (size_t i = 0; i < count && out.size() < 128; i++) {
            uintptr_t e = pb + i * 32;
            if (!in_maps(e + 0x18, 8, "r", nullptr)) continue;
            uintptr_t st = *(uintptr_t *)(e + 0x10);
            if (!st || !in_maps(st, 8, "r", nullptr)) continue;
            if (*(uintptr_t *)st - gBase != kStateVectorVt) continue;
            uintptr_t eb = *(uintptr_t *)(st + 0x20), ee = *(uintptr_t *)(st + 0x28);
            uintptr_t packed = *(uintptr_t *)(st + 0x50);
            if (!eb || !ee || !packed) continue;
            size_t n = (ee - eb) / 4;
            for (size_t j = 0; j < n && out.size() < 128; j++) {
                uint32_t id = *(uint32_t *)(eb + j * 4);
                if (id == self) continue;
                uintptr_t page = *(uintptr_t *)(packed + (j >> 7) * 8);
                if (!page || !in_maps(page + (j & 0x7f) * 36, 36, "r", nullptr)) continue;
                float ep[3];
                memcpy(ep, (void *)(page + (j & 0x7f) * 36), 12);
                EntityView ev;
                ev.name = "minecraft:entity";
                ev.x = ep[0]; ev.y = ep[1] - 1.62; ev.z = ep[2];
                out.push_back(ev);
            }
            break;
        }
        return out;
    };
    h.scan_blocks = [](const std::vector<std::string> &names, int cx, int cy, int cz, int radius) {
        std::vector<std::string> rows;
        // Never scan a partial snapshot: processes would pick far-corner
        // cells from the in-progress fill and churn refills endlessly.
        if (gFill.active && gFill.done < gFill.total) return rows;
        std::lock_guard<std::mutex> lk(gSnapMutex);
        // Collect ALL matches then sort nearest-first before truncating:
        // truncating in hash-iteration order made common blocks (grass)
        // return arbitrary far cells while near ones were never reached.
        std::vector<std::pair<double, std::string>> found;
        for (auto &kv : gCoordMap) {
            if (std::abs(kv.first.x - cx) > radius || std::abs(kv.first.z - cz) > radius ||
                std::abs(kv.first.y - cy) > radius)
                continue;
            const std::string &nm = gSnap.nameOf(kv.second);
            for (auto &w : names) {
                bool match = (w.rfind("*", 0) == 0)
                    ? (nm.size() >= w.size() - 1 &&
                       nm.compare(nm.size() - (w.size() - 1), std::string::npos, w.substr(1)) == 0)
                    : (nm == w);
                if (match) {
                    double dx = kv.first.x - cx, dy = kv.first.y - cy, dz = kv.first.z - cz;
                    found.push_back({dx * dx + dy * dy + dz * dz,
                                     std::to_string(kv.first.x) + "," + std::to_string(kv.first.y) +
                                     "," + std::to_string(kv.first.z) + "," + nm});
                    break;
                }
            }
        }
        std::stable_sort(found.begin(), found.end(),
                         [](const auto &a, const auto &b) { return a.first < b.first; });
        if (found.size() > 512) found.resize(512);
        rows.reserve(found.size());
        for (auto &f : found) rows.push_back(std::move(f.second));
        return rows;
    };
    h.height_at = [](int x, int z) {
        std::lock_guard<std::mutex> lk(gSnapMutex);
        for (int y = 320; y >= -64; y--) {
            auto it = gCoordMap.find({x, y, z});
            if (it == gCoordMap.end()) continue;
            if (it->second.flags & baritone::BF_AIR) continue;
            return y;
        }
        return -64;
    };
    h.block_age = [](int, int, int) { return -1; };
    h.set_move = [](float fwd, float strafe, bool sprint, bool sneak) {
        (void)sneak;
        gNativeOffF.store(24); gNativeOffS.store(20);
        // NOTE: sprint overdrive (axis > 1.0) was tested live and is
        // clamped by the game to walk speed; sprint state itself is
        // driven by the executor magnitude (1.0) through this path.
        gNativeSprintWant.store(sprint);
        gNativeFwd.store(fwd);
        gNativeStrafe.store(strafe);
        gNativeMove.store(true);
    };
    h.set_look = [](float yaw, float pitch) {
        gNativeYaw.store(yaw); gNativePitch.store(pitch); gNativeLook.store(true);
    };
    h.pulse_jump = [](float vy, int ms) { vel_pulse_y(vy, (uint64_t)(ms > 0 ? ms : 150)); };
    h.hold_jump = [](bool held) {
        if (held) {
            gNativeJump.store(true);
            gNativeJumpUntilMs.store(mono_ms() + 100000ULL);
            gNativeMove.store(true);
        } else {
            gNativeJump.store(false);
            gNativeJumpUntilMs.store(0);
        }
    };
    h.zero_horizontal_velocity = []() { zero_hvel(); };
    h.break_block = [](int x, int y, int z) {
        uintptr_t bs = resolve_block_source();
        if (bs) { uintptr_t bb = 0; select_best_tool_for(block_name_at(bs, x, y, z, &bb)); }
        aim_at_cell(x, y, z);
        return break_block_at(x, y, z, face_toward_player(x, y, z));
    };
    h.place_block = [](int x, int y, int z) {
        char plb[384];
        snprintf(plb, sizeof(plb), "place_block target %d %d %d", x, y, z);
        bt_exc_log("place", plb);
        // Java attemptToPlaceABlock execution: first solid neighbour in
        // NORTH,SOUTH,EAST,WEST,DOWN order; aim at the exact shared-face
        // midpoint; throwaway select; GameMode buildBlock(neighbour, face);
        // verify target is no longer air. Bedrock faces: 0 down, 1 up,
        // 2 north, 3 south, 4 west, 5 east (face on neighbour toward target).
        static const int kDirs[5][4] = {{0, 0, -1, 3}, {0, 0, 1, 2}, {1, 0, 0, 4}, {-1, 0, 0, 5}, {0, -1, 0, 1}};
        uintptr_t bs = resolve_block_source();
        if (!bs) return false;
        int slot = find_throwaway_slot();
        if (slot < 0) {
            bt_exc_log("place", "no throwaway slot");
            return false;
        }
        for (auto &d : kDirs) {
            int nx = x + d[0], ny = y + d[1], nz = z + d[2];
            uintptr_t bb = 0;
            std::string nn = block_name_at(bs, nx, ny, nz, &bb);
            if (nn.empty() || nn == "minecraft:air") continue;
            auto bi = baritone::classify(nn);
            bool solid = (bi.flags & baritone::BF_SOLID) != 0 ||
                         nn.find("glass") != std::string::npos;
            if (!solid) continue;
            select_hotbar_slot(slot);
            float fx = nx + 0.5f - 0.5f * (float)d[0];
            float fy = ny + 0.5f - 0.5f * (float)d[1];
            float fz = nz + 0.5f - 0.5f * (float)d[2];
            aim_at_point(fx, fy, fz);
            bool pok = place8_call(nx, ny, nz, d[3], slot, 1.0f);
            uintptr_t bb2 = 0;
            std::string after = block_name_at(bs, x, y, z, &bb2);
            {
                char lb2[384];
                snprintf(lb2, sizeof(lb2), "neighbour %d %d %d face %d slot %d call=%d after=%s",
                         nx, ny, nz, d[3], slot, (int)pok, after.c_str());
                bt_exc_log("place", lb2);
            }
            if (!pok) continue;
            if (!after.empty() && after != "minecraft:air") {
                snap_set_cell(x, y, z, after);
                return true;
            }
            return false; // clicked a valid face but placement did not take
        }
        return false;
    };
    h.right_click_block = [](int x, int y, int z) {
        aim_at_cell(x, y, z);
        return place8_call(x, y, z, face_toward_player(x, y, z), hotbar_selected(), 1.0f);
    };
    h.select_item = [](const std::string &n) {
        int sl = find_hotbar_slot(n, false);
        return sl >= 0 && select_hotbar_slot(sl);
    };
    h.has_item = [](const std::string &n) { return find_hotbar_slot(n, true) >= 0; };
    h.has_hotbar_item = [](const std::string &n) {
        uintptr_t begin = inventory_begin();
        if (!begin) return false;
        for (int slot = 0; slot < 9; slot++) {
            uintptr_t stack = begin + (uintptr_t)slot * 152;
            if (!in_maps(stack, 0x28, "r", nullptr)) continue;
            if (stack_item_name(stack) == n) return true;
        }
        return false;
    };
    h.now_ms = []() { return mono_ms(); };
    h.log = [](const std::string &line) {
        FILE *f = fopen("/data/user/0/org.levimc.launcher/files/baritone-src2.log", "a");
        if (f) { fprintf(f, "%s\n", line.c_str()); fclose(f); }
    };
    h.notify = [](const std::string &line, bool err) {
        FILE *f = fopen("/data/user/0/org.levimc.launcher/files/baritone-src2.log", "a");
        if (f) { fprintf(f, "[%s] %s\n", err ? "err" : "msg", line.c_str()); fclose(f); }
    };
    h.reachable = [](int x, int y, int z, float reach) {
        uintptr_t lp = gLocalPlayer.load();
        float p[3] = {0, 0, 0};
        if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
        float dx = p[0] < (float)x ? (float)x - p[0]
                   : (p[0] > (float)x + 1.0f ? p[0] - ((float)x + 1.0f) : 0.0f);
        float dy = p[1] < (float)y ? (float)y - p[1]
                   : (p[1] > (float)y + 1.0f ? p[1] - ((float)y + 1.0f) : 0.0f);
        float dz = p[2] < (float)z ? (float)z - p[2]
                   : (p[2] > (float)z + 1.0f ? p[2] - ((float)z + 1.0f) : 0.0f);
        return sqrtf(dx * dx + dy * dy + dz * dz) <= reach;
    };
    h.use_firework = nullptr;

    BaritoneHost host;
    host.sink.setGoal = [](const baritone::Goal *g) {
        baritone::bt::GoalView v = baritone::bt::goalView(g);
        GoalSpec spec = goalViewToSpec(v);
        if (gHasGoal && spec.desc == gGoalSpec.desc) return;
        gGoalSpec = spec; gHasGoal = true;
    };
    host.sink.pathTo = [](const baritone::Goal *g) {
        baritone::bt::GoalView v = baritone::bt::goalView(g);
        GoalSpec spec = goalViewToSpec(v);
        // Processes re-assert their goal every tick: do not restart the
        // fill/calc/executor when the same goal is already being worked on.
        // Path splicing: when the current path is nearly exhausted
        // (<=10 steps left), allow a fresh calc NOW (runs on the worker
        // thread) so the new path is ready before the executor runs
        // out; setPath snap-forwards to the live position on arrival.
        bool spliceSoon = false;
        if (gBtPtr && gBtPtr->executing()) {
            size_t rem = gExec.steps.size() > gBtPtr->executor().position()
                             ? gExec.steps.size() - gBtPtr->executor().position()
                             : 0;
            spliceSoon = rem <= 10;
        }
        if (gHasGoal && spec.desc == gGoalSpec.desc &&
            (gFill.active || gPendingPath || gCalcRunning.load() || gExec.active ||
             ((gBtPtr && gBtPtr->executing()) && !spliceSoon)))
            return;
        // While a fill/calc is in flight, keep the pending spec: issuing a
        // new start_pathfinding now would clear the snapshot mid-fill and
        // livelock via process refresh churn. Processes re-assert their
        // goal every tick, so the latest goal applies right after.
        if (gFill.active || gPendingPath || gCalcRunning.load())
            return;
        // Debounce: never restart the full snapshot refill for the same
        // goal in a tight loop (executor repath churn). A legitimate
        // repath simply retries after the window.
        static uint64_t lastPathfindMs = 0;
        static std::string lastPathfindDesc;
        uint64_t nowP = mono_ms();
        if (spec.desc == lastPathfindDesc && nowP - lastPathfindMs < 1500 && !spliceSoon)
            return;
        lastPathfindDesc = spec.desc;
        lastPathfindMs = nowP;
        gExec.repaths = 0;
        start_pathfinding(spec);
    };
    host.sink.cancel = []() {
        gCalcGen.fetch_add(1);
        gExec.active = false; gExec.paused = false; gPendingPath = false; gExec.direct = false;
        native_move_off(); gNativeLook.store(false);
        if (gBtPtr) gBtPtr->clearPath();
    };
    host.sink.pause = []() { gExec.paused = true; native_move_off(); };
    host.sink.isPathing = []() { return gExec.active && !gExec.paused; };
    host.requestPath = [](const baritone::bt::GoalRequest &r) {
        if (gFill.active || gPendingPath || gCalcRunning.load()) return;
        GoalSpec spec;
        spec.type = (int)r.type; spec.x = r.x; spec.y = r.y; spec.z = r.z;
        spec.range = r.range; spec.desc = r.desc;
        gExec.repaths = 0;
        start_pathfinding(spec);
    };
    host.commandServices.saveAll = []() {};
    host.commandServices.reloadAll = []() {};
    host.commandServices.repack = []() {
        uintptr_t lp = gLocalPlayer.load();
        float p[3] = {0, 0, 0};
        if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
        int fx = (int)floorf(p[0]), fy = (int)floorf(p[1] - 1.62f), fz = (int)floorf(p[2]);
        gBlockPtrCache.clear();
        fill_start(fx - 32, fx + 32, fy - 16, fy + 20, fz - 32, fz + 32);
        return 0;
    };
    host.commandServices.render = []() {};
    host.commandServices.gc = []() {};
    host.commandServices.openClick = []() {};
    host.commandServices.eta = []() {
        return std::string("status=") + gExec.status;
    };
    host.commandServices.cameraPos = []() {
        uintptr_t lp = gLocalPlayer.load();
        baritone::BlockPos bp{0, 0, 0};
        float p[3] = {0, 0, 0};
        if (lp && in_maps(lp + 0x56c, 12, "r", nullptr)) memcpy(p, (void *)(lp + 0x56c), 12);
        bp.x = (int)floorf(p[0]); bp.y = (int)floorf(p[1] - 1.62f); bp.z = (int)floorf(p[2]);
        return bp;
    };
    host.commandServices.log = [](const std::string &line) {
        FILE *f = fopen("/data/user/0/org.levimc.launcher/files/baritone-src2.log", "a");
        if (f) { fprintf(f, "%s\n", line.c_str()); fclose(f); }
    };
    bt().host() = host;
    gBtActive = true;
}

static std::string bt_telemetry() {
    float vel[3] = {0, 0, 0};
    uintptr_t sv = 0;
    if (ecs_elem(kStateVectorVt, 36, sv) && in_maps(sv + 24, 12, "r", nullptr))
        memcpy(vel, (void *)(sv + 24), 12);
    bool sprinting = false;
    uintptr_t adf = 0;
    if (ecs_elem(0x1384efa8, 24, adf) && in_maps(adf, 8, "r", nullptr))
        sprinting = (*(uint64_t *)adf & 0x8ULL) != 0;
    float spxz = sqrtf(vel[0] * vel[0] + vel[2] * vel[2]);
    char mshex[40] = {0};
    {
        uintptr_t ms = 0;
        if (ecs_elem(0x13ac5480, 16, ms) && in_maps(ms, 16, "r", nullptr)) {
            const unsigned char *mb = (const unsigned char *)ms;
            for (int i = 0; i < 16; i++) snprintf(mshex + i * 2, 3, "%02x", mb[i]);
        }
    }
    char tb[896];
    snprintf(tb, sizeof(tb),
             ",\"src2\":%s,\"src2_exec\":%s,\"exec_status\":\"%s\",\"calc_running\":%s,"
             "\"fill\":\"%d/%d\",\"tick_us_max\":%llu,\"hook_fps\":%llu,"
             "\"vel\":[%.3f,%.3f,%.3f],\"speed_xz\":%.3f,\"sprinting\":%s",
             gBtActive ? "true" : "false",
             (gBtPtr && gBtPtr->executing()) ? "true" : "false",
             gExec.status.c_str(),
             gCalcRunning.load() ? "true" : "false",
             gFill.done, gFill.total,
             (unsigned long long)gTickMaxUs.load(),
             (unsigned long long)gHookFps.load(),
             vel[0], vel[1], vel[2], spxz, sprinting ? "true" : "false");
    snprintf(tb + strlen(tb), sizeof(tb) - strlen(tb), ",\"mspeed\":\"%s\"", mshex);
    {
        char mahex[80] = {0};
        uintptr_t ma = 0;
        if (ecs_elem(0x1389d5b8, 32, ma) && in_maps(ma, 32, "r", nullptr)) {
            const unsigned char *mb = (const unsigned char *)ma;
            for (int i = 0; i < 32; i++) snprintf(mahex + i * 2, 3, "%02x", mb[i]);
        }
        snprintf(tb + strlen(tb), sizeof(tb) - strlen(tb), ",\"mattrs\":\"%s\"", mahex);
    if (gBtPtr) {
        snprintf(tb + strlen(tb), sizeof(tb) - strlen(tb), ",\"exec_detail\":\"%s\"",
                 gBtPtr->executor().detail().c_str());
    }
    }
    return std::string(tb);
}

static void *install_hooks(void *) {
    using HookFn = int (*)(void *, void *, void **, int);
    HookFn hook = nullptr;
    for (int i = 0; i < 200 && !hook && gRunning.load(); i++) {
        void *pl = dlopen("libpreloader.so", RTLD_LAZY | RTLD_NOLOAD);
        if (pl) hook = (HookFn)dlsym(pl, "pl_hook");
        if (!hook) hook = (HookFn)dlsym(RTLD_DEFAULT, "pl_hook");
        if (!hook) usleep(100000);
    }
    if (!hook) return nullptr;
    // The game library may not be mapped when the mod's load() runs.
    for (int i = 0; i < 200; i++) {
        if (gBase && verify_build_id()) break;
        gBase = lib_base("libminecraftpe.so");
        if (gBase && verify_build_id()) break;
        usleep(100000);
    }
    if (!verify_build_id()) {
        FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-host.log", "a");
        if (f) { fprintf(f, "BUILD ID MISMATCH; hooks disabled base=%lx\n",
                         (unsigned long)gBase); fclose(f); }
        return nullptr;
    }
    // xCrash installs its own handlers after the mod loads; re-install ours
    // now so we become the first responder and chain back to xCrash.
    init_crash_guard();
    int r1 = hook((void *)(gBase + FORGE_TICK_RVA), (void *)&OnTick, &gOrigTick, 200);
    int r2 = hook((void *)(gBase + FORGE_HUD_RVA), (void *)&OnHud, &gOrigHud, 200);
    int r3 = hook((void *)(gBase + FORGE_REGISTER_BLOCK_RVA), (void *)&cap_regblock,
                  &gOrigCapBlock, 200);
    int r4 = hook((void *)(gBase + FORGE_REGISTER_ITEM_RVA), (void *)&cap_regitem,
                  &gOrigCapItem, 200);
    int r5 = hook((void *)(gBase + FORGE_GRAPHICS_RVA), (void *)&cap_graphics,
                  &gOrigCapGraphics, 200);
    int r6 = hook((void *)(gBase + FORGE_BLOCK_LOOKUP_RVA), (void *)&cap_blocklookup,
                  &gOrigCapLookup, 200);
    {
        // Verified 16-byte PLT veneer inside libminecraftpe (render agent RE).
        int rSwap = hook((void *)(gBase + 0x13651f50), (void *)&OnSwapBuffers, &gOrigSwap, 200);
        gSwapHookStatus.store(rSwap == 0 ? 1 : (rSwap > 0 ? 2 : rSwap));
        if (!gOrigSwap) {
            void *swapFn = dlsym(RTLD_DEFAULT, "eglSwapBuffers");
            if (swapFn) {
                int r2 = hook(swapFn, (void *)&OnSwapBuffers, &gOrigSwap, 200);
                gSwapHookStatus.store(10 + r2);
            }
        }
    }
    {
        int rChat = hook((void *)(gBase + 0xa58e9ac), (void *)&bt_on_chat_send,
                         &gOrigChatSendPtr, 200);
        bt_exc_log("chat hook", rChat == 0 ? "ok" : "failed");
        bt_exc_log("render hook", "disabled38 (swap-time depth draw instead)");
        int rEF = hook((void *)(gBase + 0x11926b90), (void *)&OnEndFrame,
                       (void **)&gOrigEndFrame, 200);
        bt_exc_log("endframe hook", rEF == 0 ? "ok" : "failed");
        int rIntent = hook((void *)(gBase + 0xce56e1c), (void *)&OnIntent,
                           (void **)&gOrigIntent, 200);
        bt_exc_log("intent hook", rIntent == 0 ? "ok" : "failed");
    }
    int h0 = hook((void *)(gBase + 0xaf68c88), (void *)&OnLp0, &gOrigLp0, 200);
    int h1 = hook((void *)(gBase + 0xaf67298), (void *)&OnLp1, &gOrigLp1, 200);
    int h2 = hook((void *)(gBase + 0xaf68020), (void *)&OnLp2, &gOrigLp2, 200);
    int h3 = hook((void *)(gBase + 0xaf66d44), (void *)&OnLp3, &gOrigLp3, 200);
    int h4 = hook((void *)(gBase + 0xaf66940), (void *)&OnLp4, &gOrigLp4, 200);
    int h5 = hook((void *)(gBase + 0xaf668a8), (void *)&OnLp5, &gOrigLp5, 200);
    int hrw = hook((void *)(gBase + 0xcdd4394), (void *)&rot_write_hook, &gOrigRotWrite, 200);
    int hrw5 = hook((void *)(gBase + 0xccf86d8), (void *)&rot_write_hook5, &gOrigRotWrite5, 200);
    int hrw2 = hook((void *)(gBase + 0xcd16228), (void *)&rot_write_hook2, &gOrigRotWrite2, 200);
    int hrw3 = hook((void *)(gBase + 0xbd7b76c), (void *)&rot_write_hook3, &gOrigRotWrite3, 200);
    // 0x96b5d40 NOT hooked: live bisect proved it crashes the process on load.
    // RAM asset overlay: hook every imported AAsset* entry point (WTMB-proven
    // PLT stubs). Detours fall through untouched when no overlay matches.
    int r7 = hook((void *)(gBase + 0x13668ee0), (void *)&asset_open_detour,
                  (void **)&gOrigAssetOpen, 200);
    int r8 = hook((void *)(gBase + 0x13668ef0), (void *)&asset_len_detour,
                  (void **)&gOrigAssetLen, 200);
    int r9 = hook((void *)(gBase + 0x13668f00), (void *)&asset_read_detour,
                  (void **)&gOrigAssetRead, 200);
    int r10 = hook((void *)(gBase + 0x1366bd50), (void *)&asset_len64_detour,
                   (void **)&gOrigAssetLen64, 200);
    int r11 = hook((void *)(gBase + 0x1366bd70), (void *)&asset_seek64_detour,
                   (void **)&gOrigAssetSeek64, 200);
    int r12 = hook((void *)(gBase + 0x1366bd60), (void *)&asset_close_detour,
                   (void **)&gOrigAssetClose, 200);
    int r13 = hook((void *)(gBase + 0x907b8b4), (void *)&OnChestFactory,
                   (void **)&gOrigChestFactory, 200);
    gHooksInstalled.store(r1 == 0 && r2 == 0);
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-host.log", "a");
    if (f) { fprintf(f, "hooks tick=%d hud=%d regblock=%d regitem=%d gfx=%d lookup=%d "
                        "asset=%d/%d/%d/%d/%d/%d chest=%d base=%lx build=%s\n",
                     r1, r2, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12, r13,
                     (unsigned long)gBase, FORGE_BUILD_ID); fclose(f); }
    bt_setup();
    return nullptr;
}

/* Raw bidirectional traffic log for 127.0.0.1:27404: every request line and
 * every JSON reply is appended verbatim (mutex-guarded, one pair per block). */
static std::mutex gTrafficLock;
static void log_traffic(const std::string &req, const std::string &rep) {
    std::lock_guard<std::mutex> lk(gTrafficLock);
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/forge_traffic.log", "a");
    if (!f) return;
    fprintf(f, ">>> %s\n<<< %s\n", req.c_str(), rep.c_str());
    fclose(f);
}

static void *server(void *arg) {
    long port = (long)(uintptr_t)arg;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (sockaddr *)&a, sizeof(a)) != 0) { close(s); return nullptr; }
    listen(s, 16);
    while (gRunning.load()) {
        int c = accept(s, nullptr, nullptr);
        if (c < 0) break;
        char buf[16384]; ssize_t n = read(c, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = 0;
            std::string line(buf);
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
            Pending *p = new Pending();
            p->cmd = line;
            {
                std::unique_lock<std::mutex> lock(gQueueLock);
                gQueue.push(p);
            }
            {
                std::unique_lock<std::mutex> lock(gQueueLock);
                gQueueCv.wait(lock, [&]() { return p->done || !gRunning.load(); });
            }
            std::string reply = p->reply + "\n";
            send(c, reply.data(), reply.size(), 0);
            log_traffic(line, p->reply);
            delete p;
        }
        close(c);
    }
    close(s);
    return nullptr;
}

class ForgeHost {
 public:
  static ForgeHost &instance() { static ForgeHost f; return f; }
  bool load(pl::mod::ModContext &ctx) {
    (void)ctx;
    { FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-host.log", "w");
      if (f) { fprintf(f, "load start\n"); fclose(f); } }
    gBase = lib_base("libminecraftpe.so");
    gSelfBase = lib_base("libforge_host.so");
    init_crash_guard();
    { FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-host.log", "a");
      if (f) { fprintf(f, "guard ready\n"); fclose(f); } }
    init_js_api();
    { FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-host.log", "a");
      if (f) { fprintf(f, "js ready\n"); fclose(f); } }
    pthread_t th;
    pthread_create(&th, nullptr, server, (void *)(uintptr_t)27404); pthread_detach(th);
    pthread_create(&th, nullptr, server, (void *)(uintptr_t)27405); pthread_detach(th);
    pthread_create(&th, nullptr, install_hooks, nullptr); pthread_detach(th);
    return true;
  }
  bool enable(pl::mod::ModContext &) { return true; }
  bool disable(pl::mod::ModContext &) { return true; }
  bool unload(pl::mod::ModContext &) {
      gRunning.store(false);
      gQueueCv.notify_all();
      return true;
  }
 private:
  ForgeHost() = default;
};

PL_REGISTER_MOD(ForgeHost, ForgeHost::instance())
