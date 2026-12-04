/* LeviControl v3.3 — verified native control surface for libminecraftpe 1.26.66.1.
 *
 * Two exact-RVA hooks only:
 *   - ScreenController::tick          RVA 0xa899784 (shared by all screen controllers)
 *   - HudScreenController::update     RVA 0xa91fa70 (HUD slot 7, per-frame)
 *
 * Trampolines are compiler-generated (typed callbacks).  All queued commands
 * execute on the game thread.  Vtable calls use the live vptr (first vfunc),
 * so index 0..N maps directly to vtable slot 0..N.
 */
#include <pl/Mod.hpp>

#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <queue>
#include <string>

static uintptr_t gBase = 0;
static std::atomic<bool> gRunning{true};
static std::atomic<uint64_t> gHits{0}, gHudHits{0};
static std::atomic<uint64_t> gCalls{0}, gCallFail{0};
static std::atomic<bool> gHookEnabled{false};

static std::atomic<uintptr_t> gHudThis{0}, gHudVptr{0};
static std::atomic<uintptr_t> gPtr8d8{0}, gPtr8d8V{0};
static std::atomic<uintptr_t> gPtr9e0{0}, gPtr9e0V{0};
static std::atomic<uintptr_t> gCi{0}, gCiV{0};
static std::atomic<uintptr_t> gLp{0}, gLpV{0};
static std::atomic<uintptr_t> gGm{0}, gGmV{0};

static std::mutex gQueueLock;
static std::queue<std::string> gQueue;

static constexpr uintptr_t kTextEnd = 0x13687520;
static constexpr uintptr_t kDataStart = 0x1368b520;
static constexpr uintptr_t kDataEnd = 0x14680000;
static constexpr uintptr_t kLiveCiVptr = 0x138909e0;
static constexpr uintptr_t kLiveLpVptr = 0x139f7a10;
static constexpr uintptr_t kLiveGmVptr = 0x13d23360;

/* Screen-controller registry: keyed by live vptr (first vfunc). */
struct Entry { std::atomic<uintptr_t> vptr; std::atomic<uintptr_t> self; std::atomic<uint32_t> hits; };
static Entry gReg[48];

static int find_base(struct dl_phdr_info *info, size_t, void *) {
    if (info->dlpi_name && strstr(info->dlpi_name, "libminecraftpe.so")) {
        gBase = (uintptr_t)info->dlpi_addr;
        return 1;
    }
    return 0;
}

static bool in_lib_data(uintptr_t p) { return p >= gBase + kDataStart && p < gBase + kDataEnd; }
static bool in_text(uintptr_t p) { return p >= gBase && p < gBase + kTextEnd; }
static bool plausible_heap(uintptr_t p) { return p >= 0xb400000000ULL && p < 0xc000000000ULL; }

static void classify(uintptr_t p, std::atomic<uintptr_t> &dst, std::atomic<uintptr_t> &dstv,
                     uintptr_t want_rva) {
    if (!p || !plausible_heap(p)) return;
    uintptr_t v = *(uintptr_t *)p;
    if (v == gBase + want_rva) {
        dst.store(p, std::memory_order_relaxed);
        dstv.store(v, std::memory_order_relaxed);
    }
}

static void register_screen(uintptr_t self) {
    if (!self) return;
    uintptr_t vt = *(uintptr_t *)self;
    if (!in_lib_data(vt)) return;
    int empty = -1;
    for (int i = 0; i < 48; i++) {
        uintptr_t ev = gReg[i].vptr.load(std::memory_order_relaxed);
        if (ev == vt) {
            gReg[i].self.store(self, std::memory_order_relaxed);
            gReg[i].hits.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (!ev && empty < 0) empty = i;
    }
    if (empty >= 0) {
        uintptr_t expected = 0;
        if (gReg[empty].vptr.compare_exchange_strong(expected, vt)) {
            gReg[empty].self.store(self, std::memory_order_relaxed);
            gReg[empty].hits.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

static void read_hud_fields(uintptr_t hud) {
    if (!hud) return;
    uintptr_t p0 = *(uintptr_t *)(hud + 0x8d8);
    gPtr8d8.store(p0, std::memory_order_relaxed);
    if (plausible_heap(p0)) gPtr8d8V.store(*(uintptr_t *)p0, std::memory_order_relaxed);
    uintptr_t p1 = *(uintptr_t *)(hud + 0x9e0);
    gPtr9e0.store(p1, std::memory_order_relaxed);
    if (plausible_heap(p1)) gPtr9e0V.store(*(uintptr_t *)p1, std::memory_order_relaxed);
    classify(p0, gCi, gCiV, kLiveCiVptr);
    classify(p1, gCi, gCiV, kLiveCiVptr);
    classify(p0, gLp, gLpV, kLiveLpVptr);
    classify(p1, gLp, gLpV, kLiveLpVptr);
    classify(p0, gGm, gGmV, kLiveGmVptr);
    classify(p1, gGm, gGmV, kLiveGmVptr);
}

static bool call_live(uintptr_t vptr, uintptr_t self, unsigned slot) {
    if (!self || !in_lib_data(vptr) || slot >= 256) return false;
    uintptr_t fn = ((uintptr_t *)vptr)[slot];
    if (!in_text(fn)) return false;
    ((void (*)(void *))fn)((void *)self);
    return true;
}

static void handle_command(const std::string &cmd) {
    unsigned slot = 0;
    if (sscanf(cmd.c_str(), "hud %u", &slot) == 1) {
        if (call_live(gHudVptr.load(), gHudThis.load(), slot)) gCalls++; else gCallFail++;
        return;
    }
    if (sscanf(cmd.c_str(), "ci %u", &slot) == 1) {
        if (call_live(gCiV.load(), gCi.load(), slot)) gCalls++; else gCallFail++;
        return;
    }
    if (sscanf(cmd.c_str(), "lp %u", &slot) == 1) {
        if (call_live(gLpV.load(), gLp.load(), slot)) gCalls++; else gCallFail++;
        return;
    }
    if (sscanf(cmd.c_str(), "gm %u", &slot) == 1) {
        if (call_live(gGmV.load(), gGm.load(), slot)) gCalls++; else gCallFail++;
        return;
    }
    if (strncmp(cmd.c_str(), "openinv", 7) == 0) {
        if (call_live(gLpV.load(), gLp.load(), 196)) gCalls++; else gCallFail++;
        return;
    }
}

static void *gScreenOrig = nullptr;
static void *gHudOrig = nullptr;

/* Single drain point used by both hooks. */
static void drain_queue() {
    std::string command;
    if (gQueueLock.try_lock()) {
        if (!gQueue.empty()) { command = gQueue.front(); gQueue.pop(); }
        gQueueLock.unlock();
    }
    if (!command.empty()) handle_command(command);
}

static void OnScreenTick(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                         uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gHits.fetch_add(1, std::memory_order_relaxed);
    register_screen((uintptr_t)a);
    drain_queue();
    if (gScreenOrig)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t))
            gScreenOrig)(a, b1, b2, b3, b4, b5, b6, b7);
}

static void OnHudUpdate(void *a, uint64_t b1, uint64_t b2, uint64_t b3,
                        uint64_t b4, uint64_t b5, uint64_t b6, uint64_t b7) {
    gHudHits.fetch_add(1, std::memory_order_relaxed);
    uintptr_t hud = (uintptr_t)a;
    gHudThis.store(hud, std::memory_order_relaxed);
    if (hud) {
        uintptr_t vt = *(uintptr_t *)hud;
        gHudVptr.store(vt, std::memory_order_relaxed);
        read_hud_fields(hud);
    }
    drain_queue();
    if (gHudOrig)
        ((void (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t))
            gHudOrig)(a, b1, b2, b3, b4, b5, b6, b7);
}

static void read_config(int &hooks) {
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/levicontrol.cfg", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "hooks=1", 7) == 0) hooks = 1;
    }
    fclose(f);
}

using HookFn = int (*)(void *, void *, void **, int);

static void *install_hooks(void *) {
    HookFn hook = nullptr;
    for (int i = 0; i < 200 && !hook && gRunning.load(); i++) {
        void *pl = dlopen("libpreloader.so", RTLD_LAZY | RTLD_NOLOAD);
        if (pl) hook = (HookFn)dlsym(pl, "pl_hook");
        if (!hook) hook = (HookFn)dlsym(RTLD_DEFAULT, "pl_hook");
        if (!hook) usleep(100000);
    }
    if (!hook) return nullptr;
    int rc1 = hook((void *)(gBase + 0xa899784), (void *)&OnScreenTick, &gScreenOrig, 200);
    int rc2 = hook((void *)(gBase + 0xa91fa70), (void *)&OnHudUpdate, &gHudOrig, 200);
    FILE *f = fopen("/data/user/0/org.levimc.launcher/files/levicontrol-v33.txt", "a");
    if (f) { fprintf(f, "install screen_rc=%d hud_rc=%d base=%lx\n", rc1, rc2, (unsigned long)gBase); fclose(f); }
    return nullptr;
}

static void *logger(void *) {
    while (gRunning.load()) {
        uintptr_t hud = gHudThis.load();
        if (hud) {
            FILE *f = fopen("/data/user/0/org.levimc.launcher/files/levicontrol-v33.txt", "a");
            if (f) {
                fprintf(f, "state scr=%llu hud=%llu hudv=%lx this=%lx p8d8=%lx p8d8v=%lx p9e0=%lx p9e0v=%lx ci=%lx civ=%lx lp=%lx lpv=%lx gm=%lx gmv=%lx calls=%llu fail=%llu\n",
                        (unsigned long long)gHits.load(),
                        (unsigned long long)gHudHits.load(),
                        (unsigned long)gHudVptr.load(),
                        (unsigned long)hud,
                        (unsigned long)gPtr8d8.load(),
                        (unsigned long)gPtr8d8V.load(),
                        (unsigned long)gPtr9e0.load(),
                        (unsigned long)gPtr9e0V.load(),
                        (unsigned long)gCi.load(),
                        (unsigned long)gCiV.load(),
                        (unsigned long)gLp.load(),
                        (unsigned long)gLpV.load(),
                        (unsigned long)gGm.load(),
                        (unsigned long)gGmV.load(),
                        (unsigned long long)gCalls.load(),
                        (unsigned long long)gCallFail.load());
                fclose(f);
            }
        }
        sleep(1);
    }
    return nullptr;
}

static void *server(void *) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(27404);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (sockaddr *)&a, sizeof(a)) != 0) { close(s); return nullptr; }
    listen(s, 8);
    while (gRunning.load()) {
        int c = accept(s, nullptr, nullptr);
        if (c < 0) break;
        char buf[256]; ssize_t n = read(c, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = 0;
            if (strncmp(buf, "state", 5) == 0) {
                dprintf(c, "scr=%llu hud=%llu hudv=%lx p8d8=%lx p8d8v=%lx p9e0=%lx p9e0v=%lx ci=%lx lp=%lx gm=%lx calls=%llu fail=%llu\n",
                        (unsigned long long)gHits.load(),
                        (unsigned long long)gHudHits.load(),
                        (unsigned long)gHudVptr.load(),
                        (unsigned long)gPtr8d8.load(),
                        (unsigned long)gPtr8d8V.load(),
                        (unsigned long)gPtr9e0.load(),
                        (unsigned long)gPtr9e0V.load(),
                        (unsigned long)gCi.load(),
                        (unsigned long)gLp.load(),
                        (unsigned long)gGm.load(),
                        (unsigned long long)gCalls.load(),
                        (unsigned long long)gCallFail.load());
            } else if (strncmp(buf, "list", 4) == 0) {
                for (int i = 0; i < 48; i++) {
                    uintptr_t v = gReg[i].vptr.load();
                    if (v) dprintf(c, "%lx %lx %u\n", (unsigned long)v,
                                   (unsigned long)gReg[i].self.load(), gReg[i].hits.load());
                }
            } else {
                {
                    std::lock_guard<std::mutex> lock(gQueueLock);
                    gQueue.push(std::string(buf));
                }
                write(c, "QUEUED\n", 7);
            }
        }
        close(c);
    }
    close(s);
    return nullptr;
}

class LeviControl {
 public:
  static LeviControl &instance() { static LeviControl c; return c; }
  bool load(pl::mod::ModContext &ctx) {
    (void)ctx;
    dl_iterate_phdr(find_base, nullptr);
    int hooks = 0; read_config(hooks); gHookEnabled.store(hooks != 0);
    pthread_t th;
    pthread_create(&th, nullptr, server, nullptr); pthread_detach(th);
    pthread_create(&th, nullptr, logger, nullptr); pthread_detach(th);
    if (hooks) { pthread_create(&th, nullptr, install_hooks, nullptr); pthread_detach(th); }
    return true;
  }
  bool enable(pl::mod::ModContext &) { return true; }
  bool disable(pl::mod::ModContext &) { return true; }
  bool unload(pl::mod::ModContext &) { gRunning.store(false); return true; }
 private:
  LeviControl() = default;
};

PL_REGISTER_MOD(LeviControl, LeviControl::instance())
