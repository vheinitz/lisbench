// Rule-based scenarios: the file format, and every reaction over a TCP
// connection against a correct partner.

#include <asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <nlohmann/json.hpp>

#include "lisbench/io/session.hpp"
#include "lisbench/session/manager.hpp"
#include "lisbench/session/rules.hpp"

using namespace lisbench;
using namespace lisbench::session;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::string with(std::string_view rules) {
    return std::format("lisbench: rules/1\nname: t\n{}\n", rules);
}

RuleScenario scenario(std::string_view rules) {
    auto s = parse_rule_scenario(with(rules), {});
    INFO((s ? "" : s.error()));
    REQUIRE(s);
    return std::move(*s);
}

const std::vector<std::string> results{"H|\\^&", "P|1", "O|1|S-1||^^^GLU|R", "R|1|^^^GLU|150|mg/dL",
                                       "L|1|N"};
const std::vector<std::string> query{"H|\\^&", "Q|1|^S-1||ALL", "L|1|N"};

lis01::Message wire(const std::vector<std::string>& records) {
    lis01::Message m;
    for (const auto& r : records) {
        m.records.push_back(to_bytes(r));
    }
    return m;
}

// A LIS session with one specimen, and an instrument that keeps to LIS01-A2.
struct Bench {
    asio::io_context io{};
    std::uint16_t port{0};
    fs::path dir{};
    std::unique_ptr<Manager> manager{};

    Bench() {
        {
            asio::ip::tcp::acceptor a{io, {asio::ip::make_address("127.0.0.1"), 0}};
            port = a.local_endpoint().port();
        }
        // Its own directory: ctest runs the cases side by side.
        dir = fs::temp_directory_path() / std::format("lisbench_rules_test_{}", port);
        fs::remove_all(dir);
        fs::create_directories(dir / "sessions");
        std::ofstream(dir / "sessions" / "lis.yaml") << std::format(R"(lisbench: session/1
name: lis
type: lis
timing: fast-test
links:
  - {{role: main, transport: tcp-server, tcp: {{address: 127.0.0.1, port: {}}}}}
lis:
  unsolicited: accept
  specimens:
    - {{id: S-1, patient_id: P-1, patient_name: Doe^Jane, tests: [GLU]}}
)",
                                                                    port);
        manager = std::make_unique<Manager>(io.get_executor(),
                                            ManagerOptions{.data_dir = dir, .profile_search = {}},
                                            [](std::string_view, std::string_view, const json&) {});
    }
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;
    Bench(Bench&&) = delete;
    Bench& operator=(Bench&&) = delete;
    ~Bench() { fs::remove_all(dir); }

    [[nodiscard]] json report() const { return manager->scenario_report("lis").value(); }
    [[nodiscard]] std::size_t received() const {
        return manager->messages("lis", {.dir = "in"}).value()["messages"].size();
    }

    using Partner = std::function<asio::awaitable<void>(std::shared_ptr<io::Session>)>;
    // Starts the LIS, activates the rules, connects the partner and runs it.
    void run(std::string_view rules, Partner partner) {
        std::string failed;
        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<void> {
                manager->start("lis").value();
                co_await pause(50ms);
                if (auto r = manager->activate("lis", scenario(rules)); !r) {
                    failed = r.error();
                } else {
                    co_await partner(co_await connect());
                }
                manager->stop_all();
            },
            [&](const std::exception_ptr& e) {
                if (e) {
                    failed = "exception";
                }
            });
        io.run_for(40s);
        INFO(failed);
        CHECK(failed.empty());
    }
    asio::awaitable<std::shared_ptr<io::Session>> connect() {
        const auto ex = co_await asio::this_coro::executor;
        auto s = std::make_shared<io::Session>(
            co_await io::connect(io::Tcp{.host = "127.0.0.1", .port = port}),
            io::SessionOptions{.timing = lis01::fast_test_timing()}, io::SessionHandlers{});
        asio::co_spawn(
            ex, [s]() -> asio::awaitable<void> { co_await s->run(); }, asio::detached);
        co_return s;
    }
    static asio::awaitable<void> pause(milliseconds d) {
        asio::steady_timer t{co_await asio::this_coro::executor, d};
        co_await t.async_wait(asio::use_awaitable);
    }
};

const json& rule(const json& report, std::string_view id) {
    for (const auto& r : report["rules"]) {
        if (r["id"] == id) {
            return r;
        }
    }
    FAIL("no rule " << id);
    return report;
}

}  // namespace

TEST_CASE("rule scenario: files are checked") {
    const auto s = scenario(R"(start: {after: 2s, send: orders}
rules:
  - {id: a, on: enq, nth: [3, 1], do: ignore}
  - {on: message, where: ["R.value > 100", "O.specimen_id == S-1"], times: 0}
  - {on: frame, frame: 2, first: 2, do: delay, for: 500ms}
  - {on: query, do: reply, records: ["H|\\^&", "L|1|N"], size: 1000, times: {min: 1, max: 4}})");
    REQUIRE(s.start);
    CHECK(s.start->after == 2s);
    REQUIRE(s.rules.size() == 4);
    CHECK(s.rules[0].nth == std::vector<std::size_t>{1, 3});
    CHECK(s.rules[0].min_times == 2);
    CHECK(s.rules[1].id == "rule 2");
    CHECK(s.rules[1].max_times == 0U);
    CHECK(s.rules[2].min_times == 2);
    CHECK(s.rules[2].delay == 500ms);
    CHECK(s.rules[3].max_times == 4U);
    std::size_t bytes = 0;
    for (const auto& r : s.rules[3].records) {
        bytes += r.size() + 1;
    }
    CHECK(bytes >= 1000);
    CHECK(s.rules[3].records.back() == "L|1|N");

    for (const auto* bad : {
             "rules: []",
             "rules: [{on: enq, do: corrupt}]",
             "rules: [{on: connect, do: delay, for: 1s}]",
             "rules: [{on: enq, do: delay}]",
             "rules: [{on: enq, do: ignore, for: 1s}]",
             "rules: [{on: enq, colour: red}]",
             "rules: [{on: lunch}]",
             "rules: [{on: enq, nth: 0}]",
             "rules: [{on: enq, nth: 1, first: 2}]",
             "rules: [{on: enq, where: 'R.value > 1'}]",
             "rules: [{on: message, where: 'R.nothing'}]",
             "rules: [{on: message, frame: 2}]",
             "rules: [{on: query, do: reply}]",
             "rules: [{on: message, times: {min: 3, max: 2}}]",
             "rules: [{id: a, on: enq}, {id: a, on: enq}]",
             "start: {after: 1s}",
             "start: {after: soon, send: orders}",
             "start: {send: orders, records: [H]}",
         }) {
        INFO(bad);
        CHECK_FALSE(parse_rule_scenario(with(bad), {}));
    }
    CHECK_FALSE(parse_rule_scenario("name: t\nrules: [{on: enq}]", {}));
    // JSON is YAML, so a test runner can send either.
    CHECK(parse_rule_scenario(R"({"lisbench":"rules/1","name":"j","rules":[{"on":"enq"}]})", {}));
}

TEST_CASE("rule scenario: the examples are valid") {
    std::size_t n = 0;
    for (const auto& e : fs::directory_iterator{fs::path{LISBENCH_EXAMPLES_DIR} / "scenarios"}) {
        std::ifstream in(e.path());
        const std::string text{std::istreambuf_iterator<char>{in}, {}};
        const auto s = parse_rule_scenario(text, e.path().parent_path());
        INFO(e.path().string() << ": " << (s ? "" : s.error()));
        CHECK(s);
        ++n;
    }
    CHECK(n >= 9);
}

TEST_CASE("rule scenario: an oversized frame has a correct checksum") {
    const auto frames = lis01::frames_for(wire({"H|\\^&"}));
    const auto big = io::oversized(lis01::encode(frames.front()), 5000);
    CHECK(big.size() == 5000 + lis01::frame_overhead);
    unsigned sum = 0;
    for (std::size_t i = 1; i + 4 < big.size(); ++i) {
        sum += std::to_integer<unsigned>(big[i]);
    }
    CHECK(to_string(bytes_view(big).subspan(big.size() - 4, 2)) ==
          std::format("{:02X}", sum % 256));
}

TEST_CASE("rule scenario: requests ignored, then the message arrives once") {
    Bench b;
    std::vector<lis01::Outcome> outcomes;
    b.run(R"(rules:
  - {id: silent, on: enq, first: 2, do: ignore}
  - {id: once, on: message, where: "R.value == 150", times: 1})",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              for (int i = 0; i < 3; ++i) {
                  outcomes.push_back(co_await s->send(wire(results)));
              }
          });
    CHECK(outcomes ==
          std::vector{lis01::Outcome::timeout, lis01::Outcome::timeout, lis01::Outcome::delivered});
    CHECK(b.received() == 1);
}

TEST_CASE("rule scenario: the report counts per rule") {
    Bench b;
    json report;
    lis01::Outcome outcome{};
    b.run(R"(rules:
  - {id: busy, on: enq, nth: 1, do: nak}
  - {id: again, on: frame, frame: 2, nth: 1, do: nak}
  - {id: lost, on: frame, frame: 3, nth: 1, do: ignore, times: {min: 0}}
  - {id: results, on: message, where: "R.value > 100"}
  - {id: never, on: query, times: 0})",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              CHECK(b.report()["mode"] == "passive");
              CHECK(b.report()["done"] == false);
              outcome = co_await s->send(wire(results));
              if (outcome != lis01::Outcome::delivered) {
                  outcome = co_await s->send(wire(results));
              }
              co_await Bench::pause(50ms);
              report = b.report();
          });
    INFO(report.dump(1));
    CHECK(outcome == lis01::Outcome::delivered);
    CHECK(report["active"] == true);
    CHECK(report["ok"] == true);
    CHECK(rule(report, "busy")["acted"] == 1);
    CHECK(rule(report, "busy")["seen"].get<int>() >= 2);
    CHECK(rule(report, "again")["acted"] == 1);
    CHECK(rule(report, "lost")["acted"] == 1);
    CHECK(rule(report, "results")["acted"] == 1);
    CHECK(rule(report, "never")["seen"] == 0);
    CHECK(report["events"].size() == 4);
}

TEST_CASE("rule scenario: what must not arrive makes it fail") {
    Bench b;
    json report;
    b.run(R"(rules: [{id: none, on: message, where: "R.value != ''", times: 0}])",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              co_await s->send(wire(query));
              co_await Bench::pause(50ms);
              CHECK(b.report()["ok"] == true);
              co_await s->send(wire(results));
              co_await Bench::pause(50ms);
              report = b.report();
          });
    CHECK(report["ok"] == false);
    CHECK(rule(report, "none")["acted"] == 1);
}

TEST_CASE("rule scenario: connection cut in a message and on connecting") {
    Bench b;
    json report;
    std::vector<lis01::Outcome> outcomes;
    b.run(R"(rules:
  - {id: cut, on: frame, frame: 3, nth: 1, do: disconnect}
  - {id: refused, on: connect, nth: 1, do: disconnect}
  - {id: whole, on: message, times: 1})",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              outcomes.push_back(co_await s->send(wire(results)));  // closed on connecting
              s = co_await b.connect();
              outcomes.push_back(co_await s->send(wire(results)));  // cut at frame 3
              s = co_await b.connect();
              outcomes.push_back(co_await s->send(wire(results)));
              co_await Bench::pause(50ms);
              report = b.report();
          });
    INFO(report.dump(1));
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0] != lis01::Outcome::delivered);
    CHECK(outcomes[1] != lis01::Outcome::delivered);
    CHECK(outcomes[2] == lis01::Outcome::delivered);
    CHECK(report["ok"] == true);
    CHECK(rule(report, "refused")["seen"] == 3);
}

TEST_CASE("rule scenario: answers to queries left out, replaced and late") {
    Bench b;
    json report;
    std::vector<std::optional<io::Transfer>> answers;
    std::chrono::steady_clock::duration late{};
    b.run(R"(rules:
  - {id: silent, on: query, nth: 1, do: ignore}
  - {id: late, on: query, nth: 2, do: delay, for: 1s}
  - {id: other, on: query, nth: 3, do: reply, records: ["H|\\^&", "P|1", "L|1|F"]})",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              co_await s->send(wire(query));
              answers.push_back(co_await s->receive(500ms));
              const auto t0 = std::chrono::steady_clock::now();
              co_await s->send(wire(query));
              answers.push_back(co_await s->receive(5s));
              late = std::chrono::steady_clock::now() - t0;
              co_await s->send(wire(query));
              answers.push_back(co_await s->receive(5s));  // the normal answer
              answers.push_back(co_await s->receive(5s));  // and the rule's records
              report = b.report();
          });
    INFO(report.dump(1));
    REQUIRE(answers.size() == 4);
    CHECK_FALSE(answers[0]);
    REQUIRE(answers[1]);
    CHECK(answers[1]->records.size() >= 4);
    CHECK(late >= 1s);
    REQUIRE(answers[3]);
    CHECK(report["ok"] == true);
}

TEST_CASE("rule scenario: active, with damaged, oversized and late frames") {
    Bench b;
    json report;
    json items;
    std::optional<io::Transfer> orders;
    b.run(R"(start: {after: 200ms, send: orders}
rules:
  - {id: damaged, on: send_frame, frame: 2, nth: 1, do: corrupt}
  - {id: long, on: send_frame, frame: 1, nth: 1, do: oversize, size: 80000}
  - {id: late, on: send_frame, frame: 3, nth: 1, do: delay, for: 300ms})",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              CHECK(b.report()["mode"] == "active");
              CHECK(b.report()["start"]["state"] == "waiting");
              orders = co_await s->receive(10s);
              co_await Bench::pause(100ms);
              report = b.report();
              items = b.manager->items("lis", {}).value();
          });
    INFO(report.dump(1));
    REQUIRE(orders);
    CHECK(orders->complete);
    CHECK(std::ranges::any_of(orders->records,
                              [](const bytes& r) { return to_string(r).contains("GLU"); }));
    CHECK(report["start"]["state"] == "sent");
    CHECK(report["ok"] == true);
    CHECK(items["items"][0]["state"] != "new");
}

TEST_CASE("rule scenario: active, broken off in the message") {
    Bench b;
    json report;
    json items;
    std::optional<io::Transfer> got;
    b.run(R"(start: {send: orders}
rules: [{id: cut, on: send_frame, frame: 3, nth: 1, do: abort}])",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              got = co_await s->receive(5s);
              co_await Bench::pause(100ms);
              report = b.report();
              items = b.manager->items("lis", {}).value();
          });
    INFO(report.dump(1));
    REQUIRE(got);
    CHECK(got->records.size() == 2);  // EOT came, but the L record is missing
    CHECK(report["start"]["state"] == "failed");
    CHECK(rule(report, "cut")["ok"] == true);
    CHECK(items["items"][0]["state"] == "new");  // not delivered: the order is still open
}

TEST_CASE("rule scenario: reset, stop and replacing end it") {
    Bench b;
    b.run("rules: [{id: silent, on: enq, do: ignore}]",
          [&](std::shared_ptr<io::Session> s) -> asio::awaitable<void> {
              CHECK(b.manager->reset("lis"));
              CHECK(b.report()["active"] == false);
              CHECK(co_await s->send(wire(results)) == lis01::Outcome::delivered);
              co_await Bench::pause(50ms);  // its EOT is still on the way

              CHECK(b.manager->activate("lis", scenario("rules: [{id: n, on: message}]")));
              CHECK(b.report()["rules"][0]["seen"] == 0);
              co_await s->send(wire(results));
              co_await Bench::pause(50ms);
              CHECK(b.report()["ok"] == true);
              CHECK(b.manager->deactivate("lis"));
              co_await s->send(wire(results));
              co_await Bench::pause(50ms);
              CHECK(b.report()["active"] == false);
              CHECK(b.report()["rules"][0]["seen"] == 1);  // the last report stays

              // A rule for a link the session does not have.
              CHECK_FALSE(b.manager->activate("lis", scenario("rules: [{on: enq, link: lab}]")));
          });
    CHECK_FALSE(b.manager->activate("lis", scenario("rules: [{on: enq}]")));  // not running
}
