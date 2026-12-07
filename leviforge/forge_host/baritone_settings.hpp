#pragma once
// Runtime registry for all 248 Baritone settings (defaults generated from
// Settings.java into baritone_settings.inc.hpp). Java semantics: lookup is
// case-insensitive (byLowerName), reset restores default, modified = differs
// from default. Persistence: simple "name=value" text file (Java writes a
// structured settings.txt; format deviation is at the persistence layer only).
#include "baritone_settings.inc.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace baritone {

struct SettingsRegistry {
    using Value = std::variant<bool, long, double, std::string, std::vector<std::string>>;
    struct Entry {
        std::string name;
        std::string kind;
        std::string defStr;
        Value value;
    };
    std::vector<Entry> entries;
    std::unordered_map<std::string, size_t> byLower;

    static std::string lower(std::string s) {
        for (char &c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }
    static std::vector<std::string> splitList(const std::string &s) {
        std::vector<std::string> out;
        if (s.empty()) return out;
        size_t start = 0;
        while (true) {
            size_t p = s.find(',', start);
            out.push_back(s.substr(start, p == std::string::npos ? std::string::npos : p - start));
            if (p == std::string::npos) break;
            start = p + 1;
        }
        return out;
    }
    static std::string joinList(const std::vector<std::string> &v) {
        std::string s;
        for (size_t i = 0; i < v.size(); i++) { if (i) s += ","; s += v[i]; }
        return s;
    }
    static Value parseVal(const std::string &kind, const std::string &s) {
        if (kind == "bool") return Value(s == "true" || s == "1");
        if (kind == "long") { char *e1 = nullptr; long v1 = std::strtol(s.c_str(), &e1, 10); return Value(e1 != s.c_str() ? v1 : 0L); }
        if (kind == "double") { char *e2 = nullptr; double v2 = std::strtod(s.c_str(), &e2); return Value(e2 != s.c_str() ? v2 : 0.0); }
        if (kind == "blocks" || kind == "items" || kind == "strings") return Value(splitList(s));
        return Value(s);
    }
    static std::string valStr(const Entry &e) {
        if (e.kind == "bool") return std::get<bool>(e.value) ? "true" : "false";
        if (e.kind == "long") return std::to_string(std::get<long>(e.value));
        if (e.kind == "double") {
            char buf[64];
            snprintf(buf, sizeof(buf), "%g", std::get<double>(e.value));
            return buf;
        }
        if (e.kind == "blocks" || e.kind == "items" || e.kind == "strings")
            return joinList(std::get<std::vector<std::string>>(e.value));
        return std::get<std::string>(e.value);
    }

    bool inited = false;
    SettingsRegistry() {}
    void ensureInit() { if (!inited) { reset(); inited = true; } }
    void reset() {
        entries.clear();
        byLower.clear();
        for (auto &d : settingDefs()) {
            Entry e;
            e.name = d.name; e.kind = d.kind; e.defStr = d.def;
            e.value = parseVal(d.kind, d.def);
            byLower[lower(d.name)] = entries.size();
            entries.push_back(std::move(e));
        }
        loadFile();
    }
    Entry *find(const std::string &name) {
        auto it = byLower.find(lower(name));
        if (it == byLower.end()) return nullptr;
        return &entries[it->second];
    }
    bool isModified(const Entry &e) const {
        Entry copy = e;
        if (valStr(copy) == e.defStr) return false;
        if (e.kind == "double") {
            const char *ds = e.defStr.c_str();
            char *ee = nullptr;
            double dv = std::strtod(ds, &ee);
            if (ee == ds) return true;
            return std::fabs(std::get<double>(e.value) - dv) >= 1e-12;
        }
        return true;
    }
    bool set(const std::string &name, const std::string &valStrIn) {
        Entry *e = find(name);
        if (!e) return false;
        e->value = parseVal(e->kind, valStrIn);
        return true;
    }
    bool toggle(const std::string &name) {
        Entry *e = find(name);
        if (!e || e->kind != "bool") return false;
        std::get<bool>(e->value) = !std::get<bool>(e->value);
        return true;
    }
    void resetOne(const std::string &name) {
        Entry *e = find(name);
        if (e) e->value = parseVal(e->kind, e->defStr);
    }
    bool getBool(const char *name, bool dflt) const {
        auto it = byLower.find(lower(name));
        if (it == byLower.end()) return dflt;
        const Entry &e = entries[it->second];
        if (e.kind != "bool") return dflt;
        return std::get<bool>(e.value);
    }
    long getLong(const char *name, long dflt) const {
        auto it = byLower.find(lower(name));
        if (it == byLower.end()) return dflt;
        const Entry &e = entries[it->second];
        if (e.kind != "long") return dflt;
        return std::get<long>(e.value);
    }
    double getDouble(const char *name, double dflt) const {
        auto it = byLower.find(lower(name));
        if (it == byLower.end()) return dflt;
        const Entry &e = entries[it->second];
        if (e.kind != "double") return dflt;
        return std::get<double>(e.value);
    }
    std::vector<std::string> getList(const char *name) const {
        auto it = byLower.find(lower(name));
        if (it == byLower.end()) return {};
        const Entry &e = entries[it->second];
        if (e.kind != "blocks" && e.kind != "items" && e.kind != "strings") return {};
        return std::get<std::vector<std::string>>(e.value);
    }
    static const char *path() { return "/data/user/0/org.levimc.launcher/files/baritone_settings.txt"; }
    void saveFile() const {
        FILE *f = fopen(path(), "w");
        if (!f) return;
        for (auto &e : entries) fprintf(f, "%s=%s\n", e.name.c_str(), valStr(e).c_str());
        fclose(f);
    }
    void loadFile() {
        FILE *f = fopen(path(), "r");
        if (!f) return;
        char line[1024];
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            set(s.substr(0, eq), s.substr(eq + 1));
        }
        fclose(f);
    }
};

} // namespace baritone
