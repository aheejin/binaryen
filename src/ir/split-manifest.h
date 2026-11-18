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
#include <string>
#include <unordered_map>

#include "pass.h"
#include "support/name.h"
#include "wasm.h"

namespace wasm {

// Tracks secondary module function ownership loaded from a wasm-split manifest
// file passed via `--pass-arg=split-manifest@<filename>`.
// An empty `Name()` represents the primary module.
struct SplitManifest {
  std::unordered_map<Name, Name> funcToModule;
  std::unordered_map<Name, Name> elemToModule;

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

  static std::shared_ptr<const SplitManifest> load(const PassOptions& options) {
    auto it = options.arguments.find("split-manifest");
    if (it == options.arguments.end() || it->second.empty()) {
      return nullptr;
    }
    const auto& filename = it->second;

    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<SplitManifest>>
      cache;
    std::lock_guard<std::mutex> lock(mutex);
    auto& entry = cache[filename];
    if (entry) {
      return entry;
    }

    std::ifstream in(filename);
    if (!in.is_open()) {
      Fatal() << "Failed to open split-manifest file: " << filename;
    }

    auto manifest = std::make_shared<SplitManifest>();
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
        newSection = false;
        continue;
      }
      if (line.rfind("elem:", 0) == 0) {
        manifest->elemToModule[line.substr(5)] = currModule;
        continue;
      }
      manifest->funcToModule[name] = currModule;
    }

    entry = manifest;
    return entry;
  }
};

} // namespace wasm

#endif // wasm_ir_split_manifest_h
