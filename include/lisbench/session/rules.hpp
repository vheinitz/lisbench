#pragma once

// Rule-based scenarios (docs/spec/features.md, 9.12): how a running session
// behaves towards its partner during one test. Not a script of messages: the
// session waits and reacts (passive), or sends first after a delay (active),
// and the rules say where it misbehaves.

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lisbench/lis02_message.hpp"
#include "lisbench/watch.hpp"

namespace lisbench::session {

using std::chrono::milliseconds;

// What a rule waits for. The first five come from the partner, the last two
// are the session's own messages.
enum class RuleEvent : std::uint8_t { connect, enq, frame, message, query, send, send_frame };
enum class RuleAction : std::uint8_t {
    note,        // only count
    ignore,      // no reply; a message: not processed; send: not sent; send_frame: lost
    nak,         // refuse an ENQ or a frame
    delay,       // reply, process or send later
    disconnect,  // close the connection instead of replying or sending
    corrupt,     // send_frame: wrong checksum
    oversize,    // send_frame: more text than LIS01-A2 allows
    abort,       // send_frame: EOT instead of this frame, the message stays incomplete
    reply,       // message, query: send these records
};

[[nodiscard]] std::string_view to_string(RuleEvent e) noexcept;
[[nodiscard]] std::string_view to_string(RuleAction a) noexcept;

struct Rule {
    std::string id{};
    RuleEvent on{RuleEvent::message};
    RuleAction action{RuleAction::note};
    std::string link{};                      // link role, empty: any
    std::vector<watch::Expression> where{};  // each holds for at least one record
    std::optional<std::size_t> frame{};      // only this frame of a message (1-based)
    // Which of the matching events: these, the first n, every n-th; none: all.
    std::vector<std::size_t> nth{};
    std::size_t first{0};
    std::size_t every{0};
    milliseconds delay{0};
    std::size_t size{0};                 // oversize: characters of text in the frame
    std::vector<std::string> records{};  // reply
    // How often the rule must act for the scenario to pass.
    std::size_t min_times{1};
    std::optional<std::size_t> max_times{};
};

// Active mode: the session sends first.
struct StartAction {
    milliseconds after{0};  // after activation; then as soon as the link is connected
    std::string link{};
    bool orders{false};  // the new orders of the order book (LIS sessions)
    std::vector<std::string> records{};
};

struct RuleScenario {
    std::string name{};
    std::string description{};
    std::optional<StartAction> start{};
    std::vector<Rule> rules{};
};

// YAML or JSON. Relative file names are resolved against base_dir.
[[nodiscard]] std::expected<RuleScenario, std::string> parse_rule_scenario(
    std::string_view yaml, const std::filesystem::path& base_dir);

// Something that happened on a link.
struct RuleInput {
    RuleEvent on{};
    std::string_view link{};
    std::size_t frame{0};
    const lis02::Message* message{nullptr};  // null: not readable, 'where' does not hold
};

// Counts events, picks the rule that acts and keeps the report.
class RuleEngine {
public:
    explicit RuleEngine(RuleScenario scenario);

    // Every matching rule counts the event; the first one in file order whose
    // turn it is acts. Rules with 'note' always act besides.
    [[nodiscard]] const Rule* match(const RuleInput& in);

    [[nodiscard]] const RuleScenario& scenario() const noexcept { return scenario_; }
    void start_result(bool ok, std::string text);

    // {scenario, mode, done, ok, start, rules: [...], events: [...]}.
    // done: nothing is missing any more; ok: done, and nothing too often.
    [[nodiscard]] nlohmann::json report() const;

private:
    struct Count {
        std::size_t seen{0};
        std::size_t acted{0};
    };
    void event(std::string_view rule, std::string text);

    RuleScenario scenario_;
    std::vector<Count> counts_;
    std::string start_state_{"waiting"};
    std::string start_text_{};
    nlohmann::json events_ = nlohmann::json::array();
};

}  // namespace lisbench::session
