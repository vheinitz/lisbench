#include "lisbench/session/rules.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "lisbench/sim/scenario.hpp"
#include "yaml_util.hpp"

namespace lisbench::session {

namespace {

using detail::fail;
using detail::get;
using detail::only_keys;
using nlohmann::json;

constexpr std::array event_names{"connect", "enq",  "frame",     "message",
                                 "query",   "send", "send_frame"};
constexpr std::array action_names{"note",    "ignore",   "nak",   "delay", "disconnect",
                                  "corrupt", "oversize", "abort", "reply"};
constexpr std::size_t events_keep = 1000;
constexpr std::size_t max_size = std::size_t{64} << 20;

template <typename E, std::size_t N>
E word(const YAML::Node& map, const char* key, const std::array<const char*, N>& names) {
    const auto v = detail::required<std::string>(map, key);
    const auto it = std::ranges::find(names, v, [](const char* n) { return std::string_view{n}; });
    if (it == names.end()) {
        fail(map[key], std::format("unknown word '{}' for '{}'", v, key));
    }
    return static_cast<E>(it - names.begin());
}

bool allowed(RuleEvent on, RuleAction action) {
    using enum RuleAction;
    if (action == note || action == disconnect) {
        return true;
    }
    switch (on) {
        case RuleEvent::connect: return false;
        case RuleEvent::enq:
        case RuleEvent::frame: return action == ignore || action == nak || action == delay;
        case RuleEvent::message:
        case RuleEvent::query: return action == ignore || action == delay || action == reply;
        case RuleEvent::send: return action == ignore || action == delay;
        case RuleEvent::send_frame:
            return action == ignore || action == delay || action == corrupt || action == oversize ||
                   action == abort;
    }
    return false;
}

milliseconds duration(const YAML::Node& map, const char* key) {
    const auto d = sim::parse_duration(get<std::string>(map, key, "0ms"));
    if (!d || d->count() < 0) {
        fail(map[key], std::format("'{}' is a duration such as 500ms or 3s", key));
    }
    return *d;
}

std::size_t count(const YAML::Node& n, std::string_view what, std::size_t least) {
    try {
        const auto v = n.as<std::int64_t>();
        if (std::cmp_greater_equal(v, least)) {
            return static_cast<std::size_t>(v);
        }
    } catch (const YAML::Exception&) {  // NOLINT(bugprone-empty-catch): reported below
    }
    fail(n, std::format("'{}' is a whole number from {}", what, least));
}

std::size_t count(const YAML::Node& map, const char* key, std::size_t least, std::size_t fallback) {
    return map[key] ? count(map[key], key, least) : fallback;
}

// records or file, and size: comment records before the L record until the
// message has at least that many bytes. It stays a correct message.
std::vector<std::string> message_of(const YAML::Node& map, const std::filesystem::path& base_dir) {
    std::vector<std::string> records;
    if (map["records"] && map["file"]) {
        fail(map, "either 'records' or 'file'");
    }
    if (map["file"]) {
        auto r = sim::read_records(base_dir / get<std::string>(map, "file", ""));
        if (!r) {
            fail(map["file"], r.error());
        }
        records = std::move(*r);
    } else {
        records = get<std::vector<std::string>>(map, "records", {});
    }
    const auto size = count(map, "size", 1, 0);
    if (size > max_size) {
        fail(map["size"], "'size' is at most 64 MiB");
    }
    if (size > 0) {
        if (records.empty() || !records.back().starts_with('L')) {
            fail(map["size"], "'size' needs records that end with an L record");
        }
        std::size_t total = 0;
        for (const auto& r : records) {
            total += r.size() + 1;
        }
        const auto last = std::move(records.back());
        records.pop_back();
        for (std::size_t n = 1; total < size; ++n) {
            records.push_back(std::format("C|{}|I|{}|G", n, std::string(200, 'x')));
            total += records.back().size() + 1;
        }
        records.push_back(last);
    }
    return records;
}

Rule parse_rule(const YAML::Node& n, std::size_t index, const std::filesystem::path& base_dir) {
    only_keys(n, "a rule",
              {"id", "on", "do", "link", "where", "frame", "nth", "first", "every", "for", "size",
               "records", "file", "times"});
    Rule r;
    r.id = get<std::string>(n, "id", std::format("rule {}", index + 1));
    r.on = word<RuleEvent>(n, "on", event_names);
    r.action = n["do"] ? word<RuleAction>(n, "do", action_names) : RuleAction::note;
    if (!allowed(r.on, r.action)) {
        fail(n["do"],
             std::format("'{}' cannot be done on '{}'", to_string(r.action), to_string(r.on)));
    }
    r.link = get<std::string>(n, "link", "");
    const bool with_message =
        r.on == RuleEvent::message || r.on == RuleEvent::query || r.on == RuleEvent::send;
    if (n["where"]) {
        if (!with_message) {
            fail(n["where"], "'where' needs a whole message: on message, query or send");
        }
        const auto list = n["where"].IsSequence() ? get<std::vector<std::string>>(n, "where", {})
                                                  : std::vector{get<std::string>(n, "where", "")};
        for (const auto& text : list) {
            auto e = watch::parse(text);
            if (!e) {
                fail(n["where"], e.error());
            }
            r.where.push_back(std::move(*e));
        }
    }
    if (n["frame"]) {
        if (r.on != RuleEvent::frame && r.on != RuleEvent::send_frame) {
            fail(n["frame"], "'frame' belongs to on: frame or send_frame");
        }
        r.frame = count(n["frame"], "frame", 1);
    }
    if ((n["nth"] ? 1 : 0) + (n["first"] ? 1 : 0) + (n["every"] ? 1 : 0) > 1) {
        fail(n, "only one of 'nth', 'first' and 'every'");
    }
    if (n["nth"] && n["nth"].IsSequence()) {
        for (const auto& e : n["nth"]) {
            r.nth.push_back(count(e, "nth", 1));
        }
    } else if (n["nth"]) {
        r.nth.push_back(count(n["nth"], "nth", 1));
    }
    std::ranges::sort(r.nth);
    r.nth.erase(std::ranges::unique(r.nth).begin(), r.nth.end());
    r.first = count(n, "first", 1, 0);
    r.every = count(n, "every", 1, 0);
    r.delay = duration(n, "for");
    if (r.action == RuleAction::delay && r.delay.count() == 0) {
        fail(n, "'delay' needs 'for', such as for: 5s");
    }
    if (n["for"] && r.action != RuleAction::delay && r.action != RuleAction::reply) {
        fail(n["for"], "'for' belongs to do: delay or reply");
    }
    if (r.action == RuleAction::oversize) {
        r.size = count(n, "size", 241, 1000);
        if (r.size > max_size) {
            fail(n["size"], "'size' is at most 64 MiB");
        }
    } else if (r.action == RuleAction::reply) {
        r.records = message_of(n, base_dir);
        if (r.records.empty()) {
            fail(n, "'reply' needs 'records' or 'file'");
        }
    } else if (n["size"] || n["records"] || n["file"]) {
        fail(n, "'records', 'file' and 'size' belong to do: reply ('size' also to oversize)");
    }
    // Without 'times': all the events the rule names, or at least one.
    r.min_times = !r.nth.empty() ? r.nth.size() : std::max<std::size_t>(r.first, 1);
    if (const auto t = n["times"]; t && t.IsMap()) {
        only_keys(t, "'times'", {"min", "max"});
        r.min_times = count(t, "min", 0, 0);
        if (t["max"]) {
            r.max_times = count(t["max"], "max", r.min_times);
        }
    } else if (t) {
        r.min_times = count(t, "times", 0);
        r.max_times = r.min_times;
    }
    return r;
}

std::string times_text(const Rule& r) {
    if (!r.max_times) {
        return std::format("at least {}", r.min_times);
    }
    return *r.max_times == r.min_times ? std::format("{}", r.min_times)
                                       : std::format("{} to {}", r.min_times, *r.max_times);
}

bool holds(const Rule& r, const lis02::Message& m) {
    return std::ranges::all_of(r.where, [&m](const watch::Expression& e) {
        return std::ranges::any_of(m.records, [&](const lis02::Record& rec) {
            return watch::matches(e, rec, m.delimiters);
        });
    });
}

bool its_turn(const Rule& r, std::size_t seen) {
    if (!r.nth.empty()) {
        return std::ranges::contains(r.nth, seen);
    }
    if (r.first != 0) {
        return seen <= r.first;
    }
    return r.every == 0 || seen % r.every == 0;
}

}  // namespace

std::string_view to_string(RuleEvent e) noexcept {
    return event_names.at(static_cast<std::size_t>(e));
}
std::string_view to_string(RuleAction a) noexcept {
    return action_names.at(static_cast<std::size_t>(a));
}

std::expected<RuleScenario, std::string> parse_rule_scenario(
    std::string_view yaml, const std::filesystem::path& base_dir) {
    try {
        const auto root = YAML::Load(std::string{yaml});
        only_keys(root, "the scenario", {"lisbench", "name", "description", "start", "rules"});
        if (get<std::string>(root, "lisbench", "") != "rules/1") {
            fail(root, "'lisbench: rules/1' is missing");
        }
        RuleScenario s;
        s.name = detail::required<std::string>(root, "name");
        s.description = get<std::string>(root, "description", "");
        if (const auto n = root["start"]) {
            only_keys(n, "'start'", {"after", "link", "send", "records", "file", "size"});
            StartAction a{.after = duration(n, "after"), .link = get<std::string>(n, "link", "")};
            a.records = message_of(n, base_dir);
            if (n["send"]) {
                if (get<std::string>(n, "send", "") != "orders") {
                    fail(n["send"], "'send' is 'orders'; other messages as 'records' or 'file'");
                }
                a.orders = true;
            }
            if (a.orders == !a.records.empty()) {
                fail(n, "'start' needs either 'send: orders' or 'records' or 'file'");
            }
            s.start = std::move(a);
        }
        if (const auto rules = root["rules"]) {
            if (!rules.IsSequence()) {
                fail(rules, "'rules' must be a list");
            }
            for (std::size_t i = 0; i < rules.size(); ++i) {
                auto r = parse_rule(rules[i], i, base_dir);
                if (std::ranges::contains(s.rules, r.id, &Rule::id)) {
                    fail(rules[i], std::format("two rules with the id '{}'", r.id));
                }
                s.rules.push_back(std::move(r));
            }
        }
        if (s.rules.empty() && !s.start) {
            fail(root, "a scenario needs 'rules' or 'start'");
        }
        return s;
    } catch (const std::exception& e) {  // FileError and the YAML parser's own
        return std::unexpected(std::string{e.what()});
    }
}

RuleEngine::RuleEngine(RuleScenario scenario)
    : scenario_{std::move(scenario)}, counts_(scenario_.rules.size()) {}

const Rule* RuleEngine::match(const RuleInput& in) {
    const Rule* acts = nullptr;
    for (std::size_t i = 0; i < scenario_.rules.size(); ++i) {
        const auto& r = scenario_.rules[i];
        if (r.on != in.on || (!r.link.empty() && r.link != in.link) ||
            (r.frame && *r.frame != in.frame) ||
            (!r.where.empty() && (in.message == nullptr || !holds(r, *in.message)))) {
            continue;
        }
        auto& c = counts_[i];
        ++c.seen;
        const bool note = r.action == RuleAction::note;
        if (!its_turn(r, c.seen) || (!note && acts != nullptr)) {
            continue;
        }
        ++c.acted;
        event(r.id, std::format("{} {}{}: {}", to_string(r.on), c.seen,
                                in.frame != 0 ? std::format(" (frame {})", in.frame) : "",
                                to_string(r.action)));
        if (!note) {
            acts = &r;
        }
    }
    return acts;
}

void RuleEngine::start_result(bool ok, std::string text) {
    start_state_ = ok ? "sent" : "failed";
    start_text_ = text;
    event("start", std::move(text));
}

void RuleEngine::event(std::string_view rule, std::string text) {
    if (events_.size() < events_keep) {  // the counters go on
        const auto now = std::chrono::floor<milliseconds>(std::chrono::system_clock::now());
        events_.push_back(
            {{"t", std::format("{:%FT%TZ}", now)}, {"rule", rule}, {"text", std::move(text)}});
    }
}

json RuleEngine::report() const {
    bool done = !scenario_.start || start_state_ != "waiting";
    bool ok = !scenario_.start || start_state_ == "sent";
    json rules = json::array();
    for (std::size_t i = 0; i < counts_.size(); ++i) {
        const auto& r = scenario_.rules[i];
        const auto& c = counts_[i];
        const bool enough = c.acted >= r.min_times;
        const bool good = enough && (!r.max_times || c.acted <= *r.max_times);
        done = done && enough;
        ok = ok && good;
        rules.push_back({{"id", r.id},
                         {"on", to_string(r.on)},
                         {"do", to_string(r.action)},
                         {"seen", c.seen},
                         {"acted", c.acted},
                         {"expected", times_text(r)},
                         {"ok", good}});
    }
    json start = nullptr;
    if (scenario_.start) {
        start = {{"state", start_state_}, {"text", start_text_}};
    }
    return {{"scenario", scenario_.name},
            {"mode", scenario_.start ? "active" : "passive"},
            {"done", done},
            {"ok", done && ok},
            {"start", std::move(start)},
            {"rules", std::move(rules)},
            {"events", events_}};
}

}  // namespace lisbench::session
