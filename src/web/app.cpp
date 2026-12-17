#include "lisbench/web/app.hpp"

#include <asio/experimental/awaitable_operators.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <optional>

#include "lisbench/conform/tester.hpp"
#include "lisbench/io/faults.hpp"
#include "lisbench/io/ports.hpp"
#include "lisbench/io/relay.hpp"
#include "lisbench/lis02_records.hpp"
#include "lisbench/monitor/capture.hpp"
#include "lisbench/monitor/monitor.hpp"
#include "lisbench/printable.hpp"
#include "lisbench/session/manager.hpp"
#include "lisbench/sim/profile.hpp"
#include "lisbench/sim/runner.hpp"
#include "lisbench/sim/scenario.hpp"

namespace lisbench::web {

namespace fs = std::filesystem;
using nlohmann::json;
using namespace asio::experimental::awaitable_operators;

namespace {

constexpr auto use_tuple = asio::as_tuple(asio::use_awaitable);
constexpr std::size_t max_capture_events = 50'000;
constexpr int max_wait_s = 60;  // long poll: ?wait=S

std::string clock_text(std::chrono::system_clock::time_point t) {
    return std::format("{:%T}", std::chrono::floor<std::chrono::milliseconds>(t));
}

// A request body field, with a readable error when it has the wrong type.
template <typename T>
T field(const json& body, const char* name, T fallback) {
    if (!body.contains(name) || body[name].is_null()) {
        return fallback;
    }
    try {
        return body[name].get<T>();
    } catch (const json::exception&) {
        throw std::invalid_argument(std::format("'{}' has the wrong type", name));
    }
}

asio::awaitable<io::Stream> open(io::Endpoint e) {
    if (const auto* tcp = std::get_if<io::Tcp>(&e); tcp != nullptr && tcp->listen) {
        auto acceptor = io::make_acceptor(co_await asio::this_coro::executor, *tcp);
        co_return co_await io::accept(acceptor);
    }
    co_return co_await io::connect(e);
}

// A task that can be stopped from the browser: the work races a timer that
// stop() cancels.
struct Task {
    explicit Task(const asio::any_io_executor& ex) : stop_timer{ex} {}
    bool running{false};
    bool stop_requested{false};
    asio::steady_timer stop_timer;
    json info = json::object();

    asio::awaitable<void> until_stopped() {
        if (stop_requested) {
            co_return;
        }
        stop_timer.expires_at(asio::steady_timer::time_point::max());
        (void)co_await stop_timer.async_wait(use_tuple);
    }
    void begin(json what) {
        running = true;
        stop_requested = false;
        info = std::move(what);
    }
    void stop() {
        stop_requested = true;
        stop_timer.cancel();
    }
    [[nodiscard]] json state() const {
        auto j = info;
        j["running"] = running;
        return j;
    }
};

json event_json(const monitor::Event& e, const monitor::Options& o) {
    auto lines = monitor::format(e, o, {.verbose = true, .decode = true});
    return {{"t", clock_text(e.at)},
            {"from", o.labels.at(e.from == io::Side::a ? 0 : 1)},
            {"kind", monitor::to_string(e.kind)},
            {"lines", std::move(lines)}};
}

}  // namespace

namespace {

std::string_view kind_of(std::string_view name) {
    if (name.ends_with(".jsonl")) {
        return "capture";
    }
    return name.ends_with(".astm") ? "message" : "scenario";
}

}  // namespace

bool valid_file_name(std::string_view name, std::initializer_list<std::string_view> extensions) {
    if (name.empty() || name.size() > 128 || name.front() == '.') {
        return false;
    }
    const bool chars_ok = std::ranges::all_of(name, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '_' || c == '-';
    });
    return chars_ok && std::ranges::any_of(extensions, [&](std::string_view ext) {
               return name.size() > ext.size() && name.ends_with(ext);
           });
}

struct App::State {
    State(Server& s, AppOptions o)
        : server{s},
          options{std::move(o)},
          executor{s.executor()},
          monitor_task{executor},
          sim_task{executor},
          conform_task{executor},
          changes{executor} {
        changes.expires_at(asio::steady_timer::time_point::max());
        if (!options.data_dir.empty()) {
            sessions = std::make_unique<session::Manager>(
                executor,
                session::ManagerOptions{.data_dir = options.data_dir,
                                        .profile_search = options.profile_search},
                [this](std::string_view name, std::string_view kind, const json& data) {
                    changes.cancel();  // wakes the long polls; they look again
                    publish("session", {{"name", name}, {"kind", kind}, {"data", data}});
                });
        }
    }

    Server& server;
    AppOptions options;
    asio::any_io_executor executor;
    Task monitor_task;
    Task sim_task;
    Task conform_task;
    asio::steady_timer changes;  // cancelled on every session event
    json last_result = nullptr;
    std::unique_ptr<session::Manager> sessions;

    void publish(std::string_view event, const json& data) const {
        server.publish(event, data.dump());
    }
    void publish_status() const { publish("status", status()); }
    void problem(std::string_view source, std::string_view text) const {
        publish("problem", {{"source", source}, {"text", text}});
    }
    [[nodiscard]] json status() const {
        return {{"version", options.version},
                {"data_dir", options.data_dir.string()},
                {"monitor", monitor_task.state()},
                {"sim", sim_task.state()},
                {"conform", conform_task.state()}};
    }

    [[nodiscard]] fs::path data_file(const std::string& name,
                                     std::initializer_list<std::string_view> extensions) const {
        if (options.data_dir.empty()) {
            throw std::invalid_argument("no data directory (start with --captures DIR)");
        }
        if (!valid_file_name(name, extensions)) {
            throw std::invalid_argument(std::format("'{}' is not a valid file name", name));
        }
        return options.data_dir / name;
    }

    [[nodiscard]] monitor::Options monitor_options(const json& body) const {
        monitor::Options o;
        const auto labels = field<std::vector<std::string>>(body, "labels", {"A", "B"});
        if (labels.size() != 2) {
            throw std::invalid_argument("labels needs two names");
        }
        o.labels = {labels[0], labels[1]};
        // A capture file does not say how it was carried; the live monitor
        // takes it from the endpoints instead.
        const auto low_level = low_level_from(field<std::string>(body, "low_level", "lis01-a2"));
        if (!low_level) {
            throw std::invalid_argument("low_level is lis01-a2, none or mllp");
        }
        o.low_level = {*low_level, *low_level};
        for (const auto& w : field<std::vector<std::string>>(body, "watches", {})) {
            if (w.empty()) {
                continue;
            }
            auto parsed = watch::parse(w);
            if (!parsed) {
                throw std::invalid_argument(parsed.error());
            }
            o.watches.push_back(std::move(*parsed));
        }
        if (const auto profile = field<std::string>(body, "profile", ""); !profile.empty()) {
            const auto p = sim::load_profile(profile, options.profile_search);
            if (!p) {
                throw std::invalid_argument(p.error());
            }
            o.text = p->text;
            o.max_text = p->max_text.value_or(o.max_text);
        }
        return o;
    }

    // --- monitor ----------------------------------------------------------

    Response monitor_start(const json& body) {
        if (monitor_task.running) {
            return error(409, "the monitor is already running");
        }
        const auto a = io::parse_endpoint(field<std::string>(body, "a", ""));
        const auto tap = field<bool>(body, "tap", false);
        const auto b = io::parse_endpoint(field<std::string>(body, "b", ""));
        if (!a || !b) {
            return error(400, !a ? a.error() : b.error());
        }
        auto o = monitor_options(body);
        o.low_level = {io::low_level_of(*a), io::low_level_of(*b)};
        if (o.low_level[0] != o.low_level[1]) {
            return error(400,
                         "A and B use different low-level protocols; a monitor passes "
                         "bytes on unchanged");
        }
        std::optional<fs::path> save;
        if (const auto name = field<std::string>(body, "save", ""); !name.empty()) {
            save = data_file(name.ends_with(".jsonl") ? name : name + ".jsonl", {".jsonl"});
        }
        monitor_task.begin({{"a", io::to_string(*a)},
                            {"b", io::to_string(*b)},
                            {"tap", tap},
                            {"save", save ? save->filename().string() : ""}});
        publish_status();
        asio::co_spawn(executor, run_monitor(*a, *b, std::move(o), tap, save), asio::detached);
        return json_response(R"({"started":true})");
    }

    asio::awaitable<void> run_monitor(io::Endpoint a, io::Endpoint b, monitor::Options o, bool tap,
                                      std::optional<fs::path> save_to) {
        monitor::Monitor mon{o};
        std::optional<std::ofstream> save;
        if (save_to) {
            save.emplace(*save_to, std::ios::app);
        }
        const auto handlers = io::RelayHandlers{
            .on_data =
                [&](io::Side from, std::chrono::system_clock::time_point at, bytes_view data) {
                    if (save) {
                        *save << monitor::to_capture_line({.at = at,
                                                           .from = from,
                                                           .data = bytes(data.begin(), data.end())})
                              << '\n'
                              << std::flush;
                    }
                    for (const auto& e : mon.feed(from, at, data)) {
                        publish("monitor", event_json(e, o));
                    }
                },
            .on_closed =
                [&](io::Side side, const std::string& reason) {
                    // The end of a connection is news, not a fault.
                    publish(
                        "monitor-info",
                        {{"text", std::format("{} closed: {}",
                                              o.labels.at(side == io::Side::a ? 0 : 1), reason)}});
                },
        };
        // Awaited below, inside this frame, so the references stay valid.
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
        const auto work = [&]() -> asio::awaitable<void> {
            auto sa = co_await open(a);
            publish("monitor-info", {{"text", std::format("{} connected", o.labels[0])}});
            auto sb = co_await open(b);
            publish("monitor-info", {{"text", std::format("{} connected", o.labels[1])}});
            co_await io::relay(std::move(sa), std::move(sb), handlers, !tap);
        };
        try {
            co_await (work() || monitor_task.until_stopped());
        } catch (const std::exception& e) {
            problem("monitor", e.what());
        }
        for (const auto& e : mon.finish(std::chrono::system_clock::now())) {
            publish("monitor", event_json(e, o));
        }
        publish("summary", {{"source", "monitor"}, {"lines", monitor::summary(mon)}});
        monitor_task.running = false;
        publish_status();
    }

    // --- captures and files ------------------------------------------------

    [[nodiscard]] json files() const {
        json list = json::array();
        if (options.data_dir.empty()) {
            return list;
        }
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator{options.data_dir, ec}) {
            const auto name = entry.path().filename().string();
            if (!entry.is_regular_file() || !valid_file_name(name, {".jsonl", ".astm", ".yaml"})) {
                continue;
            }
            list.push_back({{"name", name}, {"size", entry.file_size()}, {"kind", kind_of(name)}});
        }
        // json's iterators do not model the ranges concepts, so no ranges::sort.
        // NOLINTNEXTLINE(modernize-use-ranges)
        std::sort(list.begin(), list.end(), [](const json& x, const json& y) {
            return x["name"].get<std::string>() < y["name"].get<std::string>();
        });
        return list;
    }

    [[nodiscard]] json capture(const std::string& name, const json& body) const {
        const auto path = data_file(name, {".jsonl"});
        std::ifstream in(path);
        if (!in) {
            throw std::invalid_argument(std::format("cannot open {}", name));
        }
        const auto o = monitor_options(body);
        monitor::Monitor mon{o};
        json events = json::array();
        std::string line;
        std::size_t number = 0;
        auto last = std::chrono::system_clock::time_point{};
        bool truncated = false;
        while (std::getline(in, line)) {
            ++number;
            if (line.empty()) {
                continue;
            }
            const auto c = monitor::parse_capture_line(line);
            if (!c) {
                throw std::invalid_argument(std::format("{}:{}: {}", name, number, c.error()));
            }
            last = c->at;
            if (!c->mark.empty()) {
                events.push_back({{"t", clock_text(c->at)},
                                  {"from", ""},
                                  {"kind", "mark"},
                                  {"lines", {std::format("--- mark: {}", c->mark)}}});
                continue;
            }
            for (const auto& e : mon.feed(c->from, c->at, c->data)) {
                if (events.size() >= max_capture_events) {
                    truncated = true;
                    break;
                }
                events.push_back(event_json(e, o));
            }
        }
        for (const auto& e : mon.finish(last)) {
            events.push_back(event_json(e, o));
        }
        return {{"name", name},
                {"events", std::move(events)},
                {"truncated", truncated},
                {"summary", monitor::summary(mon)}};
    }

    // --- conformance --------------------------------------------------------

    Response conform_start(const json& body) {
        if (conform_task.running) {
            return error(409, "a conformance test is already running");
        }
        const auto iut = field<std::string>(body, "iut", "computer");
        if (iut != "computer" && iut != "instrument") {
            return error(400, "iut is computer or instrument");
        }
        const auto endpoint = io::parse_endpoint(field<std::string>(body, "endpoint", ""));
        if (!endpoint) {
            return error(400, endpoint.error());
        }
        if (io::low_level_of(*endpoint) != LowLevel::lis01_a2) {
            return error(400, "the conformance test checks LIS01-A2 rules: drop low-level=");
        }
        conform::Options o{
            .iut = iut == "instrument" ? conform::Iut::instrument : conform::Iut::computer,
            .timing =
                field<bool>(body, "fast", false) ? lis01::fast_test_timing() : lis01::Timing{},
            .only = field<std::vector<std::string>>(body, "only", {}),
            .wait_for_iut = std::chrono::seconds{field<int>(body, "wait", 60)},
            .honours_receiver_interrupt = std::nullopt};
        for (const auto& id : o.only) {
            if (conform::find(id) == nullptr) {
                return error(400, std::format("unknown test case '{}'", id));
            }
        }
        std::string pics = "none";
        if (const auto profile = field<std::string>(body, "profile", ""); !profile.empty()) {
            const auto p = sim::load_profile(profile, options.profile_search);
            if (!p) {
                return error(400, p.error());
            }
            sim::apply(*p, o.timing);
            o.honours_receiver_interrupt = p->honours_receiver_interrupt;
            pics = p->id;
        }
        conform_task.begin({{"iut", iut}, {"endpoint", io::to_string(*endpoint)}, {"pics", pics}});
        publish_status();
        asio::co_spawn(executor, run_conform(*endpoint, std::move(o)), asio::detached);
        return json_response(R"({"started":true})");
    }

    asio::awaitable<void> run_conform(io::Endpoint endpoint, conform::Options o) {
        std::vector<conform::Result> results;
        // Awaited below, inside this frame, so the references stay valid.
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
        const auto work = [&]() -> asio::awaitable<void> {
            auto stream = co_await open(endpoint);
            results = co_await conform::run(std::move(stream), o, [this](std::string_view line) {
                publish("conform",
                        {{"line", std::format("{} {}", clock_text(std::chrono::system_clock::now()),
                                              line)}});
            });
        };
        try {
            co_await (work() || conform_task.until_stopped());
        } catch (const std::exception& e) {
            problem("conform", e.what());
        }
        json list = json::array();
        for (const auto& r : results) {
            const auto* tc = conform::find(r.id);
            list.push_back(
                {{"id", r.id},
                 {"purpose", tc != nullptr ? tc->purpose : ""},
                 {"level", tc != nullptr ? conform::to_string(tc->level) : ""},
                 {"verdict", conform::to_string(r.verdict)},
                 {"detail", r.detail},
                 {"measured_ms", r.measured ? json(r.measured->count()) : json(nullptr)}});
        }
        const auto lines = conform::report(results);
        last_result = {{"setup", conform_task.info},
                       {"results", std::move(list)},
                       {"summary", lines.empty() ? "" : lines.back()},
                       {"stopped", conform_task.stop_requested}};
        publish("result", last_result);
        conform_task.running = false;
        publish_status();
    }

    // --- simulator -----------------------------------------------------------

    Response sim_start(const json& body) {
        if (sim_task.running) {
            return error(409, "the simulator is already running");
        }
        sim::Scenario s;
        if (const auto name = field<std::string>(body, "scenario", ""); !name.empty()) {
            auto loaded = sim::load_scenario(data_file(name, {".yaml"}));
            if (!loaded) {
                return error(400, loaded.error());
            }
            s = std::move(*loaded);
        } else {
            const auto role = field<std::string>(body, "role", "computer");
            if (role != "computer" && role != "instrument") {
                return error(400, "role is computer or instrument");
            }
            const auto endpoint = io::parse_endpoint(field<std::string>(body, "endpoint", ""));
            if (!endpoint) {
                return error(400, endpoint.error());
            }
            s.name = "web";
            s.role = role == "instrument" ? lis01::Role::instrument : lis01::Role::computer;
            s.endpoint = *endpoint;
            s.serve = field<bool>(body, "serve", false);
            for (const auto& file : field<std::vector<std::string>>(body, "send", {})) {
                auto records = sim::read_records(data_file(file, {".astm"}));
                if (!records) {
                    return error(400, records.error());
                }
                s.steps.emplace_back(sim::SendStep{.records = std::move(*records), .source = file});
            }
            if (const auto answer = field<std::string>(body, "answer", ""); !answer.empty()) {
                auto records = sim::read_records(data_file(answer, {".astm"}));
                if (!records) {
                    return error(400, records.error());
                }
                s.answer_queries = std::move(*records);
            }
        }
        for (const auto& spec : field<std::vector<std::string>>(body, "faults", {})) {
            auto f = io::parse_fault(spec);
            if (!f) {
                return error(400, f.error());
            }
            s.faults.push_back(*f);
        }
        if (field<bool>(body, "fast", false)) {
            const auto winner = s.timing.contention_winner;
            s.timing = lis01::fast_test_timing();
            s.timing.contention_winner = winner;
        }
        sim_task.begin({{"name", s.name},
                        {"role", s.role == lis01::Role::computer ? "computer" : "instrument"},
                        {"endpoint", io::to_string(s.endpoint)}});
        publish_status();
        asio::co_spawn(executor, run_sim(std::move(s)), asio::detached);
        return json_response(R"({"started":true})");
    }

    asio::awaitable<void> run_sim(sim::Scenario s) {
        sim::Observers obs;
        const auto log = [this](std::string text, std::vector<std::string> lines = {}) {
            publish("sim", {{"t", clock_text(std::chrono::system_clock::now())},
                            {"text", std::move(text)},
                            {"lines", std::move(lines)}});
        };
        obs.on_info = [log](const std::string& text) { log(text); };
        obs.on_step = [log](const sim::StepReport& r) {
            log(std::format("step {} {}: {}", r.index + 1, r.ok ? "ok" : "FAILED", r.text));
        };
        obs.session.on_warning = [log](const std::string& text) { log("warning: " + text); };
        obs.session.on_transfer = [log](const io::Transfer& t) {
            std::vector<std::string> lines;
            lines.reserve(t.records.size());
            for (const auto& r : t.records) {
                lines.push_back(printable(r));
            }
            log(std::format("received {} records{}", t.records.size(),
                            t.complete ? "" : " (INCOMPLETE: " + t.reason + ")"),
                std::move(lines));
        };
        try {
            // Awaited below, inside this frame, so the references stay valid.
            // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
            const auto work = [&]() -> asio::awaitable<void> {
                const auto report = co_await sim::run(std::move(s), obs);
                log(std::format("finished: {}", report.ok ? "ok" : "with failed steps"));
            };
            co_await (work() || sim_task.until_stopped());
        } catch (const std::exception& e) {
            problem("sim", e.what());
        }
        sim_task.running = false;
        publish_status();
    }

    // --- routes ---------------------------------------------------------------

    [[nodiscard]] session::Manager& manager() const {
        if (!sessions) {
            throw std::invalid_argument("no data directory (start with --captures DIR)");
        }
        return *sessions;
    }

    static Response result(const std::expected<void, std::string>& r) {
        return r ? json_response(R"({"ok":true})") : error(400, r.error());
    }

    static std::string text(const json& body, const char* key) {
        return field<std::string>(body, key, "");
    }

    static std::string query(const Request& r, const char* key) {
        const auto it = r.query.find(key);
        return it == r.query.end() ? std::string{} : it->second;
    }

    static std::chrono::steady_clock::time_point deadline(const Request& r) {
        int s = 0;
        if (const auto w = query(r, "wait"); !w.empty()) {
            try {
                s = std::stoi(w);
            } catch (const std::exception&) {
                throw std::invalid_argument("'wait' is a number of seconds");
            }
        }
        return std::chrono::steady_clock::now() +
               std::chrono::seconds{std::clamp(s, 0, max_wait_s)};
    }

    // Answers as soon as `ready` says the answer is there, or at the deadline
    // with what there is: woken by every session event, no polling.
    asio::awaitable<Response> long_poll(std::chrono::steady_clock::time_point until,
                                        std::function<std::expected<json, std::string>()> look,
                                        std::function<bool(const json&)> ready) {
        while (true) {
            auto j = look();
            if (!j) {
                co_return error(400, j.error());
            }
            if (ready(*j) || std::chrono::steady_clock::now() >= until) {
                co_return json_response(j->dump());
            }
            asio::steady_timer t{executor, until};
            (void)co_await (changes.async_wait(use_tuple) || t.async_wait(use_tuple));
        }
    }

    // Sessions (docs/spec/features.md, section 9).
    void install_sessions(
        const std::function<void(std::string, std::function<Response(const json&)>)>& post,
        const std::function<void(std::string, std::function<Response(const Request&)>)>& get) {
        get("/api/sessions", [this](const Request&) {
            json list = json::array();
            for (const auto& s : manager().list()) {
                list.push_back(session::to_json(s));
            }
            return json_response(list.dump());
        });
        get("/api/session", [this](const Request& r) {
            const auto name = r.query.contains("name") ? r.query.at("name") : "";
            auto d = manager().details(name);
            return d ? json_response(d->dump()) : error(400, d.error());
        });
        post("/api/session/save", [this](const json& b) {
            // The form's JSON is a session file (JSON is YAML) and is checked like one.
            auto c = session::parse_session(b.value("config", json::object()).dump());
            if (!c) {
                return error(400, c.error());
            }
            return result(manager().save(*c));
        });
        post("/api/session/delete",
             [this](const json& b) { return result(manager().remove(text(b, "name"))); });
        post("/api/session/start",
             [this](const json& b) { return result(manager().start(text(b, "name"))); });
        post("/api/session/stop", [this](const json& b) {
            manager().stop(text(b, "name"));
            return json_response(R"({"ok":true})");
        });
        post("/api/session/reset", [this](const json& b) {
            const auto name = text(b, "name");
            if (auto r = manager().reset(
                    name, {.drop_connections = field<bool>(b, "drop_connections", false)});
                !r) {
                return error(400, r.error());
            }
            return json_response(
                json{{"ok", true}, {"reset_epoch", manager().reset_epoch(name)}}.dump());
        });
        // Rule-based scenarios. The session is reset first, so that a test
        // starts from a known state; "reset": false keeps its state.
        post("/api/session/scenario", [this](const json& b) {
            const auto name = text(b, "name");
            const auto dir = options.data_dir / "scenarios";
            std::string yaml;
            if (b.contains("file")) {
                const auto file = text(b, "file");
                if (!valid_file_name(file, {".yaml", ".json"})) {
                    return error(400, "'file' is the name of a .yaml or .json file in scenarios/");
                }
                std::ifstream in(dir / file);
                if (!in) {
                    return error(400, std::format("no scenario file {}", file));
                }
                yaml.assign(std::istreambuf_iterator<char>{in}, {});
            } else if (b.contains("scenario")) {
                yaml = b["scenario"].is_string() ? b["scenario"].get<std::string>()
                                                 : b["scenario"].dump();
            } else {
                return error(400, "give 'file' or 'scenario'");
            }
            auto s = session::parse_rule_scenario(yaml, dir);
            if (!s) {
                return error(400, s.error());
            }
            if (!manager().running(name)) {
                return error(400, std::format("start session {} first", name));
            }
            if (field<bool>(b, "reset", true)) {
                if (auto r = manager().reset(
                        name, {.drop_connections = field<bool>(b, "drop_connections", false)});
                    !r) {
                    return error(400, r.error());
                }
            }
            if (auto r = manager().activate(name, std::move(*s)); !r) {
                return error(400, r.error());
            }
            return json_response(manager().scenario_report(name)->dump());
        });
        post("/api/session/scenario/stop", [this](const json& b) {
            const auto name = text(b, "name");
            if (auto r = manager().deactivate(name); !r) {
                return error(400, r.error());
            }
            return json_response(manager().scenario_report(name)->dump());
        });
        get_async("/api/session/scenario", [this](const Request& r) {
            const auto name = query(r, "name");
            return long_poll(
                deadline(r), [this, name] { return manager().scenario_report(name); },
                [](const json& j) { return j.value("done", false); });
        });
        get_async("/api/session/messages", [this](const Request& r) {
            const auto name = query(r, "name");
            session::MessageFilter f{.dir = query(r, "dir"), .link = query(r, "link")};
            if (const auto since = query(r, "since"); !since.empty()) {
                try {
                    f.since = std::stoull(since);
                } catch (const std::exception&) {
                    throw std::invalid_argument("'since' is a sequence number");
                }
            }
            return long_poll(
                deadline(r), [this, name, f] { return manager().messages(name, f); },
                [](const json& j) { return !j["messages"].empty(); });
        });
        const auto item_route = [this](std::string path, bool results) {
            get_async(std::move(path), [this, results](const Request& r) {
                const auto name = query(r, "name");
                const session::ItemFilter f{.specimen = query(r, "specimen"),
                                            .test = query(r, "test"),
                                            .with_result = results};
                return long_poll(
                    deadline(r), [this, name, f] { return manager().items(name, f); },
                    [](const json& j) { return !j["items"].empty(); });
            });
        };
        item_route("/api/session/results", true);
        item_route("/api/session/orders", false);
        get("/api/catalog", [this](const Request&) {
            return json_response(session::catalog_json(manager().catalog()).dump());
        });
        post("/api/catalog/save", [this](const json& b) {
            auto c = session::parse_catalog(b.dump());
            if (!c) {
                return error(400, c.error());
            }
            return result(manager().save_catalog(std::move(*c)));
        });
        get("/api/serial-ports", [](const Request&) {
            json list = json::array();
            for (const auto& p : io::serial_ports()) {
                list.push_back({{"path", p.path}, {"description", p.description}});
            }
            return json_response(list.dump());
        });
        get("/api/profiles", [this](const Request&) {
            json list = json::array();
            std::error_code ec;
            for (const auto& dir : options.profile_search) {
                for (const auto& e : fs::directory_iterator{dir, ec}) {
                    if (fs::exists(e.path() / "profile.yaml", ec)) {
                        list.push_back(e.path().filename().string());
                    }
                }
            }
            return json_response(list.dump());
        });
        // The LIS02-A2 record table, for the knowledge page.
        get("/api/lis02/records", [](const Request&) {
            json list = json::array();
            for (const auto t :
                 {lis02::RecordType::header, lis02::RecordType::patient, lis02::RecordType::order,
                  lis02::RecordType::result, lis02::RecordType::comment, lis02::RecordType::query,
                  lis02::RecordType::terminator, lis02::RecordType::scientific,
                  lis02::RecordType::manufacturer}) {
                const auto& i = lis02::info(t);
                json fields = json::array();
                for (const auto f : i.fields) {
                    fields.push_back(f);
                }
                list.push_back({{"type", std::string(1, static_cast<char>(t))},
                                {"name", i.name},
                                {"fields", std::move(fields)}});
            }
            return json_response(list.dump());
        });
        // LIS order book.
        post("/api/lis/specimen", [this](const json& b) {
            session::Specimen sp{.id = text(b, "id"),
                                 .patient_id = text(b, "patient_id"),
                                 .patient_name = text(b, "patient_name")};
            const auto tests = field<std::vector<std::string>>(b, "tests", {});
            return result(manager().edit_book(text(b, "session"), [&](session::OrderBook& book) {
                if (auto r = book.add_specimen(sp); !r) {
                    return r;
                }
                for (const auto& t : tests) {
                    if (auto r = book.add_test(sp.id, t); !r) {
                        return r;
                    }
                }
                return std::expected<void, std::string>{};
            }));
        });
        post("/api/lis/specimen/delete", [this](const json& b) {
            const auto id = text(b, "id");
            return result(manager().edit_book(text(b, "session"), [&](session::OrderBook& book) {
                return book.remove_specimen(id);
            }));
        });
        post("/api/lis/test", [this](const json& b) {
            const auto specimen = text(b, "specimen");
            const auto test = text(b, "test");
            return result(manager().edit_book(text(b, "session"), [&](session::OrderBook& book) {
                return book.add_test(specimen, test);
            }));
        });
        post("/api/lis/send", [this](const json& b) {
            return result(manager().send_orders(
                text(b, "session"), field<std::vector<std::string>>(b, "specimens", {})));
        });
        post("/api/lis/cancel", [this](const json& b) {
            return result(
                manager().cancel_item(text(b, "session"), text(b, "specimen"), text(b, "test")));
        });
        post("/api/lis/test/delete", [this](const json& b) {
            const auto specimen = text(b, "specimen");
            const auto test = text(b, "test");
            return result(manager().edit_book(text(b, "session"), [&](session::OrderBook& book) {
                return book.remove_test(specimen, test);
            }));
        });
        post("/api/lis/accept", [this](const json& b) {
            const auto specimen = text(b, "specimen");
            const auto test = text(b, "test");
            return result(manager().edit_book(text(b, "session"), [&](session::OrderBook& book) {
                return book.accept_item(specimen, test);
            }));
        });
        post("/api/lis/clear", [this](const json& b) {
            return result(manager().edit_book(text(b, "session"), [](session::OrderBook& book) {
                book.clear();
                return std::expected<void, std::string>{};
            }));
        });
    }

    // Routes that wait (long poll); the handler's coroutine owns the request.
    void get_async(std::string path, std::function<asio::awaitable<Response>(const Request&)> fn) {
        server.route("GET", std::move(path),
                     // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
                     [fn = std::move(fn)](Request r) -> asio::awaitable<Response> {
                         try {
                             co_return co_await fn(r);
                         } catch (const std::invalid_argument& e) {
                             co_return error(400, e.what());
                         }
                     });
    }

    // POST routes whose handler waits (I/O); the coroutine owns the body.
    void post_async(std::string path, std::function<asio::awaitable<Response>(json)> fn) {
        server.route("POST", std::move(path),
                     // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
                     [fn = std::move(fn)](Request r) -> asio::awaitable<Response> {
                         auto body =
                             r.body.empty() ? json::object() : json::parse(r.body, nullptr, false);
                         if (body.is_discarded() || !body.is_object()) {
                             co_return error(400, "the body must be a JSON object");
                         }
                         try {
                             co_return co_await fn(std::move(body));
                         } catch (const std::invalid_argument& e) {
                             co_return error(400, e.what());
                         }
                     });
    }

    // POST /api/fetch {url, timeout_ms?, max_bytes?}: the URL fetched from this host.
    asio::awaitable<Response> fetch_url(json body) {
        if (options.fetch_allow.empty()) {
            co_return error(403, "fetching is off; start the server with --fetch-allow NETWORK");
        }
        const auto text = field<std::string>(body, "url", "");
        const auto url = parse_http_url(text);
        if (!url) {
            co_return error(400, url.error());
        }
        const auto timeout_ms = field<int>(body, "timeout_ms", 10'000);
        const auto max_bytes = field<std::int64_t>(body, "max_bytes", std::int64_t{32} << 20);
        if (timeout_ms < 1 || timeout_ms > max_wait_s * 1000 || max_bytes < 1 ||
            max_bytes > (std::int64_t{256} << 20)) {
            co_return error(400, "timeout_ms must be 1 to 60000, max_bytes 1 to 256 MiB");
        }
        const auto r = co_await fetch(*url, text, options.fetch_allow,
                                      {.timeout = std::chrono::milliseconds{timeout_ms},
                                       .max_bytes = static_cast<std::size_t>(max_bytes)});
        json out{{"url", r.url},       {"address", r.address},
                 {"status", r.status}, {"content_type", r.content_type},
                 {"bytes", r.bytes},   {"content_length", nullptr},
                 {"kind", r.kind},     {"truncated", r.truncated},
                 {"error", r.error},   {"elapsed_ms", r.elapsed.count()}};
        if (r.content_length) {
            out["content_length"] = *r.content_length;
        }
        co_return json_response(out.dump());
    }

    void install() {
        post_async("/api/fetch", [this](json b) { return fetch_url(std::move(b)); });
        const auto post = [this](std::string path, std::function<Response(const json&)> fn) {
            // The handler lives in the server's route table as long as the server.
            server.route("POST", std::move(path),
                         // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
                         [fn = std::move(fn)](Request r) -> asio::awaitable<Response> {
                             const auto body = r.body.empty() ? json::object()
                                                              : json::parse(r.body, nullptr, false);
                             if (body.is_discarded() || !body.is_object()) {
                                 co_return error(400, "the body must be a JSON object");
                             }
                             try {
                                 co_return fn(body);
                             } catch (const std::invalid_argument& e) {
                                 co_return error(400, e.what());
                             }
                         });
        };
        const auto get = [this](std::string path, std::function<Response(const Request&)> fn) {
            server.route("GET", std::move(path),
                         // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
                         [fn = std::move(fn)](Request r) -> asio::awaitable<Response> {
                             try {
                                 co_return fn(r);
                             } catch (const std::invalid_argument& e) {
                                 co_return error(400, e.what());
                             }
                         });
        };
        get("/api/health", [this](const Request&) {
            return json_response(json{{"ok", true}, {"version", options.version}}.dump());
        });
        get("/api/status", [this](const Request&) { return json_response(status().dump()); });
        get("/api/files", [this](const Request&) { return json_response(files().dump()); });
        get("/api/capture", [this](const Request& r) {
            json body = json::object();
            if (r.query.contains("watch")) {
                body["watches"] = json::array({r.query.at("watch")});
            }
            if (r.query.contains("profile")) {
                body["profile"] = r.query.at("profile");
            }
            if (r.query.contains("low_level")) {
                body["low_level"] = r.query.at("low_level");
            }
            return json_response(
                capture(r.query.contains("name") ? r.query.at("name") : "", body).dump());
        });
        get("/api/conform/result",
            [this](const Request&) { return json_response(last_result.dump()); });
        get("/api/suite", [](const Request&) {
            json list = json::array();
            for (const auto& tc : conform::suite) {
                list.push_back({{"id", tc.id},
                                {"purpose", tc.purpose},
                                {"level", conform::to_string(tc.level)}});
            }
            return json_response(list.dump());
        });
        post("/api/monitor/start", [this](const json& b) { return monitor_start(b); });
        post("/api/monitor/stop", [this](const json&) {
            monitor_task.stop();
            return json_response(R"({"stopping":true})");
        });
        post("/api/conform/start", [this](const json& b) { return conform_start(b); });
        post("/api/conform/stop", [this](const json&) {
            conform_task.stop();
            return json_response(R"({"stopping":true})");
        });
        post("/api/sim/start", [this](const json& b) { return sim_start(b); });
        post("/api/sim/stop", [this](const json&) {
            sim_task.stop();
            return json_response(R"({"stopping":true})");
        });
        install_sessions(post, get);
    }
};

App::App(Server& server, AppOptions options)
    : state_{std::make_unique<State>(server, std::move(options))} {
    state_->install();
}

App::~App() = default;

std::vector<std::string> App::autostart() {
    return state_->sessions ? state_->sessions->autostart() : std::vector<std::string>{};
}

void App::stop_all() {
    if (state_->sessions) {
        state_->sessions->stop_all();
    }
    state_->monitor_task.stop();
    state_->sim_task.stop();
    state_->conform_task.stop();
}

}  // namespace lisbench::web
