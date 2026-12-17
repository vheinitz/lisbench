#include "lisbench/session/manager.hpp"

#include <asio/experimental/awaitable_operators.hpp>

#include <algorithm>
#include <array>
#include <deque>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>

#include "lisbench/io/session.hpp"
#include "lisbench/printable.hpp"
#include "lisbench/session/device_model.hpp"
#include "lisbench/sim/profile.hpp"

namespace lisbench::session {

namespace fs = std::filesystem;
using nlohmann::json;
using namespace asio::experimental::awaitable_operators;
using std::chrono::milliseconds;

namespace {

constexpr auto use_tuple = asio::as_tuple(asio::use_awaitable);
constexpr std::size_t log_keep = 5000;  // docs/spec/features.md, 9.2
constexpr std::size_t specimens_keep = 50;

std::string clock_text() {
    return std::format("{:%T}", std::chrono::floor<milliseconds>(std::chrono::system_clock::now()));
}

lis01::Message message_of(const std::vector<std::string>& records) {
    lis01::Message m;
    for (const auto& r : records) {
        m.records.push_back(to_bytes(r));
    }
    return m;
}

std::string resource_of(const LinkConfig& l) {
    switch (l.transport) {
        case Transport::serial: return "serial port " + l.serial.device;
        case Transport::tcp_server: return std::format("TCP port {}", l.port);
        case Transport::tcp_client: return "";
    }
    return "";
}

asio::awaitable<void> sleep_for(milliseconds d) {
    asio::steady_timer t{co_await asio::this_coro::executor, d};
    (void)co_await t.async_wait(use_tuple);
}

}  // namespace

std::string_view to_string(RunState s) noexcept {
    switch (s) {
        case RunState::stopped: return "stopped";
        case RunState::running: return "running";
        case RunState::stopping: return "stopping";
        case RunState::failed: return "failed";
    }
    return "?";
}

std::string_view to_string(LinkState s) noexcept {
    switch (s) {
        case LinkState::waiting: return "waiting";
        case LinkState::connecting: return "connecting";
        case LinkState::connected: return "connected";
        case LinkState::closed: return "closed";
        case LinkState::failed: return "failed";
    }
    return "?";
}

json to_json(const SessionStatus& s) {
    json links = json::array();
    for (const auto& l : s.links) {
        links.push_back({{"role", l.role},
                         {"label", l.label},
                         {"state", to_string(l.state)},
                         {"detail", l.detail}});
    }
    return {{"name", s.name},
            {"type", to_string(s.type)},
            {"state", to_string(s.state)},
            {"links", std::move(links)},
            {"messages_in", s.messages_in},
            {"messages_out", s.messages_out},
            {"last_activity", s.last_activity},
            {"last_problem", s.last_problem},
            {"error", s.error},
            {"reset_epoch", s.reset_epoch}};
}

std::expected<OrderBook, std::string> load_book(const fs::path& file) {
    std::ifstream in(file);
    if (!in) {
        return OrderBook{};
    }
    const auto j = json::parse(in, nullptr, false);
    if (j.is_discarded()) {
        return std::unexpected(std::format("{} is not valid JSON", file.filename().string()));
    }
    return OrderBook::from_json(j);
}

std::expected<void, std::string> save_book(const OrderBook& book, const fs::path& file) {
    auto tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp);
        out << book.to_json().dump(2) << '\n';
        if (!out) {
            return std::unexpected(std::format("cannot write {}", tmp.string()));
        }
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);  // whole file or the old one, never half
    if (ec) {
        return std::unexpected(std::format("cannot write {}: {}", file.string(), ec.message()));
    }
    return {};
}

std::expected<OrderBook, std::string> seed_book(const LisConfig& lis) {
    OrderBook book;
    for (const auto& s : lis.specimens) {
        if (auto r = book.add_specimen(
                {.id = s.id, .patient_id = s.patient_id, .patient_name = s.patient_name});
            !r) {
            return std::unexpected(r.error());
        }
        for (const auto& t : s.tests) {
            if (auto r = book.add_test(s.id, t); !r) {
                return std::unexpected(r.error());
            }
        }
    }
    return book;
}

json item_list(const OrderBook& book, const ItemFilter& filter) {
    json out = json::array();
    for (const auto& s : book.specimens()) {
        if (!filter.specimen.empty() && s.id != filter.specimen) {
            continue;
        }
        for (const auto& i : s.items) {
            if ((!filter.test.empty() && i.test != filter.test) ||
                (filter.with_result && !i.result)) {
                continue;
            }
            json e = {{"specimen", s.id},
                      {"patient_id", s.patient_id},
                      {"patient_name", s.patient_name},
                      {"test", i.test},
                      {"state", to_string(i.state)},
                      {"unsolicited", i.unsolicited},
                      {"review", i.review}};
            const auto r = i.result.value_or(ResultData{});
            e["value"] = r.value;
            e["unit"] = r.unit;
            e["flags"] = r.flags;
            e["status"] = r.status;
            e["operator"] = r.operator_id;
            e["completed_at"] = r.completed_at;
            out.push_back(std::move(e));
        }
    }
    return out;
}

// --- one link of a running session -------------------------------------------

class LinkRunner {
public:
    using OnTransfer = std::function<void(const io::Transfer&)>;

    LinkRunner(const asio::any_io_executor& ex, LinkConfig config, io::SessionOptions options,
               std::function<void()> changed)
        : config_{std::move(config)},
          options_{std::move(options)},
          retry_{ex},
          stop_timer_{ex},
          changed_{std::move(changed)} {
        status_.role = config_.role;
        status_.label = config_.label();
        stop_timer_.expires_at(asio::steady_timer::time_point::max());
    }

    void on_transfer(OnTransfer f) { on_transfer_ = std::move(f); }
    void on_warning(std::function<void(const std::string&)> f) { on_warning_ = std::move(f); }
    void on_note(std::function<void(const std::string&)> f) { on_note_ = std::move(f); }
    // Rule-based scenarios: units on the wire, a new connection (false: close
    // it) and a message about to be sent (an error: it is not sent).
    struct Hooks {
        std::function<std::optional<io::Intervention>(const io::Unit&)> unit;
        std::function<bool()> connected;
        std::function<std::expected<milliseconds, std::string>(const std::vector<std::string>&)>
            send;
    };
    void hooks(Hooks h) { hooks_ = std::move(h); }
    // Kept across reconnects.
    void set_receiver_ready(bool ready) {
        ready_ = ready;
        if (const auto s = session_) {
            s->set_receiver_ready(ready);
        }
    }
    [[nodiscard]] LowLevel low_level() const noexcept { return config_.low_level; }

    [[nodiscard]] const LinkStatus& status() const noexcept { return status_; }
    [[nodiscard]] bool connected() const noexcept { return session_ != nullptr; }
    [[nodiscard]] bool done() const noexcept { return done_; }

    // Accepts or connects, runs the link, and does so again after a close.
    asio::awaitable<void> run() {
        const auto endpoint = config_.endpoint();
        if (config_.transport == Transport::tcp_server) {
            try {
                acceptor_.emplace(io::make_acceptor(co_await asio::this_coro::executor,
                                                    std::get<io::Tcp>(endpoint)));
            } catch (const std::exception& e) {
                set(LinkState::failed, e.what());
                done_ = true;
                co_return;
            }
        }
        while (!stopping_) {
            try {
                std::optional<io::Stream> stream;
                if (acceptor_) {
                    // stop() closes the acceptor, which ends a pending accept.
                    set(LinkState::waiting, "");
                    stream.emplace(co_await io::accept(*acceptor_));
                } else if (config_.transport == Transport::tcp_client) {
                    // A connect to an absent partner may take minutes: raced against stop().
                    set(LinkState::connecting, "");
                    auto r = co_await (try_connect(endpoint) || until_stopped());
                    if (r.index() == 1) {
                        break;
                    }
                    auto& connected = std::get<0>(r);
                    if (!connected) {
                        throw std::runtime_error(connected.error());
                    }
                    stream.emplace(std::move(*connected));
                } else {
                    // Opening a serial port is quick. Not raced: io::connect drains the port
                    // with an || of its own, and nested inside another || the stop branch
                    // was seen to finish first (the link stopped 30 ms after opening).
                    set(LinkState::connecting, "");
                    stream.emplace(co_await io::connect(endpoint));
                }
                io::SessionHandlers handlers;
                handlers.on_unit = [this](const io::Unit& u) { return hooks_.unit(u); };
                handlers.on_transfer = [this](const io::Transfer& t) {
                    if (on_transfer_) {
                        on_transfer_(t);
                    }
                };
                handlers.on_warning = [this](const std::string& w) {
                    if (on_warning_) {
                        on_warning_(w);
                    }
                };
                handlers.on_note = [this](const std::string& w) {
                    if (on_note_) {
                        on_note_(w);
                    }
                };
                session_ = std::make_shared<io::Session>(std::move(*stream), options_, handlers);
                session_->set_receiver_ready(ready_);
                set(LinkState::connected, "");
                const auto keep = session_;  // a sender may still hold it after the close
                if (!hooks_.connected()) {
                    keep->stop();
                }
                co_await keep->run();
                session_.reset();
                set(LinkState::closed, "partner closed the connection");
            } catch (const std::exception& e) {
                session_.reset();
                if (stopping_) {
                    break;
                }
                set(LinkState::closed, e.what());
            }
            if (stopping_) {
                break;
            }
            // Server: accept the next one at once; otherwise try again shortly.
            if (!acceptor_) {
                retry_.expires_after(config_.transport == Transport::tcp_client
                                         ? std::chrono::seconds{5}
                                         : std::chrono::seconds{2});
                (void)co_await retry_.async_wait(use_tuple);
            }
        }
        set(LinkState::closed, "stopped");
        done_ = true;
    }

    // Sends one message; not connected or a failed delivery come back as text.
    asio::awaitable<std::expected<void, std::string>> send(std::vector<std::string> records) {
        const auto s = session_;
        if (!s) {
            co_return std::unexpected(std::format("link {} is not connected", config_.role));
        }
        const auto hold = hooks_.send(records);
        if (!hold) {
            co_return std::unexpected(hold.error());
        }
        if (hold->count() > 0) {
            co_await sleep_for(*hold);
        }
        const auto outcome = co_await s->send(message_of(records));
        if (outcome != lis01::Outcome::delivered) {
            co_return std::unexpected(std::string{lis01::to_string(outcome)});
        }
        co_return std::expected<void, std::string>{};
    }

    // Closes the partner connection; a server link waits for the next one.
    void drop() {
        if (const auto s = session_) {
            s->stop();
        }
    }

    void stop() {
        stopping_ = true;
        std::error_code ec;
        if (acceptor_) {
            acceptor_->close(ec);
        }
        if (const auto s = session_) {
            s->stop();
        }
        retry_.cancel();
        stop_timer_.cancel();
    }

private:
    // || waits for the first branch that succeeds: a refused connect that
    // throws would leave it waiting for stop(). Hence the error as a value.
    static asio::awaitable<std::expected<io::Stream, std::string>> try_connect(
        io::Endpoint endpoint) {
        try {
            co_return co_await io::connect(std::move(endpoint));
        } catch (const std::exception& e) {
            co_return std::unexpected(std::string{e.what()});
        }
    }

    asio::awaitable<void> until_stopped() {
        if (!stopping_) {
            (void)co_await stop_timer_.async_wait(use_tuple);
        }
    }

    void set(LinkState s, std::string detail) {
        status_.state = s;
        status_.detail = std::move(detail);
        changed_();
    }

    LinkConfig config_;
    io::SessionOptions options_;
    asio::steady_timer retry_;
    asio::steady_timer stop_timer_;
    std::function<void()> changed_;
    OnTransfer on_transfer_{};
    Hooks hooks_{};
    std::function<void(const std::string&)> on_warning_{};
    std::function<void(const std::string&)> on_note_{};
    std::optional<asio::ip::tcp::acceptor> acceptor_{};
    std::shared_ptr<io::Session> session_{};
    LinkStatus status_{};
    bool stopping_{false};
    bool done_{false};
    bool ready_{true};
};

// --- a running session -----------------------------------------------------------

class Instance {
public:
    Instance(Manager& m, asio::any_io_executor ex, SessionConfig config, lis02::TextOptions text,
             lis01::Timing timing)
        : manager_{m},
          executor_{std::move(ex)},
          config_{std::move(config)},
          text_{text},
          wake_{executor_} {
        status_.name = config_.name;
        status_.type = config_.type;
        status_.state = RunState::running;
        for (const auto& l : config_.links) {
            // A gateway plays the computer system towards the instrument and
            // the instrument towards the LIS.
            const bool computer = config_.type == SessionType::gateway
                                      ? l.role == "instrument"
                                      : config_.type == SessionType::lis;
            const auto role = computer ? lis01::Role::computer : lis01::Role::instrument;
            links_.push_back(std::make_unique<LinkRunner>(
                m_executor(), l,
                io::SessionOptions{
                    .role = role, .timing = timing, .faults = {}, .low_level = l.low_level},
                [this] {
                    links_changed();
                    publish_status();
                }));
            install_hooks(*links_.back());
        }
        wake_.expires_at(asio::steady_timer::time_point::max());
    }
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;
    Instance(Instance&&) = delete;
    Instance& operator=(Instance&&) = delete;
    virtual ~Instance() = default;

    asio::awaitable<void> run() {
        for (auto& l : links_) {
            asio::co_spawn(m_executor(), l->run(), asio::detached);
        }
        try {
            co_await work();
        } catch (const std::exception& e) {
            problem(e.what());
        }
        for (auto& l : links_) {
            l->stop();
        }
        // The link coroutines use this object; wait until they are through.
        for (int i = 0;
             i < 300 && !std::ranges::all_of(links_, [](const auto& l) { return l->done(); });
             ++i) {
            co_await sleep_for(milliseconds{10});
        }
        status_.state = RunState::stopped;
        publish_status();
        manager_.finished(config_.name);
    }

    void stop() {
        status_.state = RunState::stopping;
        stopping_ = true;
        for (auto& l : links_) {
            l->stop();
        }
        wake_.cancel();
        publish_status();
    }

    [[nodiscard]] SessionStatus status() const {
        auto s = status_;
        for (const auto& l : links_) {
            s.links.push_back(l->status());
        }
        s.reset_epoch = manager_.reset_epoch(config_.name);
        return s;
    }

    // Back to the start; the links keep listening (see ResetOptions).
    void reset(const ResetOptions& options) {
        status_.messages_in = 0;
        status_.messages_out = 0;
        status_.last_activity.clear();
        status_.last_problem.clear();
        log_.clear();
        if (options.drop_connections) {
            for (auto& l : links_) {
                l->drop();
            }
        }
        deactivate();
        reset_type();
        log("reset to the session file's state");
        publish_status();
    }
    std::expected<void, std::string> activate(RuleScenario s) {
        for (const auto& r : s.rules) {
            const bool wire =
                r.on == RuleEvent::enq || r.on == RuleEvent::frame || r.on == RuleEvent::send_frame;
            if (!r.link.empty() && !has_link(r.link)) {
                return std::unexpected(std::format("{}: no link '{}'", r.id, r.link));
            }
            if (wire && std::ranges::any_of(links_, [&r](const auto& l) {
                    return (r.link.empty() || l->status().role == r.link) &&
                           l->low_level() != LowLevel::lis01_a2;
                })) {
                return std::unexpected(
                    std::format("{}: ENQ and frames exist with LIS01-A2 only", r.id));
            }
        }
        if (s.start && s.start->orders && config_.type != SessionType::lis) {
            return std::unexpected("'send: orders' needs a LIS session");
        }
        if (s.start && !s.start->link.empty() && !has_link(s.start->link)) {
            return std::unexpected(std::format("start: no link '{}'", s.start->link));
        }
        deactivate();
        log(std::format("scenario '{}' activated ({})", s.name, s.start ? "active" : "passive"));
        engine_ = std::make_shared<RuleEngine>(std::move(s));
        active_ = true;
        last_report_.clear();
        if (engine_->scenario().start) {
            asio::co_spawn(m_executor(), start_scenario(engine_, alive_), asio::detached);
        }
        rules_changed();
        return {};
    }
    void deactivate() {
        if (active_) {
            active_ = false;
            log(std::format("scenario '{}' ended", engine_->scenario().name));
            rules_changed();
        }
    }
    [[nodiscard]] json scenario_report() const {
        auto j = engine_ ? engine_->report() : json{{"scenario", nullptr}};
        j["active"] = active_;
        return j;
    }

    [[nodiscard]] const SessionConfig& config() const noexcept { return config_; }
    [[nodiscard]] json recent_log() const {
        json out = json::array();
        for (const auto& e : log_) {
            out.push_back(e);
        }
        return out;
    }
    [[nodiscard]] virtual json state() const = 0;

protected:
    virtual asio::awaitable<void> work() = 0;
    // A link changed state (waiting, connected, closed).
    virtual void links_changed() {}
    // The type's own part of reset().
    virtual void reset_type() = 0;
    void journal(std::string_view dir, std::string_view link,
                 const std::vector<std::string>& records, bool complete = true) {
        manager_.journal(config_.name, dir, link, records, complete, text_);
    }
    // A complete message arrived: the rules decide whether 'process' runs, now
    // or later, and whether something else is sent.
    void react(LinkRunner& from, const io::Transfer& t, std::function<void()> process) {
        const Rule* rule = nullptr;
        if (active_ && t.complete) {
            const auto m = lis02::parse(record_texts(t), {.text = text_, .strict = false});
            RuleInput in{
                .on = RuleEvent::message, .link = from.status().role, .message = m ? &*m : nullptr};
            rule = engine_->match(in);
            if (std::ranges::any_of(t.records, [](const bytes& r) {
                    return !r.empty() && r.front() == std::byte{'Q'};
                })) {
                in.on = RuleEvent::query;
                const auto* q = engine_->match(in);
                rule = q != nullptr ? q : rule;  // the narrower event
            }
            rules_changed();
        }
        if (rule == nullptr) {
            process();
            return;
        }
        log(std::format("scenario, {}: {}", rule->id, to_string(rule->action)));
        switch (rule->action) {
            case RuleAction::ignore: return;
            case RuleAction::delay:
                asio::co_spawn(m_executor(),
                               later(rule->delay, std::move(process), engine_, alive_),
                               asio::detached);
                return;
            case RuleAction::reply:
                process();
                asio::co_spawn(m_executor(), reply(from, *rule, engine_, alive_), asio::detached);
                return;
            case RuleAction::disconnect:
                process();
                from.drop();
                return;
            default: process();
        }
    }
    // Sends the new orders; only LIS sessions have some.
    virtual asio::awaitable<std::expected<void, std::string>> send_new_orders() {
        co_return std::unexpected("no order book");
    }

    static std::vector<std::string> record_texts(const io::Transfer& t) {
        std::vector<std::string> out;
        out.reserve(t.records.size());
        for (const auto& r : t.records) {
            out.push_back(lisbench::to_string(r));
        }
        return out;
    }

    [[nodiscard]] asio::any_io_executor m_executor() const { return executor_; }

    LinkRunner* link(std::string_view role) {
        for (auto& l : links_) {
            if (l->status().role == role) {
                return l.get();
            }
        }
        return links_.empty() ? nullptr : links_.front().get();
    }

    void log(std::string text, std::vector<std::string> lines = {}) {
        json e = {{"t", clock_text()}, {"text", std::move(text)}, {"lines", std::move(lines)}};
        manager_.publish(config_.name, "log", e);
        log_.push_back(std::move(e));
        while (log_.size() > log_keep) {
            log_.pop_front();
        }
    }
    void problem(std::string text) {
        status_.last_problem = std::format("{} {}", clock_text(), text);
        log("problem: " + text);
        publish_status();
    }
    void activity(bool in) {
        ++(in ? status_.messages_in : status_.messages_out);
        status_.last_activity = clock_text();
        publish_status();
    }
    void publish_status() const { manager_.publish(config_.name, "status", to_json(status())); }

    // Waits until woken (a transfer came, or stop) or the time is up.
    asio::awaitable<void> wait(milliseconds d) {
        asio::steady_timer t{m_executor(), d};
        (void)co_await (wake_.async_wait(use_tuple) || t.async_wait(use_tuple));
        if (!stopping_) {
            wake_.expires_at(asio::steady_timer::time_point::max());
        }
    }
    void wake() { wake_.cancel(); }

    std::expected<lis02::Message, std::string> parse(const io::Transfer& t) {
        std::vector<std::string> records;
        records.reserve(t.records.size());
        for (const auto& r : t.records) {
            records.push_back(lisbench::to_string(r));
        }
        auto m = lis02::parse(records, {.text = text_, .strict = false});
        if (!m) {
            return std::unexpected(
                std::format("record {}: {}", m.error().record + 1, m.error().text));
        }
        return std::move(*m);
    }

    static std::vector<std::string> printable_records(const io::Transfer& t) {
        std::vector<std::string> out;
        out.reserve(t.records.size());
        for (const auto& r : t.records) {
            out.push_back(printable(r));
        }
        return out;
    }

    // A closed hierarchy of two classes in this file; accessors would only add noise.
    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes)
    Manager& manager_;
    asio::any_io_executor executor_;
    SessionConfig config_;
    lis02::TextOptions text_;
    std::vector<std::unique_ptr<LinkRunner>> links_{};
    bool stopping_{false};
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)

private:
    using Alive = std::weak_ptr<const bool>;  // expired: the instance is gone
    using Engine = std::shared_ptr<RuleEngine>;

    [[nodiscard]] bool has_link(std::string_view role) const {
        return std::ranges::any_of(links_,
                                   [role](const auto& l) { return l->status().role == role; });
    }
    [[nodiscard]] bool current(const Engine& e) const { return active_ && engine_ == e; }

    void rules_changed() {
        auto j = scenario_report();
        j.erase("events");
        if (auto text = j.dump(); text != last_report_) {
            last_report_ = std::move(text);
            manager_.publish(config_.name, "scenario", j);
        }
    }

    const Rule* match(const RuleInput& in) {
        if (!active_) {
            return nullptr;
        }
        const auto* rule = engine_->match(in);
        if (rule != nullptr) {
            log(std::format("scenario, {}: {}", rule->id, to_string(rule->action)));
        }
        rules_changed();
        return rule;
    }

    void install_hooks(LinkRunner& l) {
        l.hooks({
            .unit = [this, &l](const io::Unit& u) { return on_unit(l, u); },
            .connected =
                [this, &l] {
                    return match({.on = RuleEvent::connect, .link = l.status().role}) == nullptr;
                },
            .send = [this, &l](const std::vector<std::string>& records)
                -> std::expected<milliseconds, std::string> {
                const auto m = active_
                                   ? lis02::parse(records, {.text = text_, .strict = false})
                                   : std::expected<lis02::Message, lis02::Error>{lis02::Message{}};
                const auto* r = match(
                    {.on = RuleEvent::send, .link = l.status().role, .message = m ? &*m : nullptr});
                if (r == nullptr) {
                    return milliseconds{0};
                }
                if (r->action == RuleAction::delay) {
                    return r->delay;
                }
                if (r->action == RuleAction::disconnect) {
                    l.drop();
                }
                return std::unexpected(std::format("held back by the scenario ({})", r->id));
            },
        });
    }

    std::optional<io::Intervention> on_unit(const LinkRunner& l, const io::Unit& u) {
        RuleInput in{.link = l.status().role, .frame = u.frame};
        switch (u.kind) {
            case io::Unit::Kind::reply_to_enq: in.on = RuleEvent::enq; break;
            case io::Unit::Kind::reply_to_frame: in.on = RuleEvent::frame; break;
            case io::Unit::Kind::frame: in.on = RuleEvent::send_frame; break;
            default: return std::nullopt;
        }
        const auto* r = match(in);
        if (r == nullptr) {
            return std::nullopt;
        }
        using Action = io::Intervention::Action;
        switch (r->action) {
            case RuleAction::ignore: return io::Intervention{.action = Action::drop};
            case RuleAction::nak: return io::Intervention{.action = Action::nak};
            case RuleAction::delay:
                return io::Intervention{.action = Action::delay, .delay = r->delay};
            case RuleAction::disconnect: return io::Intervention{.action = Action::disconnect};
            case RuleAction::corrupt: return io::Intervention{.action = Action::corrupt};
            case RuleAction::oversize:
                return io::Intervention{.action = Action::oversize, .size = r->size};
            case RuleAction::abort: return io::Intervention{.action = Action::abort};
            default: return std::nullopt;
        }
    }

    asio::awaitable<void> later(milliseconds d, std::function<void()> process, Engine engine,
                                Alive alive) {
        co_await sleep_for(d);
        if (!alive.expired() && current(engine)) {
            process();
        }
    }

    asio::awaitable<std::expected<void, std::string>> send_records(LinkRunner* to,
                                                                   std::vector<std::string> records,
                                                                   Alive alive) {
        auto r = co_await to->send(records);
        if (!alive.expired() && r) {
            activity(false);
            journal("out", to->status().role, records);
        }
        co_return r;
    }

    asio::awaitable<void> reply(LinkRunner& to, Rule rule, Engine engine, Alive alive) {
        co_await sleep_for(rule.delay);
        if (alive.expired() || !current(engine)) {
            co_return;
        }
        const auto r = co_await send_records(&to, std::move(rule.records), alive);
        if (!alive.expired() && !r) {
            problem(std::format("scenario, {}: reply not delivered: {}", rule.id, r.error()));
        }
    }

    asio::awaitable<void> start_scenario(Engine engine, Alive alive) {
        const auto& start = *engine->scenario().start;
        co_await sleep_for(start.after);
        auto* to = alive.expired() ? nullptr : link(start.link.empty() ? "orders" : start.link);
        while (!alive.expired() && current(engine) && !to->connected()) {
            co_await sleep_for(milliseconds{20});
        }
        if (alive.expired() || !current(engine)) {
            co_return;
        }
        const auto r = start.orders ? co_await send_new_orders()
                                    : co_await send_records(to, start.records, alive);
        if (alive.expired() || !current(engine)) {
            co_return;
        }
        engine->start_result(r.has_value(), r ? "message delivered" : r.error());
        rules_changed();
    }

    asio::steady_timer wake_;
    SessionStatus status_{};
    std::deque<json> log_{};
    Engine engine_{};
    bool active_{false};
    std::string last_report_{};
    std::shared_ptr<const bool> alive_{std::make_shared<const bool>(true)};
};

// --- LIS simulator -----------------------------------------------------------------

class LisInstance final : public Instance {
public:
    LisInstance(Manager& m, asio::any_io_executor ex, SessionConfig c, lis02::TextOptions text,
                lis01::Timing timing, OrderBook book)
        : Instance{m, std::move(ex), std::move(c), text, timing}, book_{std::move(book)} {
        for (auto& l : links_) {
            auto* raw = l.get();
            l->on_transfer([this, raw](const io::Transfer& t) { received(*raw, t); });
            l->on_warning([this](const std::string& w) { log("link: " + w); });
            l->on_note([this](const std::string& w) { log(w); });
        }
    }

    [[nodiscard]] json state() const override { return book_.to_json(); }
    [[nodiscard]] OrderBook& book() noexcept { return book_; }

    void reset_type() override {
        if (auto seed = seed_book(config_.lis)) {
            book_ = std::move(*seed);
        } else {
            book_.clear();
            problem(seed.error());
        }
        changed();
    }

    void changed() {
        if (auto r = save_book(book_, manager_.state_file(config_.name)); !r) {
            problem(r.error());
        }
        manager_.publish(config_.name, "book", book_.to_json());
    }

    // Sends a message on the orders link; item states change on delivery only.
    asio::awaitable<void> deliver(Outgoing out, std::string what) {
        (void)co_await delivered(std::move(out), std::move(what));
    }

    asio::awaitable<std::expected<void, std::string>> delivered(Outgoing out, std::string what) {
        auto* l = link("orders");
        if (l == nullptr) {
            co_return std::unexpected("no link");
        }
        log(std::format("sending {}", what), out.records);
        const auto r = co_await l->send(out.records);
        if (!r) {
            problem(std::format("{} not delivered: {}", what, r.error()));
            co_return r;
        }
        activity(false);
        journal("out", l->status().role, out.records);
        if (!out.items.empty()) {  // "no order" changes nothing: no need to write the state file
            book_.delivered(out);
            changed();
        }
        co_return r;
    }

protected:
    asio::awaitable<std::expected<void, std::string>> send_new_orders() override {
        auto out = book_.orders({});
        if (!out) {
            co_return std::unexpected("nothing new to send");
        }
        co_return co_await delivered(std::move(*out), "orders");
    }

    asio::awaitable<void> work() override {
        log(std::format("LIS simulator started ({} specimens in the order book)",
                        book_.specimens().size()));
        while (!stopping_) {
            co_await wait(std::chrono::hours{1});
        }
    }

private:
    void received(LinkRunner& from, const io::Transfer& t) {
        activity(true);
        if (t.records.empty()) {
            log(std::format("{}: empty transfer", from.status().role));
            return;
        }
        log(std::format("{}: received {} records{}", from.status().role, t.records.size(),
                        t.complete ? "" : " (INCOMPLETE: " + t.reason + ")"),
            printable_records(t));
        journal("in", from.status().role, record_texts(t), t.complete);
        react(from, t, [this, t] { process(t); });
    }

    void process(const io::Transfer& t) {
        auto m = parse(t);
        if (!m) {
            problem(m.error());
            return;
        }
        auto h = book_.receive(*m, config_.lis.unsolicited);
        for (const auto& n : h.notes) {
            log(n);
        }
        if (h.changed) {
            changed();
        }
        if (h.query && config_.lis.answer_queries) {
            auto answer = book_.answer(*h.query, h.query_all, config_.lis.no_order_reply);
            asio::co_spawn(m_executor(), deliver(std::move(answer), "query answer"),
                           asio::detached);
        }
    }

    OrderBook book_;
};

// --- instrument simulator --------------------------------------------------------

class DeviceInstance final : public Instance {
public:
    DeviceInstance(Manager& m, asio::any_io_executor ex, const SessionConfig& c,
                   lis02::TextOptions text, lis01::Timing timing, const Catalog& catalog)
        : Instance{m, std::move(ex), c, text, timing}, model_{c.device, catalog, c.name} {
        auto& l = *links_.front();
        l.on_transfer([this, &l](const io::Transfer& t) {
            activity(true);
            log(std::format("received {} records", t.records.size()), printable_records(t));
            journal("in", l.status().role, record_texts(t), t.complete);
            react(l, t, [this, t] {
                inbox_.push_back(t);
                wake();
            });
        });
        l.on_warning([this](const std::string& w) { log("link: " + w); });
        l.on_note([this](const std::string& w) { log(w); });
    }

    [[nodiscard]] json state() const override {
        json list = json::array();
        for (const auto& s : recent_) {
            list.push_back({{"id", s.id},
                            {"state", to_string(s.state)},
                            {"tests", s.tests},
                            {"values", s.values},
                            {"note", s.note}});
        }
        return {{"specimens", std::move(list)}};
    }

    // Done between specimens: a specimen being worked on holds a reference.
    void reset_type() override {
        reset_pending_ = true;
        wake();
    }

protected:
    asio::awaitable<void> work() override {
        auto& l = *links_.front();
        log(std::format(
            "instrument simulator started, mode {}",
            config_.device.mode == DeviceMode::unsolicited ? "unsolicited" : "host query"));
        while (!stopping_) {
            if (reset_pending_) {
                reset_pending_ = false;
                recent_.clear();
                inbox_.clear();
                model_ = DeviceModel{config_.device, manager_.catalog(), config_.name};
                manager_.publish(config_.name, "specimens", state());
            }
            if (!l.connected()) {
                co_await wait(milliseconds{200});
                continue;
            }
            DeviceSpecimen s;
            if (!model_.next(s)) {
                log("all specimens of the list are done");
                while (!stopping_ && !reset_pending_) {
                    co_await wait(std::chrono::hours{1});
                }
                continue;
            }
            recent_.push_back(s);
            co_await work_on(&l);
            co_await wait(config_.device.interval);
        }
    }

private:
    DeviceSpecimen& current() { return recent_.back(); }

    void update(SpecimenState st, std::string note = {}) {
        current().state = st;
        current().note = std::move(note);
        while (recent_.size() > specimens_keep) {
            recent_.pop_front();
        }
        manager_.publish(config_.name, "specimens", state());
    }

    asio::awaitable<void> work_on(LinkRunner* link) {
        auto& l = *link;
        auto& s = current();
        update(SpecimenState::queued);
        if (config_.device.mode == DeviceMode::host_query) {
            inbox_.clear();
            const auto q = model_.query(s);
            log(std::format("{}: query", s.id), q);
            if (const auto r = co_await l.send(q); !r) {
                update(SpecimenState::failed, "query not delivered: " + r.error());
                co_return;
            }
            activity(false);
            journal("out", l.status().role, q);
            update(SpecimenState::queried);
            const auto until = std::chrono::steady_clock::now() + config_.device.query_timeout;
            std::optional<lis02::Message> answer;
            while (!stopping_ && !answer && std::chrono::steady_clock::now() < until) {
                if (inbox_.empty()) {
                    co_await wait(std::chrono::duration_cast<milliseconds>(
                        until - std::chrono::steady_clock::now()));
                    continue;
                }
                auto t = std::move(inbox_.front());
                inbox_.pop_front();
                if (auto m = parse(t)) {
                    answer = std::move(*m);
                } else {
                    problem(m.error());
                }
            }
            if (!answer) {
                update(SpecimenState::timed_out, "no answer to the query");
                co_return;
            }
            current().tests = DeviceModel::ordered_tests(*answer, current().id);
            if (current().tests.empty()) {
                update(SpecimenState::no_order, "the LIS has no order");
                co_return;
            }
            update(SpecimenState::ordered);
        }
        update(SpecimenState::measuring);
        co_await wait(config_.device.measure_time);
        if (stopping_) {
            co_return;
        }
        const auto results = model_.results(current());
        log(std::format("{}: results", current().id), results);
        if (const auto r = co_await l.send(results); !r) {
            update(SpecimenState::failed, "results not delivered: " + r.error());
            co_return;
        }
        activity(false);
        journal("out", l.status().role, results);
        update(SpecimenState::reported);
    }

    DeviceModel model_;
    std::deque<DeviceSpecimen> recent_{};
    std::deque<io::Transfer> inbox_{};
    bool reset_pending_{false};
};

// --- gateway ------------------------------------------------------------------------

// Forwards whole messages between the instrument side and the LIS side; the
// records go on unchanged, only the low-level protocol differs. Strict, with
// nothing stored: while one side is not connected, the other refuses new
// messages (LIS01-A2: ENQ answered with NAK, so the sender keeps the message
// and tries again). A side without LIS01-A2 cannot refuse: what arrives then
// is reported and dropped. A message that came incomplete is not forwarded.
class GatewayInstance final : public Instance {
public:
    GatewayInstance(Manager& m, asio::any_io_executor ex, const SessionConfig& c,
                    lis02::TextOptions text, lis01::Timing timing)
        : Instance{m, std::move(ex), c, text, timing} {
        for (const auto* role : {"instrument", "lis"}) {
            auto* from = link(role);
            from->on_transfer([this, from](const io::Transfer& t) { received(*from, t); });
            from->on_warning(
                [this, role](const std::string& w) { log(std::format("{} side: {}", role, w)); });
            from->on_note([this](const std::string& w) { log(w); });
        }
        links_changed();
    }

    [[nodiscard]] json state() const override { return state_json(forwarded_, not_forwarded_); }

    void reset_type() override {
        forwarded_ = {};
        not_forwarded_ = 0;
        manager_.publish(config_.name, "gateway", state());
    }

    static json state_json(const std::array<std::size_t, 2>& forwarded, std::size_t not_forwarded) {
        return {{"forwarded", {{"instrument", forwarded[0]}, {"lis", forwarded[1]}}},
                {"not_forwarded", not_forwarded}};
    }

protected:
    asio::awaitable<void> work() override {
        log(std::format("gateway started: instrument side {}, LIS side {}",
                        to_string(link("instrument")->low_level()),
                        to_string(link("lis")->low_level())));
        while (!stopping_) {
            co_await wait(std::chrono::hours{1});
        }
    }

    void links_changed() override {
        for (const auto* role : {"instrument", "lis"}) {
            auto* side = link(role);
            const auto* other_role = std::string_view{role} == "lis" ? "instrument" : "lis";
            const bool ready = link(other_role)->connected();
            side->set_receiver_ready(ready);
            auto& told = refusing_[std::string_view{role} == "lis" ? 1 : 0];
            if (ready == !told) {
                continue;
            }
            told = !ready;
            if (side->low_level() != LowLevel::lis01_a2) {
                continue;  // cannot refuse; drops are logged per message
            }
            log(ready ? std::format("{} side connected: the {} side accepts messages again",
                                    other_role, role)
                      : std::format("{} side not connected: the {} side answers ENQ with NAK",
                                    other_role, role));
        }
    }

private:
    void received(LinkRunner& from, const io::Transfer& t) {
        const auto& role = from.status().role;
        const bool up = role == "instrument";
        auto* to = link(up ? "lis" : "instrument");
        activity(true);
        if (t.records.empty()) {
            return;  // ENQ ... EOT without frames: nothing to forward
        }
        journal("in", role, record_texts(t), t.complete);
        const auto direction = std::format("{} -> {}", role, to->status().role);
        if (!t.complete) {
            ++not_forwarded_;
            problem(std::format("{}: incomplete message not forwarded ({})", direction, t.reason));
            return;
        }
        if (!to->connected()) {
            ++not_forwarded_;
            problem(std::format("{}: {} records dropped, the {} side is not connected", direction,
                                t.records.size(), to->status().role));
            return;
        }
        auto records = record_texts(t);
        log(std::format("{}: {} records", direction, records.size()), printable_records(t));
        asio::co_spawn(m_executor(), forward(to, std::move(records), direction, up ? 0 : 1),
                       asio::detached);
    }

    asio::awaitable<void> forward(LinkRunner* to, std::vector<std::string> records,
                                  std::string direction, std::size_t from) {
        if (const auto r = co_await to->send(records); !r) {
            ++not_forwarded_;
            problem(std::format("{}: not delivered: {}", direction, r.error()));
            co_return;
        }
        journal("out", to->status().role, records);
        ++forwarded_.at(from);
        activity(false);
        manager_.publish(config_.name, "gateway", state());
    }

    std::array<std::size_t, 2> forwarded_{};  // by source: instrument, lis
    std::size_t not_forwarded_{0};
    std::array<bool, 2> refusing_{};  // logged: instrument side, lis side
};

// --- manager -------------------------------------------------------------------------

Manager::Manager(asio::any_io_executor executor, ManagerOptions options, EventSink sink)
    : executor_{std::move(executor)}, options_{std::move(options)}, sink_{std::move(sink)} {
    std::error_code ec;
    fs::create_directories(session_dir(), ec);
    if (const auto c = load_catalog(options_.data_dir / "catalog.yaml")) {
        catalog_ = *c;
    }
}

Manager::~Manager() = default;

fs::path Manager::session_dir() const {
    return options_.data_dir / "sessions";
}

fs::path Manager::session_file(std::string_view name) const {
    return session_dir() / (std::string{name} + ".yaml");
}

fs::path Manager::state_file(std::string_view name) const {
    return session_dir() / (std::string{name} + ".state.json");
}

void Manager::publish(std::string_view session, std::string_view kind, const json& data) const {
    if (sink_) {
        sink_(session, kind, data);
    }
}

std::vector<SessionStatus> Manager::list() const {
    std::vector<SessionStatus> out;
    std::error_code ec;
    std::set<std::string> names;
    for (const auto& e : fs::directory_iterator{session_dir(), ec}) {
        const auto file = e.path().filename().string();
        if (e.is_regular_file() && file.ends_with(".yaml") && !file.ends_with(".state.yaml")) {
            names.insert(file.substr(0, file.size() - 5));
        }
    }
    for (const auto& [name, inst] : instances_) {
        names.insert(name);
    }
    for (const auto& name : names) {
        if (const auto it = instances_.find(name); it != instances_.end()) {
            out.push_back(it->second->status());
            continue;
        }
        SessionStatus s{.name = name, .reset_epoch = reset_epoch(name)};
        if (const auto c = config(name)) {
            s.type = c->type;
            for (const auto& l : c->links) {
                s.links.push_back({.role = l.role, .label = l.label(), .state = LinkState::closed});
            }
        } else {
            s.state = RunState::failed;
            s.error = c.error();
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::expected<SessionConfig, std::string> Manager::config(std::string_view name) const {
    if (!valid_session_name(name)) {
        return std::unexpected(std::format("'{}' is not a valid session name", name));
    }
    std::error_code ec;
    if (!fs::exists(session_file(name), ec)) {
        return std::unexpected(std::format("no session {}", name));
    }
    return load_session(session_file(name));
}

std::expected<void, std::string> Manager::save(const SessionConfig& c) {
    if (!valid_session_name(c.name)) {
        return std::unexpected(std::format("'{}' is not a valid session name", c.name));
    }
    if (running(c.name)) {
        return std::unexpected(std::format("{} is running; stop it before changing it", c.name));
    }
    const auto text = to_yaml(c);
    if (auto check = parse_session(text); !check) {
        return std::unexpected(check.error());  // the file must read back as written
    }
    const auto file = session_file(c.name);
    auto tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp);
        out << text;
        if (!out) {
            return std::unexpected(std::format("cannot write {}", tmp.string()));
        }
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    return {};
}

std::expected<void, std::string> Manager::remove(std::string_view name) {
    if (!valid_session_name(name)) {
        return std::unexpected(std::format("'{}' is not a valid session name", name));
    }
    if (running(name)) {
        return std::unexpected(std::format("{} is running", name));
    }
    std::error_code ec;
    if (!fs::remove(session_file(name), ec)) {
        return std::unexpected(std::format("no session {}", name));
    }
    fs::remove(state_file(name), ec);
    journals_.erase(std::string{name});
    return {};
}

std::expected<void, std::string> Manager::save_catalog(Catalog c) {
    const auto text = to_yaml(c);
    if (auto check = parse_catalog(text); !check) {
        return std::unexpected(check.error());
    }
    const auto file = options_.data_dir / "catalog.yaml";
    auto tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp);
        out << text;
        if (!out) {
            return std::unexpected(std::format("cannot write {}", tmp.string()));
        }
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    catalog_ = std::move(c);
    return {};
}

bool Manager::running(std::string_view name) const {
    return instances_.contains(name);
}

std::expected<void, std::string> Manager::start(std::string_view name) {
    if (running(name)) {
        return std::unexpected(std::format("{} is running already", name));
    }
    auto c = config(name);
    if (!c) {
        return std::unexpected(c.error());
    }
    // Two sessions cannot share a serial port or a listening TCP port.
    for (const auto& [other, inst] : instances_) {
        for (const auto& mine : c->links) {
            for (const auto& theirs : inst->config().links) {
                const auto r = resource_of(mine);
                if (!r.empty() && r == resource_of(theirs)) {
                    return std::unexpected(std::format("{} is used by session {}", r, other));
                }
            }
        }
    }
    lis02::TextOptions text;
    auto timing = c->fast_timing ? lis01::fast_test_timing() : lis01::Timing{};
    if (!c->profile.empty()) {
        const auto p = sim::load_profile(c->profile, options_.profile_search);
        if (!p) {
            return std::unexpected(p.error());
        }
        text = p->text;
        sim::apply(*p, timing);
    }
    std::unique_ptr<Instance> inst;
    if (c->type == SessionType::lis) {
        std::error_code ec;
        auto book =
            fs::exists(state_file(name), ec) ? load_book(state_file(name)) : seed_book(c->lis);
        if (!book) {
            return std::unexpected(book.error());
        }
        inst = std::make_unique<LisInstance>(*this, executor_, *c, text, timing, std::move(*book));
    } else if (c->type == SessionType::gateway) {
        inst = std::make_unique<GatewayInstance>(*this, executor_, *c, text, timing);
    } else {
        inst = std::make_unique<DeviceInstance>(*this, executor_, *c, text, timing, catalog_);
    }
    auto* raw = inst.get();
    instances_.emplace(std::string{name}, std::move(inst));
    asio::co_spawn(executor_, raw->run(), asio::detached);
    publish(name, "status", to_json(raw->status()));
    return {};
}

void Manager::stop(std::string_view name) {
    if (const auto it = instances_.find(name); it != instances_.end()) {
        it->second->stop();
    }
}

void Manager::stop_all() {
    for (const auto& [name, inst] : instances_) {
        inst->stop();
    }
}

void Manager::finished(std::string_view name) {
    // After the instance's coroutine has returned, not inside it.
    asio::post(executor_, [this, n = std::string{name}] {
        instances_.erase(n);
        if (const auto c = config(n)) {
            SessionStatus s{.name = n,
                            .type = c->type,
                            .state = RunState::stopped,
                            .reset_epoch = reset_epoch(n)};
            for (const auto& l : c->links) {
                s.links.push_back({.role = l.role, .label = l.label(), .state = LinkState::closed});
            }
            publish(n, "status", to_json(s));
        }
    });
}

std::expected<json, std::string> Manager::details(std::string_view name) const {
    auto c = config(name);
    if (!c) {
        return std::unexpected(c.error());
    }
    json j = {{"config", config_json(*c)}, {"config_yaml", to_yaml(*c)}};
    if (const auto it = instances_.find(name); it != instances_.end()) {
        j["status"] = to_json(it->second->status());
        j["log"] = it->second->recent_log();
        j["state"] = it->second->state();
    } else {
        SessionStatus s{
            .name = std::string{name}, .type = c->type, .reset_epoch = reset_epoch(name)};
        for (const auto& l : c->links) {
            s.links.push_back({.role = l.role, .label = l.label(), .state = LinkState::closed});
        }
        j["status"] = to_json(s);
        j["log"] = json::array();
        if (c->type == SessionType::lis) {
            std::error_code ec;
            auto book =
                fs::exists(state_file(name), ec) ? load_book(state_file(name)) : seed_book(c->lis);
            j["state"] = book ? book->to_json() : json::object();
        } else if (c->type == SessionType::gateway) {
            j["state"] = GatewayInstance::state_json({}, 0);
        } else {
            j["state"] = json{{"specimens", json::array()}};
        }
    }
    return j;
}

std::expected<void, std::string> Manager::edit_book(std::string_view name, const BookEdit& edit) {
    if (const auto it = instances_.find(name); it != instances_.end()) {
        auto* lis = dynamic_cast<LisInstance*>(it->second.get());
        if (lis == nullptr) {
            return std::unexpected(std::format("{} is not a LIS session", name));
        }
        if (auto r = edit(lis->book()); !r) {
            return r;
        }
        lis->changed();
        return {};
    }
    const auto c = config(name);
    if (!c) {
        return std::unexpected(c.error());
    }
    if (c->type != SessionType::lis) {
        return std::unexpected(std::format("{} is not a LIS session", name));
    }
    auto book = load_book(state_file(name));
    if (!book) {
        return std::unexpected(book.error());
    }
    if (auto r = edit(*book); !r) {
        return r;
    }
    if (auto r = save_book(*book, state_file(name)); !r) {
        return r;
    }
    publish(name, "book", book->to_json());
    return {};
}

std::expected<void, std::string> Manager::send_orders(std::string_view name,
                                                      const std::vector<std::string>& specimens) {
    const auto it = instances_.find(name);
    auto* lis = it == instances_.end() ? nullptr : dynamic_cast<LisInstance*>(it->second.get());
    if (lis == nullptr) {
        return std::unexpected(std::format("start LIS session {} first", name));
    }
    auto out = lis->book().orders(specimens);
    if (!out) {
        return std::unexpected("nothing new to send");
    }
    asio::co_spawn(executor_, lis->deliver(std::move(*out), "orders"), asio::detached);
    return {};
}

std::expected<void, std::string> Manager::cancel_item(std::string_view name,
                                                      const std::string& specimen,
                                                      const std::string& test) {
    const auto it = instances_.find(name);
    auto* lis = it == instances_.end() ? nullptr : dynamic_cast<LisInstance*>(it->second.get());
    if (lis == nullptr) {
        return std::unexpected(std::format("start LIS session {} first", name));
    }
    auto out = lis->book().cancel(specimen, test);
    if (!out) {
        return std::unexpected(out.error());
    }
    asio::co_spawn(executor_, lis->deliver(std::move(*out), "cancellation"), asio::detached);
    return {};
}

std::vector<std::string> Manager::autostart() {
    std::vector<std::string> errors;
    for (const auto& s : list()) {
        const auto c = config(s.name);
        if (!c || !c->autostart || running(s.name)) {
            continue;
        }
        if (auto r = start(s.name); !r) {
            errors.push_back(std::format("{}: {}", s.name, r.error()));
        }
    }
    return errors;
}

std::uint64_t Manager::reset_epoch(std::string_view name) const {
    const auto it = journals_.find(name);
    return it == journals_.end() ? 0 : it->second.epoch;
}

std::expected<void, std::string> Manager::reset(std::string_view name, ResetOptions options) {
    const auto c = config(name);
    if (!c) {
        return std::unexpected(c.error());
    }
    std::optional<OrderBook> seed;
    if (c->type == SessionType::lis) {
        auto b = seed_book(c->lis);
        if (!b) {
            return std::unexpected(b.error());
        }
        seed = std::move(*b);
    }
    auto& j = journals_[std::string{name}];
    j.entries.clear();
    ++j.epoch;
    if (const auto it = instances_.find(name); it != instances_.end()) {
        it->second->reset(options);  // the instance writes the state file itself
    } else if (seed) {
        if (auto r = save_book(*seed, state_file(name)); !r) {
            return r;
        }
        publish(name, "book", seed->to_json());
    }
    publish(name, "reset", json{{"reset_epoch", j.epoch}});
    return {};
}

std::expected<void, std::string> Manager::activate(std::string_view name, RuleScenario scenario) {
    const auto it = instances_.find(name);
    if (it == instances_.end()) {
        return std::unexpected(std::format("start session {} first", name));
    }
    if (it->second->config().type == SessionType::gateway) {
        return std::unexpected("a gateway passes messages on, it has no scenarios");
    }
    return it->second->activate(std::move(scenario));
}

std::expected<void, std::string> Manager::deactivate(std::string_view name) {
    const auto it = instances_.find(name);
    if (it == instances_.end()) {
        return std::unexpected(std::format("session {} is not running", name));
    }
    it->second->deactivate();
    return {};
}

std::expected<json, std::string> Manager::scenario_report(std::string_view name) const {
    const auto it = instances_.find(name);
    if (it == instances_.end()) {
        return std::unexpected(std::format("session {} is not running", name));
    }
    return it->second->scenario_report();
}

void Manager::journal(std::string_view session, std::string_view dir, std::string_view link,
                      const std::vector<std::string>& records, bool complete,
                      const lis02::TextOptions& text) {
    json list = json::array();
    const auto m = lis02::parse(records, {.text = text, .strict = false});
    for (std::size_t i = 0; i < records.size(); ++i) {
        json fields = json::array();
        if (m && i < m->records.size()) {
            for (const auto& f : m->records[i].fields) {
                json repeats = json::array();
                for (const auto& r : f) {
                    repeats.push_back(r);
                }
                fields.push_back(std::move(repeats));
            }
        }
        list.push_back({{"type", records[i].empty() ? std::string{} : records[i].substr(0, 1)},
                        {"text", records[i]},
                        {"fields", std::move(fields)}});
    }
    json e = {{"seq", ++last_seq_}, {"t", clock_text()},    {"dir", dir},
              {"link", link},       {"complete", complete}, {"records", std::move(list)}};
    auto& j = journals_[std::string{session}];
    j.entries.push_back(e);
    while (j.entries.size() > options_.journal_keep) {
        j.entries.pop_front();
    }
    publish(session, "message", e);
}

std::expected<json, std::string> Manager::messages(std::string_view name,
                                                   const MessageFilter& filter) const {
    if (const auto c = config(name); !c) {
        return std::unexpected(c.error());
    }
    json list = json::array();
    std::uint64_t epoch = 0;
    if (const auto it = journals_.find(name); it != journals_.end()) {
        epoch = it->second.epoch;
        for (const auto& e : it->second.entries) {
            if (e["seq"].get<std::uint64_t>() <= filter.since ||
                (!filter.dir.empty() && e["dir"] != filter.dir) ||
                (!filter.link.empty() && e["link"] != filter.link)) {
                continue;
            }
            list.push_back(e);
        }
    }
    return json{{"reset_epoch", epoch}, {"last_seq", last_seq_}, {"messages", std::move(list)}};
}

std::expected<json, std::string> Manager::items(std::string_view name,
                                                const ItemFilter& filter) const {
    const auto d = details(name);
    if (!d) {
        return std::unexpected(d.error());
    }
    if ((*d)["config"]["type"] != "lis") {
        return std::unexpected(std::format("{} is not a LIS session", name));
    }
    const auto book = OrderBook::from_json((*d)["state"]);
    if (!book) {
        return std::unexpected(book.error());
    }
    return json{{"reset_epoch", reset_epoch(name)}, {"items", item_list(*book, filter)}};
}

}  // namespace lisbench::session
