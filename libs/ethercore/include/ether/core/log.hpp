#pragma once

namespace ether::core {

struct config;

namespace log {

// Initialize the default spdlog logger from configuration: stdout, JSON or
// human-readable text, at the configured level.
void init(const config& cfg);

}  // namespace ether::core::log

}  // namespace ether::core
