#include "AnkiReviewActivity.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <esp_random.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "I18n.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/DictHtmlPages.h"

namespace {
// Cards taken per list (intraday learning, interday learning, reviews, new); the
// rest wait for the next session. Anki has no cap; daily limits rarely reach it.
// Boards without PSRAM (X3, X4) keep the queues smaller.
size_t maxQueue() { return anki::hasPsram() ? 2000 : 500; }
constexpr const char* MEDIA_DIR = "/anki/media/";
constexpr uint8_t RATING_AGAIN = 1;
constexpr uint8_t RATING_GOOD = 3;
// Screens are laid out ahead only with this much internal RAM free, 16 KB above
// what a layout needs: the screen to show always gets the rest.
constexpr size_t AHEAD_FREE_HEAP = CARD_LAYOUT_MIN_FREE_HEAP + 16 * 1024;
constexpr size_t AHEAD_MAX_ALLOC = CARD_LAYOUT_MIN_MAX_ALLOC;
// The next card is picked this far ahead at most (see pickAt_).
constexpr uint32_t MAX_PICK_AHEAD_MS = 60000;
constexpr int MENU_PAD = 10;  // around the menu's rows

struct EarlierDue {
  template <typename T>
  bool operator()(const T& a, const T& b) const {
    return a.due < b.due;
  }
};

// Anki's intraday learning order (rslib/src/scheduler/queue/learning.rs
// cmp_by_reps_then_due): cards answered before first, then by due.
struct LearnOrder {
  template <typename T>
  bool operator()(const T& a, const T& b) const {
    return a.unseen != b.unseen ? !a.unseen : a.due < b.due;
  }
};

// Anki's fnvhash() SQL function (FnvHasher::write_i64 per argument): FNV-1a 64
// over each value's little-endian bytes, compared as signed. Orders reviews due
// the same day (storage/card/mod.rs review_order_sql: "due, fnvhash(id, mod)").
int64_t fnvHash(const int64_t a, const int64_t b) {
  uint64_t h = 14695981039346656037ull;
  for (const int64_t v : {a, b}) {
    const auto u = static_cast<uint64_t>(v);
    for (int i = 0; i < 8; i++) {
      h ^= (u >> (8 * i)) & 0xff;
      h *= 1099511628211ull;
    }
  }
  return static_cast<int64_t>(h);
}

// Anki's ReviewMix of two queues (rslib/src/scheduler/queue/builder/mod.rs
// merge_day_learning/merge_new): `two` after or before `one`, or spread evenly
// through it as builder/intersperser.rs does (its f32 ratio kept on purpose).
template <typename T>
std::vector<T> mixQueues(const std::vector<T>& one, const std::vector<T>& two, const anki::ReviewMix mode) {
  std::vector<T> out;
  out.reserve(one.size() + two.size());
  if (mode != anki::ReviewMix::Mix) {
    const bool after = mode == anki::ReviewMix::AfterReviews;
    const auto& first = after ? one : two;
    const auto& second = after ? two : one;
    out.insert(out.end(), first.begin(), first.end());
    out.insert(out.end(), second.begin(), second.end());
    return out;
  }
  const float ratio = static_cast<float>(one.size() + 1) / static_cast<float>(two.size() + 1);
  size_t i1 = 0, i2 = 0;
  while (i1 < one.size() || i2 < two.size()) {
    const bool takeTwo =
        i1 == one.size() || (i2 < two.size() && static_cast<float>(i2 + 1) * ratio < static_cast<float>(i1 + 1));
    out.push_back(takeTwo ? two[i2++] : one[i1++]);
  }
  return out;
}

// Appends `from` to `to`, growing `to` only when the memory for it is there
// (anki::canAllocate): false instead of a failed allocation.
template <typename T>
bool appendChecked(std::vector<T>& to, const std::vector<T>& from) {
  const size_t need = to.size() + from.size();
  if (need > to.capacity()) {
    const size_t grown = std::max(need, to.capacity() * 2);
    const size_t size = anki::canAllocate(grown * sizeof(T)) ? grown : need;
    if (!anki::canAllocate(size * sizeof(T))) return false;
    to.reserve(size);
  }
  to.insert(to.end(), from.begin(), from.end());
  return true;
}

// Keeps the `limit` first entries in `before` order (a max-heap while scanning).
template <typename T, typename Before = EarlierDue>
void pushBounded(std::vector<T>& heap, const T& item, const size_t limit, Before before = {}) {
  if (limit == 0) return;
  if (heap.size() < limit) {
    heap.push_back(item);
    std::push_heap(heap.begin(), heap.end(), before);
  } else if (before(item, heap.front())) {
    std::pop_heap(heap.begin(), heap.end(), before);
    heap.back() = item;
    std::push_heap(heap.begin(), heap.end(), before);
  }
}
}  // namespace

AnkiReviewActivity::AnkiReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, anki::Store& store,
                                       const size_t deckIndex, const bool practice, const int cardFontId,
                                       const int cardPrimaryFontId, const int resumeCard)
    : Activity("AnkiReview", renderer, mappedInput),
      store_(store),
      deckIndex_(deckIndex),
      practiceMode_(practice),
      resumeCard_(static_cast<uint32_t>(resumeCard)),  // -1: NO_CARD
      cardFontId_(cardFontId),
      cardPrimaryFontId_(cardPrimaryFontId) {}

void AnkiReviewActivity::onEnter() {
  Activity::onEnter();
  RenderLock lock;  // onEnter runs unlocked: render() must not see the screens being set up
  bodyFontId_ = cardFontId_ ? cardFontId_ : SETTINGS.getReaderFontId();
  touch_ = mappedInput.hasTouch();
  undo_.reserve(UNDO_LIMIT);  // one block for the session's undo stack
  // Waking from sleep reopens this deck.
  anki::Store::setResumePoint({static_cast<int>(deckIndex_), practiceMode_, store_.exportId()});
  savedProvider_ = renderer.getFontVariantProvider();
  FontVariantProvider floor;
  floor.ctx = this;
  floor.resolve = &AnkiReviewActivity::resolveWithFloor;
  floor.load = &AnkiReviewActivity::loadPassThrough;
  floor.resolveFamily = &AnkiReviewActivity::resolveFamilyPassThrough;
  renderer.setFontVariantProvider(floor);
  providerInstalled_ = true;
  if (practiceMode_) {
    startPractice();
    if (!practice_) {
      endOn(Phase::PracticeDone);  // nothing new or missed today
    }
  } else if (buildQueue()) {
    showFirst();
  }
  redraw();
}

void AnkiReviewActivity::onExit() {
  flushWrites();  // leaving, sleeping or Home: nothing is lost
  // Not left on purpose (sleep or Home): reopening shows this card first.
  anki::Store::Resume r = anki::Store::resumePoint();
  if (r.deck == static_cast<int>(deckIndex_) && r.practice == practiceMode_) {
    r.card = onCard() ? static_cast<int>(current_) : -1;
    anki::Store::setResumePoint(r);
  }
  dropScreens();  // onExit runs under the render lock
  if (providerInstalled_) renderer.setFontVariantProvider(savedProvider_);
  providerInstalled_ = false;
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseSdFontCaches();
  Activity::onExit();
}

// ---- font floor ------------------------------------------------------------

int AnkiReviewActivity::resolveWithFloor(void* ctx, const int fontId, const float scale) {
  auto* self = static_cast<AnkiReviewActivity*>(ctx);
  if (scale <= 1.0f) return fontId;  // never smaller than the chosen card size
  const auto& saved = self->savedProvider_;
  // Enlarged text uses the primary family's larger size (without the fallback).
  const int base = (fontId == self->cardFontId_ && self->cardPrimaryFontId_) ? self->cardPrimaryFontId_ : fontId;
  return saved.resolve ? saved.resolve(saved.ctx, base, scale) : 0;
}

bool AnkiReviewActivity::loadPassThrough(void* ctx, const int fontId) {
  const auto& saved = static_cast<AnkiReviewActivity*>(ctx)->savedProvider_;
  return saved.load && saved.load(saved.ctx, fontId);
}

int AnkiReviewActivity::resolveFamilyPassThrough(void* ctx, const uint32_t family, const float scale) {
  const auto& saved = static_cast<AnkiReviewActivity*>(ctx)->savedProvider_;
  return saved.resolveFamily ? saved.resolveFamily(saved.ctx, family, scale) : 0;
}

// ---- queue -----------------------------------------------------------------

// With `noteCards`, also collects every card of note `dropNote` in any deck and
// leaves them out (Delete note reads cards.bin once).
// `restored`: deleted cards an undo shows again before cards.bin says so.
bool AnkiReviewActivity::buildQueue(const int64_t dropNote, std::vector<uint32_t>* noteCards,
                                    const std::vector<uint32_t>* restored) {
  learning_.clear();
  main_.clear();
  queueGen_++;  // undo entries of answers before this point rebuild instead
  const AkTiming t = store_.timingNow();
  next_.index = NO_CARD;
  current_ = NO_CARD;  // no card answered yet: nextQueue() holds none back
  pickAt_ = t.now;
  // Candidates of the deck and its subdecks, then Anki's gathering
  // (rslib/src/scheduler/queue/builder/gathering.rs): interday learning, then
  // reviews, each by due day then fnvhash(id, mod), then new cards deck by deck by
  // position and template; a card is taken while its deck and every parent up to
  // the studied deck have limit left.
  struct DueCandidate {
    uint32_t index;
    int32_t due;
    uint16_t deck;
    int64_t hash;
  };
  struct NewCandidate {
    uint32_t index;
    int32_t due;
    uint16_t deck;
    uint16_t ord;
  };
  // Anki's "Day" review order: due day, then fnvhash(id, mod).
  const auto byDay = [](const DueCandidate& a, const DueCandidate& b) {
    return a.due != b.due ? a.due < b.due : a.hash < b.hash;
  };
  // New cards of one deck: by position, then template.
  const auto byPosition = [](const NewCandidate& a, const NewCandidate& b) {
    if (a.due != b.due) return a.due < b.due;
    return a.ord != b.ord ? a.ord < b.ord : a.index < b.index;
  };
  std::vector<DueCandidate> interday;
  std::vector<DueCandidate> due;
  std::vector<NewCandidate> fresh;
  const std::vector<size_t> tree = store_.subtree(deckIndex_);
  std::vector<anki::Remaining> limits = store_.sessionLimits(deckIndex_, t);
  // Limits only go down, so the cards taken from a deck are the first ones of
  // that deck in order, at most its limit (and the queue cap). Each deck keeps
  // only those candidates: memory follows each deck's limits, not its size.
  const size_t cap = maxQueue();
  std::vector<DueCandidate> deckInterday, deckDue;
  std::vector<NewCandidate> deckFresh;
  // Rank of each deck in tree order, for gathering new cards deck by deck.
  std::vector<uint16_t> rank(store_.decks().size(), 0);
  std::vector<bool> inTree(store_.decks().size(), false);
  for (size_t i = 0; i < tree.size(); i++) {
    rank[tree[i]] = static_cast<uint16_t>(i);
    inTree[tree[i]] = true;
  }
  // The studied decks in tree order, then (for a deletion) the others.
  std::vector<size_t> scan = tree;
  if (noteCards) {
    for (size_t d = 0; d < store_.decks().size(); d++) {
      if (!inTree[d]) scan.push_back(d);
    }
  }
  for (const size_t d : scan) {
    const size_t reviewCap = inTree[d] ? std::min<size_t>(limits[d].review, cap) : 0;
    const size_t newCap = inTree[d] ? std::min<size_t>(limits[d].newCards, cap) : 0;
    deckInterday.clear();
    deckDue.clear();
    deckFresh.clear();
    const bool read = store_.forEachCard(d, [&](const uint32_t index, const anki::CardRecord& r) {
      if (noteCards && r.noteId == dropNote) {
        noteCards->push_back(index);
        return;
      }
      if (!inTree[d]) return;
      if ((r.flags & anki::FLAG_DELETED) &&
          (!restored || std::find(restored->begin(), restored->end(), index) == restored->end())) {
        return;
      }
      const AkCard& c = r.card;
      const auto deck = static_cast<uint16_t>(d);
      const bool dueToday = c.due <= static_cast<int32_t>(t.days_elapsed);
      switch (c.queue) {
        case 1:
          if (c.due < t.next_day_at) {
            pushBounded(learning_, Pending{index, c.due, Kind::Learning, c.reps == 0}, cap);
          }
          break;
        case 2:
          if (dueToday) {
            pushBounded(deckDue, DueCandidate{index, c.due, deck, fnvHash(c.id, r.mtime)}, reviewCap, byDay);
          }
          break;
        case 3:
          if (dueToday) {
            pushBounded(deckInterday, DueCandidate{index, c.due, deck, fnvHash(c.id, r.mtime)}, reviewCap, byDay);
          }
          break;
        case 0:
          pushBounded(deckFresh, NewCandidate{index, c.due, deck, r.ord}, newCap, byPosition);
          break;
        default:
          break;
      }
    });
    if (!read) {
      fail("Cannot read cards.bin");
      return false;
    }
    // Many subdecks add up: a list that cannot grow ends the session with a message.
    if (!appendChecked(interday, deckInterday) || !appendChecked(due, deckDue) || !appendChecked(fresh, deckFresh)) {
      fail("Not enough memory for this deck: study its subdecks one at a time.");
      return false;
    }
  }
  std::vector<DueCandidate>().swap(deckInterday);
  std::vector<DueCandidate>().swap(deckDue);
  std::vector<NewCandidate>().swap(deckFresh);
  // The deck and its parents up to the studied deck.
  const auto path = [&](const size_t deck, auto&& visit) {
    for (int d = static_cast<int>(deck);; d = store_.parentOf(static_cast<size_t>(d))) {
      if (d < 0) break;
      if (!visit(limits[static_cast<size_t>(d)])) return false;
      if (static_cast<size_t>(d) == deckIndex_) break;
    }
    return true;
  };
  // Takes a card of `deck` if it and its parents have limit left.
  const auto take = [&](const uint16_t deck, const bool isNew) {
    const bool open = path(deck, [isNew](const anki::Remaining& l) { return (isNew ? l.newCards : l.review) > 0; });
    if (!open) return false;
    path(deck, [isNew](anki::Remaining& l) {
      isNew ? l.takeNew() : l.takeReview();
      return true;
    });
    return true;
  };
  std::sort(interday.begin(), interday.end(), byDay);
  std::sort(due.begin(), due.end(), byDay);
  std::vector<Pending> dayLearning, reviews, news;
  dayLearning.reserve(std::min(interday.size(), cap));
  reviews.reserve(std::min(due.size(), cap));
  for (const DueCandidate& c : interday) {
    if (dayLearning.size() < cap && take(c.deck, false)) dayLearning.push_back({c.index, c.due, Kind::Interday});
  }
  for (const DueCandidate& c : due) {
    if (reviews.size() < cap && take(c.deck, false)) reviews.push_back({c.index, c.due, Kind::Review});
  }
  std::vector<DueCandidate>().swap(interday);
  std::vector<DueCandidate>().swap(due);
  // New cards deck by deck (Anki's default "Deck" gather order), each by position
  // and template, then sorted by template keeping that order (default "Template",
  // builder/sorting.rs).
  std::sort(fresh.begin(), fresh.end(), [&rank, &byPosition](const NewCandidate& a, const NewCandidate& b) {
    return rank[a.deck] != rank[b.deck] ? rank[a.deck] < rank[b.deck] : byPosition(a, b);
  });
  std::vector<NewCandidate> taken;
  taken.reserve(std::min(fresh.size(), cap));
  for (const NewCandidate& c : fresh) {
    if (taken.size() < cap && take(c.deck, true)) taken.push_back(c);
  }
  std::vector<NewCandidate>().swap(fresh);
  std::stable_sort(taken.begin(), taken.end(),
                   [](const NewCandidate& a, const NewCandidate& b) { return a.ord < b.ord; });
  news.reserve(taken.size());
  for (const NewCandidate& c : taken) news.push_back({c.index, c.due, Kind::New});
  // The main queue as the studied deck's options mix it (as Anki does).
  const anki::Preset& preset = store_.presetFor(store_.deck(deckIndex_));
  main_ = mixQueues(mixQueues(reviews, dayLearning, preset.interdayMix), news, preset.newMix);
  std::sort(learning_.begin(), learning_.end(), LearnOrder{});
  return true;
}

void AnkiReviewActivity::dropFromQueues(const uint32_t index) {
  for (auto* q : {&learning_, &main_}) {
    q->erase(std::remove_if(q->begin(), q->end(), [index](const Pending& p) { return p.index == index; }), q->end());
  }
}

// The queue the next card comes from at time `at` and its place there (nullptr:
// nothing left).
std::vector<AnkiReviewActivity::Pending>* AnkiReviewActivity::nextQueue(const int64_t at, size_t& pos) {
  // The first learning card due by `at` in queue order, as Anki's intraday_now_iter
  // filters it (the card just answered only when nothing else is due, however far
  // `at` looks ahead).
  for (pos = 0; pos < learning_.size(); pos++) {
    if (learning_[pos].due <= at && learning_[pos].index != current_) return &learning_;
  }
  pos = 0;
  if (!main_.empty()) return &main_;
  // Nothing else to study: a learning card comes now even if its step has time
  // left (Anki's answer uses the actual time, so the schedule stays exact). The
  // card just answered comes after the other learning cards.
  for (pos = 0; pos < learning_.size(); pos++) {
    if (learning_[pos].index != current_) return &learning_;
  }
  pos = 0;
  if (!learning_.empty()) return &learning_;
  return nullptr;
}

// Puts an entry taken by takeNext() back where it came from.
void AnkiReviewActivity::putBack(const Pending& p) {
  if (p.kind == Kind::Learning) {
    learning_.insert(std::lower_bound(learning_.begin(), learning_.end(), p, LearnOrder{}), p);
  } else {
    main_.insert(main_.begin(), p);
  }
}

bool AnkiReviewActivity::takeNext(uint32_t& index) {
  size_t pos = 0;
  std::vector<Pending>* q = nextQueue(pickAt_, pos);
  if (!q) return false;
  index = (*q)[pos].index;
  if (logTaken_) undo_.back().taken.push_back((*q)[pos]);
  q->erase(q->begin() + static_cast<std::ptrdiff_t>(pos));
  return true;
}

// Anki's "bury siblings": answering this card hides the rest of its note until tomorrow.
bool AnkiReviewActivity::buriesSiblings(const anki::CardRecord& rec) const {
  const anki::Preset& preset = store_.presetFor(store_.deck(rec.deck));
  const int8_t q = rec.card.queue;
  return (q == 0 && preset.buryNew) || (q == 2 && preset.buryReviews) || (q == 3 && preset.buryInterday);
}

bool AnkiReviewActivity::buried(const int64_t noteId) const {
  return std::find(buriedNotes_.begin(), buriedNotes_.end(), noteId) != buriedNotes_.end();
}

// Reads the next card while this one is studied, so answering shows it at once.
void AnkiReviewActivity::readAhead() {
  if (!onCard()) return;
  uint32_t index = NO_CARD;
  anki::CardRecord rec;
  if (practice_) {
    // Again or Good, the second card of the round comes next.
    if (practiceQueue_.size() < 2) return;
    index = practiceQueue_[1];
    if (!store_.readCard(index, rec)) return;  // read again when it is shown
  } else {
    size_t pos = 0;
    std::vector<Pending>* q = nextQueue(pickAt_, pos);
    if (!q) return;
    index = (*q)[pos].index;
    if (!store_.readCard(index, rec)) return;
    // A sibling this card buries (or one already buried) is left to showNext(),
    // which skips it as it always has.
    if (rec.card.queue != 1 && ((buriesSiblings(record_) && rec.noteId == record_.noteId) || buried(rec.noteId))) {
      return;
    }
  }
  std::string question, answer;
  if (!store_.readSides(rec, question, answer)) return;
  next_.index = index;
  next_.record = rec;
  next_.question = std::move(question);
  next_.answer = std::move(answer);
}

// Shows card `index` from its first screen or, with `resume` (Undo), from the
// screen it had when it was answered or deleted (`revealed`: its answer had been seen).
bool AnkiReviewActivity::showCard(const uint32_t index, const ScreenKey* resume, const bool revealed) {
  if (index == next_.index) {
    record_ = next_.record;
    questionHtml_ = std::move(next_.question);
    answerHtml_ = std::move(next_.answer);
  } else {
    if (!store_.readCard(index, record_)) {
      fail("Cannot read cards.bin");
      return false;
    }
    if (!store_.readSides(record_, questionHtml_, answerHtml_)) {
      fail("Cannot read text.bin");
      return false;
    }
  }
  next_.index = NO_CARD;
  if (record_.deck >= store_.decks().size()) {
    fail("cards.bin does not match export.json");
    return false;
  }
  current_ = index;
  subject_++;  // Again/Good for this card count once render() has put it on the panel
  form_ = Form::Unknown;
  answerOnlyHtml_.clear();
  answerOnlyRead_ = false;
  readAheadTried_ = false;
  if (!practice_) {
    const AkTiming t = store_.timingNow();
    if (ak_next_intervals(&record_.card, &store_.presetFor(store_.deck(record_.deck)).config, &t, intervals_) !=
        AK_OK) {
      std::fill(std::begin(intervals_), std::end(intervals_), 0);
    }
  }
  const bool back = resume && resume->card == index;
  revealed_ = back && revealed;
  goTo(back ? *resume : ScreenKey{index, Part::Question, 0, false});
  shownAtMs_ = millis();
  pickAt_ = store_.timingNow().now + std::min(lastTakenMs_, MAX_PICK_AHEAD_MS) / 1000;
  updateStatusCounts();
  return true;
}

void AnkiReviewActivity::updateStatusCounts() {
  // As Anki's study screen: learning = intraday steps due within the learn-ahead
  // time plus interday learning; reviews = the rest of the review queue; the card
  // on screen counts too. Computed here (loop task) so render() never walks the queues.
  const int64_t learnCutoff = store_.timingNow().now + store_.learnAheadSecs();
  size_t learning = 0;
  for (const Pending& p : learning_) learning += p.due < learnCutoff;
  size_t interday = 0, news = 0;
  for (const Pending& p : main_) {
    interday += p.kind == Kind::Interday;
    news += p.kind == Kind::New;
  }
  size_t shownNew = 0, shownLearning = 0, shownReview = 0;
  if (onCard()) {
    const int8_t q = record_.card.queue;
    shownNew = q == 0;
    shownLearning = q == 1 || q == 3;
    shownReview = q == 2;
  }
  statusNew_ = static_cast<uint32_t>(news + shownNew);
  statusLearning_ = static_cast<uint32_t>(learning + interday + shownLearning);
  statusReviews_ = static_cast<uint32_t>(main_.size() - interday - news + shownReview);
}

// The first card: after waking from sleep the one that was on screen, while it is
// still to study; then the queues' order.
void AnkiReviewActivity::showFirst() {
  const uint32_t card = resumeCard_;
  resumeCard_ = NO_CARD;
  if (practice_) {
    const auto it = std::find(practiceQueue_.begin(), practiceQueue_.end(), card);
    if (it != practiceQueue_.end()) std::rotate(practiceQueue_.begin(), it, it + 1);
  } else {
    for (auto* q : {&learning_, &main_}) {
      const auto it = std::find_if(q->begin(), q->end(), [card](const Pending& p) { return p.index == card; });
      if (it != q->end()) {
        q->erase(it);
        showCard(card);
        return;
      }
    }
  }
  showNext();
}

void AnkiReviewActivity::showNext() {
  if (practice_) {
    if (practiceQueue_.empty()) {
      endOn(Phase::PracticeDone);
      return;
    }
    showCard(practiceQueue_.front());
    return;
  }
  for (;;) {
    uint32_t index = 0;
    if (!takeNext(index)) {
      endOn(Phase::Finished);
      updateStatusCounts();
      return;
    }
    // The card just answered, back after Again: write it before reading it again.
    if (writesPending() && index == pending_.index && !flushWrites()) return;
    anki::CardRecord peek;
    if (index == next_.index) {
      peek = next_.record;
    } else if (!store_.readCard(index, peek)) {
      return fail("Cannot read cards.bin");
    }
    if (peek.card.queue != 1 && buried(peek.noteId)) continue;
    showCard(index);
    return;
  }
}

// ---- screens ---------------------------------------------------------------
// Every change to screens_, shown_ or phase_ runs under the render lock (loop()
// takes it for each action, onEnter() for the first card, onExit() runs under it),
// so render() never draws a page that is being freed.

namespace {
// A card side as plain paragraphs: no images, styles or tables. Used when the
// card's own layout fails, so the card can still be read.
std::string plainCardHtml(const std::string& html) {
  std::string out = "<p>";
  const size_t n = html.size();
  size_t i = 0;
  while (i < n) {
    if (html[i] != '<') {
      out += html[i++];
      continue;
    }
    const size_t end = html.find('>', i);
    if (end == std::string::npos) break;
    const bool closing = i + 1 < end && html[i + 1] == '/';
    std::string name;
    for (size_t j = i + 1 + (closing ? 1 : 0); j < end && std::isalnum(static_cast<unsigned char>(html[j])); j++) {
      name += static_cast<char>(std::tolower(static_cast<unsigned char>(html[j])));
    }
    i = end + 1;
    if (!closing && (name == "style" || name == "script")) {
      // The add-on writes neither; skip to the end of the next closing tag.
      const size_t close = html.find("</", i);
      const size_t gt = close == std::string::npos ? close : html.find('>', close);
      i = gt == std::string::npos ? n : gt + 1;
      continue;
    }
    const bool block = name == "br" || name == "p" || name == "div" || name == "li" || name == "tr" || name == "hr" ||
                       (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6');
    if (block) out += "</p><p>";
  }
  out += "</p>";
  return out;
}
}  // namespace

bool AnkiReviewActivity::layoutWindow(const std::string& html, CardPageWindow& window,
                                      std::vector<std::unique_ptr<Page>>& out) {
  out.clear();
  const auto& metrics = UITheme::getInstance().getMetrics();
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int width = renderer.getScreenWidth() - left - right - 2 * metrics.contentSidePadding;
  const int height =
      renderer.getScreenHeight() - top - (metrics.topPadding + metrics.headerHeight) -
      (touch_ ? bottom + TOUCH_BAR_HEIGHT + 12
              // the next-interval line above the hints
              : std::max(bottom, metrics.buttonHintsHeight) + renderer.getLineHeight(UI_10_FONT_ID, 1.0f) + 8) -
      2 * metrics.verticalSpacing;
  if (width <= 0 || height <= 0) return false;
  return buildCardHtmlWindow(renderer, html.empty() ? std::string("<p></p>") : html, static_cast<uint16_t>(width),
                             static_cast<uint16_t>(height), bodyFontId_, MEDIA_DIR, window, out);
}

// The text a screen is laid out from: the card on screen, or the next card's question.
const std::string* AnkiReviewActivity::htmlFor(const ScreenKey& key) {
  if (key.card == current_) {
    switch (key.part) {
      case Part::Question:
        return &questionHtml_;
      case Part::Whole:
        return &answerHtml_;
      case Part::AnswerOnly:
        if (!answerOnlyRead_) {
          answerOnlyRead_ = true;
          if (!store_.readAnswerOnly(record_, answerOnlyHtml_)) answerOnlyHtml_.clear();
        }
        return &answerOnlyHtml_;
    }
  }
  if (key.card == next_.index && key.card != NO_CARD && key.part == Part::Question) return &next_.question;
  return nullptr;
}

// A laid-out screen with this key. A "cannot be shown" slot is never found, so
// that screen is laid out again (memory may have come back).
AnkiReviewActivity::Screen* AnkiReviewActivity::findScreen(const ScreenKey& key) {
  for (Screen& s : screens_) {
    if (s.used() && s.page && s.key == key) return &s;
  }
  return nullptr;
}

AnkiReviewActivity::Screen* AnkiReviewActivity::lastQuestionScreen() {
  for (Screen& s : screens_) {
    if (s.used() && s.page && s.key.card == current_ && s.key.part == Part::Question && !s.more && !s.key.plain) {
      return &s;
    }
  }
  return nullptr;
}

// An empty slot, emptying one if need be: the oldest shown screen, then (none
// shown) a screen laid out ahead. Never the screen on the panel or `keep`.
AnkiReviewActivity::Screen* AnkiReviewActivity::freeSlot(const Screen* keep) {
  const Screen* onPanel = shownScreen();
  Screen* pick = nullptr;
  for (Screen& s : screens_) {
    if (&s == onPanel || &s == keep) continue;
    if (!s.used()) return &s;
    if (!pick || (s.shownAt && (!pick->shownAt || s.shownAt < pick->shownAt))) pick = &s;
  }
  if (pick) pick->reset();
  return pick;
}

// Lays out `count` screens of the part from key.page (LAST_PAGE: its last page)
// into free slots and returns the screen of key.page; null when nothing could be
// laid out (layout failed, or the part has no such page).
AnkiReviewActivity::Screen* AnkiReviewActivity::layoutScreens(const ScreenKey& key, const size_t count,
                                                              const Screen* keep) {
  const std::string* html = htmlFor(key);
  if (!html || count == 0) return nullptr;
  const std::string plain = key.plain ? plainCardHtml(*html) : std::string();
  CardPageWindow window;
  window.last = key.page == LAST_PAGE;
  window.first = window.last ? 0 : key.page;
  window.count = static_cast<uint16_t>(window.last ? 1 : std::min<size_t>(count, AHEAD_SCREENS));
  std::vector<std::unique_ptr<Page>> pages;
  if (!layoutWindow(key.plain ? plain : *html, window, pages)) return nullptr;
  Screen* first = nullptr;
  for (size_t i = 0; i < pages.size(); i++) {
    ScreenKey k = key;
    k.page = static_cast<uint16_t>(window.firstKept + i);
    Screen* s = findScreen(k);
    if (!s) {
      s = freeSlot(first ? first : keep);
      if (!s) break;
      s->key = k;
      s->page = std::move(pages[i]);
      s->more = i + 1 < pages.size() || window.more;
      s->shownAt = 0;
      // Not for the whole side's page laid out to find the answer side's form:
      // answerStart() reads them once it keeps that page.
      if (key.part != Part::Whole || form_ != Form::Unknown) loadPixels(*s);
    }
    if (!first) first = s;
  }
  return first;
}

// Reads the screen's images into PSRAM when their .pxc exists (the add-on writes
// it; else the first draw does, and the next look-ahead step reads it), so
// drawing them needs no SD read.
void AnkiReviewActivity::loadPixels(Screen& s) {
  // No PSRAM (X3, X4): images are drawn from the SD card as the reader does.
  if (!s.page || !anki::hasPsram()) return;
  for (const auto& element : s.page->elements) {
    if (element->getTag() != TAG_PageImage) continue;
    ImageBlock& image = static_cast<PageImage&>(*element).getImageBlock();
    if (!image.hasPixels()) image.loadPixels();
  }
}

void AnkiReviewActivity::dropScreens() {
  for (Screen& s : screens_) s.reset();
}

// The oldest screen shown before the one on the panel (null: none) and, in
// `count`, how many there are.
AnkiReviewActivity::Screen* AnkiReviewActivity::oldestHistory(size_t* count) {
  Screen* oldest = nullptr;
  size_t n = 0;
  for (size_t i = 0; i < screens_.size(); i++) {
    Screen& s = screens_[i];
    if (i == shown_ || !s.used() || !s.shownAt) continue;
    n++;
    if (!oldest || s.shownAt < oldest->shownAt) oldest = &s;
  }
  if (count) *count = n;
  return oldest;
}

// Keeps the newest HISTORY_SCREENS screens shown before the one on the panel.
void AnkiReviewActivity::trimHistory() {
  for (;;) {
    size_t count = 0;
    Screen* oldest = oldestHistory(&count);
    if (count <= HISTORY_SCREENS) return;
    oldest->reset();
  }
}

// Puts `target` on the panel: from its slot, or laid out now. A screen that
// cannot be laid out is tried again with every other slot emptied, then as plain
// text, and is shown as "cannot be shown" if that fails too; study goes on.
void AnkiReviewActivity::goTo(const ScreenKey target) {
  Screen* s = target.page == LAST_PAGE && target.part == Part::Question ? lastQuestionScreen() : findScreen(target);
  if (!s) s = layoutScreens(target, 1, shownScreen());
  if (!s) {
    dropScreens();
    s = layoutScreens(target, 1, nullptr);
    ScreenKey plain = target;
    plain.plain = true;
    if (!s) s = layoutScreens(plain, 1, nullptr);
    if (!s && plain.page != 0 && plain.page != LAST_PAGE) {
      plain.page = LAST_PAGE;  // the plain text has fewer pages
      s = layoutScreens(plain, 1, nullptr);
    }
    if (!s) {
      LOG_ERR("ANKI", "Card %u cannot be shown (free %u, block %u)", static_cast<unsigned>(target.card),
              static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
      s = freeSlot(nullptr);  // every slot was emptied above
      s->key = target;
      if (s->key.page == LAST_PAGE) s->key.page = 0;
    }
  }
  shown_ = static_cast<size_t>(s - screens_.data());
  s->shownAt = ++shownCount_;
  if (s->key.part != Part::Question) {
    revealed_ = true;
    form_ = s->key.part == Part::Whole ? Form::Whole : Form::AnswerOnly;
  }
  // Back on the question after the answer was seen, Again/Good still rate.
  phase_ = revealed_ ? Phase::Answer : Phase::Question;
  trimHistory();
}

// The first screen of the card's answer side. Its form (whole side, or the
// answer alone when the whole side needs more than a page) is found by laying
// out the whole side's first page; that page is kept when it is the screen.
AnkiReviewActivity::ScreenKey AnkiReviewActivity::answerStart() {
  for (const Screen& s : screens_) {
    if (s.used() && s.page && s.key.card == current_ && s.key.part != Part::Question && s.key.page == 0) return s.key;
  }
  const ScreenKey whole{current_, Part::Whole, 0, false};
  const ScreenKey only{current_, Part::AnswerOnly, 0, false};
  if (form_ != Form::Unknown) return form_ == Form::AnswerOnly ? only : whole;
  Screen* s = layoutScreens(whole, 1, shownScreen());
  if (!s) return whole;  // goTo() tries again and falls back
  if (s->more) {
    const std::string* html = htmlFor(only);
    if (html && !html->empty()) {
      s->reset();
      form_ = Form::AnswerOnly;
      return only;
    }
  }
  form_ = Form::Whole;
  loadPixels(*s);
  return whole;
}

void AnkiReviewActivity::reveal() { goTo(answerStart()); }

// The screen after `s` in the card's reading order.
bool AnkiReviewActivity::nextInCard(const Screen& s, ScreenKey& out) {
  if (s.key.card != current_) return false;
  if (s.more) {
    out = s.key;
    out.page++;
    return true;
  }
  if (s.key.part != Part::Question) return false;
  out = answerStart();
  return true;
}

// Enough internal RAM to lay out ahead, after dropping the oldest screens shown
// before if need be.
bool AnkiReviewActivity::aheadRoom() {
  while (ESP.getFreeHeap() < AHEAD_FREE_HEAP || ESP.getMaxAllocHeap() < AHEAD_MAX_ALLOC) {
    Screen* oldest = oldestHistory(nullptr);
    if (!oldest) return false;
    oldest->reset();
  }
  return true;
}

// One step of the work done while a screen is on the panel: lay out the next
// screens of the card (AHEAD_SCREENS - 1 at most), read the next card, lay out
// its first screen. Screens laid out ahead that are no longer wanted are
// dropped. False once everything is ready (or cannot be).
bool AnkiReviewActivity::fillAhead() {
  const Screen* onPanel = shownScreen();
  if (!onPanel) return false;
  loadPixels(screens_[shown_]);  // an image whose .pxc its first draw has just made
  if (!aheadRoom()) return false;
  std::array<const Screen*, AHEAD_SCREENS> wanted{};
  size_t n = 0;
  ScreenKey nextCard{NO_CARD, Part::Question, 0, false};
  if (next_.index != NO_CARD) nextCard.card = next_.index;
  const auto dropUnwanted = [&]() {
    for (Screen& s : screens_) {
      if (!s.used() || s.shownAt || &s == onPanel || s.key == nextCard) continue;
      if (std::find(wanted.begin(), wanted.begin() + n, &s) == wanted.begin() + n) s.reset();
    }
  };
  const Screen* s = onPanel;
  ScreenKey key;
  while (n + 1 < AHEAD_SCREENS && nextInCard(*s, key)) {
    Screen* found = findScreen(key);
    if (!found) {
      dropUnwanted();
      return aheadRoom() && layoutScreens(key, AHEAD_SCREENS - 1 - n, onPanel);
    }
    wanted[n++] = found;
    s = found;
  }
  if (!readAheadTried_) {
    readAheadTried_ = true;
    readAhead();
    return true;
  }
  if (next_.index != NO_CARD) {
    nextCard.card = next_.index;
    if (!findScreen(nextCard)) {
      dropUnwanted();
      return aheadRoom() && layoutScreens(nextCard, 1, onPanel);
    }
  }
  dropUnwanted();
  return false;
}

// ---- answering -------------------------------------------------------------

void AnkiReviewActivity::answer(const bool good) {
  const uint8_t rating = good ? RATING_GOOD : RATING_AGAIN;
  const AkTiming t = store_.timingNow();
  const int64_t answeredMs = store_.nowMs();
  const uint32_t takenMs = static_cast<uint32_t>(millis() - shownAtMs_);
  const size_t cardDeck = record_.deck;  // a subdeck when studying a parent deck
  const anki::Preset& preset = store_.presetFor(store_.deck(cardDeck));
  anki::CardRecord after = record_;
  after.mtime = static_cast<uint32_t>(answeredMs / 1000);  // as Anki stamps an answered card
  AkRevlog rl{};
  const int rc = ak_answer(&record_.card, &preset.config, &t, rating, answeredMs, takenMs, &after.card, &rl);
  if (rc != AK_OK) {
    LOG_ERR("ANKI", "answer failed: %d", rc);
    return fail(rc == AK_ERR_MISSING_MEMORY_STATE ? "Card has no FSRS memory state; export again" : "Scheduler error");
  }
  const int8_t q = record_.card.queue;
  UndoEntry u;  // seq and addedToPractice are set when the answer is written
  u.index = current_;
  u.deck = cardDeck;
  u.day = t.days_elapsed;
  u.before = record_;
  u.countedNew = q == 0;
  u.countedReview = q == 2 || q == 3;
  u.buried = buriesSiblings(record_);
  u.queueGen = queueGen_;
  setPending(PendingWrite::Kind::Answer, current_, after);
  pending_.rating = rating;
  pending_.answeredMs = answeredMs;
  pending_.takenMs = takenMs;
  pending_.rl = rl;
  pending_.t = t;
  pending_.mistake = !good;
  if (u.buried) buriedNotes_.push_back(record_.noteId);
  u.requeued = after.card.queue == 1 && after.card.due < t.next_day_at;
  if (u.requeued) {
    const Pending p{current_, after.card.due};
    learning_.insert(std::upper_bound(learning_.begin(), learning_.end(), p, LearnOrder{}), p);
  }
  pushUndo(std::move(u));
  lastTakenMs_ = takenMs;
  logTaken_ = true;  // what showNext() takes off the queues, for Undo
  moveOn();
  logTaken_ = false;
}

// Keeps the screen the card is on: Undo returns to it.
void AnkiReviewActivity::pushUndo(UndoEntry u) {
  if (const Screen* on = shownScreen()) u.screen = on->key;
  u.revealed = revealed_;
  if (undo_.size() >= UNDO_LIMIT) undo_.erase(undo_.begin());
  undo_.push_back(std::move(u));
}

// The write is done by flushWrites() once the screen it leads to is on the panel.
void AnkiReviewActivity::setPending(const PendingWrite::Kind kind, const uint32_t index, const anki::CardRecord& card) {
  pending_ = PendingWrite{};
  pending_.kind = kind;
  pending_.index = index;
  pending_.card = card;
}

void AnkiReviewActivity::moveOn() {
  showNext();
  // No next card: the end screen counts the practice cards, so write now.
  if (phase_ != Phase::Question) flushWrites();
}

// Writes the pending answer, deletion or undo (see PendingWrite).
bool AnkiReviewActivity::flushWrites() {
  using K = PendingWrite::Kind;
  if (!writesPending()) return true;
  const K kind = pending_.kind;
  pending_.kind = K::None;
  const PendingWrite& p = pending_;
  const auto setDeleted = [this](const std::vector<uint32_t>& cards, const bool deleted, size_t* done) {
    for (const uint32_t index : cards) {
      anki::CardRecord rec;
      if (!store_.readCard(index, rec)) return false;
      rec.flags = deleted ? (rec.flags | anki::FLAG_DELETED) : (rec.flags & ~anki::FLAG_DELETED);
      if (!store_.writeCard(index, rec)) return false;
      if (done) ++*done;
    }
    return true;
  };
  switch (kind) {
    case K::Answer: {
      // The log first: the PC merge trusts it, cards.bin is only the reader's copy.
      UndoEntry& u = undo_.back();
      if (!store_.appendAnswer(p.card, p.rating, p.answeredMs, p.takenMs, p.rl) || !store_.writeCard(p.index, p.card)) {
        undo_.pop_back();  // a failed write is not undoable
        break;
      }
      u.seq = store_.lastSeq();
      u.addedToPractice =
          store_.noteAnswer(u.deck, u.countedNew || u.countedReview, u.countedNew, p.mistake, u.index, p.t);
      return true;
    }
    case K::Delete: {
      // Hide the cards first, then log: the add-on deletes whatever the log says, so
      // a power cut in between must leave cards hidden here (until the next export)
      // rather than a note deleted in Anki that the reader still shows.
      UndoEntry& u = undo_.back();
      size_t hidden = 0;
      if (!setDeleted(u.deleted, true, &hidden) || !store_.appendDelete(p.card.noteId)) {
        u.deleted.resize(hidden);
        setDeleted(u.deleted, false, nullptr);
        undo_.pop_back();
        break;
      }
      u.seq = store_.lastSeq();
      // Out of the practice list (one state save); u.mistakes keeps those that were there.
      u.day = store_.removeMistakes(u.mistakes, store_.timingNow());
      return true;
    }
    case K::Undo: {
      const UndoEntry& u = p.undone;
      if (!store_.writeCard(p.index, p.card) || !store_.appendUndo(u.seq)) break;
      store_.takeBackAnswer(u.deck, u.countedNew || u.countedReview, u.countedNew, u.addedToPractice, u.index, u.day);
      pending_.undone = UndoEntry{};
      return true;
    }
    case K::UndoDelete: {
      // The U line first: a power cut before the cards are written leaves them
      // hidden here until the next export, and the note kept in Anki.
      const UndoEntry& u = p.undone;
      if (!store_.appendUndo(u.seq) || !setDeleted(u.deleted, false, nullptr)) break;
      // Back into the practice list, unless the day has changed since the deletion.
      store_.restoreMistakes(u.mistakes, u.day, store_.timingNow());
      pending_.undone = UndoEntry{};
      return true;
    }
    case K::Practiced:
      store_.setPracticed(p.card.deck, p.index, p.done, store_.timingNow());
      return true;
    case K::None:
      return true;
  }
  fail("Cannot write to the SD card");
  return false;
}

void AnkiReviewActivity::answerPractice(const bool good) {
  // Practice never touches the schedule: Again sends the card to the back of
  // the round (it comes straight back when it is the last one), Good drops it
  // and is saved as practiced, so the round goes on without it after leaving.
  if (practiceQueue_.empty()) return;
  const uint32_t index = practiceQueue_.front();
  UndoEntry u;
  u.index = index;
  u.deck = record_.deck;
  u.before = record_;
  u.good = good;
  pushUndo(std::move(u));
  practiceQueue_.erase(practiceQueue_.begin());
  if (good) {
    setPending(PendingWrite::Kind::Practiced, index, record_);
    pending_.done = true;
  } else {
    practiceQueue_.push_back(index);
  }
  moveOn();
}

void AnkiReviewActivity::startPractice() {
  const AkTiming t = store_.timingNow();
  const std::vector<size_t> tree = store_.subtree(deckIndex_);
  const auto gather = [&](const bool skipPracticed) {
    practiceQueue_.clear();
    for (const size_t d : tree) {
      const auto& done = store_.deck(d).practiced;
      for (const uint32_t index : store_.mistakes(d, t)) {
        if (!skipPracticed || std::find(done.begin(), done.end(), index) == done.end()) {
          practiceQueue_.push_back(index);
        }
      }
    }
    // A deleted card left in the list (power cut while deleting) is not practised.
    practiceQueue_.erase(std::remove_if(practiceQueue_.begin(), practiceQueue_.end(),
                                        [this](const uint32_t index) {
                                          anki::CardRecord rec;
                                          return store_.readCard(index, rec) && (rec.flags & anki::FLAG_DELETED);
                                        }),
                         practiceQueue_.end());
  };
  // The round goes on without the cards already practiced; with none left it starts over.
  gather(true);
  if (practiceQueue_.empty()) {
    store_.clearPracticed(deckIndex_);
    gather(false);
  }
  if (practiceQueue_.empty()) return;
  if (anki::Store::practiceShuffle()) {
    for (size_t i = practiceQueue_.size(); i > 1; i--) {
      std::swap(practiceQueue_[i - 1], practiceQueue_[esp_random() % i]);
    }
  }
  practice_ = true;
  undo_.clear();
  next_.index = NO_CARD;
  showFirst();
}

void AnkiReviewActivity::toggleFlag() {
  const bool marked = (record_.flags & anki::FLAG_MARKED) == 0;
  anki::CardRecord rec;
  // Re-read so only the flag changes, whatever was answered meanwhile.
  if (!store_.readCard(current_, rec)) return fail("Cannot read cards.bin");
  rec.flags = marked ? (rec.flags | anki::FLAG_MARKED) : (rec.flags & ~anki::FLAG_MARKED);
  if (!store_.appendFlag(rec.card.id, marked) || !store_.writeCard(current_, rec)) {
    return fail("Cannot write to the SD card");
  }
  record_.flags = rec.flags;
}

// Anki's "Delete Note" while studying: the note and all its cards. No confirmation:
// Undo brings it back. The log line tells the add-on to delete the note in Anki.
void AnkiReviewActivity::deleteNote() {
  if (practice_ || !onCard()) return;
  UndoEntry u;
  u.deletion = true;
  u.index = current_;
  u.deck = record_.deck;
  // Anki rebuilds its queues after a deletion: the rest is mixed afresh. The same
  // pass over cards.bin finds the note's cards and leaves them out.
  const anki::CardRecord shown = record_;
  const uint32_t shownIndex = current_;  // buildQueue() clears current_
  std::vector<uint32_t> cards;
  if (!buildQueue(shown.noteId, &cards)) return;
  if (cards.empty()) return fail("Cannot read cards.bin");
  for (const uint32_t index : cards) {
    anki::CardRecord rec;
    if (!store_.readCard(index, rec) || rec.deck >= store_.decks().size()) return fail("Cannot read cards.bin");
    u.deleted.push_back(index);
    u.mistakes.push_back({rec.deck, index});
  }
  pushUndo(std::move(u));
  setPending(PendingWrite::Kind::Delete, shownIndex, shown);
  moveOn();
}

// The card goes back on the panel first, as it was before the answer or deletion
// (cards.bin still says otherwise); flushWrites() writes the undo once it is shown
// (an answer's undo that builds the queues again: first).
void AnkiReviewActivity::undo() {
  if (!canUndo()) return;
  UndoEntry u = std::move(undo_.back());
  undo_.pop_back();
  const uint32_t index = u.index;
  const ScreenKey screen = u.screen;
  const bool revealed = u.revealed;
  const bool deletion = u.deletion;
  if (practice_) {
    // The card comes back to the front of the round (from its back after Again);
    // a Good is no longer practiced.
    if (u.good) {
      setPending(PendingWrite::Kind::Practiced, index, u.before);
    } else if (!practiceQueue_.empty() && practiceQueue_.back() == index) {
      practiceQueue_.pop_back();
    }
    practiceQueue_.insert(practiceQueue_.begin(), index);
    showCard(index, &screen, revealed);
    return;
  }
  anki::CardRecord rec;
  if (!store_.readCard(index, rec)) return fail("Cannot read cards.bin");
  if (deletion) {
    rec.flags &= ~anki::FLAG_DELETED;
  } else {
    // Keep the flag as it is now: a later toggle is already logged on its own.
    const uint16_t flags = rec.flags;
    rec = u.before;
    rec.flags = flags;
    if (u.buried && !buriedNotes_.empty() && buriedNotes_.back() == u.before.noteId) buriedNotes_.pop_back();
  }
  // Anki rebuilds the queues after undoing a deletion, and here also when they
  // were rebuilt since the answer (a deletion or its undo).
  const bool rebuild = deletion || u.queueGen != queueGen_;
  if (!rebuild) {
    // As Anki (rslib/src/scheduler/queue/undo.rs): the queues as they were before
    // the answer, so the rest keeps its order. What showNext() took goes back
    // (newest first), then the card requeued by the answer comes out.
    for (auto it = u.taken.rbegin(); it != u.taken.rend(); ++it) putBack(*it);
    if (u.requeued) {
      const auto it =
          std::find_if(learning_.begin(), learning_.end(), [index](const Pending& p) { return p.index == index; });
      if (it != learning_.end()) learning_.erase(it);
    }
  }
  setPending(deletion ? PendingWrite::Kind::UndoDelete : PendingWrite::Kind::Undo, index, rec);
  pending_.undone = std::move(u);
  if (rebuild) {
    // A deletion's cards count as shown again before they are written; an
    // answer's undo is written first (the queues follow today's counts).
    if (!deletion && !flushWrites()) return;
    if (!buildQueue(0, nullptr, deletion ? &pending_.undone.deleted : nullptr)) return;
    dropFromQueues(index);
  }
  if (next_.index != index && !store_.readSides(rec, next_.question, next_.answer)) {
    return fail("Cannot read text.bin");
  }
  next_.index = index;
  next_.record = rec;
  // Back to the screen the card had when it was answered or deleted.
  showCard(index, &screen, revealed);
}

void AnkiReviewActivity::leave() {
  anki::Store::setResumePoint({});  // left on purpose: waking shows the deck list
  finish();
}

void AnkiReviewActivity::fail(const char* message) {
  error_ = message;
  endOn(Phase::Error);
  dropScreens();
}

// ---- input -----------------------------------------------------------------

AnkiReviewActivity::Action AnkiReviewActivity::readAction() {
  using B = MappedInputManager::Button;
  if (touch_) {
    // Touch boards (X4 Pro): the two side keys answer, the bar below is tapped,
    // a swipe turns the page and the back gesture opens the menu.
    if (mappedInput.wasReleased(B::Up)) return Action::Again;
    if (mappedInput.wasReleased(B::Down)) return Action::Good;
    // The header arrow leaves the deck; the edge swipe opens the menu.
    if (mappedInput.wasHeaderBackTapped()) return Action::Leave;
    if (mappedInput.wasBackGesture()) return Action::Menu;
    const auto swipe = mappedInput.wasSwipe();
    if (onCard() && swipe == MappedInputManager::SwipeDir::Up) return Action::NextPage;
    if (onCard() && swipe == MappedInputManager::SwipeDir::Down) return Action::PrevPage;
    const TouchBar bar = touchBar();
    int col = -1;
    if (mappedInput.colTouch(col, bar.x, bar.step, 4, bar.y, bar.y + bar.h, bar.w) ==
        MappedInputManager::RowTouch::Tap) {
      constexpr Action cols[4] = {Action::Menu, Action::Undo, Action::Again, Action::Good};
      touchBarMenuTap_ = true;  // the Menu box always opens the menu
      return cols[col & 3];
    }
    // A tap on the question shows the answer; on the answer it does nothing,
    // so a stray touch never rates a card.
    int x = 0, y = 0;
    if (phase_ == Phase::Question && mappedInput.wasScreenTapped(x, y) && y >= cardTop() && y < bar.y) {
      return Action::Reveal;
    }
    return Action::None;
  }
  Action page = Action::None;
  if (onCard()) {
    buttonNavigator_.onPressAndContinuous({B::Down}, [&page] { page = Action::NextPage; });
    buttonNavigator_.onPressAndContinuous({B::Up}, [&page] { page = Action::PrevPage; });
  }
  if (page != Action::None) return page;
  if (mappedInput.wasReleased(B::Back)) return Action::Menu;
  if (mappedInput.wasReleased(B::Confirm)) return Action::Undo;
  if (mappedInput.wasReleased(B::Left)) return Action::Again;
  if (mappedInput.wasReleased(B::Right)) return Action::Good;
  return Action::None;
}

AnkiReviewActivity::TouchBar AnkiReviewActivity::touchBar() const {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  constexpr int pad = 12;
  constexpr int gap = 8;
  TouchBar b;
  b.h = TOUCH_BAR_HEIGHT;
  b.y = renderer.getScreenHeight() - bottom - b.h - 6;
  b.x = left + pad;
  const int width = renderer.getScreenWidth() - left - right - 2 * pad;
  b.step = (width + gap) / 4;
  b.w = b.step - gap;
  return b;
}

void AnkiReviewActivity::loop() {
  // The screen the last answer, deletion or undo leads to is on the panel: now write it.
  if (writesPending() && screenShown()) {
    RenderLock lock(RenderLock::Mode::Try);           // busy drawing: next pass, or before the next action
    if (lock.ownsLock() && !flushWrites()) redraw();  // show the write error
  }
  // A press is not held back while a screen is drawn: it waits for the lock and
  // acts then. Only presses on a card, end screen or menu not yet on the panel
  // when read are dropped (subjectOnPanel(), taken before the wait): Again/Good/
  // reveal there, and anything on an unseen menu.
  if (menuOpen_) {
    const bool menuSeen = subjectOnPanel();
    RenderLock lock;  // a menu choice changes the screens
    if (menuSeen) handleMenu();
    return;
  }
  touchBarMenuTap_ = false;
  const Action action = readAction();
  if (action == Action::None) {
    // Look-ahead, one step per pass so buttons stay responsive.
    if (filledFor_ != screen_ && screenShown() && !writesPending()) {  // reads the deck as written
      RenderLock lock(RenderLock::Mode::Try);                          // never while the screen is being drawn
      if (lock.ownsLock() && !fillAhead()) filledFor_ = screen_;
    }
    return;
  }
  const bool seen = subjectOnPanel();
  if (!seen && (action == Action::Again || action == Action::Good || action == Action::Reveal)) return;
  // The screens change below: wait until render() has finished drawing them.
  RenderLock lock;
  // Every action (the menu too) sees the last answer, deletion or undo written.
  if (!flushWrites()) {
    redraw();
    return;
  }
  switch (action) {
    case Action::Menu:
      if (!onCard() && !touchBarMenuTap_ && seen) {
        leave();  // Back / back gesture on an end screen leaves at once (on one not yet seen: the menu)
        return;
      }
      menuOpen_ = true;
      subject_++;  // a choice counts once the menu is on the panel
      menuSel_ = 0;
      break;
    case Action::Leave:
      leave();
      return;
    case Action::Undo:
      if (!canUndo()) return;
      undo();
      break;
    case Action::Reveal:
      if (phase_ != Phase::Question) return;
      reveal();
      break;
    case Action::NextPage: {
      const Screen* on = shownScreen();
      if (!on) return;
      ScreenKey next = on->key;
      if (on->more) {
        next.page++;
      } else if (on->key.part == Part::Question && revealed_) {
        next = answerStart();
      } else {
        return;  // the end of the card (the answer comes with Again/Good until revealed)
      }
      goTo(next);
      break;
    }
    case Action::PrevPage: {
      const Screen* on = shownScreen();
      if (!on) return;
      ScreenKey prev = on->key;
      if (prev.page > 0) {
        prev.page--;
      } else if (prev.part == Part::AnswerOnly) {
        prev = ScreenKey{current_, Part::Question, LAST_PAGE, false};  // back past the answer: the question's end
      } else {
        return;
      }
      goTo(prev);
      break;
    }
    case Action::Again:
    case Action::Good:
      if (!canRate()) return;
      if (phase_ == Phase::Question) {
        reveal();
      } else if (phase_ == Phase::Answer) {
        if (practice_) {
          answerPractice(action == Action::Good);
        } else {
          answer(action == Action::Good);
        }
      } else if (action == Action::Good) {
        leave();  // practice round finished: Good goes back to the deck list
        return;
      } else {
        startPractice();  // Again: the round once more
      }
      break;
    case Action::None:
      return;
  }
  redraw();
}

size_t AnkiReviewActivity::menuItems(MenuItem* out) const {
  size_t n = 0;
  out[n++] = MenuItem::Continue;
  if (onCard()) {
    out[n++] = MenuItem::Flag;
    // Not while practising: practice leaves the collection as it is.
    if (!practice_) out[n++] = MenuItem::Delete;
  }
  if (canUndo()) out[n++] = MenuItem::Undo;
  out[n++] = MenuItem::Leave;
  return n;
}

void AnkiReviewActivity::handleMenu() {
  using B = MappedInputManager::Button;
  MenuItem items[MAX_MENU_ITEMS];
  const size_t n = menuItems(items);
  if (touch_) {
    // Tap a row to choose it; a tap elsewhere or the back gesture closes.
    int row = -1;
    const MenuRect m = menuRect();
    const auto t = mappedInput.rowTouch(row, m.y + MENU_PAD, m.rowH, static_cast<int>(n), m.x, m.x + m.w);
    if (t == MappedInputManager::RowTouch::Down) {
      if (menuSel_ != static_cast<size_t>(row)) {  // repaint only when the highlight moves
        menuSel_ = static_cast<size_t>(row);
        requestUpdate();  // the finger's feedback, not a new screen: the tap that follows counts
      }
      return;
    }
    int x = 0, y = 0;
    if (t == MappedInputManager::RowTouch::Tap) {
      menuSel_ = static_cast<size_t>(row);
      return chooseMenuItem(items[std::min(menuSel_, n - 1)]);
    }
    if (mappedInput.wasBackGesture() || mappedInput.wasScreenTapped(x, y)) {
      menuOpen_ = false;
      redraw();
      return;
    }
  }
  if (mappedInput.wasReleased(B::Back)) {
    menuOpen_ = false;
  } else if (mappedInput.wasReleased(B::Up) || mappedInput.wasReleased(B::Left)) {
    menuSel_ = (menuSel_ + n - 1) % n;
  } else if (mappedInput.wasReleased(B::Down) || mappedInput.wasReleased(B::Right)) {
    menuSel_ = (menuSel_ + 1) % n;
  } else if (mappedInput.wasReleased(B::Confirm)) {
    return chooseMenuItem(items[std::min(menuSel_, n - 1)]);
  } else {
    return;
  }
  redraw();
}

void AnkiReviewActivity::chooseMenuItem(const MenuItem item) {
  menuOpen_ = false;
  switch (item) {
    case MenuItem::Continue:
      break;
    case MenuItem::Flag:
      toggleFlag();
      break;
    case MenuItem::Delete:
      deleteNote();
      break;
    case MenuItem::Undo:
      undo();
      break;
    case MenuItem::Leave:
      leave();
      return;
  }
  redraw();
}

void AnkiReviewActivity::drawTouchBar(const char* const labels[4], const char* const notes[4]) {
  const TouchBar b = touchBar();
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID, 1.0f);
  const int noteH = renderer.getLineHeight(UI_10_FONT_ID, 1.0f);
  for (int i = 0; i < 4; i++) {
    if (!labels[i] || !labels[i][0]) continue;
    const int x = b.x + i * b.step;
    renderer.drawRoundedRect(x, b.y, b.w, b.h, 2, 8, true);
    const bool note = notes[i] && notes[i][0];
    const int textTop = b.y + (b.h - lineH - (note ? noteH : 0)) / 2;
    const int lw = renderer.getTextWidth(UI_12_FONT_ID, labels[i]);
    renderer.drawText(UI_12_FONT_ID, x + (b.w - lw) / 2, textTop, labels[i], true);
    if (note) {
      const int nw = renderer.getTextWidth(UI_10_FONT_ID, notes[i]);
      renderer.drawText(UI_10_FONT_ID, x + (b.w - nw) / 2, textTop + lineH, notes[i], true);
    }
  }
}

AnkiReviewActivity::MenuRect AnkiReviewActivity::menuRect() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int contentWidth = renderer.getScreenWidth() - left - right;
  MenuItem items[MAX_MENU_ITEMS];
  MenuRect m;
  const int textRow = renderer.getLineHeight(UI_12_FONT_ID, 1.0f) + 20;
  m.rowH = touch_ ? std::max(textRow, 60) : textRow;  // finger-sized rows on touch boards
  m.w = std::min(contentWidth - 2 * metrics.contentSidePadding, 360);
  m.h = static_cast<int>(menuItems(items)) * m.rowH + 2 * MENU_PAD;
  m.x = left + (contentWidth - m.w) / 2;
  m.y = top + (renderer.getScreenHeight() - top - bottom - m.h) / 2;
  return m;
}

int AnkiReviewActivity::cardTop() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  return top + metrics.topPadding + metrics.headerHeight;
}

void AnkiReviewActivity::drawMenu() {
  MenuItem items[MAX_MENU_ITEMS];
  const size_t n = menuItems(items);
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID, 1.0f);
  const MenuRect m = menuRect();
  constexpr int pad = MENU_PAD;
  renderer.fillRect(m.x, m.y, m.w, m.h, false);
  renderer.drawRect(m.x, m.y, m.w, m.h, 2, true);
  for (size_t i = 0; i < n; i++) {
    const char* label = "";
    switch (items[i]) {
      case MenuItem::Continue:
        label = "Continue";
        break;
      case MenuItem::Flag:
        label = (record_.flags & anki::FLAG_MARKED) ? "Remove flag" : "Flag this card";
        break;
      case MenuItem::Delete:
        label = "Delete note";
        break;
      case MenuItem::Undo:
        label = "Undo";
        break;
      case MenuItem::Leave:
        label = "Leave deck";
        break;
    }
    const int rowY = m.y + pad + static_cast<int>(i) * m.rowH;
    const bool sel = i == std::min(menuSel_, n - 1);
    if (sel) renderer.fillRect(m.x + pad, rowY, m.w - 2 * pad, m.rowH, true);
    renderer.drawText(UI_12_FONT_ID, m.x + 2 * pad, rowY + (m.rowH - lineH) / 2, label, !sel);
  }
}

// ---- drawing ---------------------------------------------------------------

namespace {
void drawFlag(const GfxRenderer& r, const int x, const int y, const int h) {
  // A small pennant: pole and filled triangle.
  r.fillRect(x, y, 2, h, true);
  const int xs[] = {x + 2, x + 2 + h * 3 / 4, x + 2};
  const int ys[] = {y, y + h / 4, y + h / 2};
  r.fillPolygon(xs, ys, 3, true);
}
}  // namespace

void AnkiReviewActivity::render(RenderLock&&) {
  const uint32_t screen = screen_;
  const uint32_t subject = subject_;
  const auto shown = [&]() {
    renderer.displayBuffer();
    drawnScreen_ = screen;
    drawnSubject_ = subject;
  };
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int contentWidth = renderer.getScreenWidth() - left - right;

  char status[48];
  if (practice_) {
    // Cards still in this practice round.
    snprintf(status, sizeof(status), "%u left", static_cast<unsigned>(practiceQueue_.size()));
  } else {
    snprintf(status, sizeof(status), "%u %u %u", static_cast<unsigned>(statusNew_),
             static_cast<unsigned>(statusLearning_), static_cast<unsigned>(statusReviews_));
  }
  char header[64];
  const Screen* on = shownScreen();
  if (on && (on->key.page > 0 || on->more)) {
    // Page number, "+" while more follows (the part's length is never counted).
    snprintf(header, sizeof(header), "%s  %u%s", status, static_cast<unsigned>(on->key.page) + 1, on->more ? "+" : "");
  } else {
    snprintf(header, sizeof(header), "%s", status);
  }
  const int headerY = top + metrics.topPadding;
  GUI.drawHeader(renderer, Rect{left, headerY, contentWidth, metrics.headerHeight},
                 deckIndex_ == anki::Store::ALL_DECKS ? "All decks" : store_.deck(deckIndex_).name.c_str(), header);
  if (onCard() && (record_.flags & anki::FLAG_MARKED)) {
    // In the right margin, clear of the card text.
    drawFlag(renderer, left + contentWidth - metrics.contentSidePadding + 2, headerY + metrics.headerHeight + 6, 20);
  }

  const int x = left + metrics.contentSidePadding;
  const int y = top + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const char* msg1 = "";
  const char* msg2 = "";
  char buf[96];
  const size_t mistakes = mistakeCount();
  switch (phase_) {
    case Phase::Question:
    case Phase::Answer:
      if (on && on->page) {
        auto* fcm = renderer.getFontCacheManager();
        auto scope = fcm->createPrewarmScope();
        on->page->render(renderer, bodyFontId_, x, y);  // scan pass: records codepoints
        scope.endScanAndPrewarm();
        // Cards draw in one B/W pass: without dithering every gray pixel of an
        // image would turn black (as the reader's "Black & White" images).
        renderer.setDitherImagesInBw(true);
        // As the reader does per page: failures are retried on the next draw, and
        // the shared one-image slot lives for one render (kept, it would hold this
        // image and stop the next from using it).
        ImageBlock::clearRenderFailures();
        on->page->render(renderer, bodyFontId_, x, y);
        ImageBlock::releaseRenderCache();
        renderer.setDitherImagesInBw(false);
      } else if (on) {
        msg1 = "This card cannot be shown.";
        msg2 = "Again, Good and the menu still work.";
      }
      break;
    case Phase::Finished:
      msg1 = "Done for now.";
      if (mistakes) {
        snprintf(buf, sizeof(buf), "Practice %u new and missed cards from the deck list.", unsigned(mistakes));
        msg2 = buf;
      }
      break;
    case Phase::PracticeDone:
      msg1 = mistakes ? "Practice round finished." : "No new cards or mistakes today.";
      if (mistakes) {
        snprintf(buf, sizeof(buf), "Again: practice all %u again. Exit: decks.", unsigned(mistakes));
        msg2 = buf;
      }
      break;
    case Phase::Error:
      msg1 = error_;
      break;
  }
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID, 1.0f);
  const int textW = contentWidth - 2 * metrics.contentSidePadding;
  int textY = y + metrics.verticalSpacing;
  for (const char* msg : {msg1, msg2}) {
    if (!msg[0]) continue;
    for (const auto& line : renderer.wrappedText(UI_12_FONT_ID, msg, textW, 4)) {
      renderer.drawText(UI_12_FONT_ID, x, textY, line.c_str(), true);
      textY += lineH;
    }
    textY += lineH;
  }

  const bool canRate = onCard() || (phase_ == Phase::PracticeDone && mistakes > 0);
  const char* goodLabel = phase_ == Phase::PracticeDone ? "Exit" : "Good";  // practice over: Good leaves
  if (touch_ && !menuOpen_) {
    // Touch boards: own buttons, next intervals on a second line inside.
    char again[12] = "", good[12] = "";
    if (onCard() && !practice_) {
      anki::formatInterval(intervals_[0], again, sizeof(again));
      anki::formatInterval(intervals_[2], good, sizeof(good));
    }
    const char* labels[4] = {"Menu", canUndo() ? "Undo" : "", canRate ? "Again" : "", canRate ? goodLabel : ""};
    const char* notes[4] = {"", "", again, good};
    drawTouchBar(labels, notes);
    shown();
    return;
  }
  if (onCard() && !practice_ && !menuOpen_) {
    // Next intervals sit centred above the Again/Good hints (each theme knows
    // where it draws them); inside the hint box "Good 10m" would wrap.
    const auto orientation = renderer.getOrientation();
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
    const auto labels = mappedInput.mapLabels("Menu", canUndo() ? "Undo" : "", "Again", "Good");
    const char* hintLabels[4] = {labels.btn1, labels.btn2, labels.btn3, labels.btn4};
    const int textY =
        renderer.getScreenHeight() - metrics.buttonHintsHeight - renderer.getLineHeight(UI_10_FONT_ID, 1.0f) - 4;
    for (int i = 0; i < 4; i++) {
      const bool isAgain = hintLabels[i] && strcmp(hintLabels[i], "Again") == 0;
      const bool isGood = hintLabels[i] && strcmp(hintLabels[i], "Good") == 0;
      if (!isAgain && !isGood) continue;
      char iv[12];
      anki::formatInterval(isAgain ? intervals_[0] : intervals_[2], iv, sizeof(iv));
      const int w = renderer.getTextWidth(UI_10_FONT_ID, iv);
      renderer.drawText(UI_10_FONT_ID, GUI.buttonHintCenterX(renderer, i, hintLabels[i]) - w / 2, textY, iv, true);
    }
    renderer.setOrientation(orientation);
  }
  if (menuOpen_) {
    drawMenu();
    if (!touch_) {
      const auto labels = mappedInput.mapLabels("Close", "Select", "Up", "Down");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    }
    shown();
    return;
  }
  const auto labels =
      mappedInput.mapLabels("Menu", canUndo() ? "Undo" : "", canRate ? "Again" : "", canRate ? goodLabel : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  shown();
}
