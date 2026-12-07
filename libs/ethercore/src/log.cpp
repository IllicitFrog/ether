#include "ether/core/log.hpp"

#include <chrono>
#include <ctime>
#include <format>
#include <memory>
#include <string>
#include <string_view>

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include <ether/core/config.hpp>

namespace ether::core::log {
namespace {

// Proper JSON lines on stdout: timestamps ISO-8601, messages escaped. Plain
// spdlog patterns would emit unescaped quotes inside messages.
class json_formatter final : public spdlog::formatter {
  public:
    void format(const spdlog::details::log_msg& msg, spdlog::memory_buf_t& dest) override {
        const std::string line = build_line(msg);
        dest.append(line);
    }

    std::unique_ptr<spdlog::formatter> clone() const override {
        return std::make_unique<json_formatter>();
    }

  private:
    static std::string build_line(const spdlog::details::log_msg& msg) {
        const auto millis =
            std::chrono::duration_cast<std::chrono::milliseconds>(msg.time.time_since_epoch())
                .count() %
            1000;
        const std::time_t time = std::chrono::system_clock::to_time_t(msg.time);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &time);
#else
        localtime_r(&time, &tm);
#endif
        const std::string timestamp =
            std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", tm.tm_year + 1900,
                        tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, millis);
        const auto level_view = spdlog::level::to_string_view(msg.level);
        const std::string level{level_view.data(), level_view.size()};
        const std::string logger{msg.logger_name.data(), msg.logger_name.size()};
        const std::string payload{msg.payload.data(), msg.payload.size()};
        return std::format(R"({{"ts":"{}","level":"{}","logger":"{}","msg":"{}"}})"
                           "\n",
                           timestamp, json_escape(level), json_escape(logger),
                           json_escape(payload));
    }

    static std::string json_escape(std::string_view in) {
        std::string out;
        out.reserve(in.size() + 2);
        for (const char c : in) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned char>(c));
                } else {
                    out += c;
                }
            }
        }
        return out;
    }
};

spdlog::level::level_enum level_from_string(const std::string& level) {
    if (level == "trace") {
        return spdlog::level::trace;
    }
    if (level == "debug") {
        return spdlog::level::debug;
    }
    if (level == "warn" || level == "warning") {
        return spdlog::level::warn;
    }
    if (level == "error") {
        return spdlog::level::err;
    }
    if (level == "critical") {
        return spdlog::level::critical;
    }
    return spdlog::level::info;
}

} // namespace

void init(const config& cfg) {
    std::shared_ptr<spdlog::sinks::sink> sink;
    if (cfg.json_logs) {
        sink = std::make_shared<spdlog::sinks::stdout_sink_mt>();
    } else {
        sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    }

    auto logger = std::make_shared<spdlog::logger>("etherd", std::move(sink));
    logger->set_level(level_from_string(cfg.log_level));
    if (cfg.json_logs) {
        logger->set_formatter(std::make_unique<json_formatter>());
    } else {
        logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
    }
    logger->flush_on(spdlog::level::info);
    spdlog::set_default_logger(std::move(logger));
}

} // namespace ether::core::log
