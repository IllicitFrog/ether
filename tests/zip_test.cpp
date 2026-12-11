#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include <ether/sync/zip.hpp>

#include <cstring>
#include <string>
#include <vector>

namespace {

namespace net = boost::asio;
using namespace ether::sync;

std::span<const std::byte> bytes(std::string_view text) {
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

std::vector<std::byte> make_archive() {
    zip::writer w;
    std::vector<std::byte> archive;
    for (const auto& part : {w.add("manifest.json", bytes("{\"format\":1}")),
                             w.add("spaces/Home/notes.txt", bytes("hello world")),
                             w.add("empty.bin", std::span<const std::byte>{}),
                             w.add("spaces/Home/photo.bin", bytes(std::string(200000, 'z')))}) {
        archive.insert(archive.end(), part.begin(), part.end());
    }
    const auto tail = w.finish();
    archive.insert(archive.end(), tail.begin(), tail.end());
    return archive;
}

net::awaitable<std::expected<zip::reader, std::string>>
parse_sync(const std::vector<std::byte>& archive) {
    co_return co_await zip::reader::parse(
        [&archive](std::uint64_t offset,
                   std::uint32_t length) -> net::awaitable<std::vector<std::byte>> {
            co_return std::vector<std::byte>{archive.begin() + static_cast<std::ptrdiff_t>(offset),
                                             archive.begin() +
                                                 static_cast<std::ptrdiff_t>(offset + length)};
        },
        archive.size());
}

template <typename T> T run(net::awaitable<T> aw) {
    net::io_context io;
    auto future = net::co_spawn(io, std::move(aw), net::use_future);
    io.run();
    return future.get();
}

} // namespace

TEST_CASE("zip round-trips stored entries", "[zip]") {
    const std::vector<std::byte> archive = make_archive();

    auto parsed = run(parse_sync(archive));
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->entries().size() == 4);
    CHECK(parsed->entries()[0].name == "manifest.json");
    CHECK(parsed->entries()[1].name == "spaces/Home/notes.txt");
    CHECK(parsed->entries()[3].name == "spaces/Home/photo.bin");
    CHECK(parsed->entries()[3].size == 200000);

    auto data = run(parsed->entry_data(parsed->entries()[1]));
    REQUIRE(data.has_value());
    CHECK(std::string{reinterpret_cast<const char*>(data->data()), data->size()} == "hello world");

    auto empty = run(parsed->entry_data(parsed->entries()[2]));
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
}

TEST_CASE("zip reader rejects damage", "[zip]") {
    std::vector<std::byte> archive = make_archive();

    // Truncated archive has no EOCD.
    std::vector<std::byte> half{archive.begin(),
                                archive.begin() + static_cast<long>(archive.size() / 2)};
    CHECK_FALSE(run(parse_sync(half)).has_value());

    // Flip one payload byte: the CRC check must catch it. Entry 0 is
    // "manifest.json" — 30-byte header + 12-byte name, data starts at 42.
    archive[44] = static_cast<std::byte>(~std::to_integer<int>(archive[44]));
    auto damaged = run(parse_sync(archive));
    REQUIRE(damaged.has_value());
    CHECK_FALSE(run(damaged->entry_data(damaged->entries()[0])).has_value());
}

TEST_CASE("zip names are sanitized", "[zip]") {
    CHECK(zip::safe_name("/etc/passwd") == "etc/passwd");
    CHECK(zip::safe_name("C:\\Users\\cory\\photo.png") == "Users/cory/photo.png");
    CHECK(zip::safe_name("../../escape.txt") == "escape.txt");
    CHECK(zip::safe_name("a/../../b.txt") == "b.txt");
    CHECK(zip::safe_name("plain name.txt") == "plain name.txt");
    CHECK(zip::safe_name("///") == "unnamed");
}
