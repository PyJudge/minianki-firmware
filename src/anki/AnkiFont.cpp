#include "AnkiFont.h"

#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <SdCardFontRegistry.h>

#include <cstring>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"
#include "fontIds.h"

namespace anki {

namespace {
// Renderer ids of the card font and of its fallback (checked for collisions).
constexpr int BODY_FONT_ID = 0x41AE0B01;
constexpr int FALLBACK_FONT_ID = 0x41AE0B02;
// Built-in UI fonts and their point sizes; the deck font is loaded at each.
constexpr int UI_FONT_IDS[3] = {SMALL_FONT_ID, UI_10_FONT_ID, UI_12_FONT_ID};
constexpr uint8_t UI_FONT_SIZES[3] = {8, 10, 12};
constexpr int UI_DECK_FONT_IDS[3] = {0x41AE0B08, 0x41AE0B0A, 0x41AE0B0C};

void setReaderFamily(const char* family) {
  strncpy(SETTINGS.sdFontFamilyName, family, sizeof(SETTINGS.sdFontFamilyName) - 1);
  SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
}
}  // namespace

std::vector<uint8_t> CardFontScope::availableSizes() {
  const auto* family = sdFontSystem.registry().findFamily(CARD_FONT_FAMILY);
  return family ? family->availableSizes() : std::vector<uint8_t>{};
}

CardFontScope::CardFontScope(GfxRenderer& renderer, const uint8_t pointSize, const CardFontMode mode)
    : renderer_(renderer), pointSize_(pointSize), mode_(mode) {
  // A new export may have just added or replaced the font files.
  sdFontSystem.refreshRegistry();
  if (!sdFontSystem.registry().findFamily(CARD_FONT_FAMILY)) {
    LOG_ERR("ANKI", "Card font %s missing; using the reader font", CARD_FONT_FAMILY);
    return;
  }
  strncpy(savedFamily_, SETTINGS.sdFontFamilyName, sizeof(savedFamily_) - 1);
  savedPointSize_ = SETTINGS.fontPointSize;
  // Saves made meanwhile (frontlight, sleep...) keep the user's font in the file.
  SETTINGS.persistedFontFamilyOverride = savedFamily_;
  SETTINGS.persistedFontPointSizeOverride = savedPointSize_;
  active_ = true;
  apply();
}

void CardFontScope::setPointSize(const uint8_t pointSize) {
  pointSize_ = pointSize;
  if (active_) apply();
}

void CardFontScope::setMode(const CardFontMode mode) {
  mode_ = mode;
  if (active_) apply();
}

void CardFontScope::mapUiFonts() {
  const auto* info = sdFontSystem.registry().findFamily(CARD_FONT_FAMILY);
  if (!info) return;
  for (int i = 0; i < 3; i++) savedUiFallback_[i] = renderer_.getFallbackFont(UI_FONT_IDS[i]);
  uiMapped_ = true;
  for (int i = 0; i < 3; i++) {
    if (!info->hasSize(UI_FONT_SIZES[i]) || renderer_.getFontMap().count(UI_DECK_FONT_IDS[i]) != 0) continue;
    if (fallbackFonts_.loadFamilyVariant(*info, renderer_, UI_FONT_SIZES[i], UI_DECK_FONT_IDS[i])) {
      renderer_.setFallbackFont(UI_FONT_IDS[i], UI_DECK_FONT_IDS[i]);
    }
  }
}

void CardFontScope::restoreUiFonts() {
  if (!uiMapped_) return;
  for (int i = 0; i < 3; i++) {
    if (savedUiFallback_[i]) {
      renderer_.setFallbackFont(UI_FONT_IDS[i], savedUiFallback_[i]);
    } else {
      renderer_.removeFallbackFont(UI_FONT_IDS[i]);
    }
  }
  uiMapped_ = false;
}

void CardFontScope::release() {
  restoreUiFonts();  // before the fonts it points to are unloaded
  // The combined entry points into the fallback font: drop it first.
  if (bodyId_) renderer_.removeFont(bodyId_);
  bodyId_ = 0;
  primaryId_ = 0;
  fallbackFonts_.unloadAll(renderer_);
}

int CardFontScope::loadFallback(const char* family) {
  // The reader's built-in font is always resident.
  if (family[0] == '\0') {
    setReaderFamily("");
    return SETTINGS.getReaderFontId();
  }
  const auto* info = sdFontSystem.registry().findFamily(family);
  if (!info || info->vector) return 0;  // vector families are not loaded twice
  const auto* file = info->findNearestSize(pointSize_);
  if (!file || renderer_.getFontMap().count(FALLBACK_FONT_ID) != 0) return 0;
  return fallbackFonts_.loadFamilyVariant(*info, renderer_, file->pointSize, FALLBACK_FONT_ID) ? FALLBACK_FONT_ID : 0;
}

void CardFontScope::apply() {
  release();
  // The fallback first: the built-in id lookup goes through the settings.
  const char* fallbackFamily = mode_ == CardFontMode::Deck ? savedFamily_ : CARD_FONT_FAMILY;
  const char* readerFamily = mode_ == CardFontMode::Deck ? CARD_FONT_FAMILY : savedFamily_;
  SETTINGS.fontPointSize = pointSize_;
  const int fallbackId = loadFallback(fallbackFamily);

  setReaderFamily(readerFamily);
  SETTINGS.fontPointSize = pointSize_;
  sdFontSystem.ensureLoaded(renderer_);
  primaryId_ = SETTINGS.getReaderFontId();
  if (mode_ == CardFontMode::System) mapUiFonts();

  const auto& fonts = renderer_.getFontMap();
  if (fallbackId == 0 || fallbackId == primaryId_ || fonts.count(primaryId_) == 0 || fonts.count(fallbackId) == 0 ||
      fonts.count(BODY_FONT_ID) != 0) {
    LOG_ERR("ANKI", "Card font fallback unavailable (mode %u)", static_cast<unsigned>(mode_));
    return;
  }
  // The renderer keeps fonts by value: a copy of the primary with a glyph
  // fallback is a new font that shares the same glyph data.
  EpdFontFamily body = fonts.at(primaryId_);
  body.setGlyphFallback(&fonts.at(fallbackId));
  renderer_.insertFont(BODY_FONT_ID, body);
  const auto& sdFonts = renderer_.getSdCardFonts();
  const auto sd = sdFonts.find(primaryId_);
  if (sd != sdFonts.end()) renderer_.registerSdCardFont(BODY_FONT_ID, sd->second);  // page prewarm
  bodyId_ = BODY_FONT_ID;
}

CardFontScope::~CardFontScope() {
  if (!active_) return;
  release();
  setReaderFamily(savedFamily_);
  SETTINGS.fontPointSize = savedPointSize_;
  SETTINGS.persistedFontFamilyOverride = nullptr;
  sdFontSystem.ensureLoaded(renderer_);
}

}  // namespace anki
