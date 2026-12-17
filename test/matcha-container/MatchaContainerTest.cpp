#include <MatchaContainer.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

uint32_t fnv1a(const std::string& s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) {
    h ^= c;
    h *= 16777619u;
  }
  return h;
}

void put16(std::vector<uint8_t>& b, uint16_t v) {
  b.push_back(v & 0xFF);
  b.push_back(v >> 8);
}
void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 0; i < 4; i++) b.push_back((v >> (8 * i)) & 0xFF);
}

// A minimal .matcha: the matcha.idx local entry first, then the named entries' data back to back.
// Only what findEntry reads is filled in (signature, method, name and extra lengths, name).
std::vector<uint8_t> buildContainer(const std::vector<std::pair<std::string, std::string>>& entries) {
  const std::string indexName = "matcha.idx";
  const uint32_t indexStart = 30 + static_cast<uint32_t>(indexName.size());
  const uint32_t indexBytes = 12 + 12 * static_cast<uint32_t>(entries.size());
  struct Rec {
    uint32_t hash, offset, size;
  };
  std::vector<Rec> recs;
  uint32_t at = indexStart + indexBytes;
  for (const auto& [name, data] : entries) {
    const bool dir = !name.empty() && name.back() == '/';
    recs.push_back({fnv1a(name), dir ? 0u : at, dir ? 0xFFFFFFFFu : static_cast<uint32_t>(data.size())});
    if (!dir) at += static_cast<uint32_t>(data.size());
  }
  std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) { return a.hash < b.hash; });

  std::vector<uint8_t> b;
  put32(b, 0x04034b50);
  put16(b, 20);  // version needed
  put16(b, 0);   // flags
  put16(b, 0);   // method: stored
  while (b.size() < 26) b.push_back(0);
  put16(b, static_cast<uint16_t>(indexName.size()));
  put16(b, 0);  // extra
  b.insert(b.end(), indexName.begin(), indexName.end());
  b.insert(b.end(), {'M', 'T', 'C', 'H'});
  put32(b, 1);
  put32(b, static_cast<uint32_t>(recs.size()));
  for (const auto& r : recs) {
    put32(b, r.hash);
    put32(b, r.offset);
    put32(b, r.size);
  }
  for (const auto& [name, data] : entries) {
    if (!name.empty() && name.back() == '/') continue;
    b.insert(b.end(), data.begin(), data.end());
  }
  return b;
}

bool readAt(void* ctx, uint32_t offset, void* buf, size_t n) {
  const auto& b = *static_cast<const std::vector<uint8_t>*>(ctx);
  if (static_cast<size_t>(offset) + n > b.size()) return false;
  memcpy(buf, b.data() + offset, n);
  return true;
}

}  // namespace

TEST(MatchaContainer, SplitPath) {
  std::string c, e;
  ASSERT_TRUE(matcha::splitPath("/manga/Vol 1.matcha/page_0001.jpg", c, e));
  EXPECT_EQ(c, "/manga/Vol 1.matcha");
  EXPECT_EQ(e, "page_0001.jpg");
  ASSERT_TRUE(matcha::splitPath("/m/v.MATCHA/panels/p1_0.jpg", c, e));
  EXPECT_EQ(c, "/m/v.MATCHA");
  EXPECT_EQ(e, "panels/p1_0.jpg");
  EXPECT_FALSE(matcha::splitPath("/manga/Vol.matcha", c, e));
  EXPECT_FALSE(matcha::splitPath("/manga/Vol.matcha/", c, e));
  EXPECT_FALSE(matcha::splitPath("/manga/Vol/panels.idx", c, e));
  EXPECT_FALSE(matcha::splitPath("/books/a.matchabook/x.jpg", c, e));
}

TEST(MatchaContainer, FindsFilesAndDirectories) {
  auto b = buildContainer(
      {{"panels.idx", "IDX"}, {"page_0001.jpg", "JPEG-ONE"}, {"panels/", ""}, {"panels/p1_0.jpg", "CROP"}});
  matcha::Entry e;
  ASSERT_TRUE(matcha::findEntry(readAt, &b, "page_0001.jpg", e));
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(b.data()) + e.offset, e.size), "JPEG-ONE");
  ASSERT_TRUE(matcha::findEntry(readAt, &b, "panels/p1_0.jpg", e));
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(b.data()) + e.offset, e.size), "CROP");
  ASSERT_TRUE(matcha::findEntry(readAt, &b, "panels", e));
  EXPECT_TRUE(e.isDirectory());
  EXPECT_FALSE(matcha::findEntry(readAt, &b, "page_0002.jpg", e));
}

TEST(MatchaContainer, RejectsForeignZips) {
  auto b = buildContainer({{"page_0001.jpg", "X"}});
  matcha::Entry e;
  auto badMagic = b;
  badMagic[40] = 'X';  // "MTCH" starts after the 30-byte header and 10-byte name
  EXPECT_FALSE(matcha::findEntry(readAt, &badMagic, "page_0001.jpg", e));
  auto compressed = b;
  compressed[8] = 8;  // deflate
  EXPECT_FALSE(matcha::findEntry(readAt, &compressed, "page_0001.jpg", e));
  auto otherFirst = b;
  otherFirst[30] = 'n';  // first entry is not matcha.idx
  EXPECT_FALSE(matcha::findEntry(readAt, &otherFirst, "page_0001.jpg", e));
  std::vector<uint8_t> truncated(b.begin(), b.begin() + 20);
  EXPECT_FALSE(matcha::findEntry(readAt, &truncated, "page_0001.jpg", e));
}
