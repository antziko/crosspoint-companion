#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace page_translation {

// A chapter's picture often sits in a file of its own just before the chapter's text. The image
// references of such a page (<img src>, SVG <image xlink:href>), as written in the XHTML; none
// when its body carries more than a title's worth of text, so a real chapter's closing pictures
// stay with that chapter.
inline std::vector<std::string> pictureOnlyImages(const std::string_view html, const size_t maxTextBytes = 96) {
  std::vector<std::string> refs;
  size_t body = html.find("<body");
  if (body == std::string_view::npos) body = 0;
  size_t text = 0;
  bool inTag = false;
  for (size_t i = body; i < html.size(); i++) {
    const char c = html[i];
    if (c == '<') {
      inTag = true;
    } else if (c == '>') {
      inTag = false;
    } else if (!inTag && c != ' ' && c != '\n' && c != '\r' && c != '\t') {
      if (c == '&') {  // an entity (&nbsp; &#12288;) counts as one character
        const size_t semi = html.find(';', i);
        if (semi != std::string_view::npos && semi - i < 10) i = semi;
      }
      if (++text > maxTextBytes) return refs;
    }
  }
  for (const char* pattern : {"src=\"", "xlink:href=\"", "src='", "xlink:href='"}) {
    const char quote = pattern[std::char_traits<char>::length(pattern) - 1];
    for (size_t pos = html.find(pattern, body); pos != std::string_view::npos; pos = html.find(pattern, pos)) {
      pos += std::char_traits<char>::length(pattern);
      const size_t end = html.find(quote, pos);
      if (end == std::string_view::npos) break;
      if (end > pos) refs.emplace_back(html.substr(pos, end - pos));
      pos = end;
    }
  }
  return refs;
}

}  // namespace page_translation
