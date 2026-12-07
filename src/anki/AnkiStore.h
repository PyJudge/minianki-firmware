#pragma once

#include <HalStorage.h>
#include <ankicore.h>

#include <cstdint>
#include <string>
#include <vector>

// Data of an Anki export on the SD card (see miniAnki docs/DESIGN.md, format 3 or 4):
//   /anki/export.json  collection settings, presets, decks, today's mistakes and studied new cards
//   /anki/cards.bin    CardRecord (96 bytes) per card, decks are contiguous ranges
//   /anki/text.bin     question/answer XHTML, addressed by textOffset
//   /anki/reviews.log  answers, flag changes and deletions made on the reader (append only)
//   /anki/state.json   today's study counts and mistakes on the reader
// Scheduling itself is done by ankicore (Anki's own Rust code).
namespace anki {

constexpr const char* LAUNCHER_EXT = ".x3anki";
constexpr const char* LAUNCHER_PATH = "/Anki.x3anki";

// Writes the launcher file when it is missing, so the decks open without an export.
void ensureLauncher();
// Makes the next "reader" restart (and a wake) open the decks: File Transfer and
// the USB drive reboot when they end.
void returnToDecksAfterRestart();
// Join Network reboots first on boards without touch (X3, X4, X4C) for a fresh heap:
// whether File Transfer was opened from the decks survives that reboot here.
void setReturnAfterJoin(bool toDecks);
bool takeReturnAfterJoin();
// Memory: boards with PSRAM (X4 Pro, X4C) keep their behaviour; without it (X3,
// X4) a large allocation is checked first, since a failed one stops the device.
bool hasPsram();
// True with PSRAM, else when `bytes` fit the largest internal block with room
// left for a card layout.
bool canAllocate(size_t bytes);
constexpr uint16_t FLAG_MARKED = 1;  // CardRecord::flags: the card carries an Anki flag
// CardRecord::flags: the card's note was deleted on the reader (Undo clears it;
// the add-on deletes the note in Anki when it merges the log).
constexpr uint16_t FLAG_DELETED = 2;

// Naturally aligned (no packing): AkCard is 8-aligned and passed to ankicore.
struct CardRecord {
  AkCard card;
  int64_t noteId;
  uint16_t deck;
  uint16_t flags;
  uint32_t textOffset;
  uint32_t mtime;  // Anki's card mod (s): orders reviews due the same day
  uint16_t ord;    // template index: orders new cards
  uint16_t padding;
};
static_assert(sizeof(AkCard) == 72, "AkCard layout must match ankicore");
static_assert(sizeof(CardRecord) == 96, "cards.bin record size");

// A card in a deck's practice list.
struct MistakeRef {
  size_t deck;
  uint32_t card;
};

// Anki's ReviewMix (deck options > Display order): how new cards, or interday
// learning, are ordered against reviews. Unknown values count as Mix.
enum class ReviewMix : uint8_t { Mix = 0, AfterReviews = 1, BeforeReviews = 2 };

struct Preset {
  AkConfig config{};
  uint16_t newPerDay = 20;
  uint16_t reviewsPerDay = 200;
  bool buryNew = false;
  bool buryReviews = false;
  bool buryInterday = false;
  ReviewMix newMix = ReviewMix::Mix;       // New/review order
  ReviewMix interdayMix = ReviewMix::Mix;  // Interday learning/review order
};

struct Deck {
  std::string name;
  uint16_t preset = 0;
  uint32_t first = 0;
  uint32_t count = 0;
  uint16_t newDone = 0;  // studied today (export counts, then the reader's)
  uint16_t reviewsDone = 0;
  // The deck's own limits ("This deck" / "Today only" in Anki), -1 = none.
  int32_t newLimit = -1;
  int32_t reviewLimit = -1;
  int32_t newLimitToday = -1;  // valid on the export's day only
  int32_t reviewLimitToday = -1;
  // The practice list ("New and missed"): card indices answered Again today or
  // new cards studied today, in the order they joined (key "mistakes").
  std::vector<uint32_t> mistakes;
  // Those of them answered Good in practice since their round began:
  // left out of practice until the round starts over.
  std::vector<uint32_t> practiced;
};

struct DueCounts {
  uint32_t newCards = 0;
  uint32_t learning = 0;
  uint32_t reviews = 0;
};

// What a deck may still show today (rslib/src/decks/limits.rs RemainingLimits).
struct Remaining {
  uint32_t review = UINT32_MAX;
  uint32_t newCards = UINT32_MAX;
  bool capNewToReview = false;
  void capTo(const Remaining& o) {
    review = review < o.review ? review : o.review;
    newCards = newCards < o.newCards ? newCards : o.newCards;
  }
  // Takes one card; a review also lowers the new limit when new cards follow the review limit.
  void takeReview() {
    if (review) review--;
    if (capNewToReview && newCards > review) newCards = review;
  }
  void takeNew() {
    if (newCards) newCards--;
  }
};

class Store {
 public:
  // Reads export.json and today's state. False with lastError() set on failure.
  bool load();
  const char* lastError() const { return error_; }
  bool clockUsable() const { return clockUsable_; }

  const std::vector<Deck>& decks() const { return decks_; }
  Deck& deck(size_t i) { return decks_[i]; }
  const Preset& presetFor(const Deck& d) const { return presets_[d.preset]; }

  // Anki's "today" for the collection at the current time.
  AkTiming timingNow() const;
  int64_t nowMs() const;

  bool readCard(uint32_t index, CardRecord& out) const;
  // Every card of one deck in file order, through one open file (a whole-deck
  // pass with readCard() would reopen cards.bin for each card). False when
  // cards.bin cannot be read.
  template <typename Visit>
  bool forEachCard(size_t deckIndex, Visit&& visit) const {
    const Deck& d = decks_[deckIndex];
    HalFile f;
    if (!openCardsAt(d.first, f)) return false;
    CardRecord r;
    for (uint32_t k = 0; k < d.count; k++) {
      if (f.read(&r, sizeof(r)) != static_cast<int>(sizeof(r))) return false;
      visit(d.first + k, r);
    }
    return true;
  }
  bool writeCard(uint32_t index, const CardRecord& rec) const;
  bool readSides(const CardRecord& rec, std::string& question, std::string& answer) const;
  // The answer below Anki's divider, without the question (empty when the
  // template has no divider).
  bool readAnswerOnly(const CardRecord& rec, std::string& out) const;

  // Stands for every deck in subtree() and subtreeMistakes(); practice only.
  static constexpr size_t ALL_DECKS = 0xFFFF;
  // The deck and its subdecks ("Name" and "Name::..."), in export order, without
  // the decks deleted on the reader.
  std::vector<size_t> subtree(size_t deckIndex) const;
  // Deleted on the reader (an X line in this export's logs, or under such a deck),
  // or a deck with no cards of its own whose subdecks all are.
  bool hidden(size_t deckIndex) const { return hidden_[deckIndex]; }
  // Lines of reviews.log (A, F, D, not undone) for cards or notes of the deck's subtree:
  // what deleting it drops before the PC merges it. -1 when the SD card cannot be read,
  // NOT_COUNTED when the deck's ids do not fit in the free heap.
  static constexpr int NOT_COUNTED = -2;
  int unmergedLines(size_t deckIndex) const;
  // Deletes the deck and its subdecks from the reader: logs an X line, then hides them.
  bool deleteDeck(size_t deckIndex);
  // Counts Anki's deck list shows for the deck (its subdecks included), with
  // every daily limit applied as rslib/src/decks/tree.rs does.
  DueCounts subtreeCounts(size_t deckIndex, const AkTiming& t) const;
  // The deck's own limits left today (rslib/src/decks/limits.rs new_for_normal_deck_v3).
  Remaining remaining(size_t deckIndex, const AkTiming& t) const;
  // Limits for studying `deckIndex`: per deck of its subtree, each capped by its
  // parents (and by the decks above it with "apply all parent limits").
  std::vector<Remaining> sessionLimits(size_t deckIndex, const AkTiming& t) const;
  // Index of the deck's parent in the export, or -1.
  int parentOf(size_t deckIndex) const { return parent_[deckIndex]; }
  // Anki's learn-ahead: intraday learning due before now + this counts as due.
  uint32_t learnAheadSecs() const { return learnAheadSecs_; }

  // reviews.log: every line carries the next seq of this export.
  bool appendAnswer(const CardRecord& after, uint8_t rating, int64_t answeredMs, uint32_t takenMs, const AkRevlog& rl);
  bool appendFlag(int64_t cardId, bool marked);
  bool appendDelete(int64_t noteId);
  // Cancels the answer or note deletion logged with `seq` (the add-on drops it).
  bool appendUndo(uint32_t seq);
  uint32_t lastSeq() const { return seq_; }

  // Today's counts and mistakes; each call rolls the state over at a new day.
  // One answer: counts it as a new card or a review (when `counted`) and, on Again,
  // adds the card to the mistakes, with one state save when either changes (plus the
  // day rollover's). A new card is added too. Returns whether the card was newly added.
  bool noteAnswer(size_t deckIndex, bool counted, bool wasNew, bool mistake, uint32_t cardIndex, const AkTiming& t);
  // Takes back what noteAnswer() did for an answer of that `day` (its counts only
  // while it is still today), with one state save when anything changes.
  void takeBackAnswer(size_t deckIndex, bool counted, bool wasNew, bool addedToPractice, uint32_t cardIndex, uint32_t day);
  // Takes the cards out of the practice list with one state save, keeps in `cards`
  // only those that were there, and returns the reader's day of that list.
  uint32_t removeMistakes(std::vector<MistakeRef>& cards, const AkTiming& t);
  // Puts them back (one save), when the list is still that `day`'s.
  void restoreMistakes(const std::vector<MistakeRef>& cards, uint32_t day, const AkTiming& t);
  const std::vector<uint32_t>& mistakes(size_t deckIndex, const AkTiming& t);
  // Practice cards in the deck and its subdecks (ALL_DECKS: in every deck).
  size_t subtreeMistakes(size_t deckIndex, const AkTiming& t);
  // Marks a practice card as answered Good in practice (or no longer),
  // with one state save when that changes. A card not in the practice list is
  // not marked.
  void setPracticed(size_t deckIndex, uint32_t cardIndex, bool done, const AkTiming& t);
  // A new practice round of the deck and its subdecks: no card is practiced (one save).
  void clearPracticed(size_t deckIndex);

  // Card text size and font mode (0 = deck font, 1 = reader font), kept
  // outside /anki so a new export keeps them.
  static uint8_t cardFontPt();
  static void setCardFontPt(uint8_t pt);
  static uint8_t cardFontMode();
  static void setCardFontMode(uint8_t mode);
  // Shuffle new & missed: each practice round starts in random order (off by default).
  static bool practiceShuffle();
  static void setPracticeShuffle(bool on);
  // The deck being studied and its card on screen, so waking from sleep reopens them (-1 = none).
  struct Resume {
    int deck = -1;
    bool practice = false;
    std::string exportId;
    int card = -1;  // the card on screen when the reader went to sleep
  };
  static Resume resumePoint();
  static void setResumePoint(const Resume& r);
  const std::string& exportId() const { return exportId_; }

 private:
  bool openCardsAt(uint32_t first, HalFile& f) const;
  void rollDay(const AkTiming& t);
  void loadState();
  bool saveState() const;
  // Reads reviews.log and this export's merged logs: the highest seq and the X lines.
  uint32_t readLogs();
  void hideSubtree(size_t deckIndex);
  void hideEmptyParents();
  // Limits per deck of `tree` (the subtree of `deckIndex`); `capByParent`: each
  // capped by its parent's.
  std::vector<Remaining> limitTree(size_t deckIndex, const std::vector<size_t>& tree, const AkTiming& t,
                                   bool capByParent) const;
  // Appends "<kind>,<export id>,<seq><fields>" to reviews.log (`fields` ends with
  // "\n"). A seq above seq_ becomes seq_.
  bool appendLine(char kind, uint32_t seq, const char* fields, ...) __attribute__((format(printf, 4, 5)));

  std::vector<Preset> presets_;
  std::vector<Deck> decks_;
  std::vector<int16_t> parent_;  // parentOf(), filled by load()
  std::vector<bool> hidden_;     // hidden(), filled by load()
  AkDayCutoff cutoff_{};
  std::string exportId_;
  int64_t exportedAt_ = 0;
  uint32_t exportDay_ = 0;
  uint32_t todayDay_ = 0;
  // Last seq logged. state.json's copy may lag (answers do not save it): load() takes
  // the highest of it, reviews.log and the merged logs' names.
  uint32_t seq_ = 0;
  bool clockUsable_ = true;
  bool newIgnoresReviewLimit_ = false;
  bool applyAllParentLimits_ = false;
  uint32_t learnAheadSecs_ = 1200;
  const char* error_ = "";
};

// "1m", "10m", "3h", "4d", "2.1mo", "1.5y" like Anki's answer buttons.
void formatInterval(uint32_t secs, char* buf, size_t len);

// Current UTC offset of the reader's clock zone, in minutes west (Anki's convention).
int32_t localMinutesWest(int64_t now);

}  // namespace anki
