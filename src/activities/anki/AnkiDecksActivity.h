#pragma once

#include <memory>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "anki/AnkiFont.h"
#include "anki/AnkiStore.h"
#include "components/OptionPopup.h"

// Deck list of an Anki export (opened from the /Anki.x3anki launcher file).
// Rows: the deck tree with today's new/learning/review counts, then New and
// mistakes to practise. The Menu holds Connect to computer, the card font (deck
// or reader font) and size, Shuffle new & missed, and Delete deck (pick a
// deck, then confirm): a box below the list on touch boards, the Left key on
// button-only boards (X3, X4, X4C). The card font is active for this screen
// and the review on top.
class AnkiDecksActivity final : public UiListActivity {
 public:
  AnkiDecksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string launcherPath);

  void onEnter() override;
  void onExit() override;

 private:
  int listCount() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  const char* headerTitle() const override { return "miniAnki"; }

  bool handleCustomInput() override;
  void drawFooter() override;
  void openMenu();
  void chooseDeckToDelete();
  void confirmDelete(size_t deck);
  struct MenuButton {
    int x, y, w, h;
  };
  MenuButton menuButton() const;
  bool resumesAfterSleep() const override { return true; }
  bool sleepsOverOwnScreen() const override { return true; }
  void openDeck(size_t deck, bool practice, int card = -1);
  void refreshCounts();
  void cycleFontSize();
  void toggleFontMode();

  std::string launcherPath_;
  std::unique_ptr<anki::Store> store_;
  std::unique_ptr<anki::CardFontScope> font_;
  bool loaded_ = false;
  std::vector<std::string> values_;  // "new learn review" per deck; backs ListItem::value
  std::vector<std::string> labels_;  // indented deck names; backs ListItem::label
  std::vector<freeink::ui::ListItem> rows_;
  std::vector<size_t> deckRows_;       // the deck of each deck row (decks not deleted on the reader)
  std::vector<size_t> practiceDecks_;  // the deck (or ALL_DECKS) of each "New and missed" row, after the deck rows
  uint8_t fontPt_ = 18;
  int resumeDeck_ = -1;  // deck to reopen after waking from sleep
  bool resumePractice_ = false;
  int resumeCard_ = -1;  // the card on screen when it went to sleep
  anki::CardFontMode fontMode_ = anki::CardFontMode::Deck;
  bool shuffle_ = false;  // Shuffle new & missed (Anki prefs)
  OptionPopup menu_;
};
