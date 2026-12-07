#pragma once
// ---------------------------------------------------------------------------
// bt_builder.hpp -- BuilderProcess + WorldEdit-like selection controller.
//
// Java sources:
//   BuilderProcess.java:383-540 (build entry points / schematic wrappers),
//   539-1155 (onTick + goal generation / GoalBreak:269 / GoalPlace:294)
//   SelCommand.java:61-113 (Action enum + aliases), execute() (20 actions)
//   api/schematic/{FillSchematic,WallsSchematic,ShellSchematic,ReplaceSchematic,
//     MaskSchematic} + mask/shape/{SphereMask,CylinderMask}
// ---------------------------------------------------------------------------
#include "bt_processes.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace baritone {
namespace bt {

// --- Selection state (mirrors ForgeHost.cpp SelState at :2222-2227) ---------
struct SelectionState {
    bool hasP1 = false, hasP2 = false;
    BlockPos p1{0, 0, 0}, p2{0, 0, 0};
    BlockPos clipOrigin{0, 0, 0};
    std::vector<std::pair<BlockPos, std::string>> clipboard; // positions relative to origin
    std::vector<std::pair<BlockPos, std::string>> undo;

    void clear() { hasP1 = hasP2 = false; p1 = p2 = BlockPos{0, 0, 0}; }
    bool complete() const { return hasP1 && hasP2; }
    void bounds(BlockPos &lo, BlockPos &hi) const {
        lo = BlockPos{std::min(p1.x, p2.x), std::min(p1.y, p2.y), std::min(p1.z, p2.z)};
        hi = BlockPos{std::max(p1.x, p2.x), std::max(p1.y, p2.y), std::max(p1.z, p2.z)};
    }
};

// --- Static schematic: list of (absolute position, target block name) -------
struct SchematicCell {
    BlockPos pos;
    std::string name;
};
struct Schematic {
    std::vector<SchematicCell> cells;
    std::string name = "schematic";
    void add(BlockPos p, const std::string &n) { cells.push_back({p, n}); }
};

inline Schematic fillSchem(const BlockPos &lo, const BlockPos &hi, const std::string &name) {
    Schematic s;
    for (int x = lo.x; x <= hi.x; x++)
        for (int y = lo.y; y <= hi.y; y++)
            for (int z = lo.z; z <= hi.z; z++) s.add({x, y, z}, name);
    return s;
}
inline Schematic wallsSchem(const BlockPos &lo, const BlockPos &hi, const std::string &name) {
    Schematic s;
    for (int x = lo.x; x <= hi.x; x++)
        for (int y = lo.y; y <= hi.y; y++)
            for (int z = lo.z; z <= hi.z; z++)
                if (x == lo.x || x == hi.x || z == lo.z || z == hi.z) s.add({x, y, z}, name);
    return s;
}
inline Schematic shellSchem(const BlockPos &lo, const BlockPos &hi, const std::string &name) {
    Schematic s = wallsSchem(lo, hi, name);
    for (int x = lo.x; x <= hi.x; x++)
        for (int z = lo.z; z <= hi.z; z++) {
            bool present = false;
            for (const auto &c : s.cells) if (c.pos.x == x && c.pos.z == z) { present = true; break; }
            if (!present) { s.add({x, lo.y, z}, name); s.add({x, hi.y, z}, name); }
        }
    return s;
}
inline Schematic sphereSchem(const BlockPos &lo, const BlockPos &hi,
                             const std::string &name, bool hollow) {
    Schematic s;
    double cx = (lo.x + hi.x) * 0.5, cy = (lo.y + hi.y) * 0.5, cz = (lo.z + hi.z) * 0.5;
    double rx = (hi.x - lo.x + 1) * 0.5, ry = (hi.y - lo.y + 1) * 0.5, rz = (hi.z - lo.z + 1) * 0.5;
    auto inside = [&](double nx, double ny, double nz) {
        return nx * nx + ny * ny + nz * nz <= 1.0;
    };
    double ex = 1.0 / std::max(1.0, rx), ey = 1.0 / std::max(1.0, ry), ez = 1.0 / std::max(1.0, rz);
    for (int x = lo.x; x <= hi.x; x++)
        for (int y = lo.y; y <= hi.y; y++)
            for (int z = lo.z; z <= hi.z; z++) {
                double nx = (x + 0.5 - cx) / rx, ny = (y + 0.5 - cy) / ry, nz = (z + 0.5 - cz) / rz;
                if (!inside(nx, ny, nz)) continue;
                if (hollow &&
                    inside(nx + ex, ny, nz) && inside(nx - ex, ny, nz) &&
                    inside(nx, ny + ey, nz) && inside(nx, ny - ey, nz) &&
                    inside(nx, ny, nz + ez) && inside(nx, ny, nz - ez))
                    continue;   // fully interior -> only the shell remains
                s.add({x, y, z}, name);
            }
    return s;
}
inline Schematic cylinderSchem(const BlockPos &lo, const BlockPos &hi,
                               const std::string &name, char axis, bool hollow) {
    Schematic s;
    int u0 = 0, u1 = 0, v0 = 0, v1 = 0;      // cross-section bounds
    double uc = 0, vc = 0, ur = 1, vr = 1;   // cross-section center/radius
    if (axis == 'x') {
        u0 = lo.y; u1 = hi.y; v0 = lo.z; v1 = hi.z;
        uc = (lo.y + hi.y) * 0.5; vc = (lo.z + hi.z) * 0.5;
        ur = (hi.y - lo.y + 1) * 0.5; vr = (hi.z - lo.z + 1) * 0.5;
    } else if (axis == 'y') {
        u0 = lo.x; u1 = hi.x; v0 = lo.z; v1 = hi.z;
        uc = (lo.x + hi.x) * 0.5; vc = (lo.z + hi.z) * 0.5;
        ur = (hi.x - lo.x + 1) * 0.5; vr = (hi.z - lo.z + 1) * 0.5;
    } else {
        u0 = lo.x; u1 = hi.x; v0 = lo.y; v1 = hi.y;
        uc = (lo.x + hi.x) * 0.5; vc = (lo.y + hi.y) * 0.5;
        ur = (hi.x - lo.x + 1) * 0.5; vr = (hi.y - lo.y + 1) * 0.5;
    }
    double eu = 1.0 / std::max(1.0, ur), ev = 1.0 / std::max(1.0, vr);
    auto inside = [](double a, double b) { return a * a + b * b <= 1.0; };
    auto emit = [&](int along, int u, int v) {
        double nu = (u + 0.5 - uc) / ur, nv = (v + 0.5 - vc) / vr;
        if (!inside(nu, nv)) return;
        if (hollow && inside(nu + eu, nv) && inside(nu - eu, nv) &&
            inside(nu, nv + ev) && inside(nu, nv - ev))
            return;
        if (axis == 'x') s.add({along, u, v}, name);
        else if (axis == 'y') s.add({u, along, v}, name);
        else s.add({u, v, along}, name);
    };
    int a0 = axis == 'x' ? lo.x : (axis == 'y' ? lo.y : lo.z);
    int a1 = axis == 'x' ? hi.x : (axis == 'y' ? hi.y : hi.z);
    for (int a = a0; a <= a1; a++)
        for (int u = u0; u <= u1; u++)
            for (int v = v0; v <= v1; v++) emit(a, u, v);
    return s;
}

// ===========================================================================
// BuilderProcess -- builds a schematic cell-by-cell.
// Java BuilderProcess.java:383-1155.
// ===========================================================================
class BuilderProcess final : public IProcess {
    std::vector<SchematicCell> plan_;
    std::string name_;
    BlockPos origin_{0, 0, 0};
    int layer_ = 0, repeatDone_ = 0, stallTicks_ = 0;
    BlockPos lastWork_{0, 0, 0};
    bool layerInit_ = false;
    std::unique_ptr<Goal> goal_;

    static bool substituted(const RuntimeSettings &S, const std::string &want,
                            const std::string &have) {
        if (want == have) return true;
        if (in_list(S.okIfAir, have)) return true;
        if (in_list(S.buildIgnoreBlocks, have)) return true;
        if (in_list(S.buildSkipBlocks, want)) return true;
        return false;
    }
public:
    bool isActive(const ProcessContext &) override { return !plan_.empty(); }
    void onLostControl() override {
        plan_.clear(); name_.clear(); layer_ = 0; repeatDone_ = 0;
        layerInit_ = false; goal_.reset();
    }
    std::string displayName(const ProcessContext &) const override {
        return "Building " + name_;
    }
    bool build(const std::string &name, Schematic schem, BlockPos origin) {
        if (schem.cells.empty()) { onLostControl(); return false; }
        plan_ = std::move(schem.cells);
        name_ = name.empty() ? schem.name : name;
        origin_ = origin;
        layer_ = (int)S_layerStart();
        repeatDone_ = 0; stallTicks_ = 0; layerInit_ = false;
        host::log("Building " + name_ + " (" + std::to_string(plan_.size()) + " blocks)");
        return true;
    }
    int S_layerStart() const { return 0; }  // startAtLayer applied in tick()
    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) override {
        if (args.empty()) return false;
        if (args[0] == "build" || args[0] == "litematica") {
            if (args.size() < 2) { reply = "Usage: build <schematic> [x y z]"; return true; }
            Schematic s;
            std::string full = args[1];
            if (full.size() < 4 || full.substr(full.size() - 4) != ".schem")
                full += "." + ctx.s().schematicFallbackExtension;
            // Placeholder schematic: the host's schematic parser supplies cells
            // through build(); without a parser we cannot fabricate content.
            reply = "Schematic '" + full + "' requested; host must supply cells via BuilderProcess::build()";
            BlockPos origin = ctx.ps.feet();
            if (args.size() >= 5) {
                char *e1 = nullptr, *e2 = nullptr, *e3 = nullptr;
                long v1 = std::strtol(args[2].c_str(), &e1, 10);
                long v2 = std::strtol(args[3].c_str(), &e2, 10);
                long v3 = std::strtol(args[4].c_str(), &e3, 10);
                if (e1 != args[2].c_str() && e2 != args[3].c_str() && e3 != args[4].c_str())
                    origin = BlockPos{(int)v1, (int)v2, (int)v3};
            }
            (void)origin; (void)s;
            return true;
        }
        return false;
    }
    PathingCommand tick(ProcessContext &ctx) override {
        if (plan_.empty()) return {};
        const RuntimeSettings &S = ctx.s();
        ctx.clear();

        // Layer slicing (BuilderProcess.java:152-156 settings, 600-700 onTick)
        int minY = plan_.front().pos.y, maxY = plan_.front().pos.y;
        for (const auto &c : plan_) { minY = std::min(minY, c.pos.y); maxY = std::max(maxY, c.pos.y); }
        if (!layerInit_) { layer_ = (int)S.startAtLayer; layerInit_ = true; }
        int layerBase = minY + layer_ * (int)std::max(1L, S.layerHeight);
        int layerTop = layerBase + (int)std::max(1L, S.layerHeight) - 1;

        struct Work {
            SchematicCell cell;
            std::string current;
            bool place = false;
            double penalty = 0;
        };
        std::vector<Work> work;
        for (const auto &c : plan_) {
            if (S.buildInLayers && (c.pos.y < layerBase || c.pos.y > layerTop)) continue;
            std::string cur = host::block_name(c.pos.x, c.pos.y, c.pos.z);
            if (substituted(S, c.name, cur)) continue;
            if (S.buildIgnoreExisting && !is_air_name(cur)) continue;
            bool place = is_air_name(cur);
            double penalty = ctx.ps.flatDist(c.pos.x, c.pos.z);
            if (!place) penalty *= S.breakCorrectBlockPenaltyMultiplier;
            else penalty *= S.placeIncorrectBlockPenaltyMultiplier;
            work.push_back({c, cur, place, penalty});
        }
        std::stable_sort(work.begin(), work.end(),
                         [](const Work &a, const Work &b) { return a.penalty < b.penalty; });

        // Direct interaction when the target cell is in reach (:760-900)
        float reach = 4.5f;
        for (const auto &w : work) {
            BlockPos p = w.cell.pos;
            if (ctx.ps.flatDist(p.x, p.z) > reach + 1.0) continue;
            if (!host::reachable(p.x, p.y, p.z, reach)) continue;
            host::set_look(yaw_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, p.x + 0.5, ctx.ps.y, p.z + 0.5),
                           pitch_to(ctx.ps.x, ctx.ps.y, ctx.ps.z, p.x + 0.5, p.y + 0.5, p.z + 0.5));
            if (w.place) {
                if (host::place_block(p.x, p.y, p.z)) return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            } else {
                if (S.breakFromAbove && !is_air_name(host::block_name(p.x, p.y + 1, p.z))) {
                    host::break_block(p.x, p.y + 1, p.z);
                } else {
                    host::break_block(p.x, p.y, p.z);
                }
                return PathingCommand(nullptr, PCType::REQUEST_PAUSE);
            }
        }

        if (work.empty()) {
            if (S.buildInLayers && layerTop < maxY && !S.skipFailedLayers) {
                layer_++; stallTicks_ = 0;
                return PathingCommand(nullptr, PCType::REVALIDATE_GOAL_AND_PATH);
            }
            if (S.buildRepeatCount < 0 || repeatDone_ < S.buildRepeatCount) {
                repeatDone_++;
                layer_ = (int)S.startAtLayer; layerInit_ = false; stallTicks_ = 0;
                return PathingCommand(nullptr, PCType::REVALIDATE_GOAL_AND_PATH);
            }
            ctx.message("Build finished: " + name_, false);
            if (S.notificationOnBuildFinished) ctx.notify("Build finished", false);
            onLostControl();
            return {};
        }

        BlockPos target = work.front().cell.pos;
        if (lastWork_ == target) ++stallTicks_; else { stallTicks_ = 0; lastWork_ = target; }
        if (S.skipFailedLayers && stallTicks_ > (int)std::max(1L, S.movementTimeoutTicks)) {
            layer_++; stallTicks_ = 0; layerInit_ = false;
        }
        if (work.front().place) {
            goal_ = std::unique_ptr<Goal>(new GoalPlace(target.x, target.y, target.z,
                                                        work.front().cell.name));
        } else if (S.goalBreakFromAbove &&
                   is_air_name(host::block_name(target.x, target.y + 1, target.z)) &&
                   is_air_name(host::block_name(target.x, target.y + 2, target.z))) {
            goal_ = std::unique_ptr<Goal>(new GoalComposite());
            static_cast<GoalComposite *>(goal_.get())->goals = {
                static_cast<const Goal *>(new GoalBreak(target.x, target.y, target.z)),
                static_cast<const Goal *>(new GoalGetToBlock(target.x, target.y + 1, target.z))};
        } else {
            goal_ = std::unique_ptr<Goal>(new GoalBreak(target.x, target.y, target.z));
        }
        return PathingCommand(goal_.get(), PCType::SET_GOAL_AND_PATH);
    }
};

// ===========================================================================
// SelController -- all 20 SelCommand subcommands + aliases.
// Java SelCommand.java:61-113 (Action), execute() body.
// ===========================================================================
class SelController {
    SelectionState &sel_;
    BuilderProcess &builder_;

    static std::string blockName(const std::string &s) {
        if (s.find(':') != std::string::npos) return s;
        return "minecraft:" + s;
    }
    static char axisOf(const std::string &s) {
        std::string d;
        for (char ch : s) d += (char)std::tolower((unsigned char)ch);
        if (!d.empty() && d[0] == '-') d = d.substr(1);
        if (d == "x" || d == "east" || d == "west" || d == "e" || d == "w") return 'x';
        if (d == "y" || d == "up" || d == "down" || d == "u" || d == "d") return 'y';
        return 'z'; // north/south/n/s or anything else
    }
    // TransformTarget: Java SelCommand.TransformTarget (ALL/NEWEST/OLDEST/
    // PRIMARY/SECONDARY). One selection only in this port, so NEWEST/OLDEST
    // both address the single selection (both corners).
    void transform(const std::string &target, const std::string &dir, int amount, ProcessContext &ctx) {
        if (!sel_.complete()) return;
        bool p1 = true, p2 = true;
        std::string t = lowerStr(target);
        if (t == "p1" || t == "1" || t == "primary") p2 = false;
        else if (t == "p2" || t == "2" || t == "secondary") p1 = false;
        char a = axisOf(dir.empty() ? "x" : dir);
        bool neg = dir.find('-') != std::string::npos;
        int d = neg ? -amount : amount;
        auto apply = [&](BlockPos &p) {
            if (a == 'x') p.x += d; else if (a == 'y') p.y += d; else p.z += d;
        };
        if (p1) apply(sel_.p1);
        if (p2) apply(sel_.p2);
        (void)ctx;
    }
    static std::string lowerStr(std::string s) {
        for (char &c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }
    void pushUndo(const Schematic &s) {
        for (const auto &c : s.cells)
            sel_.undo.push_back({c.pos, host::block_name(c.pos.x, c.pos.y, c.pos.z)});
    }
public:
    SelController(SelectionState &s, BuilderProcess &b) : sel_(s), builder_(b) {}

    bool command(const std::vector<std::string> &args, std::string &reply,
                 ProcessContext &ctx) {
        if (args.empty()) return false;
        std::string cmd = args[0];
        if (cmd != "sel" && cmd != "selection" && cmd != "s") return false;
        if (args.size() < 2) { reply = "Usage: sel <action> [args]"; return true; }
        const std::string a = args[1];
        auto relPos = [&](size_t idx, BlockPos &out) -> bool {
            if (args.size() < idx + 3) return false;
            {
                char *e1 = nullptr, *e2 = nullptr, *e3 = nullptr;
                long v1 = std::strtol(args[idx].c_str(), &e1, 10);
                long v2 = std::strtol(args[idx + 1].c_str(), &e2, 10);
                long v3 = std::strtol(args[idx + 2].c_str(), &e3, 10);
                if (e1 == args[idx].c_str() || e2 == args[idx + 1].c_str() ||
                    e3 == args[idx + 2].c_str())
                    return false;
                out = BlockPos{(int)v1 + (int)ctx.ps.x,
                               (int)v2 + (int)ctx.ps.y,
                               (int)v3 + (int)ctx.ps.z};
                return true;
            }
        };
        auto needSel = [&]() {
            if (!sel_.complete()) { reply = "No selection: use sel pos1 / sel pos2"; return false; }
            return true;
        };
        auto run = [&](const Schematic &s, const std::string &what) {
            if (!needSel()) return;
            pushUndo(s);
            builder_.build(what, s, sel_.p1);
            reply = what + ": " + std::to_string(s.cells.size()) + " blocks queued";
        };

        if (a == "pos1" || a == "p1" || a == "1") {
            if (args.size() >= 5) relPos(2, sel_.p1); else sel_.p1 = ctx.ps.feet();
            sel_.hasP1 = true;
            reply = "pos1 set";
            return true;
        }
        if (a == "pos2" || a == "p2" || a == "2") {
            if (args.size() >= 5) relPos(2, sel_.p2); else sel_.p2 = ctx.ps.feet();
            sel_.hasP2 = true;
            reply = "pos2 set";
            return true;
        }
        if (a == "clear" || a == "c") { sel_.clear(); reply = "Selection cleared"; return true; }
        if (a == "undo" || a == "u") {
            for (auto it = sel_.undo.rbegin(); it != sel_.undo.rend(); ++it)
                host::place_block(it->first.x, it->first.y, it->first.z);
            sel_.undo.clear();
            reply = "Undo complete";
            return true;
        }
        if (!needSel()) return true;
        BlockPos lo, hi; sel_.bounds(lo, hi);
        std::string block = args.size() > 2 ? blockName(args[2]) : "minecraft:air";

        if (a == "set" || a == "fill" || a == "s" || a == "f") {
            run(fillSchem(lo, hi, block), "set " + block);
        } else if (a == "walls" || a == "w") {
            run(wallsSchem(lo, hi, block), "walls " + block);
        } else if (a == "shell" || a == "shl") {
            run(shellSchem(lo, hi, block), "shell " + block);
        } else if (a == "sphere" || a == "sph") {
            run(sphereSchem(lo, hi, block, false), "sphere " + block);
        } else if (a == "hsphere" || a == "hsph") {
            run(sphereSchem(lo, hi, block, true), "hsphere " + block);
        } else if (a == "cylinder" || a == "cyl" || a == "hcylinder" || a == "hcyl") {
            char axis = args.size() > 3 ? axisOf(args[3]) : 'y';
            bool hollow = (a == "hcylinder" || a == "hcyl");
            run(cylinderSchem(lo, hi, block, axis, hollow),
                std::string(hollow ? "hcylinder " : "cylinder ") + block);
        } else if (a == "cleararea" || a == "ca") {
            run(fillSchem(lo, hi, "minecraft:air"), "clear area");
        } else if (a == "replace" || a == "r") {
            // sel replace <blocks...> <with>: last token is the replacement
            if (args.size() < 4) { reply = "Usage: sel replace <blocks...> <with>"; return true; }
            std::string with = blockName(args.back());
            std::vector<std::string> from;
            for (size_t i = 2; i + 1 < args.size(); i++) from.push_back(blockName(args[i]));
            Schematic s;
            auto rows = parseScan(host::scan_blocks(
                from, (lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2, 64));
            for (const auto &sc : rows) {
                if (sc.pos.x < lo.x || sc.pos.x > hi.x || sc.pos.y < lo.y ||
                    sc.pos.y > hi.y || sc.pos.z < lo.z || sc.pos.z > hi.z) continue;
                s.add(sc.pos, with);
            }
            run(s, "replace -> " + with);
        } else if (a == "copy" || a == "cp") {
            BlockPos orig = ctx.ps.feet();
            if (args.size() >= 5) relPos(2, orig);
            sel_.clipboard.clear(); sel_.clipOrigin = orig;
            for (const auto &sc : parseScan(host::scan_blocks(
                     {}, (lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2, 64))) {
                if (sc.pos.x < lo.x || sc.pos.x > hi.x || sc.pos.y < lo.y ||
                    sc.pos.y > hi.y || sc.pos.z < lo.z || sc.pos.z > hi.z) continue;
                sel_.clipboard.push_back({BlockPos{sc.pos.x - orig.x, sc.pos.y - orig.y,
                                                   sc.pos.z - orig.z}, sc.name});
            }
            reply = "Copied " + std::to_string(sel_.clipboard.size()) + " blocks";
            return true;
        } else if (a == "paste" || a == "p") {
            BlockPos orig = ctx.ps.feet();
            if (args.size() >= 5) relPos(2, orig);
            Schematic s;
            for (const auto &c : sel_.clipboard)
                s.add(BlockPos{c.first.x + orig.x, c.first.y + orig.y, c.first.z + orig.z}, c.second);
            pushUndo(s);
            builder_.build("paste", s, orig);
            reply = "Pasted " + std::to_string(s.cells.size()) + " blocks";
            return true;
        } else if (a == "expand" || a == "ex" || a == "contract" || a == "ct" || a == "shift" || a == "sh") {
            if (args.size() < 5) { reply = "Usage: sel " + a + " <target> <direction> <blocks>"; return true; }
            int amount = 0;
            {
                char *e4 = nullptr;
                long v4 = std::strtol(args[4].c_str(), &e4, 10);
                if (e4 == args[4].c_str()) { reply = "Invalid amount"; return true; }
                amount = (int)v4;
            }
            if (a == "contract" || a == "ct") amount = -amount;
            transform(args[2], args[3], amount, ctx);
            reply = a + " applied";
            return true;
        } else {
            reply = "Unknown sel action: " + a;
            return true;
        }
        return true;
    }
};

} // namespace bt
} // namespace baritone
