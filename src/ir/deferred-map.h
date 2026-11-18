/*
 * Copyright 2026 WebAssembly Community Group participants
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef wasm_ir_deferred_map_h
#define wasm_ir_deferred_map_h

#include <algorithm>
#include <bit>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "pass.h"
#include "support/file.h"
#include "support/json.h"
#include "support/name.h"
#include "support/small_vector.h"
#include "support/utilities.h"

namespace wasm {

// Represents a Dart deferred loading map (`deferred_map.json`) that maps each
// deferred import load ID to the list of secondary Wasm modules loaded for it.
//
// Each secondary module `m` is associated with the set of load IDs `L(m)` in
// which it participates. Module `dom` dominates module `user` if `L(user)` is a
// subset of `L(dom)` (with deterministic lexicographical tie-breaking on equal
// load sets), meaning `dom` is guaranteed to be loaded whenever `user` is
// loaded.
struct DeferredMap {
  size_t numLoads = 0;
  size_t numWords = 0;

  struct ModuleInfo {
    std::vector<uint64_t> bits;
    uint32_t popcount = 0;
  };

  // Keyed by normalized module name (basename without `.wasm`).
  std::unordered_map<Name, ModuleInfo> modules;

  static Name normalizeModuleName(Name raw) {
    if (!raw.is()) {
      return Name();
    }
    std::string_view sv = raw.view();
    if (auto slash = sv.rfind('/'); slash != std::string_view::npos) {
      sv.remove_prefix(slash + 1);
    }
    if (auto bslash = sv.rfind('\\'); bslash != std::string_view::npos) {
      sv.remove_prefix(bslash + 1);
    }
    if (sv.size() > 5 && sv.substr(sv.size() - 5) == ".wasm") {
      sv.remove_suffix(5);
    }
    return Name(sv);
  }

  // Returns true if `domRaw` is guaranteed to be loaded before or together with
  // `userRaw`. An empty `Name()` represents the primary module, which dominates
  // every module and is dominated only by itself.
  bool dominates(Name domRaw, Name userRaw) const {
    Name dom = normalizeModuleName(domRaw);
    Name user = normalizeModuleName(userRaw);
    if (!dom.is()) {
      return true;
    }
    if (!user.is()) {
      return false;
    }
    if (dom == user) {
      return true;
    }
    auto domIt = modules.find(dom);
    auto userIt = modules.find(user);
    if (domIt == modules.end() || userIt == modules.end()) {
      return false;
    }
    const auto& dInfo = domIt->second;
    const auto& uInfo = userIt->second;
    if (dInfo.popcount == 0 || uInfo.popcount == 0) {
      return false;
    }
    if (dInfo.popcount < uInfo.popcount) {
      return false;
    }
    for (size_t w = 0; w < numWords; ++w) {
      if ((uInfo.bits[w] & ~dInfo.bits[w]) != 0) {
        return false;
      }
    }
    if (dInfo.popcount > uInfo.popcount) {
      return true;
    }
    // Identical non-empty load sets: break ties deterministically so
    // `dominates` always forms a strict partial order (DAG).
    return dom < user;
  }

  // Pre-sorted index over a specific set of available secondary modules (e.g.
  // `config.secondaryNames` in `wasm-split` or manifest modules in `wasm-opt`)
  // to answer tightest-common-secondary-dominator queries quickly.
  struct DominatorIndex {
    const DeferredMap& map;

    struct Candidate {
      Name origName;
      Name normName;
      Index id;
      uint32_t popcount;
      const uint64_t* bits;
    };

    // Sorted by `(popcount asc, normName asc)`.
    std::vector<Candidate> candidates;

    DominatorIndex(const DeferredMap& map, const std::vector<Name>& secNames)
      : map(map) {
      candidates.reserve(secNames.size());
      for (Index i = 0; i < secNames.size(); ++i) {
        Name norm = normalizeModuleName(secNames[i]);
        auto it = map.modules.find(norm);
        if (it == map.modules.end() || it->second.popcount == 0) {
          continue;
        }
        candidates.push_back({secNames[i],
                              norm,
                              i,
                              it->second.popcount,
                              it->second.bits.data()});
      }
      std::sort(candidates.begin(),
                candidates.end(),
                [](const Candidate& a, const Candidate& b) {
                  if (a.popcount != b.popcount) {
                    return a.popcount < b.popcount;
                  }
                  return a.normName < b.normName;
                });
    }

    // Finds the tightest secondary module (minimal `|L(d)|`, tie-broken by
    // `normName`) that dominates every module in `userNormNames`. Returns
    // `std::nullopt` if no single secondary module dominates all users (meaning
    // the primary module is the only common dominator).
    template<typename Range>
    std::optional<Candidate>
    findSecondaryDominator(const Range& userOrigOrNormNames) const {
      SmallVector<Name, 4> norms;
      for (Name u : userOrigOrNormNames) {
        Name n = normalizeModuleName(u);
        if (!n.is()) {
          // Used by primary.
          return std::nullopt;
        }
        if (std::find(norms.begin(), norms.end(), n) == norms.end()) {
          norms.push_back(n);
        }
      }
      if (norms.empty()) {
        return std::nullopt;
      }
      if (norms.size() == 1) {
        for (const auto& c : candidates) {
          if (c.normName == norms[0]) {
            return c;
          }
        }
        return std::nullopt;
      }

      SmallVector<uint64_t, 8> unionBits;
      unionBits.resize(map.numWords);
      for (size_t w = 0; w < map.numWords; ++w) {
        unionBits[w] = 0;
      }
      for (Name n : norms) {
        auto it = map.modules.find(n);
        if (it == map.modules.end() || it->second.popcount == 0) {
          return std::nullopt;
        }
        const auto& bits = it->second.bits;
        for (size_t w = 0; w < map.numWords; ++w) {
          unionBits[w] |= bits[w];
        }
      }

      return findSecondaryDominatorFromBits(unionBits);
    }

    template<typename BitsContainer>
    std::optional<Candidate>
    findSecondaryDominatorFromBits(const BitsContainer& unionBits) const {
      uint32_t unionPop = 0;
      for (size_t w = 0; w < map.numWords; ++w) {
        unionPop += std::popcount(unionBits[w]);
      }
      if (unionPop == 0) {
        return std::nullopt;
      }

      auto startIt = std::lower_bound(
        candidates.begin(),
        candidates.end(),
        unionPop,
        [](const Candidate& c, uint32_t pop) { return c.popcount < pop; });

      for (auto it = startIt; it != candidates.end(); ++it) {
        bool ok = true;
        for (size_t w = 0; w < map.numWords; ++w) {
          if ((unionBits[w] & ~it->bits[w]) != 0) {
            ok = false;
            break;
          }
        }
        if (ok) {
          return *it;
        }
      }
      return std::nullopt;
    }
  };

  static std::shared_ptr<const DeferredMap>
  loadFromFile(const std::string& filename) {
    if (filename.empty()) {
      return nullptr;
    }
    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<DeferredMap>> cache;
    std::lock_guard<std::mutex> lock(mutex);
    auto& entry = cache[filename];
    if (entry) {
      return entry;
    }

    auto contents = read_file<std::string>(filename, Flags::Text);
    std::vector<char> buffer(contents.begin(), contents.end());
    buffer.push_back('\0');

    json::Value root;
    try {
      root.parse(buffer.data(), json::Value::ASCII);
    } catch (json::JsonParseException& e) {
      Fatal() << "Failed to parse deferred-map JSON '" << filename
              << "': " << e.errorText;
    }
    if (!root.isObject()) {
      Fatal() << "Expected top-level JSON object in deferred-map '" << filename
              << "'";
    }

    auto dmap = std::make_shared<DeferredMap>();
    std::unordered_map<Name, std::vector<size_t>> rawModLoads;
    size_t loadCounter = 0;

    IString importsKey("imports");
    for (auto& [libUri, libVal] : root.getObject()) {
      (void)libUri;
      if (!libVal || !libVal->isObject() || !libVal->has(importsKey)) {
        continue;
      }
      auto& importsVal = (*libVal)[importsKey];
      if (!importsVal || !importsVal->isObject()) {
        continue;
      }
      for (auto& [loadId, modArr] : importsVal->getObject()) {
        (void)loadId;
        if (!modArr || !modArr->isArray() || modArr->size() == 0) {
          continue;
        }
        size_t idx = loadCounter++;
        for (auto& item : modArr->getArray()) {
          if (!item || !item->isString()) {
            continue;
          }
          Name norm = normalizeModuleName(Name(item->getIString()));
          if (norm.is()) {
            rawModLoads[norm].push_back(idx);
          }
        }
      }
    }

    dmap->numLoads = loadCounter;
    dmap->numWords = (loadCounter + 63) / 64;
    for (auto& [modName, indices] : rawModLoads) {
      ModuleInfo info;
      info.bits.assign(dmap->numWords, 0);
      for (size_t idx : indices) {
        uint64_t mask = uint64_t(1) << (idx % 64);
        uint64_t& word = info.bits[idx / 64];
        if ((word & mask) == 0) {
          word |= mask;
          info.popcount++;
        }
      }
      dmap->modules.emplace(modName, std::move(info));
    }

    entry = dmap;
    return entry;
  }

  static std::shared_ptr<const DeferredMap> load(const PassOptions& options) {
    auto it = options.arguments.find("deferred-map");
    if (it == options.arguments.end() || it->second.empty()) {
      return nullptr;
    }
    return loadFromFile(it->second);
  }
};

} // namespace wasm

#endif // wasm_ir_deferred_map_h
