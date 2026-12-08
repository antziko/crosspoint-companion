#include "FontObfuscation.h"

#include <algorithm>
#include <climits>
#include <cstring>

namespace FontObfuscation {

namespace {

bool isXmlSpace(const char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

int hexValue(const char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

const char* attribute(const XML_Char** attrs, const char* name) {
  for (size_t i = 0; attrs && attrs[i]; i += 2) {
    if (xmlLocalNameEquals(attrs[i], name)) return attrs[i + 1];
  }
  return nullptr;
}

size_t feed(XML_Parser parser, const uint8_t* data, const size_t size) {
  if (!parser || size > INT_MAX ||
      XML_Parse(parser, reinterpret_cast<const char*>(data), static_cast<int>(size), XML_FALSE) == XML_STATUS_ERROR) {
    return 0;
  }
  return size;
}

}  // namespace

Method methodForAlgorithm(const std::string_view algorithm) {
  if (algorithm == "http://www.idpf.org/2008/embedding") return Method::Idpf;
  if (algorithm == "http://ns.adobe.com/pdf/enc#RC") return Method::Adobe;
  return Method::None;
}

size_t deriveKey(const Method method, const std::string_view uniqueIdentifier, const Sha1Fn sha1,
                 uint8_t key[MAX_KEY]) {
  if (method == Method::Idpf) {
    if (!sha1) return 0;
    std::string stripped;
    stripped.reserve(uniqueIdentifier.size());
    for (const char c : uniqueIdentifier) {
      if (!isXmlSpace(c)) stripped.push_back(c);
    }
    if (stripped.empty()) return 0;
    sha1(reinterpret_cast<const uint8_t*>(stripped.data()), stripped.size(), key);
    return 20;
  }
  if (method == Method::Adobe) {
    // "urn:uuid:" and dashes skipped: the UUID's 32 hex digits are the key.
    std::string_view id = uniqueIdentifier;
    if (id.substr(0, 9) == "urn:uuid:") id.remove_prefix(9);
    size_t digits = 0;
    for (const char c : id) {
      if (c == '-' || isXmlSpace(c)) continue;
      const int v = hexValue(c);
      if (v < 0 || digits >= 32) return 0;
      if (digits % 2 == 0) {
        key[digits / 2] = static_cast<uint8_t>(v << 4);
      } else {
        key[digits / 2] |= static_cast<uint8_t>(v);
      }
      ++digits;
    }
    return digits == 32 ? 16 : 0;
  }
  return 0;
}

void apply(const Method method, const uint8_t* key, const size_t keyLen, uint8_t* data, const size_t size) {
  if (keyLen == 0) return;
  const size_t span = method == Method::Idpf ? IDPF_BYTES : method == Method::Adobe ? ADOBE_BYTES : 0;
  const size_t n = size < span ? size : span;
  for (size_t i = 0; i < n; ++i) data[i] ^= key[i % keyLen];
}

bool ManifestReader::setup() {
  parser = XML_ParserCreate(nullptr);
  if (!parser) return false;
  XML_SetUserData(parser, this);
  XML_SetElementHandler(parser, onStart, onEnd);
  return true;
}

size_t ManifestReader::write(const uint8_t* data, const size_t size) { return feed(parser, data, size); }

bool ManifestReader::finish() { return parser && XML_Parse(parser, "", 0, XML_TRUE) == XML_STATUS_OK; }

void XMLCALL ManifestReader::onStart(void* ctx, const XML_Char* name, const XML_Char** attrs) {
  auto& self = *static_cast<ManifestReader*>(ctx);
  if (xmlLocalNameEquals(name, "EncryptedData")) {
    self.current = Method::None;
    self.uri.clear();
  } else if (xmlLocalNameEquals(name, "EncryptionMethod")) {
    if (const char* algorithm = attribute(attrs, "Algorithm")) self.current = methodForAlgorithm(algorithm);
  } else if (xmlLocalNameEquals(name, "CipherReference")) {
    if (const char* uri = attribute(attrs, "URI")) self.uri = uri;
  }
}

void XMLCALL ManifestReader::onEnd(void* ctx, const XML_Char* name) {
  auto& self = *static_cast<ManifestReader*>(ctx);
  if (!xmlLocalNameEquals(name, "EncryptedData")) return;
  if (self.current != Method::None && !self.uri.empty() && self.entries.size() < 64) {
    if (self.entries.empty()) self.entries.reserve(8);
    self.entries.push_back({std::move(self.uri), self.current});
  }
  self.current = Method::None;
  self.uri.clear();
}

bool IdentifierReader::setup() {
  parser = XML_ParserCreate(nullptr);
  if (!parser) return false;
  XML_SetUserData(parser, this);
  XML_SetElementHandler(parser, onStart, onEnd);
  XML_SetCharacterDataHandler(parser, onText);
  return true;
}

size_t IdentifierReader::write(const uint8_t* data, const size_t size) {
  // Everything needed sits in <metadata>: stop reading once it has closed.
  if (done) return 0;
  return feed(parser, data, size);
}

bool IdentifierReader::finish() {
  if (done) return true;
  return parser && XML_Parse(parser, "", 0, XML_TRUE) == XML_STATUS_OK;
}

void XMLCALL IdentifierReader::onStart(void* ctx, const XML_Char* name, const XML_Char** attrs) {
  auto& self = *static_cast<IdentifierReader*>(ctx);
  if (xmlLocalNameEquals(name, "package")) {
    if (const char* unique = attribute(attrs, "unique-identifier")) self.uniqueId = unique;
  } else if (xmlLocalNameEquals(name, "identifier")) {
    const char* id = attribute(attrs, "id");
    self.inIdentifier = true;
    self.matchesUnique = id && !self.uniqueId.empty() && self.uniqueId == id;
    self.text.clear();
  }
}

void XMLCALL IdentifierReader::onEnd(void* ctx, const XML_Char* name) {
  auto& self = *static_cast<IdentifierReader*>(ctx);
  if (xmlLocalNameEquals(name, "identifier") && self.inIdentifier) {
    self.inIdentifier = false;
    if (self.first.empty()) self.first = self.text;
    if (self.matchesUnique) self.chosen = self.text;
  } else if (xmlLocalNameEquals(name, "metadata")) {
    self.done = true;
    XML_StopParser(self.parser, XML_FALSE);
  }
}

void XMLCALL IdentifierReader::onText(void* ctx, const XML_Char* text, const int len) {
  auto& self = *static_cast<IdentifierReader*>(ctx);
  if (!self.inIdentifier || len <= 0) return;
  const size_t room = MAX_IDENTIFIER - std::min(self.text.size(), MAX_IDENTIFIER);
  self.text.append(text, std::min(static_cast<size_t>(len), room));
}

}  // namespace FontObfuscation
