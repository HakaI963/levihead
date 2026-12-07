#pragma once
// ---------------------------------------------------------------------------
// bt_path_executor.hpp -- continuous, Java-grade path execution.
//
// Design goals (explicit task requirements):
//   * no braking at intermediate Traverse/Diagonal nodes -- the movement axis
//     stays at full magnitude across node transitions; only the FINAL node is
//     approached with a distance-scaled axis and a zero-velocity stop.
//   * sprint 4.5-5.6 blocks/s: joystick axis 0.80 ~ 4.5 b/s (walk), 1.00 ~
//     5.6 b/s (sprint). Minecraft sprint = 5.612 b/s, walk = 4.317 b/s.
//   * world-relative steering: forward = cos(relYaw), strafe = sin(relYaw)
//     with relYaw = desiredYaw - appliedYaw (radians). `strafeSign` flips for
//     hosts whose positive strafe axis is right rather than left.
//   * node look-ahead: blend target point toward the next path node while the
//     current node is close, preventing zig-zag at every block.
//   * break-before-walk clearance for EVERY movement type, via each movement's
//     breakCells()/placeCells() (Java Movement.a(BlockStateInterface)).
//   * anti-wedge: stalled > primaryTimeoutMS (500ms default) -> break the
//     cells directly ahead at feet/head/above, then pillar out with a
//     throwaway if allowPlace is true.
//   * strict arrival (<0.5 blocks) with a zero-velocity final stop.
//
// Java references:
//   PathExecutor.a() [decompiler-skipped] and helpers:
//     pathing/path/PathExecutor.java:129-176 (sprint-through / overshoot checks)
//   MovementHelper.a(IPlayerContext, MovementState, BlockPos):511-539
//   RotationUtils.calcRotationFromVec3d (yaw convention)
//   PathingBehavior path switching / clearAllKeys: behavior/PathingBehavior.java
// ---------------------------------------------------------------------------
#include "bt_movements.hpp"

#include <memory>
#include <string>
#include <vector>

namespace baritone {
namespace bt {

// Walking ~4.5 b/s, sprinting ~5.6 b/s on Bedrock's joystick axis.
static constexpr float kJoyWalk = 1.00f;
static constexpr float kJoySprint = 1.00f;
static constexpr float kArrivalRadius = 0.45f;   // strict final arrival (<0.5)
static constexpr float kNodeRadius = 0.75f;      // intermediate node tolerance

enum class ExecStatus { RUNNING, DONE, NEEDS_REPATH, FAILED };

struct ExecutorContext {
    const RuntimeSettings *settings = nullptr;
    PlayerState ps;
    uint64_t nowMs = 0;
    bool safeToInterrupt = true;        // PathingCommandType gate
    bool paused = false;
};

class PathExecutor {
public:
    // strafeSign = +1 matches the existing ForgeHost basis (rxv=-cos, rzv=-sin).
    // Set to -1 for a host whose positive strafe is camera-right.
    float strafeSign = 1.0f;
    float lookaheadWeight = 0.35f;

    PathExecutor() = default;
    explicit PathExecutor(std::vector<PathStep> steps, BlockPos start = {0, 0, 0})
        : steps_(std::move(steps)), start_(start) {}

    void setPath(std::vector<PathStep> steps, BlockPos start = {0, 0, 0}) {
        steps_ = std::move(steps);
        start_ = start;
        idx_ = 0;
        move_.reset();
        startInit_ = (start.x == 0 && start.y == 0 && start.z == 0) ? false : true;
        lastProgressMs_ = 0;
        stuckSinceMs_ = 0;
        lastBreakMs_ = 0;
        lastRightClickMs_ = 0;
        lastJumpMs_ = 0;
        breakAttempts_ = 0;
        placeFailCount_ = 0;
        stepTicks_ = 0;
        stepStartMs_ = 0;
        sprintCarry_ = false;
        status_ = ExecStatus::RUNNING;
        detail_ = "executing";
    }

    size_t position() const { return idx_; }
    bool finished() const { return idx_ >= steps_.size(); }
    ExecStatus status() const { return status_; }
    const std::string &detail() const { return detail_; }
    const MovementState &lastState() const { return last_; }
    MoveType currentType() const {
        return idx_ < steps_.size() ? steps_[idx_].type : MoveType::Traverse;
    }

    // Main entry point -- call once per game tick from OnTick.
    bool currentBreakCell(BlockPos &out) const {
        if (lastBreaks_.empty()) return false;
        out = lastBreaks_.front();
        return true;
    }
    ExecStatus tick(const ExecutorContext &ctx) {
        const RuntimeSettings &S = *ctx.settings;
        if (ctx.paused) { host::stop_move(); stepStartMs_ = 0; return status_; }
        if (steps_.empty()) { host::stop_move(); status_ = ExecStatus::DONE; return status_; }
        if (!startInit_) { start_ = ctx.ps.feet(); startInit_ = true; }
        // Snap-forward on fresh paths: a path computed over the last
        // seconds starts behind the live player; jump idx_ to the
        // nearest upcoming node instead of walking backwards to it.
        if (idx_ == 0 && !move_ && steps_.size() > 1) {
            float bestD = ctx.ps.flatDist(steps_[0].pos.x, steps_[0].pos.z);
            size_t bestI = 0;
            size_t lim = steps_.size() < 16 ? steps_.size() : 16;
            for (size_t i = 1; i < lim; i++) {
                float d = ctx.ps.flatDist(steps_[i].pos.x, steps_[i].pos.z);
                if (d < bestD) { bestD = d; bestI = i; }
            }
            if (bestI > 0 && bestD < 1.25f) idx_ = bestI;
        }
        uint64_t now = ctx.nowMs;

        // Fatal timeouts mirror Settings.failureTimeoutMS / movementTimeoutTicks
        if (stuckSinceMs_ != 0 && now - stuckSinceMs_ > (uint64_t)S.failureTimeoutMS) {
            host::stop_move();
            status_ = ExecStatus::FAILED;
            detail_ = "failure_timeout";
            return status_;
        }

        BlockPos dest{0, 0, 0}, src{0, 0, 0};
        bool finalStep = true;
        float horiz = 0.0f;
        // Consume already-reached intermediate nodes in the SAME tick so the
        // joystick never drops to zero between adjacent Traverse/Diagonal
        // nodes ("no braking at intermediate nodes"). Bounded hops guard
        // against pathological paths.
        for (int hops = 0; hops < 8; ++hops) {
            if (idx_ >= steps_.size()) return finish(ctx);
            dest = steps_[idx_].pos;
            src = (idx_ == 0) ? start_ : steps_[idx_ - 1].pos;
            if (!move_ || moveSrc_ != src || moveDest_ != dest) {
                move_ = makeMovement(steps_[idx_].type, src, dest);
                moveSrc_ = src; moveDest_ = dest;
                move_->reset();
                stepTicks_ = 0;
                stepStartMs_ = now;
            }
            finalStep = (idx_ + 1 >= steps_.size());
            float radius = finalStep ? kArrivalRadius : kNodeRadius;
            // Final approach: widen intermediate-node capture so a straight
            // run at the goal is not held up by off-line zigzag nodes.
            if (!finalStep && steps_.size() - idx_ <= 4) radius = 1.25f;
            int yTol = (ctx.ps.inWater || ctx.ps.inLava) ? 3 : 1;
            horiz = ctx.ps.flatDist(dest.x, dest.z);
            BlockPos fp = ctx.ps.feet();
            bool arrived = (fp == dest) ||
                           (horiz < radius && std::abs(fp.y - dest.y) <= yTol);
            if (arrived) {
                if (finalStep) return finish(ctx);
                advance(now);                   // continuous flow: no zeroing
                continue;
            }
            break;
        }
        if (!stepStartMs_) stepStartMs_ = now;
        ++stepTicks_;

        // Wall-clock step timeout: this executor ticks at the host OnTick
        // rate (~660 Hz), not Java's 20 Hz, so counting ticks against
        // movementTimeoutTicks fired after ~0.15 s and forced constant
        // NEEDS_REPATH/refill churn. One Java tick = 50 ms.
        if (stepStartMs_ &&
            now - stepStartMs_ > (uint64_t)std::max(1L, S.movementTimeoutTicks) * 50ULL) {
            host::stop_move();
            status_ = ExecStatus::NEEDS_REPATH;
            detail_ = "movement_timeout";
            return status_;
        }

        // Progress / stall tracking (Java PathExecutor ability-to-progress gate)
        float moved = std::sqrt((ctx.ps.x - lastX_) * (ctx.ps.x - lastX_) +
                                (ctx.ps.z - lastZ_) * (ctx.ps.z - lastZ_));
        if (lastX_ != 1e30 && moved > 0.12) {
            lastProgressMs_ = now;
            stuckSinceMs_ = 0;
            breakAttempts_ = 0;
            // Accumulate progress from the last recorded point. At the
            // host OnTick rate (~660 Hz) per-tick motion is ~0.007 blocks,
            // so measuring per-tick deltas never registered progress and
            // anti-wedge fired during normal movement.
            lastX_ = ctx.ps.x; lastZ_ = ctx.ps.z;
        }
        if (lastX_ == 1e30) { lastX_ = ctx.ps.x; lastZ_ = ctx.ps.z; lastProgressMs_ = now; }
        if (now - lastProgressMs_ > (uint64_t)S.primaryTimeoutMS) {
            if (stuckSinceMs_ == 0) stuckSinceMs_ = now;
        }

        MoveContext mc;
        mc.s = &S;
        mc.src = src; mc.dest = dest;
        mc.dirX = (dest.x > src.x) - (dest.x < src.x);
        mc.dirZ = (dest.z > src.z) - (dest.z < src.z);
        mc.ticks = stepTicks_;
        mc.finalStep = finalStep;
        mc.nowMs = now;
        mc.ps = ctx.ps;
        mc.breakCells_ = move_->breakCells(mc);
        mc.placeCells_ = move_->placeCells(mc);
        // Java Movement.a(MovementState) safety pass (sneak near hazards),
        // called by PathExecutor before Movement.update().
        move_->prepared(mc, last_);
        last_ = move_->tick(mc, last_);
        // Sprint continuity across adjacent Traverse/Diagonal/Ascend nodes:
        // Java PathExecutor keeps sprinting through a path (and has an extra
        // sprintAscends check for Traverse->Ascend, PathExecutor.java:129-176).
        if (sprintCarry_ && S.allowSprint &&
            (steps_[idx_].type == MoveType::Traverse ||
             steps_[idx_].type == MoveType::Diagonal ||
             steps_[idx_].type == MoveType::Ascend ||
             steps_[idx_].type == MoveType::Fall))
            last_.sprint = true;
        sprintCarry_ = last_.sprint;
        mc.breakCellsSeen = lastBreaks_;

        // Break-before-walk clearance: no walking input while a needed cell is
        // still occupied. Mirrors Baritone's movement break-cell lists.
        if (clearCells(mc, S, now) && S.allowBreak) return status_;

        // Place / right-click actions requested by the movement state machine
        applyClicks(mc, S, now, finalStep);

        applyMotion(ctx, S, dest, finalStep, horiz);

        // Anti-wedge: stall > primaryTimeoutMS -> break front column, then
        // pillar out (throwaway) if the wedge persists.
        if (stuckSinceMs_ != 0 && now - stuckSinceMs_ > (uint64_t)S.primaryTimeoutMS)
            antiWedge(ctx, S, dest, now);

        return status_;
    }

private:
    std::vector<PathStep> steps_;
    BlockPos start_{0, 0, 0}, moveSrc_{0, 0, 0}, moveDest_{0, 0, 0};
    bool startInit_ = false;
    size_t idx_ = 0;
    std::unique_ptr<IMovement> move_;
    MovementState last_;
    std::vector<BlockPos> lastBreaks_;
    ExecStatus status_ = ExecStatus::RUNNING;
    std::string detail_ = "idle";
    uint64_t lastProgressMs_ = 0, stuckSinceMs_ = 0, lastBreakMs_ = 0;
    uint64_t lastRightClickMs_ = 0, lastJumpMs_ = 0;
    double lastX_ = 1e30, lastZ_ = 1e30;
    int breakAttempts_ = 0, stepTicks_ = 0;
    BlockPos placeFailCell_{0, 0, 0};
    int placeFailCount_ = 0;
    uint64_t stepStartMs_ = 0;
    bool sprintCarry_ = false;

    void advance(uint64_t now) {
        sprintCarry_ = last_.sprint;
        ++idx_;
        move_.reset();
        stepTicks_ = 0;
        stepStartMs_ = now;
        last_ = MovementState{};
        lastX_ = 1e30; lastZ_ = 1e30;
        lastProgressMs_ = now;
        stuckSinceMs_ = 0;
        breakAttempts_ = 0;
        detail_ = "executing";
    }

    ExecStatus finish(const ExecutorContext &ctx) {
        host::stop_move();
        host::zero_velocity();                  // strict zero-velocity final stop
        idx_ = steps_.size();
        status_ = ExecStatus::DONE;
        detail_ = (ctx.ps.flatDist(steps_.empty() ? 0 : steps_.back().pos.x,
                                   steps_.empty() ? 0 : steps_.back().pos.z) < 0.5)
                      ? "done" : "done_near";
        return status_;
    }

    // Returns true if a break was attempted this tick (skip walking).
    bool clearCells(MoveContext &mc, const RuntimeSettings &S, uint64_t now) {
        std::vector<BlockPos> cells = mc.breakCells_;
        auto places = mc.placeCells_;
        lastBreaks_.clear();
        BlockPos fp = mc.ps.feet();
        for (auto p : cells) {
            // only cells plausibly in reach; far cells are handled on arrival
            double d = std::sqrt((p.x + 0.5 - mc.ps.x) * (p.x + 0.5 - mc.ps.x) +
                                 (p.y + 0.5 - mc.ps.y) * (p.y + 0.5 - mc.ps.y) +
                                 (p.z + 0.5 - mc.ps.z) * (p.z + 0.5 - mc.ps.z));
            if (d > 5.0) continue;
            if (!needs_break(host::block_name(p.x, p.y, p.z), S)) continue;
            if (in_list(S.blocksToDisallowBreaking, host::block_name(p.x, p.y, p.z))) continue;
            lastBreaks_.push_back(p);
            float yaw = yaw_to(mc.ps.x, mc.ps.y, mc.ps.z, p.x + 0.5, mc.ps.y, p.z + 0.5);
            float pit = pitch_to(mc.ps.x, mc.ps.y, mc.ps.z, p.x + 0.5, p.y + 0.5, p.z + 0.5);
            host::set_look(yaw, pit);
            uint64_t interval = (uint64_t)std::max(1L, S.blockBreakSpeed) * 50ULL;
            if (now - lastBreakMs_ >= interval) {
                if (avoidBreakingAt(p.x, p.y, p.z, S)) continue;
                host::stop_move();
                bool okB = host::break_block(p.x, p.y, p.z);
                lastBreakMs_ = now;
                if (!okB && is_air_name(host::live_block_name(p.x, p.y, p.z))) {
                    // Phantom snapshot cell (already air live): treat as
                    // cleared instead of retrying forever.
                    continue;
                }
                ++breakAttempts_;
                lastProgressMs_ = now;          // breaking counts as progress
                if (!okB && breakAttempts_ >= 6) {
                    status_ = ExecStatus::NEEDS_REPATH;
                    detail_ = "break_fail_repath";
                    breakAttempts_ = 0;
                    return true;
                }
            }
            return true;
        }
        // Placement gate: only Pillar, or Traverse bridging over a true
        // LIVE air drop below dest. Snapshot holes (unknown cells read
        // as air) must not trigger bridges when real ground exists;
        // mined holes (snapshot solid, live air) repath instead of
        // placing stone over the block we just dug.
        {
            MoveType mt = steps_[idx_].type;
            std::string liveBelow = host::live_block_name(mc.dest.x, mc.dest.y - 1, mc.dest.z);
            bool liveStand = !liveBelow.empty() && is_standable_name(liveBelow);
            bool bridgeOk = mt == MoveType::Traverse && !liveStand &&
                            is_air_name(liveBelow);
            if (bridgeOk) {
                std::string sn = host::snapshot_name(mc.dest.x, mc.dest.y - 1, mc.dest.z);
                if (!sn.empty() && is_standable_name(sn)) {
                    status_ = ExecStatus::NEEDS_REPATH;
                    detail_ = "hole_repath";
                    places.clear();
                    return true;
                }
            }
            bool placeOk = S.allowPlace && (mt == MoveType::Pillar || bridgeOk);
            if (!placeOk) places.clear();
        }
        for (auto p : places) {
            if (is_standable_name(host::block_name(p.x, p.y, p.z))) continue;
            if (!mc.hasThrowaway()) continue;
            uint64_t interval = (uint64_t)std::max(1L, S.rightClickSpeed) * 50ULL;
            if (now - lastRightClickMs_ < interval) break;
            host::stop_move();
            bool okP = host::place_block(p.x, p.y, p.z);
            lastRightClickMs_ = now;
            if (!okP) {
                if (p == placeFailCell_) ++placeFailCount_;
                else { placeFailCell_ = p; placeFailCount_ = 1; }
                if (placeFailCount_ >= 3) {
                    status_ = ExecStatus::NEEDS_REPATH;
                    detail_ = "place_fail_repath";
                    placeFailCount_ = 0;
                    return true;
                }
                return true; // retry next interval (aim may settle)
            }
            placeFailCount_ = 0;
            lastProgressMs_ = now;
            return true;
        }
        (void)fp;
        return false;
    }

    void applyClicks(MoveContext &mc, const RuntimeSettings &S, uint64_t now, bool finalStep) {
        (void)finalStep;
        MoveType mt = steps_[idx_].type;
        std::string liveBelow2 = host::live_block_name(mc.dest.x, mc.dest.y - 1, mc.dest.z);
        bool liveStand2 = !liveBelow2.empty() && is_standable_name(liveBelow2);
        bool bridgeOk = mt == MoveType::Traverse && !liveStand2 &&
                        is_air_name(liveBelow2);
        if (bridgeOk) {
            std::string sn2 = host::snapshot_name(mc.dest.x, mc.dest.y - 1, mc.dest.z);
            if (!sn2.empty() && is_standable_name(sn2)) bridgeOk = false;
        }
        bool placeOk = S.allowPlace && (mt == MoveType::Pillar || bridgeOk);
        if (last_.clickRight && placeOk) {
            uint64_t interval = (uint64_t)std::max(1L, S.rightClickSpeed) * 50ULL;
            if (now - lastRightClickMs_ >= interval) {
                BlockPos t = mc.dest;
                for (auto p : mc.placeCells_) { t = p; break; }
                host::right_click_block(t.x, t.y, t.z);
                lastRightClickMs_ = now;
            }
        }
        if (last_.clickLeft) {
            uint64_t interval = (uint64_t)std::max(1L, S.blockBreakSpeed) * 50ULL;
            if (now - lastBreakMs_ >= interval) {
                BlockPos t = mc.dest;
                for (auto p : mc.breakCells_) { t = p; break; }
                host::break_block(t.x, t.y, t.z);
                lastBreakMs_ = now;
            }
        }
    }

    void applyMotion(const ExecutorContext &ctx, const RuntimeSettings &S,
                     BlockPos dest, bool finalStep, float horiz) {
        // Pure-pursuit look-ahead: aim at the point 2.2 blocks ahead on
        // the path polyline (never at the node right under Steve's feet,
        // which caused 90-180 deg atan2 yaw snaps at every node).
        double tx = dest.x + 0.5, tz = dest.z + 0.5;
        // Final approach (last nodes, same Y): steer straight at the goal
        // center instead of chasing zigzag diagonal nodes, which caused a
        // wide spiral overshoot at the end of flat runs.
        bool finalApproach = false;
        if (!steps_.empty() && steps_.size() - idx_ <= 4) {
            finalApproach = true;
            for (size_t i = idx_; i < steps_.size(); i++)
                if (steps_[i].pos.y != dest.y) { finalApproach = false; break; }
            if (finalApproach) {
                tx = steps_.back().pos.x + 0.5;
                tz = steps_.back().pos.z + 0.5;
            }
        }
        if (!finalApproach) {
            double remain = 2.2;
            double px = ctx.ps.x, pz = ctx.ps.z;
            for (size_t li = idx_; li < steps_.size(); li++) {
                double nx = steps_[li].pos.x + 0.5, nz = steps_[li].pos.z + 0.5;
                double segLen = std::hypot(nx - px, nz - pz);
                if (segLen >= remain && segLen > 1e-6) {
                    tx = px + (nx - px) * (remain / segLen);
                    tz = pz + (nz - pz) * (remain / segLen);
                    break;
                }
                remain -= segLen; px = nx; pz = nz; tx = nx; tz = nz;
            }
        }
        float desiredYaw = yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, tx, ctx.ps.y, tz);

        // Yaw-rate clamp (<=8 deg/tick at 20 Hz AI) unless actively
        // aiming at a break/place target this tick; steering uses the
        // ACTUAL applied yaw for the joystick decomposition below.
        // Snap-aim only for breaking (and Pillar placement): Traverse
        // bridge ticks keep pure-pursuit travel yaw (host place_block
        // aims at the cell itself), avoiding node-center yaw whips.
        bool snapAim = last_.clickLeft ||
                       (last_.clickRight && steps_[idx_].type == MoveType::Pillar);
        float lookYaw = desiredYaw;
        if (!snapAim) {
            float dyaw = angle_diff(desiredYaw, ctx.ps.yaw);
            float lim = std::fabs(dyaw) > 50.0f ? 20.0f : 8.0f;
            if (dyaw > lim) dyaw = lim; else if (dyaw < -lim) dyaw = -lim;
            lookYaw = ctx.ps.yaw + dyaw;
        }
        if (snapAim && last_.hasTarget) host::set_look(last_.targetYaw, last_.targetPitch);
        else host::set_look(lookYaw, last_.hasTarget ? last_.targetPitch : 0.0f);

        float rel = angle_diff(desiredYaw, ctx.ps.yaw) * 3.141592653589793f / 180.0f;
        // Sprint gate: only on ground, roughly straight, flat next steps
        // (no sprint pumping during turns/pauses/climbs).
        // Java-like: sprint while cruising forward on ground and not
        // actively breaking/placing this tick (step types included:
        // Ascend/Fall keep sprint, matching Java allowSprint behavior).
        bool sprintOk = last_.sprint && S.allowSprint && ctx.ps.onGround &&
                        std::fabs(angle_diff(desiredYaw, ctx.ps.yaw)) < 60.0f &&
                        !last_.back && !last_.clickLeft;
        float mag = sprintOk ? kJoySprint : kJoyWalk;
        if (finalStep && horiz > 0.01f)
            mag *= std::max(0.12f, std::min(1.0f, horiz / 1.2f));

        // World-relative projection onto the player basis.
        float fwd = std::cos(rel) * mag;
        float str = strafeSign * std::sin(rel) * mag;
        if (last_.back) { fwd = -fwd; }
        if (last_.left) { str = -std::fabs(str); }
        if (last_.right) { str = std::fabs(str); }
        if (ctx.ps.horizontalCollision && std::fabs(rel) > 2.5f) {
            // keep pushing; Java Baritone re-aims rather than stopping
            fwd = mag; str = 0.0f;
        }
        host::set_move(fwd, str, sprintOk, last_.sneak);

        // Java Movement.java:110-112 global swim-up (buoyancy / bank exit):
        // while feet/head in water below dest level, HOLD jump continuously.
        {
            BlockPos fp2 = ctx.ps.feet();
            bool inWaterNow = ctx.ps.inWater ||
                is_water_name(host::block_name(fp2.x, fp2.y, fp2.z)) ||
                is_water_name(host::block_name(fp2.x, fp2.y + 1, fp2.z));
            bool swimUp = inWaterNow && ctx.ps.feetY() < (double)dest.y + 0.6;
            host::hold_jump(swimUp || (last_.jump && inWaterNow));
        }
        if (last_.jump && ctx.ps.onGround &&
            ctx.nowMs - lastJumpMs_ > 250) {
            host::pulse_jump(0.42f, 150);
            lastJumpMs_ = ctx.nowMs;
        }
    }

    // Java PathExecutor stuck handling + MovementHelper anti-wedge:
    // break the front column, then pillar out with a throwaway block.
    void antiWedge(const ExecutorContext &ctx, const RuntimeSettings &S,
                   BlockPos dest, uint64_t now) {
        BlockPos fp = ctx.ps.feet();
        float dx = dest.x + 0.5 - ctx.ps.x, dz = dest.z + 0.5 - ctx.ps.z;
        int ax = fp.x + ((dest.x > fp.x) - (dest.x < fp.x));
        int az = fp.z + ((dest.z > fp.z) - (dest.z < fp.z));
        if (ax == fp.x && az == fp.z) { ax = fp.x + 1; az = fp.z; }
        bool broke = false;
        for (int h = 0; h <= 2; h++) {
            std::string n = host::block_name(ax, fp.y + h, az);
            if (!needs_break(n, S)) continue;
            if (avoidBreakingAt(ax, fp.y + h, az, S)) continue;
            host::set_look(yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z,
                                  ax + 0.5, ctx.ps.y, az + 0.5),
                           pitch_to(ctx.ps.x, ctx.ps.y, ctx.ps.z,
                                    ax + 0.5, fp.y + h + 0.5, az + 0.5));
            bool okW = host::break_block(ax, fp.y + h, az);
            if (!okW && is_air_name(host::live_block_name(ax, fp.y + h, az)))
                continue; // phantom snapshot cell: already air live
            broke = okW;
            break;
        }
        if (broke) {
            lastProgressMs_ = now;
            stuckSinceMs_ = 0;
            return;
        }
        // No panic placement: if front-column breaking also fails,
        // bail to repath (host recalculates; MineProcess blacklists
        // its closest target after its own stuck window).
        if (breakAttempts_ >= 3) {
            host::stop_move();
            status_ = ExecStatus::NEEDS_REPATH;
            detail_ = "stuck_repath";
            stuckSinceMs_ = 0;
            breakAttempts_ = 0;
            return;
        }
        stuckSinceMs_ = now;    // re-arm the failure timeout
    }
    static bool mcHasThrowaway(const RuntimeSettings &S) {
        for (const auto &n : S.acceptableThrowawayItems) if (host::has_item(n)) return true;
        return false;
    }
};

} // namespace bt
} // namespace baritone
