#include "AnkiStore.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "CrossPointState.h"
#include "util/DictHtmlPages.h"

namespace anki {

bool hasPsram() { return HalMemory::getPsramHeap().totalBytes > 0; }

bool canAllocate(const size_t bytes) {
  return hasPsram() || bytes + CARD_LAYOUT_MIN_MAX_ALLOC <= HalMemory::getInternalHeap().largestBlockBytes;
}

void ensureLauncher() {
  if (Storage.exists(LAUNCHER_PATH)) return;
  HalFile f = Storage.open(LAUNCHER_PATH, O_WRONLY | O_CREAT | O_TRUNC);
  if (!f) return;
  f.write(reinterpret_cast<const uint8_t*>("X3Anki\n"), 7);
  f.close();
}

void returnToDecksAfterRestart() {
  ensureLauncher();
  APP_STATE.openEpubPath = LAUNCHER_PATH;
  APP_STATE.saveToFile();
}

namespace {

constexpr const char* EXPORT_PATH = "/anki/export.json";
constexpr const char* CARDS_PATH = "/anki/cards.bin";
constexpr const char* TEXT_PATH = "/anki/text.bin";
constexpr const char* LOG_PATH = "/anki/reviews.log";
constexpr const char* STATE_PATH = "/anki/state.json";
constexpr const char* STATE_TMP_PATH = "/anki/state.json.tmp";
constexpr const char* SETTINGS_PATH = "/.crosspoint/anki.json";
constexpr size_t MAX_EXPORT_JSON = 96 * 1024;
constexpr size_t MAX_STATE_JSON = 32 * 1024;
constexpr size_t MAX_SIDE_BYTES = 48 * 1024;
constexpr uint8_t DEFAULT_CARD_FONT_PT = 18;

template <size_t N>
uint8_t readFloats(JsonArrayConst arr, float (&out)[N]) {
  uint8_t n = 0;
  for (JsonVariantConst v : arr) {
    if (n >= N) break;
    out[n++] = v.as<float>();
  }
  return n;
}

bool parsePreset(JsonObjectConst o, Preset& p) {
  AkConfig& c = p.config;
  c.n_learn_steps = readFloats(o["learn"].as<JsonArrayConst>(), c.learn_steps);
  c.n_relearn_steps = readFloats(o["relearn"].as<JsonArrayConst>(), c.relearn_steps);
  c.n_fsrs_params = readFloats(o["fsrs_params"].as<JsonArrayConst>(), c.fsrs_params);
  c.fsrs_enabled = o["fsrs"] | false;
  c.fsrs_short_term_with_steps = o["short_term_with_steps"] | false;
  c.leech_suspend = o["leech_suspend"] | false;
  c.graduating_interval_good = o["grad_good"] | 1u;
  c.graduating_interval_easy = o["grad_easy"] | 4u;
  c.maximum_review_interval = o["max_ivl"] | 36500u;
  c.leech_threshold = o["leech_threshold"] | 8u;
  c.minimum_lapse_interval = o["min_lapse_ivl"] | 1u;
  c.cap_answer_time_to_secs = o["cap_secs"] | 60u;
  c.initial_ease = o["initial_ease"] | 2.5f;
  c.hard_multiplier = o["hard_mult"] | 1.2f;
  c.easy_multiplier = o["easy_mult"] | 1.3f;
  c.interval_multiplier = o["ivl_mult"] | 1.0f;
  c.lapse_multiplier = o["lapse_mult"] | 0.0f;
  c.desired_retention = o["desired_retention"] | 0.9f;
  p.newPerDay = o["new_per_day"] | 20;
  p.reviewsPerDay = o["rev_per_day"] | 200;
  p.buryNew = o["bury_new"] | false;
  p.buryReviews = o["bury_rev"] | false;
  p.buryInterday = o["bury_interday"] | false;
  const auto mix = [](const unsigned v) { return v <= 2 ? static_cast<ReviewMix>(v) : ReviewMix::Mix; };
  p.newMix = mix(o["new_mix"] | 0u);
  p.interdayMix = mix(o["interday_mix"] | 0u);
  return c.n_fsrs_params == 0 || c.n_fsrs_params == 17 || c.n_fsrs_params == 19 || c.n_fsrs_params == 21;
}

void readIndices(JsonArrayConst arr, std::vector<uint32_t>& out) {
  out.clear();
  for (JsonVariantConst v : arr) out.push_back(v.as<uint32_t>());
}

// "Name" itself or one of its subdecks ("Name::...").
bool isUnder(const std::string& name, const std::string& root) {
  return name == root || (name.size() > root.size() + 2 && name.compare(0, root.size(), root) == 0 &&
                          name.compare(root.size(), 2, "::") == 0);
}

// One reviews.log line of an export: "<kind>,<export id>,<seq>[,<id>,...]". For A and F
// lines `id` is the card id, for D the note id, for X the deck index; a U line's seq is
// the one it cancels.
struct LogLine {
  char kind = 0;
  uint32_t seq = 0;
  int64_t id = 0;
};

bool parseLogLine(const char* line, const std::string& exportId, LogLine& out) {
  if (!line[0] || line[1] != ',' || strncmp(line + 2, exportId.c_str(), exportId.size()) != 0 ||
      line[2 + exportId.size()] != ',') {
    return false;
  }
  char* end = nullptr;
  out.kind = line[0];
  out.seq = strtoul(line + 3 + exportId.size(), &end, 10);
  out.id = *end == ',' ? strtoll(end + 1, nullptr, 10) : 0;
  return true;
}

// Calls visit(line) for each line of the file (lines cut to 95 characters: the
// fields read here all come first). False when the file cannot be opened.
template <typename Visit>
bool forEachLogLine(const char* path, Visit&& visit) {
  HalFile f;
  if (!Storage.openFileForRead("ANKI", path, f)) return false;
  char buf[256];
  char line[96];
  size_t len = 0;
  int n;
  while ((n = f.read(buf, sizeof(buf))) > 0) {
    for (int i = 0; i < n; i++) {
      if (buf[i] == '\n') {
        line[len] = '\0';
        visit(static_cast<const char*>(line));
        len = 0;
      } else if (len < sizeof(line) - 1) {
        line[len++] = buf[i];
      }
    }
  }
  if (len) {
    line[len] = '\0';
    visit(static_cast<const char*>(line));
  }
  f.close();
  return true;
}

// One length-prefixed side of text.bin (skipped when `out` is null).
bool readSide(HalFile& f, std::string* out) {
  uint32_t len = 0;
  if (f.read(&len, sizeof(len)) != sizeof(len) || len > MAX_SIDE_BYTES) return false;
  if (!out) return f.seekCur(len);
  if (!canAllocate(len)) {
    // Too long for the free memory: the card screen's "cannot be shown" text
    // stands in for it, so studying goes on.
    *out = "<p>This card cannot be shown.</p><p>Again, Good and the menu still work.</p>";
    return f.seekCur(len);
  }
  out->resize(len);
  return !len || f.read(out->data(), len) == static_cast<int>(len);
}

int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

}  // namespace

int32_t localMinutesWest(const int64_t now) {
  const time_t t = static_cast<time_t>(now);
  struct tm local{};
  localtime_r(&t, &local);
  const int64_t localSecs = daysFromCivil(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday) * 86400 +
                            local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
  return static_cast<int32_t>((now - localSecs) / 60);
}

bool Store::load() {
  std::string json;
  if (!Storage.readFileToString("ANKI", EXPORT_PATH, MAX_EXPORT_JSON, json)) {
    // The add-on hides export.json while it replaces the cards and sends it last:
    // cards without it mean a transfer that did not finish.
    error_ = !Storage.exists(EXPORT_PATH) && Storage.exists(CARDS_PATH) ? "Transfer not finished: sync again"
                                                                        : "No Anki export on the SD card";
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) {
    error_ = "Anki export is damaged or too new";
    return false;
  }
  // Version 4 adds the add-on's deck ids ("roots", "excluded", "id"): not used here.
  const int version = doc["version"] | 0;
  if (version != 3 && version != 4) {
    error_ = version < 3 ? "Anki export is too old: export again" : "Anki export is damaged or too new";
    return false;
  }
  exportId_ = doc["export_id"] | "";
  exportedAt_ = doc["exported_at"] | int64_t{0};
  exportDay_ = doc["today"] | 0u;
  cutoff_.creation_secs = doc["crt"] | int64_t{0};
  cutoff_.has_creation_mins_west = !doc["creation_mins_west"].isNull();
  cutoff_.creation_mins_west = doc["creation_mins_west"] | 0;
  cutoff_.has_rollover_hour = !doc["rollover"].isNull();
  cutoff_.rollover_hour = doc["rollover"] | 4;
  newIgnoresReviewLimit_ = doc["new_ignores_review_limit"] | false;
  applyAllParentLimits_ = doc["apply_all_parent_limits"] | false;
  learnAheadSecs_ = doc["learn_ahead_secs"] | 1200u;

  presets_.clear();
  for (JsonObjectConst o : doc["presets"].as<JsonArrayConst>()) {
    Preset p;
    if (!parsePreset(o, p)) {
      error_ = "Anki export has invalid FSRS parameters";
      return false;
    }
    presets_.push_back(p);
  }
  decks_.clear();
  for (JsonObjectConst o : doc["decks"].as<JsonArrayConst>()) {
    Deck d;
    d.name = o["name"] | "";
    d.preset = o["preset"] | 0;
    d.first = o["first"] | 0u;
    d.count = o["count"] | 0u;
    d.newDone = o["new_done"] | 0;
    d.reviewsDone = o["rev_done"] | 0;
    const auto limit = [&o](const char* key) { return o[key].isNull() ? -1 : o[key].as<int32_t>(); };
    d.newLimit = limit("new_limit");
    d.reviewLimit = limit("rev_limit");
    d.newLimitToday = limit("new_limit_today");
    d.reviewLimitToday = limit("rev_limit_today");
    readIndices(o["mistakes"].as<JsonArrayConst>(), d.mistakes);
    if (d.preset >= presets_.size()) {
      error_ = "Anki export refers to a missing preset";
      return false;
    }
    decks_.push_back(std::move(d));
  }
  // A clock behind the export time was never set (or lost its battery).
  clockUsable_ = static_cast<int64_t>(time(nullptr)) + 60 >= exportedAt_;
  todayDay_ = exportDay_;
  // Parents by name ("A::B" under "A"), once: the limit code walks them per card.
  parent_.assign(decks_.size(), -1);
  for (size_t i = 0; i < decks_.size(); i++) {
    const std::string& n = decks_[i].name;
    const size_t cut = n.rfind("::");
    if (cut == std::string::npos) continue;
    for (size_t j = 0; j < decks_.size(); j++) {
      if (decks_[j].name.size() == cut && n.compare(0, cut, decks_[j].name) == 0) {
        parent_[i] = static_cast<int16_t>(j);
        break;
      }
    }
  }
  loadState();
  // A wrong clock must not wipe today's counts and mistakes.
  if (clockUsable_) rollDay(timingNow());
  // The log is the record the PC trusts: never reuse a seq it already holds,
  // even when state.json was lost or is older than the log. Its X lines hide decks.
  hidden_.assign(decks_.size(), false);
  seq_ = std::max(seq_, readLogs());
  hideEmptyParents();
  return true;
}

int64_t Store::nowMs() const { return static_cast<int64_t>(time(nullptr)) * 1000; }

AkTiming Store::timingNow() const {
  const int64_t now = static_cast<int64_t>(time(nullptr));
  AkTiming t{};
  ak_timing(&cutoff_, now, localMinutesWest(now), &t);
  return t;
}

bool Store::readCard(const uint32_t index, CardRecord& out) const {
  HalFile f;
  if (!Storage.openFileForRead("ANKI", CARDS_PATH, f)) return false;
  if (!f.seek(static_cast<size_t>(index) * sizeof(CardRecord))) return false;
  return f.read(&out, sizeof(out)) == static_cast<int>(sizeof(out));
}

bool Store::openCardsAt(const uint32_t first, HalFile& f) const {
  return Storage.openFileForRead("ANKI", CARDS_PATH, f) && f.seek(static_cast<size_t>(first) * sizeof(CardRecord));
}

bool Store::writeCard(const uint32_t index, const CardRecord& rec) const {
  HalFile f = Storage.open(CARDS_PATH, O_RDWR);
  if (!f || !f.seek(static_cast<size_t>(index) * sizeof(CardRecord))) return false;
  const bool ok = f.write(&rec, sizeof(rec)) == sizeof(rec);
  f.flush();
  return ok;
}

bool Store::readSides(const CardRecord& rec, std::string& question, std::string& answer) const {
  HalFile f;
  return Storage.openFileForRead("ANKI", TEXT_PATH, f) && f.seek(rec.textOffset) && readSide(f, &question) &&
         readSide(f, &answer);
}

bool Store::readAnswerOnly(const CardRecord& rec, std::string& out) const {
  HalFile f;
  // After the question and the whole answer side.
  return Storage.openFileForRead("ANKI", TEXT_PATH, f) && f.seek(rec.textOffset) && readSide(f, nullptr) &&
         readSide(f, nullptr) && readSide(f, &out);
}

std::vector<size_t> Store::subtree(const size_t deckIndex) const {
  std::vector<size_t> out;
  for (size_t i = 0; i < decks_.size(); i++) {
    if (!hidden_[i] && (deckIndex == ALL_DECKS || isUnder(decks_[i].name, decks_[deckIndex].name))) out.push_back(i);
  }
  return out;
}

void Store::hideSubtree(const size_t deckIndex) {
  const std::string& root = decks_[deckIndex].name;
  for (size_t i = 0; i < decks_.size(); i++) {
    if (isUnder(decks_[i].name, root)) hidden_[i] = true;
  }
}

void Store::hideEmptyParents() {
  // Subdecks come after their parent in export order: decide them first.
  constexpr uint8_t HAS_CHILD = 1, HAS_SHOWN_CHILD = 2;
  std::vector<uint8_t> children(decks_.size(), 0);
  for (size_t i = decks_.size(); i-- > 0;) {
    if (decks_[i].count == 0 && children[i] == HAS_CHILD) hidden_[i] = true;
    const int p = parent_[i];
    if (p >= 0) children[static_cast<size_t>(p)] |= hidden_[i] ? HAS_CHILD : HAS_CHILD | HAS_SHOWN_CHILD;
  }
}

int Store::unmergedLines(const size_t deckIndex) const {
  // Memory follows the subtree, not the log: its card and note ids, sorted; then
  // the log is read twice (the undone seqs, then the lines that count).
  const std::vector<size_t> tree = subtree(deckIndex);
  size_t cards = 0;
  for (const size_t d : tree) cards += decks_[d].count;
  // A failed allocation stops the device: too big a deck for the free heap is not counted.
  if (ESP.getMaxAllocHeap() < 2 * cards * sizeof(int64_t)) return NOT_COUNTED;
  std::vector<int64_t> cardIds, noteIds;
  cardIds.reserve(cards);
  noteIds.reserve(cards);
  for (const size_t d : tree) {
    const bool read = forEachCard(d, [&](uint32_t, const CardRecord& r) {
      cardIds.push_back(r.card.id);
      noteIds.push_back(r.noteId);
    });
    if (!read) return -1;
  }
  std::sort(cardIds.begin(), cardIds.end());
  std::sort(noteIds.begin(), noteIds.end());
  noteIds.erase(std::unique(noteIds.begin(), noteIds.end()), noteIds.end());
  std::vector<uint32_t> undone;
  forEachLogLine(LOG_PATH, [&](const char* text) {
    LogLine l;
    if (parseLogLine(text, exportId_, l) && l.kind == 'U') undone.push_back(l.seq);
  });  // no log: nothing to lose
  std::sort(undone.begin(), undone.end());
  int n = 0;
  forEachLogLine(LOG_PATH, [&](const char* text) {
    LogLine l;
    if (!parseLogLine(text, exportId_, l) || std::binary_search(undone.begin(), undone.end(), l.seq)) return;
    const bool card = (l.kind == 'A' || l.kind == 'F') && std::binary_search(cardIds.begin(), cardIds.end(), l.id);
    const bool note = l.kind == 'D' && std::binary_search(noteIds.begin(), noteIds.end(), l.id);
    n += card || note;
  });
  return n;
}

bool Store::deleteDeck(const size_t deckIndex) {
  // The line first: the X lines are what hides the deck, also at the next start.
  if (!appendLine('X', seq_ + 1, ",%u,%" PRId64 "\n", static_cast<unsigned>(deckIndex), nowMs())) return false;
  saveState();
  hideSubtree(deckIndex);
  hideEmptyParents();
  return true;
}

Remaining Store::remaining(const size_t deckIndex, const AkTiming& t) const {
  const Deck& d = decks_[deckIndex];
  const Preset& p = presets_[d.preset];
  const bool exportDay = t.days_elapsed == exportDay_;
  // current_review_limit / current_new_limit: today's override, the deck's own, the preset's.
  const int64_t reviewLimit = exportDay && d.reviewLimitToday >= 0 ? d.reviewLimitToday
                              : d.reviewLimit >= 0                 ? d.reviewLimit
                                                                   : p.reviewsPerDay;
  const int64_t newLimit = exportDay && d.newLimitToday >= 0 ? d.newLimitToday
                           : d.newLimit >= 0                 ? d.newLimit
                                                             : p.newPerDay;
  const bool sameDay = t.days_elapsed == todayDay_;
  const int64_t newDone = sameDay ? d.newDone : 0;
  const int64_t revDone = sameDay ? d.reviewsDone : 0;
  int64_t review = reviewLimit - revDone;
  int64_t fresh = newLimit - newDone;
  if (!newIgnoresReviewLimit_) {
    review -= newDone;
    fresh = std::min(fresh, review);
  }
  Remaining r;
  r.review = static_cast<uint32_t>(std::max<int64_t>(review, 0));
  r.newCards = static_cast<uint32_t>(std::max<int64_t>(fresh, 0));
  r.capNewToReview = !newIgnoresReviewLimit_;
  return r;
}

std::vector<Remaining> Store::limitTree(const size_t deckIndex, const std::vector<size_t>& tree, const AkTiming& t,
                                        const bool capByParent) const {
  // With "apply all parent limits" the root is capped by the decks above it.
  std::vector<Remaining> out(decks_.size());
  Remaining root = remaining(deckIndex, t);
  if (applyAllParentLimits_) {
    for (int p = parentOf(deckIndex); p >= 0; p = parentOf(static_cast<size_t>(p))) {
      root.capTo(remaining(static_cast<size_t>(p), t));
    }
  }
  out[deckIndex] = root;
  for (const size_t i : tree) {  // export order lists a parent before its subdecks
    if (i == deckIndex) continue;
    out[i] = remaining(i, t);
    const int p = parentOf(i);
    if (capByParent && p >= 0) out[i].capTo(out[static_cast<size_t>(p)]);
  }
  return out;
}

std::vector<Remaining> Store::sessionLimits(const size_t deckIndex, const AkTiming& t) const {
  // LimitTreeMap::build: the studied deck is the root; each child starts capped by its parent.
  return limitTree(deckIndex, subtree(deckIndex), t, true);
}

size_t Store::subtreeMistakes(const size_t deckIndex, const AkTiming& t) {
  size_t n = 0;
  for (const size_t d : subtree(deckIndex)) n += mistakes(d, t).size();
  return n;
}

namespace {
struct RawCounts {
  uint32_t newCards = 0;
  uint32_t review = 0;
  uint32_t intradayLearning = 0;
  uint32_t interdayLearning = 0;
};
}  // namespace

DueCounts Store::subtreeCounts(const size_t deckIndex, const AkTiming& t) const {
  // rslib/src/decks/tree.rs sum_counts_and_apply_limits_v3: a deck's counts are
  // its own cards plus its subdecks' capped counts, capped by its own limits.
  const std::vector<size_t> tree = subtree(deckIndex);
  // Own cards first; then each subdeck's capped counts are added to its parent.
  std::vector<RawCounts> sum(decks_.size());
  const int64_t learnCutoff = t.now + learnAheadSecs_;
  for (const size_t i : tree) {
    RawCounts& c = sum[i];
    forEachCard(i, [&](uint32_t, const CardRecord& r) {
      if (r.flags & FLAG_DELETED) return;
      switch (r.card.queue) {
        case 0:
          c.newCards++;
          break;
        case 1:
          if (r.card.due < learnCutoff) c.intradayLearning++;
          break;
        case 2:
          if (r.card.due <= static_cast<int32_t>(t.days_elapsed)) c.review++;
          break;
        case 3:
          if (r.card.due <= static_cast<int32_t>(t.days_elapsed)) c.interdayLearning++;
          break;
        default:
          break;
      }
    });  // an unreadable cards.bin counts what was read
  }
  // Parent limits flow down only with "apply all parent limits" (deck_tree's parent_limits).
  const std::vector<Remaining> limits = limitTree(deckIndex, tree, t, applyAllParentLimits_);
  // Children come after their parent in export order: sum from the end.
  DueCounts out;
  for (auto it = tree.rbegin(); it != tree.rend(); ++it) {
    const size_t i = *it;
    const Remaining& rem = limits[i];
    RawCounts c = sum[i];
    // NodeCountsV3::capped
    c.interdayLearning = std::min(c.interdayLearning, rem.review);
    uint32_t reviewsLeft = rem.review - c.interdayLearning;
    c.review = std::min(c.review, reviewsLeft);
    c.newCards = std::min(c.newCards, rem.newCards);
    if (rem.capNewToReview) {
      reviewsLeft -= c.review;
      c.newCards = std::min(c.newCards, reviewsLeft);
    }
    if (i == deckIndex) {
      out.newCards = c.newCards;
      out.reviews = c.review;
      out.learning = c.intradayLearning + c.interdayLearning;
      continue;
    }
    const int p = parentOf(i);
    if (p >= 0) {
      RawCounts& s = sum[static_cast<size_t>(p)];
      s.newCards += c.newCards;
      s.review += c.review;
      s.intradayLearning += c.intradayLearning;
      s.interdayLearning += c.interdayLearning;
    }
  }
  return out;
}

bool Store::appendLine(const char kind, const uint32_t seq, const char* fields, ...) {
  char line[384];
  int n = snprintf(line, sizeof(line), "%c,%s,%" PRIu32, kind, exportId_.c_str(), seq);
  if (n <= 0 || n >= static_cast<int>(sizeof(line))) return false;
  va_list args;
  va_start(args, fields);
  const int m = vsnprintf(line + n, sizeof(line) - n, fields, args);
  va_end(args);
  if (m < 0 || n + m >= static_cast<int>(sizeof(line))) return false;
  n += m;
  HalFile f = Storage.open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND);
  if (!f) return false;
  const bool ok = f.write(line, n) == static_cast<size_t>(n);
  f.flush();
  if (ok && seq > seq_) seq_ = seq;
  return ok;
}

bool Store::appendAnswer(const CardRecord& after, const uint8_t rating, const int64_t answeredMs,
                         const uint32_t takenMs, const AkRevlog& rl) {
  const AkCard& c = after.card;
  char s[16] = "-", d[16] = "-", dr[16] = "-", dc[16] = "-", op[16] = "-", lrt[24] = "-";
  if (c.has_memory_state) {
    snprintf(s, sizeof(s), "%.4f", c.stability);
    snprintf(d, sizeof(d), "%.3f", c.difficulty);
  }
  if (c.has_desired_retention) snprintf(dr, sizeof(dr), "%.2f", c.desired_retention);
  if (c.has_decay) snprintf(dc, sizeof(dc), "%.3f", c.decay);
  if (c.has_original_position) snprintf(op, sizeof(op), "%" PRIu32, c.original_position);
  if (c.has_last_review_time) snprintf(lrt, sizeof(lrt), "%" PRId64, c.last_review_time);
  // No state save here: see seq_.
  return appendLine('A', seq_ + 1,
                    ",%" PRId64 ",%u,%" PRId64 ",%" PRIu32 ",%u,%d,%" PRId32 ",%" PRIu32 ",%u,%" PRIu32 ",%" PRIu32
                    ",%" PRIu32 ",%s,%s,%s,%s,%s,%s,%" PRId32 ",%" PRId32 ",%" PRIu32 ",%u,%u\n",
                    c.id, rating, answeredMs, takenMs, c.ctype, c.queue, c.due, c.interval, c.ease_factor, c.reps,
                    c.lapses, c.remaining_steps, op, s, d, dr, dc, lrt, rl.interval, rl.last_interval, rl.ease_factor,
                    rl.review_kind, rl.leeched);
}

bool Store::appendFlag(const int64_t cardId, const bool marked) {
  // The time lets the merge pick the later side, as Anki's sync does with card mtimes.
  if (!appendLine('F', seq_ + 1, ",%" PRId64 ",%u,%" PRId64 "\n", cardId, marked ? 1u : 0u, nowMs())) return false;
  saveState();
  return true;
}

bool Store::appendDelete(const int64_t noteId) {
  if (!appendLine('D', seq_ + 1, ",%" PRId64 ",%" PRId64 "\n", noteId, nowMs())) return false;
  saveState();
  return true;
}

bool Store::appendUndo(const uint32_t seq) { return appendLine('U', seq, "\n"); }

uint32_t Store::readLogs() {
  uint32_t best = 0;
  const auto read = [&](const char* text) {
    LogLine l;
    if (!parseLogLine(text, exportId_, l)) return;
    if (l.kind == 'A' || l.kind == 'F' || l.kind == 'D' || l.kind == 'X') best = std::max(best, l.seq);
    if (l.kind == 'X' && l.id >= 0 && static_cast<uint64_t>(l.id) < decks_.size()) {
      hideSubtree(static_cast<size_t>(l.id));
    }
  };
  forEachLogLine(LOG_PATH, read);
  // The PC renames merged logs to "reviews.merged-<id>-<seq>.log"; their seqs
  // are taken too, or a lost state.json would restart below them. Their X lines
  // count as well: a sync can stop after the rename, before the new export.
  std::vector<std::string> merged;
  auto dir = Storage.open("/anki");
  if (dir && dir.isDirectory()) {
    char name[96];
    const std::string prefix = "reviews.merged-" + exportId_ + "-";
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      name[0] = '\0';
      entry.getName(name, sizeof(name));
      entry.close();
      if (strncmp(name, prefix.c_str(), prefix.size()) == 0) {
        best = std::max<uint32_t>(best, strtoul(name + prefix.size(), nullptr, 10));
        merged.emplace_back(std::string("/anki/") + name);
      }
    }
  }
  if (dir) dir.close();
  for (const std::string& path : merged) forEachLogLine(path.c_str(), read);
  return best;
}

void Store::rollDay(const AkTiming& t) {
  if (t.days_elapsed <= todayDay_) return;  // only forward: a clock set back keeps today's state
  todayDay_ = t.days_elapsed;
  for (auto& d : decks_) {
    d.newDone = d.reviewsDone = 0;
    d.mistakes.clear();
    d.practiced.clear();
  }
  saveState();
}

bool Store::noteAnswer(const size_t deckIndex, const bool counted, const bool wasNew, const bool mistake,
                       const uint32_t cardIndex, const AkTiming& t) {
  rollDay(t);
  // The deck and its parents, as Anki's update_deck_stats (rslib/src/decks/stats.rs).
  for (int i = static_cast<int>(deckIndex); counted && i >= 0; i = parent_[static_cast<size_t>(i)]) {
    Deck& d = decks_[static_cast<size_t>(i)];
    (wasNew ? d.newDone : d.reviewsDone)++;
  }
  auto& m = decks_[deckIndex].mistakes;
  const bool added = (mistake || wasNew) && std::find(m.begin(), m.end(), cardIndex) == m.end();
  if (added) m.push_back(cardIndex);
  if (counted || added) saveState();
  return added;
}

void Store::takeBackAnswer(const size_t deckIndex, const bool counted, const bool wasNew, const bool addedToPractice,
                           const uint32_t cardIndex, const uint32_t day) {
  const bool uncount = counted && day == todayDay_;  // another day's counts are gone
  for (int i = static_cast<int>(deckIndex); uncount && i >= 0; i = parent_[static_cast<size_t>(i)]) {
    Deck& d = decks_[static_cast<size_t>(i)];
    uint16_t& n = wasNew ? d.newDone : d.reviewsDone;
    if (n > 0) n--;
  }
  auto& m = decks_[deckIndex].mistakes;
  const auto it = addedToPractice ? std::find(m.begin(), m.end(), cardIndex) : m.end();
  const bool removed = it != m.end();
  if (removed) m.erase(it);
  if (uncount || removed) saveState();
}

uint32_t Store::removeMistakes(std::vector<MistakeRef>& cards, const AkTiming& t) {
  rollDay(t);
  std::vector<MistakeRef> removed;
  for (const MistakeRef& c : cards) {
    auto& m = decks_[c.deck].mistakes;
    const auto it = std::find(m.begin(), m.end(), c.card);
    if (it == m.end()) continue;
    m.erase(it);
    removed.push_back(c);
  }
  cards.swap(removed);
  if (!cards.empty()) saveState();
  return todayDay_;
}

void Store::restoreMistakes(const std::vector<MistakeRef>& cards, const uint32_t day, const AkTiming& t) {
  rollDay(t);
  if (day != todayDay_ || cards.empty()) return;
  for (const MistakeRef& c : cards) {
    auto& m = decks_[c.deck].mistakes;
    if (std::find(m.begin(), m.end(), c.card) == m.end()) m.push_back(c.card);
  }
  saveState();
}

void Store::setPracticed(const size_t deckIndex, const uint32_t cardIndex, const bool done, const AkTiming& t) {
  rollDay(t);
  Deck& d = decks_[deckIndex];
  const auto it = std::find(d.practiced.begin(), d.practiced.end(), cardIndex);
  if (done == (it != d.practiced.end())) return;
  if (!done) {
    d.practiced.erase(it);
  } else if (std::find(d.mistakes.begin(), d.mistakes.end(), cardIndex) != d.mistakes.end()) {
    d.practiced.push_back(cardIndex);
  } else {
    return;  // no longer in the practice list (new day or deleted note)
  }
  saveState();
}

void Store::clearPracticed(const size_t deckIndex) {
  bool cleared = false;
  for (const size_t d : subtree(deckIndex)) {
    cleared |= !decks_[d].practiced.empty();
    decks_[d].practiced.clear();
  }
  if (cleared) saveState();
}

const std::vector<uint32_t>& Store::mistakes(const size_t deckIndex, const AkTiming& t) {
  rollDay(t);
  return decks_[deckIndex].mistakes;
}

void Store::loadState() {
  std::string json;
  if (!Storage.readFileToString("ANKI", STATE_PATH, MAX_STATE_JSON, json)) return;  // first start: export counts
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok || std::string(doc["export_id"] | "") != exportId_) {
    return;  // another export's state: start from this export's counts
  }
  seq_ = doc["seq"] | 0u;
  todayDay_ = doc["day"] | exportDay_;
  JsonArrayConst decks = doc["decks"].as<JsonArrayConst>();
  for (size_t i = 0; i < decks_.size() && i < decks.size(); i++) {
    JsonObjectConst o = decks[i];
    decks_[i].newDone = o["new"] | 0;
    decks_[i].reviewsDone = o["rev"] | 0;
    readIndices(o["mistakes"].as<JsonArrayConst>(), decks_[i].mistakes);
    readIndices(o["practiced"].as<JsonArrayConst>(), decks_[i].practiced);
  }
}

bool Store::saveState() const {
  JsonDocument doc;
  doc["export_id"] = exportId_;
  doc["seq"] = seq_;
  doc["day"] = todayDay_;
  JsonArray arr = doc["decks"].to<JsonArray>();
  for (const auto& d : decks_) {
    JsonObject o = arr.add<JsonObject>();
    o["new"] = d.newDone;
    o["rev"] = d.reviewsDone;
    JsonArray m = o["mistakes"].to<JsonArray>();
    for (const uint32_t i : d.mistakes) m.add(i);
    if (!d.practiced.empty()) {
      JsonArray p = o["practiced"].to<JsonArray>();
      for (const uint32_t i : d.practiced) p.add(i);
    }
  }
  // Out of memory (a document missing entries, or no room for the text) must
  // never replace the state with a cut-short file.
  if (doc.overflowed()) return false;
  const size_t size = measureJson(doc);
  if (!canAllocate(size + 1)) return false;
  std::string out;
  out.reserve(size + 1);
  if (serializeJson(doc, out) != size) return false;
  // Write then swap, so a power cut leaves the old state rather than half a file.
  {
    HalFile f = Storage.open(STATE_TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC);
    if (!f || f.write(out.data(), out.size()) != out.size() || !f.close()) return false;
  }
  return Storage.replaceFile(STATE_TMP_PATH, STATE_PATH);
}

namespace {
struct CardFontPrefs {
  uint8_t pt = DEFAULT_CARD_FONT_PT;
  uint8_t mode = 0;
  bool shuffle = false;
  int resumeDeck = -1;
  bool resumePractice = false;
  std::string resumeExport;
  int resumeCard = -1;
  bool returnAfterJoin = false;
};

CardFontPrefs readCardFontPrefs() {
  CardFontPrefs p;
  std::string json;
  if (!Storage.readFileToString("ANKI", SETTINGS_PATH, 1024, json)) return p;
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return p;
  p.pt = doc["card_font_pt"] | DEFAULT_CARD_FONT_PT;
  p.mode = doc["card_font_mode"] | 0;
  p.shuffle = doc["practice_shuffle"] | false;
  p.resumeDeck = doc["resume_deck"] | -1;
  p.resumePractice = doc["resume_practice"] | false;
  p.resumeExport = doc["resume_export"] | "";
  p.resumeCard = doc["resume_card"] | -1;
  p.returnAfterJoin = doc["return_after_join"] | false;
  return p;
}

void writeCardFontPrefs(const CardFontPrefs& p) {
  JsonDocument doc;
  doc["card_font_pt"] = p.pt;
  doc["card_font_mode"] = p.mode;
  doc["practice_shuffle"] = p.shuffle;
  doc["resume_deck"] = p.resumeDeck;
  doc["resume_practice"] = p.resumePractice;
  doc["resume_export"] = p.resumeExport;
  doc["resume_card"] = p.resumeCard;
  doc["return_after_join"] = p.returnAfterJoin;
  std::string out;
  serializeJson(doc, out);
  Storage.ensureDirectoryExists("/.crosspoint");
  Storage.writeFile(SETTINGS_PATH, String(out.c_str()));
}
}  // namespace

uint8_t Store::cardFontPt() { return readCardFontPrefs().pt; }

void Store::setCardFontPt(const uint8_t pt) {
  CardFontPrefs p = readCardFontPrefs();
  p.pt = pt;
  writeCardFontPrefs(p);
}

uint8_t Store::cardFontMode() { return readCardFontPrefs().mode; }

void Store::setCardFontMode(const uint8_t mode) {
  CardFontPrefs p = readCardFontPrefs();
  p.mode = mode;
  writeCardFontPrefs(p);
}

bool Store::practiceShuffle() { return readCardFontPrefs().shuffle; }

void Store::setPracticeShuffle(const bool on) {
  CardFontPrefs p = readCardFontPrefs();
  p.shuffle = on;
  writeCardFontPrefs(p);
}

void setReturnAfterJoin(const bool toDecks) {
  CardFontPrefs p = readCardFontPrefs();
  if (p.returnAfterJoin == toDecks) return;
  p.returnAfterJoin = toDecks;
  writeCardFontPrefs(p);
}

bool takeReturnAfterJoin() {
  const bool toDecks = readCardFontPrefs().returnAfterJoin;
  if (toDecks) setReturnAfterJoin(false);
  return toDecks;
}

Store::Resume Store::resumePoint() {
  const CardFontPrefs p = readCardFontPrefs();
  return Resume{p.resumeDeck, p.resumePractice, p.resumeExport, p.resumeCard};
}

void Store::setResumePoint(const Resume& r) {
  CardFontPrefs p = readCardFontPrefs();
  if (p.resumeDeck == r.deck && p.resumePractice == r.practice && p.resumeExport == r.exportId &&
      p.resumeCard == r.card) {
    return;
  }
  p.resumeDeck = r.deck;
  p.resumePractice = r.practice;
  p.resumeExport = r.exportId;
  p.resumeCard = r.card;
  writeCardFontPrefs(p);
}

void formatInterval(const uint32_t secs, char* buf, const size_t len) {
  const double mins = secs / 60.0;
  const double hours = mins / 60.0;
  const double days = hours / 24.0;
  if (secs < 60) {
    snprintf(buf, len, "%us", static_cast<unsigned>(secs));
  } else if (mins < 59.5) {
    snprintf(buf, len, "%.0fm", mins);
  } else if (hours < 23.5) {
    snprintf(buf, len, "%.0fh", hours);
  } else if (days < 29.5) {
    snprintf(buf, len, "%.0fd", days);
  } else if (days < 365) {
    snprintf(buf, len, "%.1fmo", days / 30.0);
  } else {
    snprintf(buf, len, "%.1fy", days / 365.0);
  }
}

}  // namespace anki
