#pragma once
// ---------------------------------------------------------------------------
// bt_movements.hpp -- runtime state machines for all 8 Java movements.
//
// Java sources (one-to-one method translation, jadx identifiers noted):
//   MovementTraverse.mo127a  pathing/movement/movements/MovementTraverse.java:159-303
//   MovementAscend.mo127a    .../MovementAscend.java:114-181
//   MovementDescend.mo127a   .../MovementDescend.java:147-178
//   MovementDiagonal.mo127a  .../MovementDiagonal.java:205-248
//   MovementFall.mo127a      .../MovementFall.java:59-152
//   MovementDownward.mo127a  .../MovementDownward.java:54-79
//   MovementPillar.mo127a    .../MovementPillar.java:115-190
//   MovementParkour.mo127a   .../MovementParkour.java:171-220
//   MovementHelper.a(ctx,st,BlockPos) / a(ctx,st,float) / a(...PlaceResult)
//     pathing/movement/MovementHelper.java:511-539, 588-634
//   PlaceResult enum: MovementHelper.java:80-84
//
// Cost calculators stay in src/baritone_core.hpp; this header is purely the
// *execution* half (MovementState inputs + break/place clearance lists).
// ---------------------------------------------------------------------------
#include "bt_host_interface.hpp"

#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace baritone {
namespace bt {

enum class MStatus { RUNNING, PREPPING, WAITING, SUCCESS, FAIL, UNREACHABLE };

struct MovementState {
    MStatus status = MStatus::RUNNING;
    bool hasTarget = false;
    float targetYaw = 0.0f, targetPitch = 0.0f;
    bool withPitch = true;               // MovementTarget.withPitch flag
    bool forward = false, back = false, left = false, right = false;
    bool sprint = false, jump = false, sneak = false;
    bool clickLeft = false, clickRight = false;

    MovementState &target(float yaw, float pitch, bool withPitchFlag = true) {
        hasTarget = true; targetYaw = yaw; targetPitch = pitch; withPitch = withPitchFlag;
        return *this;
    }
    MovementState &in(bool f, bool b, bool l, bool r) {
        forward = f; back = b; left = l; right = r; return *this;
    }
    bool running() const { return status == MStatus::RUNNING; }
};

enum class PlaceResult { READY_TO_PLACE, ATTEMPTING, NO_OPTION };

struct MoveContext {
    const RuntimeSettings *s = nullptr;
    BlockPos src, dest;
    int dirX = 0, dirZ = 0;              // horizontal step src -> dest
    int ticks = 0;
    int attempts = 0;
    bool finalStep = false;  // true when dest is the path's final node
    uint64_t nowMs = 0;
    PlayerState ps;
    std::vector<BlockPos> breakCells_;   // filled by PathExecutor before tick()
    std::vector<BlockPos> placeCells_;
    std::vector<BlockPos> breakCellsSeen;

    const RuntimeSettings &settings() const { return *s; }
    std::string name(int x, int y, int z) const { return host::block_name(x, y, z); }
    bool dangerous(int x, int y, int z) const {
        return is_dangerous_name(name(x, y, z), settings());
    }
    bool walkThrough(int x, int y, int z) const {
        std::string n = name(x, y, z);
        if (is_air_name(n)) return true;
        BlockInfo bi = classify(n);
        if (bi.flags & BF_WATER) return true;  // swim through source water
        if (bi.flags & BF_LAVA) return false;
        if (n.find("_door") != std::string::npos || n.find("fence_gate") != std::string::npos)
            return n != "minecraft:iron_door";
        if (bi.flags & BF_CLIMBABLE) return true;
        if (bi.flags & BF_PASSABLE) return true;
        if (bi.flags & BF_SOLID) return false;
        return bi.flags & BF_AIR;
    }
    bool standable(int x, int y, int z) const {
        std::string n = name(x, y, z);
        if (is_dangerous_name(n, settings())) return false;
        return is_standable_name(n);
    }
    bool climbable(int x, int y, int z) const { return is_climbable_name(name(x, y, z)); }
    bool water(int x, int y, int z) const { return is_water_name(name(x, y, z)); }
    bool replaceable(int x, int y, int z) const {
        std::string n = name(x, y, z);
        if (is_air_name(n)) return true;
        BlockInfo bi = classify(n);
        return (bi.flags & BF_PASSABLE) != 0 && !water(x, y, z);
    }
    // MovementHelper.canPlaceAgainst: loaded && (full cube || glass)
    bool canPlaceAgainst(int x, int y, int z) const {
        std::string n = name(x, y, z);
        if (is_air_name(n)) return false;
        BlockInfo bi = classify(n);
        return (bi.flags & BF_SOLID) != 0 || n.find("glass") != std::string::npos;
    }
    bool hasThrowaway() const {
        // Hotbar-scoped: the placer can only use selected hotbar slots.
        // (Whole-inventory checks caused bridge attempts that always
        // failed with "no throwaway slot" + repath spam loops.)
        for (const auto &n : settings().acceptableThrowawayItems)
            if (host::has_hotbar_item(n)) return true;
        return host::has_hotbar_item("minecraft:dirt") ||
               host::has_hotbar_item("minecraft:cobblestone");
    }
};

// --- MovementHelper runtime translations ------------------------------------
// Java MovementHelper.a(IPlayerContext, MovementState, BlockPos):511-513
inline MovementState &uiMoveTo(const MoveContext &c, MovementState &st, BlockPos p) {
    float y = yaw_to(c.ps.x, c.ps.y, c.ps.z, p.x + 0.5, c.ps.y, p.z + 0.5);
    return st.target(y, c.ps.pitch, false).in(true, false, false, false);
}
// Java MovementHelper.a(IPlayerContext, MovementState, float):515-526
inline MovementState &uiSteer(MoveContext &c, MovementState &st, float worldYaw) {
    float rel = angle_diff(worldYaw, c.ps.yaw);
    float a = std::fabs(rel);
    if (a <= 22.5f) st.in(true, false, false, false);
    else if (a <= 67.5f) st.in(rel > 0, false, rel < 0, rel > 0);
    else if (a <= 112.5f) st.in(false, false, rel < 0, rel > 0);
    else if (a <= 157.5f) st.in(false, true, rel < 0, rel > 0);
    else st.in(false, true, false, false);
    return st;
}
// Java MovementHelper.a(MovementState, IBaritone, BlockPos, boolean, boolean):588-634
inline PlaceResult uiPlace(MoveContext &c, MovementState &st, BlockPos p, bool sneak) {
    // Java MovementHelper.attemptToPlaceABlock:588-634, continueSearching=false:
    // neighbours in NORTH,SOUTH,EAST,WEST,DOWN order; aim at the exact face
    // midpoint between target and solid neighbour; first valid face wins.
    if (!c.settings().allowPlace) return PlaceResult::NO_OPTION;
    if (!c.hasThrowaway()) return PlaceResult::NO_OPTION;
    static const int kDirs[5][3] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {-1, 0, 0}, {0, -1, 0}};
    for (auto &d : kDirs) {
        int nx = p.x + d[0], ny = p.y + d[1], nz = p.z + d[2];
        if (!c.canPlaceAgainst(nx, ny, nz)) continue;
        double fx = (p.x + nx + 1) * 0.5, fy = (p.y + ny + 1) * 0.5, fz = (p.z + nz + 1) * 0.5;
        double dx = fx - c.ps.x, dy = fy - c.ps.y, dz = fz - c.ps.z;
        if (std::sqrt(dx * dx + dy * dy + dz * dz) > 4.5) continue;
        float y = yaw_to(c.ps.x, c.ps.y, c.ps.z, fx, c.ps.y, fz);
        float pit = pitch_to(c.ps.x, c.ps.y, c.ps.z, fx, fy, fz);
        st.target(y, pit, true);
        if (sneak) st.sneak = true;
        return PlaceResult::READY_TO_PLACE;
    }
    if (host::reachable(p.x, p.y, p.z, 4.5f)) {
        float y = yaw_to(c.ps.x, c.ps.y, c.ps.z, p.x + 0.5, c.ps.y, p.z + 0.5);
        float pit = pitch_to(c.ps.x, c.ps.y, c.ps.z, p.x + 0.5, p.y + 0.5, p.z + 0.5);
        st.target(y, pit, true);
        if (sneak) st.sneak = true;
        return PlaceResult::ATTEMPTING;
    }
    return PlaceResult::NO_OPTION;
}
inline bool isFullCube(const std::string &n) {
    return (classify(n).flags & BF_SOLID) != 0;
}

// --- Common interface -------------------------------------------------------
class IMovement {
public:
    virtual ~IMovement() = default;
    virtual MoveType type() const = 0;
    virtual void reset() = 0;
    virtual MovementState tick(MoveContext &c, MovementState st) = 0;
    // Java Movement.a(MovementState): pre-move safety (sneak near hazards)
    virtual bool prepared(MoveContext &c, MovementState &st) = 0;
    // Java Movement.b(MovementState): can the current movement be cancelled
    virtual bool safeToCancel(const MoveContext &c, const MovementState &st) const = 0;
    // Java Movement.a(BlockStateInterface) / c(BlockStateInterface):
    // cells that must be cleared before walking, and cells needing placement
    virtual std::vector<BlockPos> breakCells(const MoveContext &c) const = 0;
    virtual std::vector<BlockPos> placeCells(const MoveContext &c) const = 0;
};

inline std::unique_ptr<IMovement> makeMovement(MoveType t, BlockPos src, BlockPos dest);

// --- Traverse ---------------------------------------------------------------
// Java MovementTraverse: constructor cells {dest.above, dest}, break {src,dest},
// place support {dest.below}. MovementTraverse.java:53-56, 70-72.
class MovementTraverse final : public IMovement {
    bool sprintAllowed_ = true;
public:
    MoveType type() const override { return MoveType::Traverse; }
    void reset() override { sprintAllowed_ = true; }
    bool prepared(MoveContext &c, MovementState &st) override {
        // MovementTraverse.a(MovementState):297-303
        if ((c.ps.feet() == c.src || c.ps.feet() == c.src.below(1)) &&
            c.dangerous(c.src.x, c.src.y - 1, c.src.z)) st.sneak = true;
        return true;
    }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        return st.status != MStatus::RUNNING || c.standable(c.dest.x, c.dest.y - 1, c.dest.z);
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override {
        // MovementTraverse constructor (:59): toBreak = {dest.above, dest}.
        return {c.dest, c.dest.above()};
    }
    std::vector<BlockPos> placeCells(const MoveContext &c) const override {
        if (!c.standable(c.dest.x, c.dest.y - 1, c.dest.z)) return {c.dest.below()};
        return {};
    }
    MovementState tick(MoveContext &c, MovementState st) override {
        const RuntimeSettings &S = c.settings();
        std::string head = c.name(c.dest.x, c.dest.y + 1, c.dest.z);
        std::string feet = c.name(c.dest.x, c.dest.y, c.dest.z);
        bool climbSrc = c.climbable(c.src.x, c.src.y - 1, c.src.z);
        BlockPos fp = c.ps.feet();

        // walkWhileBreaking: MovementTraverse.java:166-175
        if (!st.running()) {
            if (S.walkWhileBreaking && st.status == MStatus::PREPPING &&
                !c.dangerous(c.dest.x, c.dest.y + 1, c.dest.z) &&
                !c.dangerous(c.dest.x, c.dest.y, c.dest.z) && st.hasTarget &&
                std::max(std::fabs(c.ps.x - (c.dest.x + 0.5)),
                         std::fabs(c.ps.z - (c.dest.z + 0.5))) >= 0.83) {
                float yaw = yaw_to(c.ps.x, c.ps.y, c.ps.z,
                                   c.dest.x + 0.5, c.ps.y, c.dest.z + 0.5);
                float pitch = st.targetPitch;
                if (c.walkThrough(c.dest.x, c.dest.y + 1, c.dest.z) && head == "minecraft:air")
                    pitch = 26.0f;
                st.target(yaw, pitch, true).in(true, false, false, false);
                st.sprint = true;
            }
            return st;
        }
        if (S.allowWalkOnMagmaBlocks) st.sneak = true; // line 177-180 ( magma route cells )
        // doors / fence gates: lines 181-201
        if (head.find("_door") != std::string::npos || feet.find("_door") != std::string::npos) {
            if (head != "minecraft:iron_door" && feet != "minecraft:iron_door" &&
                !c.walkThrough(c.dest.x, c.dest.y + 1, c.dest.z)) {
                float y = yaw_to(c.ps.x, c.ps.y, c.ps.z,
                                 c.dest.x + 0.5, c.ps.y, c.dest.z + 0.5);
                st.target(y, st.targetPitch, false).in(false, false, false, false);
                st.clickRight = true;
                return st;
            }
        }
        bool clear = c.standable(c.dest.x, c.dest.y - 1, c.dest.z) || climbSrc;
        // wrong Y: lines 203-211 (zA = isLadder(src.below))
        if (fp.y != c.dest.y && !climbSrc) {
            if (fp.y >= c.dest.y) return st;
            st.jump = true;
        }
        if (clear) {
            if (fp == c.dest) { st.status = MStatus::SUCCESS; return st; }
            // overshootTraverse: lines 217-220 (never on the final step:
            // strict arrival requires genuinely reaching the goal node)
            if (S.overshootTraverse && !c.finalStep) {
                BlockPos o1 = c.dest.offset(c.dirX, c.dirZ);
                BlockPos o2 = o1.offset(c.dirX, c.dirZ);
                if (fp == o1 || fp == o2) { st.status = MStatus::SUCCESS; return st; }
            }
            // air above source/head: line 223-225
            if (c.ps.feetY() > c.src.y + 0.1 && !c.ps.onGround &&
                (c.walkThrough(c.src.x, c.src.y, c.src.z) ||
                 c.walkThrough(c.src.x, c.src.y + 1, c.src.z))) return st;
            bool inWater = c.water(c.dest.x, c.dest.y, c.dest.z) ||
                           c.water(c.dest.x, c.dest.y + 1, c.dest.z);
            bool magma = S.allowWalkOnMagmaBlocks &&
                         c.name(c.dest.x, c.dest.y - 1, c.dest.z) == "minecraft:magma_block";
            // sprint selection: lines 229-231 (no braking at intermediate nodes)
            if (sprintAllowed_ && S.allowSprint &&
                (!c.water(c.ps.feet().x, c.ps.feet().y, c.ps.feet().z) || S.sprintInWater) &&
                !inWater && !magma) st.sprint = true;
            if (fp.y != c.dest.y && c.dangerous(c.dest.x, c.dest.y - 1, c.dest.z) &&
                c.climbable(c.dest.x, c.dest.y - 1, c.dest.z)) st.jump = true;
            uiMoveTo(c, st, c.dest);
            return st;
        }
        sprintAllowed_ = false; // line 239
        // soul sand / slab edge correction: lines 240-244
        std::string below = c.name(fp.x, fp.y - 1, fp.z);
        if ((below == "minecraft:soul_sand" || below.find("slab") != std::string::npos) &&
            std::max(std::fabs(c.dest.x + 0.5 - c.ps.x),
                     std::fabs(c.dest.z + 0.5 - c.ps.z)) < 0.85) {
            uiPlace(c, st, c.dest.below(), false);
            st.in(false, true, false, false);
            return st;
        }
        // bridging: lines 245-264
        double dMax = std::max(std::fabs(c.ps.x - (c.dest.x + 0.5)),
                               std::fabs(c.ps.z - (c.dest.z + 0.5)));
        PlaceResult pr = uiPlace(c, st, c.dest.below(), !S.assumeSafeWalk);
        if ((pr == PlaceResult::READY_TO_PLACE || dMax < 0.6) && !S.assumeSafeWalk)
            st.sneak = true;
        if (pr == PlaceResult::READY_TO_PLACE) {
            if (c.ps.crouching || S.assumeSafeWalk) st.clickRight = true;
            return st;
        }
        if (pr == PlaceResult::ATTEMPTING) {
            if (dMax > 0.83) {
                float want = yaw_to(c.ps.x, c.ps.y, c.ps.z,
                                    c.dest.x + 0.5, c.ps.y, c.dest.z + 0.5);
                if (std::fabs(angle_diff(st.targetYaw, want)) < 0.1f)
                    st.in(true, false, false, false);
            } else if (st.hasTarget && std::fabs(angle_diff(c.ps.yaw, st.targetYaw)) < 1.0f) {
                st.clickLeft = true;
            }
            return st;
        }
        if (fp != c.dest) { uiMoveTo(c, st, c.dest); return st; }
        // final centering: lines 270-288
        double cx = (c.dest.x + c.src.x + 1.0) * 0.5;
        double cz = (c.dest.z + c.src.z + 1.0) * 0.5;
        float pitch = pitch_to(c.ps.x, c.ps.y, c.ps.z, cx, c.src.y - 0.5, cz);
        if (std::max(std::fabs(c.ps.x - cx), std::fabs(c.ps.z - cz)) < 0.29) {
            float backYaw = yaw_to(c.dest.x + 0.5, c.ps.y, c.dest.z + 0.5,
                                   c.ps.x, c.ps.y, c.ps.z);
            st.target(backYaw, pitch, true).in(false, true, false, false);
        } else {
            st.target(yaw_to(c.ps.x, c.ps.y, c.ps.z, cx, c.src.y - 0.5, cz), pitch, true);
        }
        if (host::reachable(c.src.x, c.src.y - 1, c.src.z, 4.5f)) st.clickRight = true;
        else if (st.hasTarget && std::fabs(angle_diff(c.ps.yaw, st.targetYaw)) < 1.0f)
            st.clickLeft = true;
        return st;
    }
};

// --- Ascend -----------------------------------------------------------------
// Java MovementAscend.mo127a:114-176. Cell set: {dest, src.above(2), dest.above}.
class MovementAscend final : public IMovement {
    int fail_ = 0;
public:
    MoveType type() const override { return MoveType::Ascend; }
    void reset() override { fail_ = 0; }
    bool prepared(MoveContext &c, MovementState &st) override { (void)c; (void)st; return true; }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        (void)c; return st.status != MStatus::RUNNING || fail_ == 0;
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override {
        // MovementAscend constructor (MovementAscend.java:32): toBreak =
        // {dest, src.above(2), dest.above()}.
        return {c.dest, c.src.above(2), c.dest.above()};
    }
    std::vector<BlockPos> placeCells(const MoveContext &c) const override {
        return {c.dest.below()};
    }
    MovementState tick(MoveContext &c, MovementState st) override {
        const RuntimeSettings &S = c.settings();
        if (c.ps.feet().y < c.src.y) { st.status = MStatus::UNREACHABLE; return st; }
        if (!st.running()) return st;
        if (c.ps.feet() == c.dest ||
            c.ps.feet() == BlockPos{c.dest.x, c.dest.y - 1, c.dest.z}) {
            st.status = MStatus::SUCCESS; return st;
        }
        if (!c.walkThrough(c.dest.x, c.dest.y, c.dest.z)) {
            ++fail_;
            PlaceResult pr = uiPlace(c, st, c.dest.below(), true);
            if (pr == PlaceResult::READY_TO_PLACE) {
                st.sneak = true;
                if (c.ps.crouching) st.clickRight = true;
            }
            if (fail_ > 10) st.in(false, true, false, false); // line 139-141
            return st;
        }
        uiMoveTo(c, st, c.dest);
        if (S.allowWalkOnMagmaBlocks &&
            c.name(c.dest.x, c.dest.y, c.dest.z) == "minecraft:magma_block") st.sneak = true;
        // bottom-slab support check: line 146-147
        if (c.name(c.src.x, c.src.y - 1, c.src.z).find("slab") != std::string::npos &&
            c.name(c.dest.x, c.dest.y - 1, c.dest.z).find("slab") == std::string::npos)
            return st;
        if (S.assumeStep || c.ps.feet() == c.src.above()) return st;
        int ax = std::abs(c.src.x - c.dest.x), az = std::abs(c.src.z - c.dest.z);
        double d1 = ax * std::fabs(c.dest.x + 0.5 - c.ps.x) +
                    az * std::fabs(c.dest.z + 0.5 - c.ps.z);
        double d2 = az * std::fabs(c.dest.x + 0.5 - c.ps.x) +
                    ax * std::fabs(c.dest.z + 0.5 - c.ps.z);
        if (std::fabs(ax * c.ps.vz + az * c.ps.vx) > 0.1) return st;
        bool allClear = true;
        for (int i = 0; i < 4; i++) {
            int nx = c.src.x + ((i == 0) ? 1 : (i == 1 ? -1 : 0));
            int nz = c.src.z + ((i == 2) ? 1 : (i == 3 ? -1 : 0));
            if (!c.walkThrough(nx, c.src.y + 2, nz)) { allClear = false; break; }
        }
        if (allClear) st.jump = true;
        else if (!(d1 > 1.2 || d2 > 0.2)) st.jump = true; // MovementAscend.java:146-149
        return st;
    }
};

// --- Descend ----------------------------------------------------------------
// Java MovementDescend.mo127a:147-178; overshoot cell: (2*dest - src, dest.y):156
class MovementDescend final : public IMovement {
    int ticks_ = 0;
public:
    MoveType type() const override { return MoveType::Descend; }
    void reset() override { ticks_ = 0; }
    bool prepared(MoveContext &c, MovementState &st) override { (void)c; (void)st; return true; }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        (void)c; return st.status != MStatus::RUNNING;
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override {
        // MovementDescend constructor (MovementDescend.java:27): toBreak =
        // {dest.above(2), dest.above(), dest}; toPlace = dest.below().
        return {c.dest.above(2), c.dest.above(), c.dest};
    }
    std::vector<BlockPos> placeCells(const MoveContext &c) const override { return {c.dest.below()}; }
    MovementState tick(MoveContext &c, MovementState st) override {
        if (!st.running()) return st;
        BlockPos over{2 * c.dest.x - c.src.x, c.dest.y, 2 * c.dest.z - c.src.z};
        bool groundedNear = c.walkThrough(c.dest.x, c.dest.y, c.dest.z) ||
                            c.ps.feetY() - c.dest.y < 0.5;
        if ((c.ps.feet() == c.dest || c.ps.feet() == over) && groundedNear) {
            st.status = MStatus::SUCCESS; return st;
        }
        // Java c() (MovementDescend.java:184-193): straight descent when the
        // over-column is blocked at feet but open at head/above.
        bool straight = !c.walkThrough(over.x, over.y, over.z) &&
                        c.walkThrough(over.x, over.y + 1, over.z) &&
                        c.walkThrough(over.x, over.y + 2, over.z);
        if (straight) {
            double tx = (c.src.x + 0.5) * 0.17 + (c.dest.x + 0.5) * 0.83;
            double tz = (c.src.z + 0.5) * 0.17 + (c.dest.z + 0.5) * 0.83;
            st.target(yaw_to(c.ps.x, c.ps.y, c.ps.z, tx, c.ps.y, tz), c.ps.pitch, false);
            st.in(true, false, false, false);
            return st;
        }
        double dx = c.ps.x - (c.dest.x + 0.5), dz = c.ps.z - (c.dest.z + 0.5);
        double dSqrt = std::sqrt(dx * dx + dz * dz);
        double sx = c.ps.x - (c.src.x + 0.5), sz = c.ps.z - (c.src.z + 0.5);
        double dSqrt2 = std::sqrt(sx * sx + sz * sz);
        if (c.settings().allowWalkOnMagmaBlocks &&
            c.name(c.ps.feet().x, c.ps.feet().y - 1, c.ps.feet().z) == "minecraft:magma_block")
            st.sneak = true;
        if (c.ps.feet() != c.dest || dSqrt > 0.25) {
            int t = ticks_++;
            // Java: >=20 attempts or dSqrt2 >= 1.25 -> aim at dest (lines 169-175)
            uiMoveTo(c, st, (t >= 20 || dSqrt2 >= 1.25) ? c.dest : over);
        }
        return st;
    }
};

// --- Diagonal ---------------------------------------------------------------
// Java MovementDiagonal.mo127a:205-248; corner cells f152a[0..5]:37-39,256-283
class MovementDiagonal final : public IMovement {
public:
    MoveType type() const override { return MoveType::Diagonal; }
    void reset() override {}
    bool prepared(MoveContext &c, MovementState &st) override { (void)c; (void)st; return true; }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        (void)c; (void)st; return true; // Java MovementDiagonal.a(MovementState) -> true
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override {
        // MovementDiagonal.a(BlockStateInterface) (MovementDiagonal.java:253-262):
        // toBreak is the last two positions of f152a = {dest, dest.above()}.
        return {c.dest, c.dest.above()};
    }
    std::vector<BlockPos> placeCells(const MoveContext &c) const override {
        // MovementDiagonal.c(BlockStateInterface) (:264-277): first four
        // positions = the two corner columns, feet + head.
        return {{c.src.x, c.src.y, c.dest.z}, {c.dest.x, c.src.y, c.src.z},
                {c.src.x, c.src.y + 1, c.dest.z}, {c.dest.x, c.src.y + 1, c.src.z}};
    }
    MovementState tick(MoveContext &c, MovementState st) override {
        if (!st.running()) return st;
        if (c.ps.feet() == c.dest) { st.status = MStatus::SUCCESS; return st; }
        if (!c.walkThrough(c.src.x, c.src.y - 1, c.src.z)) {
            bool headOk = c.walkThrough(c.ps.feet().x, c.ps.feet().y + 1, c.ps.feet().z);
            if (!headOk) { st.status = MStatus::UNREACHABLE; return st; }
        }
        if (c.dest.y > c.src.y && c.ps.feetY() < c.src.y + 0.1 && c.ps.horizontalCollision)
            st.jump = true; // line 221-223
        bool sprintOk = !c.water(c.ps.feet().x, c.ps.feet().y, c.ps.feet().z) ||
                        c.settings().sprintInWater;
        if (sprintOk) {
            for (int i = 0; i < 4; i++) {
                int x = (i & 1) ? c.dest.x : c.src.x;
                int z = (i & 2) ? c.dest.z : c.src.z;
                if (!c.walkThrough(x, c.src.y, z)) { sprintOk = false; break; }
            }
        }
        if (sprintOk && c.settings().allowSprint) st.sprint = true; // line 240-242
        if (c.settings().allowWalkOnMagmaBlocks &&
            c.name(c.ps.feet().x, c.ps.feet().y - 1, c.ps.feet().z) == "minecraft:magma_block")
            st.sneak = true;
        uiMoveTo(c, st, c.dest);
        return st;
    }
};

// --- Fall -------------------------------------------------------------------
// Java MovementFall.mo127a:59-152; bucket check MovementDescend.a(...):86-144
class MovementFall final : public IMovement {
public:
    MoveType type() const override { return MoveType::Fall; }
    void reset() override {}
    bool prepared(MoveContext &c, MovementState &st) override {
        // Java MovementFall.a(MovementState):169-180 (WAITING if column clear)
        if (st.status == MStatus::WAITING) return true;
        for (int i = 0; i < 4 && i < 4; i++) {
            if (!c.walkThrough(c.src.x + (c.dirX * i), c.src.y - i, c.src.z + (c.dirZ * i)))
                return true; // super.a
        }
        return true;
    }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        return c.ps.feet() == c.src || st.status != MStatus::RUNNING;
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override {
        std::vector<BlockPos> v;
        for (int y = c.src.y + 1; y >= c.dest.y; y--) v.push_back({c.dest.x, y, c.dest.z});
        return v;
    }
    std::vector<BlockPos> placeCells(const MoveContext &) const override { return {}; }
    MovementState tick(MoveContext &c, MovementState st) override {
        if (!st.running()) return st;
        float yaw = yaw_to(c.ps.x, c.ps.y, c.ps.z,
                           c.dest.x + 0.5, c.ps.y, c.dest.z + 0.5);
        bool destWater = c.water(c.dest.x, c.dest.y, c.dest.z);
        bool bucketNeeded = !destWater && c.settings().allowWaterBucketFall &&
                            c.settings().allowPlace && c.ps.dimension != -1 &&
                            host::has_item("minecraft:water_bucket") &&
                            c.ps.feetY() - c.dest.y > c.settings().maxFallHeightNoWater &&
                            c.ps.feetY() - c.dest.y <= c.settings().maxFallHeightBucket &&
                            !c.ps.onGround;
        if (c.name(c.dest.x, c.dest.y - 1, c.dest.z) == "minecraft:magma_block")
            st.sneak = true;
        if (bucketNeeded && c.ps.feetY() - c.dest.y < 4.5f && !c.ps.onGround) {
            host::select_item("minecraft:water_bucket");
            st.target(yaw, 90.0f, true);
            if (host::reachable(c.dest.x, c.dest.y, c.dest.z, 4.5f) ||
                host::reachable(c.dest.x, c.dest.y - 1, c.dest.z, 4.5f))
                st.clickRight = true;
            return st;
        }
        st.target(yaw, pitch_to(c.ps.x, c.ps.y, c.ps.z,
                                c.dest.x + 0.5, c.dest.y + 0.5, c.dest.z + 0.5), false);
        if (c.ps.feet() == c.dest && (c.ps.feetY() - c.dest.y < 0.094 || destWater)) {
            if (destWater && host::has_item("minecraft:bucket") && c.ps.vy < 0.0) {
                host::select_item("minecraft:bucket");
                st.clickRight = true;
                return st;
            }
            if (!destWater || c.ps.vy >= 0.0) { st.status = MStatus::SUCCESS; return st; }
        }
        // horizontal centering with velocity prediction (line 117-123)
        double cx = c.dest.x + 0.5, cz = c.dest.z + 0.5;
        if (std::fabs(c.ps.x + c.ps.vx - cx) > 0.1 ||
            std::fabs(c.ps.z + c.ps.vz - cz) > 0.1) {
            if (!c.ps.onGround && std::fabs(c.ps.vy) > 0.4) st.sneak = true;
            st.in(true, false, false, false);
        }
        // ladder landing nudge: lines 124-150
        int ladderDir = 0;
        for (int i = 0; i < 15; i++) {
            std::string n = c.name(c.ps.feet().x, c.ps.feet().y - 1 - i, c.ps.feet().z);
            if (n.find("ladder") != std::string::npos) { ladderDir = (i % 4) + 1; break; }
        }
        double ox = 0.0, oz = 0.0;
        if (ladderDir) { ox = ((ladderDir & 1) ? 0.125 : -(ladderDir & 1)); }
        else { ox = 0.125 * (c.src.x - c.dest.x); oz = 0.125 * (c.src.z - c.dest.z); }
        // horizontal centering keeps the current pitch (Java line 149 uses
        // calcRotationFromVec3d with withPitch=false for this final target)
        st.target(yaw_to(c.ps.x, c.ps.y, c.ps.z, cx + ox, c.ps.y, cz + oz),
                  c.ps.pitch, false);
        return st;
    }
};

// --- Downward ---------------------------------------------------------------
// Java MovementDownward.mo127a:54-79
class MovementDownward final : public IMovement {
    int ticks_ = 0;
public:
    MoveType type() const override { return MoveType::Downward; }
    void reset() override { ticks_ = 0; }
    bool prepared(MoveContext &c, MovementState &st) override { (void)c; (void)st; return true; }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        (void)c; return st.status != MStatus::RUNNING;
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override { return {c.dest}; }
    std::vector<BlockPos> placeCells(const MoveContext &) const override { return {}; }
    MovementState tick(MoveContext &c, MovementState st) override {
        if (!st.running()) return st;
        if (c.ps.feet() == c.dest) { st.status = MStatus::SUCCESS; return st; }
        double dx = c.ps.x - (c.dest.x + 0.5), dz = c.ps.z - (c.dest.z + 0.5);
        double dist = std::sqrt(dx * dx + dz * dz);
        int t = ticks_++;
        if (t < 10 && dist < 0.2) return st; // line 74-76
        uiMoveTo(c, st, c.dest);
        if (t >= c.settings().movementTimeoutTicks) st.status = MStatus::FAIL;
        return st;
    }
};

// --- Pillar -----------------------------------------------------------------
// Java MovementPillar.mo127a:115-190; throwaway place via InventoryBehavior:157
class MovementPillar final : public IMovement {
public:
    MoveType type() const override { return MoveType::Pillar; }
    void reset() override {}
    bool prepared(MoveContext &c, MovementState &st) override {
        // MovementPillar.a(MovementState):192-201
        if ((c.ps.feet() == c.src || c.ps.feet() == c.src.below()) &&
            c.dangerous(c.src.x, c.src.y - 1, c.src.z)) st.sneak = true;
        if (c.walkThrough(c.dest.x, c.dest.y + 1, c.dest.z)) return true;
        return true;
    }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        (void)c; return st.status != MStatus::RUNNING;
    }
    std::vector<BlockPos> breakCells(const MoveContext &c) const override {
        return {c.src.above(2)};
    }
    std::vector<BlockPos> placeCells(const MoveContext &c) const override { return {c.src}; }
    MovementState tick(MoveContext &c, MovementState st) override {
        if (!st.running()) return st;
        if (c.ps.feet().y < c.src.y) { st.status = MStatus::UNREACHABLE; return st; }
        bool climb = c.climbable(c.src.x, c.src.y, c.src.z);
        // Java MovementPillar.java:139: z = canWalkThrough(src) || isLadder(src)
        bool z = c.walkThrough(c.src.x, c.src.y, c.src.z) || climb;
        float yaw = yaw_to(c.ps.x, c.ps.y, c.ps.z,
                           c.dest.x + 0.5, c.ps.y, c.dest.z + 0.5);
        if (climb && c.climbable(c.dest.x, c.dest.y, c.dest.z)) {   // MovementPillar.java:124
            st.target(yaw, c.ps.pitch, false);
            if (std::fabs(c.ps.x - (c.dest.x + 0.5)) > 0.2 ||
                std::fabs(c.ps.z - (c.dest.z + 0.5)) > 0.2)
                st.in(true, false, false, false);
            if (c.ps.feet() == c.dest) st.status = MStatus::SUCCESS;
            return st;
        }
        if (climb) {
            uiMoveTo(c, st, c.dest);
            st.jump = true;
            if (c.ps.feet() == c.dest) st.status = MStatus::SUCCESS;
            return st;
        }
        // throwaway placement at src feet: lines 154-161
        if (!c.hasThrowaway() || !c.settings().allowPlace) {
            st.status = MStatus::UNREACHABLE; return st;
        }
        PlaceResult pr = uiPlace(c, st, c.src, true);
        if (pr == PlaceResult::NO_OPTION) { st.status = MStatus::UNREACHABLE; return st; }
        st.sneak = true;
        double dist = std::sqrt((c.ps.x - (c.src.x + 0.5)) * c.src.y +
                                c.src.y * (c.ps.z - (c.src.z + 0.5)));
        double hvel = std::sqrt(c.ps.vx * c.ps.vx + c.ps.vz * c.ps.vz);
        if (dist > 0.17) {
            st.in(true, false, false, false);
            st.target(yaw, c.ps.pitch, true);
        } else if (hvel < 0.05) {
            st.jump = c.ps.feetY() < c.dest.y;
        }
        if (!c.replaceable(c.src.x, c.src.y, c.src.z)) {
            // block already there: break it instead (lines 170-179)
            if (host::reachable(c.src.x, c.src.y, c.src.z, 4.5f)) {
                st.in(false, false, false, false);
                st.clickLeft = true;
                st.jump = false;
            }
        } else if (c.ps.crouching &&
                   (host::reachable(c.src.x, c.src.y - 1, c.src.z, 4.5f) ||
                    host::reachable(c.src.x, c.src.y, c.src.z, 4.5f)) &&
                   c.ps.feetY() > c.dest.y + 0.1) {
            st.clickRight = true;
        }
        if (c.ps.feet() == c.dest && z) st.status = MStatus::SUCCESS;  // MovementPillar.java:187-190
        return st;
    }
};

// --- Parkour ----------------------------------------------------------------
// Java MovementParkour.mo127a:171-220; sprint-jump distance 2/3/4 (a(int):132-143)
class MovementParkour final : public IMovement {
    int distance_ = 2;
    bool ascending_ = false;
public:
    void configure(int d, bool up) { distance_ = d; ascending_ = up; }
    MoveType type() const override { return MoveType::Parkour; }
    void reset() override {}
    bool prepared(MoveContext &c, MovementState &st) override { (void)c; (void)st; return true; }
    bool safeToCancel(const MoveContext &c, const MovementState &st) const override {
        (void)c; return st.status != MStatus::RUNNING; // Java MovementParkour.b():166-169
    }
    std::vector<BlockPos> breakCells(const MoveContext &) const override {
        // MovementParkour constructor (:36-42) passes an EMPTY toBreak array
        // (static field b) -- the jump arc is cleared by the executor's
        // walk-into logic, not by a break list.
        return {};
    }
    std::vector<BlockPos> placeCells(const MoveContext &c) const override {
        return {c.dest.below()};
    }
    MovementState tick(MoveContext &c, MovementState st) override {
        if (!st.running()) return st;
        if (c.ps.feet().y < c.src.y) {
            host::log("sorry"); // Java line 179
            st.status = MStatus::UNREACHABLE; return st;
        }
        if (distance_ >= 4 || ascending_) st.sprint = true; // line 183-185
        if (c.settings().allowWalkOnMagmaBlocks &&
            c.name(c.ps.feet().x, c.ps.feet().y - 1, c.ps.feet().z) == "minecraft:magma_block")
            st.sneak = true;
        uiMoveTo(c, st, c.dest);
        BlockPos fp = c.ps.feet();
        if (fp == c.dest) {
            std::string n = c.name(fp.x, fp.y, fp.z);
            if (is_climbable_name(n) || (c.ps.y - 1.62) - fp.y < 0.094) st.status = MStatus::SUCCESS;  // MovementParkour.java:186-193
            return st;
        }
        if (fp != c.src) {
            BlockPos next = c.src.offset(c.dirX, c.dirZ);
            if (fp == next || (c.ps.y - 1.62) > c.src.y + 1.0E-4) {   // :195-199
                // optional mid-air throwaway place: lines 200-203
                if (c.settings().allowPlace && c.hasThrowaway() && !c.ps.onGround &&
                    !c.standable(c.dest.x, c.dest.y - 1, c.dest.z) &&
                    uiPlace(c, st, c.dest.below(), false) == PlaceResult::READY_TO_PLACE)
                    st.clickRight = true;
                if (distance_ == 3 && !ascending_ &&
                    std::max(std::fabs(c.src.x + 0.5 - c.ps.x),
                             std::fabs(c.src.z + 0.5 - c.ps.z)) < 0.7)
                    return st; // line 204-208
                st.jump = true;
            } else if (fp != BlockPos{c.dest.x - c.dirX, c.dest.y, c.dest.z - c.dirZ}) {
                st.sprint = false;
                BlockPos back = fp == BlockPos{c.src.x - c.dirX, c.src.y, c.src.z - c.dirZ}
                    ? c.src : BlockPos{c.src.x - c.dirX, c.src.y, c.src.z - c.dirZ};
                uiMoveTo(c, st, back); // line 210-216
            }
        }
        return st;
    }
};

inline std::unique_ptr<IMovement> makeMovement(MoveType t, BlockPos src, BlockPos dest) {
    int dx = dest.x - src.x, dz = dest.z - src.z;
    std::unique_ptr<IMovement> m;
    switch (t) {
        case MoveType::Traverse: m = std::make_unique<MovementTraverse>(); break;
        case MoveType::Ascend:   m = std::make_unique<MovementAscend>(); break;
        case MoveType::Descend:  m = std::make_unique<MovementDescend>(); break;
        case MoveType::Diagonal: m = std::make_unique<MovementDiagonal>(); break;
        case MoveType::Fall:     m = std::make_unique<MovementFall>(); break;
        case MoveType::Downward: m = std::make_unique<MovementDownward>(); break;
        case MoveType::Pillar:   m = std::make_unique<MovementPillar>(); break;
        case MoveType::Parkour: {
            auto p = std::make_unique<MovementParkour>();
            p->configure(std::abs(dx) + std::abs(dz), dest.y > src.y);
            m = std::move(p);
            break;
        }
    }
    return m;
}

} // namespace bt
} // namespace baritone
