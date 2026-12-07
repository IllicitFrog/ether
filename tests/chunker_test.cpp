#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <random>
#include <span>
#include <vector>

#include <ether/content/chunker.hpp>
#include <ether/content/hash.hpp>

namespace {

namespace store = ether::store;

std::vector<std::byte> make_data(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::vector<std::byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<std::byte>(rng() & 0xFF));
    }
    return out;
}

std::vector<std::size_t> cut_sizes(const std::vector<std::vector<std::byte>>& chunks) {
    std::vector<std::size_t> sizes;
    for (const auto& chunk : chunks) {
        sizes.push_back(chunk.size());
    }
    return sizes;
}

} // namespace

TEST_CASE("chunks stay within bounds and reassemble") {
    const store::chunking_params params{64 * 1024, 128 * 1024, 512 * 1024};
    const auto data = make_data(3 * 1024 * 1024, 42);

    store::chunker cutter{params};
    auto chunks = cutter.consume(data);
    for (auto& piece : cutter.flush()) {
        chunks.push_back(std::move(piece));
    }
    REQUIRE(chunks.size() >= 3);

    std::size_t total = 0;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        total += chunks[i].size();
        CHECK(chunks[i].size() <= params.max_size);
        if (i + 1 < chunks.size()) {
            CHECK(chunks[i].size() >= params.min_size);
        }
    }
    CHECK(total == data.size());

    std::vector<std::byte> rejoined;
    for (const auto& chunk : chunks) {
        rejoined.insert(rejoined.end(), chunk.begin(), chunk.end());
    }
    CHECK(rejoined == data);
}

TEST_CASE("cut points are deterministic") {
    const store::chunking_params params{16 * 1024, 32 * 1024, 128 * 1024};
    const auto data = make_data(600 * 1024, 7);

    store::chunker a{params};
    store::chunker b{params};
    CHECK(cut_sizes(a.consume(data)) == cut_sizes(b.consume(data)));
}

TEST_CASE("byte-by-byte feeding matches whole-buffer feeding") {
    const store::chunking_params params{16 * 1024, 32 * 1024, 64 * 1024};
    const auto data = make_data(200 * 1024, 9);

    store::chunker whole{params};
    auto whole_chunks = whole.consume(data);
    for (auto& piece : whole.flush()) {
        whole_chunks.push_back(std::move(piece));
    }

    store::chunker bytewise{params};
    std::vector<std::vector<std::byte>> piecewise;
    for (const std::byte b : data) {
        for (auto& piece : bytewise.consume(std::span<const std::byte>{&b, 1})) {
            piecewise.push_back(std::move(piece));
        }
    }
    for (auto& piece : bytewise.flush()) {
        piecewise.push_back(std::move(piece));
    }

    CHECK(cut_sizes(whole_chunks) == cut_sizes(piecewise));
}

TEST_CASE("appending data keeps existing cut points stable") {
    const store::chunking_params params{16 * 1024, 32 * 1024, 64 * 1024};
    const auto short_data = make_data(300 * 1024, 21);
    std::vector<std::byte> long_data = short_data;
    const auto tail = make_data(100 * 1024, 22);
    long_data.insert(long_data.end(), tail.begin(), tail.end());

    auto content_cuts = [&](const std::vector<std::byte>& input) {
        store::chunker cutter{params};
        auto chunks = cutter.consume(input);
        chunks.pop_back(); // drop the flush remainder (not a content cut)
        return cut_sizes(chunks);
    };

    const auto short_cuts = content_cuts(short_data);
    const auto long_cuts = content_cuts(long_data);
    REQUIRE(short_cuts.size() <= long_cuts.size());
    for (std::size_t i = 0; i < short_cuts.size(); ++i) {
        CHECK(short_cuts[i] == long_cuts[i]);
    }
}

TEST_CASE("average chunk size lands near the target") {
    const store::chunking_params params{64 * 1024, 128 * 1024, 512 * 1024};
    const auto data = make_data(8 * 1024 * 1024, 100);

    store::chunker cutter{params};
    auto chunks = cutter.consume(data);
    for (auto& piece : cutter.flush()) {
        chunks.push_back(std::move(piece));
    }
    chunks.pop_back(); // exclude the final partial chunk from the average

    std::uint64_t total = 0;
    for (const auto& chunk : chunks) {
        total += chunk.size();
    }
    const double average = static_cast<double>(total) / static_cast<double>(chunks.size());
    CHECK(average > 0.4 * static_cast<double>(params.avg_size));
    CHECK(average < 2.5 * static_cast<double>(params.avg_size));
}

TEST_CASE("flushing twice yields nothing extra") {
    const store::chunking_params params{64, 128, 512};
    store::chunker cutter{params};
    (void)cutter.consume(store::as_bytes("hello"));
    (void)cutter.flush();
    CHECK(cutter.flush().empty());
}
