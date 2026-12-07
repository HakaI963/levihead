#pragma once
// Baritone 1:1 core port (from baritone-meteor-26.3.jar decompiled sources).
// Cost/search logic mirrors the Java implementation; block classification is
// name-based (Bedrock getBlock returns names, not Java BlockState properties).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace baritone {

// ---------------- ActionCosts (verbatim constants) ----------------
static constexpr double WALK_ONE_BLOCK_COST = 4.63284688441047;
static constexpr double WALK_ONE_IN_WATER_COST = 9.09090909090909;
static constexpr double WALK_ONE_OVER_SOUL_SAND_COST = 9.26569376882094;
static constexpr double LADDER_UP_ONE_COST = 8.51063829787234;
static constexpr double LADDER_DOWN_ONE_COST = 6.666666666666667;
static constexpr double SNEAK_ONE_BLOCK_COST = 15.384615384615383;
static constexpr double SPRINT_ONE_BLOCK_COST = 3.563791874554526;
static constexpr double SPRINT_MULTIPLIER = 0.7692444761225944;
static constexpr double WALK_OFF_BLOCK_COST = 3.7062775075283763;
static constexpr double CENTER_AFTER_FALL_COST = 0.9265693768820937;
static constexpr double COST_INF = 1000000.0;

inline double velocityFn(int i) { return (std::pow(0.98, i) - 1.0) * (-3.92); }
inline double distanceToTicks(double d) {
    if (d == 0.0) return 0.0;
    double rem = d;
    int i = 0;
    while (true) {
        double v = velocityFn(i);
        if (rem <= v) return (double)i + rem / v;
        rem -= v;
        i++;
    }
}
inline const double *fallTable() {
    static double t[4097];
    static bool init = false;
    if (!init) { for (int i = 0; i < 4097; i++) t[i] = distanceToTicks(i); init = true; }
    return t;
}
inline double fallCost(int n) {
    if (n < 0) n = 0;
    if (n > 4096) n = 4096;
    return fallTable()[n];
}
inline double fall125() { return distanceToTicks(1.25); }
inline double fall025() { return distanceToTicks(0.25); }
inline double jumpOneCost() { return fall125() - fall025(); }

// ---------------- BetterBlockPos / hashing ----------------
struct BlockPos {
    int x = 0, y = 0, z = 0;
    bool operator==(const BlockPos &o) const { return x == o.x && y == o.y && z == o.z; }
    BlockPos above(int n = 1) const { return {x, y + n, z}; }
    BlockPos below(int n = 1) const { return {x, y - n, z}; }
    BlockPos offset(int dx, int dz) const { return {x + dx, y, z + dz}; }
};
inline int64_t longHash(int x, int y, int z) {
    // Java long arithmetic wraps modulo 2^64; use unsigned arithmetic.
    uint64_t ux = (uint64_t)(int64_t)x;
    uint64_t uy = (uint64_t)(int64_t)y;
    uint64_t uz = (uint64_t)(int64_t)z;
    uint64_t r = 2873465ULL * ((8734625ULL * (11206370049ULL + ux)) + uy) + uz;
    return (int64_t)r;
}
struct PosHash {
    size_t operator()(const BlockPos &p) const { return (size_t)longHash(p.x, p.y, p.z); }
};
// Internal snapshot key: exact packing (x,z 26 bits, y 12 bits).
inline int64_t snapKey(int x, int y, int z) {
    return (int64_t)std::hash<int64_t>{}(
        ((int64_t)(x & 0x3FFFFFF) << 38) | ((int64_t)(z & 0x3FFFFFF) << 12) | (uint64_t)(y & 0xFFF));
}

// ---------------- Block classification (by Bedrock name) ----------------
enum BFlag : uint8_t {
    BF_AIR = 1,        // walkthrough yes
    BF_PASSABLE = 2,   // walkthrough yes (plants etc.)
    BF_SOLID = 4,      // full solid cube
    BF_WATER = 8,
    BF_LAVA = 16,
    BF_CLIMBABLE = 32,
    BF_SLAB = 64,
    BF_STAIRS = 128,
};
struct BlockInfo {
    uint8_t flags = 0;
    float hardness = 1.5f;
    int nameId = -1; // index into Snapshot::names
};

inline bool has(const BlockInfo &b, uint8_t f) { return b.flags & f; }

inline float hardnessFor(const std::string &n) {
    auto has = [&](const char *s) { return n.find(s) != std::string::npos; };
    if (n == "air" || n == "cave_air" || n == "void_air") return 0.0f;
    if (has("bedrock")) return -1.0f; // unbreakable
    if (has("obsidian")) return 50.0f;
    if (has("leaves")) return 0.2f;
    if (has("grass") && !has("grass_block")) return 0.0f;
    if (has("sapling") || has("flower") || has("fern") || has("bush") || has("vine") ||
        has("kelp") || has("seagrass") || has("carpet") || has("snow"))
        return 0.0f;
    if (has("dirt") || has("grass_block") || has("sand") && !has("sandstone") ||
        has("gravel") || has("clay") || has("soul_sand") || has("mud") || has("podzol") ||
        has("mycelium") || has("farmland"))
        return 0.5f;
    if (has("sandstone") || has("red_sandstone")) return 0.8f;
    if (has("glass") || has("ice") || !has("packed_ice") && has("ice")) return 0.3f;
    if (has("diamond_ore")) return 5.0f;
    if (has("emerald_ore")) return 5.0f;
    if (has("ancient_debris")) return 30.0f;
    if (has("_ore")) return 3.0f;
    if (has("log") || has("wood") || has("planks") || has("bamboo") || has("chest") ||
        has("crafting_table") || has("bookshelf") || has("campfire"))
        return 2.0f;
    if (has("cobble") || has("stone_brick") || has("deepslate") || has("nether_brick"))
        return 2.0f;
    if (has("stone") || has("granite") || has("diorite") || has("andesite") ||
        has("brick") || has("terracotta") || has("concrete") || has("prismarine") ||
        has("basalt") || has("blackstone") || has("netherrack") && false)
        return 1.5f;
    if (has("netherrack")) return 0.4f;
    if (has("wool")) return 0.8f;
    return 1.5f;
}

inline BlockInfo classify(const std::string &fullName) {
    std::string n = fullName;
    const std::string pfx = "minecraft:";
    if (n.rfind(pfx, 0) == 0) n = n.substr(pfx.size());
    BlockInfo b;
    b.hardness = hardnessFor(n);
    auto eq = [&](const char *s) { return n == s; };
    auto has = [&](const char *s) { return n.find(s) != std::string::npos; };
    if (eq("air") || eq("cave_air") || eq("void_air")) { b.flags = BF_AIR; return b; }
    if (eq("water") || eq("flowing_water")) { b.flags = BF_WATER; return b; }
    if (eq("lava") || eq("flowing_lava")) { b.flags = BF_LAVA; return b; }
    if (eq("ladder") || eq("vine") || eq("weeping_vines") || eq("weeping_vines_plant") ||
        eq("hanging_roots") || eq("twisting_vines") || eq("twisting_vines_plant") ||
        eq("cave_vines") || eq("cave_vines_plant") || eq("spore_blossom"))
        b.flags |= BF_CLIMBABLE | BF_PASSABLE;
    if (has("slab")) b.flags |= BF_SLAB;
    if (has("stairs")) b.flags |= BF_STAIRS;
    // Passable decoration (walkthrough, not standable)
    bool plant = has("flower") || has("_sapling") || eq("sapling") || has("fern") ||
                 has("grass") && !eq("grass_block") || has("bush") ||
                 has("kelp") || eq("seagrass") || eq("dead_bush") ||
                 has("coral_fan") || has("torchflower") || eq("short_grass") ||
                 has("pitcher_plant") || has("seagrass");
    if (plant) b.flags |= BF_PASSABLE;
    // Full solid default for opaque blocks; carve out known non-solid shapes.
    bool nonSolid =
        has("slab") || has("stairs") || has("fence") || has("wall") ||
        has("door") || has("trapdoor") || has("gate") || has("carpet") ||
        has("snow") && !eq("snow_block") || has("ladder") || has("vine") ||
        has("pressure_plate") || has("button") || has("lever") || has("torch") ||
        has("lantern") || has("chain") || has("rail") || has("sign") ||
        has("hanging_sign") || has("bed") || has("flower_pot") || has("skull") ||
        has("head") || has("banner") || has("candle") || has("flower") ||
        has("sapling") || has("fern") || eq("lily_pad") || has("tripwire") ||
        eq("string") || has("tripwire_hook") || has("cobweb") || has("fire") ||
        has("soul_fire") || has("bubble_column") || has("powder_snow") ||
        has("scaffolding") || has("dripstone") || has("amethyst") ||
        has("azalea") || has("moss_carpet") || has("pointed_dripstone") ||
        has("chorus_plant") || has("chorus_flower") || has("bamboo") && !has("bamboo_block") ||
        has("kelp") || has("seagrass") || has("coral") && !has("coral_block") ||
        has("anvil") || has("grindstone") || has("lectern") || has("cauldron") ||
        has("composter") || has("end_rod") || has("lightning_rod") ||
        has("sculk_sensor") || has("calibrated_sculk_sensor");
    if (!nonSolid && !plant && !(b.flags & BF_CLIMBABLE)) b.flags |= BF_SOLID;
    return b;
}

// ---------------- Snapshot ----------------
struct Snapshot {
    std::unordered_map<int64_t, BlockInfo> cells;
    std::vector<std::string> names; // nameId -> full name
    int minY = -64, maxY = 320;
    int centerX = 0, centerZ = 0;
    bool has(int x, int y, int z) const { return cells.find(snapKey(x, y, z)) != cells.end(); }
    BlockInfo get(int x, int y, int z) const {
        auto it = cells.find(snapKey(x, y, z));
        if (it == cells.end()) { BlockInfo a; a.flags = 0; a.hardness = -1; return a; } // unknown/uncached
        return it->second;
    }
    const std::string &nameOf(const BlockInfo &b) const {
        static const std::string empty;
        if (b.nameId < 0 || (size_t)b.nameId >= names.size()) return empty;
        return names[b.nameId];
    }
};

// ---------------- Settings view ----------------
struct SettingsView {
    bool allowBreak = true, allowPlace = true, allowSprint = true;
    bool allowParkour = false, allowParkourPlace = false, allowParkourAscend = true;
    bool allowDiagonalDescend = false, allowDiagonalAscend = false, allowDownward = true;
    bool allowVines = false, allowWalkOnBottomSlab = true, allowWalkOnMagmaBlocks = false;
    bool assumeWalkOnWater = false, assumeWalkOnLava = false;
    bool avoidUpdatingFallingBlocks = true, strictLiquidCheck = false;
    bool allowPlaceInFluidsSource = true, allowPlaceInFluidsFlow = true;
    bool allowJumpAtBuildLimit = false, sprintAscends = true;
    double blockPlacementPenalty = 20.0, blockBreakAdditionalPenalty = 2.0;
    double jumpPenalty = 2.0, walkOnWaterOnePenalty = 3.0;
    double backtrackCostFavoringCoefficient = 0.5, costHeuristic = 3.563;
    int maxFallHeightNoWater = 3, maxFallHeightBucket = 20;
    int axisHeight = 120;
    long primaryTimeoutMS = 500, failureTimeoutMS = 2000;
    int pathingMaxChunkBorderFetch = 50;
    bool minimumImprovementRepropagation = true;
    std::vector<std::string> blocksToAvoid = {"minecraft:tripwire"};
    std::vector<std::string> allowBreakAnyway;
    std::vector<std::string> blocksToDisallowBreaking;
    bool hasThrowaway = false;     // solid block item in hotbar/inventory
    bool hasWaterBucket = false;   // water bucket in hotbar
};

// ---------------- CalculationContext ----------------
struct CalcContext {
    const Snapshot *snap = nullptr;
    SettingsView s;
    bool hasWaterBucket = false; // allowWaterBucketFall && water bucket in hotbar && overworld
    double waterCost = WALK_ONE_BLOCK_COST; // f141b with efficiency factor 1.0 default

    BlockInfo at(int x, int y, int z) const { return snap->get(x, y, z); }
    bool cached(int x, int y, int z) const { return snap->has(x, y, z); }
    const std::string &nameAt(int x, int y, int z) const { return snap->nameOf(at(x, y, z)); }

    // MovementHelper.h: full cube
    static bool isFullBlock(const BlockInfo &b) { return has(b, BF_SOLID); }
    static bool isWater(const BlockInfo &b) { return has(b, BF_WATER); }
    static bool isLava(const BlockInfo &b) { return has(b, BF_LAVA); }
    static bool isFluid(const BlockInfo &b) { return has(b, BF_WATER | BF_LAVA); }
    static bool isClimbable(const BlockInfo &b) { return has(b, BF_CLIMBABLE); }
    static bool isSlab(const BlockInfo &b) { return has(b, BF_SLAB); }
    static bool isStairs(const BlockInfo &b) { return has(b, BF_STAIRS); }
    static bool isFalling(const std::string &n) {
        return n == "sand" || n == "gravel" || n.size() > 15 &&
               n.compare(n.size() - 15, 15, "concrete_powder") == 0 || n == "dragon_egg" ||
               n == "anvil" || n == "chipped_anvil" || n == "damaged_anvil";
    }
    bool isDoor(const std::string &n) const { return n.find("_door") != std::string::npos; }
    bool isIronDoor(const std::string &n) const { return n == "minecraft:iron_door"; }
    bool isFenceGate(const std::string &n) const { return n.find("fence_gate") != std::string::npos; }
    bool isCarpet(const std::string &n) const { return n.find("carpet") != std::string::npos; }
    bool isSnow(const std::string &n) const { return n == "minecraft:snow"; }
    bool isDangerousName(const std::string &n) const {
        return n == "minecraft:cactus" || n == "minecraft:sweet_berry_bush" ||
               n == "minecraft:fire" || n == "minecraft:soul_fire" ||
               n == "minecraft:cobweb" || n == "minecraft:bubble_column" ||
               n == "minecraft:end_portal" ||
               (n == "minecraft:magma_block" && !s.allowWalkOnMagmaBlocks);
    }
    bool inList(const std::vector<std::string> &l, const std::string &n) const {
        return std::find(l.begin(), l.end(), n) != l.end();
    }

    // MovementHelper.a(BlockState) resolved (walkThrough)
    bool walkThroughAt(int x, int y, int z) const {
        BlockInfo b = at(x, y, z);
        std::string n = snap->nameOf(b);
        if (has(b, BF_AIR)) return true;
        if (isDoor(n) || isFenceGate(n)) return !isIronDoor(n);
        if (isCarpet(n) || isSnow(n)) return standableAt(x, y - 1, z); // Java MAYBE -> canWalkOn(below)
        if (isWater(b)) {
            if (s.assumeWalkOnWater) return false;
            BlockInfo above = at(x, y + 1, z);
            std::string an = snap->nameOf(above);
            if (isFluid(above) || an == "minecraft:lily_pad") return false;
            return true; // can swim through;
        }
        if (isLava(b)) return false;
        if (n == "minecraft:big_dripleaf" || n == "minecraft:powder_snow" || inList(s.blocksToAvoid, n))
            return false;
        if (isDangerousName(n)) return false;
        if (has(b, BF_SLAB) || n.find("trapdoor") != std::string::npos ||
            n == "minecraft:honey_block" || n == "minecraft:sweet_berry_bush" ||
            n == "minecraft:pointed_dripstone" || n.find("amethyst") != std::string::npos ||
            n.find("azalea") != std::string::npos || n.find("shulker_box") != std::string::npos ||
            n.find("skull") != std::string::npos || n == "minecraft:bubble_column" ||
            n == "minecraft:cocoa" || n == "minecraft:end_rod")
            return false;
        if (has(b, BF_PASSABLE)) return true;
        if (isClimbable(b)) return !s.allowVines || true; // ladders/vines passable for feet pos
        return false; // solid / pathfindable NO
    }

    // MovementHelper.c(BlockState) resolved (standable / canStandOn)
    bool standableAt(int x, int y, int z) const {
        BlockInfo b = at(x, y, z);
        std::string n = snap->nameOf(b);
        if (isDangerousName(n)) return false;
        if (isClimbable(b)) {
            if ((n == "minecraft:vine" || n.find("vines") != std::string::npos) && !s.allowVines &&
                n != "minecraft:ladder")
                return false;
            return true;
        }
        if (n == "minecraft:farmland" || n == "minecraft:dirt_path" ||
            n == "minecraft:grass_path" || n == "minecraft:soul_sand" ||
            n == "minecraft:chest" || n == "minecraft:trapped_chest" ||
            n == "minecraft:ender_chest")
            return true;
        if (isWater(b)) {
            // Java canWalkOn MAYBE resolution: standable iff above is water
            // XOR assumeWalkOnWater (lily pad / carpet above always true).
            std::string an = snap->nameOf(at(x, y + 1, z));
            if (an == "minecraft:lily_pad" || isCarpet(an)) return true;
            bool aboveWater = isWater(at(x, y + 1, z));
            return aboveWater != s.assumeWalkOnWater;
        }
        if (isLava(b)) return s.assumeWalkOnLava;
        if (isStairs(b)) return true;
        if (isSlab(b)) return true; // name-based: orientation unknown
        if (isFullBlock(b)) return true;
        return false;
    }

    // MovementHelper.m129b: dangerous to stand in/on (executor checks)
    bool dangerousAt(int x, int y, int z) const {
        BlockInfo b = at(x, y, z);
        if (isFluid(b)) return true;
        return isDangerousName(snap->nameOf(b));
    }

    bool replaceableAt(int x, int y, int z) const {
        BlockInfo b = at(x, y, z);
        std::string n = snap->nameOf(b);
        if (has(b, BF_AIR)) return true;
        if (isSnow(n)) return true; // layers==1 approx
        if (n == "minecraft:tall_grass" || n == "minecraft:large_fern" || n == "minecraft:short_grass")
            return true;
        return has(b, BF_PASSABLE) && !isWater(b) && !isLava(b);
    }

    // CalculationContext.placeCost (mo146a)
    double placeCost(int x, int y, int z) const {
        (void)x; (void)z;
        if (!s.allowPlace || !s.hasThrowaway) return COST_INF;
        BlockInfo b = at(x, y, z);
        bool fluidSource = isWater(b) || isLava(b);
        if (!s.allowPlaceInFluidsSource && fluidSource) return COST_INF;
        if (s.allowPlaceInFluidsFlow || !isFluid(b) || fluidSource) return s.blockPlacementPenalty;
        return COST_INF;
    }

    // CalculationContext break multiplier (b)
    double breakMult(const std::string &n) const {
        if (s.allowBreak || inList(s.allowBreakAnyway, n)) return 1.0;
        return COST_INF;
    }

    // MovementHelper.a(ctx,x,y,z,state,head): break cost
    double breakCost(int x, int y, int z, bool head) const {
        BlockInfo b = at(x, y, z);
        std::string n = snap->nameOf(b);
        if (walkThroughAt(x, y, z)) return 0.0;
        if (isFluid(b)) return COST_INF;
        double mult = breakMult(n);
        if (mult >= COST_INF) return COST_INF;
        if (inList(s.blocksToDisallowBreaking, n)) return COST_INF;
        // Java path break-cost has no falling-block INF here (that rule
        // lives in avoidBreaking neighbour checks, applied at execution).
        float hardness = b.hardness;
        if (hardness < 0) return COST_INF; // bedrock
        double speed = 1.0 / std::max(0.05f, hardness * 30.0f); // hand mining, blocks/tick
        if (speed <= 0) return COST_INF;
        double cost = (1.0 / speed + s.blockBreakAdditionalPenalty) * mult;
        if (head) {
            BlockInfo above = at(x, y + 1, z);
            if (isFalling(snap->nameOf(above))) cost += breakCost(x, y + 1, z, true);
        }
        return cost;
    }
};

// ---------------- Goals ----------------
struct Goal {
    virtual ~Goal() = default;
    virtual bool isInGoal(int x, int y, int z) const = 0;
    virtual double heuristic(int x, int y, int z) const = 0;
};
inline double goalXZCalc(double dx, double dz, double costHeuristic) {
    double adx = std::fabs(dx), adz = std::fabs(dz);
    double mn = std::min(adx, adz), mx = std::max(adx, adz);
    return ((mn * std::sqrt(2.0)) + (mx - mn)) * costHeuristic;
}
inline double goalYCalc(int level, int y) {
    if (y > level) return (fallCost(2) / 2.0) * (double)(y - level);
    if (y < level) return (double)(level - y) * jumpOneCost();
    return 0.0;
}
struct GoalBlock : Goal {
    int x, y, z;
    GoalBlock(int x_, int y_, int z_) : x(x_), y(y_), z(z_) {}
    bool isInGoal(int X, int Y, int Z) const override { return X == x && Y == y && Z == z; }
    double heuristic(int X, int Y, int Z) const override {
        return goalYCalc(y, Y) + goalXZCalc(X - x, Z - z, 3.563);
    }
};
struct GoalXZ : Goal {
    int x, z; double ch = 3.563;
    GoalXZ(int x_, int z_, double ch_ = 3.563) : x(x_), z(z_), ch(ch_) {}
    bool isInGoal(int X, int, int Z) const override { return X == x && Z == z; }
    double heuristic(int X, int, int Z) const override { return goalXZCalc(X - x, Z - z, ch); }
};
struct GoalYLevel : Goal {
    int level;
    explicit GoalYLevel(int l) : level(l) {}
    bool isInGoal(int, int Y, int) const override { return Y == level; }
    double heuristic(int, int Y, int) const override { return goalYCalc(level, Y); }
};
struct GoalNear : Goal {
    int x, y, z, rangeSq;
    GoalNear(int x_, int y_, int z_, int r) : x(x_), y(y_), z(z_), rangeSq(r * r) {}
    bool isInGoal(int X, int Y, int Z) const override {
        int dx = X - x, dy = Y - y, dz = Z - z;
        return dx * dx + dy * dy + dz * dz <= rangeSq;
    }
    double heuristic(int X, int Y, int Z) const override {
        return goalYCalc(y, Y) + goalXZCalc(X - x, Z - z, 3.563);
    }
};
struct GoalTwoBlocks : Goal {
    int x, y, z;
    GoalTwoBlocks(int x_, int y_, int z_) : x(x_), y(y_), z(z_) {}
    bool isInGoal(int X, int Y, int Z) const override {
        return X == x && (Y == y || Y == y - 1) && Z == z;
    }
    double heuristic(int X, int Y, int Z) const override {
        int dy = (Y - y < 0) ? (Y - y) : 0;
        return goalYCalc(0, dy) + goalXZCalc(X - x, Z - z, 3.563);
    }
};
struct GoalGetToBlock : Goal {
    int x, y, z;
    GoalGetToBlock(int x_, int y_, int z_) : x(x_), y(y_), z(z_) {}
    bool isInGoal(int X, int Y, int Z) const override {
        int dy = Y - y;
        return std::abs(X - x) + std::abs(dy < 0 ? dy + 1 : dy) + std::abs(Z - z) <= 1;
    }
    double heuristic(int X, int Y, int Z) const override {
        int dy = Y - y;
        int adj = dy < 0 ? dy + 1 : dy;
        return goalYCalc(0, adj) + goalXZCalc(X - x, Z - z, 3.563);
    }
};
struct GoalComposite : Goal {
    std::vector<const Goal *> goals;
    bool isInGoal(int X, int Y, int Z) const override {
        for (auto g : goals) if (g->isInGoal(X, Y, Z)) return true;
        return false;
    }
    double heuristic(int X, int Y, int Z) const override {
        double m = 1e18;
        for (auto g : goals) m = std::min(m, g->heuristic(X, Y, Z));
        return m;
    }
};
struct GoalInverted : Goal {
    const Goal *origin;
    explicit GoalInverted(const Goal *g) : origin(g) {}
    bool isInGoal(int, int, int) const override { return false; }
    double heuristic(int X, int Y, int Z) const override { return -origin->heuristic(X, Y, Z); }
};
struct GoalAxis : Goal {
    int axisHeight = 120; double ch = 3.563;
    bool isInGoal(int X, int Y, int Z) const override {
        return Y == axisHeight && (X == 0 || Z == 0 || std::abs(X) == std::abs(Z));
    }
    double heuristic(int X, int Y, int Z) const override {
        double ax = std::abs(X), az = std::abs(Z);
        double m = std::min(ax, std::min(az, (std::max(ax, az) - std::min(ax, az)) * (std::sqrt(2.0) / 2.0)));
        return m * ch + goalYCalc(axisHeight, Y);
    }
};
struct GoalStrictDirection : Goal {
    int x, y, z, dx, dz;
    GoalStrictDirection(int x_, int y_, int z_, int dx_, int dz_) : x(x_), y(y_), z(z_), dx(dx_), dz(dz_) {}
    bool isInGoal(int, int, int) const override { return false; }
    double heuristic(int X, int Y, int Z) const override {
        return (double)(-(((X - x) * dx) + ((Z - z) * dz)) * 100) +
               (double)((std::abs((X - x) * dz) + std::abs((Z - z) * dx)) * 1000) +
               (double)(std::abs(Y - y) * 1000);
    }
};
struct GoalRunAway : Goal {
    std::vector<BlockPos> from;
    int distanceSq;
    bool hasY = false; int maintainY = 0;
    GoalRunAway(double d, std::vector<BlockPos> f) : from(std::move(f)), distanceSq((int)(d * d)) {}
    bool isInGoal(int X, int Y, int Z) const override {
        if (hasY && Y != maintainY) return false;
        for (auto &p : from) {
            int dx = X - p.x, dz = Z - p.z;
            if (dx * dx + dz * dz < distanceSq) return false;
        }
        return true;
    }
    double heuristic(int X, int Y, int Z) const override {
        double m = 1e18;
        for (auto &p : from) m = std::min(m, goalXZCalc(p.x - X, p.z - Z, 3.563));
        double r = -m;
        if (hasY) r = r * 0.6 + goalYCalc(maintainY, Y) * 1.5;
        return r;
    }
};

// ---------------- Movements (cost calculators) ----------------
struct MoveResult {
    int x = 0, y = 0, z = 0;
    double cost = COST_INF;
    bool valid() const { return cost < COST_INF; }
};
enum class MoveType { Traverse, Ascend, Descend, Diagonal, Fall, Downward, Pillar, Parkour };
struct MoveNames {
    static const char *str(MoveType t) {
        switch (t) {
            case MoveType::Traverse: return "Traverse";
            case MoveType::Ascend: return "Ascend";
            case MoveType::Descend: return "Descend";
            case MoveType::Diagonal: return "Diagonal";
            case MoveType::Fall: return "Fall";
            case MoveType::Downward: return "Downward";
            case MoveType::Pillar: return "Pillar";
            case MoveType::Parkour: return "Parkour";
        }
        return "?";
    }
};

inline bool anyNeighborStandable(const CalcContext &ctx, int x, int y, int z, int srcX, int srcZ) {
    static const int dirs[5][3] = {{0,1,0},{0,-1,0},{1,0,0},{-1,0,0},{0,0,1}};
    // Movement.a directions: down, up, north, south, east, west equivalents checked at same y level of support cell
    (void)dirs;
    const int off[5][2] = {{0,1},{0,-1},{1,0},{-1,0},{0,0}};
    for (auto &o : off) {
        int nx = x + o[0], nz = z + o[1];
        if (nx == srcX && nz == srcZ) continue;
        if (o[0] == 0 && o[1] == 0) continue;
        if (ctx.standableAt(nx, y, nz)) return true;
    }
    // also above/below neighbors via walkthrough-support check
    if (ctx.standableAt(x, y + 1, z)) return true;
    if (ctx.standableAt(x, y - 1, z)) return true;
    return false;
}

// MovementTraverse.calculateCost
inline MoveResult traverseCost(const CalcContext &ctx, int sx, int sy, int sz, int dx, int dz) {
    MoveResult r; r.x = dx; r.y = sy; r.z = dz;
    BlockInfo head = ctx.at(dx, sy + 1, dz);
    BlockInfo feet = ctx.at(dx, sy, dz);
    BlockInfo below = ctx.at(dx, sy - 1, dz);
    BlockInfo srcBelow = ctx.at(sx, sy - 1, sz);
    std::string belowName = ctx.snap->nameOf(below);
    std::string srcBelowName = ctx.snap->nameOf(srcBelow);
    bool srcStand = ctx.standableAt(sx, sy - 1, sz);
    bool z = srcStand && !ctx.s.assumeWalkOnWater && ctx.standableAt(dx, sy - 1, dz);
    if (z || ctx.standableAt(dx, sy - 1, dz)) {
        double cost = WALK_ONE_BLOCK_COST;
        bool inWater = false, magma = false;
        if (CalcContext::isWater(head) || CalcContext::isWater(feet)) {
            cost = ctx.waterCost; inWater = true;
        } else {
            if (belowName == "minecraft:soul_sand") cost = 6.949270326615705;
            else if (!z && belowName == "minecraft:water") cost = WALK_ONE_BLOCK_COST + ctx.s.walkOnWaterOnePenalty;
            if (srcBelowName == "minecraft:soul_sand") cost += 2.316423442205235;
            else if (ctx.s.allowWalkOnMagmaBlocks && srcBelowName == "minecraft:magma_block") {
                magma = true; cost += 5.375884250102457;
            }
        }
        double bf = ctx.breakCost(dx, sy, dz, false);
        if (bf >= COST_INF) return r;
        double bh = ctx.breakCost(dx, sy + 1, dz, true);
        if (bf != 0.0 || bh != 0.0) {
            if (CalcContext::isClimbable(srcBelow)) { bf *= 5.0; bh *= 5.0; }
            r.cost = cost + bf + bh;
            return r;
        }
        if (!inWater && !magma && ctx.s.allowSprint) cost *= SPRINT_MULTIPLIER;
        r.cost = cost;
        return r;
    }
    // bridging
    if (CalcContext::isClimbable(srcBelow) || !ctx.replaceableAt(dx, sy - 1, dz)) return r;
    bool waters = CalcContext::isWater(head) || CalcContext::isWater(feet);
    if (CalcContext::isWater(below) && waters) return r;
    double place = ctx.placeCost(dx, sy - 1, dz);
    if (place >= COST_INF) return r;
    double bf = ctx.breakCost(dx, sy, dz, false);
    if (bf >= COST_INF) return r;
    double bh = ctx.breakCost(dx, sy + 1, dz, true);
    double base = waters ? ctx.waterCost : WALK_ONE_BLOCK_COST;
    if (anyNeighborStandable(ctx, dx, sy - 1, dz, sx, sz)) {
        r.cost = base + place + bf + bh;
        return r;
    }
    if (srcBelowName == "minecraft:soul_sand") return r;
    if (CalcContext::isSlab(srcBelow) || !srcStand) {
        // bottom-slab approx: slab source treated as INF unless slab dest conditions (name-based)
        if (CalcContext::isSlab(srcBelow)) return r;
        if (!srcStand) return r;
    }
    std::string srcName = ctx.snap->nameOf(ctx.at(sx, sy, sz));
    if ((srcName == "minecraft:lily_pad" || srcName.find("carpet") != std::string::npos) &&
        CalcContext::isFluid(ctx.at(sx, sy - 1, sz)))
        return r;
    r.cost = base * 3.3207692307692307 + place + bf + bh;
    return r;
}

// MovementAscend.calculateCost
inline MoveResult ascendCost(const CalcContext &ctx, int sx, int sy, int sz, int dx, int dz) {
    MoveResult r; r.x = dx; r.y = sy + 1; r.z = dz;
    BlockInfo destBelow = ctx.at(dx, sy, dz);
    double place = 0.0;
    if (!ctx.standableAt(dx, sy, dz)) {
        place = ctx.placeCost(dx, sy, dz);
        if (place >= COST_INF || !ctx.replaceableAt(dx, sy, dz)) return r;
        if (!anyNeighborStandable(ctx, dx, sy, dz, sx, sz)) return r;
    }
    BlockInfo srcBelow = ctx.at(sx, sy - 1, sz);
    if (CalcContext::isClimbable(srcBelow)) return r;
    std::string destName = ctx.snap->nameOf(destBelow);
    double base;
    if (destName == "minecraft:soul_sand") base = WALK_ONE_OVER_SOUL_SAND_COST;
    else if (destName == "minecraft:magma_block") base = SNEAK_ONE_BLOCK_COST;
    else base = std::max(jumpOneCost(), WALK_ONE_BLOCK_COST);
    double total = base + ctx.s.jumpPenalty + place;
    double b1 = ctx.breakCost(sx, sy + 2, sz, false);
    double b2 = ctx.breakCost(dx, sy + 2, dz, true);
    if (b1 >= COST_INF || b2 >= COST_INF) return r;
    total += b1 + b2;
    if (total >= COST_INF) return r;
    r.cost = total;
    return r;
}

// MovementFall scan (shared by Descend/Fall)
inline bool fallScan(const CalcContext &ctx, int srcY, int dx, int dz, double breakExtra,
                     MoveResult &out) {
    // Walk down from srcY-2 looking for a landing.
    for (int y = srcY - 2; y >= ctx.snap->minY; y--) {
        int fallH = (srcY - 1) - y; // blocks fallen to stand at y+1
        BlockInfo b = ctx.at(dx, y, dz);
        std::string n = ctx.snap->nameOf(b);
        double cost = WALK_OFF_BLOCK_COST + fallCost(fallH + 1) + breakExtra;
        if (CalcContext::isWater(b)) {
            if (!ctx.walkThroughAt(dx, y, dz)) return false;
            if (ctx.s.assumeWalkOnWater) return false;
            if (!ctx.standableAt(dx, y - 1, dz)) return false;
            out.x = dx; out.y = y; out.z = dz; out.cost = cost;
            return false;
        }
        if (CalcContext::isClimbable(b)) {
            // ladder segment: continue scanning (cost handled approx by fall table)
            continue;
        }
        if (ctx.standableAt(dx, y, dz)) {
            if (CalcContext::isSlab(b)) return false;
            if (fallH <= ctx.s.maxFallHeightNoWater + 1) {
                out.x = dx; out.y = y + 1; out.z = dz; out.cost = cost;
                return false;
            }
            if (ctx.hasWaterBucket && ctx.s.allowPlace && fallH <= ctx.s.maxFallHeightBucket + 1) {
                out.x = dx; out.y = y + 1; out.z = dz;
                out.cost = cost + ctx.s.blockPlacementPenalty;
                return true; // needs water bucket
            }
            return false;
        }
        if (!ctx.walkThroughAt(dx, y, dz)) return false;
    }
    return false;
}

// MovementDescend.apply
inline MoveResult descendCost(const CalcContext &ctx, int sx, int sy, int sz, int dx, int dz) {
    MoveResult r;
    double bBelow = ctx.breakCost(dx, sy - 1, dz, false);
    double bFeet = ctx.breakCost(dx, sy, dz, false);
    double bHead = ctx.breakCost(dx, sy + 1, dz, true);
    if (bBelow + bFeet + bHead >= COST_INF) return r;
    BlockInfo srcBelow = ctx.at(sx, sy - 1, sz);
    if (CalcContext::isClimbable(srcBelow)) return r;
    if (!ctx.standableAt(dx, sy - 2, dz)) {
        MoveResult fr;
        fallScan(ctx, sy, dx, dz, bBelow + bFeet + bHead, fr);
        fr.x = dx; fr.z = dz;
        return fr;
    }
    BlockInfo destBelow = ctx.at(dx, sy - 1, dz);
    std::string dn = ctx.snap->nameOf(destBelow);
    if (dn == "minecraft:ladder" || dn == "minecraft:vine" || ctx.walkThroughAt(dx, sy - 1, dz))
        return r;
    double cost = WALK_OFF_BLOCK_COST;
    if (ctx.snap->nameOf(srcBelow) == "minecraft:soul_sand") cost = 7.4125550150567525;
    cost += bBelow + bFeet + bHead;
    cost += std::max(fallCost(1), CENTER_AFTER_FALL_COST);
    if (ctx.snap->nameOf(srcBelow) == "minecraft:soul_sand") cost = 7.4125550150567525 + bBelow + bFeet + bHead + std::max(fallCost(1), CENTER_AFTER_FALL_COST);
    r.x = dx; r.y = sy - 1; r.z = dz; r.cost = cost;
    return r;
}

// MovementDiagonal.apply (approximation of decompiled corner logic)
inline MoveResult diagonalCost(const CalcContext &ctx, int sx, int sy, int sz, int dx, int dz) {
    MoveResult r;
    const double SQRT2 = std::sqrt(2.0);
    if (!ctx.walkThroughAt(dx, sy + 1, dz)) return r;
    BlockInfo destFeet = ctx.at(dx, sy, dz);
    bool ascendDiag = false, descendDiag = false;
    if (ctx.walkThroughAt(dx, sy, dz)) {
        bool srcStand = ctx.standableAt(sx, sy - 1, sz);
        bool destStand = ctx.standableAt(dx, sy - 1, dz);
        if (!srcStand || !destStand) {
            descendDiag = true;
            if (!ctx.s.allowDiagonalDescend || !ctx.standableAt(dx, sy - 2, dz) ||
                !ctx.walkThroughAt(dx, sy - 1, dz))
                return r;
        }
        (void)destFeet;
    } else {
        ascendDiag = true;
        if (!ctx.s.allowDiagonalAscend || !ctx.walkThroughAt(sx, sy + 2, sz) ||
            !ctx.standableAt(dx, sy, dz) || !ctx.walkThroughAt(dx, sy + 2, dz))
            return r;
    }
    // Corner columns must be passable at feet, and not dangerous.
    int cx1 = sx, cz1 = dz, cx2 = dx, cz2 = sz;
    if (ctx.dangerousAt(cx1, sy, cz1) || ctx.dangerousAt(cx2, sy, cz2)) return r;
    double cost = WALK_ONE_BLOCK_COST;
    BlockInfo destBelow = ctx.at(dx, sy - 1, dz);
    std::string dbn = ctx.snap->nameOf(destBelow);
    if (dbn == "minecraft:soul_sand") cost = 6.949270326615705;
    else if (ctx.s.allowWalkOnMagmaBlocks && dbn == "minecraft:magma_block") cost = 10.008731134512928;
    else if (dbn == "minecraft:water") cost = WALK_ONE_BLOCK_COST + ctx.s.walkOnWaterOnePenalty * SQRT2;
    if (ctx.snap->nameOf(ctx.at(sx, sy - 1, sz)) == "minecraft:soul_sand") cost += 2.316423442205235;
    double breaks = 0.0;
    breaks += ctx.breakCost(cx1, sy, cz1, false);
    breaks += ctx.breakCost(cx2, sy, cz2, false);
    breaks += ctx.breakCost(cx1, sy + 1, cz1, true);
    breaks += ctx.breakCost(cx2, sy + 1, cz2, true);
    if (breaks >= COST_INF) return r;
    // At least one corner column must be fully walkthrough (feet+head) unless breaks cover it.
    bool c1clear = ctx.walkThroughAt(cx1, sy, cz1) && ctx.walkThroughAt(cx1, sy + 1, cz1);
    bool c2clear = ctx.walkThroughAt(cx2, sy, cz2) && ctx.walkThroughAt(cx2, sy + 1, cz2);
    if (!c1clear && !c2clear && breaks == 0.0) return r;
    r.x = dx; r.z = dz;
    r.y = sy + (ascendDiag ? 1 : (descendDiag ? -1 : 0));
    r.cost = cost * SQRT2 + (ascendDiag ? jumpOneCost() : 0.0) + breaks;
    return r;
}

// MovementDownward.calculateCost
inline MoveResult downwardCost(const CalcContext &ctx, int sx, int sy, int sz) {
    MoveResult r; r.x = sx; r.y = sy - 1; r.z = sz;
    if (!ctx.s.allowDownward || !ctx.standableAt(sx, sy - 2, sz)) return r;
    BlockInfo b = ctx.at(sx, sy - 1, sz);
    std::string n = ctx.snap->nameOf(b);
    if (n == "minecraft:ladder" || n == "minecraft:vine") { r.cost = LADDER_DOWN_ONE_COST; return r; }
    double bc = ctx.breakCost(sx, sy - 1, sz, false);
    if (bc >= COST_INF) return r;
    r.cost = fallCost(1) + bc;
    return r;
}

// MovementPillar.calculateCost
inline MoveResult pillarCost(const CalcContext &ctx, int sx, int sy, int sz) {
    MoveResult r; r.x = sx; r.y = sy + 1; r.z = sz;
    BlockInfo feet = ctx.at(sx, sy, sz);
    BlockInfo below = ctx.at(sx, sy - 1, sz);
    bool climb = CalcContext::isClimbable(feet);
    if (!climb) {
        if (CalcContext::isClimbable(below)) return r;
        if (CalcContext::isSlab(below)) return r; // bottom slab approx by name
    }
    BlockInfo above2 = ctx.at(sx, sy + 2, sz);
    std::string a2n = ctx.snap->nameOf(above2);
    if (a2n.find("fence_gate") != std::string::npos) return r;
    if (CalcContext::isWater(above2) && CalcContext::isWater(feet) &&
        CalcContext::isWater(ctx.at(sx, sy + 1, sz)))
        { r.cost = LADDER_UP_ONE_COST; return r; }
    double place = 0.0;
    if (!climb) {
        place = ctx.placeCost(sx, sy, sz);
        if (place >= COST_INF) return r;
    }
    double bc = ctx.breakCost(sx, sy + 2, sz, true);
    if (bc >= COST_INF) return r;
    if (climb) { r.cost = LADDER_UP_ONE_COST + bc * 5.0; return r; }
    r.cost = jumpOneCost() + place + ctx.s.jumpPenalty + bc;
    return r;
}

// MovementParkour.apply
inline double parkourJumpCost(int dist) {
    switch (dist) {
        case 2: return 9.26569376882094;
        case 3: return 13.89854065323141;
        case 4: return 14.255167498218103;
        default: return COST_INF;
    }
}
inline MoveResult parkourCost(const CalcContext &ctx, int sx, int sy, int sz, int dx, int dz) {
    MoveResult r; r.x = sx; r.y = sy; r.z = sz;
    if (!ctx.s.allowParkour) return r;
    if (!ctx.s.allowJumpAtBuildLimit && sy >= ctx.snap->maxY - 1) return r;
    if (!ctx.standableAt(dx, sy, dz)) return r;
    if (ctx.standableAt(dx, sy - 1, dz)) return r; // not a gap
    if (!ctx.walkThroughAt(dx, sy + 1, dz) || !ctx.walkThroughAt(dx, sy + 2, dz) ||
        !ctx.walkThroughAt(sx, sy + 2, sz))
        return r;
    BlockInfo srcBelow = ctx.at(sx, sy - 1, sz);
    if (CalcContext::isClimbable(srcBelow) || CalcContext::isStairs(srcBelow) ||
        CalcContext::isSlab(srcBelow))
        return r;
    int stepX = dx - sx, stepZ = dz - sz;
    int maxDist = (ctx.s.allowWalkOnMagmaBlocks &&
                   ctx.snap->nameOf(srcBelow) == "minecraft:magma_block") ||
                  ctx.snap->nameOf(srcBelow) == "minecraft:soul_sand" ? 2 : (ctx.s.allowSprint ? 4 : 3);
    int edge = 1;
    auto clearAt = [&](int x, int z) {
        return ctx.walkThroughAt(x, sy + 1, z) && ctx.walkThroughAt(x, sy + 2, z);
    };
    for (int d = 2; d <= maxDist; d++) {
        int lx = sx + stepX * d, lz = sz + stepZ * d;
        if (!clearAt(lx, lz)) continue;
        BlockInfo land = ctx.at(lx, sy, lz);
        if (ctx.walkThroughAt(lx, sy, lz)) {
            (void)land;
            if (d <= 3 && ctx.s.allowParkourAscend && ctx.s.allowSprint &&
                ctx.standableAt(lx, sy, lz) && clearAt(lx + stepX, lz + stepZ)) {
                r.x = lx; r.y = sy + 1; r.z = lz;
                r.cost = (double)d * SPRINT_ONE_BLOCK_COST + ctx.s.jumpPenalty;
                return r;
            }
            continue;
        }
        if (ctx.standableAt(lx, sy - 1, lz)) {
            r.x = lx; r.y = sy; r.z = lz;
            r.cost = parkourJumpCost(d) + ctx.s.jumpPenalty;
            return r;
        }
        edge = d;
    }
    if (ctx.s.allowParkourPlace) {
        for (int d = edge; d > 1; d--) {
            int lx = sx + stepX * d, lz = sz + stepZ * d;
            double pc = ctx.placeCost(lx, sy - 1, lz);
            if (pc < COST_INF && ctx.replaceableAt(lx, sy - 1, lz) &&
                ctx.standableAt(lx + stepX, sy - 1, lz + stepZ)) {
                r.x = lx; r.y = sy; r.z = lz;
                r.cost = parkourJumpCost(d) + pc + ctx.s.jumpPenalty;
                return r;
            }
        }
    }
    return r;
}

// ---------------- A* ----------------
struct PathNode {
    int x, y, z;
    double g = 1e18, f = 1e18, h = 0;
    PathNode *parent = nullptr;
    int heapIdx = -1; // -1 closed/not in heap (Java d field), >0 in heap
    PathNode(int x_, int y_, int z_) : x(x_), y(y_), z(z_) {}
};
struct OpenSet {
    std::vector<PathNode *> a = {nullptr}; // 1-indexed
    size_t size() const { return a.size() - 1; }
    void insert(PathNode *n) {
        a.push_back(n);
        n->heapIdx = (int)a.size() - 1;
        bubbleUp(n->heapIdx);
    }
    void decreaseKey(PathNode *n) {
        if (n->heapIdx > 0) bubbleUp(n->heapIdx);
    }
    void bubbleUp(int i) {
        while (i > 1) {
            int p = i >> 1;
            if (a[p]->f <= a[i]->f) break;
            std::swap(a[p]->heapIdx, a[i]->heapIdx);
            std::swap(a[p], a[i]);
            i = p;
        }
    }
    PathNode *popMin() {
        PathNode *top = a[1];
        PathNode *last = a.back();
        a.pop_back();
        top->heapIdx = -1;
        if (!a.empty() && a.size() > 1) {
            a[1] = last;
            last->heapIdx = 1;
            siftDown(1);
        }
        return top;
    }
    void siftDown(int i) {
        int n = (int)a.size() - 1;
        while (true) {
            int l = i << 1, r = l | 1, m = i;
            if (l <= n && a[l]->f < a[m]->f) m = l;
            if (r <= n && a[r]->f < a[m]->f) m = r;
            if (m == i) break;
            std::swap(a[m]->heapIdx, a[i]->heapIdx);
            std::swap(a[m], a[i]);
            i = m;
        }
    }
};

struct PathStep {
    BlockPos pos;
    MoveType type;
};
struct PathResult {
    bool success = false;
    bool partial = false;
    std::vector<PathStep> steps;
    double cost = 0;
    int nodesConsidered = 0;
    int movementsConsidered = 0;
    long msTaken = 0;
};

inline PathResult calculatePath(const CalcContext &ctx, BlockPos start, const Goal &goal) {
    using Clock = std::chrono::steady_clock;
    auto t0 = Clock::now();
    PathResult res;
    const SettingsView &S = ctx.s;
    double minImprove = S.minimumImprovementRepropagation ? 0.01 : 0.0;
    static const double coeffs[7] = {1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 10.0};
    // NOTE: keyed by longHash like Java (collisions merge nodes, as in Baritone).
    std::unordered_map<int64_t, PathNode *> byHash;
    auto getNode = [&](int x, int y, int z) -> PathNode * {
        int64_t k = longHash(x, y, z);
        auto it = byHash.find(k);
        if (it != byHash.end()) return it->second;
        PathNode *n = new PathNode(x, y, z);
        n->h = goal.heuristic(x, y, z);
        byHash.emplace(k, n);
        return n;
    };
    PathNode *startNode = getNode(start.x, start.y, start.z);
    startNode->g = 0.0;
    startNode->f = startNode->h;
    OpenSet open;
    open.insert(startNode);
    PathNode *best[7];
    double bestEst[7];
    for (int i = 0; i < 7; i++) { best[i] = startNode; bestEst[i] = startNode->h; }
    bool farEnough = false;
    int borderFetches = 0;
    int considered = 0;
    auto distSq = [&](PathNode *n) {
        long dx = n->x - start.x, dy = n->y - start.y, dz = n->z - start.z;
        return (double)(dx * dx + dy * dy + dz * dz);
    };
    auto reconstruct = [&](PathNode *end) {
        std::vector<PathNode *> rev;
        for (PathNode *n = end; n; n = n->parent) rev.push_back(n);
        std::reverse(rev.begin(), rev.end());
        res.steps.clear();
        for (size_t i = 1; i < rev.size(); i++) {
            PathStep st;
            st.pos = {rev[i]->x, rev[i]->y, rev[i]->z};
            int dx = rev[i]->x - rev[i - 1]->x, dy = rev[i]->y - rev[i - 1]->y, dz = rev[i]->z - rev[i - 1]->z;
            if (dy == 0 && std::abs(dx) + std::abs(dz) == 2) st.type = MoveType::Diagonal;
            else if (dy == 1 && std::abs(dx) + std::abs(dz) == 1) st.type = MoveType::Ascend;
            else if (dy == -1 && std::abs(dx) + std::abs(dz) == 1) st.type = MoveType::Descend;
            else if (dy < -1) st.type = MoveType::Fall;
            else if (dx == 0 && dz == 0 && dy == 1) st.type = MoveType::Pillar;
            else if (dx == 0 && dz == 0 && dy == -1) st.type = MoveType::Downward;
            else if (std::abs(dx) + std::abs(dz) >= 3) st.type = MoveType::Parkour;
            else st.type = MoveType::Traverse;
            res.steps.push_back(st);
        }
        res.cost = end->g;
    };
    struct Cand { int dx, dy, dz; int kind; }; // kind: 0 fixed, 1 descend-apply, 2 diagonal, 3 parkour
    static const Cand cands[] = {
        {0,-1,0,0},{0,1,0,0},
        {0,0,-1,0},{0,0,1,0},{1,0,0,0},{-1,0,0,0},
        {0,1,-1,0},{0,1,1,0},{1,1,0,0},{-1,1,0,0},
        {1,-1,0,1},{-1,-1,0,1},{0,-1,-1,1},{0,-1,1,1},
        {1,0,-1,2},{-1,0,-1,2},{1,0,1,2},{-1,0,1,2},
        {0,0,-2,3},{0,0,2,3},{2,0,0,3},{-2,0,0,3},
    };
    PathNode *goalNode = nullptr;
    while (open.size() > 0) {
        if ((considered & 63) == 0) {
            long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
            long limit = farEnough ? S.failureTimeoutMS : S.primaryTimeoutMS;
            if (elapsed >= limit) break;
            if (borderFetches >= S.pathingMaxChunkBorderFetch) break;
        }
        PathNode *cur = open.popMin();
        considered++;
        res.nodesConsidered = considered;
        if (goal.isInGoal(cur->x, cur->y, cur->z)) { goalNode = cur; break; }
        for (auto &c : cands) {
            MoveResult mr;
            if (c.kind == 0) {
                int tx = cur->x + c.dx, tz = cur->z + c.dz, ty = cur->y + c.dy;
                if (c.dy == 1 && c.dx == 0 && c.dz == 0) mr = pillarCost(ctx, cur->x, cur->y, cur->z);
                else if (c.dx == 0 && c.dz == 0 && c.dy == -1) mr = downwardCost(ctx, cur->x, cur->y, cur->z);
                else if (c.dy == 1) mr = ascendCost(ctx, cur->x, cur->y, cur->z, tx, tz);
                else mr = traverseCost(ctx, cur->x, cur->y, cur->z, tx, tz);
            } else if (c.kind == 1) {
                mr = descendCost(ctx, cur->x, cur->y, cur->z, cur->x + c.dx, cur->z + c.dz);
            } else if (c.kind == 2) {
                mr = diagonalCost(ctx, cur->x, cur->y, cur->z, cur->x + c.dx, cur->z + c.dz);
            } else {
                mr = parkourCost(ctx, cur->x, cur->y, cur->z, cur->x + c.dx, cur->z + c.dz);
            }
            res.movementsConsidered++;
            if (!mr.valid()) continue;
            // uncached destination counts as border fetch (snapshot-backed world)
            if (!ctx.cached(mr.x, mr.y, mr.z) && !ctx.cached(mr.x, mr.y - 1, mr.z)) {
                if (++borderFetches > S.pathingMaxChunkBorderFetch + 50) { /* soft */ }
            }
            PathNode *nb = getNode(mr.x, mr.y, mr.z);
            double ng = cur->g + mr.cost;
            if (nb->g - ng > minImprove) {
                nb->parent = cur;
                nb->g = ng;
                nb->f = ng + nb->h;
                if (nb->heapIdx != -1) open.decreaseKey(nb);
                else open.insert(nb);
                for (int i = 0; i < 7; i++) {
                    double est = nb->h + nb->g / coeffs[i];
                    if (bestEst[i] - est > minImprove) {
                        bestEst[i] = est;
                        best[i] = nb;
                        if (!farEnough && distSq(nb) > 25.0) farEnough = true;
                    }
                }
            }
        }
    }
    res.msTaken = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    if (goalNode) {
        reconstruct(goalNode);
        res.success = true;
    } else {
        // best partial path (distSq > 25 preferred, mirroring AbstractNodeCostSearch)
        PathNode *bp = nullptr;
        for (int i = 0; i < 7; i++) {
            if (best[i] && distSq(best[i]) > 25.0) { bp = best[i]; break; }
        }
        if (bp && bp != startNode) {
            reconstruct(bp);
            res.partial = true;
        }
    }
    for (auto &kv : byHash) delete kv.second;
    return res;
}

} // namespace baritone
