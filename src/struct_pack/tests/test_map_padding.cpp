#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <ylt/struct_pack.hpp>

#include "doctest.h"

namespace {

// Layout on common ABIs (including MSVC x64 as reported in the issue):
//   sizeof(map_padding_value) = 40
//   sizeof(std::pair<const short, map_padding_value>) = 44
// The pair has 2 bytes of padding between the key and the mapped value.
struct map_padding_range {
  float min{0};
  float max{100};
};

struct map_padding_value {
  bool checked{true};
  int fail_count{1};
  map_padding_range width;
  map_padding_range height;
  map_padding_range length;
  int horizontal{0};
  int vertical{0};

  bool operator==(const map_padding_value& other) const {
    return checked == other.checked && fail_count == other.fail_count &&
           width.min == other.width.min && width.max == other.width.max &&
           height.min == other.height.min && height.max == other.height.max &&
           length.min == other.length.min && length.max == other.length.max &&
           horizontal == other.horizontal && vertical == other.vertical;
  }
};

// The compatible member makes the pair non-trivially-serializable while it is
// still layout-trivial, so the parser must skip the same pair padding.
struct map_padding_compatible_value {
  int id{0};
  struct_pack::compatible<int, 100> extra;

  bool operator==(const map_padding_compatible_value& other) const {
    return id == other.id && extra == other.extra;
  }
};

struct map_padding_holder {
  std::map<short, map_padding_value> configs;
  std::string tail;
};

template <typename Map>
void check_map_with_trailing_string(const Map& input) {
  const std::string tail = "BF";
  const auto buffer = struct_pack::serialize(input, tail);
  std::size_t consumed = 0;
  auto restored = struct_pack::deserialize<Map, std::string>(
      buffer.data(), buffer.size(), consumed);
  REQUIRE(restored.has_value());
  CHECK(std::get<0>(*restored) == input);
  CHECK(std::get<1>(*restored) == tail);
  CHECK(consumed == buffer.size());
}

template <typename Map>
void check_map_roundtrip(const Map& input) {
  const auto buffer = struct_pack::serialize(input);
  auto restored = struct_pack::deserialize<Map>(buffer);
  REQUIRE(restored.has_value());
  CHECK(*restored == input);
}

}  // namespace

TEST_CASE("testing map with padded pairs") {
  SUBCASE("map<short, struct> from issue #1249") {
    std::map<short, map_padding_value> configs;
    configs.emplace(0, map_padding_value{});
    configs.emplace(1, map_padding_value{false, 2});
    check_map_with_trailing_string(configs);
    check_map_roundtrip(configs);
  }

  SUBCASE("padding between the key and the mapped value") {
    check_map_with_trailing_string(std::map<short, int>{{0, 1}, {2, 3}});
    check_map_with_trailing_string(
        std::multimap<short, int>{{0, 1}, {0, 2}, {2, 3}});
    check_map_with_trailing_string(
        std::unordered_map<short, int>{{0, 1}, {2, 3}});
    check_map_with_trailing_string(
        std::unordered_multimap<short, int>{{0, 1}, {0, 2}, {2, 3}});
  }

  SUBCASE("padding after the mapped value") {
    check_map_with_trailing_string(std::map<double, int>{{1.5, 2}});
    check_map_with_trailing_string(
        std::map<std::int64_t, char>{{5, 'x'}, {6, 'y'}});
    check_map_with_trailing_string(std::unordered_map<double, int>{{1.5, 2}});
    check_map_with_trailing_string(
        std::multimap<std::int64_t, char>{{5, 'x'}, {6, 'y'}});
  }

  SUBCASE("no padding control case") {
    check_map_with_trailing_string(std::map<int, int>{{0, 1}, {2, 3}});
  }

  SUBCASE("string key map with non-trivial pair (MSVC C++17)") {
    // The pair contains std::string, so no padding is written or skipped;
    // this guards that padding traits are not instantiated for such pairs.
    check_map_with_trailing_string(
        std::map<std::string, std::uint32_t>{{"a", 1}, {"bb", 2}});
    check_map_with_trailing_string(
        std::unordered_map<std::string, std::uint32_t>{{"a", 1}, {"bb", 2}});
  }

  SUBCASE("struct containing a padded map and a following field") {
    map_padding_holder h;
    h.configs.emplace(0, map_padding_value{});
    h.tail = "BF";
    const auto buffer = struct_pack::serialize(h);
    auto restored = struct_pack::deserialize<map_padding_holder>(buffer);
    REQUIRE(restored.has_value());
    CHECK(restored->configs == h.configs);
    CHECK(restored->tail == h.tail);
  }
}

TEST_CASE("testing map with padded pairs and compatible values") {
  SUBCASE("multimap") {
    std::multimap<short, map_padding_compatible_value> m;
    m.emplace(0, map_padding_compatible_value{7, 1});
    m.emplace(0, map_padding_compatible_value{8, 2});
    check_map_with_trailing_string(m);
  }

  SUBCASE("map") {
    std::map<short, map_padding_compatible_value> m;
    m.emplace(0, map_padding_compatible_value{7, 1});
    m.emplace(1, map_padding_compatible_value{8, 2});
    check_map_with_trailing_string(m);
  }

  SUBCASE("unordered_map") {
    std::unordered_map<short, map_padding_compatible_value> m;
    m.emplace(0, map_padding_compatible_value{7, 1});
    m.emplace(1, map_padding_compatible_value{8, 2});
    check_map_with_trailing_string(m);
  }

  SUBCASE("unordered_multimap") {
    std::unordered_multimap<short, map_padding_compatible_value> m;
    m.emplace(0, map_padding_compatible_value{7, 1});
    m.emplace(0, map_padding_compatible_value{8, 2});
    check_map_with_trailing_string(m);
  }
}
