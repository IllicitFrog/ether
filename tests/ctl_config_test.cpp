// ctl.toml load/save/resolve: the precedence contract (flags > env > file >
// defaults) and the 0600 on-disk discipline the saved session token needs.

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>

#include <ether/client/config.hpp>

namespace {

// Unique temp dir per test run; removed on scope exit.
struct scratch_dir {
    std::filesystem::path path;
    scratch_dir()
        : path{std::filesystem::temp_directory_path() /
               ("ether-ctl-cfg-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))} {
        std::filesystem::create_directories(path);
    }
    ~scratch_dir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

TEST_CASE("ctl config: missing file is an all-unset config") {
    const scratch_dir dir;
    const auto loaded = ether::client::load_ctl_config(dir.path / "ctl.toml");
    CHECK(loaded.host.empty());
    CHECK(loaded.port.empty());
    CHECK(!loaded.plain.has_value());
    CHECK(!loaded.verify.has_value());
    CHECK(loaded.pinned_cert.empty());
    CHECK(loaded.token.empty());
}

TEST_CASE("ctl config: save/load round-trips every field") {
    const scratch_dir dir;
    const auto path = dir.path / "nested" / "ctl.toml";
    ether::client::ctl_config config;
    config.host = "server.lan";
    config.port = "8443";
    config.plain = false;
    config.verify = true;
    config.pinned_cert = "aa:bb:cc\"dd\\ee";
    config.token = "tok with \"quotes\" and \\ backslashes";
    ether::client::save_ctl_config(path, config);

    // Parent dirs were created for the nested path.
    const auto loaded = ether::client::load_ctl_config(path);
    REQUIRE(loaded.host == "server.lan");
    REQUIRE(loaded.port == "8443");
    REQUIRE(loaded.plain == false);
    REQUIRE(loaded.verify == true);
    REQUIRE(loaded.pinned_cert == config.pinned_cert);
    REQUIRE(loaded.token == config.token);
#if !defined(_WIN32)
    const auto perms = std::filesystem::status(path).permissions();
    CHECK((perms & std::filesystem::perms::group_all) == std::filesystem::perms::none);
    CHECK((perms & std::filesystem::perms::others_all) == std::filesystem::perms::none);
#endif
}

TEST_CASE("ctl config: malformed files report the parse error") {
    const scratch_dir dir;
    const auto path = dir.path / "ctl.toml";
    {
        std::ofstream file{path};
        file << "host = [broken\n";
    }
    CHECK_THROWS(ether::client::load_ctl_config(path));
}

TEST_CASE("ctl config: resolution follows flags > env > file > defaults") {
    ether::client::ctl_config file;
    file.host = "file.host";
    file.port = "9999";
    file.plain = true;
    file.verify = true;
    file.pinned_cert = "pin-from-file";
    file.token = "file-token";

    // No overrides: file wins over defaults.
    ether::client::ctl_overrides none;
    const auto resolved = ether::client::resolve_ctl(file, none);
    CHECK(resolved.host == "file.host");
    CHECK(resolved.port == "9999");
    CHECK(resolved.tls == false); // plain=true from file
    CHECK(resolved.verify == true);
    CHECK(resolved.pinned_cert == "pin-from-file");
    CHECK(resolved.token == "file-token");

    // Empty file: built-in defaults apply.
    const auto defaulted =
        ether::client::resolve_ctl(ether::client::ctl_config{}, ether::client::ctl_overrides{});
    CHECK(defaulted.host == "127.0.0.1");
    CHECK(defaulted.port == "443");
    CHECK(defaulted.tls == true);
    CHECK(defaulted.verify == false);
    CHECK(defaulted.token.empty());

    // Flags/env override the file per-field only.
    ether::client::ctl_overrides flags;
    flags.host = "flag.host";
    flags.port = "1234";
    flags.plain = false;
    flags.verify = false;
    flags.token = "env-token";
    const auto mixed = ether::client::resolve_ctl(file, flags);
    CHECK(mixed.host == "flag.host");
    CHECK(mixed.port == "1234");
    CHECK(mixed.tls == true);
    CHECK(mixed.verify == false);
    CHECK(mixed.pinned_cert == "pin-from-file"); // untouched flag keeps the file pin
    CHECK(mixed.token == "env-token");
}
