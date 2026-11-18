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

#ifndef wasm_ir_split_manifest_h
#define wasm_ir_split_manifest_h

#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ir/deferred-map.h"
#include "ir/module-utils.h"
#include "ir/properties.h"
#include "pass.h"
#include "support/name.h"
#include "wasm-traversal.h"
#include "wasm.h"

namespace wasm {

// Tracks secondary module function ownership loaded from a wasm-split manifest
// file passed via `--pass-arg=split-manifest@<filename>`, along with an
// optional deferred loading map passed via `--pass-arg=deferred-map@<json>`.
// An empty `Name()` represents the primary module.
struct SplitManifest {
  std::unordered_map<Name, Name> funcToModule;
  std::unordered_map<Name, Name> elemToModule;
  std::vector<Name> secondaryModules;
  std::shared_ptr<const DeferredMap> deferredMap;
  std::optional<DeferredMap::DominatorIndex> domIndex;

  bool empty() const { return funcToModule.empty() && elemToModule.empty(); }

  // Returns `Name()` for functions in the primary module, or the secondary
  // module name for functions assigned to a secondary module.
  Name getFuncOwner(Name func) const {
    if (auto it = funcToModule.find(func); it != funcToModule.end()) {
      return it->second;
    }
    return Name();
  }

  Name getElemOwner(Name elem) const {
    if (auto it = elemToModule.find(elem); it != elemToModule.end()) {
      return it->second;
    }
    return Name();
  }

  bool isPrimaryFunc(Name func) const { return !funcToModule.contains(func); }

  bool isSecondaryFunc(Name func) const { return funcToModule.contains(func); }

  // Returns true if `dom` is guaranteed to be loaded before or together with
  // `user`. When no `deferredMap` is loaded, only primary (`!dom.is()`) and
  // identical modules (`dom == user`) dominate `user`.
  bool dominates(Name dom, Name user) const {
    if (!dom.is()) {
      return true;
    }
    if (!user.is()) {
      return false;
    }
    if (dom == user) {
      return true;
    }
    if (deferredMap) {
      return deferredMap->dominates(dom, user);
    }
    return false;
  }

  uint32_t getModuleLoadCount(Name mod) const {
    if (!mod.is() || !deferredMap) {
      return 0;
    }
    Name norm = DeferredMap::normalizeModuleName(mod);
    if (auto it = deferredMap->modules.find(norm);
        it != deferredMap->modules.end()) {
      return it->second.popcount;
    }
    return 0;
  }

  static std::shared_ptr<const SplitManifest> load(const PassOptions& options) {
    auto it = options.arguments.find("split-manifest");
    if (it == options.arguments.end() || it->second.empty()) {
      return nullptr;
    }
    const auto& filename = it->second;
    std::string dmapFilename;
    if (auto dit = options.arguments.find("deferred-map");
        dit != options.arguments.end()) {
      dmapFilename = dit->second;
    }
    std::string cacheKey = filename + '\n' + dmapFilename;

    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<SplitManifest>>
      cache;
    std::lock_guard<std::mutex> lock(mutex);
    auto& entry = cache[cacheKey];
    if (entry) {
      return entry;
    }

    std::ifstream in(filename);
    if (!in.is_open()) {
      Fatal() << "Failed to open split-manifest file: " << filename;
    }

    auto manifest = std::make_shared<SplitManifest>();
    std::unordered_set<Name> seenModules;
    std::string line;
    bool newSection = true;
    Name currModule;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (line.empty()) {
        newSection = true;
        continue;
      }
      Name name = line;
      if (newSection) {
        if (name.endsWith(":")) {
          name = name.substr(0, name.size() - 1);
        }
        currModule = name;
        if (seenModules.insert(currModule).second) {
          manifest->secondaryModules.push_back(currModule);
        }
        newSection = false;
        continue;
      }
      if (line.rfind("elem:", 0) == 0) {
        manifest->elemToModule[line.substr(5)] = currModule;
        continue;
      }
      manifest->funcToModule[name] = currModule;
    }

    if (!dmapFilename.empty()) {
      manifest->deferredMap = DeferredMap::loadFromFile(dmapFilename);
      if (manifest->deferredMap) {
        manifest->domIndex.emplace(*manifest->deferredMap,
                                   manifest->secondaryModules);
      }
    }

    entry = manifest;
    return entry;
  }
};

// Computes which non-copyable globals (mutable or generative immutable globals)
// are owned by a secondary module (either a sole secondary user, or a common
// secondary dominator when a deferred map is available), so interprocedural
// passes only propagate `global.get`/`global.set` of those globals into modules
// dominated by their secondary owner.
struct NonCopyableGlobalOwners {
  std::shared_ptr<const SplitManifest> manifest;
  // Maps a non-copyable global name -> its secondary owner module name
  // (`mod.is()` is always true).
  std::unordered_map<Name, Name> secOwner;

  static bool isNonCopyableGlobal(Global* g, Module& wasm) {
    return !g->imported() &&
           (g->mutable_ ||
            (g->init && Properties::isGenerative(g->init, nullptr, wasm)));
  }

  static std::unique_ptr<NonCopyableGlobalOwners>
  compute(Module& wasm, std::shared_ptr<const SplitManifest> manifest) {
    if (!manifest) {
      return nullptr;
    }
    auto res = std::make_unique<NonCopyableGlobalOwners>();
    res->manifest = manifest;
    const DeferredMap* dmap = manifest->deferredMap.get();

    enum State : uint8_t { Unused, SingleSec, Bitset, PrimaryOrNoDom };
    struct Usage {
      State state = Unused;
      Name singleMod;
      std::vector<uint64_t> bits;

      const DeferredMap::ModuleInfo* lookupInfo(const DeferredMap* dmap,
                                                Name mod) const {
        if (!dmap) {
          return nullptr;
        }
        Name norm = DeferredMap::normalizeModuleName(mod);
        auto it = dmap->modules.find(norm);
        if (it == dmap->modules.end() || it->second.popcount == 0) {
          return nullptr;
        }
        return &it->second;
      }

      void addModule(Name mod, const DeferredMap* dmap) {
        if (state == PrimaryOrNoDom) {
          return;
        }
        if (!mod.is()) {
          state = PrimaryOrNoDom;
          bits.clear();
          return;
        }
        if (state == Unused) {
          state = SingleSec;
          singleMod = mod;
          return;
        }
        if (state == SingleSec) {
          if (singleMod == mod) {
            return;
          }
          const auto* info1 = lookupInfo(dmap, singleMod);
          const auto* info2 = lookupInfo(dmap, mod);
          if (!info1 || !info2) {
            state = PrimaryOrNoDom;
            return;
          }
          state = Bitset;
          bits = info1->bits;
          for (size_t w = 0; w < bits.size(); ++w) {
            bits[w] |= info2->bits[w];
          }
          return;
        }
        assert(state == Bitset);
        const auto* info = lookupInfo(dmap, mod);
        if (!info) {
          state = PrimaryOrNoDom;
          bits.clear();
          return;
        }
        for (size_t w = 0; w < bits.size(); ++w) {
          bits[w] |= info->bits[w];
        }
      }

      void mergeFrom(const Usage& other, const DeferredMap* dmap) {
        if (state == PrimaryOrNoDom || other.state == Unused) {
          return;
        }
        if (other.state == PrimaryOrNoDom) {
          state = PrimaryOrNoDom;
          bits.clear();
          return;
        }
        if (other.state == SingleSec) {
          addModule(other.singleMod, dmap);
          return;
        }
        assert(other.state == Bitset);
        assert(dmap);
        if (state == Unused) {
          state = Bitset;
          bits = other.bits;
          return;
        }
        if (state == SingleSec) {
          const auto* info1 = lookupInfo(dmap, singleMod);
          if (!info1) {
            state = PrimaryOrNoDom;
            return;
          }
          state = Bitset;
          bits = info1->bits;
        }
        for (size_t w = 0; w < bits.size(); ++w) {
          bits[w] |= other.bits[w];
        }
      }
    };

    std::unordered_map<Name, Usage> usages;
    usages.reserve(wasm.globals.size());

    struct GlobalRefScanner : public PostWalker<GlobalRefScanner> {
      std::unordered_set<Name>& globals;
      GlobalRefScanner(std::unordered_set<Name>& globals) : globals(globals) {}
      void visitGlobalGet(GlobalGet* curr) { globals.insert(curr->name); }
      void visitGlobalSet(GlobalSet* curr) { globals.insert(curr->name); }
    };

    ModuleUtils::ParallelFunctionAnalysis<std::unordered_set<Name>> funcScan(
      wasm, [&](Function* func, std::unordered_set<Name>& globals) {
        if (!func->imported()) {
          GlobalRefScanner(globals).walk(func->body);
        }
      });

    for (auto& func : wasm.functions) {
      if (func->imported()) {
        continue;
      }
      Name owner = manifest->getFuncOwner(func->name);
      for (Name g : funcScan.map[func.get()]) {
        usages[g].addModule(owner, dmap);
      }
    }

    auto addPrimaryNonFunc = [&](Expression* expr) {
      if (!expr) {
        return;
      }
      std::unordered_set<Name> gs;
      GlobalRefScanner(gs).walk(expr);
      for (Name g : gs) {
        usages[g].addModule(Name(), dmap);
      }
    };

    for (auto& ex : wasm.exports) {
      if (ex->kind == ExternalKind::Global) {
        usages[*ex->getInternalName()].addModule(Name(), dmap);
      }
    }
    for (auto& table : wasm.tables) {
      addPrimaryNonFunc(table->init);
    }
    for (auto& seg : wasm.dataSegments) {
      if (!seg->isPassive()) {
        addPrimaryNonFunc(seg->offset);
      }
    }
    auto addModExpr = [&](Expression* expr, Name mod) {
      if (!expr) {
        return;
      }
      std::unordered_set<Name> gs;
      GlobalRefScanner(gs).walk(expr);
      for (Name g : gs) {
        usages[g].addModule(mod, dmap);
      }
    };
    for (auto& seg : wasm.elementSegments) {
      Name segOwner =
        seg->isActive() ? manifest->getElemOwner(seg->name) : Name();
      if (!seg->isPassive()) {
        addModExpr(seg->offset, segOwner);
      }
      for (auto* item : seg->data) {
        addModExpr(item, segOwner);
      }
    }

    // Reverse topological propagation through `wasm.globals`.
    for (auto it = wasm.globals.rbegin(); it != wasm.globals.rend(); ++it) {
      Global* g = it->get();
      if (g->imported() || !g->init) {
        continue;
      }
      auto uit = usages.find(g->name);
      if (uit == usages.end() || uit->second.state == Unused) {
        continue;
      }
      const Usage parentUsage = uit->second;
      std::unordered_set<Name> deps;
      GlobalRefScanner(deps).walk(g->init);
      for (Name d : deps) {
        if (d == g->name) {
          continue;
        }
        usages[d].mergeFrom(parentUsage, dmap);
      }
    }

    for (auto& g : wasm.globals) {
      if (!isNonCopyableGlobal(g.get(), wasm)) {
        continue;
      }
      auto uit = usages.find(g->name);
      if (uit == usages.end()) {
        continue;
      }
      const auto& u = uit->second;
      if (u.state == SingleSec && u.singleMod.is()) {
        res->secOwner[g->name] = u.singleMod;
      } else if (u.state == Bitset && manifest->domIndex) {
        if (auto cand =
              manifest->domIndex->findSecondaryDominatorFromBits(u.bits)) {
          res->secOwner[g->name] = cand->origName;
        }
      }
    }

    return res;
  }

  bool canEmitInFunc(Name global, Name func) const {
    if (auto it = secOwner.find(global); it != secOwner.end()) {
      return manifest->dominates(it->second, manifest->getFuncOwner(func));
    }
    return true;
  }
};

} // namespace wasm

#endif // wasm_ir_split_manifest_h
