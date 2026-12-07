#pragma once

#include <Epub/Page.h>
#include <FontVariantProvider.h>

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "anki/AnkiStore.h"
#include "util/ButtonNavigator.h"
#include "util/DictHtmlPages.h"

// Studies one deck of an Anki export. Answers are scheduled by ankicore
// (Anki's own scheduler), written back to cards.bin and logged for the PC.
//
// Front buttons: Back = menu (continue, flag, delete note, undo, leave), Confirm =
// undo the last answer or deletion, Left = Again, Right = Good. On the question side Again/Good show
// the answer; on the answer side they rate it. Side buttons page long cards.
//
// Practice mode (opened from the deck list) goes through "New and missed": today's
// mistakes and new cards studied today (of a deck and its subdecks, or of all
// decks; shuffled when the deck list's Menu says so) with no scheduling: Again
// keeps a card in the round, Good takes it out (kept in state.json, so a round left halfway
// goes on without them; Undo takes either back). When the round is over, Again
// starts it again with every card of the day and Good (labelled Exit) goes back
// to the deck list; opening a round with none left also starts it again.
class AnkiReviewActivity final : public Activity {
 public:
  AnkiReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, anki::Store& store, size_t deckIndex,
                     bool practice, int cardFontId = 0, int cardPrimaryFontId = 0, int resumeCard = -1);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // Question: Again/Good show the answer. Answer: the answer has been seen and
  // Again/Good rate the card, also on a question page paged back to.
  enum class Phase { Question, Answer, Finished, PracticeDone, Error };
  enum class MenuItem : uint8_t { Continue, Flag, Delete, Undo, Leave };
  static constexpr size_t MAX_MENU_ITEMS = 5;
  enum class Action : uint8_t { None, Menu, Leave, Undo, Again, Good, Reveal, NextPage, PrevPage };
  // On-screen Menu / Undo / Again / Good buttons for touch boards, which draw
  // no button hints (portrait coordinates of the first box and the column step).
  struct TouchBar {
    int x = 0, y = 0, w = 0, h = 0, step = 0;
  };
  static constexpr int TOUCH_BAR_HEIGHT = 64;

  enum class Kind : uint8_t { Learning, Review, Interday, New };
  struct Pending {
    uint32_t index;
    int32_t due;  // seconds for intraday learning, position for new cards, days otherwise
    Kind kind = Kind::Learning;
    bool unseen = false;  // intraday learning never answered: after the others (Anki)
  };

  // A card is shown as screens in reading order: the question's pages, then the
  // answer side (Whole: question and answer, as Anki shows it; AnswerOnly: the
  // answer alone, when the whole side does not fit on one page).
  enum class Part : uint8_t { Question, Whole, AnswerOnly };
  static constexpr uint16_t LAST_PAGE = UINT16_MAX;  // the part's last page, whatever its number
  static constexpr uint32_t NO_CARD = UINT32_MAX;
  struct ScreenKey {
    uint32_t card = NO_CARD;
    Part part = Part::Question;
    uint16_t page = 0;
    bool plain = false;  // laid out as plain text (the card's own layout failed)
    bool operator==(const ScreenKey& o) const {
      return card == o.card && part == o.part && page == o.page && plain == o.plain;
    }
  };
  // One answer or note deletion that Undo can take back; the newest is undone first.
  // In practice: an answer (index, deck, before = the card, good), nothing scheduled.
  struct UndoEntry {
    uint32_t index = 0;
    size_t deck = 0;  // the card's own deck (a subdeck when studying a parent)
    uint32_t seq = 0;
    uint32_t day = 0;
    anki::CardRecord before{};
    bool countedNew = false;
    bool countedReview = false;
    bool addedToPractice = false;
    bool buried = false;
    bool good = false;  // practice: answered Good (out of the round), else Again
    // The queues around an answer, for Undo while they were not rebuilt since
    // (queueGen): whether the answer put the card back into learning_, and what
    // showNext() then took off the queues.
    uint32_t queueGen = 0;
    bool requeued = false;
    ScreenKey screen;       // the card's screen at that moment: Undo returns to it
    bool revealed = false;  // its answer had been seen (Again/Good rate on return)
    std::vector<Pending> taken;
    // A note deletion: its cards (the one shown is `index`) and, after the
    // deletion, those of them that were in the practice list (`day`).
    bool deletion = false;
    std::vector<uint32_t> deleted;
    std::vector<anki::MistakeRef> mistakes;
  };

  // One laid-out screen. The slot owns its page, and through it the pixels its
  // images read into PSRAM (loadPixels); nothing else points into it.
  struct Screen {
    ScreenKey key;               // key.card == NO_CARD: empty slot
    std::unique_ptr<Page> page;  // null on a used slot: "cannot be shown"
    bool more = false;           // the part goes on after this page
    uint32_t shownAt = 0;        // when it was last on the panel (0: laid out ahead, never shown)
    bool used() const { return key.card != NO_CARD; }
    void reset() {
      page.reset();
      key = ScreenKey{};
      more = false;
      shownAt = 0;
    }
  };
  // The screen on the panel, up to HISTORY_SCREENS screens shown before it (Undo
  // and paging back show them as they were) and up to AHEAD_SCREENS laid out
  // ahead: the next screens of the card, the last one the next card's first.
  // A screen laid out with every slot in use takes the oldest shown one's slot.
  static constexpr size_t HISTORY_SCREENS = 3;
  static constexpr size_t AHEAD_SCREENS = 3;
  static constexpr size_t MAX_SCREENS = 1 + HISTORY_SCREENS + AHEAD_SCREENS;
  std::array<Screen, MAX_SCREENS> screens_;
  size_t shown_ = 0;             // slot on the panel while phase_ is Question or Answer
  uint32_t shownCount_ = 0;      // stamps Screen::shownAt
  uint32_t filledFor_ = 0;       // screen_ value whose look-ahead is complete
  bool readAheadTried_ = false;  // the next card was read (or could not be) for this card
  // The card on screen: its answer side's form once known.
  enum class Form : uint8_t { Unknown, Whole, AnswerOnly };
  Form form_ = Form::Unknown;
  bool revealed_ = false;  // the card's answer has been on screen: Again/Good rate it
  std::string questionHtml_;
  std::string answerOnlyHtml_;
  bool answerOnlyRead_ = false;

  void goTo(ScreenKey target);
  ScreenKey answerStart();
  bool nextInCard(const Screen& s, ScreenKey& out);
  Screen* findScreen(const ScreenKey& key);
  Screen* lastQuestionScreen();
  Screen* freeSlot(const Screen* keep);
  Screen* layoutScreens(const ScreenKey& key, size_t count, const Screen* keep);
  bool fillAhead();
  static void loadPixels(Screen& s);
  bool aheadRoom();
  Screen* oldestHistory(size_t* count);
  void trimHistory();
  void dropScreens();
  const std::string* htmlFor(const ScreenKey& key);
  bool onCard() const { return phase_ == Phase::Question || phase_ == Phase::Answer; }
  const Screen* shownScreen() const { return onCard() && screens_[shown_].used() ? &screens_[shown_] : nullptr; }

  Action readAction();
  TouchBar touchBar() const;
  void drawTouchBar(const char* const labels[4], const char* const notes[4]);
  bool buildQueue(int64_t dropNote = 0, std::vector<uint32_t>* noteCards = nullptr,
                  const std::vector<uint32_t>* restored = nullptr);
  size_t mistakeCount() { return store_.subtreeMistakes(deckIndex_, store_.timingNow()); }
  bool canRate() { return onCard() || (phase_ == Phase::PracticeDone && mistakeCount() > 0); }
  void showNext();
  void showFirst();
  std::vector<Pending>* nextQueue(int64_t at, size_t& pos);
  bool takeNext(uint32_t& index);
  void putBack(const Pending& p);
  void readAhead();
  bool flushWrites();
  bool writesPending() const { return pending_.kind != PendingWrite::Kind::None; }
  bool buriesSiblings(const anki::CardRecord& rec) const;
  bool buried(int64_t noteId) const;  // a sibling of a card answered this session
  bool showCard(uint32_t index, const ScreenKey* resume = nullptr, bool revealed = false);
  void reveal();
  void answer(bool good);
  void moveOn();
  void answerPractice(bool good);
  void startPractice();
  void toggleFlag();
  void deleteNote();
  void undo();
  void pushUndo(UndoEntry u);
  bool canUndo() const { return !undo_.empty(); }
  size_t menuItems(MenuItem* out) const;
  void handleMenu();
  void chooseMenuItem(MenuItem item);
  void drawMenu();
  struct MenuRect {
    int x = 0, y = 0, w = 0, h = 0, rowH = 0;
  };
  MenuRect menuRect() const;  // where the menu is drawn: shared by drawing and taps
  int cardTop() const;        // first y below the header
  bool layoutWindow(const std::string& html, CardPageWindow& window, std::vector<std::unique_ptr<Page>>& out);
  void dropFromQueues(uint32_t index);
  void fail(const char* message);
  void leave();
  bool resumesAfterSleep() const override { return true; }
  bool sleepsOverOwnScreen() const override { return true; }

  static int resolveWithFloor(void* ctx, int fontId, float scale);
  static bool loadPassThrough(void* ctx, int fontId);
  static int resolveFamilyPassThrough(void* ctx, uint32_t family, float scale);

  anki::Store& store_;
  const size_t deckIndex_;

  // Anki's queues: intraday learning (answered first, then by due), and the main queue (reviews,
  // interday learning and new cards) in the order the deck options give.
  std::vector<Pending> learning_;
  std::vector<Pending> main_;
  std::vector<int64_t> buriedNotes_;
  uint32_t queueGen_ = 0;  // bumped by buildQueue()
  bool logTaken_ = false;  // takeNext() records into undo_.back().taken

  const bool practiceMode_;
  uint32_t resumeCard_;  // shown first: the card on screen before sleep (NO_CARD: none)
  bool practice_ = false;
  bool menuOpen_ = false;
  bool touch_ = false;            // touch board (X4 Pro): own on-screen buttons
  bool touchBarMenuTap_ = false;  // this loop's Menu came from the on-screen Menu box
  size_t menuSel_ = 0;
  std::vector<uint32_t> practiceQueue_;

  Phase phase_ = Phase::Question;
  uint32_t current_ = NO_CARD;  // the card on screen
  anki::CardRecord record_{};
  std::string answerHtml_;  // the whole answer side
  // The card read ahead (NO_CARD: none); a card with this index is shown from here.
  struct ReadAhead {
    uint32_t index = NO_CARD;
    anki::CardRecord record{};
    std::string question;
    std::string answer;
  };
  ReadAhead next_;
  // The next card is the one due at this time: when this card came up plus the
  // time the last answer took (capped), so it can be read ahead.
  int64_t pickAt_ = 0;
  uint32_t lastTakenMs_ = 0;
  // The last answer, deletion or undo, written to the SD card once the screen it
  // leads to is on the panel (at once when no card follows; onExit() too). loop()
  // writes it before any action, and showNext() before reading that card again.
  // An answer or deletion is undo_.back(); an undo holds the entry it took back.
  struct PendingWrite {
    // Practiced: a practice Good or its undo (store_.setPracticed(card.deck, index, done)).
    enum class Kind : uint8_t { None, Answer, Delete, Undo, UndoDelete, Practiced };
    Kind kind = Kind::None;
    uint32_t index = 0;
    // The card to write (Answer: after it; Undo: as before the answer, the flag
    // kept); Delete: the card shown, for its note id; UndoDelete: the card shown
    // again (its note's cards are written, not this record).
    anki::CardRecord card{};
    // Answer
    uint8_t rating = 0;
    int64_t answeredMs = 0;
    uint32_t takenMs = 0;
    AkRevlog rl{};
    AkTiming t{};
    bool mistake = false;
    bool done = false;  // Practiced
    UndoEntry undone;  // Undo, UndoDelete
  };
  PendingWrite pending_;
  void setPending(PendingWrite::Kind kind, uint32_t index, const anki::CardRecord& card);
  // Bumped by redraw() for every new screen (card, menu, end screen, a moved
  // menu highlight); render() records the one it sent to the panel. Until they
  // match, the pending write and the look-ahead wait (buttons do not; see subjectOnPanel()).
  std::atomic<uint32_t> screen_{0};
  std::atomic<uint32_t> drawnScreen_{0};
  bool screenShown() const { return drawnScreen_ == screen_; }
  // What a press acts on: bumped when another card is shown (showCard), an end
  // screen starts (endOn) or the menu opens; render() records the one it put on
  // the panel. loop() takes subjectOnPanel() when it reads a press, before waiting
  // for the drawing: Again/Good/reveal pressed before that card or end screen was
  // on the panel (a fast press after the last answer), and any press on a menu not
  // yet drawn, are dropped, never kept; Back then opens the menu instead of leaving
  // an unseen end screen. Once seen, presses count at once (rating before the answer
  // is fully drawn too). Opening the menu, pages, Undo, leaving: always.
  std::atomic<uint32_t> subject_{0};
  std::atomic<uint32_t> drawnSubject_{0};
  bool subjectOnPanel() const { return drawnSubject_ == subject_; }
  // An end screen (Finished, PracticeDone, Error) starts: a new subject too.
  void endOn(Phase p) {
    phase_ = p;
    subject_++;
  }
  void redraw() {
    screen_++;
    requestUpdate();
  }
  uint32_t intervals_[4] = {};
  unsigned long shownAtMs_ = 0;
  const char* error_ = "";
  // Answers and deletions of this session, newest last (~180 bytes each plus the
  // entries an answer took off the queues or a deletion's card indexes; at most UNDO_LIMIT).
  static constexpr size_t UNDO_LIMIT = 50;
  std::vector<UndoEntry> undo_;
  // Header counts (new, learning, review), set on the loop task by updateStatusCounts().
  uint32_t statusNew_ = 0;
  uint32_t statusLearning_ = 0;
  uint32_t statusReviews_ = 0;
  void updateStatusCounts();
  ButtonNavigator buttonNavigator_;

  // CSS can enlarge card text but never shrink it below the chosen size.
  FontVariantProvider savedProvider_{};
  bool providerInstalled_ = false;
  int bodyFontId_ = 0;
  const int cardFontId_;         // deck/reader font with the other as glyph fallback (0 = reader font)
  const int cardPrimaryFontId_;  // its primary alone: larger sizes come from this family
};
