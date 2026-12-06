#include "http/HttpContext.h"

#include <algorithm>
#include <cctype>
#include <charconv>

#include "net/Buffer.h"

namespace lean_web_server::http {

namespace {

bool is_tchar(char ch) noexcept {
    const auto c = static_cast<unsigned char>(ch);
    if (std::isalnum(c) != 0) {
        return true;
    }
    switch (ch) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

bool is_valid_token(std::string_view sv) noexcept {
    return !sv.empty() && std::ranges::all_of(sv, is_tchar);
}

bool is_valid_target(std::string_view sv) noexcept {
    return !sv.empty() && std::ranges::all_of(sv, [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return c > 0x20U && c != 0x7FU;
    });
}

std::string_view trim_ows(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

}  // namespace

bool HttpContext::is_keep_alive(const char* data) const {
    bool saw_keep_alive = false;
    for (const auto& [k, v] : headers_) {
        if (!case_insensitive_equal(k.as_view(data), "Connection")) {
            continue;
        }
        std::string_view val = v.as_view(data);
        while (!val.empty()) {
            const size_t comma = val.find(',');
            const std::string_view token =
                trim_ows((comma == std::string_view::npos) ? val : val.substr(0, comma));
            if (case_insensitive_equal(token, "close")) {
                return false;
            }
            if (case_insensitive_equal(token, "keep-alive")) {
                saw_keep_alive = true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            val.remove_prefix(comma + 1);
        }
    }
    if (saw_keep_alive) {
        return true;
    }
    return get_version(data) == "HTTP/1.1";
}

bool HttpContext::parse_request_line_state(net::Buffer& buffer, bool& has_more) {
    const char* crlf = find_crlf(buffer);
    if (crlf == nullptr) {
        if (buffer.get_read_available() - checked_bytes_ > k_max_request_line_bytes) {
            return fail(414);
        }
        has_more = false;
        return true;
    }

    const char* begin = buffer.get_read_ptr() + checked_bytes_;
    const char* end = crlf;
    const auto line_len = static_cast<size_t>(end - begin);
    if (line_len > k_max_request_line_bytes) {
        return fail(414);
    }
    if (!process_request_line(begin, end)) {
        return false;
    }
    parse_state_ = HttpRequestParseState::kExpectHeaders;
    checked_bytes_ = static_cast<size_t>(crlf - buffer.get_read_ptr()) + 2;
    header_start_bytes_ = checked_bytes_;
    return true;
}

bool HttpContext::parse_headers_state(net::Buffer& buffer, bool& has_more) {
    const char* crlf = find_crlf(buffer);
    if (crlf == nullptr) {
        if (buffer.get_read_available() - header_start_bytes_ > k_max_header_bytes) {
            return fail(431);
        }
        has_more = false;
        return true;
    }

    const size_t next_checked = static_cast<size_t>(crlf - buffer.get_read_ptr()) + 2;
    if (next_checked - header_start_bytes_ > k_max_header_bytes) {
        return fail(431);
    }

    const char* begin = buffer.get_read_ptr() + checked_bytes_;
    const char* end = crlf;
    if (begin == end) {
        parse_state_ =
            (body_length_ > 0) ? HttpRequestParseState::kExpectBody : HttpRequestParseState::kDone;
        checked_bytes_ = next_checked;
        return true;
    }
    if (!process_headers(begin, end)) {
        return false;
    }
    checked_bytes_ = next_checked;
    return true;
}

void HttpContext::parse_body_state(net::Buffer& buffer, bool& has_more) {
    if (SIZE_MAX - checked_bytes_ < body_length_ ||
        buffer.get_read_available() < checked_bytes_ + body_length_) {
        has_more = false;
        return;
    }

    body_ = {.offset = checked_bytes_, .length = body_length_};
    parse_state_ = HttpRequestParseState::kDone;
    checked_bytes_ += body_length_;
}

bool HttpContext::parse_request(net::Buffer& buffer) {
    bool has_more = true;
    while (has_more) {
        switch (parse_state_) {
            case HttpRequestParseState::kExpectRequestLine:
                if (!parse_request_line_state(buffer, has_more)) {
                    return false;
                }
                break;
            case HttpRequestParseState::kExpectHeaders:
                if (!parse_headers_state(buffer, has_more)) {
                    return false;
                }
                break;
            case HttpRequestParseState::kExpectBody:
                parse_body_state(buffer, has_more);
                break;
            case HttpRequestParseState::kDone:
                has_more = false;
                break;
        }
    }
    return true;
}

bool HttpContext::process_request_line(const char* begin, const char* end) {
    const std::string_view sv(begin, static_cast<size_t>(end - begin));
    const size_t pos1 = sv.find(' ');
    if (pos1 == std::string_view::npos) {
        return fail(400);
    }
    const size_t pos2 = sv.find(' ', pos1 + 1);
    if (pos2 == std::string_view::npos) {
        return fail(400);
    }

    const std::string_view method_sv = sv.substr(0, pos1);
    const std::string_view path_sv = sv.substr(pos1 + 1, pos2 - pos1 - 1);
    const std::string_view ver_sv = sv.substr(pos2 + 1);

    if (!is_valid_token(method_sv) || !is_valid_target(path_sv)) {
        return fail(400);
    }
    if (ver_sv != "HTTP/1.1" && ver_sv != "HTTP/1.0") {
        return fail(400);
    }

    method_ = {.offset = checked_bytes_, .length = method_sv.size()};
    path_ = {.offset = checked_bytes_ + pos1 + 1, .length = path_sv.size()};
    version_ = {.offset = checked_bytes_ + pos2 + 1, .length = ver_sv.size()};
    return true;
}

bool HttpContext::process_headers(const char* begin, const char* end) {
    if (headers_.size() >= k_max_header_count) {
        return fail(431);
    }

    const std::string_view sv(begin, static_cast<size_t>(end - begin));
    const size_t pos = sv.find(':');
    if (pos == std::string_view::npos) {
        return fail(400);
    }

    const std::string_view key_sv = sv.substr(0, pos);
    if (!is_valid_token(key_sv)) {
        return fail(400);
    }

    size_t value_begin = pos + 1;
    size_t value_end = sv.size();
    while (value_begin < value_end && (sv[value_begin] == ' ' || sv[value_begin] == '\t')) {
        ++value_begin;
    }
    while (value_end > value_begin && (sv[value_end - 1] == ' ' || sv[value_end - 1] == '\t')) {
        --value_end;
    }
    const std::string_view value_sv = sv.substr(value_begin, value_end - value_begin);
    if (std::ranges::any_of(value_sv,
                            [](char ch) { return ch == '\r' || ch == '\n' || ch == '\0'; })) {
        return fail(400);
    }

    if (case_insensitive_equal(key_sv, "Transfer-Encoding")) {
        return fail(501);
    }

    if (case_insensitive_equal(key_sv, "Content-Length")) {
        if (has_content_length_ || value_sv.empty()) {
            return fail(400);
        }
        size_t parsed_len = 0;
        const auto [ptr, ec] =
            std::from_chars(value_sv.data(), value_sv.data() + value_sv.size(), parsed_len);
        if (ec == std::errc::result_out_of_range) {
            return fail(413);
        }
        if (ec != std::errc{} || ptr != value_sv.data() + value_sv.size()) {
            return fail(400);
        }
        if (parsed_len > k_max_body_bytes) {
            return fail(413);
        }
        has_content_length_ = true;
        body_length_ = parsed_len;
    }

    headers_.push_back({{.offset = checked_bytes_, .length = key_sv.size()},
                        {.offset = checked_bytes_ + value_begin, .length = value_sv.size()}});
    return true;
}

const char* HttpContext::find_crlf(const net::Buffer& buffer) {
    const size_t available = buffer.get_read_available();
    const size_t start = (scanned_bytes_ > checked_bytes_) ? (scanned_bytes_ - 1) : checked_bytes_;
    if (start >= available) {
        return nullptr;
    }
    const std::string_view sv(buffer.get_read_ptr() + start, available - start);
    const size_t pos = sv.find("\r\n");
    if (pos == std::string_view::npos) {
        scanned_bytes_ = available;
        return nullptr;
    }
    scanned_bytes_ = start + pos + 2;
    return sv.data() + pos;
}

bool HttpContext::case_insensitive_equal(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char c1, char c2) {
               return std::tolower(static_cast<unsigned char>(c1)) ==
                      std::tolower(static_cast<unsigned char>(c2));
           });
}

}  // namespace lean_web_server::http
