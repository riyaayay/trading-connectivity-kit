#pragma once
#include <gtest/gtest.h>
#include "session.hpp"
using namespace kit;

inline Message in(const std::string& type, int seq, Fields extra = {}) {
    Message m;
    m.fields = {{8, "FIX.4.4"}, {35, type}, {34, std::to_string(seq)}, {49, "EXCH"}, {56, "GW"},
                {52, "20261230-10:00:00.000"}};
    m.fields.insert(m.fields.end(), extra.begin(), extra.end());
    return m;
}
inline std::vector<Action> sends(const Actions& a, const std::string& type) {
    std::vector<Action> r;
    for (auto& x : a) if (x.kind == Action::Send && x.name == type) r.push_back(x);
    return r;
}
inline bool has(const Actions& a, Action::Kind k, const std::string& name = "") {
    for (auto& x : a) if (x.kind == k && (name.empty() || x.name == name)) return true;
    return false;
}
inline void logon(Session& s) {
    s.on_connected(0);
    s.on_message(in("A", 1, {{98, "0"}, {108, "30"}}), 0);
}