#include <catch2/catch_test_macros.hpp>

#include <ether/core/plugin_host.hpp>

TEST_CASE("embedded scrii engine passes self-test") {
    ether::plugin::host instance;
    REQUIRE(instance.self_test());
    CHECK(instance.last_error().empty());
}

TEST_CASE("custom limits still yield a working engine") {
    const ether::plugin::engine_limits limits{
        .max_bytes = 8 * 1024 * 1024,
        .max_steps = 1'000'000,
        .max_millis = 1'000,
    };
    ether::plugin::host instance{limits};
    REQUIRE(instance.self_test());
}
