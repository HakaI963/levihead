#pragma once
// ---------------------------------------------------------------------------
// bt_commands.hpp -- unified dispatcher for all 38 commands in
// PARITY_MANIFEST.md, plus the four execution-control commands and the four
// registered aliases, backed by the 248-setting SettingsRegistry.
//
// Java sources (one handler per command):
//   baritone/command/defaults/*.java          (38 command classes)
//   baritone/api/command/manager/CommandManager.java  (prefix + registry)
//   baritone/api/command/argument/ArgConsumer.java    (token consumption)
//   baritone/api/command/datatypes/RelativeCoordinate.java
//   baritone/api/command/datatypes/RelativeGoal.java
//   baritone/command/defaults/SetCommand.java:47-249
//   baritone/command/defaults/WaypointsCommand.java
//   baritone/command/defaults/SelCommand.java (delegated to SelController)
//
// The dispatcher never talks to the game directly: every actuation goes
// through host hooks (bt_host_interface.hpp) or through the processes
// (bt_processes.hpp / bt_builder.hpp). Host-only services (save/reload/repack
// /render/gc/click) are injected via CommandServices so this header stays
// offline-testable.
// ---------------------------------------------------------------------------
#include "bt_goal_view.hpp"
#include "bt_process_manager.hpp"
#include "bt_waypoints.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace baritone {
namespace bt {

// --- Result -----------------------------------------------------------------
struct CommandResult {
    bool ok = true;
    std::string output;
    static CommandResult good(std::string s) { return {true, std::move(s)}; }
    static CommandResult bad(std::string s) { return {false, std::move(s)}; }
};

// --- Host-only services ------------------------------------------------------
// Everything here has a direct Java counterpart but needs host state that the
// core does not own. Unset callbacks produce an explicit error instead of a
// silent fake success.
struct CommandServices {
    std::function<void()> saveAll;        // SaveAllCommand -> CachedWorld.save()
    std::function<void()> reloadAll;      // ReloadAllCommand -> reloadAllFromDisk()
    std::function<int()> repack;         // RepackCommand -> WorldScanner.repack()
    std::function<void()> render;        // RenderCommand -> setBlocksDirty
    std::function<void()> gc;            // GcCommand -> System.gc()
    std::function<void()> openClick;     // ClickCommand -> openClick()
    std::function<std::string()> eta;    // ETACommand -> PathingBehavior estimates
    std::function<BlockPos()> cameraPos; // ComeCommand -> viewerPos()
    std::function<void(const std::string &)> log;
};

// --- Per-command context -----------------------------------------------------
struct CommandContext {
    SettingsRegistry *settings = nullptr;
    ProcessManager *processes = nullptr;
    ProcessContext *pc = nullptr;
    SelectionState *sel = nullptr;
    WaypointStore *waypoints = nullptr;
    CommandServices services;

    const RuntimeSettings &s() const { return *pc->settings; }
    PlayerState &ps() const { return pc->ps; }
    BlockPos feet() const { return pc->ps.feet(); }
};

// ===========================================================================
// CommandDispatcher
// ===========================================================================
class CommandDispatcher {
public:
    struct Command {
        std::vector<std::string> names;
        std::string shortDesc;
        std::vector<std::string> longDesc;
        std::function<CommandResult(std::vector<std::string>, CommandContext &)> exec;
        bool alias = false;
        std::string aliasTarget;
        const std::string &primary() const { return names.front(); }
    };

    CommandDispatcher() { registerAll(); }

    const std::vector<Command> &commands() const { return cmds_; }

    const Command *find(const std::string &name) const {
        std::string l = lower(name);
        for (const auto &c : cmds_)
            for (const auto &n : c.names)
                if (lower(n) == l) return &c;
        return nullptr;
    }

    CommandResult execute(const std::string &line, CommandContext &ctx) {
        std::string s = line;
        // ForgeHost strips the leading '#' before calling the dispatcher
        // (ForgeHost.cpp:2938-2940); accept both forms.
        while (!s.empty() && (s.front() == '#' || s.front() == ' ')) s.erase(s.begin());
        return execute(splitWs(s), ctx);
    }

    CommandResult execute(std::vector<std::string> tokens, CommandContext &ctx) {
        if (ctx.settings) ctx.settings->ensureInit();
        if (tokens.empty()) return CommandResult::bad("empty command");
        // Resolve registered aliases first (DefaultCommands.java:14-38).
        for (int guard = 0; guard < 4; guard++) {
            const Command *c = find(tokens[0]);
            if (!c || !c->alias) break;
            std::vector<std::string> target = splitWs(c->aliasTarget);
            tokens.erase(tokens.begin());
            tokens.insert(tokens.begin(), target.begin(), target.end());
        }
        const Command *c = find(tokens[0]);
        if (!c) return CommandResult::bad("Unknown command '" + tokens[0] + "'. Type 'help' for a list.");
        return c->exec(tokens, ctx);
    }

    static std::vector<std::string> splitWs(const std::string &s) {
        std::vector<std::string> out;
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && std::isspace((unsigned char)s[i])) i++;
            size_t j = i;
            while (j < s.size() && !std::isspace((unsigned char)s[j])) j++;
            if (j > i) out.push_back(s.substr(i, j - i));
            i = j;
        }
        return out;
    }
    static std::string lower(std::string s) {
        for (char &c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }
    static std::string join(const std::vector<std::string> &v, size_t from, const char *sep = " ") {
        std::string s;
        for (size_t i = from; i < v.size(); i++) { if (i > from) s += sep; s += v[i]; }
        return s;
    }

private:
    std::vector<Command> cmds_;

    void add(std::vector<std::string> names, std::string shortDesc,
             std::vector<std::string> longDesc,
             std::function<CommandResult(std::vector<std::string>, CommandContext &)> exec) {
        Command c;
        c.names = std::move(names);
        c.shortDesc = std::move(shortDesc);
        c.longDesc = std::move(longDesc);
        c.exec = std::move(exec);
        cmds_.push_back(std::move(c));
    }
    void addAlias(std::vector<std::string> names, const std::string &target, const std::string &desc) {
        Command c;
        c.names = std::move(names);
        c.shortDesc = desc;
        c.alias = true;
        c.aliasTarget = target;
        c.exec = [](std::vector<std::string>, CommandContext &) {
            return CommandResult::bad("alias was not resolved");
        };
        cmds_.push_back(std::move(c));
    }

    // =====================================================================
    // Registration: exactly the 38 manifest rows + 4 aliases.
    // =====================================================================
    void registerAll() {
        add({"help", "?"}, "View all commands or help on specific ones", helpLong(),
            [this](auto a, auto &c) { return cmdHelp(a, c); });
        add({"set", "setting", "settings"}, "View or change settings", setLong(),
            [this](auto a, auto &c) { return cmdSet(a, c); });
        addAlias({"modified", "mod", "baritone", "modifiedsettings"}, "set modified",
                 "List modified settings");
        addAlias({"reset"}, "set reset", "Reset all settings or just one");
        add({"goal"}, "Set or clear the goal", goalLong(),
            [this](auto a, auto &c) { return cmdGoal(a, c); });
        add({"goto"}, "Go to a coordinate or block", gotoLong(),
            [this](auto a, auto &c) { return cmdGoto(a, c); });
        add({"path"}, "Start heading towards the goal", pathLong(),
            [this](auto a, auto &c) { return cmdPath(a, c); });
        add({"proc"}, "View process state information", procLong(),
            [this](auto a, auto &c) { return cmdProc(a, c); });
        add({"eta"}, "View the current ETA", etaLong(),
            [this](auto a, auto &c) { return cmdEta(a, c); });
        add({"version"}, "View the Baritone version", versionLong(),
            [this](auto a, auto &c) { return cmdVersion(a, c); });
        add({"repack", "rescan"}, "Re-cache chunks", repackLong(),
            [this](auto a, auto &c) { return cmdRepack(a, c); });
        add({"build"}, "Build a schematic", buildLong(),
            [this](auto a, auto &c) { return cmdBuild(a, c); });
        add({"litematica"}, "Builds the loaded schematic", litematicaLong(),
            [this](auto a, auto &c) { return cmdLitematica(a, c); });
        add({"come"}, "Start heading towards your camera", comeLong(),
            [this](auto a, auto &c) { return cmdCome(a, c); });
        add({"axis", "highway"}, "Set a goal to the axes", axisLong(),
            [this](auto a, auto &c) { return cmdAxis(a, c); });
        add({"forcecancel"}, "Force cancel", forceCancelLong(),
            [this](auto a, auto &c) { return cmdForceCancel(a, c); });
        add({"gc"}, "Call System.gc()", gcLong(),
            [this](auto a, auto &c) { return cmdGc(a, c); });
        add({"invert"}, "Run away from the current goal", invertLong(),
            [this](auto a, auto &c) { return cmdInvert(a, c); });
        add({"tunnel"}, "Set a goal to tunnel in your current direction", tunnelLong(),
            [this](auto a, auto &c) { return cmdTunnel(a, c); });
        add({"render"}, "Fix glitched chunks", renderLong(),
            [this](auto a, auto &c) { return cmdRender(a, c); });
        add({"farm"}, "Farm nearby crops", farmLong(),
            [this](auto a, auto &c) { return cmdFarm(a, c); });
        add({"follow"}, "Follow entity things", followLong(),
            [this](auto a, auto &c) { return cmdFollow(a, c); });
        add({"pickup"}, "Pickup items", pickupLong(),
            [this](auto a, auto &c) { return cmdPickup(a, c); });
        add({"explorefilter"}, "Explore chunks from a json", exploreFilterLong(),
            [this](auto a, auto &c) { return cmdExploreFilter(a, c); });
        add({"reloadall"}, "Reloads Baritone's cache for this world", reloadAllLong(),
            [this](auto a, auto &c) { return cmdReloadAll(a, c); });
        add({"saveall"}, "Saves Baritone's cache for this world", saveAllLong(),
            [this](auto a, auto &c) { return cmdSaveAll(a, c); });
        add({"explore"}, "Explore things", exploreLong(),
            [this](auto a, auto &c) { return cmdExplore(a, c); });
        add({"blacklist"}, "Blacklist closest block", blacklistLong(),
            [this](auto a, auto &c) { return cmdBlacklist(a, c); });
        add({"find"}, "Find positions of a certain block", findLong(),
            [this](auto a, auto &c) { return cmdFind(a, c); });
        add({"mine"}, "Mine some blocks", mineLong(),
            [this](auto a, auto &c) { return cmdMine(a, c); });
        add({"click"}, "Open click", clickLong(),
            [this](auto a, auto &c) { return cmdClick(a, c); });
        add({"surface", "top"}, "Used to get out of caves, mines, ...", surfaceLong(),
            [this](auto a, auto &c) { return cmdSurface(a, c); });
        add({"thisway", "forward"}, "Travel in your current direction", thiswayLong(),
            [this](auto a, auto &c) { return cmdThisWay(a, c); });
        add({"waypoints", "waypoint", "wp"}, "Manage waypoints", waypointsLong(),
            [this](auto a, auto &c) { return cmdWaypoints(a, c); });
        addAlias({"sethome"}, "waypoints save home", "Sets your home waypoint");
        addAlias({"home"}, "waypoints goto home", "Path to your home waypoint");
        add({"sel", "selection", "s"}, "WorldEdit-like commands", selLong(),
            [this](auto a, auto &c) { return cmdSel(a, c); });
        add({"elytra"}, "elytra time", elytraLong(),
            [this](auto a, auto &c) { return cmdElytra(a, c); });
        // --- ExecutionControlCommands (extra 4) ---------------------------
        add({"pause", "p", "paws"}, "Pauses Baritone until you use resume", execLong("pause"),
            [this](auto a, auto &c) { return cmdPause(a, c); });
        add({"resume", "r", "unpause", "unpaws"}, "Resumes Baritone after a pause", execLong("resume"),
            [this](auto a, auto &c) { return cmdResume(a, c); });
        add({"paused"}, "Tells you if Baritone is paused", execLong("paused"),
            [this](auto a, auto &c) { return cmdPaused(a, c); });
        add({"cancel", "c", "stop"}, "Cancel what Baritone is currently doing", execLong("cancel"),
            [this](auto a, auto &c) { return cmdCancel(a, c); });
    }

    // =====================================================================
    // Argument helpers (RelativeCoordinate.java:15-35, RelativeGoal.java:18-36)
    // =====================================================================
    static bool parseRelative(const std::string &tok, double base, double &out) {
        size_t i = 0;
        bool rel = false;
        if (i < tok.size() && tok[i] == '~') { rel = true; i++; }
        std::string rest = tok.substr(i);
        if (rest.empty()) { out = rel ? base : 0.0; return true; }
        size_t j = 0;
        if (rest[j] == '+' || rest[j] == '-') j++;
        bool digits = false, dot = false;
        while (j < rest.size() && std::isdigit((unsigned char)rest[j])) { j++; digits = true; }
        if (j < rest.size() && rest[j] == '.') {
            dot = true; j++;
            while (j < rest.size() && std::isdigit((unsigned char)rest[j])) { j++; digits = true; }
        }
        if (!digits && !dot) return false;
        if (j < rest.size() && (rest[j] == 'k' || rest[j] == 'K' || rest[j] == 'm' || rest[j] == 'M')) j++;
        if (j != rest.size()) return false;
        std::string num = rest;
        double scale = 1.0;
        if (!num.empty() && (num.back() == 'k' || num.back() == 'K')) { scale = 1000.0; num.pop_back(); }
        else if (!num.empty() && (num.back() == 'm' || num.back() == 'M')) { scale = 1e6; num.pop_back(); }
        double v = 0;
        {
            char *e5 = nullptr;
            v = std::strtod(num.c_str(), &e5);
            if (e5 == num.c_str()) return false;
        }
        out = (rel ? base : 0.0) + v * scale;
        return true;
    }
    static bool coordInt(const std::string &tok, int base, int &out) {
        double d = 0;
        if (!parseRelative(tok, (double)base, d)) return false;
        out = (int)std::floor(d);
        return true;
    }
    static bool isIntToken(const std::string &t) {
        if (t.empty()) return false;
        size_t i = (t[0] == '-' || t[0] == '+') ? 1 : 0;
        if (i >= t.size()) return false;
        for (; i < t.size(); i++) if (!std::isdigit((unsigned char)t[i])) return false;
        return true;
    }
    // RelativeGoal: 3 args -> GoalBlock, 2 -> GoalXZ, 1 -> GoalYLevel,
    // 0 -> GoalBlock(player feet).
    static std::unique_ptr<Goal> goalFromArgs(const std::vector<std::string> &t,
                                             size_t from, BlockPos base) {
        if (t.size() - from >= 3) {
            int x, y, z;
            if (coordInt(t[from], base.x, x) && coordInt(t[from + 1], base.y, y) &&
                coordInt(t[from + 2], base.z, z))
                return std::unique_ptr<Goal>(new GoalBlock(x, y, z));
            return nullptr;
        }
        if (t.size() - from == 2) {
            int x, z;
            if (coordInt(t[from], base.x, x) && coordInt(t[from + 1], base.z, z))
                return std::unique_ptr<Goal>(new GoalXZ(x, z));
            return nullptr;
        }
        if (t.size() - from == 1) {
            int y;
            if (coordInt(t[from], base.y, y))
                return std::unique_ptr<Goal>(new GoalYLevel(y));
            return nullptr;
        }
        return std::unique_ptr<Goal>(new GoalBlock(base.x, base.y, base.z));
    }
    static std::string normalizeBlock(const std::string &b) {
        std::string s = b.find(':') == std::string::npos ? "minecraft:" + b : b;
        std::string bare = s.substr(10);
        static const char *kNoStrip[] = {"glass", "grass", "leaves", "snow", "moss", "cactus"};
        bool exempt = false;
        for (auto *e : kNoStrip) if (bare == e) exempt = true;
        if (!exempt && bare.size() > 3 && bare.back() == 's')
            s = "minecraft:" + bare.substr(0, bare.size() - 1);
        return s;
    }
    static bool processCommand(ProcessManager &pm, const std::vector<std::string> &args,
                               ProcessContext &pc, std::string &reply) {
        for (IProcess *p : pm.registered()) {
            host::log("[pc] try " + p->displayName(pc) + " args0=" + (args.empty() ? std::string("<empty>") : args[0]));
            if (p->command(args, reply, pc)) {
                host::log("[pc] matched");
                return true;
            }
        }
        return false;
    }
    // Host direction from applied yaw (matches ForgeHost.cpp:3370-3375 and
    // Minecraft's Direction.fromYRot).
    static void dirFromYaw(float yaw, int &dx, int &dz) {
        double rad = yaw * 3.141592653589793 / 180.0;
        dx = (int)std::round(-std::sin(rad));
        dz = (int)std::round(std::cos(rad));
        if (dx == 0 && dz == 0) dz = 1;
    }

    // =====================================================================
    // Handlers
    // =====================================================================
    CommandResult cmdHelp(std::vector<std::string> args, CommandContext &) {
        if (args.size() == 1) {
            std::string out = "All Baritone commands:\n";
            for (const auto &c : cmds_) {
                std::string names;
                for (size_t i = 0; i < c.names.size(); i++) { if (i) names += "/"; names += c.names[i]; }
                out += names + " - " + c.shortDesc + "\n";
            }
            return CommandResult::good(out);
        }
        const Command *c = find(args[1]);
        if (!c) return CommandResult::bad("Command not found: " + args[1]);
        std::string names;
        for (size_t i = 0; i < c->names.size(); i++) { if (i) names += " / "; names += c->names[i]; }
        std::string out = names + " - " + c->shortDesc + "\n\n";
        for (const auto &l : c->longDesc) out += l + "\n";
        return CommandResult::good(out);
    }

    // --- set (SetCommand.java:47-249) -----------------------------------
    CommandResult cmdSet(std::vector<std::string> args, CommandContext &ctx) {
        SettingsRegistry &r = *ctx.settings;
        std::string sub = args.size() > 1 ? lower(args[1]) : "list";
        if (sub == "s" || sub == "save") {
            r.saveFile();
            return CommandResult::good("Settings saved");
        }
        if (sub == "load" || sub == "ld") {
            std::string filename = args.size() > 2 ? args[2] : std::string();
            for (auto &e : r.entries) if (r.isModified(e)) r.resetOne(e.name);
            if (filename.empty()) {
                r.loadFile();
            } else {
                FILE *f = std::fopen(filename.c_str(), "r");
                if (!f) return CommandResult::bad("Cannot open " + filename);
                char line[1024];
                while (std::fgets(line, sizeof(line), f)) {
                    std::string ls(line);
                    while (!ls.empty() && (ls.back() == '\n' || ls.back() == '\r')) ls.pop_back();
                    size_t eq = ls.find('=');
                    if (eq != std::string::npos) r.set(ls.substr(0, eq), ls.substr(eq + 1));
                }
                std::fclose(f);
            }
            return CommandResult::good("Settings reloaded from " +
                                       (filename.empty() ? std::string("settings.txt") : filename));
        }
        bool modified = (sub == "m" || sub == "mod" || sub == "modified");
        if (modified || sub == "all" || sub == "l" || sub == "list") {
            std::string filter;
            if (args.size() > 2 && !isIntToken(args[2])) filter = lower(args[2]);
            std::string out;
            int n = 0;
            for (auto &e : r.entries) {
                if (isJavaOnlyName(e.name)) continue;
                if (modified && !r.isModified(e)) continue;
                if (!filter.empty() && lower(e.name).find(filter) == std::string::npos) continue;
                out += e.name + " = " + SettingsRegistry::valStr(e) + "\n";
                n++;
            }
            std::string head = modified ? "Modified settings" : "All settings";
            if (!filter.empty()) head += " containing '" + filter + "'";
            return CommandResult::good(head + " (" + std::to_string(n) + "):\n" + out);
        }
        if (sub == "reset" || sub == "toggle") {
            if (args.size() < 3) {
                if (sub == "reset")
                    return CommandResult::good(
                        "Please specify 'all' as an argument to reset to confirm you'd really like to do this\n"
                        "ALL settings will be reset. Use the 'set modified' or 'modified' commands to see what will be reset.\n"
                        "Specify a setting name instead of 'all' to only reset one setting");
                return CommandResult::bad("Please specify a setting name");
            }
            std::string name = args[2];
            if (sub == "reset") {
                if (lower(name) == "all") {
                    for (auto &e : r.entries) r.resetOne(e.name);
                    r.saveFile();
                    return CommandResult::good("All settings have been reset to their default values");
                }
                if (!r.find(name)) return CommandResult::bad("Unknown setting " + name);
                r.resetOne(name);
                r.saveFile();
                return CommandResult::good("Successfully reset " + name + " to " +
                                           SettingsRegistry::valStr(*r.find(name)));
            }
            if (!r.toggle(name)) return CommandResult::bad("Cannot toggle " + name);
            return CommandResult::good("Toggled setting " + r.find(name)->name + " to " +
                                       SettingsRegistry::valStr(*r.find(name)));
        }
        // set <setting> [value]
        SettingsRegistry::Entry *e = r.find(args[1]);
        if (!e) return CommandResult::bad("Unknown setting " + args[1]);
        if (isJavaOnlyName(e->name))
            return CommandResult::bad("Setting " + e->name + " can only be used via the api.");
        if (args.size() >= 3) {
            std::string value = join(args, 2, " ");
            std::string old = SettingsRegistry::valStr(*e);
            if (!r.set(e->name, value))
                return CommandResult::bad("Invalid value for " + e->name + ": " + value);
            r.saveFile();
            return CommandResult::good("Successfully set " + e->name + " to " +
                                       SettingsRegistry::valStr(*e) + " (old value: " + old + ")");
        }
        return CommandResult::good("Value of setting " + e->name + ":\n" + SettingsRegistry::valStr(*e));
    }
    static bool isJavaOnlyName(const std::string &n) {
        return n == "logger" || n == "notifier" || n == "toaster";
    }

    // --- goal / goto / path / invert / come / axis / thisway / surface ----
    CommandResult cmdGoal(std::vector<std::string> args, CommandContext &ctx) {
        CustomGoalProcess &cgp = ctx.processes->customGoal();
        if (args.size() >= 2 &&
            (lower(args[1]) == "reset" || lower(args[1]) == "clear" || lower(args[1]) == "none")) {
            if (!cgp.goal()) return CommandResult::good("There was no goal to clear");
            cgp.setGoal(nullptr);
            return CommandResult::good("Cleared goal");
        }
        auto g = goalFromArgs(args, 1, ctx.feet());
        if (!g) return CommandResult::bad("Invalid goal arguments");
        std::string text = goalToString(g.get());
        cgp.setGoal(std::move(g));
        return CommandResult::good("Goal: " + text);
    }

    CommandResult cmdGoto(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() < 2) return CommandResult::bad("Usage: goto <x y z | x z | y | block>");
        // GotoCommand.java:21-38: a non-coordinate first argument is a block.
        double d = 0;
        bool coordinate = parseRelative(args[1], 0.0, d);
        if (!coordinate) {
            if (args.size() > 2) return CommandResult::bad("Usage: goto <block>");
            BlockPos origin = ctx.feet();
            ctx.processes->getToBlock().getToBlock(normalizeBlock(args[1]), *ctx.pc);
            return CommandResult::good("Go to " + args[1] + " from " +
                                       std::to_string(origin.x) + "," + std::to_string(origin.z));
        }
        auto g = goalFromArgs(args, 1, ctx.feet());
        if (!g) return CommandResult::bad("Invalid coordinates");
        std::string text = goalToString(g.get());
        CustomGoalProcess &cgp = ctx.processes->customGoal();
        cgp.setGoal(std::move(g));
        cgp.requestPath();
        return CommandResult::good("Going to: " + text);
    }

    CommandResult cmdPath(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: path");
        CustomGoalProcess &cgp = ctx.processes->customGoal();
        if (!cgp.goal()) return CommandResult::good("No goal set");
        cgp.requestPath();
        return CommandResult::good("Now pathing");
    }

    CommandResult cmdInvert(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: invert");
        CustomGoalProcess &cgp = ctx.processes->customGoal();
        const Goal *g = cgp.goal();
        if (!g) return CommandResult::bad("No goal");
        // Rebuild the origin through GoalView so ownership stays in the
        // dispatcher (Java GoalInverted keeps a reference; C++ unique_ptr
        // ownership makes the reference unsafe across setGoal()).
        GoalView v = goalView(g);
        std::unique_ptr<Goal> origin;
        if (auto *sd = dynamic_cast<const GoalStrictDirection *>(g))
            origin.reset(new GoalStrictDirection(sd->x, sd->y, sd->z, sd->dx, sd->dz));
        else if (auto *t3 = dynamic_cast<const GoalThreeBlocks *>(g))
            origin.reset(new GoalThreeBlocks(t3->x, t3->y, t3->z));
        else switch (v.kind) {
            case GoalKind::BLOCK: origin.reset(new GoalBlock(v.x, v.y, v.z)); break;
            case GoalKind::XZ: origin.reset(new GoalXZ(v.x, v.z)); break;
            case GoalKind::YLEVEL: origin.reset(new GoalYLevel(v.y)); break;
            case GoalKind::NEAR: origin.reset(new GoalNear(v.x, v.y, v.z, (int)std::lround(std::sqrt((double)v.range)))); break;
            case GoalKind::TWO_BLOCKS: origin.reset(new GoalTwoBlocks(v.x, v.y, v.z)); break;
            case GoalKind::GET_TO_BLOCK: origin.reset(new GoalGetToBlock(v.x, v.y, v.z)); break;
            case GoalKind::AXIS: origin.reset(new GoalAxis()); break;
            default: return CommandResult::bad("Cannot invert goal: " + v.text);
        }
        if (v.kind == GoalKind::AXIS) static_cast<GoalAxis *>(origin.get())->axisHeight = v.y;
        const Goal *rawOrigin = origin.get();
        keepAlive_.push_back(std::move(origin));
        while (keepAlive_.size() > 8) keepAlive_.erase(keepAlive_.begin());
        std::unique_ptr<Goal> inv(new GoalInverted(rawOrigin));
        std::string text = goalToString(inv.get());
        cgp.setGoal(std::move(inv));
        cgp.requestPath();
        return CommandResult::good("Goal: " + text);
    }

    CommandResult cmdCome(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: come");
        BlockPos p = ctx.services.cameraPos ? ctx.services.cameraPos() : ctx.feet();
        auto g = std::unique_ptr<Goal>(new GoalBlock(p.x, p.y, p.z));
        std::string text = goalToString(g.get());
        CustomGoalProcess &cgp = ctx.processes->customGoal();
        cgp.setGoal(std::move(g));
        cgp.requestPath();
        return CommandResult::good("Coming: " + text);
    }

    CommandResult cmdAxis(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: axis");
        auto g = std::unique_ptr<Goal>(new GoalAxis());
        static_cast<GoalAxis *>(g.get())->axisHeight = (int)ctx.s().axisHeight;
        std::string text = goalToString(g.get());
        ctx.processes->customGoal().setGoal(std::move(g));   // AxisCommand: setGoal only
        return CommandResult::good("Goal: " + text);
    }

    CommandResult cmdThisWay(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() != 2) return CommandResult::bad("Usage: thisway <distance>");
        double dist = 0;
        {
            char *e6 = nullptr;
            dist = std::strtod(args[1].c_str(), &e6);
            if (e6 == args[1].c_str()) return CommandResult::bad("Invalid distance");
        }
        double rad = ctx.ps().yaw * 3.141592653589793 / 180.0;
        int tx = (int)std::floor(ctx.ps().x - std::sin(rad) * dist);
        int tz = (int)std::floor(ctx.ps().z + std::cos(rad) * dist);
        auto g = std::unique_ptr<Goal>(new GoalXZ(tx, tz));
        std::string text = goalToString(g.get());
        ctx.processes->customGoal().setGoal(std::move(g));   // ThisWayCommand: setGoal
        return CommandResult::good("Goal: " + text);
    }

    CommandResult cmdSurface(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: surface");
        BlockPos f = ctx.feet();
        if (f.y > 63 && is_air_name(host::block_name(f.x, f.y + 1, f.z)))
            return CommandResult::good("Already at surface");
        for (int y = std::max(f.y, 63); y < 320; y++) {
            std::string n = host::block_name(f.x, y, f.z);
            if (!is_air_name(n) && y > f.y) {
                auto g = std::unique_ptr<Goal>(new GoalBlock(f.x, y + 1, f.z));
                std::string text = goalToString(g.get());
                CustomGoalProcess &cgp = ctx.processes->customGoal();
                cgp.setGoal(std::move(g));
                cgp.requestPath();
                return CommandResult::good("Going to: " + text);
            }
        }
        return CommandResult::good("No higher location found");
    }

    CommandResult cmdTunnel(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() == 1) {
            int dx, dz;
            dirFromYaw(ctx.ps().yaw, dx, dz);
            BlockPos f = ctx.feet();
            auto g = std::unique_ptr<Goal>(new GoalStrictDirection(f.x, f.y, f.z, dx, dz));
            std::string text = goalToString(g.get());
            CustomGoalProcess &cgp = ctx.processes->customGoal();
            cgp.setGoal(std::move(g));
            cgp.requestPath();
            return CommandResult::good("Goal: " + text);
        }
        if (args.size() != 4) return CommandResult::bad("Usage: tunnel [<height> <width> <depth>]");
        int h = std::atoi(args[1].c_str()), w = std::atoi(args[2].c_str()), d = std::atoi(args[3].c_str());
        if (w <= 0 || h < 2 || d <= 0 || h > 320)
            return CommandResult::bad("Width and depth must at least be 1 block; Height must at least be 2 blocks, and cannot be greater than the build limit.");
        int dx, dz;
        dirFromYaw(ctx.ps().yaw, dx, dz);
        BlockPos f = ctx.feet();
        int hh = h - 1, ww = w - 1, parity = (ww % 2 == 0) ? 0 : 1;
        BlockPos lo, hi;
        if (dx > 0) { lo = {f.x, f.y, f.z - ww / 2}; hi = {f.x + d, f.y + hh, f.z + ww / 2 + parity}; }
        else if (dx < 0) { lo = {f.x, f.y, f.z + ww / 2 + parity}; hi = {f.x - d, f.y + hh, f.z - ww / 2}; }
        else if (dz < 0) { lo = {f.x - ww / 2, f.y, f.z}; hi = {f.x + ww / 2 + parity, f.y + hh, f.z - d}; }
        else { lo = {f.x + ww / 2 + parity, f.y, f.z}; hi = {f.x - ww / 2, f.y + hh, f.z + d}; }
        Schematic s = fillSchem(lo, hi, "minecraft:air");
        ctx.processes->builder().build("tunnel", std::move(s), lo);
        return CommandResult::good("Creating a tunnel " + std::to_string(h) + " block(s) high, " +
                                   std::to_string(w) + " block(s) wide, and " +
                                   std::to_string(d) + " block(s) deep");
    }

    // --- proc / eta -------------------------------------------------------
    CommandResult cmdProc(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: proc");
        IProcess *p = ctx.processes->mostRecentInControl();
        if (!p) return CommandResult::bad("No process in control");
        std::string out = "Class: " + p->displayName(*ctx.pc) + "\n";
        out += "Priority: " + std::to_string(p->priority()) + "\n";
        out += std::string("Temporary: ") + (p->temporary() ? "true" : "false") + "\n";
        out += "Display name: " + p->displayName(*ctx.pc) + "\n";
        const PathingCommand *c = ctx.processes->mostRecentCommand();
        out += "Last command: " + (c ? commandToString(*c) : std::string("None"));
        return CommandResult::good(out);
    }

    CommandResult cmdEta(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: eta");
        if (!ctx.processes->mostRecentInControl()) return CommandResult::bad("No process in control");
        if (ctx.services.eta) return CommandResult::good(ctx.services.eta());
        // Offline estimate: straight-line distance to the last goal at sprint
        // speed (5.612 b/s = SPRINT_ONE_BLOCK_COST-derived travel speed).
        const PathingCommand *c = ctx.processes->mostRecentCommand();
        GoalView v = goalView(c ? c->goal : nullptr);
        if (v.kind == GoalKind::UNKNOWN)
            return CommandResult::good("Next segment: NaN (NaN ticks)\nGoal: NaN (NaN ticks)");
        double dx = (v.x + 0.5) - ctx.ps().x, dz = (v.z + 0.5) - ctx.ps().z;
        double dist = std::sqrt(dx * dx + dz * dz);
        double ticks = dist / (5.612 / 20.0);
        char buf[160];
        std::snprintf(buf, sizeof(buf), "Next segment: %.1fs (%.0f ticks)\nGoal: %.1fs (%.0f ticks)",
                      ticks / 20.0, ticks, ticks / 20.0, ticks);
        return CommandResult::good(buf);
    }

    // --- misc host commands ----------------------------------------------
    CommandResult cmdVersion(std::vector<std::string> args, CommandContext &) {
        if (args.size() > 1) return CommandResult::bad("Usage: version");
#ifdef BT_BUILD_TAG
        return CommandResult::good("You are running Baritone v26.3-SNAPSHOT (Bedrock C++ core) - Baritone Bedrock build #80 (" BT_BUILD_TAG ")");
#else
        return CommandResult::good("You are running Baritone v26.3-SNAPSHOT (Bedrock C++ core) - Baritone Bedrock build #80");
#endif
    }
    CommandResult cmdRepack(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: repack");
        if (!ctx.services.repack) return CommandResult::bad("repack: host callback not wired");
        return CommandResult::good("Queued " + std::to_string(ctx.services.repack()) + " chunks for repacking");
    }
    CommandResult cmdRender(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: render");
        if (!ctx.services.render) return CommandResult::bad("render: host callback not wired");
        ctx.services.render();
        return CommandResult::good("Done");
    }
    CommandResult cmdReloadAll(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: reloadall");
        if (!ctx.services.reloadAll) return CommandResult::bad("reloadall: host callback not wired");
        ctx.services.reloadAll();
        return CommandResult::good("Reloaded");
    }
    CommandResult cmdSaveAll(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: saveall");
        if (!ctx.services.saveAll) return CommandResult::bad("saveall: host callback not wired");
        ctx.services.saveAll();
        return CommandResult::good("Saved");
    }
    CommandResult cmdGc(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: gc");
        if (ctx.services.gc) { ctx.services.gc(); return CommandResult::good("ok called System.gc()"); }
        return CommandResult::good("No garbage collector in the C++ host; nothing to do");
    }
    CommandResult cmdClick(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: click");
        if (!ctx.services.openClick) return CommandResult::bad("click: host callback not wired");
        ctx.services.openClick();
        return CommandResult::good("aight dude");
    }

    // --- schematic commands ----------------------------------------------
    CommandResult cmdBuild(std::vector<std::string> args, CommandContext &ctx) {
        std::string reply;
        if (ctx.processes->builder().command(args, reply, *ctx.pc))
            return CommandResult::good(reply);
        return CommandResult::bad("Couldn't load the schematic. Either your schematic is corrupt or this is a bug.");
    }
    CommandResult cmdLitematica(std::vector<std::string> args, CommandContext &ctx) {
        std::vector<std::string> a = args;
        a[0] = "litematica";
        std::string reply;
        if (ctx.processes->builder().command(a, reply, *ctx.pc)) return CommandResult::good(reply);
        return CommandResult::bad("No litematica schematic is open");
    }
    CommandResult cmdSchematica(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: schematica");
        // SchematicaCommand exists in the jar but DefaultCommands.java does
        // not register it; kept for parity with the class inventory only.
        (void)ctx;
        return CommandResult::bad("Schematica is not available on Bedrock; use 'build <file>'");
    }

    // --- process-backed commands -----------------------------------------
    CommandResult runProcess(std::vector<std::string> args, CommandContext &ctx) {
        std::string reply;
        if (processCommand(*ctx.processes, args, *ctx.pc, reply))
            return CommandResult::good(reply);
        return CommandResult::bad("Process command failed: " + args[0]);
    }
    CommandResult cmdFarm(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 3) return CommandResult::bad("Usage: farm [range] [waypoint]");
        return runProcess(args, ctx);
    }
    CommandResult cmdFollow(std::vector<std::string> args, CommandContext &ctx) {
        return runProcess(args, ctx);
    }
    CommandResult cmdPickup(std::vector<std::string> args, CommandContext &ctx) {
        return runProcess(args, ctx);
    }
    CommandResult cmdExplore(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() != 1 && args.size() != 3) return CommandResult::bad("Usage: explore [x z]");
        return runProcess(args, ctx);
    }
    CommandResult cmdExploreFilter(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() < 2 || args.size() > 3) return CommandResult::bad("Usage: explorefilter <path> [invert]");
        return runProcess(args, ctx);
    }
    CommandResult cmdMine(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() < 2) return CommandResult::bad("Usage: mine <block> [quantity]");
        // MineCommand.java:21-30 consumes the quantity FIRST. MineProcess
        // accepts it last, so normalise the argument order.
        std::vector<std::string> a = args;
        if (a.size() >= 3 && isIntToken(a[1])) {
            std::string q = a[1];
            a.erase(a.begin() + 1);
            a.push_back(q);
        }
        bool hasBlock = false;
        for (size_t i = 1; i < a.size(); i++) if (!isIntToken(a[i])) hasBlock = true;
        if (!hasBlock) return CommandResult::bad("Usage: mine <block> [quantity]");
        return runProcess(a, ctx);
    }
    CommandResult cmdElytra(std::vector<std::string> args, CommandContext &ctx) {
        return runProcess(args, ctx);
    }

    // --- world commands ---------------------------------------------------
    CommandResult cmdBlacklist(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: blacklist");
        GetToBlockProcess &g = ctx.processes->getToBlock();
        if (!g.isActive(*ctx.pc)) return CommandResult::bad("GetToBlockProcess is not currently active");
        g.blacklistClosest(*ctx.pc);
        return CommandResult::good("Blacklisted closest instances");
    }
    CommandResult cmdFind(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() < 2) return CommandResult::bad("Usage: find <block> [...]");
        std::vector<std::string> names;
        for (size_t i = 1; i < args.size(); i++) names.push_back(normalizeBlock(args[i]));
        BlockPos f = ctx.feet();
        auto rows = parseScan(host::scan_blocks(names, f.x, f.y, f.z, 64));
        std::string out;
        int n = 0;
        for (const auto &sc : rows) {
            if (n >= 20) break;
            out += std::to_string(sc.pos.x) + " " + std::to_string(sc.pos.y) + " " +
                   std::to_string(sc.pos.z) + "\n";
            n++;
        }
        if (out.empty()) out = "No positions known, are you sure the blocks are cached?";
        return CommandResult::good(out);
    }

    // --- selection ---------------------------------------------------------
    CommandResult cmdSel(std::vector<std::string> args, CommandContext &ctx) {
        if (!ctx.sel) return CommandResult::bad("sel: no selection state");
        SelController ctl(*ctx.sel, ctx.processes->builder());
        std::string reply;
        if (!ctl.command(args, reply, *ctx.pc)) return CommandResult::bad("sel: invalid arguments");
        return CommandResult::good(reply);
    }

    // --- waypoints (WaypointsCommand.java) --------------------------------
    CommandResult cmdWaypoints(std::vector<std::string> args, CommandContext &ctx) {
        if (!ctx.waypoints) return CommandResult::bad("wp: no waypoint store");
        WaypointStore &ws = *ctx.waypoints;
        std::string action = args.size() > 1 ? lower(args[1]) : "list";
        auto isOneOf = [&](std::initializer_list<const char *> l) {
            for (auto *s : l) if (action == s) return true;
            return false;
        };
        auto fmt = [](const Waypoint &w) {
            return w.tag + " " + (w.name.empty() ? std::string("<empty>") : w.name) +
                   " @ " + std::to_string(w.pos.x) + "," + std::to_string(w.pos.y) + "," +
                   std::to_string(w.pos.z) + " #" + std::to_string(w.createdMs);
        };
        auto selectOne = [&](size_t from) -> Waypoint * {
            std::string key = args.size() > from ? args[from] : "";
            std::vector<Waypoint *> found = ws.find(key);
            if (found.empty()) return nullptr;
            if (found.size() == 1) return found[0];
            // wp <action> <tag/name> @ <timestamp> disambiguates
            if (found.size() > 1 && args.size() > from + 2 && args[from + 1] == "@") {
                uint64_t ts = std::strtoull(args[from + 2].c_str(), nullptr, 10);
                for (auto *w : found) if (w->createdMs == ts) return w;
            }
            return nullptr;
        };

        if (isOneOf({"list", "get", "l"})) {
            std::string tag = args.size() > 2 ? args[2] : "";
            std::vector<Waypoint *> list = (tag.empty() || !WaypointStore::canonicalTag(tag))
                                               ? ws.all() : ws.byTag(tag);
            if (list.empty())
                return CommandResult::bad(tag.empty() ? "No waypoints found" : "No waypoints found by that tag");
            std::string out = tag.empty() ? "All waypoints:\n" : "All waypoints by tag " + tag + ":\n";
            for (auto *w : list) out += fmt(*w) + "\n";
            return CommandResult::good(out);
        }
        if (isOneOf({"save", "s"})) {
            std::string tag = "user", name;
            size_t i = 2;
            if (i < args.size() && WaypointStore::canonicalTag(args[i])) tag = args[i++];
            if (i < args.size() && (args.size() - i == 1 || args.size() - i == 4)) name = args[i++];
            BlockPos pos = ctx.feet();
            if (i < args.size()) {
                if (args.size() - i < 3) return CommandResult::bad("Usage: wp save [tag] [name] [x y z]");
                int x, y, z;
                if (!coordInt(args[i], pos.x, x) || !coordInt(args[i + 1], pos.y, y) ||
                    !coordInt(args[i + 2], pos.z, z))
                    return CommandResult::bad("Invalid coordinates");
                pos = {x, y, z};
            }
            Waypoint &w = ws.add(tag, name, pos, ctx.pc->nowMs);
            return CommandResult::good("Waypoint added: " + fmt(w));
        }
        if (isOneOf({"clear", "c"})) {
            if (args.size() != 3) return CommandResult::bad("Usage: wp clear <tag>");
            int n = ws.clearTag(args[2]);
            if (n < 0) return CommandResult::bad("Invalid tag, \"" + args[2] + "\"");
            return CommandResult::good("Cleared " + std::to_string(n) + " waypoints");
        }
        if (isOneOf({"restore"})) {
            if (args.size() >= 4 && args[2] == "@") {
                int n = 0;
                for (size_t i = 3; i < args.size(); i++)
                    if (ws.restoreTimestamp(std::strtoull(args[i].c_str(), nullptr, 10))) n++;
                return CommandResult::good("Restored " + std::to_string(n) + " waypoints");
            }
            if (args.size() != 3) return CommandResult::bad("Usage: wp restore <n> | wp restore @ <timestamp...>");
            int n = std::atoi(args[2].c_str());
            return CommandResult::good("Restored " + std::to_string(ws.restoreLast(n)) + " waypoints");
        }
        // info / delete / goal / goto <tag/name>
        Waypoint *w = selectOne(2);
        if (!w) {
            std::vector<Waypoint *> found = ws.find(args.size() > 2 ? args[2] : "");
            if (found.empty()) return CommandResult::bad("No waypoints found");
            return CommandResult::bad("Multiple waypoints were found; use '<tag/name> @ <timestamp>'");
        }
        if (isOneOf({"info", "show", "i"})) {
            return CommandResult::good(fmt(*w) + "\nPosition: " + std::to_string(w->pos.x) + " " +
                                       std::to_string(w->pos.y) + " " + std::to_string(w->pos.z));
        }
        if (isOneOf({"delete", "d"})) {
            std::string f = fmt(*w);
            ws.remove(*w);
            return CommandResult::good("Deleted " + f);
        }
        if (isOneOf({"goal", "g"})) {
            auto g = std::unique_ptr<Goal>(new GoalBlock(w->pos.x, w->pos.y, w->pos.z));
            std::string text = goalToString(g.get());
            ctx.processes->customGoal().setGoal(std::move(g));
            return CommandResult::good("Goal: " + text);
        }
        if (action == "goto") {
            auto g = std::unique_ptr<Goal>(new GoalBlock(w->pos.x, w->pos.y, w->pos.z));
            std::string text = goalToString(g.get());
            CustomGoalProcess &cgp = ctx.processes->customGoal();
            cgp.setGoal(std::move(g));
            cgp.requestPath();
            return CommandResult::good("Going to: " + text);
        }
        return CommandResult::bad("Unknown waypoint action: " + action);
    }

    // --- execution control ------------------------------------------------
    CommandResult cmdPause(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: pause");
        if (ctx.processes->paused()) return CommandResult::bad("Already paused");
        ctx.processes->pause();
        host::stop_move();
        return CommandResult::good("Paused");
    }
    CommandResult cmdResume(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: resume");
        if (!ctx.processes->paused()) return CommandResult::bad("Not paused");
        ctx.processes->resume();
        return CommandResult::good("Resumed");
    }
    CommandResult cmdPaused(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: paused");
        return CommandResult::good(std::string("Baritone is ") +
                                   (ctx.processes->paused() ? "" : "not ") + "paused");
    }
    CommandResult cmdCancel(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: cancel");
        ctx.processes->cancelAll();
        if (ctx.pc->cancelPath) ctx.pc->cancelPath();
        if (ctx.pc->clearKeys) ctx.pc->clearKeys();
        return CommandResult::good("ok canceled");
    }
    CommandResult cmdForceCancel(std::vector<std::string> args, CommandContext &ctx) {
        if (args.size() > 1) return CommandResult::bad("Usage: forcecancel");
        ctx.processes->cancelAll();
        if (ctx.pc->cancelPath) ctx.pc->cancelPath();
        if (ctx.pc->clearKeys) ctx.pc->clearKeys();
        return CommandResult::good("ok force canceled");
    }

    // --- static help text -------------------------------------------------
    static std::vector<std::string> helpLong() {
        return {"Using this command, you can view detailed help information on how to use certain commands of Baritone.",
                "", "Usage:", "> help - Lists all commands and their short descriptions.",
                "> help <command> - Displays help information on a specific command."};
    }
    static std::vector<std::string> setLong() {
        return {"Using the set command, you can manage all of Baritone's settings.",
                "", "Usage:", "> set - Same as `set list`", "> set list [page] - View all settings",
                "> set modified [page] - View modified settings", "> set <setting> - View the current value of a setting",
                "> set <setting> <value> - Set the value of a setting",
                "> set reset all - Reset ALL SETTINGS to their defaults",
                "> set reset <setting> - Reset a setting to its default",
                "> set toggle <setting> - Toggle a boolean setting",
                "> set save - Save all settings (this is automatic tho)",
                "> set load - Load settings from settings.txt",
                "> set load [filename] - Load settings from another file"};
    }
    static std::vector<std::string> goalLong() {
        return {"The goal command allows you to set or clear Baritone's goal.", "",
                "Usage:", "> goal - Set the goal to your current position",
                "> goal <reset/clear/none> - Erase the goal", "> goal <y> - Set the goal to a Y level",
                "> goal <x> <z> - Set the goal to an X,Z position",
                "> goal <x> <y> <z> - Set the goal to an X,Y,Z position"};
    }
    static std::vector<std::string> gotoLong() {
        return {"The goto command tells Baritone to head towards a given goal or block.", "",
                "Usage:", "> goto <block> - Go to a block, wherever it is in the world",
                "> goto <y> - Go to a Y level", "> goto <x> <z> - Go to an X,Z position",
                "> goto <x> <y> <z> - Go to an X,Y,Z position"};
    }
    static std::vector<std::string> pathLong() {
        return {"The path command tells Baritone to head towards the current goal.", "", "Usage:",
                "> path - Start the pathing."};
    }
    static std::vector<std::string> procLong() {
        return {"The proc command provides miscellaneous information about the process currently controlling Baritone.",
                "", "Usage:", "> proc - View process information, if present"};
    }
    static std::vector<std::string> etaLong() {
        return {"The ETA command provides information about the estimated time until the next segment and the goal.",
                "", "Usage:", "> eta - View ETA, if present"};
    }
    static std::vector<std::string> versionLong() {
        return {"The version command prints the version of Baritone you're currently running.", "",
                "Usage:", "> version - View version information, if present"};
    }
    static std::vector<std::string> repackLong() {
        return {"Repack chunks around you. This basically re-caches them.", "", "Usage:",
                "> repack - Repack chunks."};
    }
    static std::vector<std::string> buildLong() {
        return {"Build a schematic from a file.", "", "Usage:",
                "> build <filename> - Loads and builds '<filename>.schematic'",
                "> build <filename> <x> <y> <z> - Custom position"};
    }
    static std::vector<std::string> litematicaLong() {
        return {"Build a schematic currently open in Litematica.", "", "Usage:", "> litematica",
                "> litematica <#>"};
    }
    static std::vector<std::string> schematicaLong() {
        return {"Builds the schematic currently open in Schematica (Java-only).", "", "Usage:",
                "> schematica"};
    }
    static std::vector<std::string> comeLong() {
        return {"The come command tells Baritone to head towards your camera.", "", "Usage:",
                "> come"};
    }
    static std::vector<std::string> axisLong() {
        return {"The axis command sets a goal that tells Baritone to head towards the nearest axis.",
                "", "Usage:", "> axis"};
    }
    static std::vector<std::string> forceCancelLong() {
        return {"Like cancel, but more forceful.", "", "Usage:", "> forcecancel"};
    }
    static std::vector<std::string> gcLong() {
        return {"Calls System.gc().", "", "Usage:", "> gc"};
    }
    static std::vector<std::string> invertLong() {
        return {"The invert command tells Baritone to head away from the current goal rather than towards it.",
                "", "Usage:", "> invert - Invert the current goal."};
    }
    static std::vector<std::string> tunnelLong() {
        return {"The tunnel command sets a goal that tells Baritone to mine completely straight in the direction that you're facing.",
                "", "Usage:", "> tunnel - No arguments, mines in a 1x2 radius.",
                "> tunnel <height> <width> <depth> - Tunnels in a user defined height, width and depth."};
    }
    static std::vector<std::string> renderLong() {
        return {"The render command fixes glitched chunk rendering without having to reload all of them.",
                "", "Usage:", "> render"};
    }
    static std::vector<std::string> farmLong() {
        return {"The farm command starts farming nearby plants. It harvests mature crops and plants new ones.",
                "", "Usage:", "> farm - farms every crop it can find.",
                "> farm <range> - farm crops within range from the starting position.",
                "> farm <range> <waypoint> - farm crops within range from waypoint."};
    }
    static std::vector<std::string> followLong() {
        return {"The follow command allows you to follow entities.", "", "Usage:",
                "> follow entities - Follows all entities.",
                "> follow entity <entity1> <entity2> <...> - Follow certain entities.",
                "> follow players - Follow players.",
                "> follow player <username1> <username2> <...> - Follow certain players."};
    }
    static std::vector<std::string> pickupLong() {
        return {"Usage:", "> pickup - Pickup anything", "> pickup <item1> <item2> <...> - Pickup certain items"};
    }
    static std::vector<std::string> exploreFilterLong() {
        return {"Apply an explore filter before using explore, which tells the explore process which chunks have been explored/not explored.",
                "", "Usage:", "> explorefilter <path> [invert] - Load the JSON file referenced by the specified path."};
    }
    static std::vector<std::string> reloadAllLong() {
        return {"The reloadall command reloads Baritone's world cache.", "", "Usage:", "> reloadall"};
    }
    static std::vector<std::string> saveAllLong() {
        return {"The saveall command saves Baritone's world cache.", "", "Usage:", "> saveall"};
    }
    static std::vector<std::string> exploreLong() {
        return {"Tell Baritone to explore randomly. If you used explorefilter before this, it will be applied.",
                "", "Usage:", "> explore - Explore from your current position.",
                "> explore <x> <z> - Explore from the specified X and Z position."};
    }
    static std::vector<std::string> blacklistLong() {
        return {"While going to a block this command blacklists the closest block so that Baritone won't attempt to get to it.",
                "", "Usage:", "> blacklist"};
    }
    static std::vector<std::string> findLong() {
        return {"The find command searches the cached world for a block.", "", "Usage:",
                "> find <block> [...] - Try finding the listed blocks"};
    }
    static std::vector<std::string> mineLong() {
        return {"The mine command allows you to tell Baritone to search for and mine individual blocks.",
                "", "Usage:", "> mine diamond_ore - Mines all diamonds it can find."};
    }
    static std::vector<std::string> clickLong() {
        return {"Opens click dude", "", "Usage:", "> click"};
    }
    static std::vector<std::string> surfaceLong() {
        return {"The surface/top command tells Baritone to head towards the closest surface-like area.",
                "", "Usage:", "> surface - Used to get out of caves, mines, ...",
                "> top - Used to get out of caves, mines, ..."};
    }
    static std::vector<std::string> thiswayLong() {
        return {"Creates a GoalXZ some amount of blocks in the direction you're currently looking.",
                "", "Usage:", "> thisway <distance> - makes a GoalXZ distance blocks in front of you"};
    }
    static std::vector<std::string> waypointsLong() {
        return {"The waypoint command allows you to manage Baritone's waypoints.", "", "Usage:",
                "> wp [l/list] - List all waypoints.",
                "> wp <l/list> <tag> - List all waypoints by tag.",
                "> wp <s/save> - Save an unnamed USER waypoint at your current position",
                "> wp <s/save> [tag] [name] [pos] - Save a waypoint with the specified tag, name and position.",
                "> wp <i/info/show> <tag/name> - Show info on a waypoint by tag or name.",
                "> wp <d/delete> <tag/name> - Delete a waypoint by tag or name.",
                "> wp <restore> <n> - Restore the last n deleted waypoints.",
                "> wp <c/clear> <tag> - Delete all waypoints with the specified tag.",
                "> wp <g/goal> <tag/name> - Set a goal to a waypoint by tag or name.",
                "> wp <goto> <tag/name> - Set a goal to a waypoint by tag or name and start pathing."};
    }
    static std::vector<std::string> selLong() {
        return {"The sel command allows you to manipulate Baritone's selections.", "", "Usage:",
                "> sel pos1/p1/1 [x y z]", "> sel pos2/p2/2 [x y z]", "> sel clear/c",
                "> sel undo/u", "> sel set/fill/s/f [block]", "> sel walls/w [block]",
                "> sel shell/shl [block]", "> sel sphere/sph [block]", "> sel hsphere/hsph [block]",
                "> sel cylinder/cyl [block] <axis>", "> sel hcylinder/hcyl [block] <axis>",
                "> sel cleararea/ca", "> sel replace/r <blocks...> <with>",
                "> sel copy/cp <x> <y> <z>", "> sel paste/p <x> <y> <z>",
                "> sel expand <target> <direction> <blocks>", "> sel contract <target> <direction> <blocks>",
                "> sel shift <target> <direction> <blocks>"};
    }
    static std::vector<std::string> elytraLong() {
        return {"The elytra command tells Baritone to, in the nether, automatically fly to the current goal.",
                "", "Usage:", "> elytra - fly to the current goal",
                "> elytra reset - Resets the state of the process, but will try to keep flying to the same goal.",
                "> elytra repack - Queues all of the chunks in render distance to be given to the native library.",
                "> elytra supported - Tells you if Baritone ships a native library that is compatible with your PC."};
    }
    static std::vector<std::string> execLong(const std::string &which) {
        if (which == "pause")
            return {"The pause command tells Baritone to temporarily stop whatever it's doing.", "",
                    "Usage:", "> pause"};
        if (which == "resume")
            return {"The resume command tells Baritone to resume whatever it was doing when you last used pause.",
                    "", "Usage:", "> resume"};
        if (which == "paused")
            return {"The paused command tells you if Baritone is currently paused by use of the pause command.",
                    "", "Usage:", "> paused"};
        return {"The cancel command tells Baritone to stop whatever it's currently doing.", "",
                "Usage:", "> cancel"};
    }

    // Goals kept alive for GoalInverted wrappers (see cmdInvert).
    std::vector<std::unique_ptr<Goal>> keepAlive_;
};

} // namespace bt
} // namespace baritone
