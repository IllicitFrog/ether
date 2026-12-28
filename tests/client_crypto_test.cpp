// Vault and chat crypto compatibility: the tray reimplements the web vault's
// crypto (apps/web/src/vault-crypto.ts) and the chat E2EE
// (apps/web/src/chat-crypto.ts), so the primitives are pinned to test
// vectors generated with Node's crypto (same OpenSSL) plus the wire formats
// the web produces.

#include <ether/client/chat_crypto.hpp>
#include <ether/client/vault_crypto.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>

namespace {

std::string to_hex(const std::vector<std::byte>& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (const std::byte b : bytes) {
        out += digits[std::to_integer<int>(b) >> 4];
        out += digits[std::to_integer<int>(b) & 0xf];
    }
    return out;
}

constexpr auto kEntryIv = "ABEiM0RVZneImaq7";
constexpr auto kEntryBlob =
    "oaSE2jsLLjxSQrQ+Vq73T1UgiXdnSFeV//xzgv/Rc95ausoezj7Xe1R0tu3gAUj9Z4S2WfILYQSKGwe44wLJbtse"
    "6328ngBfMl8C5xCuQGxp5PQ0BiY=";

int b64_value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

std::vector<std::byte> from_base64(const std::string& text) {
    std::vector<std::byte> out;
    int buffer = 0;
    int bits = 0;
    for (const char c : text) {
        if (c == '=')
            break;
        const int value = b64_value(c);
        if (value < 0)
            throw std::runtime_error("bad base64");
        buffer = buffer << 6 | value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::byte>((buffer >> bits) & 0xff));
        }
    }
    return out;
}

std::vector<std::byte> from_hex(const std::string& hex) {
    std::vector<std::byte> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        out.push_back(static_cast<std::byte>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    }
    return out;
}

} // namespace

TEST_CASE("vault crypto matches the web implementation") {
    SECTION("PBKDF2-HMAC-SHA-256 test vectors (raw salt 73616c74 = \"salt\")") {
        CHECK(to_hex(ether::client::derive_vault_key("password", "73616c74", 1)) ==
              "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
        CHECK(to_hex(ether::client::derive_vault_key("password", "73616c74", 2)) ==
              "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
    }

    SECTION("web-format sealed entry decrypts and re-seals identically") {
        // Produced by Node with the same primitives; the plaintext is the
        // entry JSON the web seals: {title, url, username, secret, notes}.
        const auto key =
            from_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
        const auto plain = ether::client::open_sealed_text(key, kEntryBlob, kEntryIv);
        CHECK(plain == "{\"title\":\"t\",\"url\":\"u\",\"username\":\"user\",\"secret\":\"s3cret\","
                       "\"notes\":\"\"}");
        // Sealing the same plaintext with the same key/iv reproduces the web's
        // blob byte-for-byte (ciphertext||tag).
        CHECK(ether::client::seal_text(key, plain, kEntryIv) == kEntryBlob);
    }

    SECTION("tampered blobs fail authentication") {
        const auto key = ether::client::derive_vault_key("password", "73616c74", 1);
        std::string tampered = kEntryBlob;
        tampered[0] = tampered[0] == 'o' ? 'p' : 'o';
        CHECK_THROWS(ether::client::open_sealed_text(key, tampered, kEntryIv));
        // A different key must not decrypt it either.
        const auto other = ether::client::derive_vault_key("wrong password", "73616c74", 1);
        CHECK_THROWS(ether::client::open_sealed_text(other, kEntryBlob, kEntryIv));
    }

    SECTION("entry helper parses the web's item payload shape") {
        const auto key =
            from_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
        const auto entry = ether::client::open_vault_entry(key, kEntryBlob, kEntryIv);
        CHECK(entry.title == "t");
        CHECK(entry.url == "u");
        CHECK(entry.username == "user");
        CHECK(entry.secret == "s3cret");
        CHECK(entry.notes.empty());
        // A wrong key throws exactly like the raw open.
        const auto wrong = ether::client::derive_vault_key("nope", "73616c74", 1);
        CHECK_THROWS(ether::client::open_vault_entry(wrong, kEntryBlob, kEntryIv));
    }

    SECTION("check blob verification matches the web's unlock") {
        const auto key = ether::client::derive_vault_key("password", "73616c74", 600000);
        // The vaults row's check_blob: JSON {"blob","iv"} sealing the known
        // constant — produced here with the same primitives the web uses.
        const std::string check = "{\"blob\":\"" +
                                  ether::client::seal_text(key, "ether-vault-check-v1", kEntryIv) +
                                  "\",\"iv\":\"" + kEntryIv + "\"}";
        CHECK(ether::client::verify_vault_key(key, check));
        CHECK_FALSE(ether::client::verify_vault_key(
            ether::client::derive_vault_key("wrong", "73616c74", 600000), check));
        // Malformed JSON and missing fields are "no", never a throw.
        CHECK_FALSE(ether::client::verify_vault_key(key, "not json"));
        CHECK_FALSE(ether::client::verify_vault_key(key, "{\"blob\":\"x\"}"));
    }
}

TEST_CASE("chat crypto matches the web implementation") {
    // Generated by Node with the web's algorithms: ECDH P-256 (the sender
    // wraps for the recipient), HKDF-SHA-256 (salt = conversation id, info =
    // "ether-chat-ck"), bags sealed without AAD, messages sealed under the
    // conversation key with the AAD "ether-chat:<conversation id>".
    const auto my_key = from_base64(
        "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgO8g8J+0lGrIyKLKgwS9pQ35FT3pnt+kVkTl+"
        "xzoDNbmhRANCAAQka82ZBipOm9jSA87yglBXecxSVcXebwsjMK7xtbp/Xdw7W8qo4AYgwENBDNJU/NUbxANwJSd"
        "aHqVHSPzbvpoc");
    const std::string sender_spki =
        "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE61aKktnQXwEzCzQkOHzq2+vdtn7Hk/IOJfR9w07vis/j16hwL8cs"
        "gU0AGEvbX3Ur2KjgG2YljMTY8HVr7haBAA==";
    const std::string cid = "11111111-2222-3333-4444-555555555555";

    SECTION("unwrap a key bag addressed to me") {
        const auto ck = ether::client::unwrap_conversation_key(
            my_key, sender_spki, "tFK1L4hg37Pw4GO8Va0AuhQYO5Uq8wojOsCLazoJ6yAEsvKLGr4iGjbE+zew3Q6M",
            "CgsMDQ4PERITFBUW", cid);
        CHECK(to_hex(ck) == "02814839ebcb6a4306b7c74f59044549ae01bb3b057e34321b963e5e349c992e");
    }

    SECTION("open a message sealed with the conversation key") {
        const auto ck =
            from_hex("02814839ebcb6a4306b7c74f59044549ae01bb3b057e34321b963e5e349c992e");
        CHECK(ether::client::open_chat_message(
                  ck, cid, "pwv1OyCW6iWTkJkCaSddcKBAPyWBatLybDzZ+DZil+gK+1hqvcTBC7KQ",
                  "ISIjJCUmJygpKiss") == "hello from the tray vector");
        // The same conversation key re-seals it deterministically given the
        // same iv, and the round trip reads back the plaintext.
        const auto resealed = ether::client::seal_chat_message(ck, cid, "hello again");
        CHECK(ether::client::open_chat_message(ck, cid, resealed.blob, resealed.iv) ==
              "hello again");
    }

    SECTION("a bag from another conversation does not unwrap") {
        CHECK_THROWS(ether::client::unwrap_conversation_key(
            my_key, sender_spki, "tFK1L4hg37Pw4GO8Va0AuhQYO5Uq8wojOsCLazoJ6yAEsvKLGr4iGjbE+zew3Q6M",
            "CgsMDQ4PERITFBUW", "99999999-2222-3333-4444-555555555555"));
    }

    SECTION("wrap and unwrap round-trip") {
        const auto ck =
            from_hex("02814839ebcb6a4306b7c74f59044549ae01bb3b057e34321b963e5e349c992e");
        const auto bag = ether::client::wrap_conversation_key(my_key, sender_spki, ck, cid);
        const auto unwrapped =
            ether::client::unwrap_conversation_key(my_key, sender_spki, bag.blob, bag.iv, cid);
        CHECK(to_hex(unwrapped) == to_hex(ck));
    }

    SECTION("call signals seal under their own AAD") {
        // Node vector: same conversation key, AAD "ether-call:<conversation id>".
        const auto ck =
            from_hex("02814839ebcb6a4306b7c74f59044549ae01bb3b057e34321b963e5e349c992e");
        const std::vector<std::byte> expected = {std::byte{'c'}, std::byte{'a'}, std::byte{'l'},
                                                 std::byte{'l'}, std::byte{' '}, std::byte{'p'},
                                                 std::byte{'i'}, std::byte{'n'}, std::byte{'g'}};
        CHECK(ether::client::open_call_bytes(
                  ck, cid, "o0V/HCaYqZRBFnyPMnzGZHAYMpWhTkw8oQ==", "AQIDBAUGBwgJCgsM") == expected);
        const auto resealed_bytes = std::vector<std::byte>{std::byte{'r'}, std::byte{'t'}};
        const auto resealed = ether::client::seal_call_bytes(ck, cid, resealed_bytes);
        CHECK(ether::client::open_call_bytes(ck, cid, resealed.blob, resealed.iv) ==
              resealed_bytes);
        // A message body cannot be replayed as a signal (or vice versa): the
        // AADs differ, so each refuses the other's ciphertext.
        CHECK_THROWS(ether::client::open_call_bytes(
            ck, cid, "pwv1OyCW6iWTkJkCaSddcKBAPyWBatLybDzZ+DZil+gK+1hqvcTBC7KQ",
            "ISIjJCUmJygpKiss"));
    }
}
