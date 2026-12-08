#pragma once

#include <Print.h>
#include <XmlParserUtils.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Embedded-font obfuscation, as META-INF/encryption.xml declares it. Not encryption: the first
// bytes of the font are XORed with a key derived from the book's unique identifier, so the file
// only works inside its own book.
//   IDPF  (http://www.idpf.org/2008/embedding): SHA-1 of the identifier, whitespace removed;
//         the first 1040 bytes.
//   Adobe (http://ns.adobe.com/pdf/enc#RC): the identifier's UUID as 16 bytes; the first 1024.
namespace FontObfuscation {

enum class Method : uint8_t { None = 0, Idpf = 1, Adobe = 2 };

inline constexpr size_t IDPF_BYTES = 1040;
inline constexpr size_t ADOBE_BYTES = 1024;
inline constexpr size_t MAX_KEY = 20;

Method methodForAlgorithm(std::string_view algorithm);

using Sha1Fn = void (*)(const uint8_t* data, size_t len, uint8_t out[20]);

// The key for `method` from the package's unique identifier into `key`; its length, 0 when none
// can be derived (an Adobe identifier without 32 hex digits).
size_t deriveKey(Method method, std::string_view uniqueIdentifier, Sha1Fn sha1, uint8_t key[MAX_KEY]);

// Undoes (or applies: XOR is its own inverse) the obfuscation on the start of a font file.
void apply(Method method, const uint8_t* key, size_t keyLen, uint8_t* data, size_t size);

struct Entry {
  std::string uri;  // container path, as encryption.xml gives it
  Method method;
};

// Streams META-INF/encryption.xml and keeps its obfuscated-font entries.
class ManifestReader : public Print {
 public:
  ~ManifestReader() override { destroyXmlParser(parser); }
  bool setup();
  size_t write(uint8_t data) override { return write(&data, 1); }
  size_t write(const uint8_t* data, size_t size) override;
  bool finish();
  std::vector<Entry> entries;

 private:
  static void XMLCALL onStart(void* ctx, const XML_Char* name, const XML_Char** attrs);
  static void XMLCALL onEnd(void* ctx, const XML_Char* name);
  XML_Parser parser = nullptr;
  Method current = Method::None;
  std::string uri;
};

// Streams the package document and keeps its unique identifier: the dc:identifier the package's
// unique-identifier attribute names, else the first one.
class IdentifierReader : public Print {
 public:
  ~IdentifierReader() override { destroyXmlParser(parser); }
  bool setup();
  size_t write(uint8_t data) override { return write(&data, 1); }
  size_t write(const uint8_t* data, size_t size) override;
  bool finish();
  const std::string& identifier() const { return chosen.empty() ? first : chosen; }

 private:
  static constexpr size_t MAX_IDENTIFIER = 256;
  static void XMLCALL onStart(void* ctx, const XML_Char* name, const XML_Char** attrs);
  static void XMLCALL onEnd(void* ctx, const XML_Char* name);
  static void XMLCALL onText(void* ctx, const XML_Char* text, int len);
  XML_Parser parser = nullptr;
  std::string uniqueId;  // the package's unique-identifier attribute
  std::string text;
  std::string first;
  std::string chosen;
  bool inIdentifier = false;
  bool matchesUnique = false;
  bool done = false;
};

}  // namespace FontObfuscation
