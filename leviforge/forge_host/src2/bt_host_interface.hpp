#pragma once
// ---------------------------------------------------------------------------
// bt_host_interface.hpp -- the ONLY boundary between the offline Baritone core
// (src2/) and the live Bedrock host (ForgeHost.cpp).
//
// The orchestrator implements this boundary by assigning function pointers to
// baritone::bt::host::hooks() once during host init. Every wrapper below is
// null-safe, so the headers can be compiled and unit-tested offline with no
// game attached. No core file calls a native ECS/VM helper directly.
//
// Java reference for the *semantics* of the primitives:
//   IPlayerContext / MovementHelper.a(IPlayerContext, MovementState, BlockPos)
//     src_out/sources/baritone/pathing/movement/MovementHelper.java:511-539
//   RotationUtils.calcRotationFromVec3d (aim/look): api/utils/RotationUtils.java
//   InventoryBehavior.a(false/true, x, y, z) (throwaway selection):
//     src_out/sources/baritone/behavior/InventoryBehavior.java
// ---------------------------------------------------------------------------
#include "baritone_core.hpp"
#include "baritone_settings.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace baritone {
namespace bt {

// --- Player observation (the host reads StateVector/ECS once per tick) ------
struct PlayerState {
    double x = 0.0, y = 0.0, z = 0.0;      // StateVector eye position (pos[0..2])
    double vx = 0.0, vy = 0.0, vz = 0.0;   // StateVector linear velocity
    float yaw = 0.0f, pitch = 0.0f;        // *applied* rotation, degrees
    bool onGround = false;
    bool horizontalCollision = false;
    bool inWater = false;
    bool inLava = false;
    bool crouching = false;
    bool fallFlying = false;               // elytra deployed
    int dimension = 0;                     // 0 overworld, -1 nether, 1 end

    // Feet block: Java LocalPlayer.blockPosition() == floor(eyeY - 1.62)
    BlockPos feet() const {
        return BlockPos{(int)std::floor(x), (int)std::floor(y - 1.62), (int)std::floor(z)};
    }
    double eyeHeightOffset() const { return 1.62; }
    // Java LocalPlayer.position().y == feet height; StateVector y is the eye.
    double feetY() const { return y - 1.62; }
    double flatDist(double bx, double bz) const {
        double dx = x - (bx + 0.5), dz = z - (bz + 0.5);
        return std::sqrt(dx * dx + dz * dz);
    }
};

struct EntityView {
    std::string name;                       // entity type id (e.g. "minecraft:skeleton")
    std::string tag;                        // custom name / player name if any
    double x = 0, y = 0, z = 0;
    bool alive = true;
    bool item = false;                      // ItemEntity
    std::string itemName;                   // for ItemEntity pickup matching
    int count = 1;
};

// --- Runtime settings: the subset of the 248-setting registry the executor
// and the processes consume. Built with RuntimeSettings::fromRegistry().
struct RuntimeSettings {
    bool allowBreak = true, allowPlace = true, allowSprint = true;
    bool allowInventory = false, allowWaterBucketFall = true;
    bool walkWhileBreaking = true, sprintInWater = true, assumeSafeWalk = false;
    bool overshootTraverse = true, allowOvershootDiagonalDescend = true;
    bool allowParkour = false, allowParkourPlace = false, allowParkourAscend = true;
    bool allowDiagonalDescend = false, allowDiagonalAscend = false, allowDownward = true;
    bool allowWalkOnMagmaBlocks = false, allowWalkOnBottomSlab = true, allowVines = false;
    bool allowJumpAtBuildLimit = false, allowJumpAt256 = false, sprintAscends = true;
    bool autoTool = true, preferSilkTouch = false, useSwordToMine = true;
    bool backfill = false, legitMine = false, legitMineIncludeDiagonals = false;
    bool forceInternalMining = true, internalMiningAirException = true;
    bool mineScanDroppedItems = true, blacklistClosestOnFailure = true;
    bool allowOnlyExposedOres = false, exploreForBlocks = true, extendCacheOnThreshold = false;
    bool replantCrops = true, replantNetherWart = false, farmUsingSelection = false;
    bool buildInLayers = false, layerOrder = false, skipFailedLayers = false;
    bool buildOnlySelection = false, buildRepeatSneaky = true;
    bool buildIgnoreExisting = false, buildIgnoreDirection = false, mapArtMode = false;
    bool okIfWater = false, breakFromAbove = false, goalBreakFromAbove = false;
    bool avoidUpdatingFallingBlocks = true, strictLiquidCheck = false;
    bool assumeWalkOnWater = false, assumeWalkOnLava = false, assumeStep = false;
    bool allowPlaceInFluidsSource = true, allowPlaceInFluidsFlow = true;
    bool rightClickContainerOnArrival = true, enterPortal = true;
    bool disconnectOnArrival = false, cancelOnGoalInvalidation = true;
    bool logAsToast = false, chatDebug = false, chatControl = false;
    bool renderPath = true, renderGoal = true, renderSelectionBoxes = true;
    bool freeLook = true, smoothLook = false, antiCheatCompatibility = true;
    bool pathThroughCachedOnly = false, chunkCaching = true;
    bool notificationOnPathComplete = true, notificationOnFarmFail = true;
    bool notificationOnBuildFinished = true, notificationOnExploreFinished = true;
    bool notificationOnMineFail = true;
    bool elytraTermsAccepted = false, elytraAutoJump = false, elytraAutoSwap = true;
    bool elytraPredictTerrain = false, elytraAllowEmergencyLand = true;
    bool elytraConserveFireworks = false;
    bool elytraAllowTightSpaces = false, elytraAllowAboveRoof = false;
    bool elytraAllowAboveBuildLimit = true, elytraUseCache = true;

    long blockBreakSpeed = 6, rightClickSpeed = 4, movementTimeoutTicks = 100;
    long mineGoalUpdateInterval = 5, maxCachedWorldScanCount = 10;
    long mineMaxOreLocationsCount = 64, minYLevelWhileMining = 0;
    long maxYLevelWhileMining = 2031, allowOnlyExposedOresDistance = 1;
    long farmMaxScanSize = 256, builderTickScanRadius = 5;
    long layerHeight = 1, startAtLayer = 0, buildRepeatCount = -1;
    long incorrectSize = 100, ticksBetweenInventoryMoves = 1;
    long inventoryMoveOnlyIfStationary = 0, itemSaverThreshold = 10;
    long axisHeight = 120, followRadius = 3, followTargetMaxDistance = 0;
    long worldExploringChunkOffset = 0, exploreChunkSetMinimumSize = 10;
    long exploreMaintainY = 64, maxFallHeightNoWater = 3, maxFallHeightBucket = 20;
    long smoothLookTicks = 5, pathHistoryCutoffAmount = 50, maxPathHistoryLength = 300;
    long planningTickLookahead = 150, pathCutoffMinimumLength = 30;
    long elytraSimulationTicks = 20, elytraPitchRange = 25;
    long elytraFireworkSetbackUseDelay = 15, elytraMinimumDurability = 5;
    long elytraMinFireworksBeforeLanding = 5, elytraLongDistanceThreshold = 500;

    double breakCorrectBlockPenaltyMultiplier = 10.0;
    double placeIncorrectBlockPenaltyMultiplier = 2.0;
    double blockPlacementPenalty = 20.0, blockBreakAdditionalPenalty = 2.0;
    double jumpPenalty = 2.0, walkOnWaterOnePenalty = 3.0;
    double costHeuristic = 3.563, backtrackCostFavoringCoefficient = 0.5;
    double followOffsetDistance = 0.0, followOffsetDirection = 0.0;
    double elytraFireworkSpeed = 1.2, elytraMinimumAvoidance = 0.2;
    long primaryTimeoutMS = 500, failureTimeoutMS = 2000;
    long planAheadPrimaryTimeoutMS = 4000, planAheadFailureTimeoutMS = 5000;
    long slowPathTimeoutMS = 40000, mineDropLoiterDurationMSThanksLouca = 250;
    long chatControlAnyway = 0;

    std::vector<std::string> blocksToAvoid = {"minecraft:tripwire"};
    std::vector<std::string> allowBreakAnyway;
    std::vector<std::string> blocksToDisallowBreaking;
    std::vector<std::string> blocksToAvoidBreaking;
    std::vector<std::string> buildIgnoreBlocks, buildSkipBlocks, okIfAir;
    std::vector<std::string> acceptableThrowawayItems = {
        "minecraft:dirt", "minecraft:cobblestone", "minecraft:netherrack", "minecraft:stone"};
    std::string schematicFallbackExtension = "schematic";
    // buildRepeat is a Vec3i; kept as three longs
    long buildRepeatX = 0, buildRepeatY = 0, buildRepeatZ = 0;
    std::string buildSchematicRotation = "NONE", buildSchematicMirror = "NONE";
    bool schematicOrientationX = false, schematicOrientationY = false, schematicOrientationZ = false;

    static RuntimeSettings fromRegistry(SettingsRegistry &r) {
        RuntimeSettings s;
        r.ensureInit();
        auto b = [&](const char *n, bool d) { return r.getBool(n, d); };
        auto l = [&](const char *n, long d) { return r.getLong(n, d); };
        auto d = [&](const char *n, double dv) { return r.getDouble(n, dv); };
        s.allowBreak = b("allowBreak", s.allowBreak);
        s.allowPlace = b("allowPlace", s.allowPlace);
        s.allowSprint = b("allowSprint", s.allowSprint);
        s.allowInventory = b("allowInventory", false);
        s.allowWaterBucketFall = b("allowWaterBucketFall", true);
        s.walkWhileBreaking = b("walkWhileBreaking", true);
        s.sprintInWater = b("sprintInWater", true);
        s.assumeSafeWalk = b("assumeSafeWalk", false);
        s.overshootTraverse = b("overshootTraverse", true);
        s.allowOvershootDiagonalDescend = b("allowOvershootDiagonalDescend", true);
        s.allowParkour = b("allowParkour", false);
        s.allowParkourPlace = b("allowParkourPlace", false);
        s.allowParkourAscend = b("allowParkourAscend", true);
        s.allowDiagonalDescend = b("allowDiagonalDescend", false);
        s.allowDiagonalAscend = b("allowDiagonalAscend", false);
        s.allowDownward = b("allowDownward", true);
        s.allowWalkOnMagmaBlocks = b("allowWalkOnMagmaBlocks", false);
        s.allowWalkOnBottomSlab = b("allowWalkOnBottomSlab", true);
        s.allowVines = b("allowVines", false);
        s.allowJumpAtBuildLimit = b("allowJumpAtBuildLimit", false);
        s.allowJumpAt256 = b("allowJumpAt256", false);
        s.sprintAscends = b("sprintAscends", true);
        s.autoTool = b("autoTool", true);
        s.preferSilkTouch = b("preferSilkTouch", false);
        s.useSwordToMine = b("useSwordToMine", true);
        s.backfill = b("backfill", false);
        s.legitMine = b("legitMine", false);
        s.legitMineIncludeDiagonals = b("legitMineIncludeDiagonals", false);
        s.forceInternalMining = b("forceInternalMining", true);
        s.internalMiningAirException = b("internalMiningAirException", true);
        s.mineScanDroppedItems = b("mineScanDroppedItems", true);
        s.blacklistClosestOnFailure = b("blacklistClosestOnFailure", true);
        s.allowOnlyExposedOres = b("allowOnlyExposedOres", false);
        s.exploreForBlocks = b("exploreForBlocks", true);
        s.extendCacheOnThreshold = b("extendCacheOnThreshold", false);
        s.replantCrops = b("replantCrops", true);
        s.replantNetherWart = b("replantNetherWart", false);
        s.farmUsingSelection = b("farmUsingSelection", false);
        s.buildInLayers = b("buildInLayers", false);
        s.layerOrder = b("layerOrder", false);
        s.skipFailedLayers = b("skipFailedLayers", false);
        s.buildOnlySelection = b("buildOnlySelection", false);
        s.buildRepeatSneaky = b("buildRepeatSneaky", true);
        s.buildIgnoreExisting = b("buildIgnoreExisting", false);
        s.buildIgnoreDirection = b("buildIgnoreDirection", false);
        s.mapArtMode = b("mapArtMode", false);
        s.okIfWater = b("okIfWater", false);
        s.breakFromAbove = b("breakFromAbove", false);
        s.goalBreakFromAbove = b("goalBreakFromAbove", false);
        s.avoidUpdatingFallingBlocks = b("avoidUpdatingFallingBlocks", true);
        s.strictLiquidCheck = b("strictLiquidCheck", false);
        s.assumeWalkOnWater = b("assumeWalkOnWater", false);
        s.assumeWalkOnLava = b("assumeWalkOnLava", false);
        s.assumeStep = b("assumeStep", false);
        s.allowPlaceInFluidsSource = b("allowPlaceInFluidsSource", true);
        s.allowPlaceInFluidsFlow = b("allowPlaceInFluidsFlow", true);
        s.rightClickContainerOnArrival = b("rightClickContainerOnArrival", true);
        s.enterPortal = b("enterPortal", true);
        s.disconnectOnArrival = b("disconnectOnArrival", false);
        s.cancelOnGoalInvalidation = b("cancelOnGoalInvalidation", true);
        s.notificationOnPathComplete = b("notificationOnPathComplete", true);
        s.notificationOnFarmFail = b("notificationOnFarmFail", true);
        s.notificationOnBuildFinished = b("notificationOnBuildFinished", true);
        s.notificationOnExploreFinished = b("notificationOnExploreFinished", true);
        s.notificationOnMineFail = b("notificationOnMineFail", true);
        s.elytraTermsAccepted = b("elytraTermsAccepted", false);
        s.elytraAutoJump = b("elytraAutoJump", false);
        s.elytraAutoSwap = b("elytraAutoSwap", true);
        s.elytraPredictTerrain = b("elytraPredictTerrain", false);
        s.elytraAllowEmergencyLand = b("elytraAllowEmergencyLand", true);
        s.elytraConserveFireworks = b("elytraConserveFireworks", false);
        s.elytraAllowTightSpaces = b("elytraAllowTightSpaces", false);
        s.elytraAllowAboveRoof = b("elytraAllowAboveRoof", false);
        s.elytraAllowAboveBuildLimit = b("elytraAllowAboveBuildLimit", true);
        s.elytraUseCache = b("elytraUseCache", true);
        s.blockBreakSpeed = l("blockBreakSpeed", s.blockBreakSpeed);
        s.rightClickSpeed = l("rightClickSpeed", s.rightClickSpeed);
        s.movementTimeoutTicks = l("movementTimeoutTicks", s.movementTimeoutTicks);
        s.mineGoalUpdateInterval = l("mineGoalUpdateInterval", s.mineGoalUpdateInterval);
        s.maxCachedWorldScanCount = l("maxCachedWorldScanCount", s.maxCachedWorldScanCount);
        s.mineMaxOreLocationsCount = l("mineMaxOreLocationsCount", s.mineMaxOreLocationsCount);
        s.minYLevelWhileMining = l("minYLevelWhileMining", 0);
        s.maxYLevelWhileMining = l("maxYLevelWhileMining", 2031);
        s.allowOnlyExposedOresDistance = l("allowOnlyExposedOresDistance", 1);
        s.farmMaxScanSize = l("farmMaxScanSize", 256);
        s.builderTickScanRadius = l("builderTickScanRadius", 5);
        s.layerHeight = l("layerHeight", 1);
        s.startAtLayer = l("startAtLayer", 0);
        s.buildRepeatCount = l("buildRepeatCount", -1);
        s.incorrectSize = l("incorrectSize", 100);
        s.ticksBetweenInventoryMoves = l("ticksBetweenInventoryMoves", 1);
        s.axisHeight = l("axisHeight", 120);
        s.followRadius = l("followRadius", 3);
        s.followTargetMaxDistance = l("followTargetMaxDistance", 0);
        s.worldExploringChunkOffset = l("worldExploringChunkOffset", 0);
        s.exploreChunkSetMinimumSize = l("exploreChunkSetMinimumSize", 10);
        s.exploreMaintainY = l("exploreMaintainY", 64);
        s.maxFallHeightNoWater = l("maxFallHeightNoWater", 3);
        s.maxFallHeightBucket = l("maxFallHeightBucket", 20);
        s.smoothLookTicks = l("smoothLookTicks", 5);
        s.pathHistoryCutoffAmount = l("pathHistoryCutoffAmount", 50);
        s.maxPathHistoryLength = l("maxPathHistoryLength", 300);
        s.planningTickLookahead = l("planningTickLookahead", 150);
        s.pathCutoffMinimumLength = l("pathCutoffMinimumLength", 30);
        s.elytraSimulationTicks = l("elytraSimulationTicks", 20);
        s.elytraPitchRange = l("elytraPitchRange", 25);
        s.elytraFireworkSetbackUseDelay = l("elytraFireworkSetbackUseDelay", 15);
        s.elytraMinimumDurability = l("elytraMinimumDurability", 5);
        s.elytraMinFireworksBeforeLanding = l("elytraMinFireworksBeforeLanding", 5);
        s.elytraLongDistanceThreshold = l("elytraLongDistanceThreshold", 500);
        s.breakCorrectBlockPenaltyMultiplier = d("breakCorrectBlockPenaltyMultiplier", 10.0);
        s.placeIncorrectBlockPenaltyMultiplier = d("placeIncorrectBlockPenaltyMultiplier", 2.0);
        s.blockPlacementPenalty = d("blockPlacementPenalty", s.blockPlacementPenalty);
        s.blockBreakAdditionalPenalty = d("blockBreakAdditionalPenalty", s.blockBreakAdditionalPenalty);
        s.jumpPenalty = d("jumpPenalty", s.jumpPenalty);
        s.walkOnWaterOnePenalty = d("walkOnWaterOnePenalty", s.walkOnWaterOnePenalty);
        s.costHeuristic = d("costHeuristic", s.costHeuristic);
        s.backtrackCostFavoringCoefficient = d("backtrackCostFavoringCoefficient", 0.5);
        s.followOffsetDistance = d("followOffsetDistance", 0.0);
        s.followOffsetDirection = d("followOffsetDirection", 0.0);
        s.elytraFireworkSpeed = d("elytraFireworkSpeed", 1.2);
        s.elytraMinimumAvoidance = d("elytraMinimumAvoidance", 0.2);
        s.primaryTimeoutMS = l("primaryTimeoutMS", 500);
        s.failureTimeoutMS = l("failureTimeoutMS", 2000);
        s.mineDropLoiterDurationMSThanksLouca = l("mineDropLoiterDurationMSThanksLouca", 250);
        s.blocksToAvoid = r.getList("blocksToAvoid");
        s.allowBreakAnyway = r.getList("allowBreakAnyway");
        s.blocksToDisallowBreaking = r.getList("blocksToDisallowBreaking");
        s.blocksToAvoidBreaking = r.getList("blocksToAvoidBreaking");
        s.buildIgnoreBlocks = r.getList("buildIgnoreBlocks");
        s.buildSkipBlocks = r.getList("buildSkipBlocks");
        s.okIfAir = r.getList("okIfAir");
        s.schematicFallbackExtension = r.find("schematicFallbackExtension")
            ? SettingsRegistry::valStr(*r.find("schematicFallbackExtension")) : "schematic";
        auto *rp = r.find("buildRepeat");
        if (rp) {
            auto v = SettingsRegistry::splitList(SettingsRegistry::valStr(*rp));
            if (v.size() > 0) s.buildRepeatX = std::strtol(v[0].c_str(), nullptr, 10);
            if (v.size() > 1) s.buildRepeatY = std::strtol(v[1].c_str(), nullptr, 10);
            if (v.size() > 2) s.buildRepeatZ = std::strtol(v[2].c_str(), nullptr, 10);
        }
        return s;
    }
};

// --- Host primitive table ---------------------------------------------------
namespace host {

struct Hooks {
    // world observation
    std::string (*block_name)(int x, int y, int z) = nullptr;
    // Live BlockSource name (block_name is the snapshot mirror).
    std::string (*live_block_name)(int x, int y, int z) = nullptr;
    // Snapshot-mirror name, "" when the cell is not in the snapshot.
    std::string (*snapshot_name)(int x, int y, int z) = nullptr;
    bool (*fill_active)() = nullptr;
    bool (*chunk_loaded)(int x, int z) = nullptr;
    std::vector<EntityView> (*entities)() = nullptr;
    std::vector<std::string> (*scan_blocks)(const std::vector<std::string> &names,
                                            int cx, int cy, int cz, int radius) = nullptr;
    int (*height_at)(int x, int z) = nullptr;   // MOTION_BLOCKING heightmap
    // Crop/multipart block age (Java BlockState AGE property). Return -1 when
    // unknown; FarmProcess then treats a crop as mature (safe harvest).
    int (*block_age)(int x, int y, int z) = nullptr;

    // actuation
    void (*set_move)(float fwd, float strafe, bool sprint, bool sneak) = nullptr;
    void (*hold_jump)(bool held) = nullptr;
    void (*set_look)(float yaw, float pitch) = nullptr;    // slew, host chooses rate
    void (*pulse_jump)(float vy, int durationMs) = nullptr;
    void (*zero_horizontal_velocity)() = nullptr;
    bool (*break_block)(int x, int y, int z) = nullptr;    // host selects best tool
    bool (*place_block)(int x, int y, int z) = nullptr;    // host picks throwaway
    bool (*right_click_block)(int x, int y, int z) = nullptr;
    bool (*select_item)(const std::string &itemName) = nullptr;
    bool (*has_item)(const std::string &itemName) = nullptr;
    bool (*has_hotbar_item)(const std::string &itemName) = nullptr;

    // utility
    uint64_t (*now_ms)() = nullptr;
    void (*log)(const std::string &line) = nullptr;
    void (*notify)(const std::string &line, bool error) = nullptr;
    bool (*reachable)(int x, int y, int z, float reach) = nullptr;

    // elytra-only actuation (firework use); null-safe no-op otherwise
    bool (*use_firework)() = nullptr;
};

inline Hooks &hooks() { static Hooks h; return h; }

// Null-safe wrappers -- core code calls these, never the raw pointers.
inline uint64_t now_ms() { return hooks().now_ms ? hooks().now_ms() : 0; }
inline void log(const std::string &s) { if (hooks().log) hooks().log(s); }
inline void notify(const std::string &s, bool err) { if (hooks().notify) hooks().notify(s, err); }
inline std::string block_name(int x, int y, int z) {
    return hooks().block_name ? hooks().block_name(x, y, z) : std::string("minecraft:air");
}
inline std::string live_block_name(int x, int y, int z) {
    return hooks().live_block_name ? hooks().live_block_name(x, y, z) : std::string("minecraft:air");
}
inline std::string snapshot_name(int x, int y, int z) {
    return hooks().snapshot_name ? hooks().snapshot_name(x, y, z) : std::string();
}
inline bool fill_active() { return hooks().fill_active ? hooks().fill_active() : false; }
inline bool chunk_loaded(int x, int z) {
    return hooks().chunk_loaded ? hooks().chunk_loaded(x, z) : false;
}
inline std::vector<EntityView> entities() {
    return hooks().entities ? hooks().entities() : std::vector<EntityView>{};
}
inline std::vector<std::string> scan_blocks(const std::vector<std::string> &n,
                                           int x, int y, int z, int r) {
    return hooks().scan_blocks ? hooks().scan_blocks(n, x, y, z, r) : std::vector<std::string>{};
}
inline int height_at(int x, int z) { return hooks().height_at ? hooks().height_at(x, z) : 64; }
inline int block_age(int x, int y, int z) {
    return hooks().block_age ? hooks().block_age(x, y, z) : -1;
}
inline void set_move(float fwd, float strafe, bool sprint, bool sneak) {
    if (hooks().set_move) hooks().set_move(fwd, strafe, sprint, sneak);
}
inline void hold_jump(bool held) { if (hooks().hold_jump) hooks().hold_jump(held); }
inline void stop_move() { set_move(0.0f, 0.0f, false, false); }
inline void set_look(float yaw, float pitch) {
    if (hooks().set_look) hooks().set_look(yaw, pitch);
}
inline void pulse_jump(float vy, int ms) {
    if (hooks().pulse_jump) hooks().pulse_jump(vy, ms);
}
inline void zero_velocity() {
    if (hooks().zero_horizontal_velocity) hooks().zero_horizontal_velocity();
}
inline bool break_block(int x, int y, int z) {
    return hooks().break_block ? hooks().break_block(x, y, z) : false;
}
inline bool place_block(int x, int y, int z) {
    return hooks().place_block ? hooks().place_block(x, y, z) : false;
}
inline bool right_click_block(int x, int y, int z) {
    return hooks().right_click_block ? hooks().right_click_block(x, y, z) : false;
}
inline bool select_item(const std::string &n) {
    return hooks().select_item ? hooks().select_item(n) : false;
}
inline bool has_item(const std::string &n) {
    return hooks().has_item ? hooks().has_item(n) : false;
}
inline bool has_hotbar_item(const std::string &n) {
    return hooks().has_hotbar_item ? hooks().has_hotbar_item(n) : has_item(n);
}
inline bool reachable(int x, int y, int z, float reach) {
    return hooks().reachable ? hooks().reachable(x, y, z, reach) : false;
}
inline bool use_firework() { return hooks().use_firework ? hooks().use_firework() : false; }

} // namespace host

// --- Small shared math / classification helpers -----------------------------
inline float angle_diff(float target, float current) {
    float d = std::fmod(target - current, 360.0f);
    if (d > 180.0f) d -= 360.0f;
    if (d < -180.0f) d += 360.0f;
    return d;
}
// Java RotationUtils.calcRotationFromVec3d yaw convention (matches existing
// ForgeHost.cpp:2675): yaw = atan2(-dx, dz) in degrees.
inline float yaw_to(double fromX, double fromY, double fromZ,
                   double toX, double toY, double toZ) {
    (void)fromY; (void)toY;
    return (float)(std::atan2(-(toX - fromX), toZ - fromZ) * 180.0 / 3.141592653589793);
}
inline float pitch_to(double fromX, double fromY, double fromZ,
                      double toX, double toY, double toZ) {
    double dx = toX - fromX, dz = toZ - fromZ;
    double horiz = std::sqrt(dx * dx + dz * dz);
    return (float)(std::atan2(-(toY - fromY), horiz) * 180.0 / 3.141592653589793);
}
inline bool in_list(const std::vector<std::string> &l, const std::string &n) {
    return std::find(l.begin(), l.end(), n) != l.end();
}
inline bool is_air_name(const std::string &n) {
    return n.empty() || n == "minecraft:air" || n == "minecraft:cave_air" ||
           n == "minecraft:void_air";
}
inline bool is_climbable_name(const std::string &n) {
    return n.find("ladder") != std::string::npos || n.find("vine") != std::string::npos ||
           n == "minecraft:hanging_roots";
}
inline bool is_dangerous_name(const std::string &n, const RuntimeSettings &s) {
    return n == "minecraft:cactus" || n == "minecraft:sweet_berry_bush" ||
           n == "minecraft:fire" || n == "minecraft:soul_fire" ||
           n == "minecraft:cobweb" || n == "minecraft:bubble_column" ||
           n == "minecraft:end_portal" ||
           (n == "minecraft:magma_block" && !s.allowWalkOnMagmaBlocks);
}
inline bool is_fluid_name(const std::string &n) {
    return n == "minecraft:water" || n == "minecraft:flowing_water" ||
           n == "minecraft:lava" || n == "minecraft:flowing_lava";
}
inline bool nameNeverBreak(const std::string &n) {
    // Hard never-break set (MovementHelper + host guard): air/fluids and
    // unbreakable blocks are never valid break targets.
    if (n.empty() || is_air_name(n) || is_fluid_name(n)) return true;
    return n.find("bedrock") != std::string::npos || n == "minecraft:barrier" ||
           n == "minecraft:end_portal_frame" || n == "minecraft:command_block" ||
           n == "minecraft:chain_command_block" || n == "minecraft:repeating_command_block";
}
inline bool is_falling_name(const std::string &n) {
    return n == "minecraft:sand" || n == "minecraft:red_sand" || n == "minecraft:gravel" ||
           n.find("concrete_powder") != std::string::npos ||
           n.find("anvil") != std::string::npos || n.find("dragon_egg") != std::string::npos;
}
// MovementHelper.avoidBreaking:86-104 ported (live names via host).
inline bool avoidBreakingAt(int x, int y, int z, const RuntimeSettings &s) {
    std::string n = host::block_name(x, y, z);
    if (nameNeverBreak(n)) return true;
    if (n == "minecraft:ice" || n.find("infested") != std::string::npos) return true;
    if (in_list(s.blocksToDisallowBreaking, n)) return true;
    auto liquidTrigger = [&](int nx, int ny, int nz, bool isAbove) -> bool {
        std::string nn = host::block_name(nx, ny, nz);
        if (!is_fluid_name(nn)) return false;
        if (isAbove || s.strictLiquidCheck) return true;
        bool source = (nn == "minecraft:water" || nn == "minecraft:lava");
        if (source) return true;
        return !is_fluid_name(host::block_name(nx, ny - 1, nz));
    };
    if (liquidTrigger(x, y + 1, z, true)) return true;
    static const int kSide[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (auto &d : kSide) {
        int nx = x + d[0], nz = z + d[1];
        std::string nn = host::block_name(nx, y, nz);
        if (s.avoidUpdatingFallingBlocks && is_falling_name(nn)) {
            std::string below = host::block_name(nx, y - 1, nz);
            BlockInfo bi = classify(below);
            bool freeBelow = is_air_name(below) || (bi.flags & BF_PASSABLE) != 0;
            if (freeBelow) return true;
        }
        if (liquidTrigger(nx, y, nz, false)) return true;
    }
    return false;
}
inline bool needs_break(const std::string &n, const RuntimeSettings &s) {
    if (is_air_name(n)) return false;
    if (nameNeverBreak(n)) return false;
    BlockInfo bi = classify(n);
    if (bi.flags & (BF_AIR | BF_PASSABLE | BF_WATER | BF_LAVA | BF_CLIMBABLE)) return false;
    if (is_dangerous_name(n, s)) return true;
    if (in_list(s.blocksToAvoid, n) || in_list(s.blocksToDisallowBreaking, n)) return false;
    return true;
}
inline bool is_standable_name(const std::string &n) {
    BlockInfo bi = classify(n);
    return (bi.flags & (BF_SOLID | BF_SLAB | BF_STAIRS)) != 0 ||
           n.find("ladder") != std::string::npos ||
           n.find("farmland") != std::string::npos || n.find("dirt_path") != std::string::npos ||
           n.find("chest") != std::string::npos;
}
inline bool is_water_name(const std::string &n) {
    return n == "minecraft:water" || n == "minecraft:flowing_water";
}

} // namespace bt
} // namespace baritone
