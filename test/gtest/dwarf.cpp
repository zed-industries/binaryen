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

#include <regex>
#include <tuple>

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
  WasmBinaryWriter(&input, bytes, PassOptions()).write();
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
  WasmBinaryWriter(&wasm, output, PassOptions()).write();
  EXPECT_EQ(
    ranges,
    (std::vector<char>{5, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
}

// Reads six nops with debug info, reorders them, and writes them again. A
// lexical block's range list holds the second to the fifth, [4, 8).
static std::vector<char> relocateRangeAfter(const std::vector<Index>& order) {
  Module input;
  auto parsed = WATParser::parseModule(
    input, "(module (func (nop) (nop) (nop) (nop) (nop) (nop)))");
  EXPECT_FALSE(parsed.getErr());
  // Supply debug data at read time so the reader tracks instruction PCs.
  input.customSections.push_back({".debug_ranges", {}});
  BufferWithRandomAccess bytes;
  WasmBinaryWriter(&input, bytes, PassOptions()).write();
  std::vector<char> binary(bytes.begin(), bytes.end());
  Module wasm;
  WasmBinaryReader reader(wasm, FeatureSet::All, binary);
  reader.setDWARF(true);
  reader.read();
  auto& list = wasm.functions.front()->body->cast<Block>()->list;
  std::vector<Expression*> old(list.begin(), list.end());
  for (Index i = 0; i < order.size(); i++) {
    list[i] = old[order[i]];
  }
  // A unit that holds a lexical block with DW_AT_ranges.
  wasm.customSections = {
    {".debug_abbrev", {1, 17, 1, 0, 0, 2, 11, 0, 85, 23, 0, 0, 0}},
    {".debug_info", {14, 0, 0, 0, 4, 0, 0, 0, 0, 0, 4, 1, 2, 0, 0, 0, 0, 0}},
    {".debug_ranges", {4, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}};
  BufferWithRandomAccess output;
  WasmBinaryWriter(&wasm, output, PassOptions()).write();
  return wasm.customSections.back().data;
}

TEST_F(PrintTest, RangeKeepsItsLargestRunWhenInstructionsMoveApart) {
  // The second nop moves to the end, past the sixth. The three that stayed
  // together are at [4, 7). The range must not start at the moved nop, after
  // its own end, nor stretch over the sixth.
  EXPECT_EQ(
    relocateRangeAfter({0, 2, 3, 4, 5, 1}),
    (std::vector<char>{4, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
  // The sixth nop moves in after the second, which is left on its own.
  EXPECT_EQ(
    relocateRangeAfter({0, 1, 5, 2, 3, 4}),
    (std::vector<char>{6, 0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
}

TEST_F(PrintTest, LineRowFollowsEachRunWhenInstructionsMoveApart) {
  Module input;
  parseWast(input,
            "(module (func $f (nop) (call $f) (call $f) (nop) (call $f)))");
  // Supply debug data at read time so the reader tracks instruction PCs.
  input.customSections.push_back({".debug_line", {}});
  BufferWithRandomAccess bytes;
  WasmBinaryWriter(&input, bytes, PassOptions()).write();
  std::vector<char> binary(bytes.begin(), bytes.end());
  Module wasm;
  WasmBinaryReader reader(wasm, FeatureSet::All, binary);
  reader.setDWARF(true);
  reader.read();
  // A compile unit whose line table has line 10 at 3, the first nop, line 20
  // at 8, the second nop, line 0 at 11 and the end of the sequence at 12.
  wasm.customSections = {
    {".debug_abbrev", {1, 17, 0, 16, 23, 0, 0, 0}},
    {".debug_info", {12, 0, 0, 0, 4, 0, 0, 0, 0, 0, 4, 1, 0, 0, 0, 0}},
    {".debug_line",
     {58, 0, 0,  0, 4, 0, 27, 0,   0, 0, 1, 1, 1, char(0xfb), 14, 13,
      0,  1, 1,  1, 1, 0, 0,  0,   1, 0, 0, 1, 0, 97,         46, 99,
      0,  0, 0,  0, 0, 0, 5,  2,   3, 0, 0, 0, 3, 9,          1,  2,
      5,  3, 10, 1, 2, 3, 3,  108, 1, 2, 1, 0, 1, 1}}};
  // Move the second call, on line 10, to the end of the function, past the
  // instructions on line 20.
  auto& list = wasm.functions.front()->body->cast<Block>()->list;
  auto* moved = list[2];
  list.erase(list.begin() + 2);
  list.push_back(moved);
  BufferWithRandomAccess output;
  WasmBinaryWriter(&wasm, output, PassOptions()).write();

  testing::internal::CaptureStdout();
  Debug::dumpDWARF(wasm);
  auto dump = testing::internal::GetCapturedStdout();
  std::vector<std::tuple<int, int, bool>> rows;
  std::regex row(" 0x([0-9a-f]{16}) +([0-9]+) [^\n]*");
  for (std::sregex_iterator it(dump.begin(), dump.end(), row), end; it != end;
       ++it) {
    rows.emplace_back(std::stoi((*it)[1], nullptr, 16),
                      std::stoi((*it)[2]),
                      it->str().find("end_sequence") != std::string::npos);
  }
  // The moved call is at 9. It keeps line 10 rather than taking line 20 from
  // the row that now precedes it.
  EXPECT_EQ(rows,
            (std::vector<std::tuple<int, int, bool>>{
              {3, 10, false}, {6, 20, false}, {9, 10, false}, {12, 10, true}}));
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
