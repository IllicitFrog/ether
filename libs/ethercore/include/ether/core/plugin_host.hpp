#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace scrii {
class scrii;
}

namespace ether::plugin {

// Resource budget applied to scrii engines hosted by etherd.
struct engine_limits {
  std::uint64_t max_bytes{64ull * 1024 * 1024};  // 64 MiB
  std::uint64_t max_steps{10'000'000};
  std::uint64_t max_millis{3'000};
};

// Owns the embedded scrii engine (vendored engine-only build: no interpreter,
// no REPL binary ships with etherd).
//
// M0 proves the embedding link and exercises the engine's budgets. M6 grows
// this into the guarded plugin host: per-plugin engines, capability bridge,
// signed manifests.
class host {
public:
  host();
  explicit host(const engine_limits& limits);
  ~host();

  host(const host&) = delete;
  host& operator=(const host&) = delete;

  // Run a deterministic smoke script through the engine and verify the
  // round-trip. Sets last_error() on failure.
  bool self_test();

  [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

private:
  engine_limits limits_;
  std::unique_ptr<scrii::scrii> engine_;
  std::string last_error_;
};

}  // namespace ether::plugin
