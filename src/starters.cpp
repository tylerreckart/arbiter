// arbiter/src/starters.cpp — see starters.h
//
// The full v2 AgentSpec for each starter lives in agents/<id>.json — that
// directory is the single source of truth for example agents.  At build
// time, cmake/embed_starters.cmake reads every JSON file and emits the
// generated header below; we parse those embedded JSON strings via
// core::AgentSpec::from_json to build the starter registry at runtime.

#include "starters.h"
#include "starters_data.h"  // generated header (build/generated/)

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace arbiter {

namespace {

struct StarterMeta {
    std::string_view id;
    std::string_view blurb;
};

constexpr StarterMeta kCuratedOrder[] = {
    { "vera",    "Vera — code review, defect-focused"               },
    { "scout",   "Scout — research analyst, primary sources first"  },
    { "quill",   "Quill — essays, READMEs, docs, creative writing"  },
    { "forge",   "Forge — infrastructure, shell, git, CI/CD"        },
    { "compass", "Compass — task decomposition into phased plans"   },
    { "nexus",   "Nexus — APIs, data modeling, distributed systems" },
    { "loom",    "Loom — components, state, accessibility, perf"    },
    { "beacon",  "Beacon — strategy, positioning, campaigns"        },
    { "echo",    "Echo — platform-native content and growth"        },
    { "jules",   "Jules — pair colleague, looks over the shoulder"  },
};

std::string fallback_blurb(const core::AgentSpec& c) {
    std::string s = c.description;
    if (s.empty()) s = c.instructions;
    if (s.empty()) s = c.id;
    constexpr size_t kMax = 60;
    if (s.size() > kMax) {
        s.resize(kMax - 1);
        s += "…";
    }
    return s;
}

}  // namespace

std::vector<StarterAgent> starter_agents() {
    const auto& table = starter_json_table();
    std::vector<StarterAgent> out;
    out.reserve(table.size());

    for (const auto& meta : kCuratedOrder) {
        std::string id(meta.id);
        auto it = table.find(id);
        if (it == table.end()) continue;
        try {
            core::AgentSpec cfg = core::AgentSpec::from_json(it->second);
            out.push_back({ id, std::string(meta.blurb), std::move(cfg) });
        } catch (const std::exception& e) {
            std::fprintf(stderr,
                "WARN: starter '%s' embedded JSON failed to parse: %s\n",
                id.c_str(), e.what());
        }
    }

    std::vector<std::string> uncurated;
    for (const auto& [id, _] : table) {
        bool found = false;
        for (const auto& meta : kCuratedOrder) {
            if (meta.id == id) { found = true; break; }
        }
        if (!found) uncurated.push_back(id);
    }
    std::sort(uncurated.begin(), uncurated.end());
    for (const auto& id : uncurated) {
        auto it = table.find(id);
        if (it == table.end()) continue;
        try {
            core::AgentSpec cfg = core::AgentSpec::from_json(it->second);
            std::string blurb = fallback_blurb(cfg);
            out.push_back({ id, std::move(blurb), std::move(cfg) });
        } catch (const std::exception& e) {
            std::fprintf(stderr,
                "WARN: starter '%s' embedded JSON failed to parse: %s\n",
                id.c_str(), e.what());
        }
    }

    return out;
}

std::string starter_json(const std::string& id) {
    const auto& table = starter_json_table();
    auto it = table.find(id);
    if (it == table.end()) return {};
    return std::string(it->second);
}

}  // namespace arbiter
