#pragma once

#include <Epub/Page.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

class GfxRenderer;

// Lays out a StarDict HTML definition through the EPUB chapter parser,
// yielding the same styled, paginated Pages the reader renders. Returns false
// when the fragment cannot be normalized into parseable XHTML (or on OOM) —
// the caller falls back to the plain-text viewer path.
bool buildDictionaryHtmlPages(GfxRenderer& renderer, const std::string& definition, uint16_t viewportWidth,
                              uint16_t viewportHeight, std::vector<std::unique_ptr<Page>>& pagesOut);

// Same layout for an Anki card side: `fontId` is the section font, inline
// styles apply (the add-on keeps only alignment and sizes), and <img src>
// resolves under `imageDir` (an SD-card folder) instead of being dropped.
bool buildCardHtmlPages(GfxRenderer& renderer, const std::string& html, uint16_t viewportWidth, uint16_t viewportHeight,
                        int fontId, const char* imageDir, std::vector<std::unique_ptr<Page>>& pagesOut);

// A layout starts only with this much internal RAM free and this large a free
// block (the parser's working set plus room for pages).
constexpr size_t CARD_LAYOUT_MIN_FREE_HEAP = 64 * 1024;
constexpr size_t CARD_LAYOUT_MIN_MAX_ALLOC = 40 * 1024;

// Pages of a card side to keep: `count` pages from `first`, or with `last` the
// last page alone. Pages outside the window are freed as soon as they are laid
// out, and the parse stops once a page follows the window, so the side's length
// never needs to be known. Out: `firstKept` (the last page's index with `last`)
// and `more` (a page follows the window).
struct CardPageWindow {
  uint16_t first = 0;
  uint16_t count = 1;
  bool last = false;
  uint16_t firstKept = 0;
  bool more = false;
};

// buildCardHtmlPages() for one window. False when layout fails or the window
// starts past the side's last page (pagesOut empty).
bool buildCardHtmlWindow(GfxRenderer& renderer, const std::string& html, uint16_t viewportWidth,
                         uint16_t viewportHeight, int fontId, const char* imageDir, CardPageWindow& window,
                         std::vector<std::unique_ptr<Page>>& pagesOut);
