// Copyright (c) 2026 Zhuyin-input-method contributors.
//
// Permission is hereby granted, free of charge, to any person
// obtaining a copy of this software and associated documentation
// files (the "Software"), to deal in the Software without
// restriction, including without limitation the rights to use,
// copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following
// conditions:
//
// The above copyright notice and this permission notice shall be
// included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
// OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
// HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
// WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
// OTHER DEALINGS IN THE SOFTWARE.

#include "contextual_walk.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace Formosa::Gramambular2 {

namespace {

uint64_t NowInMicroseconds() {
  auto now = std::chrono::steady_clock::now();
  return std::chrono::duration_cast<std::chrono::microseconds>(
             now.time_since_epoch())
      .count();
}

// Splits a UTF-8 string into code points. Malformed lead bytes are treated as
// single-byte code points so that the walk never stalls on bad data.
std::vector<std::string> SplitCodePoints(const std::string& s) {
  std::vector<std::string> result;
  size_t i = 0;
  while (i < s.size()) {
    auto c = static_cast<unsigned char>(s[i]);
    size_t len = 1;
    if (c >= 0xF0) {
      len = 4;
    } else if (c >= 0xE0) {
      len = 3;
    } else if (c >= 0xC0) {
      len = 2;
    }
    len = std::min(len, s.size() - i);
    result.emplace_back(s.substr(i, len));
    i += len;
  }
  return result;
}

// One step of a path: the node taken and which of its unigrams is used.
struct Step {
  size_t parent;  // index into steps, or kNoParent
  ReadingGrid::NodePtr node;
  size_t unigramIndex;
};

constexpr size_t kNoParent = std::numeric_limits<size_t>::max();

struct Hypothesis {
  double score;
  ContextModel::State state;
  // The last contextLength() characters, used to merge equivalent paths.
  std::vector<std::string> tail;
  size_t step;  // index into steps, or kNoParent for the empty path
  // State and last words of the optional word model.
  ContextModel::State wordState;
  std::vector<std::string> wordTail;
};

std::string TailKey(const Hypothesis& h) {
  std::string key;
  for (const auto& c : h.tail) {
    key += c;
    key += '\x1f';
  }
  key += '\x1e';
  for (const auto& w : h.wordTail) {
    key += w;
    key += '\x1f';
  }
  return key;
}

bool StartsWithAsciiAlnum(const std::string& s) {
  return !s.empty() && std::isalnum(static_cast<unsigned char>(s[0]));
}

bool EndsWithAsciiAlnum(const std::string& s) {
  return !s.empty() && std::isalnum(static_cast<unsigned char>(s.back()));
}

// Keeps only the best hypothesis among those sharing the same tail, then the
// best beamWidth of them. Ties keep the earlier hypothesis, i.e. the one built
// from the better-ranked unigram, so results are deterministic.
void Prune(std::vector<Hypothesis>* hyps, size_t beamWidth) {
  if (hyps->size() <= 1) {
    return;
  }
  std::unordered_map<std::string, size_t> best;
  std::vector<Hypothesis> merged;
  merged.reserve(hyps->size());
  for (auto& h : *hyps) {
    std::string key = TailKey(h);
    auto it = best.find(key);
    if (it == best.end()) {
      best.emplace(std::move(key), merged.size());
      merged.push_back(std::move(h));
    } else if (h.score > merged[it->second].score) {
      merged[it->second] = std::move(h);
    }
  }
  std::stable_sort(merged.begin(), merged.end(),
                   [](const Hypothesis& a, const Hypothesis& b) {
                     return a.score > b.score;
                   });
  if (merged.size() > beamWidth) {
    merged.resize(beamWidth);
  }
  *hyps = std::move(merged);
}

// Whether the grid has a node spanning the two readings at end - 1 and end
// with `value` among its unigrams.
bool IsWordAt(const std::vector<ReadingGrid::Span>& spans, size_t end,
              const std::string& value) {
  if (end == 0 || spans[end - 1].maxLength() < 2) {
    return false;
  }
  const ReadingGrid::NodePtr& node = spans[end - 1].nodeOf(2);
  if (node == nullptr) {
    return false;
  }
  for (const auto& u : node->unigrams()) {
    if (u.value() == value) {
      return true;
    }
  }
  return false;
}

bool IsPunctuationReading(const std::string& reading) {
  return !reading.empty() && reading[0] == '_';
}

// Whether one of `cues` (readings joined by "-", optionally ending in "$" to
// require the end of the clause right after) starts at or after `from` in
// `readings` before the next punctuation reading.
bool CueFollows(const std::vector<std::string>& readings, size_t from,
                const std::vector<std::string>& cues) {
  for (size_t j = from; j < readings.size(); ++j) {
    if (IsPunctuationReading(readings[j])) {
      return false;
    }
    for (std::string cue : cues) {
      bool atClauseEnd = !cue.empty() && cue.back() == '$';
      if (atClauseEnd) {
        cue.pop_back();
      }
      std::string joined;
      size_t k = j;
      while (k < readings.size() && joined.size() < cue.size()) {
        if (!joined.empty()) {
          joined += '-';
        }
        joined += readings[k++];
      }
      if (joined == cue &&
          (!atClauseEnd || k == readings.size() ||
           IsPunctuationReading(readings[k]))) {
        return true;
      }
    }
  }
  return false;
}

// Values the walk should favor, keyed by reading.
using PreferredValues = std::unordered_map<std::string, std::string>;

ReadingGrid::WalkResult Walk(const ReadingGrid& grid, const ContextModel& model,
                             const ContextualWalkOptions& options,
                             const PreferredValues& preferred) {
  ReadingGrid::WalkResult result;
  const auto& spans = grid.spans();
  const size_t readingLen = grid.readings().size();
  if (spans.empty() || readingLen == 0) {
    return result;
  }
  uint64_t start = NowInMicroseconds();
  const size_t contextLength = model.contextLength();
  const size_t beamWidth = std::max<size_t>(options.beamWidth, 1);

  std::vector<Step> steps;
  std::vector<std::vector<Hypothesis>> chart(readingLen + 1);
  const ContextModel* wordModel = options.wordModel;
  const size_t wordContextLength =
      wordModel != nullptr ? wordModel->contextLength() : 0;
  Hypothesis initial{0.0, {}, {}, kNoParent, {}, {}};
  model.beginSentence(&initial.state);
  if (wordModel != nullptr) {
    wordModel->beginSentence(&initial.wordState);
    // Only a Latin letter or digit right before the grid is known to be a
    // whole token ("<x>"); a Han character may be the end of any word.
    if (EndsWithAsciiAlnum(options.leftContext)) {
      ContextModel::State out;
      wordModel->score(initial.wordState, "x", &out);
      initial.wordState = out;
    }
  }
  // The left context is the same for every path, so only its state matters.
  for (const auto& c : SplitCodePoints(options.leftContext)) {
    ContextModel::State out;
    model.score(initial.state, c, &out);
    initial.state = out;
  }
  chart[0].push_back(std::move(initial));

  size_t vertices = 0;
  size_t edges = 0;
  for (size_t i = 0; i < readingLen && i < spans.size(); ++i) {
    Prune(&chart[i], beamWidth);
    if (chart[i].empty()) {
      continue;
    }
    ++vertices;
    const ReadingGrid::Span& span = spans[i];
    for (size_t spanLen = 1; spanLen <= span.maxLength(); ++spanLen) {
      const ReadingGrid::NodePtr& node = span.nodeOf(spanLen);
      if (node == nullptr || node->unigrams().empty()) {
        continue;
      }
      ++edges;

      // Which unigrams of this node may be used, and their prior scores.
      std::vector<std::pair<size_t, double>> choices;
      const auto& unigrams = node->unigrams();
      if (node->isOverridden()) {
        size_t current = 0;
        for (size_t k = 0; k < unigrams.size(); ++k) {
          if (unigrams[k].value() == node->value()) {
            current = k;
            break;
          }
        }
        double prior = node->overrideType() ==
                               ReadingGrid::Node::OverrideType::
                                   kOverrideValueWithHighScore
                           ? node->score()
                           : options.unigramWeight * node->score();
        choices.emplace_back(current, prior);
      } else {
        double cueBonus = 0;
        const std::string* cueValue = nullptr;
        for (const auto& cue : options.longRangeCues) {
          if (cue.reading == node->reading() &&
              CueFollows(grid.readings(), i + spanLen, cue.cues)) {
            cueValue = &cue.value;
            cueBonus = cue.bonus;
            break;
          }
        }
        auto it = preferred.find(node->reading());
        const std::string* favored =
            it == preferred.end() ? nullptr : &it->second;
        size_t limit = std::min(unigrams.size(), options.maxUnigramsPerNode);
        for (size_t k = 0; k < limit; ++k) {
          if (k > 0 && !model.canRank(unigrams[k].value())) {
            continue;
          }
          if (unigrams.size() > 1 &&
              std::abs(unigrams[k].score() - options.macroScore) < 1e-9) {
            continue;
          }
          double prior = options.unigramWeight * unigrams[k].score();
          if (unigrams[k].score() == 0 && model.canRank(unigrams[k].value())) {
            prior += options.userPhraseBonus;
          }
          if (std::abs(unigrams[k].score() - options.rareReadingScore) < 1e-6) {
            prior += options.rareReadingPenalty;
          }
          if (auto bonus = options.valueBonuses.find(unigrams[k].value());
              bonus != options.valueBonuses.end()) {
            prior += bonus->second;
          }
          if (favored != nullptr && unigrams[k].value() == *favored) {
            prior += options.consistencyBonus;
          }
          if (cueValue != nullptr && unigrams[k].value() == *cueValue) {
            prior += cueBonus;
          }
          choices.emplace_back(k, prior);
        }
      }

      std::vector<Hypothesis>& target = chart[i + spanLen];
      for (const auto& [unigramIndex, prior] : choices) {
        std::vector<std::string> chars =
            SplitCodePoints(unigrams[unigramIndex].value());
        bool doubledIsWord =
            !chars.empty() && IsWordAt(spans, i, chars.front() + chars.front());
        for (const Hypothesis& h : chart[i]) {
          Hypothesis next{h.score + prior + options.nodePenalty,
                          h.state,
                          h.tail,
                          steps.size(),
                          h.wordState,
                          h.wordTail};
          if (wordModel != nullptr) {
            const std::string& word = unigrams[unigramIndex].value();
            // A phrase the word model has never seen (one added to the
            // dictionary after training, such as 走期) is scored one character
            // at a time instead of as <unk>, which would almost always lose.
            std::vector<std::string> tokens;
            if (chars.size() > 1 && !wordModel->knows(word)) {
              tokens = chars;
            } else {
              tokens.push_back(word);
            }
            for (const auto& token : tokens) {
              ContextModel::State out;
              double wordScore = wordModel->score(next.wordState, token, &out);
              if (options.wordModelContextOnly) {
                wordScore -= wordModel->unigramScore(token);
              }
              next.score += options.wordWeight * wordScore;
              next.wordState = out;
              next.wordTail.push_back(token);
            }
            while (next.wordTail.size() > wordContextLength) {
              next.wordTail.erase(next.wordTail.begin());
            }
          }
          if (!chars.empty() && !h.tail.empty() &&
              h.tail.back() == chars.front() && !doubledIsWord &&
              model.canRank(chars.front())) {
            next.score += options.repeatedCharacterPenalty;
          }
          for (const auto& c : chars) {
            ContextModel::State out;
            next.score += model.score(next.state, c, &out);
            next.state = out;
            next.tail.push_back(c);
          }
          if (next.tail.size() > contextLength) {
            next.tail.erase(next.tail.begin(),
                            next.tail.end() -
                                static_cast<std::ptrdiff_t>(contextLength));
          }
          steps.push_back(Step{h.step, node, unigramIndex});
          target.push_back(std::move(next));
        }
      }
    }
  }

  const std::vector<std::string> rightContext =
      SplitCodePoints(options.rightContext);
  const Hypothesis* best = nullptr;
  double bestScore = -std::numeric_limits<double>::infinity();
  for (const Hypothesis& h : chart[readingLen]) {
    double s = h.score;
    ContextModel::State state = h.state;
    for (const auto& c : rightContext) {
      ContextModel::State out;
      s += model.score(state, c, &out);
      state = out;
    }
    s += model.endSentence(state);
    if (wordModel != nullptr) {
      ContextModel::State wordState = h.wordState;
      if (StartsWithAsciiAlnum(options.rightContext)) {
        ContextModel::State out;
        s += options.wordWeight * wordModel->score(wordState, "x", &out);
        wordState = out;
      }
      s += options.wordWeight * wordModel->endSentence(wordState);
    }
    if (s > bestScore) {
      bestScore = s;
      best = &h;
    }
  }
  result.vertices = vertices;
  result.edges = edges;
  if (best == nullptr) {
    result.elapsedMicroseconds = NowInMicroseconds() - start;
    return result;
  }

  size_t totalReadingLen = 0;
  for (size_t s = best->step; s != kNoParent; s = steps[s].parent) {
    const Step& step = steps[s];
    const auto& u = step.node->unigrams()[step.unigramIndex];
    bool isCurrent = u.value() == step.node->value() &&
                     u.score() == step.node->currentUnigram().score();
    result.nodes.push_back(isCurrent
                               ? step.node
                               : step.node->copyWithUnigramAt(step.unigramIndex));
    totalReadingLen += step.node->spanningLength();
  }
  std::reverse(result.nodes.begin(), result.nodes.end());
  result.totalReadings = totalReadingLen;
  result.elapsedMicroseconds = NowInMicroseconds() - start;
  return result;
}

// For every reading of two or more syllables that the walk resolved more than
// once, the value it chose most often, if one value was chosen strictly more
// often than any other.
PreferredValues MajorityValues(const ReadingGrid::WalkResult& walk) {
  std::unordered_map<std::string, std::unordered_map<std::string, size_t>>
      counts;
  for (const auto& node : walk.nodes) {
    if (node->spanningLength() >= 2) {
      ++counts[node->reading()][node->value()];
    }
  }
  PreferredValues preferred;
  for (const auto& [reading, values] : counts) {
    std::string best;
    size_t bestCount = 0;
    bool tie = false;
    for (const auto& [value, count] : values) {
      if (count > bestCount) {
        best = value;
        bestCount = count;
        tie = false;
      } else if (count == bestCount) {
        tie = true;
      }
    }
    if (values.size() > 1 && bestCount >= 2 && !tie) {
      preferred.emplace(reading, best);
    }
  }
  return preferred;
}

}  // namespace

ReadingGrid::WalkResult ContextualWalk(const ReadingGrid& grid,
                                       const ContextModel& model,
                                       const ContextualWalkOptions& options) {
  ReadingGrid::WalkResult result = Walk(grid, model, options, {});
  if (options.consistencyBonus == 0) {
    return result;
  }
  // A word that recurs in the composition usually means the same thing each
  // time: 拿旗子……沒拿旗子……變成[旗子]背在背後. Walk again, favoring the value
  // chosen for most occurrences of a reading so the odd one out follows.
  PreferredValues preferred = MajorityValues(result);
  if (preferred.empty()) {
    return result;
  }
  uint64_t firstElapsed = result.elapsedMicroseconds;
  result = Walk(grid, model, options, preferred);
  result.elapsedMicroseconds += firstElapsed;
  return result;
}

}  // namespace Formosa::Gramambular2
