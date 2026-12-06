#pragma once
// ---------------------------------------------------------------------------
// bt_goal_view.hpp -- uniform, non-owning view over every Goal the core uses.
//
// The Java command/process layer prints goals with Goal.toString() and the
// ForgeHost bridge needs a GoalSpec {type,x,y,z,range}. C++ has no common
// toString, so this header centralises one dynamic_cast ladder. Keep the
// most-derived cases first (GoalBreak extends GoalGetToBlock, GoalPlace
// extends GoalBlock, GoalThreeBlocks extends GoalTwoBlocks, ...).
//
// Goal classes live in src/baritone_core.hpp (api/pathing/goals parity) and
// bt_processes.hpp (MineProcess.GoalThreeBlocks:68-111,
// BuilderProcess.GoalBreak:269 / GoalPlace:294).
// ---------------------------------------------------------------------------
#include "bt_process_manager.hpp"

#include <string>

namespace baritone {
namespace bt {

// Mirrors baritone.api.process GoalReqType in bt_processes.hpp:51 so the
// host can reuse its existing GoalSpec converter (ForgeHost.cpp makeGoal).
enum class GoalKind {
    BLOCK, XZ, YLEVEL, NEAR, TWO_BLOCKS, GET_TO_BLOCK, AXIS, INVERTED,
    COMPOSITE, RUNAWAY, STRICT_DIRECTION, BREAK, PLACE, THREE_BLOCKS, UNKNOWN
};

struct GoalView {
    GoalKind kind = GoalKind::UNKNOWN;
    int x = 0, y = 0, z = 0, range = 0;
    bool hasY = false;
    std::string text;
};

inline std::string goalToString(const Goal *g);

inline GoalView goalView(const Goal *g) {
    GoalView v;
    if (!g) { v.text = "null"; return v; }
    // --- process-specific goals first (most derived) ---
    if (auto *p = dynamic_cast<const GoalThreeBlocks *>(g)) {
        v.kind = GoalKind::THREE_BLOCKS; v.x = p->x; v.y = p->y; v.z = p->z;
    } else if (auto *p = dynamic_cast<const GoalBreak *>(g)) {
        v.kind = GoalKind::BREAK; v.x = p->x; v.y = p->y; v.z = p->z;
    } else if (auto *p = dynamic_cast<const GoalPlace *>(g)) {
        v.kind = GoalKind::PLACE; v.x = p->x; v.y = p->y; v.z = p->z;
    } else if (auto *p = dynamic_cast<const ExploreProcess::GoalXZWithY *>(g)) {
        v.kind = GoalKind::XZ; v.x = p->x; v.z = p->z; v.y = p->y; v.hasY = true;
    } else if (auto *p = dynamic_cast<const GoalBlock *>(g)) {
        v.kind = GoalKind::BLOCK; v.x = p->x; v.y = p->y; v.z = p->z;
    } else if (auto *p = dynamic_cast<const GoalTwoBlocks *>(g)) {
        v.kind = GoalKind::TWO_BLOCKS; v.x = p->x; v.y = p->y; v.z = p->z;
    } else if (auto *p = dynamic_cast<const GoalGetToBlock *>(g)) {
        v.kind = GoalKind::GET_TO_BLOCK; v.x = p->x; v.y = p->y; v.z = p->z;
    } else if (auto *p = dynamic_cast<const GoalNear *>(g)) {
        v.kind = GoalKind::NEAR; v.x = p->x; v.y = p->y; v.z = p->z; v.range = p->rangeSq;
    } else if (auto *p = dynamic_cast<const GoalAxis *>(g)) {
        v.kind = GoalKind::AXIS; v.y = p->axisHeight;
    } else if (auto *p = dynamic_cast<const GoalYLevel *>(g)) {
        v.kind = GoalKind::YLEVEL; v.y = p->level;
    } else if (auto *p = dynamic_cast<const GoalXZ *>(g)) {
        v.kind = GoalKind::XZ; v.x = p->x; v.z = p->z;
    } else if (dynamic_cast<const GoalInverted *>(g)) {
        v.kind = GoalKind::INVERTED;
    } else if (auto *p = dynamic_cast<const GoalComposite *>(g)) {
        v.kind = GoalKind::COMPOSITE;
        if (!p->goals.empty()) {
            GoalView sub = goalView(p->goals[0]);
            v.x = sub.x; v.y = sub.y; v.z = sub.z; v.range = sub.range; v.hasY = sub.hasY;
        }
    } else if (auto *p = dynamic_cast<const GoalRunAway *>(g)) {
        v.kind = GoalKind::RUNAWAY; v.hasY = p->hasY; v.y = p->maintainY;
        v.range = p->distanceSq;
    } else if (auto *p = dynamic_cast<const GoalStrictDirection *>(g)) {
        v.kind = GoalKind::STRICT_DIRECTION; v.x = p->x; v.y = p->y; v.z = p->z;
    }
    v.text = goalToString(g);
    return v;
}

inline std::string goalToString(const Goal *g) {
    if (!g) return "null";
    auto num = [](int n) { return std::to_string(n); };
    if (auto *p = dynamic_cast<const GoalThreeBlocks *>(g))
        return "GoalThreeBlocks{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) + "}";
    if (auto *p = dynamic_cast<const GoalPlace *>(g))
        return "GoalPlace{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) +
               ",want=" + p->want + "}";
    if (auto *p = dynamic_cast<const GoalBreak *>(g))
        return "GoalBreak{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) + "}";
    if (auto *p = dynamic_cast<const ExploreProcess::GoalXZWithY *>(g))
        return "GoalXZWithY{x=" + num(p->x) + ",z=" + num(p->z) + ",y=" + num(p->y) + "}";
    if (auto *p = dynamic_cast<const GoalBlock *>(g))
        return "GoalBlock{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) + "}";
    if (auto *p = dynamic_cast<const GoalTwoBlocks *>(g))
        return "GoalTwoBlocks{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) + "}";
    if (auto *p = dynamic_cast<const GoalGetToBlock *>(g))
        return "GoalGetToBlock{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) + "}";
    if (auto *p = dynamic_cast<const GoalNear *>(g))
        return "GoalNear{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) +
               ",rangeSq=" + num(p->rangeSq) + "}";
    if (auto *p = dynamic_cast<const GoalAxis *>(g))
        return "GoalAxis{axisHeight=" + num(p->axisHeight) + "}";
    if (auto *p = dynamic_cast<const GoalYLevel *>(g))
        return "GoalYLevel{y=" + num(p->level) + "}";
    if (auto *p = dynamic_cast<const GoalXZ *>(g))
        return "GoalXZ{x=" + num(p->x) + ",z=" + num(p->z) + "}";
    if (auto *p = dynamic_cast<const GoalInverted *>(g))
        return "GoalInverted{" + goalToString(p->origin) + "}";
    if (auto *p = dynamic_cast<const GoalComposite *>(g)) {
        std::string s = "GoalComposite{";
        for (size_t i = 0; i < p->goals.size(); i++) {
            if (i) s += ", ";
            s += goalToString(p->goals[i]);
        }
        return s + "}";
    }
    if (auto *p = dynamic_cast<const GoalRunAway *>(g))
        return std::string("GoalRunAway{distanceSq=") + num(p->distanceSq) +
               (p->hasY ? ",maintainY=" + num(p->maintainY) : "") + "}";
    if (auto *p = dynamic_cast<const GoalStrictDirection *>(g))
        return "GoalStrictDirection{x=" + num(p->x) + ",y=" + num(p->y) + ",z=" + num(p->z) +
               ",dx=" + num(p->dx) + ",dz=" + num(p->dz) + "}";
    return "Goal{?}";
}

inline std::string commandToString(const PathingCommand &c) {
    return std::string(pcTypeName(c.type)) + " " + goalToString(c.goal);
}

} // namespace bt
} // namespace baritone
