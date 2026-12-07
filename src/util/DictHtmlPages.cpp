#include "DictHtmlPages.h"

#include <Arduino.h>
#include <Epub/parsers/ChapterHtmlSlimParser.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "CrossPointSettings.h"

namespace {

// Normalized XHTML staged here for the file-driven parser; truncated on each
// use, removed after the parse.
constexpr const char* TMP_HTML_PATH = "/.crosspoint/dicthtml.tmp";

// Entry includes the parser's measured ~21 KB working set in addition to layout headroom.
constexpr size_t MIN_STYLED_FREE_HEAP = CARD_LAYOUT_MIN_FREE_HEAP;
constexpr size_t MIN_STYLED_MAX_ALLOC = CARD_LAYOUT_MIN_MAX_ALLOC;

// Checked per completed page: allow ~8 KB for the next page before its 16 KB
// SD-font scratch request, with additional room for paragraph layout and mappings.
constexpr size_t MIN_STYLED_RETAIN_HEAP = 40 * 1024;
constexpr size_t MIN_STYLED_RETAIN_ALLOC = 32 * 1024;

// Bound retained layout independently of input bytes: compact markup can emit
// far more objects than its source size suggests.
constexpr size_t MAX_STYLED_PAGES = 64;
constexpr size_t MAX_STYLED_PAGE_ELEMENTS = 512;

class BufferedFileWriter {
 public:
  explicit BufferedFileWriter(HalFile& file) : file(file) {}

  bool append(const char c) { return append(&c, 1); }

  bool append(const char* data, size_t len) {
    while (len > 0) {
      const size_t available = sizeof(buffer) - used;
      const size_t chunk = std::min(available, len);
      memcpy(buffer + used, data, chunk);
      used += chunk;
      data += chunk;
      len -= chunk;
      if (used == sizeof(buffer) && !flush()) return false;
    }
    return true;
  }

  bool append(const char* text) { return append(text, strlen(text)); }

  bool flush() {
    if (used == 0) return true;
    if (file.write(buffer, used) != used) return false;
    used = 0;
    return true;
  }

 private:
  HalFile& file;
  // Fixed stack staging avoids an expansion-sized XHTML heap allocation.
  char buffer[128] = {};
  size_t used = 0;
};

// HTML void elements: legal without a closing tag in HTML, but must be
// self-closed to be well-formed XML.
bool isVoidElement(const char* name, const size_t len) {
  static constexpr const char* VOID_ELEMENTS[] = {"area",  "base", "br",   "col",   "embed",  "hr",    "img",
                                                  "input", "link", "meta", "param", "source", "track", "wbr"};
  return std::any_of(std::begin(VOID_ELEMENTS), std::end(VOID_ELEMENTS),
                     [name, len](const char* v) { return strlen(v) == len && strncmp(v, name, len) == 0; });
}

// True for a well-formed entity reference at html[pos] ('&'): &name; &#123;
// or &#x1F;. On success *end is the index of the ';'.
bool isEntityRef(const std::string& html, const size_t pos, size_t* end) {
  size_t j = pos + 1;
  const size_t n = html.size();
  if (j < n && html[j] == '#') {
    j++;
    if (j < n && (html[j] == 'x' || html[j] == 'X')) j++;
    const size_t digits = j;
    while (j < n && std::isxdigit(static_cast<unsigned char>(html[j]))) j++;
    if (j == digits) return false;
  } else {
    const size_t letters = j;
    while (j < n && std::isalnum(static_cast<unsigned char>(html[j]))) j++;
    if (j == letters) return false;
  }
  if (j >= n || html[j] != ';') return false;
  *end = j;
  return true;
}

// StarDict HTML is tag soup; expat is a strict XML parser. Produce a
// well-formed XHTML document from the fragment: wrap it in a root element,
// lowercase tag names (XML is case-sensitive and the parser matches
// lowercase), self-close void elements (<br> → <br/>), drop stray void
// closers (</br>) and <!…>/<?…> constructs, and escape '&'/'<' characters
// that are not part of markup. Structural damage this cannot repair
// (mismatched tags, unquoted attribute values) surfaces as a parse error and
// the caller falls back to the plain-text path.
bool writeNormalizedXhtml(const std::string& html, HalFile& file) {
  BufferedFileWriter out(file);
  if (!out.append("<html><body>")) return false;

  const size_t n = html.size();
  size_t i = 0;
  while (i < n) {
    const char c = html[i];
    if (c == '<' && i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?')) {
      // Comment, doctype or processing instruction: drop it entirely.
      const bool isComment = html.compare(i, 4, "<!--") == 0;
      const size_t j = isComment ? html.find("-->", i + 4) : html.find('>', i);
      i = (j == std::string::npos) ? n : j + (isComment ? 3 : 1);
      continue;
    }
    if (c == '<' && i + 1 < n && (html[i + 1] == '/' || std::isalpha(static_cast<unsigned char>(html[i + 1])))) {
      // Find the tag end, honouring quoted attribute values.
      size_t j = i + 1;
      char quote = 0;
      while (j < n) {
        const char d = html[j];
        if (quote) {
          if (d == quote) quote = 0;
        } else if (d == '"' || d == '\'') {
          quote = d;
        } else if (d == '>') {
          break;
        }
        j++;
      }
      if (j == n) {  // unterminated tag: treat the '<' as literal text
        if (!out.append("&lt;")) return false;
        i++;
        continue;
      }

      const bool closing = html[i + 1] == '/';
      const size_t nameStart = i + (closing ? 2 : 1);
      size_t nameEnd = nameStart;
      char nameBuf[16] = {};
      size_t nameLen = 0;
      while (nameEnd < j && std::isalnum(static_cast<unsigned char>(html[nameEnd]))) {
        if (nameLen < sizeof(nameBuf) - 1) {
          nameBuf[nameLen++] = static_cast<char>(std::tolower(static_cast<unsigned char>(html[nameEnd])));
        }
        nameEnd++;
      }
      const bool isVoid = isVoidElement(nameBuf, nameLen);
      if (closing && isVoid) {  // "</br>" — no XML equivalent, drop it
        i = j + 1;
        continue;
      }
      if (!out.append('<')) return false;
      if (closing && !out.append('/')) return false;
      if (!out.append(nameBuf, nameLen)) return false;
      if (!out.append(html.data() + nameEnd, j - nameEnd)) return false;  // attributes verbatim
      if (!closing && isVoid && html[j - 1] != '/' && !out.append('/')) return false;
      if (!out.append('>')) return false;
      i = j + 1;
      continue;
    }
    if (c == '<') {  // stray '<' in text ("x < y")
      if (!out.append("&lt;")) return false;
      i++;
      continue;
    }
    if (c == '&') {
      size_t entityEnd = 0;
      if (isEntityRef(html, i, &entityEnd)) {
        if (!out.append(html.data() + i, entityEnd - i + 1)) return false;
        i = entityEnd + 1;
      } else {  // bare ampersand ("Tom & Jerry")
        if (!out.append("&amp;")) return false;
        i++;
      }
      continue;
    }
    if (!out.append(c)) return false;
    i++;
  }

  return out.append("</body></html>") && out.flush();
}

}  // namespace

namespace {
bool buildHtmlPages(GfxRenderer& renderer, const std::string& definition, uint16_t viewportWidth,
                    uint16_t viewportHeight, int fontId, const char* imageDir,
                    std::vector<std::unique_ptr<Page>>& pagesOut, CardPageWindow* window = nullptr);
}  // namespace

bool buildDictionaryHtmlPages(GfxRenderer& renderer, const std::string& definition, const uint16_t viewportWidth,
                              const uint16_t viewportHeight, std::vector<std::unique_ptr<Page>>& pagesOut) {
  return buildHtmlPages(renderer, definition, viewportWidth, viewportHeight, SETTINGS.getReaderFontId(), nullptr,
                        pagesOut);
}

bool buildCardHtmlPages(GfxRenderer& renderer, const std::string& html, const uint16_t viewportWidth,
                        const uint16_t viewportHeight, const int fontId, const char* imageDir,
                        std::vector<std::unique_ptr<Page>>& pagesOut) {
  return buildHtmlPages(renderer, html, viewportWidth, viewportHeight, fontId, imageDir, pagesOut);
}

bool buildCardHtmlWindow(GfxRenderer& renderer, const std::string& html, const uint16_t viewportWidth,
                         const uint16_t viewportHeight, const int fontId, const char* imageDir, CardPageWindow& window,
                         std::vector<std::unique_ptr<Page>>& pagesOut) {
  window.more = false;
  window.firstKept = window.first;
  return window.count > 0 &&
         buildHtmlPages(renderer, html, viewportWidth, viewportHeight, fontId, imageDir, pagesOut, &window);
}

namespace {
bool buildHtmlPages(GfxRenderer& renderer, const std::string& definition, const uint16_t viewportWidth,
                    const uint16_t viewportHeight, const int fontId, const char* imageDir,
                    std::vector<std::unique_ptr<Page>>& pagesOut, CardPageWindow* window) {
  const bool card = imageDir != nullptr;
  if (ESP.getFreeHeap() < MIN_STYLED_FREE_HEAP || ESP.getMaxAllocHeap() < MIN_STYLED_MAX_ALLOC) {
    LOG_ERR("DHTML", "Low heap for styled definition (%u free, %u max block)", ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
    return false;
  }

  {
    HalFile tmp = Storage.open(TMP_HTML_PATH, O_WRITE | O_CREAT | O_TRUNC);
    if (!tmp) {
      LOG_ERR("DHTML", "Cannot create %s", TMP_HTML_PATH);
      return false;
    }
    if (!writeNormalizedXhtml(definition, tmp)) {
      LOG_ERR("DHTML", "Short write to %s", TMP_HTML_PATH);
      return false;
    }
  }  // destructor closes the file before the parser reopens the same path

  pagesOut.clear();
  // One fixed allocation (256 bytes on C3); pages must outlive the parser.
  pagesOut.reserve(window ? std::min<size_t>(window->count, MAX_STYLED_PAGES) : MAX_STYLED_PAGES);

  bool ok = false;
  const char* limitReason = nullptr;
  size_t retainedElements = 0;
  uint32_t pagesSeen = 0;   // pages the parser completed, kept or not
  bool windowFull = false;  // stopped on purpose: the window is laid out
  {
    const std::string tmpPath = TMP_HTML_PATH;  // the parser stores a reference
    // Heap-allocated as Section does — the parser object is far too large for
    // a stack local. Null epub is safe: <img> is either suppressed
    // (imageRendering=2) or read as a plain file under imageDir.
    std::unique_ptr<ChapterHtmlSlimParser> parser;
    parser = makeUniqueNoThrow<ChapterHtmlSlimParser>(
        nullptr, tmpPath, renderer, fontId, SETTINGS.getReaderLineCompression(),
        // Cards follow their own CSS (alignment) and are not book prose
        // (no hyphenation or focus-reading bold).
        card ? false : SETTINGS.extraParagraphSpacing,
        card ? static_cast<uint8_t>(CssTextAlign::None) : SETTINGS.paragraphAlignment, viewportWidth, viewportHeight,
        card ? false : SETTINGS.hyphenationEnabled, card ? false : SETTINGS.focusReadingEnabled,
        [&pagesOut, &parser, &retainedElements, &limitReason, &pagesSeen, &windowFull, window](
            std::unique_ptr<Page> page, uint16_t, uint16_t, uint32_t) {
          if (limitReason || windowFull) return;
          const uint32_t index = pagesSeen++;
          if (window) {
            // A window keeps only its pages: the others are freed as they come.
            if (window->last) {
              pagesOut.clear();
              retainedElements = 0;
              window->firstKept = static_cast<uint16_t>(std::min<uint32_t>(index, UINT16_MAX));
            } else if (index < window->first) {
              return;
            } else if (pagesOut.size() >= window->count) {
              window->more = true;  // a page follows the window: no need to lay it out
              windowFull = true;
              parser->requestStop();
              return;
            }
          }
          const size_t pageElements = page->elements.size();
          // Name the limit that fired. The three causes mean different things --
          // the count caps say the definition is genuinely too big to hold,
          // while the heap floor says only that this moment was a bad one -- and
          // a single "exceeded the budget" message cannot tell them apart.
          if (pagesOut.size() >= MAX_STYLED_PAGES) {
            limitReason = "page count";
          } else if (pageElements > MAX_STYLED_PAGE_ELEMENTS - retainedElements) {
            limitReason = "element count";
          } else if (ESP.getFreeHeap() < MIN_STYLED_RETAIN_HEAP || ESP.getMaxAllocHeap() < MIN_STYLED_RETAIN_ALLOC) {
            limitReason = "free heap";
          }
          if (limitReason != nullptr) {
            LOG_ERR("DHTML", "Styled definition stopped on %s (pages=%u elements=%u free=%u contig=%u)", limitReason,
                    static_cast<unsigned>(pagesOut.size()), static_cast<unsigned>(retainedElements + pageElements),
                    ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            pagesOut.clear();
            parser->requestStop();
            return;
          }
          retainedElements += pageElements;
          pagesOut.push_back(std::move(page));
        },
        /*embeddedStyle=*/imageDir != nullptr, /*contentBase=*/imageDir ? imageDir : "", /*imageBasePath=*/"",
        /*imageRendering=*/imageDir ? 0 : 2);
    if (!parser) {
      LOG_ERR("DHTML", "OOM: ChapterHtmlSlimParser");
    } else {
      parser->setTextSpacing(SETTINGS.getCharacterSpacing(), SETTINGS.wordSpacing);
      parser->setParagraphIndentSpaces(card ? 0 : SETTINGS.paragraphIndentSpaces);
      ok = parser->parseAndBuildPages();  // closes the file on both outcomes
    }
  }
  Storage.remove(TMP_HTML_PATH);
  if (windowFull && !limitReason) ok = true;

  if (limitReason) {
    LOG_ERR("DHTML", "Styled definition exceeded page heap budget");
  }
  if (!ok || limitReason || pagesOut.empty()) {
    if (!ok && !limitReason) {
      LOG_ERR("DHTML", "Definition parse/layout failed");
    } else if (!limitReason && pagesOut.empty()) {
      LOG_ERR("DHTML", "Definition produced no styled pages");
    }
    pagesOut.clear();
    return false;
  }
  return true;
}
}  // namespace
