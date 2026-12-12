// Fetching links from the LIS host (docs/spec/features.md, 9.11): URL and
// network parsing, the answer's head and kind, and fetch() against a small
// HTTP server on the same event loop.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <format>
#include <string>

#include "lisbench/web/fetch.hpp"

using namespace lisbench;
using namespace std::chrono_literals;

namespace {

// The first bytes of a PNG and a JPEG file (PNG specification, 5.2; JFIF SOI marker).
const std::string png_bytes = std::string{"\x89PNG\r\n\x1a\n", 8} + std::string(1000, 'p');
const std::string jpeg_bytes = std::string{"\xFF\xD8\xFF\xE0", 4} + std::string(500, 'j');

std::vector<web::AllowedNet> nets(std::initializer_list<std::string_view> texts) {
    std::vector<web::AllowedNet> out;
    for (const auto t : texts) {
        out.push_back(web::parse_allowed_net(t).value());
    }
    return out;
}

// Answers each connection with `answer(target)`; a negative delay never answers.
struct TinyServer {
    asio::ip::tcp::acceptor acceptor;
    std::function<std::string(const std::string&)> answer;
    std::chrono::milliseconds delay{0};

    TinyServer(asio::io_context& io, std::function<std::string(const std::string&)> a)
        : acceptor{io, {asio::ip::make_address("127.0.0.1"), 0}}, answer{std::move(a)} {}

    [[nodiscard]] std::uint16_t port() const { return acceptor.local_endpoint().port(); }

    asio::awaitable<void> run() {
        while (true) {
            auto [ec, s] = co_await acceptor.async_accept(asio::as_tuple(asio::use_awaitable));
            if (ec) {
                co_return;
            }
            std::string in;
            std::array<char, 1024> buf{};
            while (!in.contains("\r\n\r\n")) {
                const auto [rec, n] = co_await s.async_read_some(
                    asio::buffer(buf), asio::as_tuple(asio::use_awaitable));
                if (rec) {
                    break;
                }
                in.append(buf.data(), n);
            }
            const auto target = in.substr(4, in.find(' ', 4) - 4);
            if (delay.count() != 0) {
                asio::steady_timer t{s.get_executor(), delay};
                co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
            }
            const auto out = answer(target);
            (void)co_await asio::async_write(s, asio::buffer(out),
                                             asio::as_tuple(asio::use_awaitable));
            s.close();
        }
    }
};

std::string ok(std::string_view type, const std::string& body) {
    return std::format("HTTP/1.1 200 OK\r\nContent-Type: {}\r\nContent-Length: {}\r\n\r\n{}", type,
                       body.size(), body);
}

web::FetchResult run_fetch(asio::io_context& io, std::string url,
                           std::vector<web::AllowedNet> allow, web::FetchLimits limits = {}) {
    web::FetchResult out;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            auto parsed = web::parse_http_url(url);
            REQUIRE(parsed);
            out = co_await web::fetch(*parsed, url, std::move(allow), limits);
        },
        asio::detached);
    io.restart();
    io.run_for(20s);
    return out;
}

}  // namespace

TEST_CASE("fetch: http URLs") {
    const auto u = web::parse_http_url("http://192.168.101.7:8085/abc_pv.jpg?x=1");
    REQUIRE(u);
    CHECK(u->host == "192.168.101.7");
    CHECK(u->port == 8085);
    CHECK(u->target == "/abc_pv.jpg?x=1");
    const auto d = web::parse_http_url("HTTP://Host-A");
    REQUIRE(d);
    CHECK(d->host == "Host-A");
    CHECK(d->port == 80);
    CHECK(d->target == "/");
    CHECK(web::parse_http_url("http://[::1]:81/x")->host == "::1");
    for (const auto* bad :
         {"https://h/x", "ftp://h/x", "http://", "http://h:0/", "http://h:99999/", "http://h:8a/",
          "http://user@h/", "http://h/x y", "h/x", "http://h/\r\nX: 1"}) {
        INFO(bad);
        CHECK_FALSE(web::parse_http_url(bad));
    }
}

TEST_CASE("fetch: allowed networks") {
    const auto lan = nets({"192.168.100.0/23"});
    CHECK(web::allowed(asio::ip::make_address("192.168.101.20"), lan));
    CHECK_FALSE(web::allowed(asio::ip::make_address("192.168.102.1"), lan));
    CHECK(web::allowed(asio::ip::make_address("10.1.2.3"), nets({"10.1.2.3"})));
    CHECK_FALSE(web::allowed(asio::ip::make_address("10.1.2.4"), nets({"10.1.2.3"})));
    CHECK(web::allowed(asio::ip::make_address("::1"), nets({"::1/128"})));
    CHECK_FALSE(web::allowed(asio::ip::make_address("127.0.0.1"), nets({"::1/128"})));
    CHECK_FALSE(web::allowed(asio::ip::make_address("127.0.0.1"), {}));
    // a host part beyond the prefix is a typing error, not a wider network
    for (const auto* bad :
         {"192.168.1.1/24", "192.168.1.0/33", "x/8", "192.168.1.0/", "", "::/129"}) {
        INFO(bad);
        CHECK_FALSE(web::parse_allowed_net(bad));
    }
}

TEST_CASE("fetch: response head and content kind") {
    const auto h = web::parse_response_head(
        "HTTP/1.1 200 OK\r\ncontent-type: image/png\r\nContent-Length: 1234");
    REQUIRE(h);
    CHECK(h->status == 200);
    CHECK(h->content_type == "image/png");
    CHECK(h->content_length == 1234);
    CHECK(web::parse_response_head("HTTP/1.0 403 Forbidden")->status == 403);
    CHECK_FALSE(web::parse_response_head("SSH-2.0-OpenSSH"));
    CHECK_FALSE(web::parse_response_head("HTTP/1.1 2x0 OK"));
    CHECK(web::content_kind(png_bytes) == "png");
    CHECK(web::content_kind(jpeg_bytes) == "jpeg");
    CHECK(web::content_kind("GIF89a....") == "gif");
    CHECK(web::content_kind("%PDF-1.4") == "pdf");
    CHECK(web::content_kind("") == "empty");
    CHECK(web::content_kind("<html>") == "other");
}

TEST_CASE("fetch: images, errors and limits against a server on this host") {
    asio::io_context io;
    TinyServer srv{
        io, [](const std::string& target) {
            if (target == "/a.png") {
                return ok("image/png", png_bytes);
            }
            if (target == "/a_pv.jpg") {
                return ok("image/jpeg", jpeg_bytes);
            }
            if (target == "/forbidden") {
                return std::string{"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n"};
            }
            return std::string{"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"};
        }};
    asio::co_spawn(io, srv.run(), asio::detached);
    const auto base = std::format("http://127.0.0.1:{}", srv.port());
    const auto local = nets({"127.0.0.0/8"});

    const auto png = run_fetch(io, base + "/a.png", local);
    CHECK(png.error.empty());
    CHECK(png.status == 200);
    CHECK(png.content_type == "image/png");
    CHECK(png.kind == "png");
    CHECK(png.bytes == png_bytes.size());
    CHECK(png.content_length == png_bytes.size());
    CHECK(png.address == "127.0.0.1");
    CHECK_FALSE(png.truncated);

    CHECK(run_fetch(io, base + "/a_pv.jpg", local).kind == "jpeg");
    CHECK(run_fetch(io, base + "/forbidden", local).status == 403);
    const auto missing = run_fetch(io, base + "/missing", local);
    CHECK(missing.status == 404);
    CHECK(missing.kind == "empty");

    const auto big = run_fetch(io, base + "/a.png", local, {.max_bytes = 100});
    CHECK(big.truncated);
    CHECK(big.bytes == 100);
    CHECK(big.kind == "png");

    // not in the allowed networks: no connection at all
    const auto refused = run_fetch(io, base + "/a.png", nets({"10.0.0.0/8"}));
    CHECK(refused.status == 0);
    CHECK(refused.error.contains("not in the allowed networks"));
    CHECK(refused.address.empty());

    srv.delay = 2s;
    const auto slow = run_fetch(io, base + "/a.png", local, {.timeout = 300ms});
    CHECK(slow.status == 0);
    CHECK(slow.error.contains("timeout"));
    CHECK(slow.elapsed < 1500ms);
    srv.delay = 0ms;

    // nobody listening
    std::uint16_t closed_port = 0;
    {
        asio::ip::tcp::acceptor a{io, {asio::ip::make_address("127.0.0.1"), 0}};
        closed_port = a.local_endpoint().port();
    }
    const auto down = run_fetch(io, std::format("http://127.0.0.1:{}/a.png", closed_port), local);
    CHECK(down.status == 0);
    CHECK_FALSE(down.error.empty());
    srv.acceptor.close();
}
