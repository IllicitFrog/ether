#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

#include <ether/core/config.hpp>

namespace {

constexpr std::string_view kFullDoc = R"toml(
[server]
host = "0.0.0.0"
port = 9000
workers = 4

[log]
level = "debug"
json = false

[storage]
root = "/tmp/ether"

[db]
dsn = "host=localhost dbname=ether_test"
)toml";

} // namespace

TEST_CASE("empty document yields defaults") {
    const auto result = ether::core::parse_config("");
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
    const auto result = ether::core::parse_config("[server]\nport = 9000\n");
    REQUIRE(result.has_value());
    CHECK(result->port == 9000);
    CHECK(result->host == "127.0.0.1");
    CHECK(result->log_level == "info");
}

TEST_CASE("rejects syntax errors with context") {
    const auto result = ether::core::parse_config("[server\nport = ]");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("config parse failed") != std::string::npos);
}

TEST_CASE("rejects wrong-typed fields") {
    CHECK_FALSE(ether::core::parse_config("[server]\nhost = 7\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[log]\njson = \"yes\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\nport = \"x\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[storage]\nroot = [\"a\"]\n").has_value());
}

TEST_CASE("rejects out-of-range values") {
    CHECK_FALSE(ether::core::parse_config("[server]\nport = 0\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\nport = 70000\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\nworkers = 1000\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\nworkers = -1\n").has_value());
}

TEST_CASE("rejects unknown log level") {
    const auto result = ether::core::parse_config("[log]\nlevel = \"loud\"\n");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("log.level") != std::string::npos);
}

TEST_CASE("missing file is an error") {
    const auto result = ether::core::load_config("/nonexistent/ether.toml");
    CHECK_FALSE(result.has_value());
}

TEST_CASE("parses M1 keys") {
    const auto result = ether::core::parse_config(
        "[server]\nhealth_port = 9001\n[db]\npool_size = 4\n[tls]\ncert = \"/x.pem\"\nkey = "
        "\"/y.pem\"\n");
    REQUIRE(result.has_value());
    CHECK(result->health_port == 9001);
    CHECK(result->db_pool_size == 4);
    CHECK(result->tls_cert == "/x.pem");
    CHECK(result->tls_key == "/y.pem");
}

TEST_CASE("health_port accepts 0 to disable") {
    const auto result = ether::core::parse_config("[server]\nhealth_port = 0\n");
    REQUIRE(result.has_value());
    CHECK(result->health_port == 0);
}

TEST_CASE("rejects out-of-range health_port and pool_size") {
    CHECK_FALSE(ether::core::parse_config("[server]\nhealth_port = 70000\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\nhealth_port = -1\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[db]\npool_size = 0\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[db]\npool_size = 65\n").has_value());
}

TEST_CASE("tls cert and key must be set together") {
    CHECK_FALSE(ether::core::parse_config("[tls]\ncert = \"/x.pem\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[tls]\nkey = \"/y.pem\"\n").has_value());
}

TEST_CASE("parses storage keys") {
    const auto result = ether::core::parse_config(
        "[storage]\nzstd_level = 9\nencryption = false\nchunk_min_kib = 128\n"
        "chunk_avg_kib = 256\nchunk_max_kib = 1024\n");
    REQUIRE(result.has_value());
    CHECK(result->zstd_level == 9);
    CHECK_FALSE(result->storage_encryption);
    CHECK(result->chunk_min_kib == 128);
    CHECK(result->chunk_avg_kib == 256);
    CHECK(result->chunk_max_kib == 1024);
}

TEST_CASE("rejects bad storage settings") {
    CHECK_FALSE(ether::core::parse_config("[storage]\nzstd_level = 0\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[storage]\nzstd_level = 20\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[storage]\nchunk_min_kib = 32\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[storage]\nchunk_min_kib = 128\nchunk_avg_kib = 100\n")
                    .has_value());
    CHECK_FALSE(ether::core::parse_config("[storage]\nchunk_min_kib = 128\nchunk_avg_kib = 256\n"
                                          "chunk_max_kib = 99999\n")
                    .has_value());
}

TEST_CASE("parses office keys") {
    const auto result = ether::core::parse_config(
        "[office]\nurl = \"http://127.0.0.1:8081\"\nwopi_url = \"http://127.0.0.1:8080/wopi\"\n");
    REQUIRE(result.has_value());
    CHECK(result->office_url == "http://127.0.0.1:8081");
    CHECK(result->office_wopi_url == "http://127.0.0.1:8080/wopi");
}

TEST_CASE("office keys default to empty and reject half-set pairs") {
    const auto result = ether::core::parse_config("[storage]\nroot = \"/tmp/ether\"\n");
    REQUIRE(result.has_value());
    CHECK(result->office_url.empty());
    CHECK(result->office_wopi_url.empty());

    CHECK_FALSE(ether::core::parse_config("[office]\nwopi_url = \"http://x/wopi\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[office]\nurl = 7\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[office]\nwopi_url = []\n").has_value());
}

TEST_CASE("parses [[friends]] entries with pair roles") {
    const auto result = ether::core::parse_config(
        "[[friends]]\ndomain = \"thefamilyq\"\nkeys = \"keys\"\npair = \"server\"\n\n"
        "[[friends]]\ndomain = \"199.126.116.9\"\npair = \"client\"\n");
    REQUIRE(result.has_value());
    REQUIRE(result->friends.size() == 2);
    CHECK(result->friends[0].domain == "thefamilyq");
    CHECK(result->friends[0].keys == "keys");
    CHECK(result->friends[0].pair == "server");
    CHECK(result->friends[1].domain == "199.126.116.9");
    CHECK(result->friends[1].keys.empty());
    CHECK(result->friends[1].pair == "client");
}

TEST_CASE("friends default to empty and reject bad entries") {
    const auto result = ether::core::parse_config("[storage]\nroot = \"/tmp/ether\"\n");
    REQUIRE(result.has_value());
    CHECK(result->friends.empty());

    CHECK_FALSE(ether::core::parse_config("friends = 3\n").has_value());
    CHECK_FALSE(
        ether::core::parse_config("[[friends]]\ndomain = \"x\"\npair = \"both\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[[friends]]\npair = \"client\"\n").has_value());
    CHECK_FALSE(
        ether::core::parse_config("[[friends]]\ndomain = \"x\"\n\n[[friends]]\ndomain = \"x\"\n")
            .has_value());
}

TEST_CASE("server.tls requires cert material") {
    const auto ok = ether::core::parse_config(
        "[server]\ntls = true\n[tls]\ncert = \"/x.pem\"\nkey = \"/y.pem\"\n");
    REQUIRE(ok.has_value());
    CHECK(ok->server_tls);

    CHECK_FALSE(ether::core::parse_config("[server]\ntls = true\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\ntls = \"yes\"\n").has_value());

    const auto off = ether::core::parse_config("[server]\ntls = false\n");
    REQUIRE(off.has_value());
    CHECK_FALSE(off->server_tls);
}

TEST_CASE("office.jwt_secret parses and enforces length") {
    const auto result =
        ether::core::parse_config("[office]\njwt_secret = \"family-secret-0123456789\"\n");
    REQUIRE(result.has_value());
    CHECK(result->office_jwt_secret == "family-secret-0123456789");

    CHECK_FALSE(ether::core::parse_config("[office]\njwt_secret = \"short\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[office]\njwt_secret = 42\n").has_value());
}

TEST_CASE("friends pair defaults to client") {
    const auto result = ether::core::parse_config("[[friends]]\ndomain = \"box.lan\"\n");
    REQUIRE(result.has_value());
    REQUIRE(result->friends.size() == 1);
    CHECK(result->friends[0].pair == "client");
}

TEST_CASE("server.domain parses as a bare host and rejects junk") {
    const auto ok = ether::core::parse_config("[server]\ndomain = \"thefamilyt.ca\"\n");
    REQUIRE(ok.has_value());
    CHECK(ok->server_domain == "thefamilyt.ca");

    const auto ip = ether::core::parse_config("[server]\ndomain = \"199.126.116.9\"\n");
    REQUIRE(ip.has_value());
    CHECK(ip->server_domain == "199.126.116.9");

    CHECK(ether::core::parse_config("[server]\ndomain = \"https://x.ca\"\n").has_value() == false);
    CHECK_FALSE(ether::core::parse_config("[server]\ndomain = \"a b\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\ndomain = \".ca\"\n").has_value());
    CHECK_FALSE(ether::core::parse_config("[server]\ndomain = 7\n").has_value());

    const auto unset = ether::core::parse_config("[storage]\nroot = \"/tmp/e\"\n");
    REQUIRE(unset.has_value());
    CHECK(unset->server_domain.empty());
}

TEST_CASE("office.proxy gates on a plain-http upstream") {
    const auto ok = ether::core::parse_config("[office]\nurl = \"http://127.0.0.1:6080\"\nwopi_url "
                                              "= \"http://x:8443/wopi\"\nproxy = true\n");
    REQUIRE(ok.has_value());
    CHECK(ok->office_proxy);

    CHECK_FALSE(ether::core::parse_config("[office]\nproxy = true\n").has_value());
    CHECK_FALSE(
        ether::core::parse_config("[office]\nurl = \"https://127.0.0.1:6080\"\nproxy = true\n")
            .has_value());
    CHECK_FALSE(ether::core::parse_config("[office]\nproxy = \"yes\"\n").has_value());

    const auto unset = ether::core::parse_config("[storage]\nroot = \"/tmp/e\"\n");
    REQUIRE(unset.has_value());
    CHECK_FALSE(unset->office_proxy);
}

TEST_CASE("login hardening knobs parse and validate") {
    const auto defaults = ether::core::parse_config("[server]\nport = 8080\n");
    REQUIRE(defaults.has_value());
    CHECK(defaults->open_registration);
    CHECK(defaults->min_password_len == 10);

    const auto custom =
        ether::core::parse_config("[server]\nopen_registration = false\nmin_password_len = 16\n");
    REQUIRE(custom.has_value());
    CHECK_FALSE(custom->open_registration);
    CHECK(custom->min_password_len == 16);

    CHECK(ether::core::parse_config("[server]\nopen_registration = \"yes\"\n").has_value() ==
          false);
    CHECK(ether::core::parse_config("[server]\nmin_password_len = 4\n").has_value() == false);
    CHECK(ether::core::parse_config("[server]\nmin_password_len = 512\n").has_value() == false);
}
