#pragma once

// Runs a link over a real byte stream (TCP socket or serial port): a
// lis01::Link, or an UnframedLink for a link without LIS01-A2.
//
// Everything happens on one executor: the session must be used from the
// io_context thread it was created on. run() returns when the connection is
// gone; afterwards every message that was submitted has a result.

#include <asio.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "lisbench/io/endpoint.hpp"
#include "lisbench/io/faults.hpp"
#include "lisbench/lis01_link.hpp"
#include "lisbench/unframed.hpp"

namespace lisbench::io {

using Stream = std::variant<asio::ip::tcp::socket, asio::serial_port>;

enum class Direction : std::uint8_t { in, out };

struct WireEvent {
    Direction direction{};
    std::chrono::system_clock::time_point at{};
    bytes data{};
    std::optional<Fault> fault{};  // out: the fault that changed these bytes
};

// One received transfer, ENQ .. EOT (or until it broke off). complete means
// "ended by EOT". A sender that gives up also sends EOT, so whether the
// message is whole can only be told from its content (the L record).
struct Transfer {
    std::vector<bytes> records{};
    bool complete{false};
    std::string reason{};
};

// One unit the link is about to send (LIS01-A2 only), for a handler that
// changes the behaviour while the session runs. Faults act before it.
struct Unit {
    enum class Kind : std::uint8_t { reply_to_enq, reply_to_frame, enq, frame, eot };
    Kind kind{};
    // reply_to_frame, frame: which frame of the message, 1-based; a repeated
    // frame keeps its number. A reply is always the ACK, not the link's own NAK.
    std::size_t frame{0};
};

struct Intervention {
    enum class Action : std::uint8_t { drop, nak, corrupt, delay, oversize, abort, disconnect };
    Action action{};
    milliseconds delay{0};
    std::size_t size{0};  // oversize: characters of text in the frame
};

// The frame with its text filled up to that many characters, checksum correct.
[[nodiscard]] bytes oversized(bytes_view frame, std::size_t text_size);

struct SessionHandlers {
    std::function<std::optional<Intervention>(const Unit&)> on_unit;
    std::function<void(const WireEvent&)> on_wire;
    std::function<void(const Transfer&)> on_transfer;
    std::function<void(const std::string&)> on_warning;
    // Bytes dropped before the first ENQ after the port opened (optional).
    std::function<void(const std::string&)> on_note;
};

struct SessionOptions {
    lis01::Role role{lis01::Role::instrument};
    lis01::Timing timing{};
    std::vector<Fault> faults{};  // LIS01-A2 only
    LowLevel low_level{LowLevel::lis01_a2};
};

// Fault injection works on LIS01-A2 frames and handshake bytes.
[[nodiscard]] std::expected<void, std::string> check(const SessionOptions& options);

class Session {
public:
    Session(Stream stream, SessionOptions options, SessionHandlers handlers);
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;
    ~Session() = default;

    asio::awaitable<void> run();

    lis01::MessageId submit(const lis01::Message& message);
    // Submits and waits for the result of this message.
    asio::awaitable<lis01::Outcome> send(lis01::Message message);
    // Next received transfer, or nullopt after the timeout or disconnect.
    asio::awaitable<std::optional<Transfer>> receive(std::chrono::milliseconds timeout);

    // false: an ENQ is answered with NAK (LIS01-A2; without it there is no
    // way to refuse, see UnframedLink).
    void set_receiver_ready(bool ready);

    // Closes the stream; run() then finishes.
    void stop();
    [[nodiscard]] bool running() const noexcept { return !closing_; }

private:
    asio::awaitable<void> read_loop();
    asio::awaitable<void> write_loop();
    asio::awaitable<void> timer_loop();
    void dispatch(const lis01::Events& events);
    // false: nothing goes out (dropped, aborted or disconnected).
    bool intervene(Outgoing& out);
    void notify();
    void close_stream();

    template <typename F>
    decltype(auto) with_link(F&& f) {
        return std::visit(std::forward<F>(f), link_);
    }

    Stream stream_;
    std::variant<lis01::Link, UnframedLink> link_;
    FaultFilter faults_{};
    SessionHandlers handlers_{};

    asio::steady_timer link_timer_;
    lis01::TimerId armed_{0};
    asio::steady_timer write_wake_;
    asio::steady_timer wake_;  // waiters in send() / receive()

    std::deque<Outgoing> write_queue_{};
    std::map<lis01::MessageId, lis01::Outcome> results_{};
    // For on_unit: what came in since the last reply, the frame it was about,
    // and the frame sent last.
    bytes since_reply_{};
    bytes last_in_{};
    bytes last_out_{};
    std::size_t frame_in_{0};
    std::size_t frame_out_{0};
    bool abort_{false};
    std::deque<lis01::MessageId> unfinished_{};

    std::vector<bytes> records_{};
    std::deque<Transfer> transfers_{};
    bool closing_{false};
};

// Opening connections.
asio::awaitable<Stream> connect(Endpoint endpoint);
[[nodiscard]] asio::ip::tcp::acceptor make_acceptor(const asio::any_io_executor& executor,
                                                    const Tcp& tcp);
asio::awaitable<Stream> accept(
    asio::ip::tcp::acceptor&
        acceptor);  // NOLINT(cppcoreguidelines-avoid-reference-coroutine-parameters)

}  // namespace lisbench::io
