#pragma once
// ---------------------------------------------------------------------------
// bt_baritone.hpp -- umbrella facade for the offline Baritone core.
//
// Owns the pieces the host (ForgeHost.cpp) needs:
//   * the 248-setting registry + the typed RuntimeSettings view,
//   * all processes and the PathingControlManager,
//   * the 38-command dispatcher (+4 execution-control commands, 4 aliases),
//   * the selection state and the waypoint store,
//   * the continuous PathExecutor.
//
// The host only has to:
//   1. fill baritone::bt::host::hooks() with ForgeHost primitives,
//   2. fill BaritoneHost::sink / requestPath / commandServices,
//   3. call tick() once per game tick and runCommand() for chat lines,
//   4. feed setPath() when the A* worker finishes (calculatePath).
//
// Java reference for the top-level wiring:
//   baritone/Baritone.java (behaviour construction)
//   baritone/behavior/PathingBehavior.java:288-315
//   baritone/utils/PathingControlManager.java:105-135
// ---------------------------------------------------------------------------
#include "bt_commands.hpp"
#include "bt_path_executor.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace baritone {
namespace bt {

// --- Host wiring ------------------------------------------------------------
struct BaritoneHost {
    // Pathing behavior sink (Java PathingBehavior.a(PathingCommand)).
    PathingSink sink;
    // Processes may request a path directly with a GoalRequest
    // (ProcessContext.requestPath; e.g. ElytraProcess.pathTo).
    std::function<void(const GoalRequest &)> requestPath;
    // Extra services used by host-only commands (saveall, repack, ...).
    CommandServices commandServices;
    // World snapshot shared with the processes (may be null).
    std::shared_ptr<Snapshot> snapshot;
};

// --- Facade -----------------------------------------------------------------
class BaritoneController {
public:
    // registry == nullptr -> the controller owns a fresh SettingsRegistry.
    // Pass ForgeHost's existing gSettings to keep a single settings store.
    explicit BaritoneController(SettingsRegistry *registry = nullptr)
        : ext_(registry),
          rt_(RuntimeSettings::fromRegistry(registry ? *registry : settings_)) {}

    SettingsRegistry &settings() { return ext_ ? *ext_ : settings_; }
    const RuntimeSettings &runtime() const { return rt_; }
    ProcessManager &processes() { return processes_; }
    CommandDispatcher &commandDispatcher() { return dispatcher_; }
    SelectionState &selection() { return selection_; }
    WaypointStore &waypoints() { return waypoints_; }
    PathExecutor &executor() { return executor_; }
    BaritoneHost &host() { return host_; }
    const PlayerState &player() const { return player_; }
    void setPlayer(const PlayerState &ps) { player_ = ps; }

    // -- command entry point (ForgeHost.cpp cmd_baritone) -------------------
    CommandResult runCommand(const std::string &line, uint64_t nowMs = 0) {
        if (nowMs) now_ = nowMs;
        ProcessContext pc = makeProcessContext(player_, now_, true, false);
        CommandContext cc;
        cc.settings = &settings();
        cc.processes = &processes_;
        cc.pc = &pc;
        cc.sel = &selection_;
        cc.waypoints = &waypoints_;
        cc.services = host_.commandServices;
        CommandResult r = dispatcher_.execute(line, cc);
        // `set` may change anything consumed by the processes: rebuild the
        // typed view immediately (SettingsUtil.save() semantics).
        rt_ = RuntimeSettings::fromRegistry(settings());
        return r;
    }

    // -- one game tick -------------------------------------------------------
    // Ticks the process manager, applies the winning PathingCommand to the
    // host sink, then ticks the executor if a path is being followed.
    PathingCommand tick(const PlayerState &ps, uint64_t nowMs, bool safeToInterrupt,
                        bool calcFailed) {
        player_ = ps;
        now_ = nowMs;
        ProcessContext pc = makeProcessContext(ps, nowMs, safeToInterrupt, calcFailed);
        PathingCommand cmd = processes_.tick(pc);
        if (cmd.type == PCType::DEFER) {
            // Java PathingControlManager.b(): f364a == null -> pathingBehavior.b().
            // Don't cancel a path the executor is still following.
            if (!execActive_ && host_.sink.cancel) host_.sink.cancel();
        } else {
            // FORCE_REVALIDATE: PathingControlManager.java:96-104 cancels the
            // in-progress path when the requested goal differs from the path's
            // goal. Goal.equals is unavailable in C++, so compare the stable
            // GoalView text instead.
            if (cmd.type == PCType::FORCE_REVALIDATE_GOAL_AND_PATH && cmd.goal) {
                std::string g = goalToString(cmd.goal);
                if (hasLastGoal_ && lastGoalText_ != g && host_.sink.cancel)
                    host_.sink.cancel();
                lastGoalText_ = g;
                hasLastGoal_ = true;
            } else if (cmd.goal && (cmd.type == PCType::SET_GOAL_AND_PATH ||
                                    cmd.type == PCType::REVALIDATE_GOAL_AND_PATH)) {
                lastGoalText_ = goalToString(cmd.goal);
                hasLastGoal_ = true;
            }
            ProcessManager::apply(cmd, host_.sink);
        }
        if (execActive_) {
            ExecutorContext ec;
            ec.settings = &rt_;
            ec.ps = ps;
            ec.nowMs = nowMs;
            ec.safeToInterrupt = safeToInterrupt;
            // REQUEST_PAUSE (direct-break mining): hold the executor
            // paused so its stall/failure timeouts do not fire while
            // the process is actively breaking blocks standing still.
            ec.paused = processes_.paused() || cmd.type == PCType::REQUEST_PAUSE;
            ExecStatus st = executor_.tick(ec);
            lastExecStatus_ = st;
            if (st != ExecStatus::RUNNING) execActive_ = false;
        }
        return cmd;
    }

    // -- path handoff (A* worker -> executor) --------------------------------
    void setPath(const PathResult &path) {
        executor_.setPath(path.steps, player_.feet());
        execActive_ = !path.steps.empty();
        lastExecStatus_ = ExecStatus::RUNNING;
    }
    void clearPath() { executor_.setPath({}, player_.feet()); execActive_ = false; }
    bool executing() const { return execActive_; }
    ExecStatus lastExecStatus() const { return lastExecStatus_; }

private:
    ProcessContext makeProcessContext(const PlayerState &ps, uint64_t now, bool safe,
                                      bool calcFailed) {
        ProcessContext pc;
        pc.settings = &rt_;
        pc.ps = ps;
        pc.nowMs = now;
        pc.calcFailed = calcFailed;
        pc.safeToInterrupt = safe;
        pc.snapshot = host_.snapshot;
        pc.requestPath = [this](const GoalRequest &g) {
            if (host_.requestPath) host_.requestPath(g);
        };
        pc.clearKeys = []() { host::stop_move(); };
        pc.isPathing = [this]() {
            return host_.sink.isPathing ? host_.sink.isPathing() : false;
        };
        pc.cancelPath = [this]() {
            if (host_.sink.cancel) host_.sink.cancel();
        };
        pc.notify = [](const std::string &m, bool e) { host::notify(m, e); };
        return pc;
    }

    SettingsRegistry settings_;
    SettingsRegistry *ext_ = nullptr;
    RuntimeSettings rt_;
    ProcessManager processes_;
    CommandDispatcher dispatcher_;
    SelectionState selection_;
    WaypointStore waypoints_;
    BaritoneHost host_;
    PlayerState player_;
    uint64_t now_ = 0;
    PathExecutor executor_;
    bool execActive_ = false;
    ExecStatus lastExecStatus_ = ExecStatus::RUNNING;
    std::string lastGoalText_;
    bool hasLastGoal_ = false;
};

} // namespace bt
} // namespace baritone
