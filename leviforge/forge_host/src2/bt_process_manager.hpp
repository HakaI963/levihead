#pragma once
// ---------------------------------------------------------------------------
// bt_process_manager.hpp -- IBaritoneProcess registry + PathingControlManager.
//
// Faithful port of:
//   baritone/utils/PathingControlManager.java  (process selection, b():57-120)
//   baritone/api/process/IBaritoneProcess.java (interface, DEFAULT_PRIORITY -1)
//   baritone/api/process/PathingCommand.java   (goal + command type)
//   baritone/behavior/PathingBehavior.java:288-315  (a(PathingCommand))
//   baritone/command/defaults/ExecutionControlCommands.java (pause process,
//       temporary, priority 0.0, clears all keys and returns REQUEST_PAUSE)
//
// The manager owns every process from the 10-process manifest and exposes
// them by concrete type so the command dispatcher can call their command()
// parsers (MineProcess::command, FarmProcess::command, ...).
// ---------------------------------------------------------------------------
#include "bt_builder.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace baritone {
namespace bt {

// --- PathingBehavior sink ----------------------------------------------------
// Java PathingBehavior.a(PathingCommand): sets f33a = goal, starts a path
// calculation when the goal is not already satisfied and no calc is running.
// The host implements these callbacks on top of ForgeHost's GoalSpec /
// start_pathfinding (:1766, :3100) and gExec state (:1587-2200).
struct PathingSink {
    std::function<void(const Goal *)> setGoal;   // remember goal without pathing
    std::function<void(const Goal *)> pathTo;    // set goal + start calculation
    std::function<void()> cancel;                // cancelEverything()
    std::function<void()> pause;                 // pause execution only
    std::function<bool()> isPathing;             // PathingBehavior.isPathing()
    std::function<bool()> hasPath;               // hasPath()
};

// --- Pause process (ExecutionControlCommands$1) -----------------------------
// Java: isActive() = paused[0]; onTick clears all keys, returns REQUEST_PAUSE;
// isTemporary() = true; priority() = 0.0. Keep it as a real process so the
// ordering against Backfill (5.0) and InventoryPauser (5.1) is identical.
class PauseProcess final : public IProcess {
    bool *paused_;
public:
    explicit PauseProcess(bool *paused) : paused_(paused) {}
    bool isActive(const ProcessContext &) override { return *paused_; }
    PathingCommand tick(ProcessContext &ctx) override {
        ctx.clear();
        return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
    }
    bool temporary() const override { return true; }
    double priority() const override { return 0.0; }  // ExecutionControlCommands$1.priority
    std::string displayName(const ProcessContext &) const override { return "Pause/Resume Commands"; }
    void onLostControl() override {}
};

// --- Process manager --------------------------------------------------------
class ProcessManager {
public:
    ProcessManager() { initDefaultProcesses(); }

    // -- registration (Java PathingControlManager.registerProcess) -----------
    void registerProcess(std::unique_ptr<IProcess> p) {
        p->onLostControl();
        registered_.push_back(p.get());
        owned_.push_back(std::move(p));
    }
    const std::vector<IProcess *> &registered() const { return registered_; }
    const std::vector<IProcess *> &activeProcesses() const { return active_; }

    // -- typed accessors used by the command dispatcher ----------------------
    MineProcess &mine() { return *mine_; }
    FarmProcess &farm() { return *farm_; }
    FollowProcess &follow() { return *follow_; }
    ExploreProcess &explore() { return *explore_; }
    GetToBlockProcess &getToBlock() { return *getToBlock_; }
    CustomGoalProcess &customGoal() { return *customGoal_; }
    BackfillProcess &backfill() { return *backfill_; }
    InventoryPauserProcess &inventoryPauser() { return *inventoryPauser_; }
    ElytraProcess &elytra() { return *elytra_; }
    BuilderProcess &builder() { return *builder_; }

    // -- pause / resume (ExecutionControlCommands) ---------------------------
    bool paused() const { return paused_; }
    void pause() { paused_ = true; }
    void resume() { paused_ = false; }

    // -- main tick (Java PathingControlManager.b()) --------------------------
    // Returns the winning PathingCommand, or {nullptr, DEFER} when no process
    // asked for control this tick.
    PathingCommand tick(ProcessContext &ctx) {
        const bool rawCalcFailed = ctx.calcFailed;
        IProcess *previous = inControl_;   // Java f363a = f362a's previous winner
        inControl_ = nullptr;

        // Maintain the active list exactly like Java: drop inactive, insert
        // newly-active processes at the FRONT, then stable-sort by priority
        // descending (Java sorts Comparator.reversed()).
        for (IProcess *p : registered_) {
            bool isActiveNow = p->isActive(ctx);
            auto it = std::find(active_.begin(), active_.end(), p);
            if (!isActiveNow) {
                if (it != active_.end()) active_.erase(it);
            } else if (it == active_.end()) {
                active_.insert(active_.begin(), p);
            }
        }
        std::stable_sort(active_.begin(), active_.end(),
                         [](IProcess *a, IProcess *b) { return a->priority() > b->priority(); });

        PathingCommand result;
        bool got = false;
        for (size_t i = 0; i < active_.size(); ++i) {
            IProcess *p = active_[i];
            ctx.calcFailed = rawCalcFailed && (p == previous);
            PathingCommand c = p->tick(ctx);
            ctx.calcFailed = rawCalcFailed;
            if (c.type == PCType::DEFER) continue;
            inControl_ = p;
            if (!p->temporary()) {
                // Java: it.forEachRemaining(IBaritoneProcess::onLostControl)
                for (size_t j = i + 1; j < active_.size(); ++j) active_[j]->onLostControl();
            }
            result = c;
            got = true;
            break;
        }
        lastCommand_ = result;
        hasCommand_ = got;
        return got ? result : PathingCommand(nullptr, PCType::DEFER);
    }

    // -- cancel everything (Java PathingControlManager.a()) ------------------
    void cancelAll() {
        paused_ = false;
        inControl_ = nullptr;
        active_.clear();
        hasCommand_ = false;
        lastCommand_ = PathingCommand();
        for (IProcess *p : registered_) p->onLostControl();
        // Java throws if a non-temporary process stayed active after this;
        // re-checking isActive() needs a live ProcessContext in this port, so
        // the host's next tick() observes and drops it from the active list.
    }

    // -- introspection (ProcCommand / ETACommand) ---------------------------
    IProcess *mostRecentInControl() const { return inControl_; }
    const PathingCommand *mostRecentCommand() const { return hasCommand_ ? &lastCommand_ : nullptr; }

    // -- PathingCommand application (Java PathingControlManager.b() switch) --
    // Mirrors the switch at PathingControlManager.java:105-135.
    static void apply(const PathingCommand &cmd, PathingSink &sink, bool cancelOnGoalInvalidation = true) {
        switch (cmd.type) {
            case PCType::SET_GOAL_AND_PAUSE:              // case 1
                if (sink.setGoal) sink.setGoal(cmd.goal);
                if (sink.pause) sink.pause();
                break;
            case PCType::REQUEST_PAUSE:                   // case 2
                break;
            case PCType::CANCEL_AND_SET_GOAL:             // case 3
                if (sink.cancel) sink.cancel();
                if (sink.setGoal) sink.setGoal(cmd.goal);
                break;
            case PCType::REVALIDATE_GOAL_AND_PATH:        // case 5
            case PCType::FORCE_REVALIDATE_GOAL_AND_PATH:  // case 4
                if (sink.isPathing && sink.isPathing()) break;
                if (cmd.goal && sink.pathTo) sink.pathTo(cmd.goal);
                break;
            case PCType::SET_GOAL_AND_PATH:               // case 6
                // PathingBehavior.a(PathingCommand): no restart while a path
                // is already being followed (:288-315).
                if (cmd.goal && sink.pathTo && (!sink.isPathing || !sink.isPathing()))
                    sink.pathTo(cmd.goal);
                break;
            case PCType::DEFER:
                break;
        }
        (void)cancelOnGoalInvalidation;
    }

private:
    std::vector<std::unique_ptr<IProcess>> owned_;
    std::vector<IProcess *> registered_;
    std::vector<IProcess *> active_;
    IProcess *inControl_ = nullptr;
    PathingCommand lastCommand_;
    bool hasCommand_ = false;
    bool paused_ = false;

    // typed, non-owning views (ownership stays in owned_)
    MineProcess *mine_ = nullptr;
    FarmProcess *farm_ = nullptr;
    FollowProcess *follow_ = nullptr;
    ExploreProcess *explore_ = nullptr;
    GetToBlockProcess *getToBlock_ = nullptr;
    CustomGoalProcess *customGoal_ = nullptr;
    BackfillProcess *backfill_ = nullptr;
    InventoryPauserProcess *inventoryPauser_ = nullptr;
    ElytraProcess *elytra_ = nullptr;
    BuilderProcess *builder_ = nullptr;

    template <class T>
    T *add(std::unique_ptr<T> p) {
        T *raw = p.get();
        registerProcess(std::move(p));
        return raw;
    }
    void initDefaultProcesses() {
        // Registration set from the 10-process manifest (PARITY_MANIFEST.md:325).
        builder_ = add(std::make_unique<BuilderProcess>());
        mine_ = add(std::make_unique<MineProcess>());
        farm_ = add(std::make_unique<FarmProcess>());
        follow_ = add(std::make_unique<FollowProcess>());
        explore_ = add(std::make_unique<ExploreProcess>());
        getToBlock_ = add(std::make_unique<GetToBlockProcess>());
        customGoal_ = add(std::make_unique<CustomGoalProcess>());
        backfill_ = add(std::make_unique<BackfillProcess>());
        inventoryPauser_ = add(std::make_unique<InventoryPauserProcess>());
        elytra_ = add(std::make_unique<ElytraProcess>());
        // pause process last: priority 0.0 puts it between elytra and default
        add(std::make_unique<PauseProcess>(&paused_));
    }
};

inline const char *pcTypeName(PCType t) {
    switch (t) {
        case PCType::SET_GOAL_AND_PATH: return "SET_GOAL_AND_PATH";
        case PCType::REQUEST_PAUSE: return "REQUEST_PAUSE";
        case PCType::CANCEL_AND_SET_GOAL: return "CANCEL_AND_SET_GOAL";
        case PCType::REVALIDATE_GOAL_AND_PATH: return "REVALIDATE_GOAL_AND_PATH";
        case PCType::FORCE_REVALIDATE_GOAL_AND_PATH: return "FORCE_REVALIDATE_GOAL_AND_PATH";
        case PCType::DEFER: return "DEFER";
        case PCType::SET_GOAL_AND_PAUSE: return "SET_GOAL_AND_PAUSE";
    }
    return "?";
}

} // namespace bt
} // namespace baritone
