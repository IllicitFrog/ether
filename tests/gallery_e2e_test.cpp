// Gallery spaces: commit-time EXIF indexing, photo-meta serving and
// transform-as-new-version edits.

#include <algorithm>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include "image_fixture.hpp"
#include "native_support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;

using ether::test::body_request;
using ether::test::body_response;
using ether::test::login_token;
using ether::test::make_zip;
using ether::test::make_zip_mixed;
using ether::test::native_env;
using ether::test::native_stack;
using ether::test::send;
using ether::test::send_raw;
using ether::test::send_with_headers;
using ether::test::temp_dir;
using ether::test::upload_file;

} // namespace

TEST_CASE("native spaces: commit indexes exif and photo-meta serves it") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Snaps"}, {"kind", "gallery"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    // Folders are plain dirs in the node tree.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                 json::serialize(json::object{{"name", "2026"}, {"kind", "dir"}}))
                .result_int() == 201);

    const std::vector<std::byte> photo = image_fixture::tiny_jpeg();
    const std::string nid = upload_file(s.port, token, sid, "gradient.jpg", photo);

    const auto meta = send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/photo-meta", token);
    REQUIRE(meta.result_int() == 200);
    const auto obj = json::parse(meta.body()).as_object();
    CHECK(obj.at("width").as_int64() == 64);
    CHECK(obj.at("height").as_int64() == 64);

    // EXIF-bearing uploads keep their capture data for the info panel.
    const std::vector<std::byte> exif =
        image_fixture::exif_jpeg("Testcam", "X-100", "2026:12:08 09:30:00", false, false);
    const std::string exif_id = upload_file(s.port, token, sid, "meta.jpg", exif);
    const auto exif_meta =
        send(s.port, http::verb::get, "/api/v1/nodes/" + exif_id + "/photo-meta", token);
    REQUIRE(exif_meta.result_int() == 200);
    const auto exif_obj = json::parse(exif_meta.body()).as_object();
    CHECK(exif_obj.at("taken_at").as_string() == "2026:12:08 09:30:00");
    CHECK(exif_obj.at("make").as_string() == "Testcam");

    // Thumbnails are served for gallery grids.
    const auto thumb =
        send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/thumb?size=256", token);
    CHECK(thumb.result_int() == 200);

    // A gallery space is still a node tree: files listing works.
    const auto children =
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?parent_id=root", token);
    REQUIRE(children.result_int() == 200);
    CHECK(json::parse(children.body()).as_array().size() == 3);
    // Listings carry the creation timestamp for sort UIs.
    CHECK(json::parse(children.body()).as_array().at(0).as_object().if_contains("created_at") !=
          nullptr);

    // include=media batches EXIF onto the listing for sort/group UIs.
    const auto with_media =
        send(s.port, http::verb::get,
             "/api/v1/spaces/" + sid + "/nodes?parent_id=root&include=media", token);
    REQUIRE(with_media.result_int() == 200);
    const auto listed = json::parse(with_media.body()).as_array();
    REQUIRE(listed.size() == 3);
    for (const auto& item : listed) {
        const auto& entry = item.as_object();
        if (entry.at("name").as_string() == "gradient.jpg") {
            const auto& media = entry.at("media").as_object();
            CHECK(media.at("width").as_int64() == 64);
            CHECK(media.at("height").as_int64() == 64);
            CHECK(media.at("taken_at").is_string());
            CHECK((media.at("lat").is_double() || media.at("lat").is_null()));
        } else if (entry.at("name").as_string() == "meta.jpg") {
            const auto& media = entry.at("media").as_object();
            CHECK(media.at("taken_at").as_string() == "2026:12:08 09:30:00");
            CHECK(media.at("make").as_string() == "Testcam");
            CHECK(media.at("model").as_string() == "X-100");
        } else {
            // Folders never carry photo metadata.
            CHECK_FALSE(entry.if_contains("media") != nullptr);
        }
    }

    // Regression: request bodies past Beast's 1 MiB default request limit
    // must be accepted (the server configures a larger body_limit).
    std::vector<std::byte> big(1536 * 1024);
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<std::byte>(i & 0xFF);
    }
    const std::string big_id = upload_file(s.port, token, sid, "big.bin", big);
    const auto big_meta = send(s.port, http::verb::get, "/api/v1/nodes/" + big_id, token);
    CHECK(big_meta.result_int() == 200);
}

TEST_CASE("native spaces: transform edits a photo as a new version") {
    native_env env;
    auto& pool = env.pool;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Edits"}, {"kind", "gallery"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    const std::string nid =
        upload_file(s.port, token, sid, "grad.jpg", image_fixture::rect_jpeg(32, 64));

    // A quarter turn lands as a new current version.
    const auto turned = send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
                             json::serialize(json::object{{"rotate", 90}}));
    REQUIRE(turned.result_int() == 201);
    const auto turned_obj = json::parse(turned.body()).as_object();
    const std::string turned_version = std::string{turned_obj.at("version_id").as_string()};
    CHECK(turned_obj.at("node").as_object().at("current_version_id").as_string() == turned_version);

    // The stored content really is the rotated image.
    const auto got = send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/content", token);
    REQUIRE(got.result_int() == 200);
    // ?download=1 forces a save in every engine: attachment disposition
    // carrying the node name, absent on the plain render request.
    const auto forced =
        send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/content?download=1", token);
    REQUIRE(forced.result_int() == 200);
    CHECK(std::string{forced.at(http::field::content_disposition)} ==
          "attachment; filename=\"grad.jpg\"");
    CHECK(std::none_of(got.begin(), got.end(), [](const auto& field) {
        return field.name() == http::field::content_disposition;
    }));
    int w = 0;
    int h = 0;
    int comp = 0;
    REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(got.body().data()),
                                  static_cast<int>(got.body().size()), &w, &h, &comp) != 0);
    CHECK(w == 64);
    CHECK(h == 32);

    // Cropping composes on top; the old versions are all retained.
    const auto cropped =
        send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
             json::serialize(json::object{
                 {"rotate", 0}, {"crop", json::object{{"x", 0}, {"y", 0}, {"w", 16}, {"h", 16}}}}));
    REQUIRE(cropped.result_int() == 201);
    const auto small = send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/content", token);
    REQUIRE(small.result_int() == 200);
    REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(small.body().data()),
                                  static_cast<int>(small.body().size()), &w, &h, &comp) != 0);
    CHECK(w == 16);
    CHECK(h == 16);
    const auto versions =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/versions", token).body())
            .as_array();
    CHECK(versions.size() == 3);

    // Capture metadata outlives the edit: a re-encode carries no EXIF, so
    // the photo-meta row must keep taken_at/camera and only move dims.
    const auto exif_id =
        upload_file(s.port, token, sid, "meta.jpg",
                    image_fixture::exif_photo_jpeg(32, 64, "TestCam", "X-100",
                                                   "2026:12:08 09:30:00", false, false));
    const auto exif_turned =
        send(s.port, http::verb::post, "/api/v1/nodes/" + exif_id + "/transform", token,
             json::serialize(json::object{{"rotate", 90}}));
    REQUIRE(exif_turned.result_int() == 201);
    const auto exif_meta =
        send(s.port, http::verb::get, "/api/v1/nodes/" + exif_id + "/photo-meta", token);
    REQUIRE(exif_meta.result_int() == 200);
    const auto exif_obj = json::parse(exif_meta.body()).as_object();
    CHECK(exif_obj.at("taken_at").as_string() == "2026:12:08 09:30:00");
    CHECK(exif_obj.at("make").as_string() == "TestCam");
    CHECK(exif_obj.at("width").as_int64() == 64);
    CHECK(exif_obj.at("height").as_int64() == 32);

    // PNG transforms keep the extension's format, and a sideways
    // orientation tag bakes upright without user rotation.
    const std::string png_id =
        upload_file(s.port, token, sid, "pic.png", image_fixture::tiny_png());
    const auto png_turned = send(s.port, http::verb::post, "/api/v1/nodes/" + png_id + "/transform",
                                 token, json::serialize(json::object{{"rotate", 90}}));
    REQUIRE(png_turned.result_int() == 201);
    const auto png_got =
        send(s.port, http::verb::get, "/api/v1/nodes/" + png_id + "/content", token);
    REQUIRE(png_got.result_int() == 200);
    const auto png_bytes = png_got.body();
    CHECK(png_bytes.size() >= 8);
    CHECK(png_bytes.substr(0, 4) == std::string{"\x89PNG", 4});
    REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(png_bytes.data()),
                                  static_cast<int>(png_bytes.size()), &w, &h, &comp) != 0);
    CHECK(w == 16);
    CHECK(h == 32);

    const std::string side_id =
        upload_file(s.port, token, sid, "side.jpg", image_fixture::oriented_jpeg(32, 64, 6));
    const auto side_turned =
        send(s.port, http::verb::post, "/api/v1/nodes/" + side_id + "/transform", token,
             json::serialize(json::object{{"rotate", 0}}));
    REQUIRE(side_turned.result_int() == 201);
    const auto side_got =
        send(s.port, http::verb::get, "/api/v1/nodes/" + side_id + "/content", token);
    REQUIRE(side_got.result_int() == 200);
    REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(side_got.body().data()),
                                  static_cast<int>(side_got.body().size()), &w, &h, &comp) != 0);
    CHECK(w == 64);
    CHECK(h == 32);

    // WebP rotates through the same route and keeps its format; stb
    // cannot read the result, so dimensions come from libwebp.
    const std::string webp_id =
        upload_file(s.port, token, sid, "shot.webp", image_fixture::lossless_webp(32, 64));
    const auto webp_turned =
        send(s.port, http::verb::post, "/api/v1/nodes/" + webp_id + "/transform", token,
             json::serialize(json::object{{"rotate", 90}}));
    REQUIRE(webp_turned.result_int() == 201);
    const auto webp_got =
        send(s.port, http::verb::get, "/api/v1/nodes/" + webp_id + "/content", token);
    REQUIRE(webp_got.result_int() == 200);
    const std::string webp_bytes = webp_got.body();
    CHECK(webp_bytes.substr(0, 4) == "RIFF");
    CHECK(webp_bytes.substr(8, 4) == "WEBP");
    CHECK(webp_bytes.substr(12, 4) == "VP8L");
    int ww = 0;
    int wh = 0;
    REQUIRE(WebPGetInfo(reinterpret_cast<const uint8_t*>(webp_bytes.data()), webp_bytes.size(), &ww,
                        &wh) != 0);
    CHECK(ww == 64);
    CHECK(wh == 32);

    // Capture data from a webp EXIF chunk lands in photo-meta at commit
    // and only the dimensions move on edit — same contract as JPEG.
    const std::string webp_meta_id =
        upload_file(s.port, token, sid, "meta.webp",
                    image_fixture::exif_webp(image_fixture::lossless_webp(32, 64), "TestCam",
                                             "X-100", "2026:12:08 09:30:00", 6));
    const auto webp_meta_turned =
        send(s.port, http::verb::post, "/api/v1/nodes/" + webp_meta_id + "/transform", token,
             json::serialize(json::object{{"rotate", 0}}));
    REQUIRE(webp_meta_turned.result_int() == 201);
    const auto webp_meta =
        send(s.port, http::verb::get, "/api/v1/nodes/" + webp_meta_id + "/photo-meta", token);
    REQUIRE(webp_meta.result_int() == 200);
    const auto webp_meta_obj = json::parse(webp_meta.body()).as_object();
    CHECK(webp_meta_obj.at("taken_at").as_string() == "2026:12:08 09:30:00");
    CHECK(webp_meta_obj.at("make").as_string() == "TestCam");
    CHECK(webp_meta_obj.at("width").as_int64() == 64);
    CHECK(webp_meta_obj.at("height").as_int64() == 32);

    // Rejects: bad rotate value, out-of-bounds crop, directories,
    // non-image files, trashed nodes and read-only grants.
    CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
               json::serialize(json::object{{"rotate", 45}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
               json::serialize(json::object{
                   {"rotate", 0}, {"crop", json::object{{"x", -1}, {"y", 0}, {"w", 8}, {"h", 8}}}}))
              .result_int() == 400);
    const auto folder = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                             json::serialize(json::object{{"name", "f"}, {"kind", "dir"}}));
    REQUIRE(folder.result_int() == 201);
    const std::string dir_id =
        std::string{json::parse(folder.body()).as_object().at("id").as_string()};
    CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + dir_id + "/transform", token,
               json::serialize(json::object{{"rotate", 90}}))
              .result_int() == 400);
    const std::string bin_id =
        upload_file(s.port, token, sid, "blob.bin", std::vector<std::byte>(128, std::byte{0}));
    CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + bin_id + "/transform", token,
               json::serialize(json::object{{"rotate", 90}}))
              .result_int() == 415);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + nid, token).result_int() == 204);
    CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
               json::serialize(json::object{{"rotate", 90}}))
              .result_int() == 409);

    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
    const std::string gil = login_token(s.port, "gil", "native pass 3");
    REQUIRE(!gil.empty());
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "gil"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + exif_id + "/transform", gil,
               json::serialize(json::object{{"rotate", 90}}))
              .result_int() == 403);

    // Orphaned thumbnails die with their version: view the thumb, purge
    // the node, run the retention sweep — the row must be gone.
    REQUIRE(send(s.port, http::verb::get, "/api/v1/nodes/" + exif_id + "/thumb?size=256", token)
                .result_int() == 200);
    auto thumbs = ether::test::run(pool.query("SELECT count(*)::text FROM photo_thumbnails"));
    REQUIRE(std::stoll(*thumbs.rows[0].cells[0]) == 1);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + exif_id, token).result_int() ==
            204);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + exif_id + "?purge=1", token)
                .result_int() == 204);
    ether::test::run(ether::sync::enforce_retention_all(pool, s.storage));
    thumbs = ether::test::run(pool.query("SELECT count(*)::text FROM photo_thumbnails"));
    CHECK(*thumbs.rows[0].cells[0] == "0");
}

TEST_CASE("native spaces: gallery tags set, list and ride the media join") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Snaps"}, {"kind", "gallery"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};
    const std::string a = upload_file(s.port, token, sid, "a.jpg", image_fixture::tiny_jpeg());
    const std::string b = upload_file(s.port, token, sid, "b.jpg", image_fixture::tiny_jpeg());

    // Setting replaces the whole list; messy input canonicalizes (" Beach "
    // and "beach" unify).
    const auto put =
        send(s.port, http::verb::put, "/api/v1/nodes/" + a + "/photo-tags", token,
             json::serialize(json::object{{"tags", json::array{" Beach ", "sunset", "beach"}}}));
    REQUIRE(put.result_int() == 200);
    const auto stored = json::parse(put.body()).as_object().at("tags").as_array();
    REQUIRE(stored.size() == 2);
    CHECK(stored.at(0).as_string() == "beach");
    CHECK(stored.at(1).as_string() == "sunset");

    // Tags ride the media join so the gallery can filter without refetches.
    const auto listed =
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?include=media", token);
    REQUIRE(listed.result_int() == 200);
    for (const auto& node : json::parse(listed.body()).as_array()) {
        if (node.as_object().at("id").as_string() != a) {
            continue;
        }
        const auto tags = node.as_object().at("media").as_object().at("tags").as_array();
        REQUIRE(tags.size() == 2);
        CHECK(tags.at(0).as_string() == "beach");
    }

    // Distinct tags with counts; replacing shrinks them again.
    const auto counts = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/photo-tags", token).body());
    REQUIRE(counts.as_object().at("tags").as_array().size() == 2);
    CHECK(send(s.port, http::verb::put, "/api/v1/nodes/" + a + "/photo-tags", token,
               json::serialize(json::object{{"tags", json::array{"sunset"}}}))
              .result_int() == 200);
    const auto after = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/photo-tags", token).body());
    const auto rows = after.as_object().at("tags").as_array();
    REQUIRE(rows.size() == 1);
    CHECK(rows.at(0).as_object().at("tag").as_string() == "sunset");
    CHECK(rows.at(0).as_object().at("count").as_int64() == 1);

    // Validation: too many tags and bad charset both reject cleanly.
    json::array many;
    for (int i = 0; i < 21; i++) {
        many.push_back(json::string{"tag" + std::to_string(i)});
    }
    CHECK(send(s.port, http::verb::put, "/api/v1/nodes/" + a + "/photo-tags", token,
               json::serialize(json::object{{"tags", std::move(many)}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::put, "/api/v1/nodes/" + a + "/photo-tags", token,
               json::serialize(json::object{{"tags", json::array{"bad,comma"}}}))
              .result_int() == 400);

    // Folders are not photos.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                 json::serialize(json::object{{"name", "2026"}, {"kind", "dir"}}))
                .result_int() == 201);
    const auto dirs = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?parent=root", token)
            .body());
    std::string dir_id;
    for (const auto& node : dirs.as_array()) {
        if (node.as_object().at("is_dir").as_bool()) {
            dir_id = std::string{node.as_object().at("id").as_string()};
        }
    }
    REQUIRE(!dir_id.empty());
    CHECK(send(s.port, http::verb::put, "/api/v1/nodes/" + dir_id + "/photo-tags", token,
               json::serialize(json::object{{"tags", json::array{"beach"}}}))
              .result_int() == 400);

    // Viewers read the tag list but cannot write tags or manage them.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
    const std::string gil = login_token(s.port, "gil", "native pass 3");
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "gil"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    CHECK(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/photo-tags", gil).result_int() ==
        200);

    // Tag manager: rename merges onto an existing tag; delete strips.
    REQUIRE(send(s.port, http::verb::put, "/api/v1/nodes/" + b + "/photo-tags", token,
                 json::serialize(json::object{{"tags", json::array{"beach"}}}))
                .result_int() == 200);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/rename", gil,
               json::serialize(json::object{{"from", "sunset"}, {"to", "golden hour"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/rename", token,
               json::serialize(json::object{{"from", "sunset"}, {"to", "bad,comma"}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/rename", token,
               json::serialize(json::object{{"from", "sunset"}, {"to", "beach"}}))
              .result_int() == 200);
    {
        const auto media_all = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?include=media", token)
                .body());
        for (const auto& node : media_all.as_array()) {
            if (!node.as_object().contains("media")) {
                continue;
            }
            const auto tags = node.as_object().at("media").as_object().at("tags").as_array();
            // The merge must not duplicate "beach" inside one photo's array.
            std::vector<std::string> seen;
            for (const auto& tag : tags) {
                seen.push_back(std::string{tag.as_string()});
            }
            CHECK(std::find(seen.begin(), seen.end(), "sunset") == seen.end());
            CHECK(std::ranges::count(seen, "beach") <= 1);
        }
    }
    const auto merged = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/photo-tags", token).body());
    {
        const auto tag_rows = merged.as_object().at("tags").as_array();
        REQUIRE(tag_rows.size() == 1);
        CHECK(tag_rows.at(0).as_object().at("tag").as_string() == "beach");
        CHECK(tag_rows.at(0).as_object().at("count").as_int64() == 2);
    }
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/delete", gil,
               json::serialize(json::object{{"tag", "beach"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/delete", token,
               json::serialize(json::object{{"tag", "beach"}}))
              .result_int() == 200);
    const auto empty = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/photo-tags", token).body());
    CHECK(empty.as_object().at("tags").as_array().size() == 0);

    CHECK(send(s.port, http::verb::put, "/api/v1/nodes/" + b + "/photo-tags", gil,
               json::serialize(json::object{{"tags", json::array{"nope"}}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/rename", gil,
               json::serialize(json::object{{"from", "beach"}, {"to", "golden hour"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/photo-tags/delete", gil,
               json::serialize(json::object{{"tag", "beach"}}))
              .result_int() == 403);
}
