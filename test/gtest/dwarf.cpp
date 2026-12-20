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

#include "pass.h"
#include "print-test.h"
#include "wasm-binary.h"
#include "wasm-debug.h"

using namespace wasm;

TEST_F(PrintTest, RemovingTaggedCatchPreservesCatchAllLocation) {
  Module input;
  parseWast(input,
            "(module (tag $t) (func (try (do) (catch $t) (catch_all))))");
  // Supply debug data at read time so the reader tracks instruction PCs.
  input.customSections.push_back({".debug_ranges", {}});
  BufferWithRandomAccess bytes;
  WasmBinaryWriter(&input, bytes, PassOptions{}).write();
  std::vector<char> binary(bytes.begin(), bytes.end());
  Module wasm;
  WasmBinaryReader reader(wasm, FeatureSet::All, binary);
  reader.setDWARF(true);
  reader.read();
  auto* expr = wasm.functions.front()->body->cast<Try>();
  expr->catchTags.clear();
  expr->catchBodies.erase(expr->catchBodies.begin());

  // The catch_all range [7, 9) should move back by the two removed bytes.
  auto& ranges = wasm.customSections.front().data;
  ranges = {7, 0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  BufferWithRandomAccess output;
  WasmBinaryWriter(&wasm, output, PassOptions{}).write();
  EXPECT_EQ(
    ranges,
    (std::vector<char>{5, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
}

TEST_F(PrintTest, RemovedCatchDoesNotGrowSharedDelimiterStorage) {
  Module wasm;
  parseWast(wasm, "(module (tag $t) (func (try (do) (catch $t))))");
  auto& func = *wasm.functions.front();
  auto* expr = func.body->cast<Try>();
  // The second catch was removed between reading and writing the module.
  func.delimiterLocations[expr][BinaryLocations::taggedCatch(0)] = 7;
  func.delimiterLocations[expr][BinaryLocations::taggedCatch(1)] = 9;
  BinaryLocations emitted;
  emitted.delimiters[expr][BinaryLocations::taggedCatch(0)] = 5;
  auto size = emitted.delimiters.at(expr).size();
  wasm.customSections.push_back(
    {".debug_ranges", {7, 0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}});

  Debug::writeDWARFSections(wasm, emitted);

  // Other relocation workers may read this same vector concurrently.
  EXPECT_EQ(emitted.delimiters.at(expr).size(), size);
  EXPECT_EQ(
    wasm.customSections.front().data,
    (std::vector<char>{0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
}
