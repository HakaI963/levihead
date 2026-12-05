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
#include <signal.h>
#include <setjmp.h>
#include <ucontext.h>
#include <sys/mman.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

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
static bool cached_ok(uintptr_t addr, size_t len, const char *perm) {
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
static bool in_maps(uintptr_t addr, size_t len, const char *perm,
                    const char *scope, const Map *m = nullptr) {
    if (m) return addr >= m->lo && addr + len <= m->hi;
    for (auto &x : read_maps()) {
        if (addr < x.lo || addr + len > x.hi) continue;
        if (perm && x.perms.find(perm) == std::string::npos) continue;
        if (scope && !strcmp(scope, "mc") &&
            x.path.find("libminecraftpe.so") == std::string::npos) continue;
        if (scope && !strcmp(scope, "heap") &&
            x.path != "[heap]" && x.path.find("[anon:") == std::string::npos &&
            !x.path.empty()) continue;
        return true;
    }
    return false;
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
static void *lookup_item(const char *name, int *out_id) {
    void *reg = (void *)gCapItem;
    if (!reg || !gBase) return nullptr;
    int id = 0;
    using GetItem = WeakPtrRaw (*)(void *, int *, void *, const char *, size_t);
    WeakPtrRaw wp = ((GetItem)(gBase + FORGE_REGISTER_ITEM_RVA))(
        reg, &id, nullptr, name, strlen(name));
    void *item = wp.counter ? *(void **)wp.counter : nullptr;
    if (!lib_data_ptr((uintptr_t)item)) return nullptr;
    if (out_id) *out_id = id;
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
        if (!item) { gReply = "{\"ok\":false,\"error\":\"live ItemRegistry lookup failed\"}"; return; }
        void *blk = item_block(item);
        uintptr_t v = *(uintptr_t *)item;
        char b[1024];
        snprintf(b, sizeof(b),
            "{\"ok\":true,\"kind\":\"Item\",\"name\":\"%s\","
            "\"ptr\":\"0x%llx\",\"vptr\":\"0x%llx\",\"vtable_rva\":\"0x%llx\","
            "\"item_id\":%d,\"block_ptr\":\"0x%llx\",\"hex\":\"%s\"}",
            name, (unsigned long long)item, (unsigned long long)v,
            (unsigned long long)(v - gBase), id,
            (unsigned long long)blk, hexdump(item, 96).c_str());
        gReply = b; return;
    }
    if (!strcmp(kind, "graphics")) {
        void *blk = lookup_block(name);
        uint16_t id = 0;
        if (blk) memcpy(&id, (char *)blk + 0x14e, 2);
        void *rec = nullptr;
        if (gBase) {
            alignas(16) unsigned char sbuf[64] = {0}, hsbuf[64] = {0};
            using MakeStr = void (*)(void *, const char *, size_t);
            using HashCtor = void (*)(void *, const void *);
            using GetGraphics = void *(*)(void *, int);
            ((MakeStr)(gBase + 0x135d4c30))((void *)sbuf, name, strlen(name));
            ((HashCtor)(gBase + 0x134ef2c4))((void *)hsbuf, (void *)sbuf);
            rec = ((GetGraphics)(gBase + 0xab059dc))((void *)hsbuf, 0);
            if (!lib_data_ptr((uintptr_t)rec) &&
                !in_maps((uintptr_t)rec, 8, "r", nullptr)) rec = nullptr;
        }
        char b[1024];
        snprintf(b, sizeof(b),
            "{\"ok\":true,\"kind\":\"BlockGraphics\",\"name\":\"%s\","
            "\"graphics_mgr\":\"0x%llx\",\"block_id\":%u,"
            "\"record\":\"0x%llx\",\"mblock_shape\":\"0x%llx\",\"hex\":\"%s\"}",
            name, (unsigned long long)gGraphicsMgr.load(), (unsigned)id,
            (unsigned long long)rec,
            rec && in_maps((uintptr_t)rec, 8, "r", nullptr) ?
                (unsigned long long)(*(uintptr_t *)((char *)rec + 0x10)) : 0,
            rec && in_maps((uintptr_t)rec, 64, "r", nullptr) ?
                hexdump(rec, 64).c_str() : "");
        gReply = b; return;
    }
    gReply = "{\"ok\":false,\"error\":\"unknown inspector\"}";
}
static void cmd_diff_structs(const std::string &cmd) {
    unsigned long long pa, pb, pc; int len = 64;
    if (sscanf(cmd.c_str(), "diff_structs %llx %llx %llx %d",
               &pa, &pb, &pc, &len) < 3) {
        gReply = "{\"ok\":false,\"error\":\"usage: diff_structs A B C [len]\"}"; return;
    }
    if (len <= 0 || len > 4096) len = 64;
    if (!in_maps((uintptr_t)pa, len, "r", nullptr) ||
        !in_maps((uintptr_t)pb, len, "r", nullptr) ||
        !in_maps((uintptr_t)pc, len, "r", nullptr)) {
        gReply = "{\"ok\":false,\"error\":\"unreadable VMA\"}"; return;
    }
    std::string out = "{\"ok\":true,\"len\":" + std::to_string(len) + ",\"diffs\":[";
    unsigned char *A = (unsigned char *)pa, *B = (unsigned char *)pb, *C = (unsigned char *)pc;
    bool first = true;
    for (int i = 0; i < len; i++) {
        if (C[i] == B[i] && A[i] != B[i]) {
            if (!first) out += ',';
            char b[64]; snprintf(b, sizeof(b),
                "{\"off\":%d,\"a\":%u,\"b\":%u,\"c\":%u}", i, A[i], B[i], C[i]);
            out += b; first = false;
        }
    }
    out += "]}"; gReply = out;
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
    if (cmd.rfind("look ", 0) == 0) return cmd_look(cmd);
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

static void OnTick(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                   uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gTickHits++;
    gTickThis.store((uintptr_t)a);
    if (a) gTickVptr.store(*(uintptr_t *)a);
    js_tick();
    drain_queue();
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
    gHooksInstalled.store(r1 == 0 && r2 == 0);
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/leviforge-host.log", "a");
    if (f) { fprintf(f, "hooks tick=%d hud=%d base=%lx build=%s\n", r1, r2,
                     (unsigned long)gBase, FORGE_BUILD_ID); fclose(f); }
    return nullptr;
}

static void *server(void *) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(27404);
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
    pthread_create(&th, nullptr, server, nullptr); pthread_detach(th);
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
