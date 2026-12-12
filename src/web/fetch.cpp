#include "lisbench/web/fetch.hpp"

#include <asio/experimental/awaitable_operators.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <format>

namespace lisbench::web {

namespace {

constexpr auto use_tuple = asio::as_tuple(asio::use_awaitable);
constexpr std::size_t max_head = std::size_t{16} * 1024;
constexpr std::size_t kind_prefix = 16;  // bytes content_kind() looks at

bool iequals(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) ==
               std::tolower(static_cast<unsigned char>(y));
    });
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

template <typename T>
std::optional<T> number(std::string_view s) {
    T v{};
    const auto* end = s.data() + s.size();
    const auto [p, ec] = std::from_chars(s.data(), end, v);
    if (s.empty() || ec != std::errc{} || p != end) {
        return std::nullopt;
    }
    return v;
}

bool host_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' || c == '_';
}

std::vector<unsigned char> bytes_of(const asio::ip::address& a) {
    if (a.is_v4()) {
        const auto b = a.to_v4().to_bytes();
        return {b.begin(), b.end()};
    }
    const auto b = a.to_v6().to_bytes();
    return {b.begin(), b.end()};
}

// Whether the first `prefix` bits of a and b are equal.
bool same_prefix(const std::vector<unsigned char>& a, const std::vector<unsigned char>& b,
                 unsigned prefix) {
    for (std::size_t i = 0; i < a.size() && prefix > 0; ++i) {
        const unsigned bits = std::min(prefix, 8U);
        const auto mask = static_cast<unsigned char>(0xFFU << (8U - bits));
        if ((a[i] & mask) != (b[i] & mask)) {
            return false;
        }
        prefix -= bits;
    }
    return true;
}

std::string host_header(const HttpUrl& u) {
    const auto host = u.host.contains(':') ? std::format("[{}]", u.host) : u.host;
    return u.port == 80 ? host : std::format("{}:{}", host, u.port);
}

// The fetch itself; the caller races it against the timeout.
asio::awaitable<void> run(const HttpUrl& url, const std::vector<AllowedNet>& nets,
                          const FetchLimits& limits, FetchResult& r) {
    const auto ex = co_await asio::this_coro::executor;
    asio::ip::tcp::resolver resolver{ex};
    const auto [rec, results] =
        co_await resolver.async_resolve(url.host, std::to_string(url.port), use_tuple);
    if (rec) {
        r.error = std::format("resolving {}: {}", url.host, rec.message());
        co_return;
    }
    std::vector<asio::ip::tcp::endpoint> candidates;
    for (const auto& e : results) {
        if (allowed(e.endpoint().address(), nets)) {
            candidates.push_back(e.endpoint());
        }
    }
    if (candidates.empty()) {
        const auto first =
            results.empty() ? url.host : results.begin()->endpoint().address().to_string();
        r.error = std::format("{} is not in the allowed networks (serve --fetch-allow)", first);
        co_return;
    }
    asio::ip::tcp::socket socket{ex};
    std::error_code cec;
    for (const auto& e : candidates) {
        std::tie(cec) = co_await socket.async_connect(e, use_tuple);
        if (!cec) {
            r.address = e.address().to_string();
            break;
        }
        socket.close();
    }
    if (cec) {
        r.error = std::format("connecting to {}: {}", url.host, cec.message());
        co_return;
    }
    // HTTP/1.0: the answer ends when the server closes, never chunked.
    const auto request = std::format(
        "GET {} HTTP/1.0\r\nHost: {}\r\nUser-Agent: lisbench\r\nAccept: */*\r\n"
        "Connection: close\r\n\r\n",
        url.target, host_header(url));
    if (const auto [wec, n] = co_await asio::async_write(socket, asio::buffer(request), use_tuple);
        wec) {
        r.error = std::format("sending the request: {}", wec.message());
        co_return;
    }
    std::string head;
    std::string prefix;
    bool in_body = false;
    std::array<char, 8192> buf{};
    while (true) {
        const auto [ec, n] = co_await socket.async_read_some(asio::buffer(buf), use_tuple);
        if (ec) {
            if (!in_body) {
                r.error = ec == asio::error::eof ? "the connection closed without an HTTP answer"
                                                 : std::format("reading: {}", ec.message());
            } else if (ec != asio::error::eof) {
                r.error = std::format("reading the body: {}", ec.message());
            }
            break;
        }
        std::string_view data{buf.data(), n};
        if (!in_body) {
            head.append(data);
            const auto end = head.find("\r\n\r\n");
            if (end == std::string::npos) {
                if (head.size() > max_head) {
                    r.error = "the answer's head is too long";
                    break;
                }
                continue;
            }
            const auto parsed = parse_response_head(std::string_view{head}.substr(0, end));
            if (!parsed) {
                r.error = "not an HTTP answer";
                break;
            }
            r.status = parsed->status;
            r.content_type = parsed->content_type;
            r.content_length = parsed->content_length;
            in_body = true;
            data = std::string_view{head}.substr(end + 4);
        }
        const auto take = std::min(data.size(), limits.max_bytes - r.bytes);
        if (prefix.size() < kind_prefix) {
            prefix.append(data.substr(0, std::min(take, kind_prefix - prefix.size())));
        }
        r.bytes += take;
        if (take < data.size()) {
            r.truncated = true;
            break;
        }
        if (r.content_length && r.bytes >= *r.content_length) {
            break;
        }
        head.clear();  // the head is parsed, only body bytes from here on
    }
    r.kind = in_body ? std::string{content_kind(prefix)} : std::string{};
}

}  // namespace

std::expected<HttpUrl, std::string> parse_http_url(std::string_view url) {
    if (std::ranges::any_of(url, [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return u <= 0x20 || u == 0x7F;
        })) {
        return std::unexpected("the URL contains spaces or control characters");
    }
    constexpr std::string_view scheme = "http://";
    if (url.size() < scheme.size() || !iequals(url.substr(0, scheme.size()), scheme)) {
        return std::unexpected("only http:// URLs can be fetched");
    }
    url.remove_prefix(scheme.size());
    const auto path_at = url.find_first_of("/?");
    auto authority = url.substr(0, path_at);
    HttpUrl out;
    if (path_at != std::string_view::npos) {
        out.target = url[path_at] == '?' ? std::format("/{}", url.substr(path_at))
                                         : std::string{url.substr(path_at)};
    }
    if (authority.contains('@')) {
        return std::unexpected("user information in URLs is not supported");
    }
    std::string_view port;
    if (authority.starts_with('[')) {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) {
            return std::unexpected("unclosed '[' in the host");
        }
        out.host = authority.substr(1, close - 1);
        const auto rest = authority.substr(close + 1);
        if (!rest.empty() && !rest.starts_with(':')) {
            return std::unexpected("unexpected text after the host");
        }
        port = rest.empty() ? rest : rest.substr(1);
        std::error_code ec;
        (void)asio::ip::make_address_v6(out.host, ec);
        if (ec) {
            return std::unexpected("not an IPv6 address in '[...]'");
        }
    } else {
        const auto colon = authority.find(':');
        out.host = authority.substr(0, colon);
        port = colon == std::string_view::npos ? std::string_view{} : authority.substr(colon + 1);
        if (!std::ranges::all_of(out.host, host_char)) {
            return std::unexpected("invalid characters in the host");
        }
        if (colon != std::string_view::npos && port.empty()) {
            return std::unexpected("empty port");
        }
    }
    if (out.host.empty()) {
        return std::unexpected("the URL has no host");
    }
    if (!port.empty()) {
        const auto p = number<unsigned>(port);
        if (!p || *p == 0 || *p > 65535) {
            return std::unexpected("the port must be 1 to 65535");
        }
        out.port = static_cast<std::uint16_t>(*p);
    }
    return out;
}

std::expected<AllowedNet, std::string> parse_allowed_net(std::string_view text) {
    const auto slash = text.find('/');
    const auto addr_text = std::string{text.substr(0, slash)};
    std::error_code ec;
    const auto addr = asio::ip::make_address(addr_text, ec);
    if (ec) {
        return std::unexpected(std::format("'{}' is not an IP address", addr_text));
    }
    const unsigned max = addr.is_v4() ? 32U : 128U;
    unsigned prefix = max;
    if (slash != std::string_view::npos) {
        const auto p = number<unsigned>(text.substr(slash + 1));
        if (!p || *p > max) {
            return std::unexpected(std::format("'{}': the prefix must be 0 to {}", text, max));
        }
        prefix = *p;
    }
    // bits beyond the prefix must be zero: "192.168.1.1/24" is a typing error
    const auto b = bytes_of(addr);
    const auto host_bit_set = [&] {
        for (unsigned bit = prefix; bit < max; ++bit) {
            if ((b[bit / 8] & (0x80U >> (bit % 8))) != 0) {
                return true;
            }
        }
        return false;
    };
    if (host_bit_set()) {
        return std::unexpected(
            std::format("'{}' has host bits beyond the prefix; write the network address", text));
    }
    return AllowedNet{.network = addr, .prefix = prefix};
}

bool allowed(const asio::ip::address& a, std::span<const AllowedNet> nets) {
    return std::ranges::any_of(nets, [&](const AllowedNet& n) {
        return n.network.is_v4() == a.is_v4() &&
               same_prefix(bytes_of(a), bytes_of(n.network), n.prefix);
    });
}

std::optional<ResponseHead> parse_response_head(std::string_view head) {
    const auto eol = head.find("\r\n");
    const auto status_line = head.substr(0, eol);
    // "HTTP/1.x SSS reason"
    if (status_line.size() < 12 || !status_line.starts_with("HTTP/1.") || status_line[8] != ' ' ||
        (status_line.size() > 12 && status_line[12] != ' ')) {
        return std::nullopt;
    }
    const auto status = number<int>(status_line.substr(9, 3));
    if (!status) {
        return std::nullopt;
    }
    ResponseHead out{.status = *status};
    auto rest = eol == std::string_view::npos ? std::string_view{} : head.substr(eol + 2);
    while (!rest.empty()) {
        const auto e = rest.find("\r\n");
        const auto line = rest.substr(0, e);
        rest = e == std::string_view::npos ? std::string_view{} : rest.substr(e + 2);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        const auto name = trim(line.substr(0, colon));
        const auto value = trim(line.substr(colon + 1));
        if (iequals(name, "content-type")) {
            out.content_type = value;
        } else if (iequals(name, "content-length")) {
            out.content_length = number<std::size_t>(value);
        }
    }
    return out;
}

std::string_view content_kind(std::string_view body) noexcept {
    if (body.empty()) {
        return "empty";
    }
    if (body.starts_with(std::string_view{"\x89PNG\r\n\x1a\n", 8})) {
        return "png";
    }
    if (body.starts_with("\xFF\xD8\xFF")) {
        return "jpeg";
    }
    if (body.starts_with("GIF87a") || body.starts_with("GIF89a")) {
        return "gif";
    }
    if (body.starts_with("BM")) {
        return "bmp";
    }
    if (body.starts_with(std::string_view{"II*\0", 4}) ||
        body.starts_with(std::string_view{"MM\0*", 4})) {
        return "tiff";
    }
    if (body.starts_with("%PDF-")) {
        return "pdf";
    }
    return "other";
}

asio::awaitable<FetchResult> fetch(HttpUrl url, std::string text, std::vector<AllowedNet> nets,
                                   FetchLimits limits) {
    using namespace asio::experimental::awaitable_operators;
    const auto start = std::chrono::steady_clock::now();
    FetchResult r{.url = std::move(text)};
    asio::steady_timer timer{co_await asio::this_coro::executor, limits.timeout};
    const auto done = co_await (run(url, nets, limits, r) || timer.async_wait(use_tuple));
    if (done.index() == 1) {
        r.error = std::format("timeout after {} ms", limits.timeout.count());
    }
    r.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    co_return r;
}

}  // namespace lisbench::web
