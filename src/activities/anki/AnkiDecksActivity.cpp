#include "AnkiDecksActivity.h"

#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstdio>

#include "AnkiReviewActivity.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "I18n.h"
#include "ReaderFontSizes.h"
#include "SdCardFontSystem.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
constexpr int MENU_BUTTON_HEIGHT = 64;  // as the review screen's touch bar

// "A::B" as "A / B": the full path, where no tree indentation shows it.
std::string deckPath(std::string name) {
  for (size_t p = name.find("::"); p != std::string::npos; p = name.find("::", p + 3)) name.replace(p, 2, " / ");
  return name;
}
}  // namespace

AnkiDecksActivity::AnkiDecksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string launcherPath)
    : UiListActivity("AnkiDecks", renderer, mappedInput), launcherPath_(std::move(launcherPath)) {}

void AnkiDecksActivity::onEnter() {
  UiListActivity::onEnter();
  store_ = makeUniqueNoThrow<anki::Store>();
  loaded_ = store_ && store_->load() && store_->clockUsable();
  fontPt_ = anki::Store::cardFontPt();
  fontMode_ = anki::Store::cardFontMode() == 1 ? anki::CardFontMode::System : anki::CardFontMode::Deck;
  shuffle_ = anki::Store::practiceShuffle();
  {
    RenderLock lock;  // ensureLoaded() swaps fonts the render task may use
    font_ = makeUniqueNoThrow<anki::CardFontScope>(renderer, fontPt_, fontMode_);
  }
  // The wake path counts a launch before opening the remembered file; a crash
  // leaves it non-zero so the next boot goes Home instead (as for books).
  const bool wokeFromSleep = APP_STATE.readerActivityLoadCount > 0;
  const anki::Store::Resume resume = anki::Store::resumePoint();
  anki::Store::setResumePoint({});  // used once
  if (loaded_) {
    // Waking from sleep comes back here, and into the deck that was open.
    APP_STATE.openEpubPath = launcherPath_;
    APP_STATE.saveToFile();
    if (wokeFromSleep && resume.deck >= 0 && resume.exportId == store_->exportId() &&
        (static_cast<size_t>(resume.deck) == anki::Store::ALL_DECKS
             ? resume.practice
             : static_cast<size_t>(resume.deck) < store_->decks().size() && !store_->hidden(resume.deck))) {
      resumeDeck_ = resume.deck;
      resumePractice_ = resume.practice;
      resumeCard_ = resume.card;
    }
  }
  refreshCounts();
}

void AnkiDecksActivity::onExit() {
  font_.reset();                          // the user's reader font comes back
  APP_STATE.readerActivityLoadCount = 0;  // left normally (or went to sleep)
  APP_STATE.saveToFile();
  UiListActivity::onExit();
}

int AnkiDecksActivity::listCount() const { return static_cast<int>(rows_.size()); }

void AnkiDecksActivity::refreshCounts() {
  rows_.clear();
  values_.clear();
  labels_.clear();
  practiceDecks_.clear();
  deckRows_.clear();
  const auto notice = [this](const char* text) {
    fui::ListItem row;
    row.label = text;
    row.enabled = false;
    rows_.push_back(row);
  };
  if (!loaded_) {
    notice(!store_                  ? "Out of memory"
           : !store_->clockUsable() ? "Set the clock: Settings > System > Clock"
                                    : store_->lastError());
    return;
  }
  const AkTiming t = store_->timingNow();
  const auto& decks = store_->decks();
  for (size_t i = 0; i < decks.size(); i++) {
    if (!store_->hidden(i)) deckRows_.push_back(i);
  }
  if (deckRows_.empty()) notice("No decks: add them with Sync on the computer.");
  // Tree: the export lists a parent before its subdecks. Each row shows the
  // name below its nearest listed parent, indented by depth.
  std::vector<uint8_t> depth(decks.size(), 0);
  // A deck row and a mistakes row per deck, plus All decks: c_str() pointers below must stay valid.
  labels_.reserve(decks.size() * 2 + 1);
  values_.reserve(decks.size() * 2 + 1);
  const auto addRow = [this](const char* heading) {
    fui::ListItem row;
    row.label = labels_.back().c_str();
    row.value = values_.back().c_str();
    row.actionValue = static_cast<int16_t>(rows_.size());  // the row's index, as a tap reports it
    row.sectionHeading = heading;
    rows_.push_back(row);
  };
  for (const size_t i : deckRows_) {
    const std::string& name = decks[i].name;
    size_t parentLen = 0;
    for (const size_t j : deckRows_) {
      if (j >= i) break;
      const std::string& p = decks[j].name;
      if (p.size() > parentLen && name.size() > p.size() + 2 && name.compare(0, p.size(), p) == 0 &&
          name.compare(p.size(), 2, "::") == 0) {
        parentLen = p.size();
        depth[i] = static_cast<uint8_t>(std::min(depth[j] + 1, 6));
      }
    }
    labels_.emplace_back(std::string(depth[i] * 4u, ' ') + (parentLen ? name.substr(parentLen + 2) : name));
    const anki::DueCounts c = store_->subtreeCounts(i, t);
    char buf[32];
    snprintf(buf, sizeof(buf), "%u  %u  %u", static_cast<unsigned>(c.newCards), static_cast<unsigned>(c.learning),
             static_cast<unsigned>(c.reviews));
    values_.emplace_back(buf);
    addRow(nullptr);
  }
  // New and missed: of all decks first, then of each deck and its subdecks,
  // practised without touching the schedule.
  const size_t all = store_->subtreeMistakes(anki::Store::ALL_DECKS, t);
  if (all > 0) {
    values_.emplace_back(std::to_string(all));
    labels_.emplace_back("All decks");
    addRow("New and missed");
    practiceDecks_.push_back(anki::Store::ALL_DECKS);
  }
  for (const size_t i : deckRows_) {
    const size_t n = store_->subtreeMistakes(i, t);
    if (n == 0) continue;
    values_.emplace_back(std::to_string(n));
    // Full path: the tree's indentation is not shown in this section.
    labels_.emplace_back(deckPath(decks[i].name));
    addRow(nullptr);
    practiceDecks_.push_back(i);
  }
}

void AnkiDecksActivity::toggleFontMode() {
  fontMode_ = fontMode_ == anki::CardFontMode::Deck ? anki::CardFontMode::System : anki::CardFontMode::Deck;
  anki::Store::setCardFontMode(static_cast<uint8_t>(fontMode_));
  if (font_) {
    RenderLock lock;
    font_->setMode(fontMode_);
  }
}

void AnkiDecksActivity::cycleFontSize() {
  std::vector<uint8_t> sizes = anki::CardFontScope::availableSizes();
  if (sizes.empty()) sizes = readerFontPointSizes(&sdFontSystem.registry(), SETTINGS.sdFontFamilyName);
  if (sizes.empty()) return;
  auto it = std::upper_bound(sizes.begin(), sizes.end(), fontPt_);
  fontPt_ = it == sizes.end() ? sizes.front() : *it;
  anki::Store::setCardFontPt(fontPt_);
  if (font_) {
    // ensureLoaded() frees the resident font the render task may be drawing with.
    RenderLock lock;
    font_->setPointSize(fontPt_);
  }
}

void AnkiDecksActivity::activateIndex(const int index) {
  if (index < 0 || index >= static_cast<int>(rows_.size())) return;
  nav.selected = index;
  app.clearTapFlash();
  if (!loaded_ || !rows_[index].enabled) return;
  // A row per shown deck, then All decks and a row per deck with mistakes to practise.
  const size_t row = static_cast<size_t>(index);
  const size_t decks = deckRows_.size();
  if (row < decks) {
    openDeck(deckRows_[row], false);
  } else if (row - decks < practiceDecks_.size()) {
    openDeck(practiceDecks_[row - decks], true);
  }
}

AnkiDecksActivity::MenuButton AnkiDecksActivity::menuButton() const {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  constexpr int pad = 12;
  constexpr int gap = 8;
  const int step = (renderer.getScreenWidth() - left - right - 2 * pad + gap) / 4;
  return {left + pad, renderer.getScreenHeight() - bottom - MENU_BUTTON_HEIGHT - 6, step - gap, MENU_BUTTON_HEIGHT};
}

void AnkiDecksActivity::openMenu() {
  // Connect to computer: File Transfer (Wi-Fi or USB drive); leaving it comes back here.
  char mode[32];
  char size[40];
  snprintf(mode, sizeof(mode), "Card font: %s", fontMode_ == anki::CardFontMode::Deck ? "Deck" : "System");
  snprintf(size, sizeof(size), "Card text size: %upt", static_cast<unsigned>(fontPt_));
  const char* shuffle = shuffle_ ? "Shuffle new & missed: On" : "Shuffle new & missed: Off";
  const char* options[] = {"Connect to computer", mode, size, shuffle, "Delete deck"};
  const int count = deckRows_.empty() ? 4 : 5;
  menu_.show("Menu", options, count, 0, [this](const int idx) {
    if (idx == 0) {
      activityManager.goToFileTransferFromAnki();
    } else if (idx == 1) {
      toggleFontMode();
    } else if (idx == 2) {
      cycleFontSize();
    } else if (idx == 3) {
      shuffle_ = !shuffle_;
      anki::Store::setPracticeShuffle(shuffle_);
    } else if (idx == 4) {
      chooseDeckToDelete();
    }
    requestUpdate();
  });
  requestUpdate();
}

void AnkiDecksActivity::chooseDeckToDelete() {
  std::vector<std::string> names;
  names.reserve(deckRows_.size());
  for (const size_t d : deckRows_) names.push_back(deckPath(store_->decks()[d].name));
  std::vector<const char*> options;
  options.reserve(names.size());
  for (const std::string& n : names) options.push_back(n.c_str());
  menu_.show("Delete deck", options.data(), static_cast<int>(options.size()), 0, [this](const int idx) {
    if (idx >= 0 && static_cast<size_t>(idx) < deckRows_.size()) confirmDelete(deckRows_[idx]);
  });
}

// Deleting a deck (and its subdecks) cannot be undone: it is asked first, Cancel preselected.
void AnkiDecksActivity::confirmDelete(const size_t deck) {
  static const char* const ok[] = {"OK"};
  const int lines = store_->unmergedLines(deck);
  if (lines < 0 && lines != anki::Store::NOT_COUNTED) {
    menu_.showMessage("", "Cannot read the SD card", ok, 1, 0, [](int) {});
    return;
  }
  // The warning first: the dialog shows at most 6 lines, and a long path comes last.
  const std::string lost = lines == anki::Store::NOT_COUNTED
                               ? "Reviews of this deck not yet in Anki are deleted with it."
                               : std::to_string(lines) + (lines == 1 ? " review" : " reviews") + " not yet in Anki " +
                                     (lines == 1 ? "is" : "are") + " deleted with this deck.";
  const std::string message =
      lost + " Anki keeps the deck. Delete " + deckPath(store_->decks()[deck].name) + " from the reader?";
  static const char* const choices[] = {"Cancel", "Delete"};
  menu_.showMessage("Delete deck", message.c_str(), choices, 2, 0, [this, deck](const int idx) {
    if (idx != 1) return;
    if (!store_->deleteDeck(deck)) {
      menu_.showMessage("", "Cannot write to the SD card", ok, 1, 0, [](int) {});
      return;
    }
    {
      RenderLock lock(*this);  // rows_ is read by the render task
      refreshCounts();
      nav.selected = 0;
    }
    requestUpdate();
  });
}

void AnkiDecksActivity::drawFooter() {
  if (!mappedInput.hasTouch()) {
    // Button-only boards: Back leaves, Confirm opens, Left opens the Menu and the side
    // keys move the selection. While the menu is open, its hints match the card screen's menu.
    const auto labels = menu_.isActive() ? mappedInput.mapLabels("Close", "Select", "Up", "Down")
                                         : mappedInput.mapLabels(tr(STR_HOME), "Open", "Menu", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    menu_.render(renderer);
    return;
  }
  const MenuButton b = menuButton();
  renderer.drawRoundedRect(b.x, b.y, b.w, b.h, 2, 8, true);
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID, 1.0f);
  renderer.drawText(UI_12_FONT_ID, b.x + (b.w - renderer.getTextWidth(UI_12_FONT_ID, "Menu")) / 2,
                    b.y + (b.h - lineH) / 2, "Menu", true);
  menu_.render(renderer);
}

bool AnkiDecksActivity::handleCustomInput() {
  if (menu_.isActive()) {
    menu_.handleInput(mappedInput, [this] { requestUpdate(); });
    return true;
  }
  if (!mappedInput.hasTouch() && mappedInput.wasPressed(MappedInputManager::Button::Left)) {
    openMenu();  // pressed, not released: the list's own Left (previous row) acts on the press
    return true;
  }
  const MenuButton b = menuButton();
  int col = -1;
  if (mappedInput.hasTouch() &&
      mappedInput.colTouch(col, b.x, b.w, 1, b.y, b.y + b.h, b.w) == MappedInputManager::RowTouch::Tap) {
    openMenu();
    return true;
  }
  if (resumeDeck_ < 0) return false;
  // Woke from sleep inside a deck: open it again.
  const size_t deck = static_cast<size_t>(resumeDeck_);
  resumeDeck_ = -1;
  openDeck(deck, resumePractice_, resumeCard_);
  return true;
}

void AnkiDecksActivity::openDeck(const size_t deck, const bool practice, const int card) {
  const int bodyFont = font_ ? font_->bodyFontId() : 0;
  const int primaryFont = font_ ? font_->primaryFontId() : 0;
  auto activity = makeUniqueNoThrow<AnkiReviewActivity>(renderer, mappedInput, *store_, deck, practice, bodyFont,
                                                        primaryFont, card);
  if (!activity) {
    LOG_ERR("ANKI", "OOM: AnkiReviewActivity");
    return;
  }
  startActivityForResult(std::move(activity), [this](const ActivityResult&) {
    {
      // The handler runs unlocked; rows_ is read by the render task.
      RenderLock lock(*this);
      refreshCounts();
    }
    requestUpdate();
  });
}

void AnkiDecksActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // Content: the safe area (clear of the button hints) minus the header band.
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
      static_cast<int16_t>(std::max(renderer.getScreenHeight() - (safe.y + safe.height),
                                    mappedInput.hasTouch() ? renderer.getScreenHeight() - menuButton().y + 8 : 0)),
      static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  fui::ListProps props;
  props.items = rows_.data();
  props.count = static_cast<uint16_t>(rows_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  props.valueInset = 8;
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;
  syncListViewport(screen, props);
  screen.list(props);
}
