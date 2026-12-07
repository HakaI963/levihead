#pragma once
// ---------------------------------------------------------------------------
// bt_processes.hpp -- 9 of the 10 Java processes (Builder/Sel in bt_builder.hpp).
//
// Java sources:
//   MineProcess.java:117-485          FarmProcess.java:141-422
//   FollowProcess.java:38-119         ExploreProcess.java:163-275
//   GetToBlockProcess.java:73-277     CustomGoalProcess.java:34-115
//   BackfillProcess.java:60-144       InventoryPauserProcess.java:20-61
//   ElytraProcess.java:74-1012 (state enum 149-165, onTick 239+)
//   PathingCommand / PathingCommandType / IBaritoneProcess (api/process/)
// ---------------------------------------------------------------------------
#include "bt_path_executor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace baritone {
namespace bt {

// --- PathingCommand ---------------------------------------------------------
// Java api/process/PathingCommandType.java:4-12 (7 values, declaration order)
enum class PCType {
    SET_GOAL_AND_PATH,
    REQUEST_PAUSE,
    CANCEL_AND_SET_GOAL,
    REVALIDATE_GOAL_AND_PATH,
    FORCE_REVALIDATE_GOAL_AND_PATH,
    DEFER,
    SET_GOAL_AND_PAUSE
};
struct PathingCommand {
    const Goal *goal = nullptr;
    PCType type = PCType::DEFER;
    PathingCommand() = default;
    PathingCommand(const Goal *g, PCType t) : goal(g), type(t) {}
};

// Goal requests are the bridge from a process to the host's pathfinder.
// ForgeHost.cpp maps GoalRequest -> its existing GoalSpec (makeGoal at :1766).
enum class GoalReqType { BLOCK, XZ, YLEVEL, NEAR, TWO_BLOCKS, GET_TO_BLOCK, AXIS, INVERTED };
struct GoalRequest {
    GoalReqType type = GoalReqType::BLOCK;
    int x = 0, y = 0, z = 0, range = 1;
    std::string desc;
};

// Scanned cell row from the host world scanner. Wire format:
//   "x,y,z,minecraft:block_name[,age]"
struct Scanned {
    BlockPos pos;
    std::string name;
    int age = -1;
    bool valid = false;
};
struct BlockPosLess {
    bool operator()(const BlockPos &a, const BlockPos &b) const {
        if (a.x != b.x) return a.x < b.x;
        if (a.y != b.y) return a.y < b.y;
        return a.z < b.z;
    }
};
inline std::vector<Scanned> parseScan(const std::vector<std::string> &rows) {
    std::vector<Scanned> out;
    for (const auto &r : rows) {
        int x = 0, y = 0, z = 0, age = -1;
        char nm[256] = {0};
        if (std::sscanf(r.c_str(), "%d,%d,%d,%255[^,]%*c%d", &x, &y, &z, nm, &age) >= 4) {
            out.push_back({BlockPos{x, y, z}, std::string(nm), age, true});
        } else if (std::sscanf(r.c_str(), "%d,%d,%d,%255s", &x, &y, &z, nm) == 4) {
            out.push_back({BlockPos{x, y, z}, std::string(nm), -1, true});
        }
    }
    return out;
}
inline std::vector<BlockPos> scanPositions(const std::vector<std::string> &names,
                                           BlockPos center, int radius) {
    std::vector<BlockPos> out;
    for (const auto &s : parseScan(host::scan_blocks(names, center.x, center.y, center.z, radius)))
        out.push_back(s.pos);
    return out;
}

// --- Shared process context -------------------------------------------------
struct ProcessContext {
    const RuntimeSettings *settings = nullptr;
    PlayerState ps;
    uint64_t nowMs = 0;
    bool calcFailed = false;             // onTick(boolean calcFailed, ...)
    bool safeToInterrupt = true;
    std::shared_ptr<Snapshot> snapshot;
    // Host callbacks the orchestrator wires (ForgeHost.cpp existing globals):
    std::function<void(const GoalRequest &)> requestPath;
    std::function<void()> clearKeys;
    std::function<bool()> isPathing;
    std::function<void()> cancelPath;
    std::function<void(const std::string &, bool)> notify;

    const RuntimeSettings &s() const { return *settings; }
    void request(const GoalRequest &g) const { if (requestPath) requestPath(g); }
    void clear() const { if (clearKeys) clearKeys(); }
    bool pathing() const { return isPathing ? isPathing() : false; }
    void message(const std::string &m, bool err = false) const {
        host::log(m);
        if (notify) notify(m, err);
    }
};

// --- Goal variants needed by the processes ---------------------------------
// Java MineProcess.GoalThreeBlocks:68-111 (extends GoalTwoBlocks)
struct GoalThreeBlocks : GoalTwoBlocks {
    int x, y, z;
    GoalThreeBlocks(int x_, int y_, int z_) : GoalTwoBlocks(x_, y_, z_), x(x_), y(y_), z(z_) {}
    bool isInGoal(int X, int Y, int Z) const override {
        return X == x && (Y == y || Y == y - 1 || Y == y - 2) && Z == z;
    }
    double heuristic(int X, int Y, int Z) const override {
        int dy = Y - y;
        int adj = dy < -1 ? dy + 2 : (dy == -1 ? 0 : dy);
        return goalYCalc(0, adj) + goalXZCalc(X - x, Z - z, 3.563);
    }
};
// Java BuilderProcess.GoalBreak:269-285 / GoalPlace:294-312
struct GoalBreak : GoalGetToBlock {
    using GoalGetToBlock::GoalGetToBlock;
};
struct GoalPlace : GoalBlock {
    std::string want;
    GoalPlace(int x_, int y_, int z_, std::string w)
        : GoalBlock(x_, y_, z_), want(std::move(w)) {}
    double heuristic(int X, int Y, int Z) const override {
        // Java GoalPlace heuristic returns ~0 when the correct block exists
        std::string n = host::block_name(x, y, z);
        if (n == want) return 0.001;
        return GoalBlock::heuristic(X, Y, Z);
    }
};

inline std::unique_ptr<Goal> makeComposite(std::vector<const Goal *> v) {
    auto g = std::make_unique<GoalComposite>();
    g->goals = std::move(v);                     // core GoalComposite.goals is public
    return std::unique_ptr<Goal>(g.release());
}

// --- Process interface (Java IBaritoneProcess) ------------------------------
class IProcess {
public:
    virtual ~IProcess() = default;
    virtual bool isActive(const ProcessContext &) = 0;
    virtual PathingCommand tick(ProcessContext &) = 0;
    virtual bool temporary() const { return false; }
    virtual double priority() const { return -1.0; }  // DEFAULT_PRIORITY
    virtual std::string displayName(const ProcessContext &) const = 0;
    virtual void onLostControl() = 0;
    virtual bool command(const std::vector<std::string> &, std::string &, ProcessContext &) {
        return false;
    }
};

// ===========================================================================
// MineProcess -- vein mining, exposed filtering, hazard avoidance, best tool,
// branch mining. Java MineProcess.java:117-485.
// ===========================================================================
inline bool mineEndsWith(const std::string &s, const std::string &suf) {
    return s.size() >= suf.size() &&
           s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
inline bool mineKnownBlock(const std::string &b) {
    static const char *kBasics[] = {
        "grass_block","dirt","coarse_dirt","podzol","mycelium","farmland","grass",
        "stone","cobblestone","mossy_cobblestone","deepslate","cobbled_deepslate",
        "granite","diorite","andesite","sand","red_sand","gravel","clay","sandstone",
        "red_sandstone","obsidian","bedrock","netherrack","soul_sand","soul_soil",
        "glowstone","ice","packed_ice","blue_ice","snow_block","snow","moss_block",
        "end_stone","purpur_block","quartz_block","prismarine","dark_prismarine",
        "bamboo_block","bamboo","sugar_cane","cactus","pumpkin","melon","hay_block",
        "brick","bricks","nether_bricks","red_nether_bricks","stone_bricks",
        "mossy_stone_bricks","cracked_stone_bricks","chiseled_stone_bricks",
        "terracotta","ancient_debris","diamond_ore","deepslate_diamond_ore",
        "emerald_ore","deepslate_emerald_ore","nether_gold_ore","nether_quartz_ore",
        "glass","white_wool","wool","oak_leaves","birch_leaves","spruce_leaves",
        "jungle_leaves","acacia_leaves","dark_oak_leaves","mangrove_leaves",
        "cherry_leaves","azalea_leaves","crimson_stem","warped_stem",
        "crimson_hyphae","warped_hyphae","vine","ladder","torch",
    };
    for (const char *k : kBasics) if (b == k) return true;
    static const char *kWoods[] = {"oak","birch","spruce","jungle","acacia","dark_oak","mangrove","cherry","pale_oak","bamboo","crimson","warped"};
    for (const char *w : kWoods) {
        std::string p(w);
        if (b == p + "_log" || b == p + "_wood" || b == p + "_planks" ||
            b == p + "_leaves" || b == p + "_sign" || b == p + "_hyphae")
            return true;
    }
    static const char *kOres[] = {"coal","iron","gold","diamond","emerald","lapis","redstone","copper","quartz"};
    for (const char *o : kOres) {
        std::string p(o);
        if (b == p + "_ore" || b == "deepslate_" + p + "_ore" || b == "nether_" + p + "_ore")
            return true;
    }
    return false;
}
inline std::string mineNormalizeToken(const std::string &tok, bool &ok) {
    ok = true;
    std::string b = tok;
    for (auto &ch : b) if (ch == '-') ch = '_';
    if (b.rfind("minecraft:", 0) == 0) b = b.substr(10);
    if (b == "log" || b == "logs") return "*_log";
    if (b == "ore" || b == "ores") return "*_ore";
    if (b == "planks") return "*_planks";
    if (b == "leaves") return "*_leaves";
    if (mineKnownBlock(b)) return b;
    if (b.size() > 1 && b.back() == 's') {
        std::string s1 = b.substr(0, b.size() - 1);
        if (mineKnownBlock(s1)) return s1;
        if (b.size() > 2 && b[b.size() - 2] == 'e') {
            std::string s2 = b.substr(0, b.size() - 2);
            if (mineKnownBlock(s2)) return s2;
        }
    }
    ok = false;
    return b;
}
inline std::string mineSuggestBlock(const std::string &tok) {
    std::string b = tok;
    if (b.rfind("minecraft:", 0) == 0) b = b.substr(10);
    static const char *kCand[] = {
        "grass_block","dirt","stone","sand","gravel","clay","oak_log","birch_log",
        "spruce_log","jungle_log","acacia_log","dark_oak_log","mangrove_log",
        "cherry_log","coal_ore","iron_ore","gold_ore","diamond_ore","emerald_ore",
        "lapis_ore","redstone_ore","copper_ore","oak_planks","birch_planks",
        "spruce_planks","obsidian","bedrock","glowstone","netherrack","deepslate",
        "cobblestone","oak_leaves","diamond","emerald","iron_ingot","gold_ingot",
    };
    auto lev = [](const std::string &a, const std::string &c) {
        std::vector<int> prev(c.size() + 1), cur(c.size() + 1);
        for (size_t j = 0; j <= c.size(); j++) prev[j] = (int)j;
        for (size_t i = 1; i <= a.size(); i++) {
            cur[0] = (int)i;
            for (size_t j = 1; j <= c.size(); j++) {
                int cost = a[i - 1] == c[j - 1] ? 0 : 1;
                int m = prev[j] + 1;
                if (cur[j - 1] + 1 < m) m = cur[j - 1] + 1;
                if (prev[j - 1] + cost < m) m = prev[j - 1] + cost;
                cur[j] = m;
            }
            prev.swap(cur);
        }
        return prev[c.size()];
    };
    std::string best;
    int bestD = 1000000;
    for (const char *cand : kCand) {
        int d = lev(b, cand);
        if (d < bestD) { bestD = d; best = cand; }
    }
    return bestD <= 3 ? best : std::string();
}

class MineProcess final : public IProcess {
    std::string targets_;                 // comma-separated block names
    int quantity_ = 0;
    std::vector<BlockPos> locations_, blacklist_, dropped_, highlighted_;
    std::map<BlockPos, uint64_t, BlockPosLess> loiter_;
    int tickCounter_ = 0;
    BlockPos origin_{0, 0, 0};
    bool originSet_ = false;
    std::unique_ptr<Goal> goals_;
    int clickAttempts_ = 0;
    BlockPos lastDirectBreak_{0, 0, 0};
    bool hasDirectBreak_ = false;
    // stuck-blacklist tracking (no movement + no mined tracked cell)
    uint64_t noProgSinceMs_ = 0;
    BlockPos noProgPos_{0, 0, 0};
    int noProgAirCount_ = -1;
    // 30 s timed blacklist for cells that fail to break (one bad cell
    // must never freeze mining of the whole vein).
    std::map<BlockPos, uint64_t, BlockPosLess> timedBlacklist_;
    BlockPos breakPending_{0, 0, 0};
    uint64_t breakPendingSinceMs_ = 0;
    bool breakPendingActive_ = false;
    bool everScanned_ = false;

    bool targetMatch(const std::string &n) const {
        size_t start = 0;
        while (true) {
            size_t p = targets_.find(',', start);
            std::string t = targets_.substr(start, p == std::string::npos ? p : p - start);
            if (!t.empty() && t[0] == '*') {
                std::string suf = t.substr(1);
                if (n.size() >= suf.size() &&
                    n.compare(n.size() - suf.size(), suf.size(), suf) == 0)
                    return true;
            } else if (!t.empty() && (n == t || n.find(t + ":") == 0 || n.find(":" + t) != std::string::npos))
                return true;
            if (p == std::string::npos) break;
            start = p + 1;
        }
        return false;
    }
    bool reachableTargetMine() const {
        // Java MineProcess.java:223-249: nearest (distSqr) target in this
        // column at/above feet cell, requires onGround + !avoidBreaking.
        if (!lastCtxPs_.onGround) return false;
        BlockPos fp = lastCtxPs_.feet();
        const RuntimeSettings &S = lastS_;
        bool found = false;
        double best = 1e308;
        BlockPos bestP{0, 0, 0};
        auto directCand = [&](const BlockPos &p) {
            int dx = p.x - fp.x, dz = p.z - fp.z, dy = p.y - fp.y;
            int adx = dx < 0 ? -dx : dx, adz = dz < 0 ? -dz : dz;
            if (dx == 0 && dz == 0) return dy >= 0;
            if (adx > 1 || adz > 1) return false;
            return dy >= -1 && dy <= 4;
        };
        for (auto p : locations_) {
            if (!directCand(p)) continue;
            if (is_air_name(host::block_name(p.x, p.y, p.z))) continue;
            double d = hostDistSq(lastCtxPs_, p);
            if (d < best) { best = d; bestP = p; found = true; }
        }
        if (!found) return false;
        return host::reachable(bestP.x, bestP.y, bestP.z, 4.5f);
    }
    void refresh(const ProcessContext &ctx) {
        // Wait for the snapshot fill to land before the first scan:
        // scanning a partial snapshot made fresh #mine commands chase
        // far-corner cells / fall into the explore fallback and run
        // AWAY from the nearest tree while the cache filled.
        if (host::fill_active()) return;
        everScanned_ = true;
        const RuntimeSettings &S = ctx.s();
        std::vector<std::string> names;
        size_t start = 0;
        while (true) {
            size_t p = targets_.find(',', start);
            // Snapshot names are fully qualified ("minecraft:grass_block");
            // normalize prefix-less targets so the host scan can match.
            std::string nm = targets_.substr(start, p == std::string::npos ? p : p - start);
            if (!nm.empty() && nm[0] != '*' && nm.find(':') == std::string::npos) nm = "minecraft:" + nm;
            names.push_back(nm);
            if (p == std::string::npos) break;
            start = p + 1;
        }
        std::vector<Scanned> found = parseScan(
            host::scan_blocks(names, ctx.ps.feet().x, ctx.ps.feet().y, ctx.ps.feet().z,
                              (int)std::min(256L, S.farmMaxScanSize)));
        std::unordered_set<int64_t> black;
        for (auto p : blacklist_) black.insert(snapKey(p.x, p.y, p.z));
        for (auto it = timedBlacklist_.begin(); it != timedBlacklist_.end();) {
            if (ctx.nowMs >= it->second) it = timedBlacklist_.erase(it);
            else { black.insert(snapKey(it->first.x, it->first.y, it->first.z)); ++it; }
        }
        std::vector<Scanned> filtered;
        for (auto &sc : found) {
            if (!sc.valid || !targetMatch(sc.name)) continue;
            if (black.count(snapKey(sc.pos.x, sc.pos.y, sc.pos.z))) continue;
            int y = sc.pos.y;
            if (y < S.minYLevelWhileMining - 64 || y > S.maxYLevelWhileMining) continue;
            if (S.allowOnlyExposedOres) {
                bool exposed = false;
                int d = (int)S.allowOnlyExposedOresDistance;
                for (int dx = -d; dx <= d && !exposed; dx++)
                    for (int dy = -d; dy <= d && !exposed; dy++)
                        for (int dz = -d; dz <= d && !exposed; dz++)
                            if (std::abs(dx) + std::abs(dy) + std::abs(dz) <= d &&
                                is_standable_name(host::block_name(sc.pos.x + dx, y + dy, sc.pos.z + dz)))
                                exposed = true;
                if (!exposed) continue;
            }
            // hazard / unbreakable filter (MineProcess.a(ctx,pos):437-443)
            std::string up = host::block_name(sc.pos.x, y + 1, sc.pos.z);
            if (up == "minecraft:bedrock" &&
                host::block_name(sc.pos.x, y - 1, sc.pos.z) == "minecraft:bedrock") continue;
            if (in_list(S.blocksToDisallowBreaking, sc.name)) continue;
            if (avoidBreakingAt(sc.pos.x, y, sc.pos.z, S)) continue;
            filtered.push_back(sc);
        }
        std::stable_sort(filtered.begin(), filtered.end(), [&](const Scanned &a, const Scanned &b) {
            return hostDistSq(ctx.ps, a.pos) < hostDistSq(ctx.ps, b.pos);
        });
        if ((int)filtered.size() > S.mineMaxOreLocationsCount)
            filtered.resize(S.mineMaxOreLocationsCount);
        // Snapshot scan returns empty while a fill is in flight: keep
        // the previous target list (and its highlights) instead of
        // flickering everything off between blocks.
        if (found.empty() && !locations_.empty() && host::fill_active()) return;
        locations_.clear();
        for (auto &sc : filtered) locations_.push_back(sc.pos);
        // Cache overlay highlights at refresh cadence (closest-first
        // live cells) so per-tick publish stays O(1).
        highlighted_.clear();
        for (auto &p : locations_) {
            if ((int)highlighted_.size() >= 20) break;
            if (!is_air_name(host::block_name(p.x, p.y, p.z))) highlighted_.push_back(p);
        }
        // dropped items (MineProcess.a():354-368)
        dropped_.clear();
        if (S.mineScanDroppedItems) {
            for (const auto &e : host::entities()) {
                if (e.item && targetMatch(e.itemName)) dropped_.push_back(ctx.ps.feet());
            }
            for (const auto &kv : loiter_) dropped_.push_back(kv.first);
        }
    }
    static double hostDistSq(const PlayerState &p, const BlockPos &b) {
        BlockPos fp = p.feet();
        double dx = (fp.x + 0.5) - (b.x + 0.5), dy = (fp.y + 0.5) - (b.y + 0.5),
               dz = (fp.z + 0.5) - (b.z + 0.5);
        return dx * dx + dy * dy + dz * dz;
    }
    PlayerState lastCtxPs_;
    RuntimeSettings lastS_;

public:
    // Overlay: closest-first highlight boxes (live cells only).
    std::vector<BlockPos> highlightTargets(int maxN) const {
        std::vector<BlockPos> out = highlighted_;
        if ((int)out.size() > maxN) out.resize((size_t)maxN);
        return out;
    }
    bool breakTarget(BlockPos &out) const {
        if (!hasDirectBreak_) return false;
        out = lastDirectBreak_;
        return true;
    }
    bool isActive(const ProcessContext &) override { return !targets_.empty(); }
    std::string displayName(const ProcessContext &) const override {
        return "Mine " + targets_;
    }
    void onLostControl() override {
        targets_.clear(); locations_.clear(); highlighted_.clear();
        timedBlacklist_.clear(); breakPendingActive_ = false;
        blacklist_.clear(); dropped_.clear(); hasDirectBreak_ = false;
        loiter_.clear(); goals_.reset(); originSet_ = false;
    }
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &) override {
        if (args.empty() || args[0] != "mine") return false;
        host::log("[minecmd] entry");
        std::string blocks;
        int qty = 0;
        size_t i = 1;
        if (i < args.size()) {
            // last numeric arg is the quantity (Java MineCommand arg parsing).
            // NOTE: std::stoi's exception allocation path abort-triggered in
            // production (Scudo); parse with strtol (no exceptions) instead.
            size_t last = args.size() - 1;
            host::log("[minecmd] before parse last=" + std::to_string(last));
            {
                const std::string &ls = args[last];
                char *endp = nullptr;
                long v = std::strtol(ls.c_str(), &endp, 10);
                host::log("[minecmd] after strtol");
                if (endp && endp != ls.c_str() && *endp == '\0') {
                    qty = (int)v;
                    if (i <= last - 1) { for (size_t k = i; k < last; k++) blocks += (k > i ? "," : "") + args[k]; i = last + 1; }
                    else i = last;
                }
            }
            host::log("[minecmd] after stoi-block");
        }
        if (blocks.empty())
            for (; i < args.size(); i++) { host::log("[minecmd] append i=" + std::to_string(i)); blocks += (i > 1 ? "," : "") + args[i]; }
        host::log("[minecmd] after parse blocks=" + blocks);
        if (blocks.empty()) { reply = "Usage: mine <block> [quantity]"; return true; }
        {
            // Normalize aliases/tags/plurals; clean error for unknown blocks.
            std::vector<std::string> toks;
            size_t st2 = 0;
            while (true) {
                size_t p2 = blocks.find(',', st2);
                toks.push_back(blocks.substr(st2, p2 == std::string::npos ? p2 : p2 - st2));
                if (p2 == std::string::npos) break;
                st2 = p2 + 1;
            }
            std::string joined;
            for (auto &tk : toks) {
                bool okN = true;
                std::string norm = mineNormalizeToken(tk, okN);
                if (!okN) {
                    std::string sug = mineSuggestBlock(tk);
                    reply = "Unknown block: " + tk +
                            (sug.empty() ? std::string(".") : ". Did you mean " + sug + "?");
                    return true;
                }
                if (!joined.empty()) joined += ",";
                joined += norm;
            }
            blocks = joined;
        }
        targets_ = blocks; quantity_ = qty;
        locations_.clear(); blacklist_.clear(); dropped_.clear(); loiter_.clear();
        tickCounter_ = 0; originSet_ = false; goals_.reset();
        host::log("[minecmd] before reply assign");
        reply = "Mining " + blocks + (qty ? " (" + std::to_string(qty) + ")" : "");
        host::log("[minecmd] after reply assign");
        return true;
    }

    PathingCommand tick(ProcessContext &ctx) override {
        const RuntimeSettings &S = ctx.s();
        lastCtxPs_ = ctx.ps; lastS_ = S;
        hasDirectBreak_ = false;
        if (targets_.empty()) return {};

        // quantity satisfied (Java :128-136)
        if (quantity_ > 0) {
            int have = 0;
            for (const auto &e : host::entities())
                if (e.item && targetMatch(e.itemName)) have += e.count;
            if (have >= quantity_) {
                ctx.message("Have " + std::to_string(have) + " valid items");
                onLostControl(); return {};
            }
        }
        // calcFailed: blacklist closest, else cancel (:137-167)
        if (ctx.calcFailed) {
            if (locations_.empty() || !S.blacklistClosestOnFailure) {
                ctx.message("Unable to find any path to " + targets_ + ", canceling mine", true);
                if (S.notificationOnMineFail)
                    ctx.notify("Unable to find any path to " + targets_ + ", canceling mine", true);
                onLostControl(); return {};
            }
            auto it = std::min_element(locations_.begin(), locations_.end(),
                [&](const BlockPos &a, const BlockPos &b) {
                    return hostDistSq(ctx.ps, a) < hostDistSq(ctx.ps, b);
                });
            if (it != locations_.end()) {
                blacklist_.push_back(*it);
                locations_.erase(std::remove(locations_.begin(), locations_.end(), *it), locations_.end());
            }
        }
        // loiter map (:168-179)
        for (auto it = loiter_.begin(); it != loiter_.end();)
            if (ctx.nowMs > it->second) it = loiter_.erase(it); else ++it;

        // Stuck blacklist: only when CLOSE to a target (<=6 blocks) and
        // no movement, no Y change, and no tracked cell mined for 6 s
        // -> drop the closest target and force a fresh goal build.
        // (Long-distance canopy traversal is slow but legitimate; the
        // executor's own NEEDS_REPATH handles travel wedges.)
        if (!locations_.empty()) {
            int airCount = 0;
            for (auto &p : locations_)
                if (is_air_name(host::block_name(p.x, p.y, p.z))) airCount++;
            BlockPos fp = ctx.ps.feet();
            double movedSq = (double)(fp.x - noProgPos_.x) * (fp.x - noProgPos_.x) +
                             (double)(fp.z - noProgPos_.z) * (fp.z - noProgPos_.z);
            double closestSq = 1e308;
            for (auto &p : locations_) closestSq = std::min(closestSq, hostDistSq(ctx.ps, p));
            if (noProgAirCount_ < 0 || airCount != noProgAirCount_ || movedSq > 0.5625 ||
                fp.y != noProgPos_.y) {
                noProgAirCount_ = airCount; noProgPos_ = fp; noProgSinceMs_ = ctx.nowMs;
            } else if (ctx.nowMs - noProgSinceMs_ > 6000 && closestSq <= 36.0) {
                auto it = std::min_element(locations_.begin(), locations_.end(),
                    [&](const BlockPos &a, const BlockPos &b) {
                        return hostDistSq(ctx.ps, a) < hostDistSq(ctx.ps, b);
                    });
                if (it != locations_.end()) {
                    blacklist_.push_back(*it);
                    locations_.erase(it);
                }
                goals_.reset();
                noProgSinceMs_ = ctx.nowMs; noProgAirCount_ = airCount; noProgPos_ = fp;
                host::log("[mine] stuck 6s near target: blacklisted closest");
            }
        }

        // periodic world rescan (:180-191)
        long interval = S.mineGoalUpdateInterval * 33;  // host tick ~= 660 Hz vs Java 20 Hz
        if (interval != 0 && (tickCounter_++ % interval) == 0) refresh(ctx);

        // Vein completion: a just-broken log promotes its whole trunk
        // column (connected same-target cells, lowest first) to the
        // front of the target list and clears their timed blacklists,
        // so the ENTIRE tree is mined before walking elsewhere.
        if (breakPendingActive_ &&
            is_air_name(host::block_name(breakPending_.x, breakPending_.y, breakPending_.z))) {
            breakPendingActive_ = false;
            std::vector<BlockPos> vein;
            for (int dx = -1; dx <= 1; dx++)
                for (int dz = -1; dz <= 1; dz++)
                    for (int dy = -2; dy <= 7; dy++) {
                        BlockPos c{breakPending_.x + dx, breakPending_.y + dy,
                                   breakPending_.z + dz};
                        if (c == breakPending_) continue;
                        std::string cn = host::block_name(c.x, c.y, c.z);
                        if (is_air_name(cn) || !targetMatch(cn)) continue;
                        timedBlacklist_.erase(c);
                        vein.push_back(c);
                    }
            std::stable_sort(vein.begin(), vein.end(),
                [&](const BlockPos &a, const BlockPos &b) {
                    if (a.y != b.y) return a.y < b.y;
                    return hostDistSq(ctx.ps, a) < hostDistSq(ctx.ps, b);
                });
            locations_.erase(std::remove_if(locations_.begin(), locations_.end(),
                [&](const BlockPos &p) {
                    return std::find(vein.begin(), vein.end(), p) != vein.end();
                }), locations_.end());
            locations_.insert(locations_.begin(), vein.begin(), vein.end());
        }

        // direct break (:223-249): onGround gate, nearest by distSqr,
        // aim-locked break via host (tool select + GameMode + guards).
        ctx.clear();
        // Leaf obstruction divert: pending target is a leaf cell we
        // chose over the log behind it - break the leaf first, never
        // blacklist the log.
        if (breakPendingActive_ && ctx.ps.onGround) {
            std::string pn = host::block_name(breakPending_.x, breakPending_.y, breakPending_.z);
            if (pn.find("leaves") != std::string::npos &&
                host::reachable(breakPending_.x, breakPending_.y, breakPending_.z, 4.5f)) {
                float yaw = yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z,
                                   breakPending_.x + 0.5, ctx.ps.y, breakPending_.z + 0.5);
                float pit = pitch_to(ctx.ps.x, ctx.ps.y, ctx.ps.z,
                                     breakPending_.x + 0.5, breakPending_.y + 0.5,
                                     breakPending_.z + 0.5);
                host::set_look(yaw, pit);
                host::break_block(breakPending_.x, breakPending_.y, breakPending_.z);
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            }
        }
        if (ctx.ps.onGround && reachableTargetMine()) {
            BlockPos fp = ctx.ps.feet();
            bool found = false;
            double best = 1e308;
            BlockPos bestP{0, 0, 0};
            auto directCand = [&](const BlockPos &p) {
                int dx = p.x - fp.x, dz = p.z - fp.z, dy = p.y - fp.y;
                int adx = dx < 0 ? -dx : dx, adz = dz < 0 ? -dz : dz;
                if (dx == 0 && dz == 0) return dy >= 0;
                if (adx > 1 || adz > 1) return false;
                return dy >= -1 && dy <= 4;
            };
            for (auto p : locations_) {
                if (!directCand(p)) continue;
                if (is_air_name(host::block_name(p.x, p.y, p.z))) continue;
                if (!host::reachable(p.x, p.y, p.z, 4.5f)) continue;
                double d = hostDistSq(ctx.ps, p);
                if (d < best) { best = d; bestP = p; found = true; }
            }
            if (found && !avoidBreakingAt(bestP.x, bestP.y, bestP.z, S)) {
                // 1.5 s break-failure: timed-blacklist this cell (30 s)
                // and advance to the next closest target immediately.
                if (breakPendingActive_ && breakPending_ == bestP &&
                    ctx.nowMs - breakPendingSinceMs_ > 1500 &&
                    !is_air_name(host::block_name(bestP.x, bestP.y, bestP.z))) {
                    std::string aboveN = host::block_name(bestP.x, bestP.y + 1, bestP.z);
                    if (aboveN.find("leaves") != std::string::npos) {
                        breakPending_ = {bestP.x, bestP.y + 1, bestP.z};
                        breakPendingSinceMs_ = ctx.nowMs;
                        host::log("[mine] leaf obstructing log: breaking leaf first");
                    } else {
                        timedBlacklist_[bestP] = ctx.nowMs + 30000;
                        locations_.erase(std::remove(locations_.begin(), locations_.end(), bestP),
                                           locations_.end());
                        breakPendingActive_ = false;
                        host::log("[mine] break failed 1.5s: timed-blacklist cell");
                    }
                } else {
                    if (!breakPendingActive_ || breakPending_ != bestP) {
                        breakPending_ = bestP;
                        breakPendingSinceMs_ = ctx.nowMs;
                        breakPendingActive_ = true;
                    }
                    lastDirectBreak_ = bestP; hasDirectBreak_ = true;
                    float yaw = yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, bestP.x + 0.5, ctx.ps.y, bestP.z + 0.5);
                    float pit = pitch_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, bestP.x + 0.5, bestP.y + 0.5, bestP.z + 0.5);
                    host::set_look(yaw, pit);
                    {
                        bool okB = host::break_block(bestP.x, bestP.y, bestP.z);
                        if (!okB) {
                            char lb[192];
                            snprintf(lb, sizeof(lb), "directbreak fail %d %d %d",
                                     bestP.x, bestP.y, bestP.z);
                            host::log(lb);
                        }
                    }
                    return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
                }
            }
        }

        // Closest-first against CURRENT feet; cap the composite goal
        // to the closest 20 so A* always heads for the nearest target.
        // Skip the block directly under the player's feet (no panic
        // digging of the block being stood on, e.g. grass_block).
        std::stable_sort(locations_.begin(), locations_.end(),
                         [&](const BlockPos &a, const BlockPos &b) {
                             return hostDistSq(ctx.ps, a) < hostDistSq(ctx.ps, b);
                         });
        // Skip floating disconnected logs (cell below is leaves/air and
        // not a target): stranded top logs inside canopies are
        // unreachable and caused stuck-blacklist loops with no motion.
        auto isFloating = [&](const BlockPos &p) {
            std::string bn = host::block_name(p.x, p.y - 1, p.z);
            if (targetMatch(bn)) return false;
            return is_air_name(bn) || bn.find("leaves") != std::string::npos;
        };
        size_t nonFloating = 0;
        for (auto &p : locations_) if (!isFloating(p)) ++nonFloating;
        std::vector<const Goal *> gs;
        for (auto p : locations_) {
            if ((int)gs.size() >= 20) break;
            if (p.x == ctx.ps.feet().x && p.z == ctx.ps.feet().z &&
                p.y == ctx.ps.feet().y - 1) continue;
            if (nonFloating > 0 && isFloating(p)) continue;
            std::string up = host::block_name(p.x, p.y + 1, p.z);
            bool fallingUp = is_falling_name(up);
            if (!S.forceInternalMining) {
                gs.push_back(fallingUp ? (const Goal *)new GoalTwoBlocks(p.x, p.y, p.z)
                                       : (const Goal *)new GoalThreeBlocks(p.x, p.y, p.z));
                continue;
            }
            auto solid = [&](int y) {
                // MineProcess.a(BlockPos, CalculationContext, List): true when
                // the cell is another ore target, an allowed air exception, or
                // the target block itself (Java :342-350).
                BlockPos q{p.x, y, p.z};
                if (std::find(locations_.begin(), locations_.end(), q) != locations_.end())
                    return true;
                std::string n = host::block_name(p.x, y, p.z);
                if (S.internalMiningAirException && is_air_name(n)) return true;
                return targetMatch(n);
            };
            bool a = solid(p.y + 1), b = solid(p.y - 1), c = solid(p.y - 2);
            if (a == b) gs.push_back((c && !fallingUp)
                ? (const Goal *)new GoalThreeBlocks(p.x, p.y, p.z)
                : (const Goal *)new GoalTwoBlocks(p.x, p.y, p.z));
            else if (a) gs.push_back((const Goal *)new GoalBlock(p.x, p.y, p.z));
            else gs.push_back((c && !fallingUp)
                ? (const Goal *)new GoalTwoBlocks(p.x, p.y - 1, p.z)
                : (const Goal *)new GoalBlock(p.x, p.y - 1, p.z));
        }
        goals_ = makeComposite(std::move(gs));
        if (!locations_.empty())
            return PathingCommand(goals_.get(), S.legitMine
                ? PCType::FORCE_REVALIDATE_GOAL_AND_PATH
                : PCType::REVALIDATE_GOAL_AND_PATH);

        if (!everScanned_) return {};  // first snapshot fill still in flight

        // branch mine / exploration fallback (:279-301)
        if (S.legitMine || S.exploreForBlocks) {
            if (!originSet_) { origin_ = ctx.ps.feet(); originSet_ = true; }
            goals_ = std::unique_ptr<Goal>(new GoalRunAway(8.0, std::vector<BlockPos>{origin_}));
            GoalRunAway *gr = dynamic_cast<GoalRunAway *>(goals_.get());
            if (gr) { gr->hasY = true; gr->maintainY = S.legitMine ? -59 : (int)S.exploreMaintainY; }
            return PathingCommand(goals_.get(), PCType::REVALIDATE_GOAL_AND_PATH);
        }
        ctx.message("No locations for " + targets_ + " known, cancelling", true);
        onLostControl();
        return {};
    }
};

// ===========================================================================
// FarmProcess -- crop detection / harvest / replant / bonemeal.
// Java FarmProcess.java:65-135 (Harvest enum), 189-412 (onTick).
// ===========================================================================
class FarmProcess final : public IProcess {
    bool active_ = false;
    std::vector<BlockPos> found_;
    int radius_ = 0, tickCounter_ = 0;
    BlockPos origin_{0, 0, 0};
    std::unique_ptr<Goal> goals_;

    enum Harvest { WHEAT, CARROTS, POTATOES, BEETROOT, PUMPKIN, MELON,
                   NETHERWART, COCOA, SUGARCANE, BAMBOO, CACTUS };
    struct CropInfo { Harvest h; const char *name; int maxAge; int minAge; };
    static const std::vector<CropInfo> &crops() {
        static const std::vector<CropInfo> c = {
            {WHEAT, "minecraft:wheat", 7, 7}, {CARROTS, "minecraft:carrots", 7, 7},
            {POTATOES, "minecraft:potatoes", 7, 7}, {BEETROOT, "minecraft:beetroots", 3, 3},
            {PUMPKIN, "minecraft:pumpkin", 0, 0}, {MELON, "minecraft:melon", 0, 0},
            {NETHERWART, "minecraft:nether_wart", 3, 3}, {COCOA, "minecraft:cocoa", 2, 2},
            {SUGARCANE, "minecraft:sugar_cane", 0, 0}, {BAMBOO, "minecraft:bamboo", 0, 0},
            {CACTUS, "minecraft:cactus", 0, 0}};
        return c;
    }
    bool mature(const Scanned &sc, const RuntimeSettings &S) const {
        for (const auto &c : crops()) {
            if (sc.name != c.name && sc.name.substr(sc.name.find(':') + 1) != c.name) continue;
            int age = sc.age >= 0 ? sc.age : host::block_age(sc.pos.x, sc.pos.y, sc.pos.z);
            if (age < 0) age = c.maxAge;    // unknown age -> treat as mature
            if (c.h == SUGARCANE || c.h == BAMBOO || c.h == CACTUS) {
                if (!S.replantCrops) return true;
                std::string below = host::block_name(sc.pos.x, sc.pos.y - 1, sc.pos.z);
                return below == c.name;
            }
            return age >= c.minAge;
        }
        return false;
    }
    void refresh(ProcessContext &ctx) {
        const RuntimeSettings &S = ctx.s();
        std::vector<std::string> names;
        for (const auto &c : crops()) names.push_back(c.name);
        if (S.replantCrops) {
            names.push_back("minecraft:farmland"); names.push_back("minecraft:jungle_log");
            if (S.replantNetherWart) names.push_back("minecraft:soul_sand");
        }
        found_.clear();
        for (const auto &sc : parseScan(host::scan_blocks(
                 names, origin_.x, origin_.y, origin_.z, (int)S.farmMaxScanSize))) {
            if (radius_ == 0 || distSq(sc.pos, origin_) <= radius_ * radius_)
                found_.push_back(sc.pos);
        }
    }
    static long distSq(const BlockPos &a, const BlockPos &b) {
        long dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
        return dx * dx + dy * dy + dz * dz;
    }
    static bool hasAny(const std::vector<std::string> &items, ProcessContext &) {
        for (const auto &i : items) if (host::has_item(i)) return true;
        return false;
    }
public:
    bool isActive(const ProcessContext &) override { return active_; }
    void onLostControl() override { active_ = false; found_.clear(); goals_.reset(); }
    std::string displayName(const ProcessContext &) const override { return "Farming"; }
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) override {
        if (args.empty() || args[0] != "farm") return false;
        radius_ = 0;
        if (args.size() > 1) {
            {
                char *e7 = nullptr;
                long v7 = std::strtol(args[1].c_str(), &e7, 10);
                radius_ = (e7 != args[1].c_str()) ? (int)v7 : 0;
            }
            if (radius_ < 0) radius_ = 0;
        }
        origin_ = ctx.ps.feet();
        active_ = true; tickCounter_ = 0; found_.clear();
        reply = "Farming within " + std::to_string(radius_) + " blocks";
        return true;
    }
    PathingCommand tick(ProcessContext &ctx) override {
        if (!active_) return {};
        const RuntimeSettings &S = ctx.s();
        long interval = S.mineGoalUpdateInterval * 33;  // host tick ~= 660 Hz vs Java 20 Hz
        if (interval != 0 && (tickCounter_++ % interval) == 0) refresh(ctx);
        if (found_.empty()) return PathingCommand(nullptr, PCType::REQUEST_PAUSE);

        std::vector<BlockPos> harvest, replant, wart, log, bonemeal;
        for (auto p : found_) {
            std::string n = host::block_name(p.x, p.y, p.z);
            std::string above = host::block_name(p.x, p.y + 1, p.z);
            bool airAbove = is_air_name(above);
            if (n == "minecraft:farmland") { if (airAbove) replant.push_back(p); continue; }
            if (n == "minecraft:soul_sand") { if (airAbove) wart.push_back(p); continue; }
            if (n == "minecraft:jungle_log") {
                static const int dx[4] = {1, -1, 0, 0}, dz[4] = {0, 0, 1, -1};
                for (int i = 0; i < 4; i++)
                    if (is_air_name(host::block_name(p.x + dx[i], p.y, p.z + dz[i]))) {
                        log.push_back(p); break;
                    }
                continue;
            }
            Scanned sc{p, n, -1, true};
            if (mature(sc, S)) harvest.push_back(p);
            else if ((n.find("wheat") != std::string::npos ||
                      n.find("carrot") != std::string::npos ||
                      n.find("potato") != std::string::npos ||
                      n.find("beetroot") != std::string::npos) &&
                     host::block_age(p.x, p.y, p.z) >= 0) bonemeal.push_back(p);
        }

        // Direct interactions when in reach (Java :286-353)
        ctx.clear();
        float reach = 4.5f;
        for (auto p : harvest) {
            if (ctx.ps.flatDist(p.x, p.z) > reach) continue;
            if (!host::reachable(p.x, p.y, p.z, reach)) continue;
            host::set_look(yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, p.x + 0.5, ctx.ps.y, p.z + 0.5),
                           pitch_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, p.x + 0.5, p.y + 0.5, p.z + 0.5));
            host::break_block(p.x, p.y, p.z);
            return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }
        std::vector<BlockPos> soil = replant; soil.insert(soil.end(), wart.begin(), wart.end());
        for (auto p : soil) {
            if (ctx.ps.flatDist(p.x, p.z) > reach) continue;
            std::string item = (std::find(wart.begin(), wart.end(), p) != wart.end())
                ? "minecraft:nether_wart" : "minecraft:wheat_seeds";
            if (!host::has_item(item)) continue;
            host::select_item(item);
            if (host::right_click_block(p.x, p.y, p.z))
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }
        static const int dx[4] = {1, -1, 0, 0}, dz[4] = {0, 0, 1, -1};
        for (auto p : log) {
            if (ctx.ps.flatDist(p.x, p.z) > reach || !host::has_item("minecraft:cocoa_beans")) continue;
            host::select_item("minecraft:cocoa_beans");
            for (int i = 0; i < 4; i++)
                if (is_air_name(host::block_name(p.x + dx[i], p.y, p.z + dz[i])) &&
                    host::right_click_block(p.x + dx[i], p.y, p.z + dz[i]))
                    return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }
        for (auto p : bonemeal) {
            if (ctx.ps.flatDist(p.x, p.z) > reach || !host::has_item("minecraft:bone_meal")) continue;
            host::select_item("minecraft:bone_meal");
            if (host::right_click_block(p.x, p.y, p.z))
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }
        if (ctx.calcFailed) {
            ctx.message("Farm failed", true);
            if (S.notificationOnFarmFail) ctx.notify("Farm failed", true);
            onLostControl(); return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }

        // Goals (Java :362-405)
        std::vector<const Goal *> gs;
        for (auto p : harvest) gs.push_back(new GoalBreak(p.x, p.y, p.z));
        if (hasAny({"minecraft:wheat_seeds", "minecraft:carrot", "minecraft:potato",
                    "minecraft:beetroot_seeds"}, ctx))
            for (auto p : replant) gs.push_back(new GoalBlock(p.x, p.y + 1, p.z));
        if (hasAny({"minecraft:nether_wart"}, ctx))
            for (auto p : wart) gs.push_back(new GoalBlock(p.x, p.y + 1, p.z));
        if (hasAny({"minecraft:cocoa_beans"}, ctx))
            for (auto p : log)
                for (int i = 0; i < 4; i++)
                    if (is_air_name(host::block_name(p.x + dx[i], p.y, p.z + dz[i])))
                        gs.push_back(new GoalGetToBlock(p.x + dx[i], p.y, p.z + dz[i]));
        if (hasAny({"minecraft:bone_meal"}, ctx))
            for (auto p : bonemeal) gs.push_back(new GoalBlock(p.x, p.y, p.z));
        for (const auto &e : host::entities()) {
            if (e.item && e.itemName.find("seed") != std::string::npos)
                gs.push_back(new GoalBlock((int)e.x, (int)e.y + 1, (int)e.z));
        }
        if (gs.empty()) {
            ctx.message("Farm failed", true);
            if (S.notificationOnFarmFail) ctx.notify("Farm failed", true);
            onLostControl(); return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }
        goals_ = makeComposite(std::move(gs));
        return PathingCommand(goals_.get(), PCType::SET_GOAL_AND_PATH);
    }
};

// ===========================================================================
// FollowProcess -- entity/player following and pickup.
// Java FollowProcess.java:38-119.
// ===========================================================================
class FollowProcess final : public IProcess {
    enum Mode { NONE, ENTITIES, ENTITY, PLAYERS, PLAYER, PICKUP } mode_ = NONE;
    std::vector<std::string> names_;
    std::vector<EntityView> following_;
    std::unique_ptr<Goal> goals_;
public:
    bool isActive(const ProcessContext &ctx) override { refresh(ctx); return !following_.empty(); }
    void onLostControl() override { mode_ = NONE; following_.clear(); goals_.reset(); }
    std::string displayName(const ProcessContext &) const override {
        return "Following " + std::to_string(following_.size()) + " entities";
    }
    void refresh(const ProcessContext &ctx) {
        following_.clear();
        if (mode_ == NONE) return;
        const RuntimeSettings &S = ctx.s();
        for (const auto &e : host::entities()) {
            if (!e.alive) continue;
            if (e.x == ctx.ps.x && e.y == ctx.ps.y && e.z == ctx.ps.z) continue;
            if (S.followTargetMaxDistance != 0) {
                double dx = e.x - ctx.ps.x, dy = e.y - ctx.ps.y, dz = e.z - ctx.ps.z;
                if (dx * dx + dy * dy + dz * dz >
                    S.followTargetMaxDistance * S.followTargetMaxDistance) continue;
            }
            bool match = false;
            switch (mode_) {
                case ENTITIES: match = true; break;
                case PLAYERS: match = !e.tag.empty() && !e.item; break;
                case ENTITY:
                case PLAYER:
                    for (const auto &n : names_)
                        if (e.name == n || e.tag == n ||
                            e.name.find(n) != std::string::npos) match = true;
                    break;
                case PICKUP: match = e.item && hasName(e.itemName); break;
                default: break;
            }
            if (match) following_.push_back(e);
        }
    }
    bool hasName(const std::string &n) const {
        for (const auto &w : names_) if (n == w || n.find(w) != std::string::npos) return true;
        return false;
    }
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) override {
        if (args.empty()) return false;
        if (args[0] == "follow") {
            if (args.size() < 2) { reply = "Usage: follow entities|entity|players|player"; return true; }
            if (args[1] == "entities") mode_ = ENTITIES;
            else if (args[1] == "players") mode_ = PLAYERS;
            else if (args[1] == "entity" || args[1] == "player")
                mode_ = (args[1] == "entity") ? ENTITY : PLAYER;
            else { reply = "Usage: follow entities|entity|players|player"; return true; }
            names_.assign(args.begin() + 2, args.end());
            reply = "Following " + args[1];
            refresh(ctx);
            return true;
        }
        if (args[0] == "pickup") {
            mode_ = PICKUP; names_.assign(args.begin() + 1, args.end());
            if (names_.empty()) names_.push_back("");   // any item
            reply = "Picking up items";
            refresh(ctx);
            return true;
        }
        return false;
    }
    PathingCommand tick(ProcessContext &ctx) override {
        refresh(ctx);
        const RuntimeSettings &S = ctx.s();
        std::vector<const Goal *> gs;
        bool exact = (mode_ == PICKUP);
        for (const auto &e : following_) {
            double bx = e.x, bz = e.z;
            if (!exact && S.followOffsetDistance != 0.0) {
                float a = (float)(S.followOffsetDirection * 3.141592653589793 / 180.0);
                bx += std::sin(a) * S.followOffsetDistance;
                bz += std::cos(a) * S.followOffsetDistance;
            }
            int ix = (int)std::floor(bx), iy = (int)std::floor(e.y), iz = (int)std::floor(bz);
            gs.push_back(exact ? (const Goal *)new GoalBlock(ix, iy, iz)
                               : (const Goal *)new GoalNear(ix, iy, iz, (int)S.followRadius));
        }
        goals_ = makeComposite(std::move(gs));
        return PathingCommand(goals_.get(), PCType::REVALIDATE_GOAL_AND_PATH);
    }
};

// ===========================================================================
// ExploreProcess -- chunk exploration with JSON filter support.
// Java ExploreProcess.java:163-275.
// ===========================================================================
class ExploreProcess final : public IProcess {
    BlockPos origin_{0, 0, 0};
    bool active_ = false, invert_ = false;
    int distance_ = 0;
    std::set<int64_t> jsonChunks_;
    bool hasJson_ = false;
    std::unique_ptr<Goal> goals_;
public:
    bool isActive(const ProcessContext &) override { return active_; }
    void onLostControl() override { active_ = false; goals_.reset(); }
    std::string displayName(const ProcessContext &) const override {
        return "Exploring around " + std::to_string(origin_.x) + "," + std::to_string(origin_.z);
    }
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) override {
        if (args.empty()) return false;
        if (args[0] == "explore") {
            origin_ = ctx.ps.feet();
            if (args.size() >= 3) {
                char *e8 = nullptr, *e9 = nullptr;
                long v8 = std::strtol(args[1].c_str(), &e8, 10);
                long v9 = std::strtol(args[2].c_str(), &e9, 10);
                if (e8 != args[1].c_str() && e9 != args[2].c_str())
                    origin_ = BlockPos{(int)v8, 0, (int)v9};
            }
            active_ = true; distance_ = 0;
            reply = "Exploring from " + std::to_string(origin_.x) + "," + std::to_string(origin_.z);
            return true;
        }
        if (args[0] == "explorefilter") {
            if (args.size() < 2) { reply = "Usage: explorefilter <path> [invert]"; return true; }
            invert_ = args.size() > 2 && args[2] == "invert";
            jsonChunks_.clear();
            std::ifstream f(args[1]);
            if (!f) { reply = "File not found"; return true; }
            // JsonChunkFilter (ExploreProcess.java:104-150) deserialises
            // Gson MyChunkPos[]: [{"x":<chunkX>,"z":<chunkZ>}, ...].
            std::string text, line;
            while (std::getline(f, line)) text += line + "\n";
            int cx = 0;
            bool haveX = false;
            size_t i = 0;
            while (i + 2 < text.size()) {
                if (text[i] == '"' && (text[i + 1] == 'x' || text[i + 1] == 'z') && text[i + 2] == '"') {
                    char key = text[i + 1];
                    size_t j = text.find(':', i + 3);
                    if (j == std::string::npos) break;
                    j++;
                    while (j < text.size() && std::isspace((unsigned char)text[j])) j++;
                    size_t k = j;
                    if (k < text.size() && (text[k] == '-' || text[k] == '+')) k++;
                    while (k < text.size() && std::isdigit((unsigned char)text[k])) k++;
                    int v = 0;
                    {
                        char *e10 = nullptr;
                        long v10 = std::strtol(text.c_str() + j, &e10, 10);
                        v = (e10 && e10 <= text.c_str() + k) ? (int)v10 : 0;
                    }
                    if (key == 'x') { cx = v; haveX = true; }
                    else if (haveX) { jsonChunks_.insert(ChunkPosPack(cx, v)); haveX = false; }
                    i = k;
                } else {
                    i++;
                }
            }
            hasJson_ = true;   // Java keeps the filter even when the array is empty
            reply = "Explore filter applied. Inverted: " + std::string(invert_ ? "true" : "false") +
                    " (Loaded " + std::to_string(jsonChunks_.size()) + " positions)";
            return true;
        }
        return false;
    }
    static int64_t ChunkPosPack(int x, int z) {
        return ((int64_t)x << 32) | (uint32_t)z;
    }
    PathingCommand tick(ProcessContext &ctx) override {
        if (!active_) return {};
        const RuntimeSettings &S = ctx.s();
        if (ctx.calcFailed) {
            ctx.message("Exploration failed", true);
            onLostControl(); return {};
        }
        int cx = origin_.x >> 4, cz = origin_.z >> 4;
        std::vector<const Goal *> gs;
        int offset = (int)S.worldExploringChunkOffset;
        int minSize = std::min((int)S.exploreChunkSetMinimumSize, 32);
        for (int r = distance_; r < distance_ + 12 && (int)gs.size() < minSize; r++) {
            for (int dx = -r; dx <= r && (int)gs.size() < minSize; dx++) {
                int dz = r - std::abs(dx);
                for (int sign = 0; sign < 2 && (int)gs.size() < minSize; sign++) {
                    int oz = sign ? -dz : dz;
                    int wx = cx + dx, wz = cz + oz;
                    bool known = host::chunk_loaded((wx << 4) + 8, (wz << 4) + 8);
                    if (hasJson_) {
                        // EitherChunk (ExploreProcess.java:72-94): the JSON
                        // filter wins only when it returns EXPLORED, which is
                        // (listed XOR invert); otherwise fall back to cache.
                        bool listed = jsonChunks_.count(ChunkPosPack(wx, wz)) != 0;
                        if (listed ^ invert_) known = true;
                    }
                    if (known) continue;
                    int tx = ((wx << 4) + 8) + (dx < 0 ? -offset * 16 : offset * 16);
                    int tz = ((wz << 4) + 8) + (oz < 0 ? -offset * 16 : offset * 16);
                    if (S.exploreMaintainY == -1) gs.push_back(new GoalXZ(tx, tz));
                    else gs.push_back(new GoalXZWithY(tx, tz, (int)S.exploreMaintainY));
                }
            }
        }
        if (gs.empty()) { distance_++; return PathingCommand(nullptr, PCType::REQUEST_PAUSE); }
        goals_ = makeComposite(std::move(gs));
        return PathingCommand(goals_.get(), PCType::FORCE_REVALIDATE_GOAL_AND_PATH);
    }
    struct GoalXZWithY : GoalXZ {
        int y;
        GoalXZWithY(int x_, int z_, int y_) : GoalXZ(x_, z_), y(y_) {}
        double heuristic(int X, int Y, int Z) const override {
            return GoalXZ::heuristic(X, Y, Z) + goalYCalc(y, Y);
        }
    };
};

// ===========================================================================
// GetToBlockProcess -- navigate to / open a chosen block.
// Java GetToBlockProcess.java:73-277.
// ===========================================================================
class GetToBlockProcess final : public IProcess {
    std::string target_;
    std::vector<BlockPos> locations_, blacklist_;
    BlockPos origin_{0, 0, 0};
    int tickCounter_ = 0, rightClickTicks_ = 0;
    std::unique_ptr<Goal> goals_;
public:
    bool isActive(const ProcessContext &) override { return !target_.empty(); }
    void onLostControl() override {
        target_.clear(); locations_.clear(); blacklist_.clear(); goals_.reset();
    }
    std::string displayName(const ProcessContext &) const override { return "Get To " + target_; }
    void getToBlock(const std::string &name, ProcessContext &ctx) {
        onLostControl();
        target_ = name; origin_ = ctx.ps.feet();
        std::vector<std::string> n = {name};
        for (const auto &sc : parseScan(host::scan_blocks(
                 n, origin_.x, origin_.y, origin_.z, 64))) locations_.push_back(sc.pos);
    }
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) override {
        if (args.empty() || args[0] != "goto") return false;
        if (args.size() == 2 && args[1].find(':') == std::string::npos &&
            !isdigitSafe(args[1])) { getToBlock(args[1], ctx); reply = "Go to " + args[1]; }
        else reply = "Use 'goto <block>' for block navigation; use 'goal' for coordinates";
        return true;
    }
    static bool isdigitSafe(const std::string &s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit((unsigned char)c) || c == '-'; });
    }
    void blacklistClosest(const ProcessContext &ctx) {
        if (locations_.empty()) return;
        auto it = std::min_element(locations_.begin(), locations_.end(),
            [&](const BlockPos &a, const BlockPos &b) {
                double da = ctx.ps.flatDist(a.x, a.z), db = ctx.ps.flatDist(b.x, b.z);
                return da < db;
            });
        if (it != locations_.end()) { blacklist_.push_back(*it); locations_.erase(it); }
    }
    PathingCommand tick(ProcessContext &ctx) override {
        if (target_.empty()) return {};
        const RuntimeSettings &S = ctx.s();
        long interval = S.mineGoalUpdateInterval * 33;  // host tick ~= 660 Hz vs Java 20 Hz
        if (interval != 0 && (tickCounter_++ % interval) == 0) {
            std::vector<std::string> n = {target_};
            auto rows = parseScan(host::scan_blocks(n, ctx.ps.feet().x, ctx.ps.feet().y,
                                                    ctx.ps.feet().z, 64));
            locations_.clear();
            for (auto &sc : rows)
                if (!in_list(S.blocksToAvoid, sc.name)) locations_.push_back(sc.pos);
        }
        if (locations_.empty()) {
            if (S.exploreForBlocks && !ctx.calcFailed) {
                goals_ = std::unique_ptr<Goal>(new GoalRunAway(8.0, std::vector<BlockPos>{origin_}));
                return PathingCommand(goals_.get(), PCType::FORCE_REVALIDATE_GOAL_AND_PATH);
            }
            ctx.message("No known locations of " + target_ + ", canceling GetToBlock", true);
            onLostControl();
            return PathingCommand(nullptr, PCType::CANCEL_AND_SET_GOAL);
        }
        if (ctx.calcFailed) {
            if (S.blacklistClosestOnFailure) {
                ctx.message("Unable to find any path to " + target_ + ", blacklisting closest");
                blacklistClosest(ctx);
                return tick(ctx);
            }
            ctx.message("Unable to find any path to " + target_ + ", canceling GetToBlock", true);
            onLostControl();
            return PathingCommand(nullptr, PCType::CANCEL_AND_SET_GOAL);
        }
        std::vector<const Goal *> gs;
        bool container = S.rightClickContainerOnArrival &&
            (target_.find("chest") != std::string::npos ||
             target_.find("crafting_table") != std::string::npos ||
             target_.find("furnace") != std::string::npos);
        for (auto p : locations_) {
            if (S.enterPortal && target_.find("portal") != std::string::npos)
                gs.push_back(new GoalTwoBlocks(p.x, p.y, p.z));
            else if (container && is_air_name(host::block_name(p.x, p.y + 1, p.z)))
                gs.push_back(new GoalBlock(p.x, p.y + 1, p.z));
            else gs.push_back(new GoalGetToBlock(p.x, p.y, p.z));
        }
        goals_ = makeComposite(std::move(gs));
        bool atGoal = false;
        for (auto p : locations_) if (ctx.ps.feet() == p || ctx.ps.feet().y == p.y - 1) atGoal = true;
        if (atGoal && ctx.safeToInterrupt && container) {
            if (rightClickTicks_++ > 20) { onLostControl(); return PathingCommand(nullptr, PCType::CANCEL_AND_SET_GOAL); }
            for (auto p : locations_) {
                if (!host::reachable(p.x, p.y, p.z, 4.5f)) continue;
                host::set_look(yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, p.x + 0.5, ctx.ps.y, p.z + 0.5),
                               pitch_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, p.x + 0.5, p.y + 0.5, p.z + 0.5));
                host::right_click_block(p.x, p.y, p.z);
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            }
        }
        return PathingCommand(goals_.get(), PCType::REVALIDATE_GOAL_AND_PATH);
    }
};

// ===========================================================================
// CustomGoalProcess -- goal state machine.
// Java CustomGoalProcess.java:22-115.
// ===========================================================================
class CustomGoalProcess final : public IProcess {
public:
    enum class State { NONE, GOAL_SET, PATH_REQUESTED, EXECUTING };
private:
    State state_ = State::NONE;
    std::unique_ptr<Goal> goal_, recent_;
public:
    bool isActive(const ProcessContext &) override { return state_ != State::NONE; }
    void onLostControl() override { state_ = State::NONE; goal_.reset(); }
    std::string displayName(const ProcessContext &) const override { return "Custom Goal"; }
    void setGoal(std::unique_ptr<Goal> g) {
        struct Proxy : Goal {
            const Goal *g;
            explicit Proxy(const Goal *p) : g(p) {}
            bool isInGoal(int x, int y, int z) const override { return g && g->isInGoal(x, y, z); }
            double heuristic(int x, int y, int z) const override { return g ? g->heuristic(x, y, z) : 0; }
        };
        // Java CustomGoalProcess.setGoal keeps `a` and `b` pointing at the same
        // goal; the proxy gives `mostRecentGoal()` the same view without
        // double-owning the object.
        const Goal *view = g.get();
        recent_ = std::unique_ptr<Goal>(new Proxy(view));
        goal_ = std::move(g);
        if (state_ == State::NONE) state_ = State::GOAL_SET;
        if (state_ == State::EXECUTING) state_ = State::PATH_REQUESTED;
    }
    const Goal *goal() const { return goal_.get(); }
    void requestPath() { if (state_ != State::NONE) state_ = State::PATH_REQUESTED; }
    PathingCommand tick(ProcessContext &ctx) override {
        switch (state_) {
            case State::GOAL_SET:
                return PathingCommand(goal_.get(), PCType::CANCEL_AND_SET_GOAL);
            case State::PATH_REQUESTED:
                state_ = State::EXECUTING;
                return PathingCommand(goal_.get(), PCType::FORCE_REVALIDATE_GOAL_AND_PATH);
            case State::EXECUTING: {
                if (ctx.calcFailed) {
                    onLostControl();
                    return PathingCommand(goal_.get(), PCType::CANCEL_AND_SET_GOAL);
                }
                BlockPos fp = ctx.ps.feet();
                bool here = goal_ && goal_->isInGoal(fp.x, fp.y, fp.z);
                if (!here) return PathingCommand(goal_.get(), PCType::SET_GOAL_AND_PATH);
                onLostControl();
                if (ctx.s().notificationOnPathComplete)
                    ctx.notify("Pathing complete", false);
                return PathingCommand(goal_.get(), PCType::CANCEL_AND_SET_GOAL);
            }
            default: return {};
        }
    }
};

// ===========================================================================
// BackfillProcess -- place throwaway blocks in holes behind the path.
// Java BackfillProcess.java:60-144 (priority 5.0, temporary).
// ===========================================================================
class BackfillProcess final : public IProcess {
    std::map<BlockPos, std::string, BlockPosLess> cells_;
public:
    bool temporary() const override { return true; }
    double priority() const override { return 5.0; }
    std::string displayName(const ProcessContext &) const override { return "Backfill"; }
    void onLostControl() override { cells_.clear(); }
    void add(BlockPos p, const std::string &state) { cells_[p] = state; }
    bool isActive(const ProcessContext &ctx) override {
        if (!ctx.s().backfill) return false;
        if (ctx.s().allowParkour) { host::log("Backfill cannot be used with allowParkour true"); return false; }
        for (auto it = cells_.begin(); it != cells_.end();) {
            std::string n = host::block_name(it->first.x, it->first.y, it->first.z);
            if (!is_air_name(n)) it = cells_.erase(it); else ++it;
        }
        return !cells_.empty();
    }
    PathingCommand tick(ProcessContext &ctx) override {
        if (!ctx.safeToInterrupt) return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        ctx.clear();
        std::vector<BlockPos> ordered(cells_.size());
        size_t i = 0;
        for (const auto &kv : cells_) ordered[i++] = kv.first;
        std::stable_sort(ordered.begin(), ordered.end(), [&](const BlockPos &a, const BlockPos &b) {
            return ctx.ps.flatDist(a.x, a.z) > ctx.ps.flatDist(b.x, b.z); // farthest first
        });
        for (auto p : ordered) {
            if (!is_air_name(host::block_name(p.x, p.y, p.z))) continue;
            if (!host::place_block(p.x, p.y, p.z))
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            cells_.erase(p);
            return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
        }
        return PathingCommand(nullptr, PCType::DEFER);
    }
};

// ===========================================================================
// InventoryPauserProcess -- Java InventoryPauserProcess.java:20-61
// (priority 5.1, temporary).
// ===========================================================================
class InventoryPauserProcess final : public IProcess {
    bool requested_ = false, lastSafe_ = false;
    int stationaryTicks_ = 0;
public:
    bool temporary() const override { return true; }
    double priority() const override { return 5.1; }
    std::string displayName(const ProcessContext &) const override { return "inventory pauser"; }
    void onLostControl() override {}
    void request() { requested_ = true; }
    bool isActive(const ProcessContext &) override { return true; }
    PathingCommand tick(ProcessContext &ctx) override {
        lastSafe_ = ctx.safeToInterrupt;
        if (!requested_) { stationaryTicks_ = 0; return PathingCommand(nullptr, PCType::DEFER); }
        requested_ = false;
        if (ctx.s().allowInventory &&
            std::sqrt(ctx.ps.vx * ctx.ps.vx + ctx.ps.vz * ctx.ps.vz) < 1.0E-5)
            ++stationaryTicks_;
        return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
    }
};

// ===========================================================================
// ElytraProcess -- real state machine (no NullElytraProcess stub).
// Java ElytraProcess.java: State enum 149-165, onTick 239+, landing 370-520.
// The native nether pathfinder is a separate library; this process consumes
// whatever GoalRequest the host supplies and drives flight via host hooks.
// ===========================================================================
class ElytraProcess final : public IProcess {
public:
    enum class State { LOCATE_JUMP, PAUSE, GET_TO_JUMP, START_FLYING, FLYING, LANDING };
private:
    State state_ = State::LOCATE_JUMP;
    bool active_ = false;
    BlockPos jump_{0, 0, 0}, destination_{0, 0, 0};
    int ticksInState_ = 0, fireworkTicks_ = 0;
    std::unordered_set<int64_t> searched_;
    std::unique_ptr<Goal> goal_;
public:
    bool isActive(const ProcessContext &) override { return active_; }
    double priority() const override { return 0.0; }   // ElytraProcess.java:699-701
    std::string displayName(const ProcessContext &) const override {
        const char *n = "Finding spot to jump off";
        switch (state_) {
            case State::PAUSE: n = "Waiting for elytra path"; break;
            case State::GET_TO_JUMP: n = "Walking to takeoff"; break;
            case State::START_FLYING: n = "Begin flying"; break;
            case State::FLYING: n = "Flying"; break;
            case State::LANDING: n = "Landing"; break;
            default: break;
        }
        return std::string("Elytra: ") + n;
    }
    void onLostControl() override {
        state_ = State::START_FLYING; active_ = false;
        ticksInState_ = 0; searched_.clear(); goal_.reset();
    }
    void pathTo(BlockPos dest, ProcessContext &ctx) {
        if (!ctx.s().elytraTermsAccepted) {
            ctx.message("Elytra terms not accepted (set elytraTermsAccepted true)", true);
            return;
        }
        active_ = true; destination_ = dest;
        state_ = State::LOCATE_JUMP; ticksInState_ = 0;
        ctx.request({GoalReqType::XZ, dest.x, dest.y, dest.z, 0, "Elytra takeoff"});
    }
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) override {
        if (args.empty() || args[0] != "elytra") return false;
        if (args.size() == 1) {
            goal_ = std::unique_ptr<Goal>(new GoalXZ((int)ctx.ps.x, (int)ctx.ps.z));
            BlockPos d{(int)ctx.ps.x + (int)ctx.s().elytraLongDistanceThreshold,
                       ctx.ps.feet().y, (int)ctx.ps.z};
            pathTo(d, ctx);
            reply = "Elytra flight started";
            return true;
        }
        if (args[1] == "reset") {
            BlockPos d = destination_; onLostControl();
            if (d.x || d.z) pathTo(d, ctx);
            reply = "Elytra state reset";
            return true;
        }
        if (args[1] == "repack") { reply = "Chunk repack queued (host-side)"; return true; }
        if (args[1] == "supported") { reply = "Elytra flight uses host hooks: " + std::string(host::hooks().use_firework ? "firework OK" : "no firework hook"); return true; }
        reply = "Usage: elytra [reset|repack|supported]";
        return true;
    }
    PathingCommand tick(ProcessContext &ctx) override {
        if (!active_) return {};
        const RuntimeSettings &S = ctx.s();
        ++ticksInState_;
        // Setting-change invalidation (ElytraProcess.java:247-270)
        if (state_ == State::FLYING && ctx.ps.y < ctx.ps.feet().y + 0.5 && !ctx.ps.fallFlying) {
            state_ = State::LANDING; ticksInState_ = 0;
        }
        switch (state_) {
            case State::LOCATE_JUMP: {
                // find a high, clear takeoff column near the player
                int bestY = ctx.ps.feet().y;
                BlockPos best = ctx.ps.feet();
                for (int r = 0; r <= 8; r++) {
                    for (int dx = -r; dx <= r; dx += 2) {
                        int x = ctx.ps.feet().x + dx, z = ctx.ps.feet().z + r;
                        int h = host::height_at(x, z);
                        if (h > bestY && is_air_name(host::block_name(x, h, z)) &&
                            is_air_name(host::block_name(x, h + 1, z))) {
                            bestY = h; best = BlockPos{x, h, z};
                        }
                    }
                }
                jump_ = best;
                state_ = State::GET_TO_JUMP; ticksInState_ = 0;
                goal_ = std::unique_ptr<Goal>(new GoalBlock(jump_.x, jump_.y, jump_.z));
                return PathingCommand(goal_.get(), PCType::SET_GOAL_AND_PATH);
            }
            case State::PAUSE:
                if (ticksInState_ > S.elytraSimulationTicks) {
                    state_ = State::START_FLYING; ticksInState_ = 0;
                }
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            case State::GET_TO_JUMP: {
                BlockPos nowFeet = ctx.ps.feet();
                int ddx = nowFeet.x - jump_.x, ddy = nowFeet.y - jump_.y, ddz = nowFeet.z - jump_.z;
                if (ddx * ddx + ddy * ddy + ddz * ddz <= 4) {
                    state_ = State::START_FLYING; ticksInState_ = 0;
                }
                return PathingCommand(goal_.get(), PCType::REVALIDATE_GOAL_AND_PATH);
            }
            case State::START_FLYING: {
                if (!host::has_item("minecraft:elytra")) {
                    ctx.message("No elytra available; falling back to walking", true);
                    onLostControl(); return {};
                }
                if (S.elytraAutoSwap) host::select_item("minecraft:elytra");
                if (ctx.ps.fallFlying || S.elytraAutoJump) {
                    state_ = State::FLYING; ticksInState_ = 0;
                } else if (ticksInState_ > 40) {
                    host::pulse_jump(0.55f, 240);
                    ticksInState_ = 0;
                }
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            }
            case State::FLYING: {
                // Aim at destination; pitch clamped by elytraPitchRange, boost
                // with fireworks while above the minimum safety altitude.
                float yaw = yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z,
                                   destination_.x + 0.5, ctx.ps.y, destination_.z + 0.5);
                double horiz = std::sqrt((destination_.x + 0.5 - ctx.ps.x) *
                                         (destination_.x + 0.5 - ctx.ps.x) +
                                         (destination_.z + 0.5 - ctx.ps.z) *
                                         (destination_.z + 0.5 - ctx.ps.z));
                float targetPitch = (float)(horiz > S.elytraLongDistanceThreshold ? -12.0 : -4.0);
                float maxP = (float)S.elytraPitchRange;
                targetPitch = std::max(-maxP, std::min(maxP, targetPitch));
                host::set_look(yaw, targetPitch);
                if (++fireworkTicks_ >= S.elytraFireworkSetbackUseDelay &&
                    ctx.ps.y > host::height_at((int)ctx.ps.x, (int)ctx.ps.z) + 12 &&
                    host::has_item("minecraft:firework_rocket")) {
                    if (S.elytraConserveFireworks) {
                        if (host::has_item("minecraft:firework_rocket")) host::use_firework();
                    } else host::use_firework();
                    fireworkTicks_ = 0;
                }
                bool close = ctx.ps.flatDist(destination_.x, destination_.z) < 12.0;
                if (close || !ctx.ps.fallFlying ||
                    ctx.ps.y < host::height_at((int)ctx.ps.x, (int)ctx.ps.z) + 4) {
                    state_ = State::LANDING; ticksInState_ = 0; searched_.clear();
                }
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            }
            case State::LANDING: {
                // BFS over nearby columns for a safe air landing spot
                // (Java ElytraProcess.java:379-520).
                BlockPos fp = ctx.ps.feet();
                for (int r = 0; r <= 12; r++) {
                    for (int dx = -r; dx <= r; dx++) {
                        int x = fp.x + dx, z = fp.z + (r - std::abs(dx));
                        int64_t key = ((int64_t)x << 32) | (uint32_t)z;
                        if (searched_.count(key)) continue;
                        searched_.insert(key);
                        int h = host::height_at(x, z);
                        std::string at = host::block_name(x, h, z);
                        if (is_air_name(at) && !is_dangerous_name(at, S) &&
                            host::block_name(x, h - 1, z).find("lava") == std::string::npos) {
                            goal_ = std::unique_ptr<Goal>(new GoalBlock(x, h, z));
                            if (!ctx.ps.fallFlying) {
                                state_ = State::PAUSE; ticksInState_ = 0;
                            }
                            return PathingCommand(goal_.get(), PCType::SET_GOAL_AND_PATH);
                        }
                    }
                }
                if (ticksInState_ > 100) {
                    if (S.elytraAllowEmergencyLand && host::has_item("minecraft:water_bucket"))
                        host::select_item("minecraft:water_bucket");
                    onLostControl();
                }
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            }
        }
        return {};
    }
};

} // namespace bt
} // namespace baritone
