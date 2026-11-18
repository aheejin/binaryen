/*
 * Copyright 2020 WebAssembly Community Group participants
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

// The process of module splitting involves these steps:
//
//   1. Create the new secondary modules.
//
//   2. Move the deferred functions from the primary to each of the secondary
//      modules.
//
//   3. For any secondary function exported from the primary module, export in
//      its place a trampoline function that makes an indirect call to its
//      placeholder function (and eventually to the original secondary
//      function), allocating a new table slot for the placeholder if necessary.
//
//   4. Export globals, tags, tables, and memories from the primary module and
//      import them in the secondary modules. If possible, move those module
//      items instead to the secondary modules.
//
//   5. Replace all references to each secondary module's functions in the
//      primary module's and each other secondary module's table segments with
//      references to imported placeholder functions.
//
//   6. Rewrite direct calls from primary functions to secondary functions to be
//      indirect calls to their placeholder functions (and eventually to their
//      original secondary functions), allocating new table slots for the
//      placeholders if necessary.
//
//   7. For each primary function directly called from a secondary function,
//      export the primary function if it is not already exported and import it
//      into each secondary module using it.
//
//   8. For each secondary module, create new dispatch table segments in the
//      module that will replace all the placeholder function references in the
//      table with references to their corresponding secondary functions upon
//      instantiation.
//
// Functions can be used or referenced three ways in a WebAssembly module: they
// can be exported, called, or referenced with ref.func. The above procedure
// introduces a layer of indirection to each of those mechanisms that removes
// all references to secondary functions from the primary module but restores
// the original program's semantics once the secondary modules are instantiated.
//
// The code as currently written makes a couple assumptions about the module
// that is being split:
//
//   1. It assumes that mutable-globals is allowed. This could be worked around
//      by introducing wrapper functions for globals and rewriting secondary
//      code that accesses them, but now that mutable-globals is shipped on all
//      browsers, hopefully that extra complexity won't be necessary.
//
//   2. It assumes that either all table segment offsets are constants or there
//      is exactly one segment that may have a non-constant offset. It also
//      assumes that all segments are dispatch segments.
//
//   3. It assumes that if exact function references are required for validity
//      (because they are stored in a local with an exact function type, for
//      example), then custom descriptors are allowed so primary functions can
//      be imported exactly. This could be worked around by removing exactness
//      from the IR before splitting.
//
#include "ir/module-splitting.h"
#include "ir/effects.h"
#include "ir/find_all.h"
#include "ir/module-utils.h"
#include "ir/names.h"
#include "ir/properties.h"
#include "support/small_vector.h"
#include "support/stdckdint.h"
#include "wasm-builder.h"
#include "wasm.h"

namespace wasm::ModuleSplitting {

namespace {

template<class F> void forEachElement(Module& module, F f) {
  ModuleUtils::iterActiveElementSegments(module, [&](ElementSegment* segment) {
    Name base;
    Index offset = 0;
    if (auto* c = segment->offset->dynCast<Const>()) {
      offset = c->value.getInteger();
    } else if (auto* g = segment->offset->dynCast<GlobalGet>()) {
      base = g->name;
    }
    for (Index i = 0; i < segment->data.size(); ++i) {
      f(segment->table, base, offset + i, segment->data[i]);
    }
  });
}

struct TableSlotManager {
  struct Slot {
    Name tableName;

    // If `global` is empty, then this slot is at a statically known index.
    Name global;
    Index index = 0;

    // Generate code to compute the index of this table slot
    Expression* makeExpr(Module& module);
  };
  Module& module;
  const std::vector<std::unique_ptr<Module>>& secondaries;
  Table* dispatchTable = nullptr;
  ElementSegment* dispatchSegment = nullptr;
  Slot dispatchBase;
  std::map<Name, Slot> funcIndices;
  std::vector<ElementSegment*> dispatchTableSegments;

  TableSlotManager(Module& module,
                   const std::vector<std::unique_ptr<Module>>& secondaries);

  Table* makeTable();
  ElementSegment* makeElementSegment();

  // Returns the table index for `func`, allocating a new index if necessary.
  Slot getSlot(Name func, HeapType type);
  void addSlot(Name func, Slot slot);
};

Expression* TableSlotManager::Slot::makeExpr(Module& module) {
  Builder builder(module);
  auto* table = module.getTable(tableName);
  auto makeIndex = [&]() {
    return builder.makeConst(Literal::makeFromInt32(index, table->addressType));
  };
  if (global) {
    Expression* getBase = builder.makeGlobalGet(global, table->addressType);
    auto addOp = table->is64() ? AddInt64 : AddInt32;
    return index == 0 ? getBase
                      : builder.makeBinary(addOp, getBase, makeIndex());
  } else {
    return makeIndex();
  }
}

void TableSlotManager::addSlot(Name func, Slot slot) {
  // Ignore functions that already have slots.
  funcIndices.insert({func, slot});
}

TableSlotManager::TableSlotManager(
  Module& module, const std::vector<std::unique_ptr<Module>>& secondaries)
  : module(module), secondaries(secondaries) {
  // If possible, just create a new table to manage all primary-to-secondary
  // calls lazily. Do not reuse slots for functions that will already be in
  // existing tables, since that is not correct in the face of table mutations.
  // However, do not do this for emscripten; its loader code (and dynamic
  // loading in particular) do not support this yet.
  // TODO: Reduce overhead by creating a separate table for each function type
  // if WasmGC is enabled.
  Export* emscriptenTableExport =
    module.getExportOrNull("__indirect_function_table");
  Table* singletonTable =
    module.tables.size() == 1 ? module.tables[0].get() : nullptr;
  bool emscriptenTableImport =
    singletonTable && singletonTable->imported() &&
    singletonTable->module == "env" &&
    singletonTable->base == "__indirect_function_table";

  if (module.features.hasReferenceTypes() && !emscriptenTableExport &&
      !emscriptenTableImport) {
    return;
  }

  // TODO: Reject or handle passive element segments
  auto funcref = Type(HeapType::func, Nullable);
  auto it = std::find_if(
    module.tables.begin(),
    module.tables.end(),
    [&](std::unique_ptr<Table>& table) { return table->type == funcref; });
  if (it == module.tables.end()) {
    // There is no indirect function table, so we will create one lazily.
    return;
  }

  dispatchTable = it->get();
  ModuleUtils::iterTableSegments(
    module, dispatchTable->name, [&](ElementSegment* segment) {
      dispatchTableSegments.push_back(segment);
    });

  if (dispatchTableSegments.empty()) {
    // There are no dispatch segments, so we will lazily create one and start
    // filling it at index 0.
    dispatchBase = {dispatchTable->name, Name(), 0};
  } else if (dispatchTableSegments.size() == 1 &&
             dispatchTableSegments[0]->type == funcref &&
             !dispatchTableSegments[0]->offset->is<Const>()) {
    // If there is exactly one table segment and that segment has a non-constant
    // offset, append new items to the end of that segment. In all other cases,
    // append new items at constant offsets after all existing items at constant
    // offsets.
    assert(dispatchTableSegments[0]->offset->is<GlobalGet>() &&
           "Unexpected initializer instruction");
    dispatchSegment = dispatchTableSegments[0];
    dispatchBase = {dispatchTable->name,
                    dispatchTableSegments[0]->offset->cast<GlobalGet>()->name,
                    0};
  } else {
    // Finds the segment with the highest occupied table slot so that new items
    // can be inserted contiguously at the end of it without accidentally
    // overwriting any other items. TODO: be more clever about filling gaps in
    // the table, if that is ever useful.
    Index maxIndex = 0;
    for (auto& segment : dispatchTableSegments) {
      assert(segment->offset->is<Const>() &&
             "Unexpected non-const segment offset with multiple segments");
      Index segmentBase = segment->offset->cast<Const>()->value.getInteger();
      if (segmentBase + segment->data.size() >= maxIndex) {
        maxIndex = segmentBase + segment->data.size();
        dispatchSegment = segment;
        dispatchBase = {dispatchTable->name, Name(), segmentBase};
      }
    }
  }

  // Initialize funcIndices with the functions already in the table.
  forEachElement(module,
                 [&](Name table, Name base, Index offset, Expression* elem) {
                   if (auto* func = elem->dynCast<RefFunc>()) {
                     addSlot(func->func, {table, base, offset});
                   }
                 });
}

Table* TableSlotManager::makeTable() {
  // Because the dispatch table will be imported in secondary modules, its name
  // should not collide with any existing tables in primary and secondary
  // modules.
  std::unordered_set<Name> secondaryTableNames;
  for (auto& secondary : secondaries) {
    for (auto& table : secondary->tables) {
      secondaryTableNames.insert(table->name);
    }
  }
  Name name = Names::getValidName("0", [&](Name test) {
    if (module.getTableOrNull(test)) {
      return false;
    }
    if (secondaryTableNames.contains(test)) {
      return false;
    }
    return true;
  });
  return module.addTable(Builder::makeTable(name));
}

ElementSegment* TableSlotManager::makeElementSegment() {
  Builder builder(module);
  Expression* offset =
    builder.makeConst(Literal::makeFromInt32(0, dispatchTable->addressType));
  return module.addElementSegment(Builder::makeElementSegment(
    Names::getValidElementSegmentName(module, Name::fromInt(0)),
    dispatchTable->name,
    offset));
}

TableSlotManager::Slot TableSlotManager::getSlot(Name func, HeapType type) {
  auto slotIt = funcIndices.find(func);
  if (slotIt != funcIndices.end()) {
    return slotIt->second;
  }

  // If there are no segments yet, allocate one.
  if (dispatchSegment == nullptr) {
    if (dispatchTable == nullptr) {
      dispatchTable = makeTable();
      dispatchBase = {dispatchTable->name, Name(), 0};
    }

    // None of the existing segments should refer to the dispatch table
    assert(std::all_of(module.elementSegments.begin(),
                       module.elementSegments.end(),
                       [&](std::unique_ptr<ElementSegment>& segment) {
                         return segment->table != dispatchTable->name;
                       }));

    dispatchSegment = makeElementSegment();
  }

  Slot newSlot = {dispatchBase.tableName,
                  dispatchBase.global,
                  dispatchBase.index + Index(dispatchSegment->data.size())};

  Builder builder(module);
  auto funcType = Type(type, NonNullable, Inexact);
  dispatchSegment->data.push_back(builder.makeRefFunc(func, funcType));

  addSlot(func, newSlot);
  if (dispatchTable->initial <= newSlot.index) {
    dispatchTable->initial = newSlot.index + 1;
    // TODO: handle the dispatch table not being the dylink table (#3823)
    if (module.dylinkSection) {
      module.dylinkSection->tableSize = dispatchTable->initial;
    }
  }
  if (dispatchTable->max <= newSlot.index) {
    dispatchTable->max = newSlot.index + 1;
  }
  return newSlot;
}

// Module items ownership tracking

struct ModuleSplitter;

// A tracker that, given a module element, tracks which module is its owner,
// i.e., where the element should be placed, and the list of secondary modules
// using this element.
struct OwnershipTracker {
  ModuleSplitter& splitter;
  Module& primary;

  OwnershipTracker(ModuleSplitter& splitter, Module& primary)
    : splitter(splitter), primary(primary) {}

  struct ItemInfo {
    SmallVector<Module*, 2> usingSecondaries;
    bool usedByPrimary = false;
  };

  std::unordered_map<Name, ItemInfo> functions;
  std::unordered_map<Name, ItemInfo> tables;
  std::unordered_map<Name, ItemInfo> memories;
  std::unordered_map<Name, ItemInfo> globals;
  std::unordered_map<Name, ItemInfo> tags;
  std::unordered_map<Name, ItemInfo> dataSegments;
  std::unordered_map<Name, ItemInfo> elementSegments;

  template<typename T> std::unordered_map<Name, ItemInfo>& getMap() {
    if constexpr (std::is_same_v<T, Function>) {
      return functions;
    } else if constexpr (std::is_same_v<T, Table>) {
      return tables;
    } else if constexpr (std::is_same_v<T, Memory>) {
      return memories;
    } else if constexpr (std::is_same_v<T, Global>) {
      return globals;
    } else if constexpr (std::is_same_v<T, Tag>) {
      return tags;
    } else if constexpr (std::is_same_v<T, DataSegment>) {
      return dataSegments;
    } else {
      static_assert(std::is_same_v<T, ElementSegment>,
                    "Unsupported module item type");
      return elementSegments;
    }
  }

  template<typename T> void insert(Name name, Module* module) {
    insertImpl(name, module, getMap<T>());
  }

  void insertImpl(Name name,
                  Module* module,
                  std::unordered_map<Name, ItemInfo>& map) {
    auto& info = map[name];
    if (module == &primary) {
      info.usedByPrimary = true;
    } else {
      auto& vec = info.usingSecondaries;
      if (std::find(vec.begin(), vec.end(), module) == vec.end()) {
        vec.push_back(module);
      }
    }
  }

  Module* getOwnerImpl(const ItemInfo& info);

  // Figure out which module is the 'owner' of this item. If it is used by a
  // single secondary module, that secondary module is the owner. If a deferred
  // loading map is available and a secondary module dominates all using
  // secondary modules, that dominator is the owner. Otherwise, the primary
  // module is the owner.
  template<typename T> Module* getOwner(Name name) {
    auto& map = getMap<T>();
    auto it = map.find(name);
    if (it == map.end()) {
      return nullptr;
    }
    return getOwnerImpl(it->second);
  }

  template<typename T>
  const SmallVector<Module*, 2>& getUsingSecondaries(Name name) {
    auto& map = getMap<T>();
    auto it = map.find(name);
    if (it != map.end()) {
      return it->second.usingSecondaries;
    }
    static SmallVector<Module*, 2> empty;
    return empty;
  }

  template<typename T> bool isUnused(Name name) {
    return !getMap<T>().contains(name);
  }

  template<typename T> bool isUsedByPrimary(Name name) {
    auto& map = getMap<T>();
    auto it = map.find(name);
    if (it != map.end()) {
      return it->second.usedByPrimary;
    }
    return false;
  }

  template<typename T> bool usedBySingleSecondary(Name name) {
    auto& map = getMap<T>();
    auto it = map.find(name);
    if (it != map.end()) {
      return !it->second.usedByPrimary &&
             it->second.usingSecondaries.size() == 1;
    }
    return false;
  }
};

struct ModuleSplitter {
  const Config& config;
  std::optional<DeferredMap::DominatorIndex> domIndex;
  std::vector<std::unique_ptr<Module>> secondaries;
  std::unordered_map<Module*, Index> secondaryToIndex;
  std::vector<std::set<Name>> plannedSecondaryFuncs;

  Module& primary;

  std::unordered_set<Name> primaryFuncs;
  std::unordered_set<Name> allSecondaryFuncs;
  std::unordered_map<Name, Index> funcToSecondaryIndex;
  std::unordered_map<Name, Index> elemToSecondaryIndex;

  TableSlotManager tableManager;

  Names::MinifiedNameGenerator minified;

  // Global set of export names used across primary and secondary modules so
  // exports into a flat shared `importNamespace` never collide.
  std::unordered_set<Name> allUsedExportNames;

  // Per-module map from internal function names to their export names.
  std::unordered_map<Module*, std::unordered_map<Name, Name>> exportedFuncs;

  // Per-module map from <Kind, InternalName> to their export names for
  // non-function items.
  std::unordered_map<Module*,
                     std::unordered_map<std::pair<ExternalKind, Name>, Name>>
    exportedItems;

  struct PendingSecondaryExport {
    Module* defModule;
    Export* ex;
    std::vector<Importable*> imports;
  };
  std::vector<PendingSecondaryExport> pendingSecondaryExports;
  std::unordered_map<Name, size_t> tempNameToPendingIdx;

  // For each table, map placeholder indices to the names of the functions they
  // replace.
  std::unordered_map<Name, std::map<size_t, Name>> placeholderMap;

  // Map from <owner module, original secondary function name> to its trampoline
  std::unordered_map<std::pair<Module*, Name>, Name> trampolineMap;

  void shareDispatchTable(Module* secondary);

  // Initialization helpers
  static std::unique_ptr<Module> initSecondary(const Module& primary);
  void initPrimaryExports();

  // Dominance helpers
  bool moduleDominates(Module* dom, Module* user) const;
  template<typename Range> Module* findDominatorModule(const Range& mods);

  // Export/import helpers
  Name allocateExportName(const std::string& genericName);
  void exportImportFunction(Module& defModule,
                            Name func,
                            const std::set<Module*>& modules);
  void makeImportExport(Module& defModule,
                        Importable& defItem,
                        Importable& importItem,
                        const std::string& genericExportName,
                        ExternalKind kind);
  Name getTrampoline(Module& ownerMod, Name funcName);
  void finalizeSecondaryExportNames();
  void fixupImportedFuncExactness(Module& mod);

  OwnershipTracker tracker;

  void computeUsedItems();

  // Main splitting steps
  void classifyFunctions();
  void moveSecondaryFunctions();
  void splitStartFunction();
  void thunkExportedSecondaryFunctions();
  void shareImportableItems();
  void indirectReferencesToSecondaryFunctions();
  void indirectCallsToSecondaryFunctions();
  void exportImportCalledPrimaryFunctions();
  void setupTablePatching();

  ModuleSplitter(Module& primary, const Config& config)
    : config(config), primary(primary), tableManager(primary, secondaries),
      minified(config.usePlaceholders),
      tracker(*this, primary) {
    if (config.deferredMap) {
      domIndex.emplace(*config.deferredMap, config.secondaryNames);
    }
    initPrimaryExports();
    classifyFunctions();
    moveSecondaryFunctions();
    splitStartFunction();
    thunkExportedSecondaryFunctions();
    shareImportableItems();
    indirectReferencesToSecondaryFunctions();
    indirectCallsToSecondaryFunctions();
    exportImportCalledPrimaryFunctions();
    setupTablePatching();
    finalizeSecondaryExportNames();
    fixupImportedFuncExactness(primary);
    for (auto& sec : secondaries) {
      fixupImportedFuncExactness(*sec);
    }
  }
};

Module* OwnershipTracker::getOwnerImpl(const ItemInfo& info) {
  if (info.usedByPrimary) {
    return &primary;
  }
  if (info.usingSecondaries.size() == 1) {
    return info.usingSecondaries[0];
  }
  return splitter.findDominatorModule(info.usingSecondaries);
}

bool ModuleSplitter::moduleDominates(Module* dom, Module* user) const {
  if (dom == &primary) {
    return true;
  }
  if (user == &primary) {
    return false;
  }
  if (dom == user) {
    return true;
  }
  if (!config.deferredMap) {
    return false;
  }
  return config.deferredMap->dominates(
    config.secondaryNames.at(secondaryToIndex.at(dom)),
    config.secondaryNames.at(secondaryToIndex.at(user)));
}

template<typename Range>
Module* ModuleSplitter::findDominatorModule(const Range& mods) {
  SmallVector<Module*, 4> secs;
  for (Module* m : mods) {
    if (m == &primary) {
      return &primary;
    }
    if (std::find(secs.begin(), secs.end(), m) == secs.end()) {
      secs.push_back(m);
    }
  }
  if (secs.empty()) {
    return nullptr;
  }
  if (secs.size() == 1) {
    return secs[0];
  }
  if (domIndex) {
    SmallVector<Name, 4> names;
    names.reserve(secs.size());
    for (Module* m : secs) {
      names.push_back(config.secondaryNames.at(secondaryToIndex.at(m)));
    }
    if (auto cand = domIndex->findSecondaryDominator(names)) {
      return secondaries.at(cand->id).get();
    }
  }
  return &primary;
}

std::unique_ptr<Module> ModuleSplitter::initSecondary(const Module& primary) {
  // Create the secondary module and copy trivial properties.
  auto secondary = std::make_unique<Module>();
  secondary->features = primary.features;
  secondary->hasFeaturesSection = primary.hasFeaturesSection;
  return secondary;
}

void ModuleSplitter::classifyFunctions() {
  // Segments cannot be imported or exported across modules. However, if a
  // passive data or element segment is only referenced by functions belonging
  // to a single secondary module, both the functions and the passive segment
  // can safely move together to that secondary module. Only functions
  // referencing segments shared across multiple modules (or active segments
  // that remain in the primary module) must be forced into the primary module.
  struct ReferencedSegments {
    SmallVector<Name, 2> dataSegs;
    SmallVector<Name, 2> elemSegs;
  };
  ModuleUtils::ParallelFunctionAnalysis<ReferencedSegments>
    segmentReferrerCollector(
      primary, [&](Function* func, ReferencedSegments& refs) {
        if (func->imported()) {
          return;
        }

        struct SegmentReferrerCollector
          : PostWalker<SegmentReferrerCollector,
                       UnifiedExpressionVisitor<SegmentReferrerCollector>> {
          ReferencedSegments& refs;
          SegmentReferrerCollector(ReferencedSegments& refs) : refs(refs) {}

          void visitExpression(Expression* curr) {
#define DELEGATE_ID curr->_id
#define DELEGATE_START(id) [[maybe_unused]] auto* cast = curr->cast<id>();
#define DELEGATE_GET_FIELD(id, field) cast->field
#define DELEGATE_FIELD_TYPE(id, field)
#define DELEGATE_FIELD_HEAPTYPE(id, field)
#define DELEGATE_FIELD_CHILD(id, field)
#define DELEGATE_FIELD_OPTIONAL_CHILD(id, field)
#define DELEGATE_FIELD_INT(id, field)
#define DELEGATE_FIELD_LITERAL(id, field)
#define DELEGATE_FIELD_NAME(id, field)
#define DELEGATE_FIELD_SCOPE_NAME_DEF(id, field)
#define DELEGATE_FIELD_SCOPE_NAME_USE(id, field)
#define DELEGATE_FIELD_ADDRESS(id, field)

#define DELEGATE_FIELD_NAME_KIND(id, field, kind)                              \
  if (cast->field.is()) {                                                      \
    if (kind == ModuleItemKind::DataSegment) {                                 \
      refs.dataSegs.push_back(cast->field);                                    \
    } else if (kind == ModuleItemKind::ElementSegment) {                       \
      refs.elemSegs.push_back(cast->field);                                    \
    }                                                                          \
  }

#include "wasm-delegations-fields.def"
          }
        };
        SegmentReferrerCollector(refs).walkFunction(func);
      });

  // 0 = primary, 1 + i = secondary i.
  std::unordered_map<Name, Index> plannedOwner;
  for (Index i = 0; i < config.secondaryFuncs.size(); ++i) {
    for (Name fn : config.secondaryFuncs[i]) {
      if (fn != primary.start) {
        plannedOwner[fn] = i + 1;
      }
    }
  }
  if (!config.usePlaceholders) {
    for (Index i = 0; i < config.secondaryElems.size(); ++i) {
      for (Name elem : config.secondaryElems[i]) {
        if (auto* seg = primary.getElementSegmentOrNull(elem);
            seg && seg->isActive() && !seg->type.isFunction()) {
          elemToSecondaryIndex[elem] = i;
        }
      }
    }
  }

  std::unordered_set<Name> activeDataSegs;
  for (auto& seg : primary.dataSegments) {
    if (!seg->isPassive()) {
      activeDataSegs.insert(seg->name);
    }
  }
  std::unordered_set<Name> activeElemSegs;
  for (auto& seg : primary.elementSegments) {
    if (!seg->isPassive()) {
      activeElemSegs.insert(seg->name);
    }
  }

  // Collect secondary functions directly called from `primary.start` so we
  // never move a secondary start function to a different secondary module.
  std::unordered_set<Name> startCallees;
  if (primary.start.is()) {
    if (Function* sf = primary.getFunctionOrNull(primary.start);
        sf && !sf->imported() && sf->body) {
      for (auto* c : FindAll<Call>(sf->body).list) {
        if (!c->isReturn && c->operands.empty() && c->type == Type::none) {
          startCallees.insert(c->target);
        }
      }
    }
  }

  // Fixpoint: any segment referenced by more than one module forces all its
  // referrer functions into their common secondary dominator (if `domIndex` is
  // available and none of the referrers are in primary/active), or into the
  // primary module (0) otherwise.
  auto resolveSegOwner = [&](const auto& mods) -> Index {
    for (Index m : mods) {
      if (m == 0) {
        return 0;
      }
    }
    if (mods.empty()) {
      return 0;
    }
    if (mods.size() == 1) {
      return mods[0];
    }
    if (domIndex) {
      SmallVector<Name, 4> names;
      names.reserve(mods.size());
      for (Index m : mods) {
        names.push_back(config.secondaryNames.at(m - 1));
      }
      if (auto cand = domIndex->findSecondaryDominator(names)) {
        return cand->id + 1;
      }
    }
    return 0;
  };

  bool changed = true;
  while (changed) {
    changed = false;
    std::unordered_map<Name, SmallVector<Index, 2>> dataUsers;
    std::unordered_map<Name, SmallVector<Index, 2>> elemUsers;
    auto record = [](std::unordered_map<Name, SmallVector<Index, 2>>& map,
                     Name seg,
                     Index mod) {
      auto& vec = map[seg];
      if (std::find(vec.begin(), vec.end(), mod) == vec.end()) {
        vec.push_back(mod);
      }
    };
    for (Name s : activeDataSegs) {
      record(dataUsers, s, 0);
    }
    for (Name s : activeElemSegs) {
      if (auto it = elemToSecondaryIndex.find(s);
          it != elemToSecondaryIndex.end()) {
        record(elemUsers, s, it->second + 1);
      } else {
        record(elemUsers, s, 0);
      }
    }
    for (auto& func : primary.functions) {
      if (func->imported()) {
        continue;
      }
      Index mod = 0;
      if (auto it = plannedOwner.find(func->name); it != plannedOwner.end()) {
        mod = it->second;
      }
      const auto& refs = segmentReferrerCollector.map[func.get()];
      for (Name s : refs.dataSegs) {
        record(dataUsers, s, mod);
      }
      for (Name s : refs.elemSegs) {
        record(elemUsers, s, mod);
      }
    }

    std::unordered_map<Name, Index> dataOwner;
    for (auto& [seg, users] : dataUsers) {
      dataOwner[seg] = resolveSegOwner(users);
    }
    std::unordered_map<Name, Index> elemOwner;
    for (auto& [seg, users] : elemUsers) {
      elemOwner[seg] = resolveSegOwner(users);
    }

    for (auto& func : primary.functions) {
      if (func->imported()) {
        continue;
      }
      auto it = plannedOwner.find(func->name);
      if (it == plannedOwner.end() || it->second == 0) {
        continue;
      }
      const auto& refs = segmentReferrerCollector.map[func.get()];
      if (refs.dataSegs.empty() && refs.elemSegs.empty()) {
        continue;
      }
      SmallVector<Index, 4> reqMods;
      reqMods.push_back(it->second);
      auto addReq = [&](Index m) {
        if (std::find(reqMods.begin(), reqMods.end(), m) == reqMods.end()) {
          reqMods.push_back(m);
        }
      };
      for (Name s : refs.dataSegs) {
        addReq(dataOwner[s]);
      }
      for (Name s : refs.elemSegs) {
        addReq(elemOwner[s]);
      }
      Index newOwner = resolveSegOwner(reqMods);
      if (newOwner != it->second && startCallees.contains(func->name)) {
        newOwner = 0;
      }
      if (newOwner != it->second) {
        it->second = newOwner;
        changed = true;
      }
    }
  }

  plannedSecondaryFuncs.assign(config.secondaryFuncs.size(), {});
  for (auto& func : primary.functions) {
    if (func->imported()) {
      continue;
    }
    auto it = plannedOwner.find(func->name);
    if (it == plannedOwner.end() || it->second == 0) {
      primaryFuncs.insert(func->name);
    } else {
      assert(func->name != primary.start && "The start function must be kept");
      allSecondaryFuncs.insert(func->name);
      plannedSecondaryFuncs.at(it->second - 1).insert(func->name);
    }
  }
}

void ModuleSplitter::initPrimaryExports() {
  for (auto& ex : primary.exports) {
    allUsedExportNames.insert(ex->name);
    if (ex->kind == ExternalKind::Function) {
      exportedFuncs[&primary][*ex->getInternalName()] = ex->name;
    } else if (auto* name = ex->getInternalName()) {
      exportedItems[&primary][std::make_pair(ex->kind, *name)] = ex->name;
    }
  }
}

Name ModuleSplitter::allocateExportName(const std::string& genericName) {
  Name exportName;
  if (config.minimizeNewExportNames) {
    do {
      exportName = config.newExportPrefix + minified.getName();
    } while (allUsedExportNames.contains(exportName));
  } else {
    exportName = Names::getValidName(
      config.newExportPrefix + genericName,
      [&](Name test) { return !allUsedExportNames.contains(test); },
      allUsedExportNames.size());
  }
  allUsedExportNames.insert(exportName);
  return exportName;
}

void ModuleSplitter::makeImportExport(Module& defModule,
                                      Importable& defItem,
                                      Importable& importItem,
                                      const std::string& genericExportName,
                                      ExternalKind kind) {
  importItem.name = defItem.name;
  importItem.hasExplicitName = defItem.hasExplicitName;
  importItem.module = config.importNamespace;
  auto& modExports = exportedItems[&defModule];
  auto exportIt = modExports.find({kind, defItem.name});
  if (exportIt != modExports.end()) {
    importItem.base = exportIt->second;
    if (auto pit = tempNameToPendingIdx.find(exportIt->second);
        pit != tempNameToPendingIdx.end()) {
      pendingSecondaryExports[pit->second].imports.push_back(&importItem);
    }
  } else if (config.minimizeNewExportNames && &defModule != &primary) {
    size_t idx = pendingSecondaryExports.size();
    Name tempName = std::string("__sec_exp_") + std::to_string(idx);
    auto* ex = defModule.addExport(
      std::make_unique<Export>(tempName, kind, defItem.name));
    importItem.base = tempName;
    modExports[{kind, defItem.name}] = tempName;
    tempNameToPendingIdx[tempName] = idx;
    pendingSecondaryExports.push_back({&defModule, ex, {&importItem}});
  } else {
    Name exportName = allocateExportName(genericExportName);
    defModule.addExport(
      std::make_unique<Export>(exportName, kind, defItem.name));
    importItem.base = exportName;
    modExports[{kind, defItem.name}] = exportName;
  }
}

void ModuleSplitter::exportImportFunction(Module& defModule,
                                          Name funcName,
                                          const std::set<Module*>& modules) {
  bool anyUser = false;
  for (auto* m : modules) {
    if (m != &defModule) {
      anyUser = true;
      break;
    }
  }
  if (!anyUser) {
    return;
  }

  Name exportName;
  auto& modExports = exportedFuncs[&defModule];
  auto exportIt = modExports.find(funcName);
  if (exportIt != modExports.end()) {
    exportName = exportIt->second;
  } else if (config.minimizeNewExportNames && &defModule != &primary) {
    size_t idx = pendingSecondaryExports.size();
    exportName = std::string("__sec_exp_") + std::to_string(idx);
    auto* ex = defModule.addExport(
      Builder::makeExport(exportName, funcName, ExternalKind::Function));
    modExports[funcName] = exportName;
    tempNameToPendingIdx[exportName] = idx;
    pendingSecondaryExports.push_back({&defModule, ex, {}});
  } else {
    exportName = allocateExportName(funcName.toString());
    defModule.addExport(
      Builder::makeExport(exportName, funcName, ExternalKind::Function));
    modExports[funcName] = exportName;
  }

  auto pit = tempNameToPendingIdx.find(exportName);
  auto* defFunc = defModule.getFunction(funcName);
  for (auto* userMod : modules) {
    if (userMod == &defModule) {
      continue;
    }
    if (userMod->getFunctionOrNull(funcName) == nullptr) {
      auto func = Builder::makeFunction(funcName, defFunc->type, {});
      func->hasExplicitName = defFunc->hasExplicitName;
      func->module = config.importNamespace;
      func->base = exportName;
      func->type = func->type.withInexactIfNoCustomDescs(userMod->features);
      auto* added = userMod->addFunction(std::move(func));
      if (pit != tempNameToPendingIdx.end()) {
        pendingSecondaryExports[pit->second].imports.push_back(added);
      }
    }
  }
}

void ModuleSplitter::finalizeSecondaryExportNames() {
  if (pendingSecondaryExports.empty()) {
    return;
  }
  std::unordered_set<Module*> dirtyModules;
  for (auto& pending : pendingSecondaryExports) {
    Name realName = allocateExportName("");
    pending.ex->name = realName;
    dirtyModules.insert(pending.defModule);
    for (auto* imp : pending.imports) {
      imp->base = realName;
    }
  }
  for (Module* m : dirtyModules) {
    m->updateMaps();
  }
}

void ModuleSplitter::moveSecondaryFunctions() {
  // Move the classified functions from the primary to the secondary modules.
  for (Index i = 0; i < config.secondaryFuncs.size(); ++i) {
    auto secondary = initSecondary(primary);
    for (auto funcName : plannedSecondaryFuncs[i]) {
      auto* func = primary.getFunction(funcName);
      ModuleUtils::copyFunction(func, *secondary);
      primary.removeFunction(funcName);
      funcToSecondaryIndex[funcName] = secondaries.size();
    }
    secondaryToIndex[secondary.get()] = secondaries.size();
    secondaries.push_back(std::move(secondary));
  }
}

void ModuleSplitter::splitStartFunction() {
  if (!primary.start.is()) {
    return;
  }
  Function* startFunc = primary.getFunction(primary.start);
  if (startFunc->imported() || !startFunc->body) {
    return;
  }

  // Map every secondary function in the split configuration (including
  // functions forced to remain in `primaryFuncs` by `classifyFunctions()`, e.g.
  // because they reference segments) to its target secondary index.
  std::unordered_map<Name, Index> origSecIndex;
  for (Index i = 0; i < config.secondaryFuncs.size(); ++i) {
    for (Name fn : config.secondaryFuncs[i]) {
      if (fn == primary.start) {
        continue;
      }
      if (allSecondaryFuncs.contains(fn)) {
        origSecIndex[fn] = funcToSecondaryIndex.at(fn);
      } else if (primaryFuncs.contains(fn)) {
        origSecIndex[fn] = i;
      }
    }
  }

  auto isSplittableStartCall = [&](Expression* expr) -> Call* {
    auto* call = expr->dynCast<Call>();
    if (call && !call->isReturn && call->operands.empty() &&
        call->type == Type::none && origSecIndex.contains(call->target)) {
      return call;
    }
    return nullptr;
  };

  std::map<Index, std::vector<Name>> secStartCalls;
  if (auto* call = isSplittableStartCall(startFunc->body)) {
    secStartCalls[origSecIndex.at(call->target)].push_back(call->target);
    startFunc->body = Builder(primary).makeNop();
  } else if (auto* block = startFunc->body->dynCast<Block>();
             block && !block->name.is() && block->type == Type::none) {
    ExpressionList remaining(primary.allocator);
    for (auto* item : block->list) {
      if (auto* call = isSplittableStartCall(item)) {
        secStartCalls[origSecIndex.at(call->target)].push_back(call->target);
      } else {
        remaining.push_back(item);
      }
    }
    if (secStartCalls.empty()) {
      return;
    }
    if (remaining.empty()) {
      startFunc->body = Builder(primary).makeNop();
    } else if (remaining.size() == 1) {
      startFunc->body = remaining[0];
    } else {
      block->list.swap(remaining);
    }
  } else {
    return;
  }

  if (startFunc->body->is<Nop>()) {
    Name oldStart = primary.start;
    primary.start = Name();
    bool referenced = exportedFuncs[&primary].contains(oldStart);
    auto checkModule = [&](Module& m) {
      for (auto& f : m.functions) {
        if (f->imported() || f->name == oldStart) {
          continue;
        }
        for (auto* c : FindAll<Call>(f->body).list) {
          if (c->target == oldStart) {
            referenced = true;
          }
        }
        for (auto* r : FindAll<RefFunc>(f->body).list) {
          if (r->func == oldStart) {
            referenced = true;
          }
        }
      }
    };
    if (!referenced) {
      for (auto& g : primary.globals) {
        if (g->init) {
          for (auto* r : FindAll<RefFunc>(g->init).list) {
            if (r->func == oldStart) {
              referenced = true;
            }
          }
        }
      }
      for (auto& seg : primary.elementSegments) {
        for (auto* item : seg->data) {
          for (auto* r : FindAll<RefFunc>(item).list) {
            if (r->func == oldStart) {
              referenced = true;
            }
          }
        }
      }
    }
    if (!referenced) {
      checkModule(primary);
      for (auto& sec : secondaries) {
        checkModule(*sec);
      }
    }
    if (!referenced) {
      primary.removeFunction(oldStart);
      primaryFuncs.erase(oldStart);
    }
  }

  for (auto& [secIdx, funcs] : secStartCalls) {
    Module& secondary = *secondaries.at(secIdx);
    if (funcs.size() == 1 && allSecondaryFuncs.contains(funcs[0])) {
      secondary.start = funcs[0];
    } else {
      Builder builder(secondary);
      Expression* body = nullptr;
      if (funcs.size() == 1) {
        body = builder.makeCall(funcs[0], {}, Type::none);
      } else {
        auto* block = builder.makeBlock();
        for (Name fn : funcs) {
          block->list.push_back(builder.makeCall(fn, {}, Type::none));
        }
        body = block;
      }
      Name wrapperName = Names::getValidFunctionName(secondary, "start");
      auto wrapper = Builder::makeFunction(
        wrapperName,
        Type(Signature(Type::none, Type::none), NonNullable, Exact),
        {},
        body);
      secondary.addFunction(std::move(wrapper));
      secondary.start = wrapperName;
    }
  }
}

Name ModuleSplitter::getTrampoline(Module& ownerMod, Name funcName) {
  auto [it, inserted] = trampolineMap.insert({{&ownerMod, funcName}, Name()});
  if (!inserted) {
    return it->second;
  }

  Builder builder(ownerMod);
  Module& secondary = *secondaries.at(funcToSecondaryIndex.at(funcName));
  auto* oldFunc = secondary.getFunction(funcName);
  auto trampoline = Names::getValidFunctionName(
    ownerMod, std::string("trampoline_") + funcName.toString());
  it->second = trampoline;

  // Generate the call and the function. We generate a direct call here, but
  // this will be converted to a call_indirect in
  // indirectCallsToSecondaryFunctions.
  std::vector<Expression*> args;
  for (Index i = 0; i < oldFunc->getNumParams(); i++) {
    args.push_back(builder.makeLocalGet(i, oldFunc->getLocalType(i)));
  }
  auto* call = builder.makeCall(funcName, args, oldFunc->getResults());

  auto func = builder.makeFunction(trampoline, oldFunc->type, {}, call);
  func->hasExplicitName = oldFunc->hasExplicitName;
  ownerMod.addFunction(std::move(func));
  if (&ownerMod == &primary) {
    primaryFuncs.insert(trampoline);
  }
  return trampoline;
}

void ModuleSplitter::shareDispatchTable(Module* secondary) {
  assert(tableManager.dispatchTable);
  auto secondaryTable =
    secondary->getTableOrNull(tableManager.dispatchTable->name);
  if (secondaryTable) {
    // In case it's already in the secondary module, sync the initial/max
    secondaryTable->initial = tableManager.dispatchTable->initial;
    secondaryTable->max = tableManager.dispatchTable->max;
  } else {
    secondaryTable =
      ModuleUtils::copyTable(tableManager.dispatchTable, *secondary);
    secondaryTable->init = nullptr;
    makeImportExport(primary,
                     *tableManager.dispatchTable,
                     *secondaryTable,
                     "table",
                     ExternalKind::Table);
  }
  if (tableManager.dispatchBase.global) {
    auto* primaryGlobal = primary.getGlobal(tableManager.dispatchBase.global);
    auto* secondaryGlobal =
      secondary->getGlobalOrNull(tableManager.dispatchBase.global);
    if (!secondaryGlobal) {
      secondaryGlobal = ModuleUtils::copyGlobal(primaryGlobal, *secondary);
      secondaryGlobal->init = nullptr;
      makeImportExport(
        primary, *primaryGlobal, *secondaryGlobal, "global", ExternalKind::Global);
    }
  }
}

void ModuleSplitter::thunkExportedSecondaryFunctions() {
  // Update exports of secondary functions in the primary module to export
  // wrapper functions that indirectly call the secondary functions. We are
  // adding secondary function names to the primary table here, but they will be
  // replaced with placeholder functions later along with any references to
  // secondary functions that were already in the table.
  Builder builder(primary);
  for (auto& ex : primary.exports) {
    if (ex->kind != ExternalKind::Function ||
        !allSecondaryFuncs.contains(*ex->getInternalName())) {
      continue;
    }
    Name trampoline = getTrampoline(primary, *ex->getInternalName());
    ex->setInternalName(trampoline);
  }
}

static bool canCopyGlobal(Global* global, Module& wasm) {
  // Mutable globals cannot be copied to multiple modules because mutations in
  // one module would not be visible in others. Immutable globals with
  // generative initializers (e.g. struct.new) also cannot be copied because
  // there would be an observable difference (e.g. struct identity tested with
  // ref.eq) between the values in the copies. Note that imported globals can be
  // copied / moved.
  return !global->mutable_ &&
         (!global->init ||
          !Properties::isGenerative(global->init, nullptr, wasm));
}

void ModuleSplitter::computeUsedItems() {
  struct NameCollector
    : public PostWalker<NameCollector,
                        UnifiedExpressionVisitor<NameCollector>> {
    Module& module;
    OwnershipTracker& tracker;

    NameCollector(Module& module, OwnershipTracker& tracker)
      : module(module), tracker(tracker) {}

    void visitExpression(Expression* curr) {
#define DELEGATE_ID curr->_id
#define DELEGATE_START(id) [[maybe_unused]] auto* cast = curr->cast<id>();
#define DELEGATE_GET_FIELD(id, field) cast->field
#define DELEGATE_FIELD_TYPE(id, field)
#define DELEGATE_FIELD_HEAPTYPE(id, field)
#define DELEGATE_FIELD_CHILD(id, field)
#define DELEGATE_FIELD_INT(id, field)
#define DELEGATE_FIELD_LITERAL(id, field)
#define DELEGATE_FIELD_NAME(id, field)
#define DELEGATE_FIELD_SCOPE_NAME_DEF(id, field)
#define DELEGATE_FIELD_SCOPE_NAME_USE(id, field)
#define DELEGATE_FIELD_ADDRESS(id, field)

#define DELEGATE_FIELD_NAME_KIND(id, field, kind)                              \
  if (cast->field.is()) {                                                      \
    switch (kind) {                                                            \
      case ModuleItemKind::Table:                                              \
        tracker.insert<Table>(cast->field, &module);                           \
        break;                                                                 \
      case ModuleItemKind::Memory:                                             \
        tracker.insert<Memory>(cast->field, &module);                          \
        break;                                                                 \
      case ModuleItemKind::Global:                                             \
        tracker.insert<Global>(cast->field, &module);                          \
        break;                                                                 \
      case ModuleItemKind::Tag:                                                \
        tracker.insert<Tag>(cast->field, &module);                             \
        break;                                                                 \
      case ModuleItemKind::DataSegment:                                        \
        tracker.insert<DataSegment>(cast->field, &module);                     \
        break;                                                                 \
      case ModuleItemKind::ElementSegment:                                     \
        tracker.insert<ElementSegment>(cast->field, &module);                  \
        break;                                                                 \
      case ModuleItemKind::Function:                                           \
        tracker.insert<Function>(cast->field, &module);                        \
        break;                                                                 \
      case ModuleItemKind::Invalid:                                            \
        break;                                                                 \
    }                                                                          \
  }

#include "wasm-delegations-fields.def"
    }
  };

  // Given a module, collect names used in the module
  auto scanModule = [&](Module& module) {
    NameCollector collector(module, tracker);
    for (auto& func : module.functions) {
      if (!func->imported()) {
        collector.walk(func->body);
      }
    }
  };

  scanModule(primary);
  for (auto& secondary : secondaries) {
    scanModule(*secondary);
  }

  // If primary module has exports, they are "used" in it. Secondary modules
  // don't have exports, so this only applies to the primary module.
  for (auto& ex : primary.exports) {
    switch (ex->kind) {
      case ExternalKind::Function:
        tracker.insert<Function>(*ex->getInternalName(), &primary);
        break;
      case ExternalKind::Global:
        tracker.insert<Global>(*ex->getInternalName(), &primary);
        break;
      case ExternalKind::Memory:
        tracker.insert<Memory>(*ex->getInternalName(), &primary);
        break;
      case ExternalKind::Table:
        tracker.insert<Table>(*ex->getInternalName(), &primary);
        break;
      case ExternalKind::Tag:
        tracker.insert<Tag>(*ex->getInternalName(), &primary);
        break;
      default:
        break;
    }
  }
  if (primary.start.is()) {
    tracker.insert<Function>(primary.start, &primary);
  }

  // We need to assume the dispatch table and its base global are used in the
  // primary module, because we will create segments there later.
  if (tableManager.dispatchTable) {
    tracker.insert<Table>(tableManager.dispatchTable->name, &primary);
  }
  if (tableManager.dispatchBase.global) {
    tracker.insert<Global>(tableManager.dispatchBase.global, &primary);
  }

  // If custom-descirptors is enabled, global and table initializers can trap.
  // Trapping globals should stay in the primary module to preserve the trapping
  // behavior upon instantiation.
  if (primary.features.hasCustomDescriptors()) {
    for (auto& global : primary.globals) {
      if (global->init &&
          EffectAnalyzer(config.passOptions, primary, global->init)
            .hasUnremovableSideEffects()) {
        tracker.insert<Global>(global->name, &primary);
      }
    }
    for (auto& table : primary.tables) {
      if (table->init &&
          EffectAnalyzer(config.passOptions, primary, table->init)
            .hasUnremovableSideEffects()) {
        tracker.insert<Table>(table->name, &primary);
      }
    }
  }

  // Scan table initializers into their owning modules. If a table is used by a
  // single secondary module, its initializer dependencies are marked as "used"
  // in that secondary module. Otherwise, they are marked as used in the primary
  // module.
  if (primary.features.hasGC()) {
    for (auto& table : primary.tables) {
      if (!table->init) {
        continue;
      }
      if (Module* owner = tracker.getOwner<Table>(table->name)) {
        NameCollector(*owner, tracker).walk(table->init);
      }
    }
  }

  auto mayTrap = [&](auto* segment) {
    if constexpr (std::is_same_v<decltype(segment), ElementSegment*>) {
      if (primary.features.hasCustomDescriptors()) {
        for (auto* item : segment->data) {
          if (EffectAnalyzer(config.passOptions, primary, item)
                .hasUnremovableSideEffects()) {
            return true;
          }
        }
      }
    }

    // Check for out-of-bounds offset. This is adapted from maybeRootSegment
    // function in RemoveUnusedModuleElements pass.
    if (!config.passOptions.trapsNeverHappen) {
      Index segmentSize;
      Index parentSize;
      if constexpr (std::is_same_v<decltype(segment), DataSegment*>) {
        segmentSize = segment->data.size();
        auto* memory = primary.getMemory(segment->memory);
        parentSize = memory->initial << memory->pageSizeLog2;
      } else {
        segmentSize = segment->data.size();
        auto* table = primary.getTable(segment->table);
        parentSize = table->initial;
      }

      // Check if this might trap. If it is obviously in bounds then it cannot.
      auto* c = segment->offset->template dynCast<Const>();
      // Check for overflow in the largest possible space of addresses.
      uint64_t maxWritten;
      // If there is no integer, or if there is and the addition overflows, or
      // if the addition leads to a too-large value, then we may trap.
      if (!c ||
          std::ckd_add(&maxWritten,
                       (uint64_t)segmentSize,
                       (uint64_t)c->value.getInteger()) ||
          maxWritten > parentSize) {
        return true;
      }
    }
    return false;
  };

  // Iterate on active data and element segments. If its table or memory is
  // used by a single secondary module, mark it "used" there. Only scan its
  // 'offset' or 'data'(in case of ElementSegment) and add it to that module's
  // used only when it is a sole secondary owner. If not assign it to the
  // primary module and scan it there.
  ModuleUtils::iterActiveDataSegments(primary, [&](DataSegment* segment) {
    Module* owner = tracker.getOwner<Memory>(segment->memory);
    // Trapping segments should be kept in the primary module because they are
    // evaluated at the instantiation time.
    if (mayTrap(segment)) {
      owner = &primary;
    }
    if (!owner) {
      return;
    }
    tracker.insert<DataSegment>(segment->name, owner);
    tracker.insert<Memory>(segment->memory, owner);
    if (segment->offset) {
      NameCollector(*owner, tracker).walk(segment->offset);
    }
  });

  // When `--no-placeholders` is used, split mixed-owner active `funcref`
  // element segments on non-dispatch tables (whose slots are written at most
  // once) into contiguous single-owner sub-segments so each secondary module
  // initializes its own slots directly instead of forcing trampolines into the
  // primary module.
  if (!config.usePlaceholders) {
    std::unordered_set<Name> tablesWithDynamicSeg;
    std::unordered_map<Name, std::unordered_map<Index, uint32_t>> slotWrites;
    ModuleUtils::iterActiveElementSegments(primary, [&](ElementSegment* seg) {
      if (auto* c = seg->offset->dynCast<Const>()) {
        Index base = c->value.getInteger();
        auto& writes = slotWrites[seg->table];
        for (Index i = 0; i < seg->data.size(); ++i) {
          writes[base + i]++;
        }
      } else {
        tablesWithDynamicSeg.insert(seg->table);
      }
    });

    std::unordered_set<Name> segsToRemove;
    std::vector<std::unique_ptr<ElementSegment>> newSubSegs;

    ModuleUtils::iterActiveElementSegments(primary, [&](ElementSegment* seg) {
      if (!seg->type.isFunction() ||
          (tableManager.dispatchTable &&
           seg->table == tableManager.dispatchTable->name) ||
          tracker.getOwner<Table>(seg->table) != &primary ||
          !tracker.isUnused<ElementSegment>(seg->name) ||
          tablesWithDynamicSeg.contains(seg->table) ||
          !seg->offset->is<Const>() || mayTrap(seg)) {
        return;
      }
      Table* table = primary.getTable(seg->table);
      bool canDropNull = !table->imported() && !table->init;
      Index base = seg->offset->cast<Const>()->value.getInteger();
      const auto& writes = slotWrites[seg->table];

      // 0 = primary, 1 + secIdx = secondary, UINT32_MAX = null
      constexpr Index kNullOwner = std::numeric_limits<Index>::max();
      SmallVector<Index, 8> itemOwners;
      SmallVector<Index, 2> distinctNonNull;
      for (Index i = 0; i < seg->data.size(); ++i) {
        if (writes.at(base + i) > 1) {
          return;
        }
        Expression* item = seg->data[i];
        if (item->is<GlobalGet>()) {
          return;
        }
        if (item->is<RefNull>()) {
          itemOwners.push_back(kNullOwner);
          continue;
        }
        auto* ref = item->dynCast<RefFunc>();
        if (!ref) {
          return;
        }
        Index m = 0;
        if (auto it = funcToSecondaryIndex.find(ref->func);
            it != funcToSecondaryIndex.end()) {
          m = it->second + 1;
        }
        itemOwners.push_back(m);
        if (std::find(distinctNonNull.begin(), distinctNonNull.end(), m) ==
            distinctNonNull.end()) {
          distinctNonNull.push_back(m);
        }
      }

      if (distinctNonNull.size() <= 1) {
        return;
      }
      // If all entries are secondary and one of those secondaries is dominated
      // by all the others, keep the segment contiguous for that leaf secondary
      // rather than splitting it into multiple sub-segments.
      if (config.deferredMap &&
          std::find(distinctNonNull.begin(), distinctNonNull.end(), Index(0)) ==
            distinctNonNull.end()) {
        for (Index cand : distinctNonNull) {
          Module* candMod = secondaries[cand - 1].get();
          bool allDom = true;
          for (Index other : distinctNonNull) {
            if (!moduleDominates(secondaries[other - 1].get(), candMod)) {
              allDom = false;
              break;
            }
          }
          if (allDom) {
            return;
          }
        }
      }

      segsToRemove.insert(seg->name);
      Index runStart = 0;
      Index runOwner = kNullOwner;
      std::vector<Expression*> runData;
      auto flushRun = [&]() {
        if (runData.empty()) {
          return;
        }
        auto* off = Builder(primary).makeConst(
          Literal::makeFromInt32(runStart, table->addressType));
        auto sub = std::make_unique<ElementSegment>(
          seg->table, off, seg->type, runData);
        newSubSegs.push_back(std::move(sub));
        runData.clear();
        runOwner = kNullOwner;
      };

      for (Index i = 0; i < seg->data.size(); ++i) {
        Index ow = itemOwners[i];
        if (ow == kNullOwner) {
          if (canDropNull) {
            flushRun();
          } else {
            if (runData.empty()) {
              runStart = base + i;
              runOwner = 0;
            }
            runData.push_back(seg->data[i]);
          }
          continue;
        }
        if (!runData.empty() && runOwner != ow) {
          flushRun();
        }
        if (runData.empty()) {
          runStart = base + i;
          runOwner = ow;
        }
        runData.push_back(seg->data[i]);
      }
      flushRun();
    });

    if (!segsToRemove.empty()) {
      primary.removeElementSegments(
        [&](ElementSegment* s) { return segsToRemove.contains(s->name); });
      for (auto& sub : newSubSegs) {
        Name name = Names::getValidElementSegmentName(
          primary, Name::fromInt(primary.elementSegments.size()));
        sub->setName(name, false);
        primary.addElementSegment(std::move(sub));
      }
    }
  }

  ModuleUtils::iterActiveElementSegments(primary, [&](ElementSegment* segment) {
    Module* owner = tracker.getOwner<Table>(segment->table);

    if (!config.usePlaceholders &&
        (owner != nullptr || primary.getTable(segment->table)->imported())) {
      if (auto it = elemToSecondaryIndex.find(segment->name);
          it != elemToSecondaryIndex.end()) {
        bool canMove = true;
        if (!primary.features.hasGC()) {
          auto checkGlobals = [&](Expression* expr) {
            if (!expr) {
              return;
            }
            for (auto* get : FindAll<GlobalGet>(expr).list) {
              if (!primary.getGlobal(get->name)->imported()) {
                canMove = false;
              }
            }
          };
          checkGlobals(segment->offset);
          for (auto* item : segment->data) {
            checkGlobals(item);
          }
        }
        owner = canMove ? secondaries[it->second].get() : &primary;
      } else if (segment->type.isFunction() && owner == &primary) {
        // If placeholders are NOT used, and if all functions in an element
        // segment belong to a single secondary module (or have a leaf
        // secondary module dominated by all others), move the segment there.
        SmallVector<Index, 2> secIndices;
        bool keepInPrimary = false;
        for (auto* item : segment->data) {
          if (item->is<GlobalGet>()) {
            // If we encounter a global.get, we just keep the segment in the
            // primary module. TODO Consider moving this if this global is in a
            // secondary module.
            keepInPrimary = true;
            break;
          } else if (auto* ref = item->dynCast<RefFunc>()) {
            // If this ref.func is in the primary module, keep the segment
            // there.
            auto it = funcToSecondaryIndex.find(ref->func);
            if (it == funcToSecondaryIndex.end()) {
              keepInPrimary = true;
              break;
            }
            if (std::find(secIndices.begin(), secIndices.end(), it->second) ==
                secIndices.end()) {
              secIndices.push_back(it->second);
            }
          }
        }
        if (!keepInPrimary && !secIndices.empty()) {
          if (secIndices.size() == 1) {
            owner = secondaries[secIndices[0]].get();
          } else if (config.deferredMap) {
            for (Index candIdx : secIndices) {
              Module* candMod = secondaries[candIdx].get();
              bool allDom = true;
              for (Index otherIdx : secIndices) {
                if (!moduleDominates(secondaries[otherIdx].get(), candMod)) {
                  allDom = false;
                  break;
                }
              }
              if (allDom) {
                owner = candMod;
                break;
              }
            }
          }
        }
      }
    }

    if (mayTrap(segment)) {
      owner = &primary;
    }
    if (!owner) {
      return;
    }
    tracker.insert<ElementSegment>(segment->name, owner);
    tracker.insert<Table>(segment->table, owner);
    if (segment->offset) {
      NameCollector(*owner, tracker).walk(segment->offset);
    }
    for (auto* item : segment->data) {
      NameCollector(*owner, tracker).walk(item);
    }
  });

  // Passive element segments contain expressions (e.g. global.get) in their
  // data arrays that must be scanned into their owning module.
  for (auto& segment : primary.elementSegments) {
    if (segment->isPassive()) {
      if (Module* owner = tracker.getOwner<ElementSegment>(segment->name)) {
        for (auto* item : segment->data) {
          NameCollector(*owner, tracker).walk(item);
        }
      }
    }
  }

  // Compute the transitive closure of globals (and functions) referenced in
  // globals' initializers. WebAssembly validation requires that global
  // initializers only refer to previously defined globals. Therefore,
  // `primary.globals` is guaranteed to be topologically sorted with respect to
  // its internal dependencies. By iterating in reverse, we are guaranteed to
  // process dependent globals before the globals they depend on, allowing us to
  // propagate ownership in a single pass.
  for (auto it = primary.globals.rbegin(); it != primary.globals.rend(); ++it) {
    auto& global = *it;
    if (!global->init) {
      continue;
    }
    auto gets = FindAll<GlobalGet>(global->init).list;
    auto refs = FindAll<RefFunc>(global->init).list;
    if (gets.empty() && refs.empty()) {
      continue;
    }

    auto markDepsInModule = [&](Module* mod) {
      for (auto* get : gets) {
        tracker.insert<Global>(get->name, mod);
      }
      for (auto* ref : refs) {
        tracker.insert<Function>(ref->func, mod);
      }
    };

    // In case of mutable globals or immutable globals with generative
    // initializers (e.g. struct.new), we cannot have multiple copies. Compute
    // the 'owner' of the global and insert its dependencies there.
    if (!canCopyGlobal(global.get(), primary)) {
      if (Module* owner = tracker.getOwner<Global>(global->name)) {
        markDepsInModule(owner);
      }
      continue;
    }

    // In case of copyable immutable globals, we can have multiple copies of
    // them. To reduce the primary module size, we just copy the globals to all
    // secondary modules using them. So here we insert the dependencies in all
    // using modules.
    if (tracker.isUsedByPrimary<Global>(global->name)) {
      markDepsInModule(&primary);
    }
    for (Module* sec : tracker.getUsingSecondaries<Global>(global->name)) {
      markDepsInModule(sec);
    }
  }
}

void ModuleSplitter::shareImportableItems() {
  computeUsedItems();

  // Share module items with secondary modules.
  // 1. Only share an item with the modules that use it
  // 2. If an item is used by only a single secondary module, move the item to
  //    that secondary module. If an item is used by multiple modules (including
  //    the primary and secondary modules), export the item from the primary and
  //    import it from the using secondary modules. (except for imported
  //    functions and non-generative immutable globals, which we just copy to
  //    using secondary modules)
  auto shareElements = [&](auto& elements,
                           auto copyElement,
                           auto removeElements,
                           const char* exportName = nullptr,
                           ExternalKind kind = ExternalKind::Invalid) {
    std::unordered_set<Name> elementsToRemove;
    for (auto& element : elements) {
      using T = std::remove_pointer_t<decltype(element.get())>;
      bool canCopy = false;
      if constexpr (std::is_same_v<T, Function>) {
        if (!element->imported()) {
          continue;
        }
        canCopy = true;
      } else if constexpr (std::is_same_v<T, Global>) {
        canCopy = canCopyGlobal(element.get(), primary);
      }

      if (tracker.isUnused<T>(element->name)) {
        // If this element is not used anywhere, just remove it
        elementsToRemove.insert(element->name);
      } else if (canCopy) {
        // If this element is copyable (an imported function or a copyable
        // immutable global), copy it to all using secondary modules to reduce
        // the primary module size, because we can have multiple copies. If it
        // is not used in the primary module, remove it from there.
        if (!tracker.isUsedByPrimary<T>(element->name)) {
          elementsToRemove.insert(element->name);
        }
        for (auto* secondary : tracker.getUsingSecondaries<T>(element->name)) {
          copyElement(element.get(), *secondary);
        }
      } else {
        Module* owner = tracker.getOwner<T>(element->name);
        assert(owner);
        if (owner != &primary) {
          // Owned by a secondary module (either sole user, or a dominating
          // secondary module when a deferred map is provided): move the
          // definition to `owner`, export it if other secondaries also use it,
          // and import it in those other secondaries.
          auto* domElement = copyElement(element.get(), *owner);
          if constexpr (std::is_base_of_v<Importable, T>) {
            for (auto* secondary :
                 tracker.getUsingSecondaries<T>(element->name)) {
              if (secondary == owner) {
                continue;
              }
              auto* secondaryElement = copyElement(element.get(), *secondary);
              if constexpr (std::is_same_v<T, Global> ||
                            std::is_same_v<T, Table>) {
                secondaryElement->init = nullptr;
              }
              makeImportExport(
                *owner, *domElement, *secondaryElement, exportName, kind);
            }
          }
          elementsToRemove.insert(element->name);
        } else {
          // Owned by primary: export from primary and import into using
          // secondary modules.
          if constexpr (std::is_base_of_v<Importable, T>) {
            for (auto* secondary :
                 tracker.getUsingSecondaries<T>(element->name)) {
              auto* secondaryElement = copyElement(element.get(), *secondary);
              if constexpr (std::is_same_v<T, Global> ||
                            std::is_same_v<T, Table>) {
                secondaryElement->init = nullptr;
              }
              makeImportExport(
                primary, *element, *secondaryElement, exportName, kind);
            }
          }
        }
      }
    }
    (primary.*removeElements)(
      [&](auto* element) { return elementsToRemove.count(element->name); });
  };

  shareElements(
    primary.functions,
    [](Function* f, Module& out) { return ModuleUtils::copyFunction(f, out); },
    &Module::removeFunctions);

  shareElements(primary.memories,
                ModuleUtils::copyMemory,
                &Module::removeMemories,
                "memory",
                ExternalKind::Memory);

  shareElements(primary.tables,
                ModuleUtils::copyTable,
                &Module::removeTables,
                "table",
                ExternalKind::Table);

  for (auto& global : primary.globals) {
    if (global->mutable_) {
      assert(primary.features.hasMutableGlobals() &&
             "TODO: add wrapper functions for disallowed mutable globals");
    }
  }
  shareElements(primary.globals,
                ModuleUtils::copyGlobal,
                &Module::removeGlobals,
                "global",
                ExternalKind::Global);

  shareElements(primary.tags,
                ModuleUtils::copyTag,
                &Module::removeTags,
                "tag",
                ExternalKind::Tag);

  // Move segments that are exclusively used in a secondary module. If not, do
  // nothing. (Segments cannot be imported / exported. They will be handled in
  // indirectReferencesToSecondaryFunctions.)

  shareElements(primary.dataSegments,
                ModuleUtils::copyDataSegment,
                &Module::removeDataSegments);

  shareElements(primary.elementSegments,
                ModuleUtils::copyElementSegment,
                &Module::removeElementSegments);
}

void ModuleSplitter::indirectReferencesToSecondaryFunctions() {
  // Turn references to secondary functions into references to thunks that
  // perform a direct call to the original referent (unless the target function's
  // secondary module dominates the referring module, in which case the function
  // can be exported and imported directly).
  struct Gatherer : public PostWalker<Gatherer> {
    ModuleSplitter& parent;

    Gatherer(ModuleSplitter& parent) : parent(parent) {}

    // Collect (referring module, RefFunc*) pairs for cross-module secondary
    // function references.
    InsertOrderedMap<Name, std::vector<std::pair<Module*, RefFunc*>>> map;

    void visitRefFunc(RefFunc* curr) {
      Module* currModule = getModule();
      if (parent.allSecondaryFuncs.contains(curr->func) &&
          (currModule == &parent.primary ||
           parent.secondaries.at(parent.funcToSecondaryIndex.at(curr->func))
               .get() != currModule)) {
        map[curr->func].push_back({currModule, curr});
      }
    }
  } gatherer(*this);
  gatherer.walkModule(&primary);
  for (auto& secondaryPtr : secondaries) {
    gatherer.walkModule(secondaryPtr.get());
  }

  // Ignore references to secondary functions that occur in the dispatch
  // segments that will contain the imported placeholders. Indirect calls to
  // table slots initialized by those segments will already go to the right
  // place once the secondary module has been loaded and the table has been
  // patched.
  std::unordered_set<RefFunc*> ignore;
  for (auto* segment : tableManager.dispatchTableSegments) {
    for (auto* expr : segment->data) {
      if (auto* ref = expr->dynCast<RefFunc>()) {
        ignore.insert(ref);
      }
    }
  }

  for (auto& [name, refPairs] : gatherer.map) {
    Module* targetModule = secondaries.at(funcToSecondaryIndex.at(name)).get();
    std::set<Module*> dominatedUsers;
    std::vector<std::pair<Module*, RefFunc*>> nonDominatedRefs;
    SmallVector<Module*, 4> nonDomModules;

    for (auto& [currMod, refFunc] : refPairs) {
      assert(refFunc->func == name);
      if (ignore.contains(refFunc)) {
        continue;
      }
      if (currMod != &primary && moduleDominates(targetModule, currMod)) {
        dominatedUsers.insert(currMod);
      } else {
        nonDominatedRefs.push_back({currMod, refFunc});
        if (std::find(nonDomModules.begin(), nonDomModules.end(), currMod) ==
            nonDomModules.end()) {
          nonDomModules.push_back(currMod);
        }
      }
    }

    if (!dominatedUsers.empty()) {
      exportImportFunction(*targetModule, name, dominatedUsers);
    }

    if (nonDominatedRefs.empty()) {
      continue;
    }

    Module* trampOwner = findDominatorModule(nonDomModules);
    assert(trampOwner);
    Name trampoline = getTrampoline(*trampOwner, name);

    if (trampOwner != &primary) {
      std::set<Module*> otherUsers;
      for (Module* m : nonDomModules) {
        if (m != trampOwner) {
          otherUsers.insert(m);
        }
      }
      if (!otherUsers.empty()) {
        exportImportFunction(*trampOwner, trampoline, otherUsers);
      }
    }

    for (auto& [currMod, refFunc] : nonDominatedRefs) {
      (void)currMod;
      refFunc->func = trampoline;
    }
  }
}

void ModuleSplitter::indirectCallsToSecondaryFunctions() {
  // Update direct calls of secondary functions to be indirect calls of their
  // corresponding table indices instead, unless the callee's secondary module
  // dominates the caller's secondary module (in which case we export/import it
  // directly).
  struct CallIndirector : public PostWalker<CallIndirector> {
    ModuleSplitter& parent;
    std::unordered_set<Module*> dispatchTableUsingSecondaries;
    std::map<std::pair<Index, Name>, std::set<Module*>> directSecCalls;
    CallIndirector(ModuleSplitter& parent) : parent(parent) {}
    void visitCall(Call* curr) {
      // Return if the call's target is not in one of the secondary module.
      if (!parent.allSecondaryFuncs.contains(curr->target)) {
        return;
      }
      // Return if the current module is the same module as the call's target,
      // because we don't need a call_indirect within the same module.
      Module* currModule = getModule();
      Index calleeIdx = parent.funcToSecondaryIndex.at(curr->target);
      Module* calleeModule = parent.secondaries.at(calleeIdx).get();
      if (currModule == calleeModule) {
        return;
      }

      if (!parent.config.tableSecondaryCalls && currModule != &parent.primary &&
          parent.moduleDominates(calleeModule, currModule)) {
        directSecCalls[{calleeIdx, curr->target}].insert(currModule);
        return;
      }

      Builder builder(*currModule);
      auto* func = calleeModule->getFunction(curr->target);
      auto tableSlot =
        parent.tableManager.getSlot(curr->target, func->type.getHeapType());
      replaceCurrent(
        builder.makeCallIndirect(tableSlot.tableName,
                                 tableSlot.makeExpr(parent.primary),
                                 curr->operands,
                                 func->type.getHeapType(),
                                 curr->isReturn));

      // Share the dispatch table with the current module (caller). We share the
      // dispatch table with with calleeModule later in setupTablePathing.
      if (currModule != &parent.primary) {
        dispatchTableUsingSecondaries.insert(currModule);
      }
    }
  };
  CallIndirector callIndirector(*this);
  callIndirector.walkModule(&primary);
  for (auto& secondaryPtr : secondaries) {
    callIndirector.walkModule(secondaryPtr.get());
  }

  for (auto& [key, callers] : callIndirector.directSecCalls) {
    exportImportFunction(*secondaries[key.first], key.second, callers);
  }

  for (auto* secondary : callIndirector.dispatchTableUsingSecondaries) {
    shareDispatchTable(secondary);
  }
}

void ModuleSplitter::exportImportCalledPrimaryFunctions() {
  bool useTableForCalls =
    config.tablePrimaryCalls && !tableManager.dispatchBase.global;

  // Find primary functions called/referred to from the secondary modules.
  using CalledPrimaryToModules = std::map<Name, std::set<Module*>>;
  struct RefAndCallCollector : PostWalker<RefAndCallCollector> {
    const std::unordered_set<Name>& primaryFuncs;
    CalledPrimaryToModules& refFuncs;
    CalledPrimaryToModules& calledFuncs;
    bool collectCalls;
    RefAndCallCollector(const std::unordered_set<Name>& primaryFuncs,
                        CalledPrimaryToModules& refFuncs,
                        CalledPrimaryToModules& calledFuncs,
                        bool collectCalls)
      : primaryFuncs(primaryFuncs), refFuncs(refFuncs),
        calledFuncs(calledFuncs), collectCalls(collectCalls) {}
    void visitCall(Call* curr) {
      if (collectCalls && primaryFuncs.contains(curr->target)) {
        calledFuncs[curr->target].insert(getModule());
      }
    }
    void visitRefFunc(RefFunc* curr) {
      if (primaryFuncs.contains(curr->func)) {
        refFuncs[curr->func].insert(getModule());
      }
    }
  };

  std::unordered_set<Module*> dispatchTableSecondaries;
  for (auto& secondaryPtr : secondaries) {
    Module* secondary = secondaryPtr.get();
    CalledPrimaryToModules refFuncs;
    CalledPrimaryToModules calledFuncs;

    for (auto& func : secondary->functions) {
      if (!func->imported()) {
        RefAndCallCollector(primaryFuncs, refFuncs, calledFuncs, !useTableForCalls)
          .walkFunctionInModule(func.get(), secondary);
      }
    }
    RefAndCallCollector(primaryFuncs, refFuncs, calledFuncs, !useTableForCalls)
      .walkModuleCode(secondary);

    // Functions referenced via `ref.func` must always be imported directly.
    for (auto& [func, modules] : refFuncs) {
      exportImportFunction(primary, func, modules);
    }

    if (!useTableForCalls) {
      for (auto& [func, modules] : calledFuncs) {
        exportImportFunction(primary, func, modules);
      }
      continue;
    }

    // Rewrite calls to primary functions (that aren't already imported in this
    // secondary module due to `ref.func`) into indirect calls through the
    // shared dispatch table.
    struct PrimaryCallIndirector : PostWalker<PrimaryCallIndirector> {
      ModuleSplitter& parent;
      bool usedTable = false;
      PrimaryCallIndirector(ModuleSplitter& parent) : parent(parent) {}
      void visitCall(Call* curr) {
        if (!parent.primaryFuncs.contains(curr->target)) {
          return;
        }
        Module* secondary = getModule();
        if (secondary->getFunctionOrNull(curr->target)) {
          return;
        }
        Builder builder(*secondary);
        auto* func = parent.primary.getFunction(curr->target);
        auto tableSlot =
          parent.tableManager.getSlot(curr->target, func->type.getHeapType());
        replaceCurrent(
          builder.makeCallIndirect(tableSlot.tableName,
                                   tableSlot.makeExpr(parent.primary),
                                   curr->operands,
                                   func->type.getHeapType(),
                                   curr->isReturn));
        usedTable = true;
      }
    } rewriter(*this);

    for (auto& func : secondary->functions) {
      if (!func->imported()) {
        rewriter.walkFunctionInModule(func.get(), secondary);
      }
    }
    if (rewriter.usedTable) {
      dispatchTableSecondaries.insert(secondary);
    }
  }

  // Sync the dispatch table import (including final initial/max limits after
  // all slots have been allocated) across all secondary modules using it.
  if (tableManager.dispatchTable) {
    for (auto* secondary : dispatchTableSecondaries) {
      shareDispatchTable(secondary);
    }
    for (auto& secondaryPtr : secondaries) {
      if (auto* t =
            secondaryPtr->getTableOrNull(tableManager.dispatchTable->name)) {
        t->initial = tableManager.dispatchTable->initial;
        t->max = tableManager.dispatchTable->max;
      }
    }
  }
}

void ModuleSplitter::setupTablePatching() {
  if (!tableManager.dispatchTable) {
    return;
  }

  std::map<Module*, std::map<Index, Function*>> moduleToReplacedElems;
  Name fillerName;
  Type fillerType = Type(Signature(Type::none, Type::none), NonNullable, Exact);
  // Replace table references to secondary functions with an imported
  // placeholder that encodes the table index in its name:
  // `importNamespace`.`index`.
  forEachElement(
    primary, [&](Name table, Name, Index index, Expression*& elem) {
      auto* ref = elem->dynCast<RefFunc>();
      if (!ref) {
        return;
      }
      if (!allSecondaryFuncs.contains(ref->func)) {
        return;
      }
      assert(table == tableManager.dispatchTable->name);

      placeholderMap[table][index] = ref->func;
      Index secondaryIndex = funcToSecondaryIndex.at(ref->func);
      Module& secondary = *secondaries.at(secondaryIndex);
      Name secondaryName = config.secondaryNames.at(secondaryIndex);
      auto* secondaryFunc = secondary.getFunction(ref->func);
      moduleToReplacedElems[&secondary][index] = secondaryFunc;

      if (config.usePlaceholders) {
        auto placeholder = std::make_unique<Function>();
        placeholder->module = config.placeholderNamespacePrefix.toString() +
                              "." + secondaryName.toString();
        placeholder->base = std::to_string(index);
        placeholder->name = Names::getValidFunctionName(
          primary, std::string("placeholder_") + placeholder->base.toString());
        placeholder->hasExplicitName = true;
        placeholder->type = secondaryFunc->type.with(Inexact);
        elem =
          Builder(primary).makeRefFunc(placeholder->name, placeholder->type);
        primary.addFunction(std::move(placeholder));

      } else { // !config.usePlaceholders
        if (primary.features.hasReferenceTypes()) {
          elem = Builder(primary).makeRefNull(HeapType::nofunc);
          return;
        }
        // When reference-types is not enabled, we can't use a ref.null. Put a
        // filler function that contains an unreachable.
        if (!fillerName) {
          fillerName = Names::getValidFunctionName(primary, "filler");
          auto filler = Builder::makeFunction(
            fillerName, fillerType, {}, Builder(primary).makeUnreachable());
          filler->hasExplicitName = true;
          primary.addFunction(std::move(filler));
        }
        elem = Builder(primary).makeRefFunc(fillerName, fillerType);
      }
    });

  if (moduleToReplacedElems.size() == 0) {
    // No placeholders to patch out of the table
    return;
  }

  for (auto& [secondaryPtr, replacedElems] : moduleToReplacedElems) {
    Module& secondary = *secondaryPtr;
    shareDispatchTable(&secondary);
    auto* secondaryTable = secondary.getTable(tableManager.dispatchTable->name);

    if (tableManager.dispatchBase.global) {
      assert(tableManager.dispatchTableSegments.size() == 1 &&
             "Unexpected number of segments with non-const base");
      assert(secondary.tables.size() == 1 && secondary.elementSegments.empty());
      // Since addition is not currently allowed in initializer expressions, we
      // need to start the new secondary segment where the primary segment
      // starts. The secondary segment will contain the same primary functions
      // as the primary module except in positions where it needs to overwrite a
      // placeholder function. All primary functions in the table therefore need
      // to be imported into the second module. TODO: use better strategies
      // here, such as using ref.func in the start function or standardizing
      // addition in initializer expressions.
      ElementSegment* primarySeg = tableManager.dispatchTableSegments.front();
      std::vector<Expression*> secondaryElems;
      secondaryElems.reserve(primarySeg->data.size());

      // Copy functions from the primary segment to the secondary segment,
      // replacing placeholders and creating new exports and imports as
      // necessary.
      auto replacement = replacedElems.begin();
      for (Index i = 0;
           i < primarySeg->data.size() && replacement != replacedElems.end();
           ++i) {
        if (replacement->first == i) {
          // primarySeg->data[i] is a placeholder, so use the secondary
          // function.
          auto* func = replacement->second;
          auto* ref = Builder(secondary).makeRefFunc(func->name, func->type);
          secondaryElems.push_back(ref);
          ++replacement;
        } else if (auto* get = primarySeg->data[i]->dynCast<RefFunc>()) {
          auto* primaryFunc = primary.getFunction(get->func);
          if (primaryFunc->imported()) {
            if (!secondary.getFunctionOrNull(get->func)) {
              ModuleUtils::copyFunction(primaryFunc, secondary);
            }
          } else {
            exportImportFunction(primary, get->func, {&secondary});
          }
          auto* copied =
            ExpressionManipulator::copy(primarySeg->data[i], secondary);
          secondaryElems.push_back(copied);
        }
      }

      auto offset = ExpressionManipulator::copy(primarySeg->offset, secondary);
      auto secondarySeg = std::make_unique<ElementSegment>(
        secondaryTable->name, offset, secondaryTable->type, secondaryElems);
      secondarySeg->setName(primarySeg->name, primarySeg->hasExplicitName);
      secondary.addElementSegment(std::move(secondarySeg));
      return;
    }

    // Create dispatch table segments in the secondary module to patch in the
    // original functions when it is instantiated.
    Index currBase = replacedElems.begin()->first;
    std::vector<Expression*> currData;
    auto finishSegment = [&]() {
      auto* offset = Builder(secondary).makeConst(
        Literal::makeFromInt32(currBase, secondaryTable->addressType));
      auto secondarySeg = std::make_unique<ElementSegment>(
        secondaryTable->name, offset, secondaryTable->type, currData);
      Name name = Names::getValidElementSegmentName(
        secondary, Name::fromInt(secondary.elementSegments.size()));
      secondarySeg->setName(name, false);
      secondary.addElementSegment(std::move(secondarySeg));
    };
    for (auto curr = replacedElems.begin(); curr != replacedElems.end();
         ++curr) {
      if (curr->first != currBase + currData.size()) {
        finishSegment();
        currBase = curr->first;
        currData.clear();
      }
      auto* func = curr->second;
      currData.push_back(
        Builder(secondary).makeRefFunc(func->name, func->type));
    }
    if (currData.size()) {
      finishSegment();
    }
  }

  // When not using placeholders on a defined null-initialized dispatch table,
  // strip redundant `ref.null` entries so all-null segments are removed and
  // remaining segments can use compact function-index encoding.
  if (!config.usePlaceholders && primary.features.hasReferenceTypes() &&
      !tableManager.dispatchBase.global &&
      !tableManager.dispatchTable->imported() &&
      !tableManager.dispatchTable->init) {
    Name dispatchTableName = tableManager.dispatchTable->name;
    auto addressType = tableManager.dispatchTable->addressType;
    std::unordered_set<Index> writtenSlots;
    std::unordered_set<Name> segmentsToRemove;
    std::vector<std::unique_ptr<ElementSegment>> splitSegments;

    for (auto& seg : primary.elementSegments) {
      if (seg->isPassive() || seg->table != dispatchTableName ||
          !seg->offset->is<Const>()) {
        continue;
      }
      Index base = seg->offset->cast<Const>()->value.getInteger();
      bool hasRedundantNull = false;
      for (Index i = 0; i < seg->data.size(); ++i) {
        if (seg->data[i]->is<RefNull>() && !writtenSlots.contains(base + i)) {
          hasRedundantNull = true;
          break;
        }
      }
      if (!hasRedundantNull) {
        for (Index i = 0; i < seg->data.size(); ++i) {
          writtenSlots.insert(base + i);
        }
        continue;
      }

      segmentsToRemove.insert(seg->name);
      Index currStart = 0;
      std::vector<Expression*> currData;
      bool reusedOrigName = false;
      auto flushSubSegment = [&]() {
        if (currData.empty()) {
          return;
        }
        auto* offset =
          Builder(primary).makeConst(Literal::makeFromInt32(currStart, addressType));
        auto newSeg = std::make_unique<ElementSegment>(
          dispatchTableName, offset, seg->type, currData);
        if (!reusedOrigName) {
          newSeg->setName(seg->name, seg->hasExplicitName);
          reusedOrigName = true;
        }
        splitSegments.push_back(std::move(newSeg));
        currData.clear();
      };

      for (Index i = 0; i < seg->data.size(); ++i) {
        Index slot = base + i;
        if (seg->data[i]->is<RefNull>() && !writtenSlots.contains(slot)) {
          flushSubSegment();
        } else {
          if (currData.empty()) {
            currStart = slot;
          }
          writtenSlots.insert(slot);
          currData.push_back(seg->data[i]);
        }
      }
      flushSubSegment();
    }

    if (!segmentsToRemove.empty()) {
      primary.removeElementSegments([&](ElementSegment* seg) {
        return segmentsToRemove.contains(seg->name);
      });
      for (auto& newSeg : splitSegments) {
        if (!newSeg->name.is()) {
          Name name = Names::getValidElementSegmentName(
            primary, Name::fromInt(primary.elementSegments.size()));
          newSeg->setName(name, false);
        }
        primary.addElementSegment(std::move(newSeg));
      }
    }
  }
}

void ModuleSplitter::fixupImportedFuncExactness(Module& mod) {
  if (mod.features.hasCustomDescriptors()) {
    return;
  }
  struct ExactnessFixer : public PostWalker<ExactnessFixer> {
    Module& mod;
    ExactnessFixer(Module& mod) : mod(mod) {}
    void visitRefFunc(RefFunc* curr) {
      if (auto* f = mod.getFunctionOrNull(curr->func)) {
        curr->type = f->type;
      }
    }
  } fixer(mod);
  fixer.walkModule(&mod);

  bool relaxedGlobal = false;
  for (auto& g : mod.globals) {
    if (!g->imported() && g->init && g->type.isExact() &&
        !g->init->type.isExact()) {
      g->type = g->type.withInexactIfNoCustomDescs(mod.features);
      relaxedGlobal = true;
    }
  }
  if (relaxedGlobal) {
    struct GlobalGetFixer : public PostWalker<GlobalGetFixer> {
      Module& mod;
      GlobalGetFixer(Module& mod) : mod(mod) {}
      void visitGlobalGet(GlobalGet* curr) {
        if (auto* g = mod.getGlobalOrNull(curr->name)) {
          curr->type = g->type;
        }
      }
    } gfixer(mod);
    gfixer.walkModule(&mod);
  }
}

} // anonymous namespace

Results splitFunctions(Module& primary, const Config& config) {
  ModuleSplitter split(primary, config);
  return {std::move(split.secondaries), std::move(split.placeholderMap)};
}

} // namespace wasm::ModuleSplitting
