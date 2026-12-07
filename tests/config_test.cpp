#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

#include <ether/core/config.hpp>

namespace {

constexpr std::string_view kFullDoc = R"scr(
var config = {
  server: {
    host: "0.0.0.0",
    port: 9000,
    workers: 4
  },
  log: {
    level: "debug",
    json: false
  },
  storage: {
    root: "/tmp/ether"
  },
  db: {
    dsn: "host=localhost dbname=ether_test"
  }
}
)scr";

} // namespace

TEST_CASE("empty script yields defaults") {
    const auto result = ether::core::parse_config("var config = {}");
    REQUIRE(result.has_value());
    CHECK(result->host == "127.0.0.1");
    CHECK(result->port == 8443);
    CHECK(result->workers == 0);
    CHECK(result->log_level == "info");
    CHECK(result->json_logs);
    CHECK(result->db_dsn == "host=/run/postgresql dbname=ether");
}

TEST_CASE("parses a full document") {
    const auto result = ether::core::parse_config(kFullDoc);
    REQUIRE(result.has_value());
    CHECK(result->host == "0.0.0.0");
    CHECK(result->port == 9000);
    CHECK(result->workers == 4);
    CHECK(result->log_level == "debug");
    CHECK_FALSE(result->json_logs);
    CHECK(result->storage_root == "/tmp/ether");
    CHECK(result->db_dsn == "host=localhost dbname=ether_test");
}

TEST_CASE("partial config keeps defaults for absent fields") {
    const auto result = ether::core::parse_config("var config = { server: { port: 9000 } }");
    REQUIRE(result.has_value());
    CHECK(result->port == 9000);
    CHECK(result->host == "127.0.0.1");
    CHECK(result->log_level == "info");
}

TEST_CASE("rejects a script that never assigns config") {
    const auto result = ether::core::parse_config("var x = 1");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("'config'") != std::string::npos);
}

TEST_CASE("rejects non-object config") {
    CHECK_FALSE(ether::core::parse_config("var config = 5").has_value());
}

TEST_CASE("rejects script errors") {
    const auto result = ether::core::parse_config("var config = { server: { port: ] } }");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("config script failed") != std::string::npos);
}

TEST_CASE("rejects wrong-typed fields") {
    CHECK_FALSE(ether::core::parse_config("var config = { server: { host: 7 } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { log: { json: \"yes\" } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { server: { port: \"x\" } }").has_value());
}

TEST_CASE("rejects out-of-range values") {
    CHECK_FALSE(ether::core::parse_config("var config = { server: { port: 0 } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { server: { port: 70000 } }").has_value());
    CHECK_FALSE(
        ether::core::parse_config("var config = { server: { workers: 1000 } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { server: { workers: -1 } }").has_value());
}

TEST_CASE("rejects unknown log level") {
    const auto result = ether::core::parse_config("var config = { log: { level: \"loud\" } }");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("log.level") != std::string::npos);
}

TEST_CASE("runaway scripts are bounded by the engine budget") {
    const auto result = ether::core::parse_config("while (true) { var x = 1 }");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("config script failed") != std::string::npos);
}

TEST_CASE("config scripts have no stdlib access") {
    const auto result =
        ether::core::parse_config("var config = { db: { dsn: std.env.get(\"HOME\") } }");
    REQUIRE_FALSE(result.has_value());
}

TEST_CASE("missing file is an error") {
    const auto result = ether::core::load_config("/nonexistent/ether.scr");
    CHECK_FALSE(result.has_value());
}

TEST_CASE("parses M1 keys") {
    const auto result = ether::core::parse_config(
        "var config = { server: { health_port: 9001 }, db: { pool_size: 4 }, "
        "tls: { cert: \"/x.pem\", key: \"/y.pem\" } }");
    REQUIRE(result.has_value());
    CHECK(result->health_port == 9001);
    CHECK(result->db_pool_size == 4);
    CHECK(result->tls_cert == "/x.pem");
    CHECK(result->tls_key == "/y.pem");
}

TEST_CASE("health_port accepts 0 to disable") {
    const auto result = ether::core::parse_config("var config = { server: { health_port: 0 } }");
    REQUIRE(result.has_value());
    CHECK(result->health_port == 0);
}

TEST_CASE("rejects out-of-range health_port and pool_size") {
    CHECK_FALSE(
        ether::core::parse_config("var config = { server: { health_port: 70000 } }").has_value());
    CHECK_FALSE(
        ether::core::parse_config("var config = { server: { health_port: -1 } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { db: { pool_size: 0 } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { db: { pool_size: 65 } }").has_value());
}

TEST_CASE("tls cert and key must be set together") {
    CHECK_FALSE(
        ether::core::parse_config("var config = { tls: { cert: \"/x.pem\" } }").has_value());
    CHECK_FALSE(ether::core::parse_config("var config = { tls: { key: \"/y.pem\" } }").has_value());
}

TEST_CASE("parses storage keys") {
    const auto result = ether::core::parse_config(
        "var config = { storage: { zstd_level: 9, encryption: false, chunk_min_kib: 128, "
        "chunk_avg_kib: 256, chunk_max_kib: 1024 } }");
    REQUIRE(result.has_value());
    CHECK(result->zstd_level == 9);
    CHECK_FALSE(result->storage_encryption);
    CHECK(result->chunk_min_kib == 128);
    CHECK(result->chunk_avg_kib == 256);
    CHECK(result->chunk_max_kib == 1024);
}

TEST_CASE("rejects bad storage settings") {
    CHECK_FALSE(
        ether::core::parse_config("var config = { storage: { zstd_level: 0 } }").has_value());
    CHECK_FALSE(
        ether::core::parse_config("var config = { storage: { zstd_level: 20 } }").has_value());
    CHECK_FALSE(
        ether::core::parse_config("var config = { storage: { chunk_min_kib: 32 } }").has_value());
    CHECK_FALSE(ether::core::parse_config(
                    "var config = { storage: { chunk_min_kib: 128, chunk_avg_kib: 100 } }")
                    .has_value());
    CHECK_FALSE(ether::core::parse_config(
                    "var config = { storage: { chunk_min_kib: 128, chunk_avg_kib: 256, "
                    "chunk_max_kib: 99999 } }")
                    .has_value());
}
