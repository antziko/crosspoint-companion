// DictIndexBuilder must write the same bytes as the Prepare screen's generators did before they
// moved into it: checked against the committed fixture indexes and against a byte-by-byte
// reference on a dictionary large enough to cross many read windows and slices.
#include <DictIndexBuilder.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::vector<uint8_t> readAll(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void writeAll(const fs::path& p, const std::vector<uint8_t>& bytes) {
  std::ofstream out(p, std::ios::binary);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// The old DictPrepareActivity::generateOft, over a byte vector.
std::vector<uint8_t> referenceOft(const std::vector<uint8_t>& src, const int suffix) {
  static const uint8_t header[38] = {'S', 't', 'a', 'r', 'D', 'i', 'c', 't', '\'', 's', ' ',  'C',  'a',
                                     'c', 'h', 'e', ',', ' ', 'V', 'e', 'r', 's',  'i', 'o',  'n',  ':',
                                     ' ', '0', '.', '2', 0xc1, 0xd1, 0xa4, 0x51, 0x00, 0x00, 0x00, 0x00};
  std::vector<uint8_t> out(header, header + 38);
  auto put32 = [&](uint32_t v) {
    for (int i = 0; i < 4; i++) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  };
  size_t pos = 0;
  uint32_t count = 0;
  while (pos < src.size()) {
    if (count > 0 && count % 32 == 0) put32(static_cast<uint32_t>(pos));
    size_t nul = pos;
    while (nul < src.size() && src[nul] != 0) nul++;
    if (nul >= src.size()) break;
    pos = nul + 1;
    if (pos + suffix > src.size()) break;
    pos += suffix;
    count++;
  }
  put32(static_cast<uint32_t>(src.size()));
  return out;
}

// The old DictPrepareActivity::generateCspt, over byte vectors.
std::vector<uint8_t> referenceCspt(const std::vector<uint8_t>& src, const std::vector<uint8_t>& oft,
                                   const int suffix) {
  std::vector<uint8_t> out = {'C', 'S', 'P', 'T', 1, 16, 16, 0, 0, 0, 0, 0};
  uint32_t written = 0;
  auto entry = [&](uint32_t off) {
    uint8_t e[20] = {};
    for (int i = 0; i < 16 && off + i < src.size() && src[off + i] != 0; i++) e[i] = src[off + i];
    std::memcpy(e + 16, &off, 4);
    out.insert(out.end(), e, e + 20);
    written++;
  };
  const uint32_t oftEntries = oft.size() > 42 ? static_cast<uint32_t>((oft.size() - 42) / 4) : 0;
  for (uint32_t page = 0; page < oftEntries + 1; page++) {
    uint32_t off = 0;
    if (page > 0) std::memcpy(&off, oft.data() + 38 + (page - 1) * 4, 4);
    if (off >= src.size()) break;
    entry(off);
    size_t pos = off;
    bool ok = true;
    for (int i = 0; i < 16 && ok; i++) {
      while (pos < src.size() && src[pos] != 0) pos++;
      if (pos >= src.size()) ok = false;
      pos++;
      if (pos + suffix > src.size()) ok = false;
      pos += suffix;
    }
    if (!ok || pos >= src.size()) continue;
    entry(static_cast<uint32_t>(pos));
  }
  std::memcpy(out.data() + 8, &written, 4);
  return out;
}

class DictIndexBuilderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/dictidxXXXXXX";
    ASSERT_NE(mkdtemp(tmpl), nullptr);
    root = tmpl;
    testRoot() = root.string();
  }
  void TearDown() override { fs::remove_all(root); }

  // Runs the builder to the end in 1 ms slices.
  static void run(DictIndexBuilder& b) {
    int guard = 0;
    DictIndexBuilder::Step s;
    while ((s = b.step(1)) == DictIndexBuilder::Step::Running) ASSERT_LT(++guard, 1000000);
    ASSERT_EQ(s, DictIndexBuilder::Step::Done);
  }

  fs::path root;
};

TEST_F(DictIndexBuilderTest, MatchesEveryFixtureIndex) {
  int compared = 0;
  for (const auto& dir : fs::directory_iterator(DICT_FIXTURES)) {
    if (!dir.is_directory()) continue;
    const std::string name = dir.path().filename().string();
    for (const char* ext : {".idx", ".syn"}) {
      const fs::path src = dir.path() / (name + ext);
      const fs::path oftRef = dir.path() / (name + ext + ".oft");
      const fs::path csptRef = dir.path() / (name + ext + ".oft.cspt");
      if (!fs::exists(src) || !fs::exists(oftRef)) continue;
      const int suffix = std::strcmp(ext, ".idx") == 0 ? 8 : 4;
      fs::copy_file(src, root / ("d" + std::string(ext)), fs::copy_options::overwrite_existing);
      const std::string s = std::string("/d") + ext;
      DictIndexBuilder b;
      ASSERT_TRUE(b.beginOft(s.c_str(), (s + ".oft").c_str(), suffix));
      run(b);
      EXPECT_EQ(readAll(root / ("d" + std::string(ext) + ".oft")), readAll(oftRef)) << name << ext;
      if (fs::exists(csptRef)) {
        ASSERT_TRUE(b.beginCspt(s.c_str(), (s + ".oft").c_str(), (s + ".oft.cspt").c_str(), suffix));
        run(b);
        EXPECT_EQ(readAll(root / ("d" + std::string(ext) + ".oft.cspt")), readAll(csptRef)) << name << ext;
      }
      compared++;
    }
  }
  EXPECT_GT(compared, 5);
}

TEST_F(DictIndexBuilderTest, LargeIndexMatchesReferenceAcrossWindows) {
  // 5000 entries, words 1..40 bytes: pages span several 512-byte windows.
  std::vector<uint8_t> idx;
  for (int i = 0; i < 5000; i++) {
    const int len = 1 + (i * 7) % 40;
    for (int c = 0; c < len; c++) idx.push_back(static_cast<uint8_t>('a' + (i + c) % 26));
    idx.push_back(0);
    for (int k = 0; k < 8; k++) idx.push_back(static_cast<uint8_t>(i >> k));
  }
  writeAll(root / "big.idx", idx);
  DictIndexBuilder b;
  ASSERT_TRUE(b.beginOft("/big.idx", "/big.idx.oft", 8));
  run(b);
  const auto oft = readAll(root / "big.idx.oft");
  EXPECT_EQ(oft, referenceOft(idx, 8));
  ASSERT_TRUE(b.beginCspt("/big.idx", "/big.idx.oft", "/big.idx.oft.cspt", 8));
  run(b);
  EXPECT_EQ(readAll(root / "big.idx.oft.cspt"), referenceCspt(idx, oft, 8));
  EXPECT_FALSE(fs::exists(root / "big.idx.oft.tmp"));
}

TEST_F(DictIndexBuilderTest, TruncatedLastEntryEndsTheIndex) {
  std::vector<uint8_t> idx;
  for (int i = 0; i < 100; i++) {
    idx.push_back('w');
    idx.push_back(static_cast<uint8_t>('a' + i % 26));
    idx.push_back(0);
    for (int k = 0; k < 8; k++) idx.push_back(0);
  }
  idx.resize(idx.size() - 3);  // the last suffix cut short
  writeAll(root / "t.idx", idx);
  DictIndexBuilder b;
  ASSERT_TRUE(b.beginOft("/t.idx", "/t.idx.oft", 8));
  run(b);
  EXPECT_EQ(readAll(root / "t.idx.oft"), referenceOft(idx, 8));
}

TEST_F(DictIndexBuilderTest, AbandonLeavesNoFile) {
  std::vector<uint8_t> idx(200000, 'a');
  for (size_t i = 20; i < idx.size(); i += 21) idx[i] = 0;
  writeAll(root / "a.idx", idx);
  {
    DictIndexBuilder b;
    ASSERT_TRUE(b.beginOft("/a.idx", "/a.idx.oft", 8));
    EXPECT_TRUE(fs::exists(root / "a.idx.oft.tmp"));
  }  // destroyed unfinished
  EXPECT_FALSE(fs::exists(root / "a.idx.oft.tmp"));
  EXPECT_FALSE(fs::exists(root / "a.idx.oft"));
}

TEST_F(DictIndexBuilderTest, NextMissingFollowsThePrepareOrder) {
  for (const char* f : {"x.dict", "x.idx", "x.syn"}) writeAll(root / f, {'w', 0, 0, 0, 0, 0, 0, 0, 0, 0});
  DictIndexBuilder b;
  std::vector<std::string> built;
  while (b.beginNextMissing("/x")) {
    built.push_back(b.outputPath());
    run(b);
  }
  EXPECT_EQ(built, (std::vector<std::string>{"/x.idx.oft", "/x.syn.oft", "/x.idx.oft.cspt", "/x.syn.oft.cspt"}));
}

TEST_F(DictIndexBuilderTest, CompressedDictionaryIsLeftToPrepare) {
  writeAll(root / "z.dict.dz", {1});
  writeAll(root / "z.idx", {'w', 0, 0, 0, 0, 0, 0, 0, 0, 0});
  DictIndexBuilder b;
  EXPECT_FALSE(b.beginNextMissing("/z"));
}

}  // namespace
