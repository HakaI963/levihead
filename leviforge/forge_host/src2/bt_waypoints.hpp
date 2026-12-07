#pragma once
// ---------------------------------------------------------------------------
// bt_waypoints.hpp -- waypoint collection used by WaypointsCommand.
//
// Java sources:
//   baritone/api/cache/IWaypoint.java:13-70        (Tag: HOME/DEATH/BED/USER)
//   baritone/api/cache/IWaypointCollection.java
//   baritone/cache/WaypointCollection.java
//   baritone/api/command/datatypes/ForWaypoints.java:18-62
//     (tag lookup first, then exact name, newest timestamp first)
//   baritone/command/defaults/WaypointsCommand.java (list/clear/save/info/
//     delete/restore/goal/goto actions)
//
// Persistence keeps the same tab-separated file ForgeHost.cpp:3213 already
// uses: tag \t name \t x \t y \t z \t createdAtMs
// (older 5-column rows are accepted; the timestamp defaults to 0).
// ---------------------------------------------------------------------------
#include "baritone_core.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace baritone {
namespace bt {

struct Waypoint {
    std::string tag = "user";
    std::string name;
    BlockPos pos;
    uint64_t createdMs = 0;
};

class WaypointStore {
public:
    // Java IWaypoint.Tag names (:16-30): HOME("home","base"), DEATH("death"),
    // BED("bed","spawn"), USER("user").
    static const char *canonicalTag(const std::string &t) {
        std::string s;
        for (char c : t) s += (char)std::tolower((unsigned char)c);
        if (s == "home" || s == "base") return "home";
        if (s == "death") return "death";
        if (s == "bed" || s == "spawn") return "bed";
        if (s == "user") return "user";
        return nullptr;
    }

    explicit WaypointStore(std::string path = defaultPath()) : path_(std::move(path)) { load(); }

    const std::string &path() const { return path_; }
    void setPath(std::string p) { path_ = std::move(p); }

    void load() {
        waypoints_.clear();
        FILE *f = std::fopen(path_.c_str(), "r");
        if (!f) return;
        char line[1024];
        while (std::fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            std::vector<std::string> f0;
            size_t start = 0;
            while (true) {
                size_t p = s.find('\t', start);
                f0.push_back(s.substr(start, p == std::string::npos ? std::string::npos : p - start));
                if (p == std::string::npos) break;
                start = p + 1;
            }
            if (f0.size() < 5) continue;
            Waypoint w;
            w.tag = f0[0];
            w.name = f0[1];
            {
                char *ea = nullptr, *eb = nullptr, *ec = nullptr;
                long va = std::strtol(f0[2].c_str(), &ea, 10);
                long vb = std::strtol(f0[3].c_str(), &eb, 10);
                long vc = std::strtol(f0[4].c_str(), &ec, 10);
                if (ea == f0[2].c_str() || eb == f0[3].c_str() || ec == f0[4].c_str())
                    continue;
                w.pos = BlockPos{(int)va, (int)vb, (int)vc};
                w.createdMs = f0.size() > 5 ? (uint64_t)std::strtoull(f0[5].c_str(), nullptr, 10) : 0;
            }
            waypoints_.push_back(std::move(w));
        }
        std::fclose(f);
    }

    void save() const {
        FILE *f = std::fopen(path_.c_str(), "w");
        if (!f) return;
        for (const auto &w : waypoints_)
            std::fprintf(f, "%s\t%s\t%d\t%d\t%d\t%llu\n", w.tag.c_str(), w.name.c_str(),
                         w.pos.x, w.pos.y, w.pos.z, (unsigned long long)w.createdMs);
        std::fclose(f);
    }

    // --- mutation ----------------------------------------------------------
    Waypoint &add(const std::string &tag, const std::string &name, BlockPos pos,
                  uint64_t nowMs = 0) {
        Waypoint w;
        const char *t = canonicalTag(tag);
        w.tag = t ? t : "user";
        w.name = name;
        w.pos = pos;
        w.createdMs = nowMs;
        waypoints_.push_back(w);
        save();
        return waypoints_.back();
    }
    bool remove(const Waypoint &w) {
        auto it = std::find_if(waypoints_.begin(), waypoints_.end(),
                               [&](const Waypoint &o) { return &o == &w; });
        if (it == waypoints_.end()) {
            it = std::find_if(waypoints_.begin(), waypoints_.end(), [&](const Waypoint &o) {
                return o.createdMs == w.createdMs && o.name == w.name && o.tag == w.tag;
            });
        }
        if (it == waypoints_.end()) return false;
        deleted_.push_back(*it);
        waypoints_.erase(it);
        save();
        return true;
    }
    int clearTag(const std::string &tag) {
        const char *t = canonicalTag(tag);
        if (!t) return -1;
        int n = 0;
        for (auto it = waypoints_.begin(); it != waypoints_.end();) {
            if (it->tag == t) { deleted_.push_back(*it); it = waypoints_.erase(it); n++; }
            else ++it;
        }
        save();
        return n;
    }
    int restoreLast(int n) {
        int restored = 0;
        while (restored < n && !deleted_.empty()) {
            waypoints_.push_back(deleted_.back());
            deleted_.pop_back();
            restored++;
        }
        save();
        return restored;
    }
    bool restoreTimestamp(uint64_t ts) {
        for (auto it = deleted_.begin(); it != deleted_.end(); ++it) {
            if (it->createdMs == ts) {
                waypoints_.push_back(*it);
                deleted_.erase(it);
                save();
                return true;
            }
        }
        return false;
    }

    // --- queries (ForWaypoints semantics) ----------------------------------
    std::vector<Waypoint *> all() { return sortedByTime([&](const Waypoint &) { return true; }); }
    std::vector<Waypoint *> byTag(const std::string &tag) {
        const char *t = canonicalTag(tag);
        if (!t) return {};
        std::string want = t;
        return sortedByTime([&](const Waypoint &w) { return w.tag == want; });
    }
    std::vector<Waypoint *> byName(const std::string &name) {
        return sortedByTime([&](const Waypoint &w) { return strEqNoCase(w.name, name); });
    }
    std::vector<Waypoint *> find(const std::string &tagOrName) {
        if (canonicalTag(tagOrName)) return byTag(tagOrName);
        return byName(tagOrName);
    }
    const std::vector<Waypoint> &items() const { return waypoints_; }

    static bool strEqNoCase(const std::string &a, const std::string &b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); i++)
            if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
        return true;
    }
    static std::string defaultPath() {
        return "/data/user/0/org.levimc.launcher/files/baritone_waypoints.txt";
    }

private:
    std::string path_;
    std::vector<Waypoint> waypoints_;
    std::vector<Waypoint> deleted_;   // session-only restore pool (Java keeps it in a Map per world)

    template <class F>
    std::vector<Waypoint *> sortedByTime(F filter) {
        std::vector<Waypoint *> out;
        for (auto &w : waypoints_) if (filter(w)) out.push_back(&w);
        std::stable_sort(out.begin(), out.end(), [](const Waypoint *a, const Waypoint *b) {
            return a->createdMs > b->createdMs;   // ForWaypoints:18-62 newest first
        });
        return out;
    }
};

} // namespace bt
} // namespace baritone
