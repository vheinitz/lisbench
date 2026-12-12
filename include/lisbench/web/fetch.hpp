#pragma once

// Fetching a URL from the host lisbench runs on (docs/spec/features.md, 9.11).
// A LIS often receives links in comment records, for example to images an
// instrument serves over HTTP; a test checks that the LIS host can really
// download them. Only plain http, only to networks the operator allowed with
// `serve --fetch-allow`: whoever reaches the API must not be able to use
// lisbench to look into other networks.
//
// The parsing parts are pure; fetch() does the I/O on the caller's executor.

#include <asio.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lisbench::web {

// http://host[:port][/path[?query]]
struct HttpUrl {
    std::string host{};
    std::uint16_t port{80};
    std::string target{"/"};  // path and query as given
};

[[nodiscard]] std::expected<HttpUrl, std::string> parse_http_url(std::string_view url);

// An IPv4 or IPv6 network, "192.168.100.0/24", "10.1.2.3" (a single host) or "::1/128".
struct AllowedNet {
    asio::ip::address network{};
    unsigned prefix{0};
};

[[nodiscard]] std::expected<AllowedNet, std::string> parse_allowed_net(std::string_view text);
[[nodiscard]] bool allowed(const asio::ip::address& a, std::span<const AllowedNet> nets);

// Status line and the headers a fetch reports.
struct ResponseHead {
    int status{0};
    std::string content_type{};
    std::optional<std::size_t> content_length{};
};

// `head` is everything before the empty line; nullopt if it is not HTTP/1.x.
[[nodiscard]] std::optional<ResponseHead> parse_response_head(std::string_view head);

// What the first bytes say: "png", "jpeg", "gif", "bmp", "tiff", "pdf", "empty" or "other".
[[nodiscard]] std::string_view content_kind(std::string_view body) noexcept;

struct FetchLimits {
    std::chrono::milliseconds timeout{10'000};  // whole fetch, from resolving to the last byte
    std::size_t max_bytes{std::size_t{32} * 1024 * 1024};
};

struct FetchResult {
    std::string url{};
    std::string address{};  // the address connected to
    int status{0};          // 0: no HTTP answer, see error
    std::string content_type{};
    std::size_t bytes{0};  // body bytes received
    std::optional<std::size_t> content_length{};
    std::string kind{};     // content_kind() of the body
    bool truncated{false};  // max_bytes reached
    std::string error{};    // empty when an HTTP answer came
    std::chrono::milliseconds elapsed{0};
};

// Resolves, checks every address against `nets` (refused when none is allowed),
// connects, sends GET with "Connection: close" and reads the answer.
[[nodiscard]] asio::awaitable<FetchResult> fetch(HttpUrl url, std::string text,
                                                 std::vector<AllowedNet> nets, FetchLimits limits);

}  // namespace lisbench::web
