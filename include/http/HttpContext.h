/**
 * @file HttpContext.h
 * @brief 零拷贝流式 HTTP 请求解析上下文
 * @author woruo03
 * @date 2026-11-01
 * @version 1.0
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace lean_web_server::net {
class Buffer;
}

namespace lean_web_server::http {

/**
 * @class HttpContext
 * @brief 状态机流式 HTTP 请求解析上下文
 */
class HttpContext {
public:
    static constexpr size_t k_max_request_line_bytes = 8192;
    static constexpr size_t k_max_header_bytes = 65536;
    static constexpr size_t k_max_header_count = 100;
    static constexpr size_t k_max_body_bytes = static_cast<size_t>(1024 * 1024);

    /// HTTP 请求解析状态机状态
    enum class HttpRequestParseState : uint8_t {
        kExpectRequestLine,  ///< 正在等待/解析请求行
        kExpectHeaders,      ///< 正在解析头部字段
        kExpectBody,         ///< 正在根据 Content-Length 读取请求体
        kDone,               ///< 当前完整请求已解析完成
    };

    [[nodiscard]] HttpRequestParseState get_parse_state() const { return parse_state_; }

    [[nodiscard]] std::string_view get_method(const char* data) const {
        return method_.as_view(data);
    }

    [[nodiscard]] std::string_view get_path(const char* data) const { return path_.as_view(data); }

    [[nodiscard]] std::string_view get_version(const char* data) const {
        return version_.as_view(data);
    }

    [[nodiscard]] std::string_view get_header(const char* data, std::string_view key) const {
        for (const auto& [k, v] : headers_) {
            if (case_insensitive_equal(k.as_view(data), key)) {
                return v.as_view(data);
            }
        }
        return {};
    }

    [[nodiscard]] std::string_view get_body(const char* data) const { return body_.as_view(data); }

    [[nodiscard]] int get_error_status() const noexcept { return error_status_; }

    [[nodiscard]] bool is_keep_alive(const char* data) const;

    [[nodiscard]] size_t get_checked_bytes() const { return checked_bytes_; }

    void reset() {
        parse_state_ = HttpRequestParseState::kExpectRequestLine;
        checked_bytes_ = 0;
        scanned_bytes_ = 0;
        header_start_bytes_ = 0;
        error_status_ = 0;
        method_ = {};
        path_ = {};
        version_ = {};
        headers_.clear();
        body_ = {};
        body_length_ = 0;
        has_content_length_ = false;
    }

    bool parse_request(net::Buffer& buffer);

private:
    struct Span {
        size_t offset{0};
        size_t length{0};

        [[nodiscard]] std::string_view as_view(const char* base) const {
            return {base + offset, length};
        }
    };

    [[nodiscard]] const char* find_crlf(const net::Buffer& buffer);
    static bool case_insensitive_equal(std::string_view a, std::string_view b) noexcept;
    bool fail(int status) noexcept {
        error_status_ = status;
        return false;
    }

    bool process_request_line(const char* begin, const char* end);
    bool process_headers(const char* begin, const char* end);

    bool parse_request_line_state(net::Buffer& buffer, bool& has_more);
    bool parse_headers_state(net::Buffer& buffer, bool& has_more);
    void parse_body_state(net::Buffer& buffer, bool& has_more);

    HttpRequestParseState parse_state_{HttpRequestParseState::kExpectRequestLine};
    size_t checked_bytes_{0};
    size_t scanned_bytes_{0};
    size_t header_start_bytes_{0};
    int error_status_{0};

    Span method_;
    Span path_;
    Span version_;
    std::vector<std::pair<Span, Span>> headers_;
    Span body_;
    size_t body_length_{0};
    bool has_content_length_{false};
};

}  // namespace lean_web_server::http
