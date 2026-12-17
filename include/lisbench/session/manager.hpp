#pragma once

// Runs sessions (docs/spec/features.md, 9.2): session files and the shared
// catalogue in the data directory, several instances side by side on one
// event loop, link states, state files, and events for the web UI.

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lisbench/session/catalog.hpp"
#include "lisbench/session/config.hpp"
#include "lisbench/session/order_book.hpp"
#include "lisbench/session/rules.hpp"

namespace lisbench::session {

enum class RunState : std::uint8_t { stopped, running, stopping, failed };
enum class LinkState : std::uint8_t { waiting, connecting, connected, closed, failed };

[[nodiscard]] std::string_view to_string(RunState s) noexcept;
[[nodiscard]] std::string_view to_string(LinkState s) noexcept;

struct LinkStatus {
    std::string role{};
    std::string label{};
    LinkState state{LinkState::closed};
    std::string detail{};
};

struct SessionStatus {
    std::string name{};
    SessionType type{SessionType::lis};
    RunState state{RunState::stopped};
    std::vector<LinkStatus> links{};
    std::size_t messages_in{0};
    std::size_t messages_out{0};
    std::string last_activity{};
    std::string last_problem{};
    std::string error{};           // the file could not be read, or the start failed
    std::uint64_t reset_epoch{0};  // counts resets, so a client sees that its reset took effect
};

[[nodiscard]] nlohmann::json to_json(const SessionStatus& s);

// Events: kind "status" (SessionStatus), "log" ({t, text, lines}), "book"
// (the LIS order book), "specimens" (the instrument's recent specimens),
// "message" (a journal entry, see Manager::messages), "reset" ({reset_epoch}),
// "scenario" (Manager::scenario_report without its events).
using EventSink = std::function<void(std::string_view session, std::string_view kind,
                                     const nlohmann::json& data)>;

struct ManagerOptions {
    std::filesystem::path data_dir{};  // holds sessions/ and catalog.yaml
    std::vector<std::filesystem::path> profile_search{};
    std::size_t journal_keep{5000};  // messages kept per session
};

struct ResetOptions {
    // Also close the partner connections (listening ports stay open). Off by
    // default: a partner that reconnects badly would fail the next test.
    bool drop_connections{false};
};

// Which journal entries to return.
struct MessageFilter {
    std::uint64_t since{0};  // entries with a greater sequence number
    std::string dir{};       // "in", "out" or empty for both
    std::string link{};      // link role or empty for all
};

// Which order items to return.
struct ItemFilter {
    std::string specimen{};
    std::string test{};
    bool with_result{false};
};

class Instance;

class Manager {
public:
    Manager(asio::any_io_executor executor, ManagerOptions options, EventSink sink);
    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;
    Manager(Manager&&) = delete;
    Manager& operator=(Manager&&) = delete;
    ~Manager();

    // Session files.
    [[nodiscard]] std::vector<SessionStatus> list() const;
    [[nodiscard]] std::expected<SessionConfig, std::string> config(std::string_view name) const;
    std::expected<void, std::string> save(const SessionConfig& c);
    std::expected<void, std::string> remove(std::string_view name);

    // The shared catalogue (an empty one when there is no file yet).
    [[nodiscard]] const Catalog& catalog() const noexcept { return catalog_; }
    std::expected<void, std::string> save_catalog(Catalog c);

    // Instances.
    std::expected<void, std::string> start(std::string_view name);
    void stop(std::string_view name);
    void stop_all();
    // Starts every session whose file says autostart; the errors, by session.
    std::vector<std::string> autostart();
    [[nodiscard]] bool running(std::string_view name) const;

    // Back to the state the session file describes, running or not: the
    // order book to the file's specimens, counters, log and journal empty,
    // an instrument's specimen list from the start, gateway counters zero.
    std::expected<void, std::string> reset(std::string_view name, ResetOptions options = {});
    [[nodiscard]] std::uint64_t reset_epoch(std::string_view name) const;

    // Rule-based scenarios (rules.hpp) of a running LIS or instrument session:
    // one at a time; activating replaces the one before, reset() ends it.
    std::expected<void, std::string> activate(std::string_view name, RuleScenario scenario);
    std::expected<void, std::string> deactivate(std::string_view name);
    // RuleEngine::report() with "active", after the end the last one.
    [[nodiscard]] std::expected<nlohmann::json, std::string> scenario_report(
        std::string_view name) const;

    // The message journal: every message received or sent, in order, with a
    // sequence number that only grows (also across resets):
    // {reset_epoch, last_seq, messages: [{seq, t, dir, link, complete, records:
    //  [{type, text, fields: [[components of repeat 1], ...]}]}]}.
    [[nodiscard]] std::expected<nlohmann::json, std::string> messages(
        std::string_view name, const MessageFilter& filter) const;
    // LIS sessions: order items as a flat list, newest state, with results.
    [[nodiscard]] std::expected<nlohmann::json, std::string> items(std::string_view name,
                                                                   const ItemFilter& filter) const;
    // Config, status, recent log and the type's state (order book / specimens).
    [[nodiscard]] std::expected<nlohmann::json, std::string> details(std::string_view name) const;

    // LIS sessions: the order book, also while stopped (from the state file).
    using BookEdit = std::function<std::expected<void, std::string>(OrderBook&)>;
    std::expected<void, std::string> edit_book(std::string_view name, const BookEdit& edit);
    std::expected<void, std::string> send_orders(std::string_view name,
                                                 const std::vector<std::string>& specimens);
    std::expected<void, std::string> cancel_item(std::string_view name, const std::string& specimen,
                                                 const std::string& test);

    // Called by instances.
    void publish(std::string_view session, std::string_view kind, const nlohmann::json& data) const;
    [[nodiscard]] const ManagerOptions& options() const noexcept { return options_; }
    [[nodiscard]] std::filesystem::path state_file(std::string_view name) const;
    void finished(std::string_view name);
    void journal(std::string_view session, std::string_view dir, std::string_view link,
                 const std::vector<std::string>& records, bool complete,
                 const lis02::TextOptions& text);

private:
    struct Journal {
        std::deque<nlohmann::json> entries{};
        std::uint64_t epoch{0};
    };

    [[nodiscard]] std::filesystem::path session_dir() const;
    [[nodiscard]] std::filesystem::path session_file(std::string_view name) const;

    asio::any_io_executor executor_;
    ManagerOptions options_;
    EventSink sink_;
    Catalog catalog_{};
    // No default member initializer: it would need the complete Instance here.
    std::map<std::string, std::unique_ptr<Instance>, std::less<>> instances_;
    std::map<std::string, Journal, std::less<>> journals_{};
    std::uint64_t last_seq_{0};
};

// The order book a LIS session starts with (the file's specimens).
[[nodiscard]] std::expected<OrderBook, std::string> seed_book(const LisConfig& lis);
// Order items as a flat list: [{specimen, patient_id, patient_name, test,
// state, unsolicited, review, value, unit, flags, status, operator, completed_at}].
[[nodiscard]] nlohmann::json item_list(const OrderBook& book, const ItemFilter& filter);

// Order book of a LIS session as stored (empty if there is no state file).
[[nodiscard]] std::expected<OrderBook, std::string> load_book(const std::filesystem::path& file);
std::expected<void, std::string> save_book(const OrderBook& book,
                                           const std::filesystem::path& file);

}  // namespace lisbench::session
