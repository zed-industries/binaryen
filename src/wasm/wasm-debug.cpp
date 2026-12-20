/*
 * Copyright 2019 WebAssembly Community Group participants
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

#include "wasm-debug.h"
#include "wasm.h"

#ifdef BUILD_LLVM_DWARF

#include <exception>
#include <map>
#include <mutex>

#include "support/threads.h"

#ifdef __clang__
// DWARFEmitter.h transitively includes llvm/ADT/iterator.h, which uses
// std::iterator, which is deprecated in C++17. This can trigger a deprecation
// warning which if -Werror is enabled can cause the build to fail. That warning
// is suppressed while including DWARFEmitter.h to allow the build to succeed.
#pragma clang diagnostic push
#pragma clang diagnostic warning "-Wdeprecated-declarations"
#endif

#include "llvm/ObjectYAML/DWARFEmitter.h"

#ifdef __clang__
#pragma clang diagnostic pop
#endif

#include "../../third_party/llvm-project/DWARFVisitor.h"
#include "llvm/DebugInfo/DWARF/DWARFAttribute.h"
#include "llvm/DebugInfo/DWARF/DWARFExpression.h"
#include "llvm/ObjectYAML/DWARFYAML.h"
#include "llvm/Support/LEB128.h"
#include "llvm/include/llvm/DebugInfo/DWARFContext.h"

llvm::Error dwarf2yaml(llvm::DWARFContext& DCtx,
                       llvm::DWARFYAML::Data& Y,
                       bool includeStrings);
#endif

#include "wasm-binary.h"
#include "wasm-debug.h"
#include "wasm.h"

namespace wasm::Debug {

bool isDWARFSection(Name name) { return name.startsWith(".debug_"); }

bool hasDWARFSections(const Module& wasm) {
  for (auto& section : wasm.customSections) {
    if (isDWARFSection(section.name)) {
      return true;
    }
  }
  return false;
}

#ifdef BUILD_LLVM_DWARF

// In wasm32 the address size is 32 bits.
static const size_t AddressSize = 4;

struct BinaryenDWARFInfo {
  llvm::StringMap<std::unique_ptr<llvm::MemoryBuffer>> sections;
  std::unique_ptr<llvm::DWARFContext> context;

  BinaryenDWARFInfo(const Module& wasm) {
    // Get debug sections from the wasm.
    for (auto& section : wasm.customSections) {
      if (Name(section.name).startsWith(".debug_") && section.data.data()) {
        // The context borrows the module's sections. A Wasm custom section
        // need not have a trailing byte beyond its payload.
        sections[section.name.substr(1)] = llvm::MemoryBuffer::getMemBuffer(
          llvm::StringRef(section.data.data(), section.data.size()),
          "",
          /*RequiresNullTerminator=*/false);
      }
    }
    // Parse debug sections.
    uint8_t addrSize = AddressSize;
    bool isLittleEndian = true;
    context = llvm::DWARFContext::create(sections, addrSize, isLittleEndian);
    if (context->getMaxVersion() > 4) {
      std::cerr << "warning: unsupported DWARF version ("
                << context->getMaxVersion() << ")\n";
    }
  }
};

void dumpDWARF(const Module& wasm) {
  BinaryenDWARFInfo info(wasm);
  std::cout << "DWARF debug info\n";
  std::cout << "================\n\n";
  for (auto& section : wasm.customSections) {
    if (Name(section.name).startsWith(".debug_")) {
      std::cout << "Contains section " << section.name << " ("
                << section.data.size() << " bytes)\n";
    }
  }
  llvm::DIDumpOptions options;
  options.DumpType = llvm::DIDT_All;
  options.ShowChildren = true;
  options.Verbose = true;
  info.context->dump(llvm::outs(), options);
}

bool shouldPreserveDWARF(PassOptions& options, Module& wasm) {
  return options.debugInfo && hasDWARFSections(wasm);
}

//
// Big picture: We use a DWARFContext to read data, then DWARFYAML support
// code to write it. That is not the main LLVM Dwarf code used for writing
// object files, but it avoids us create a "fake" MC layer, and provides a
// simple way to write out the debug info. Likely the level of info represented
// in the DWARFYAML::Data object is sufficient for Binaryen's needs, but if not,
// we may need a different approach.
//
// In more detail:
//
// 1. Binary sections => DWARFContext:
//
//     llvm::DWARFContext::create(sections..)
//
// 2. DWARFContext => DWARFYAML::Data
//
//     llvm::Error dwarf2yaml(DWARFContext&, DWARFYAML::Data&, bool);
//
// 3. DWARFYAML::Data => binary sections
//
//     StringMap<std::unique_ptr<MemoryBuffer>>
//     EmitDebugSections(llvm::DWARFYAML::Data &DI, bool ApplyFixups);
//

// Represents the state when parsing a line table.
struct LineState {
  uint32_t addr = 0;
  // TODO sectionIndex?
  uint32_t line = 1;
  uint32_t col = 0;
  uint32_t file = 1;
  uint32_t isa = 0;
  uint32_t discriminator = 0;
  bool isStmt;
  bool basicBlock = false;
  bool prologueEnd = false;
  bool epilogueBegin = false;
  bool endSequence = false;
  // Each instruction is part of a sequence, all of which get the same ID. The
  // order within a sequence may change if binaryen reorders things, which means
  // that we can't track the end_sequence location and assume it is at the end -
  // we must track sequences and then emit an end for each one.
  // -1 is an invalid marker value (note that this assumes we can fit all ids
  // into just under 32 bits).
  uint32_t sequenceId = -1;

  LineState(const LineState& other) = default;
  LineState(const llvm::DWARFYAML::LineTable& table, uint32_t sequenceId)
    : isStmt(table.DefaultIsStmt), sequenceId(sequenceId) {}

  LineState& operator=(const LineState& other) = default;

  // Updates the state, and returns whether a new row is ready to be emitted.
  bool update(llvm::DWARFYAML::LineTableOpcode& opcode,
              const llvm::DWARFYAML::LineTable& table) {
    switch (opcode.Opcode) {
      case 0: {
        // Extended opcodes
        switch (opcode.SubOpcode) {
          case llvm::dwarf::DW_LNE_set_address: {
            addr = opcode.Data;
            break;
          }
          case llvm::dwarf::DW_LNE_end_sequence: {
            endSequence = true;
            return true;
          }
          case llvm::dwarf::DW_LNE_set_discriminator: {
            discriminator = opcode.Data;
            break;
          }
          case llvm::dwarf::DW_LNE_define_file: {
            Fatal() << "TODO: DW_LNE_define_file";
          }
          default: {
            // An unknown opcode, ignore.
            std::cerr << "warning: unknown subopcode " << opcode.SubOpcode
                      << " (this may be an unsupported version of DWARF)\n";
          }
        }
        break;
      }
      case llvm::dwarf::DW_LNS_set_column: {
        col = opcode.Data;
        break;
      }
      case llvm::dwarf::DW_LNS_set_prologue_end: {
        prologueEnd = true;
        break;
      }
      case llvm::dwarf::DW_LNS_set_epilogue_begin: {
        epilogueBegin = true;
        break;
      }
      case llvm::dwarf::DW_LNS_copy: {
        return true;
      }
      case llvm::dwarf::DW_LNS_advance_pc: {
        if (table.MinInstLength != 1) {
          std::cerr << "warning: bad MinInstLength "
                       "(this may be an unsupported DWARF version)";
        }
        addr += opcode.Data;
        break;
      }
      case llvm::dwarf::DW_LNS_advance_line: {
        line += opcode.SData;
        break;
      }
      case llvm::dwarf::DW_LNS_set_file: {
        file = opcode.Data;
        break;
      }
      case llvm::dwarf::DW_LNS_negate_stmt: {
        isStmt = !isStmt;
        break;
      }
      case llvm::dwarf::DW_LNS_set_basic_block: {
        basicBlock = true;
        break;
      }
      case llvm::dwarf::DW_LNS_const_add_pc: {
        uint8_t AdjustOpcode = 255 - table.OpcodeBase;
        uint64_t AddrOffset =
          (AdjustOpcode / table.LineRange) * table.MinInstLength;
        addr += AddrOffset;
        break;
      }
      case llvm::dwarf::DW_LNS_fixed_advance_pc: {
        addr += opcode.Data;
        break;
      }
      case llvm::dwarf::DW_LNS_set_isa: {
        isa = opcode.Data;
        break;
      }
      default: {
        if (opcode.Opcode >= table.OpcodeBase) {
          // Special opcode: adjust line and addr, using some math.
          uint8_t AdjustOpcode =
            opcode.Opcode - table.OpcodeBase; // 20 - 13 = 7
          uint64_t AddrOffset = (AdjustOpcode / table.LineRange) *
                                table.MinInstLength; // (7 / 14) * 1 = 0
          int32_t LineOffset =
            table.LineBase +
            (AdjustOpcode % table.LineRange); // -5 + (7 % 14) = 2
          line += LineOffset;
          addr += AddrOffset;
          return true;
        } else {
          Fatal() << "unknown debug line opcode: " << std::hex << opcode.Opcode;
        }
      }
    }
    return false;
  }

  // Checks if this starts a new range of addresses. Each range is a set of
  // related addresses, where in particular, if the first has been zeroed out
  // by the linker, we must omit the entire range. (If we do not, then the
  // initial range is 0 and the others are offsets relative to it, which will
  // look like random addresses, perhaps into the middle of instructions, and
  // perhaps that happen to collide with real ones.)
  bool startsNewRange(llvm::DWARFYAML::LineTableOpcode& opcode) {
    return opcode.Opcode == 0 &&
           opcode.SubOpcode == llvm::dwarf::DW_LNE_set_address;
  }

  bool needToEmit() {
    // Zero values imply we can ignore this line.
    // https://github.com/WebAssembly/debugging/issues/9#issuecomment-567720872
    return line != 0 && addr != 0;
  }

  // Given an old state, emit the diff from it to this state into a new line
  // table entry (that will be emitted in the updated DWARF debug line section).
  void emitDiff(const LineState& old,
                std::vector<llvm::DWARFYAML::LineTableOpcode>& newOpcodes,
                const llvm::DWARFYAML::LineTable& table,
                bool endSequence) const {
    bool useSpecial = false;
    if (addr != old.addr || line != old.line) {
      // Try to use a special opcode TODO
    }
    if (addr != old.addr && !useSpecial) {
      // len = 1 (subopcode) + 4 (wasm32 address)
      // FIXME: look at AddrSize on the Unit.
      auto item = makeItem(llvm::dwarf::DW_LNE_set_address, 5);
      item.Data = addr;
      newOpcodes.push_back(item);
    }
    if (line != old.line && !useSpecial) {
      auto item = makeItem(llvm::dwarf::DW_LNS_advance_line);
      // In wasm32 we have 32-bit addresses, and the delta here might be
      // negative (note that SData is 64-bit, as LLVM supports 64-bit
      // addresses too).
      item.SData = int32_t(line - old.line);
      newOpcodes.push_back(item);
    }
    if (col != old.col) {
      auto item = makeItem(llvm::dwarf::DW_LNS_set_column);
      item.Data = col;
      newOpcodes.push_back(item);
    }
    if (file != old.file) {
      auto item = makeItem(llvm::dwarf::DW_LNS_set_file);
      item.Data = file;
      newOpcodes.push_back(item);
    }
    if (isa != old.isa) {
      auto item = makeItem(llvm::dwarf::DW_LNS_set_isa);
      item.Data = isa;
      newOpcodes.push_back(item);
    }
    if (discriminator != old.discriminator) {
      // The discriminator is ULEB128, unlike the fixed-width set_address.
      auto item = makeItem(llvm::dwarf::DW_LNE_set_discriminator,
                           1 + llvm::getULEB128Size(discriminator));
      item.Data = discriminator;
      newOpcodes.push_back(item);
    }
    if (isStmt != old.isStmt) {
      newOpcodes.push_back(makeItem(llvm::dwarf::DW_LNS_negate_stmt));
    }
    if (basicBlock != old.basicBlock) {
      assert(basicBlock);
      newOpcodes.push_back(makeItem(llvm::dwarf::DW_LNS_set_basic_block));
    }
    if (prologueEnd) {
      newOpcodes.push_back(makeItem(llvm::dwarf::DW_LNS_set_prologue_end));
    }
    if (epilogueBegin) {
      newOpcodes.push_back(makeItem(llvm::dwarf::DW_LNS_set_epilogue_begin));
    }
    if (useSpecial) {
      // Emit a special, which emits a line automatically.
      // TODO
    } else {
      // Emit the line manually.
      if (endSequence) {
        // len = 1 (subopcode)
        newOpcodes.push_back(makeItem(llvm::dwarf::DW_LNE_end_sequence, 1));
      } else {
        newOpcodes.push_back(makeItem(llvm::dwarf::DW_LNS_copy));
      }
    }
  }

  // Some flags are automatically reset after each debug line.
  void resetAfterLine() {
    prologueEnd = false;
    epilogueBegin = false;
    basicBlock = false;
    discriminator = 0;
  }

private:
  llvm::DWARFYAML::LineTableOpcode
  makeItem(llvm::dwarf::LineNumberOps opcode) const {
    llvm::DWARFYAML::LineTableOpcode item = {};
    item.Opcode = opcode;
    return item;
  }

  llvm::DWARFYAML::LineTableOpcode
  makeItem(llvm::dwarf::LineNumberExtendedOps opcode, uint64_t len) const {
    auto item = makeItem(llvm::dwarf::LineNumberOps(0));
    // All the length after the len field itself, including the subopcode
    // (1 byte).
    item.ExtLen = len;
    item.SubOpcode = opcode;
    return item;
  }
};

// Represents a mapping of addresses to expressions. We track beginnings and
// endings of expressions separately, since the end of one (which is one past
// the end in DWARF notation) overlaps with the beginning of the next, and also
// to let us use contextual information (we may know we are looking up the end
// of an instruction).
struct AddrExprMap {
  struct Instruction {
    BinaryLocation start, end;
    Expression* expr;
  };
  // We need sorted instruction boundaries for rounding DWARF addresses
  // anyway. Use the same indexes for exact lookups, without allocating two
  // additional hash table nodes per instruction.
  std::vector<Instruction> starts, ends;

  // Some instructions have delimiter binary locations, like the else and end in
  // and if. Track those separately, including their expression and their id
  // ("else", "end", etc.), as they are rare, and we don't want to
  // bloat the common case which is represented in the earlier maps.
  struct DelimiterInfo {
    Expression* expr;
    size_t id;
  };
  std::map<BinaryLocation, DelimiterInfo> delimiterMap;

  // Construct the map from the binaryLocations loaded from the wasm.
  AddrExprMap(const Module& wasm) {
    size_t count = 0;
    for (auto& func : wasm.functions) {
      count += func->expressionLocations.size();
    }
    starts.reserve(count);
    for (auto& func : wasm.functions) {
      for (auto& [expr, span] : func->expressionLocations) {
        starts.push_back({span.start, span.end, expr});
      }
      for (auto& [expr, delim] : func->delimiterLocations) {
        add(expr, delim);
      }
    }
    std::ranges::sort(starts, {}, &Instruction::start);
    ends = starts;
    std::ranges::sort(ends, {}, &Instruction::end);
    assert(std::ranges::adjacent_find(starts, {}, &Instruction::start) ==
           starts.end());
    assert(std::ranges::adjacent_find(ends, {}, &Instruction::end) ==
           ends.end());
  }

  // A DWARF boundary may lie inside an instruction's encoded operands. PCs
  // execute at opcode boundaries: rounding up preserves which instructions
  // belong to a half-open source range without guessing an operand's new size.
  BinaryLocation normalize(BinaryLocation address) const {
    auto next =
      std::ranges::lower_bound(starts, address, {}, &Instruction::start);
    if (next == starts.begin() ||
        (next != starts.end() && address == next->start) ||
        address >= std::prev(next)->end) {
      return address;
    }
    // We are inside a span, so there is at least one end at or after address.
    auto boundary =
      std::ranges::lower_bound(ends, address, {}, &Instruction::end)->end;
    if (next != starts.end()) {
      boundary = std::min(boundary, next->start);
    }
    auto delimiter = delimiterMap.lower_bound(address);
    if (delimiter != delimiterMap.end()) {
      boundary = std::min(boundary, delimiter->first);
    }
    return boundary;
  }

  Expression* getStart(BinaryLocation addr) const {
    auto it = std::ranges::lower_bound(starts, addr, {}, &Instruction::start);
    return it != starts.end() && it->start == addr ? it->expr : nullptr;
  }

  Expression* getEnd(BinaryLocation addr) const {
    auto it = std::ranges::lower_bound(ends, addr, {}, &Instruction::end);
    return it != ends.end() && it->end == addr ? it->expr : nullptr;
  }

  DelimiterInfo getDelimiter(BinaryLocation addr) const {
    auto iter = delimiterMap.find(addr);
    if (iter != delimiterMap.end()) {
      return iter->second;
    }
    return DelimiterInfo{nullptr, BinaryLocations::Invalid};
  }

private:
  void add(Expression* expr,
           const BinaryLocations::DelimiterLocations& delimiter) {
    for (Index i = 0; i < delimiter.size(); i++) {
      if (delimiter[i] != 0) {
        assert(!delimiterMap.contains(delimiter[i]));
        delimiterMap[delimiter[i]] = DelimiterInfo{expr, i};
      }
    }
  }
};

// Represents a mapping of addresses to expressions. As with expressions, we
// track both start and end; here, however, "start" means the "start" and
// "declarations" fields in FunctionLocations, and "end" means the two locations
// of one past the end, and one before it which is the "end" opcode that is
// emitted.
struct FuncAddrMap {
  std::unordered_map<BinaryLocation, Function*> startMap, endMap;
  std::vector<Function*> prologues;

  // Construct the map from the binaryLocations loaded from the wasm.
  FuncAddrMap(const Module& wasm) {
    for (auto& func : wasm.functions) {
      startMap[func->funcLocation.start] = func.get();
      startMap[func->funcLocation.declarations] = func.get();
      startMap[func->funcLocation.instructions] = func.get();
      endMap[func->funcLocation.end - 1] = func.get();
      endMap[func->funcLocation.end] = func.get();
      if (func->funcLocation.instructions > func->funcLocation.start)
        prologues.push_back(func.get());
    }
    std::sort(prologues.begin(), prologues.end(), [](auto* a, auto* b) {
      return a->funcLocation.start < b->funcLocation.start;
    });
  }

  Function* getStart(BinaryLocation addr) const {
    auto iter = startMap.find(addr);
    if (iter != startMap.end()) {
      return iter->second;
    }
    // Producer low_pc values can point inside a multi-byte size LEB or the
    // locals header. All such positions precede the first executable opcode.
    auto next =
      std::upper_bound(prologues.begin(),
                       prologues.end(),
                       addr,
                       [](BinaryLocation address, auto* function) {
                         return address < function->funcLocation.start;
                       });
    if (next != prologues.begin()) {
      auto* function = *std::prev(next);
      if (addr < function->funcLocation.instructions)
        return function;
    }
    return nullptr;
  }

  Function* getEnd(BinaryLocation addr) const {
    auto iter = endMap.find(addr);
    if (iter != endMap.end()) {
      return iter->second;
    }
    return nullptr;
  }
};

// Track locations from the original binary and the new one we wrote, so that
// we can update debug positions.
// We track expressions and functions separately, instead of having a single
// big map of (oldAddr) => (newAddr) because of the potentially ambiguous case
// of the final expression in a function: it's end might be identical in offset
// to the end of the function. So we have two different things that map to the
// same offset. However, if the context is "the end of the function" then the
// updated address is the new end of the function, even if the function ends
// with a different instruction now, as the old last instruction might have
// moved or been optimized out.
struct LocationUpdater {
  Module& wasm;
  const BinaryLocations& newLocations;

  AddrExprMap oldExprAddrMap;
  FuncAddrMap oldFuncAddrMap;

  // Map start of line tables in the debug_line section to their new locations.
  std::unordered_map<BinaryLocation, BinaryLocation> debugLineMap;

  using OldToNew = std::pair<BinaryLocation, BinaryLocation>;

  // Map each .debug_loc list offset to its compile unit's old and new bases.
  std::unordered_map<BinaryLocation, OldToNew> locBases;

  // TODO: for memory efficiency, we may want to do this in a streaming manner,
  //       binary to binary, without YAML IR.

  LocationUpdater(Module& wasm, const BinaryLocations& newLocations)
    : wasm(wasm), newLocations(newLocations), oldExprAddrMap(wasm),
      oldFuncAddrMap(wasm) {}

  // Updates an expression's address. If there was never an instruction at that
  // address, or if there was but if that instruction no longer exists, return
  // 0. Otherwise, return the new updated location.
  BinaryLocation getNewExprStart(BinaryLocation oldAddr) const {
    if (auto* expr = oldExprAddrMap.getStart(oldAddr)) {
      if (auto* span = newLocations.findExpression(expr)) {
        return span->start;
      }
    }
    return 0;
  }

  bool hasOldExprStart(BinaryLocation oldAddr) const {
    return oldExprAddrMap.getStart(oldAddr);
  }

  BinaryLocation getNewExprEnd(BinaryLocation oldAddr) const {
    if (auto* expr = oldExprAddrMap.getEnd(oldAddr)) {
      if (auto* span = newLocations.findExpression(expr)) {
        return span->end;
      }
    }
    return 0;
  }

  bool hasOldExprEnd(BinaryLocation oldAddr) const {
    return oldExprAddrMap.getEnd(oldAddr);
  }

  BinaryLocation getNewFuncStart(BinaryLocation oldAddr) const {
    if (auto* func = oldFuncAddrMap.getStart(oldAddr)) {
      // The function might have been optimized away, check.
      auto iter = newLocations.functions.find(func);
      if (iter != newLocations.functions.end()) {
        auto oldLocations = func->funcLocation;
        auto newLocations = iter->second;
        if (oldAddr == oldLocations.start) {
          return newLocations.start;
        } else if (oldAddr == oldLocations.declarations) {
          return newLocations.declarations;
        } else if (oldAddr == oldLocations.instructions) {
          return newLocations.instructions;
        } else if (oldAddr < oldLocations.instructions) {
          return newLocations.instructions;
        } else {
          WASM_UNREACHABLE("invalid func start");
        }
      }
    }
    return 0;
  }

  bool hasOldFuncStart(BinaryLocation oldAddr) const {
    return oldFuncAddrMap.getStart(oldAddr);
  }

  BinaryLocation getNewFuncEnd(BinaryLocation oldAddr) const {
    if (auto* func = oldFuncAddrMap.getEnd(oldAddr)) {
      // The function might have been optimized away, check.
      auto iter = newLocations.functions.find(func);
      if (iter != newLocations.functions.end()) {
        auto oldLocations = func->funcLocation;
        auto newLocations = iter->second;
        if (oldAddr == oldLocations.end) {
          return newLocations.end;
        } else if (oldAddr == oldLocations.end - 1) {
          return newLocations.end - 1;
        } else {
          WASM_UNREACHABLE("invalid func end");
        }
      }
    }
    return 0;
  }

  // Check for either the end opcode, or one past the end.
  bool hasOldFuncEnd(BinaryLocation oldAddr) const {
    return oldFuncAddrMap.getEnd(oldAddr);
  }

  // Check specifically for the end opcode.
  bool hasOldFuncEndOpcode(BinaryLocation oldAddr) const {
    if (auto* func = oldFuncAddrMap.getEnd(oldAddr)) {
      return oldAddr == func->funcLocation.end - 1;
    }
    return false;
  }

  BinaryLocation getNewDelimiter(BinaryLocation oldAddr) const {
    auto info = oldExprAddrMap.getDelimiter(oldAddr);
    if (info.expr) {
      auto iter = newLocations.delimiters.find(info.expr);
      // A removed catch may leave fewer delimiters. Even const indexing a
      // ZeroInitSmallVector past its end would resize shared worker input.
      if (iter != newLocations.delimiters.end() &&
          info.id < iter->second.size()) {
        return iter->second[info.id];
      }
    }
    return 0;
  }

  bool hasOldDelimiter(BinaryLocation oldAddr) const {
    return oldExprAddrMap.getDelimiter(oldAddr).expr;
  }

  // getNewStart|EndAddr utilities.
  // TODO: should we track the start and end of delimiters, even though they
  //       are just one byte?
  BinaryLocation getNewStart(BinaryLocation oldStart) const {
    oldStart = normalizeAddress(oldStart);
    if (hasOldFuncStart(oldStart)) {
      return getNewFuncStart(oldStart);
    } else if (hasOldExprStart(oldStart)) {
      return getNewExprStart(oldStart);
    } else if (hasOldDelimiter(oldStart)) {
      return getNewDelimiter(oldStart);
    }
    // A source scope can start on a structured expression's final `end`
    // opcode. Expression spans record the position just after that byte.
    if (hasOldExprEnd(oldStart + 1)) {
      if (auto end = getNewExprEnd(oldStart + 1))
        return end - 1;
      return getNewExprStart(oldStart + 1);
    }
    return 0;
  }

  BinaryLocation getNewEnd(BinaryLocation oldEnd) const {
    oldEnd = normalizeAddress(oldEnd);
    if (hasOldExprStart(oldEnd)) {
      if (auto start = getNewExprStart(oldEnd))
        return start;
    }
    if (hasOldFuncStart(oldEnd) && !hasOldFuncEnd(oldEnd))
      return getNewFuncStart(oldEnd);
    if (hasOldFuncEnd(oldEnd)) {
      return getNewFuncEnd(oldEnd);
    } else if (hasOldExprEnd(oldEnd)) {
      return getNewExprEnd(oldEnd);
    } else if (hasOldDelimiter(oldEnd)) {
      return getNewDelimiter(oldEnd);
    }
    return 0;
  }

  BinaryLocation getNewDebugLineLocation(BinaryLocation old) const {
    auto it = debugLineMap.find(old);
    if (it == debugLineMap.end()) {
      Fatal() << "missing DWARF line table at offset " << old;
    }
    return it->second;
  }

  BinaryLocation normalizeAddress(BinaryLocation address) const {
    return oldExprAddrMap.normalize(address);
  }

  // Given an offset in .debug_loc, get the old and new compile unit bases.
  OldToNew getCompileUnitBasesForLoc(size_t offset) const {
    auto iter = locBases.find(offset);
    if (iter != locBases.end()) {
      return iter->second;
    }
    return OldToNew{0, 0};
  }
};

// A tombstone value is a value that is placed where something used to exist,
// but no longer does, like a reference to a function that was DCE'd out during
// linking. In theory the value can be any invalid location, and tools will
// basically ignore it.
// Earlier LLVM used to use 0 there, and newer versions use -1 or -2 depending
// on the DWARF section. For now, support them all, but TODO stop supporting 0,
// as there are apparently some possible corner cases where 0 is a valid value.
static bool isTombstone(uint32_t x) {
  return x == 0 || x == uint32_t(-1) || x == uint32_t(-2);
}

// Tables and units vary widely in size. Let idle workers pick up the next
// index, keeping layout and cross-unit references in their original order.
template<typename F>
static void parallelFor(size_t count, F update, size_t batch = 1) {
  if (count <= batch) {
    for (size_t i = 0; i < count; ++i) {
      update(i);
    }
    return;
  }
  auto* pool = ThreadPool::get();
  std::atomic<size_t> next{0};
  std::exception_ptr failure;
  std::once_flag failed;
  std::vector<std::function<ThreadWorkState()>> workers(pool->size(), [&]() {
    auto start = next.fetch_add(batch, std::memory_order_relaxed);
    if (start >= count) {
      return ThreadWorkState::Finished;
    }
    try {
      for (auto i = start; i < std::min(start + batch, count); ++i) {
        update(i);
      }
    } catch (...) {
      // In particular, THROW_ON_FATAL embedders expect errors on the caller,
      // not an uncaught exception on a worker thread.
      std::call_once(failed, [&] { failure = std::current_exception(); });
      next.store(count, std::memory_order_relaxed);
      return ThreadWorkState::Finished;
    }
    return ThreadWorkState::More;
  });
  pool->work(workers);
  if (failure) {
    std::rethrow_exception(failure);
  }
}

// Update debug lines, and update the locationUpdater with debug line offset
// changes so we can update offsets into the debug line section.
static void updateDebugLines(llvm::DWARFYAML::Data& data,
                             LocationUpdater& locationUpdater,
                             bool is64) {
  std::vector<size_t> computedLengths(data.DebugLines.size());
  parallelFor(data.DebugLines.size(), [&](size_t index) {
    auto& table = data.DebugLines[index];
    uint32_t sequenceId = 0;
    // Parse the original opcodes and emit new ones.
    LineState state(table, sequenceId);
    // All the addresses we need to write out.
    std::vector<LineState> newRows;
    std::unordered_map<uint64_t, size_t> rowIndices;
    // If the address was zeroed out, we must omit the entire range (we could
    // also leave it unchanged, so that the debugger ignores it based on the
    // initial zero; but it's easier and better to just not emit it at all).
    bool omittingRange = false;
    auto visit = [&](auto& opcode) {
      // Update the state, and check if we have a new row to emit.
      if (state.startsNewRange(opcode)) {
        omittingRange = false;
      }
      if (state.update(opcode, table)) {
        if (isTombstone(state.addr)) {
          omittingRange = true;
        }
        if (omittingRange) {
          if (state.endSequence)
            sequenceId++;
          state = LineState(table, sequenceId);
          return;
        }
        // An expression may not exist for this line table item, if we optimized
        // it away.
        BinaryLocation oldAddr = locationUpdater.normalizeAddress(state.addr);
        BinaryLocation newAddr = 0;
        if (locationUpdater.hasOldExprStart(oldAddr)) {
          newAddr = locationUpdater.getNewExprStart(oldAddr);
        }
        // Test for a function's end address first, as LLVM output appears to
        // use 1-past-the-end-of-the-function as a location in that function,
        // and not the next (but the first byte of the next function, which is
        // ambiguously identical to that value, is used at least in low_pc).
        else if (locationUpdater.hasOldFuncEnd(oldAddr)) {
          newAddr = locationUpdater.getNewFuncEnd(oldAddr);
        } else if (locationUpdater.hasOldFuncStart(oldAddr)) {
          newAddr = locationUpdater.getNewFuncStart(oldAddr);
        } else if (locationUpdater.hasOldDelimiter(oldAddr)) {
          newAddr = locationUpdater.getNewDelimiter(oldAddr);
        } else if (locationUpdater.hasOldExprEnd(oldAddr)) {
          newAddr = locationUpdater.getNewExprEnd(oldAddr);
        } else {
          newAddr = locationUpdater.getNewStart(oldAddr);
        }
        if (newAddr && state.needToEmit()) {
          // Deduplicate within a sequence, not across an adjacent end/start.
          uint64_t key = (uint64_t(state.sequenceId) << 32) | newAddr;
          auto [entry, inserted] = rowIndices.emplace(key, newRows.size());
          if (inserted) {
            newRows.push_back(state);
          } else {
            newRows[entry->second] = state;
          }
          newRows[entry->second].addr = newAddr;
        }
        state.resetAfterLine();
        if (opcode.Opcode == 0 &&
            opcode.SubOpcode == llvm::dwarf::DW_LNE_end_sequence) {
          sequenceId++;
          // We assume the number of sequences can fit in 32 bits, and -1 is
          // an invalid value.
          assert(sequenceId != uint32_t(-1));
          state = LineState(table, sequenceId);
        }
      }
    };
    if (!llvm::DWARFYAML::ReadLineOpcodes(table, visit)) {
      // Leave the length unset. Diagnose on the caller after all workers
      // have released the pool locks.
      return;
    }
    // Sort the new addresses (which may be substantially different from the
    // original layout after optimization).
    auto byAddress = [](const LineState& left, const LineState& right) {
      if (left.addr != right.addr)
        return left.addr < right.addr;
      if (left.endSequence != right.endSequence)
        return left.endSequence;
      return left.sequenceId < right.sequenceId;
    };
    std::sort(newRows.begin(), newRows.end(), byAddress);
    // Emit a new line table.
    {
      for (size_t i = 0; i < newRows.size(); i++) {
        LineState state = newRows[i];
        assert(state.needToEmit());
        LineState lastState(table, -1);
        if (i != 0) {
          lastState = newRows[i - 1];
          // If the last line is in another sequence, clear the old state, as
          // there is nothing to diff to.
          if (lastState.sequenceId != state.sequenceId ||
              lastState.endSequence) {
            lastState = LineState(table, -1);
          }
        }
        lastState.resetAfterLine();
        // This line ends a sequence if there is no next line after it, or if
        // the next line is in a different sequence.
        bool endSequence = state.endSequence || i + 1 == newRows.size() ||
                           newRows[i + 1].sequenceId != state.sequenceId;
        state.emitDiff(lastState, table.Opcodes, table, endSequence);
      }
    }
    // Measure and emit in the same pass. If lowering changes the address
    // width or the length field, keep the opcodes for re-encoding after layout.
    auto encoded = llvm::DWARFYAML::EncodeLineTable(table, data);
    computedLengths[index] = encoded.size();
    if (!data.CompileUnits.empty() &&
        data.CompileUnits.front().AddrSize == (is64 ? 8 : 4) &&
        !table.Length.isDWARF64()) {
      table.Encoded = std::move(encoded);
      std::vector<llvm::DWARFYAML::LineTableOpcode>().swap(table.Opcodes);
    }
  });
  BinaryLocation newLocation = 0;
  for (size_t i = 0; i < data.DebugLines.size(); i++) {
    if (!computedLengths[i]) {
      Fatal() << "invalid DWARF line opcode";
    }
    auto& table = data.DebugLines[i];
    auto oldLocation = table.Position;
    locationUpdater.debugLineMap[oldLocation] = newLocation;
    table.Position = newLocation;
    newLocation += computedLengths[i] + AddressSize;
    table.Length.setLength(computedLengths[i]);
  }
}

// Iterate in parallel over a DwarfContext representation element and a
// YAML element, which parallel each other.
template<typename T, typename U, typename W>
static void iterContextAndYAML(const T& contextList, U& yamlList, W func) {
  auto yamlValue = yamlList.begin();
  for (const auto& contextValue : contextList) {
    assert(yamlValue != yamlList.end());
    func(contextValue, *yamlValue);
    yamlValue++;
  }
  assert(yamlValue == yamlList.end());
}

struct UnitLocations {
  LocationUpdater::OldToNew bases{};
  std::vector<BinaryLocation> offsets;
};

// Update a YAML entry and collect references to .debug_loc in this unit.
static void updateDIE(const llvm::DWARFDebugInfoEntry& DIE,
                      llvm::DWARFYAML::Entry& yamlEntry,
                      const llvm::DWARFAbbreviationDeclaration* abbrevDecl,
                      const LocationUpdater& locationUpdater,
                      UnitLocations& locations) {
  auto tag = DIE.getTag();
  // Pairs of low/high_pc require some special handling, as the high
  // may be an offset relative to the low. First, process everything but
  // the high pcs, so we see the low pcs first.
  BinaryLocation oldLowPC = 0, newLowPC = 0;
  iterContextAndYAML(
    abbrevDecl->attributes(),
    yamlEntry.Values,
    [&](const llvm::DWARFAbbreviationDeclaration::AttributeSpec& attrSpec,
        llvm::DWARFYAML::FormValue& yamlValue) {
      auto attr = attrSpec.Attr;
      if (attr == llvm::dwarf::DW_AT_low_pc) {
        // This is an address.
        BinaryLocation oldValue = yamlValue.Value, newValue = 0;
        if (tag == llvm::dwarf::DW_TAG_GNU_call_site ||
            tag == llvm::dwarf::DW_TAG_inlined_subroutine ||
            tag == llvm::dwarf::DW_TAG_lexical_block ||
            tag == llvm::dwarf::DW_TAG_label) {
          newValue = locationUpdater.getNewStart(oldValue);
        } else if (tag == llvm::dwarf::DW_TAG_compile_unit) {
          newValue = locationUpdater.getNewFuncStart(oldValue);
          // Per the DWARF spec, "The base address of a compile unit is
          // defined as the value of the DW_AT_low_pc attribute, if present."
          locations.bases = {oldValue, newValue};
        } else if (tag == llvm::dwarf::DW_TAG_subprogram) {
          newValue = locationUpdater.getNewFuncStart(oldValue);
        } else {
          Fatal() << "unknown tag with low_pc "
                  << llvm::dwarf::TagString(tag).str();
        }
        oldLowPC = oldValue;
        newLowPC = newValue;
        yamlValue.Value = newValue;
      } else if (attr == llvm::dwarf::DW_AT_stmt_list) {
        // This is an offset into the debug line section.
        yamlValue.Value =
          locationUpdater.getNewDebugLineLocation(yamlValue.Value);
      } else if (attr == llvm::dwarf::DW_AT_location &&
                 attrSpec.Form == llvm::dwarf::DW_FORM_sec_offset) {
        locations.offsets.push_back(yamlValue.Value);
      }
    });
  // Next, process the high_pcs.
  // TODO: do this more efficiently, without a second traversal (but that's a
  //       little tricky given the special double-traversal we have).
  iterContextAndYAML(
    abbrevDecl->attributes(),
    yamlEntry.Values,
    [&](const llvm::DWARFAbbreviationDeclaration::AttributeSpec& attrSpec,
        llvm::DWARFYAML::FormValue& yamlValue) {
      auto attr = attrSpec.Attr;
      if (attr != llvm::dwarf::DW_AT_high_pc) {
        return;
      }
      BinaryLocation oldValue = yamlValue.Value, newValue = 0;
      if (isTombstone(oldLowPC) || isTombstone(newLowPC)) {
        yamlValue.Value = uint64_t(0);
        return;
      }
      bool isRelative = llvm::DWARFFormValue(attrSpec.Form)
                          .isFormClass(llvm::DWARFFormValue::FC_Constant);
      if (isRelative) {
        oldValue += oldLowPC;
      }
      if (tag == llvm::dwarf::DW_TAG_GNU_call_site ||
          tag == llvm::dwarf::DW_TAG_inlined_subroutine ||
          tag == llvm::dwarf::DW_TAG_lexical_block ||
          tag == llvm::dwarf::DW_TAG_label) {
        newValue = locationUpdater.getNewEnd(oldValue);
      } else if (tag == llvm::dwarf::DW_TAG_compile_unit ||
                 tag == llvm::dwarf::DW_TAG_subprogram) {
        newValue = locationUpdater.getNewEnd(oldValue);
      } else {
        Fatal() << "unknown tag with low_pc "
                << llvm::dwarf::TagString(tag).str();
      }
      if (isRelative) {
        // A removed end location must not turn into a huge unsigned length.
        newValue = newValue >= newLowPC ? newValue - newLowPC : 0;
      }
      yamlValue.Value = newValue;
    });
}

static void updateCompileUnits(const BinaryenDWARFInfo& info,
                               llvm::DWARFYAML::Data& yaml,
                               LocationUpdater& locationUpdater,
                               bool is64) {
  // Materialize the ranges on the caller: LLVM's dies() can parse lazily.
  using DIEs = decltype(std::declval<llvm::DWARFUnit&>().dies());
  std::vector<DIEs> dies;
  for (auto& unit : info.context->compile_units()) {
    dies.push_back(unit->dies());
  }
  assert(dies.size() == yaml.CompileUnits.size());
  std::vector<UnitLocations> locations(dies.size());
  parallelFor(dies.size(), [&](size_t i) {
    auto& unit = yaml.CompileUnits[i];
    // Memory64Lowering may change the width of DW_AT_low_pc.
    auto newAddrSize = is64 ? 8 : 4;
    if (newAddrSize != unit.AddrSize) {
      unit.AddrSize = newAddrSize;
      unit.AddrSizeChanged = true;
    }
    iterContextAndYAML(
      dies[i], unit.Entries, [&](const auto& die, auto& entry) {
        if (auto* abbrev = die.getAbbreviationDeclarationPtr()) {
          updateDIE(die, entry, abbrev, locationUpdater, locations[i]);
        }
      });
  });
  // Preserve the serial traversal's last-unit-wins rule for shared offsets.
  for (auto& unit : locations) {
    for (auto offset : unit.offsets) {
      locationUpdater.locBases[offset] = unit.bases;
    }
  }
}

static void updateRanges(llvm::DWARFYAML::Data& yaml,
                         const LocationUpdater& locationUpdater) {
  for (auto& set : yaml.ARanges) {
    std::erase_if(set.Descriptors, [&](auto& range) {
      auto start = locationUpdater.getNewStart(range.Address);
      auto end = locationUpdater.getNewEnd(range.Address + range.Length);
      if (isTombstone(start) || isTombstone(end) || end <= start) {
        return true;
      }
      range.Address = start;
      range.Length = end - start;
      return false;
    });
  }
  // Unlike location lists, each range can be rewritten independently.
  auto updateRange = [&](size_t i) {
    auto& range = yaml.Ranges[i];
    BinaryLocation oldStart = range.Start, oldEnd = range.End, newStart = 0,
                   newEnd = 0;
    // If this is an end marker (0, 0), or an invalid range (0, x) or (x, 0)
    // then just emit it as it is - either to mark the end, or to mark an
    // invalid entry.
    if (isTombstone(oldStart) || isTombstone(oldEnd)) {
      newStart = oldStart;
      newEnd = oldEnd;
    } else {
      // This was a valid entry; update it.
      newStart = locationUpdater.hasOldFuncEndOpcode(oldStart)
                   ? locationUpdater.getNewFuncEnd(oldStart)
                   : locationUpdater.getNewStart(oldStart);
      newEnd = locationUpdater.getNewEnd(oldEnd);
      if (isTombstone(newStart) || isTombstone(newEnd)) {
        // This part of the range no longer has a mapping, so we must skip it.
        // Don't use (0, 0) as that would be an end marker; emit something
        // invalid for the debugger to ignore.
        newStart = 0;
        newEnd = 1;
      }
      // TODO even if range start and end markers have been preserved,
      // instructions in the middle may have moved around, making the range no
      // longer contiguous. We should check that, and possibly split/merge
      // the range. Or, we may need to have tracking in the IR for this.
    }
    range.Start = newStart;
    range.End = newEnd;
  };
  parallelFor(yaml.Ranges.size(), updateRange, 256);
}

// A location that is ignoreable, i.e., not a special value like 0 or -1 (which
// would indicate an end or a base in .debug_loc).
static const BinaryLocation IGNOREABLE_LOCATION = 1;

static bool isNewBaseLoc(const llvm::DWARFYAML::Loc& loc) {
  return loc.Start == BinaryLocation(-1);
}

static bool isEndMarkerLoc(const llvm::DWARFYAML::Loc& loc) {
  return isTombstone(loc.Start) && isTombstone(loc.End);
}

// Update the .debug_loc section.
static void updateLoc(llvm::DWARFYAML::Data& yaml,
                      const LocationUpdater& locationUpdater) {
  // Similar to ranges, try to update the start and end. Note that here we
  // can't skip since the location description is a variable number of bytes,
  // so we mark no longer valid addresses as empty.
  bool atStart = true;
  // We need to keep positions in the .debug_loc section identical to before
  // (or else we'd need to update their positions too) and so we need to keep
  // base entries around (a base entry is added to every entry after it in the
  // list). However, we may change the base's value as after moving instructions
  // around the old base may not be smaller than all the values relative to it.
  BinaryLocation oldBase, newBase;
  auto& locs = yaml.Locs;
  for (size_t i = 0; i < locs.size(); i++) {
    auto& loc = locs[i];
    if (atStart) {
      std::tie(oldBase, newBase) =
        locationUpdater.getCompileUnitBasesForLoc(loc.CompileUnitOffset);
      atStart = false;
    }
    // By default we copy values over, unless we modify them below.
    BinaryLocation newStart = loc.Start, newEnd = loc.End;
    if (isNewBaseLoc(loc)) {
      // This is a new base.
      // Note that the base is not the address of an instruction, necessarily -
      // it's just a number (seems like it could always be an instruction, but
      // that's not what LLVM emits).
      // We must look forward at everything relative to this base, so that we
      // can emit a new proper base (as mentioned earlier, the original base may
      // not be valid if instructions moved to a position before it - they must
      // be positive offsets from it).
      oldBase = newBase = newEnd;
      BinaryLocation smallest = -1;
      for (size_t j = i + 1; j < locs.size(); j++) {
        auto& futureLoc = locs[j];
        if (isNewBaseLoc(futureLoc) || isEndMarkerLoc(futureLoc)) {
          break;
        }
        auto updatedStart =
          locationUpdater.getNewStart(futureLoc.Start + oldBase);
        // If we found a valid mapping, this is a relevant value for us. If the
        // optimizer removed it, it's a 0, and we can ignore it here - we will
        // emit IGNOREABLE_LOCATION for it later anyhow.
        if (updatedStart != 0) {
          smallest = std::min(smallest, updatedStart);
        }
      }
      // If we found no valid values that will be relativized here, just use 0
      // as the new (never-to-be-used) base, which is less confusing (otherwise
      // the value looks like it means something).
      if (smallest == BinaryLocation(-1)) {
        smallest = 0;
      }
      newBase = newEnd = smallest;
    } else if (isEndMarkerLoc(loc)) {
      // This is an end marker, this list is done; reset the base.
      atStart = true;
    } else {
      // This is a normal entry, try to find what it should be updated to. First
      // de-relativize it to the base to get the absolute address, then look for
      // a new address for it.
      newStart = locationUpdater.getNewStart(loc.Start + oldBase);
      newEnd = locationUpdater.getNewEnd(loc.End + oldBase);
      if (newStart == 0 || newEnd == 0 || newStart > newEnd) {
        // This part of the loc no longer has a mapping, or after the mapping
        // it is no longer a proper span, so we must ignore it.
        newStart = newEnd = IGNOREABLE_LOCATION;
      } else {
        // We picked a new base that ensures it is smaller than the values we
        // will relativize to it.
        assert(newStart >= newBase && newEnd >= newBase);
        newStart -= newBase;
        newEnd -= newBase;
        if (newStart == 0 && newEnd == 0) {
          // After mapping to the new positions, and after relativizing to the
          // base, if we end up with (0, 0) then we must emit something else, as
          // that would be interpreted as the end of a list. As it is an empty
          // span, the actual value doesn't matter, it just has to be != 0.
          // This can happen if the very first span in a compile unit is an
          // empty span, in which case relative to the base of the compile unit
          // we would have (0, 0).
          newStart = newEnd = IGNOREABLE_LOCATION;
        }
      }
      // The loc start and end markers have been preserved. However, TODO
      // instructions in the middle may have moved around, making the loc no
      // longer contiguous, we should check that, and possibly split/merge
      // the loc. Or, we may need to have tracking in the IR for this.
    }
    loc.Start = newStart;
    loc.End = newEnd;
    // Note how the ".Location" field is unchanged.
  }
}

// Re-encode references by target identity rather than repeatedly translating
// already-updated numeric offsets. Variable-length references can themselves
// change the layout, so start them at their minimum width and grow to a
// fixpoint.
class DebugInfoReferences : public llvm::DWARFYAML::Visitor {
  using Unit = llvm::DWARFYAML::Unit;
  using Entry = llvm::DWARFYAML::Entry;
  using Value = llvm::DWARFYAML::FormValue;
  using Attribute = llvm::DWARFYAML::AttributeAbbrev;

  struct Reference {
    Value* value;
    Attribute* attribute;
    Entry* target;
    Unit* unit;
    bool relative;
  };

  std::unordered_map<uint64_t, Entry*> entries;
  std::unordered_map<uint64_t, Unit*> units;
  std::vector<Reference> references;
  Unit* currentUnit = nullptr;
  bool unsupportedExpression = false;
  bool indirectForm = false;

  Entry* findEntry(uint64_t offset) {
    auto iter = entries.find(offset);
    if (iter == entries.end()) {
      Fatal() << "DWARF reference has no DIE at offset " << offset;
    }
    return iter->second;
  }

  Unit* findUnit(uint64_t offset) {
    auto iter = units.find(offset);
    if (iter == units.end()) {
      Fatal() << "DWARF index has no compile unit at offset " << offset;
    }
    return iter->second;
  }

  void checkExpression(llvm::StringRef bytes, Unit& unit) {
    llvm::DWARFExpression expression(
      llvm::DataExtractor(bytes, DebugInfo.IsLittleEndian, unit.AddrSize),
      unit.Version,
      unit.AddrSize);
    for (auto& operation : expression) {
      if (operation.isError()) {
        unsupportedExpression = true;
        break;
      }
      switch (operation.getCode()) {
        case llvm::dwarf::DW_OP_call2:
        case llvm::dwarf::DW_OP_call4:
        case llvm::dwarf::DW_OP_call_ref:
        case llvm::dwarf::DW_OP_convert:
          // These operands are DIE offsets, not ordinary numeric constants.
          unsupportedExpression = true;
          break;
      }
    }
  }

  void onStartCompileUnit(Unit& unit) override { currentUnit = &unit; }

  void onForm(Attribute& attribute, Value& value) override {
    using namespace llvm::dwarf;
    if (attribute.Form == DW_FORM_indirect) {
      indirectForm = true;
    }
    if (!value.BlockData.empty() &&
        (attribute.Form == DW_FORM_exprloc ||
         llvm::DWARFAttribute::mayHaveLocationDescription(
           attribute.Attribute))) {
      checkExpression(llvm::StringRef((const char*)value.BlockData.data(),
                                      value.BlockData.size()),
                      *currentUnit);
    }
    // A growing constant must not be truncated by a narrow fixed-width form.
    if (attribute.Attribute == DW_AT_high_pc &&
        ((attribute.Form == DW_FORM_data1 && value.Value > UINT8_MAX) ||
         (attribute.Form == DW_FORM_data2 && value.Value > UINT16_MAX) ||
         (attribute.Form == DW_FORM_data4 && value.Value > UINT32_MAX))) {
      attribute.Form = DW_FORM_data8;
    }
    bool relative;
    switch (attribute.Form) {
      case DW_FORM_ref1:
      case DW_FORM_ref2:
      case DW_FORM_ref4:
      case DW_FORM_ref8:
      case DW_FORM_ref_udata:
        relative = true;
        break;
      case DW_FORM_ref_addr:
        relative = false;
        break;
      default:
        return;
    }
    if (uint64_t(value.Value) == 0) {
      return;
    }
    uint64_t offset = value.Value;
    if (relative) {
      offset += currentUnit->Offset;
    }
    references.push_back(
      {&value, &attribute, findEntry(offset), currentUnit, relative});
    if (attribute.Form == DW_FORM_ref_udata) {
      value.Value = 0;
    }
  }

public:
  DebugInfoReferences(llvm::DWARFYAML::Data& data)
    : llvm::DWARFYAML::Visitor(data) {
    size_t count = 0;
    for (auto& unit : data.CompileUnits) {
      count += unit.Entries.size();
    }
    entries.reserve(count);
    for (auto& unit : data.CompileUnits) {
      units.emplace(unit.Offset, &unit);
      for (auto& entry : unit.Entries) {
        entries.emplace(entry.Offset, &entry);
      }
    }
  }

  void relocate(Module& wasm) {
    traverseDebugInfo();
    bool changed;
    do {
      llvm::DWARFYAML::ComputeDebugInfoLayout(DebugInfo);
      changed = false;
      for (auto& reference : references) {
        uint64_t offset = reference.target->Offset;
        if (reference.relative) {
          offset -= reference.unit->Offset;
        }
        changed |= reference.value->Value != offset;
        reference.value->Value = offset;
        auto& form = reference.attribute->Form;
        if ((form == llvm::dwarf::DW_FORM_ref1 && offset > UINT8_MAX) ||
            (form == llvm::dwarf::DW_FORM_ref2 && offset > UINT16_MAX) ||
            (form == llvm::dwarf::DW_FORM_ref4 && offset > UINT32_MAX)) {
          form = llvm::dwarf::DW_FORM_ref8;
          changed = true;
        }
      }
    } while (changed);

    bool moved = false;
    for (auto& [offset, entry] : entries) {
      moved |= offset != entry->Offset;
    }
    if (moved) {
      if (!DebugInfo.CompileUnits.empty()) {
        for (auto& location : DebugInfo.Locs) {
          checkExpression(llvm::StringRef((const char*)location.Location.data(),
                                          location.Location.size()),
                          DebugInfo.CompileUnits.front());
        }
      }
      if (indirectForm || unsupportedExpression) {
        Fatal() << "relocating indirect DWARF forms or DIE references inside "
                   "DWARF expressions is not supported";
      }
      for (auto& section : wasm.customSections) {
        if (section.name == ".debug_names" || section.name == ".debug_types") {
          Fatal() << "relocating DIE offsets in " << section.name
                  << " is not supported";
        }
      }
    }

    for (auto& range : DebugInfo.ARanges) {
      auto offset = findUnit(range.CuOffset)->Offset;
      if (offset > UINT32_MAX) {
        Fatal() << "DWARF aranges CU offset overflow";
      }
      range.CuOffset = offset;
    }
    for (auto* contributions : {&DebugInfo.PubNames,
                                &DebugInfo.PubTypes,
                                &DebugInfo.GNUPubNames,
                                &DebugInfo.GNUPubTypes}) {
      for (auto& contribution : *contributions) {
        auto* section = &contribution;
        auto oldUnitOffset = section->UnitOffset;
        auto* unit = findUnit(oldUnitOffset);
        for (auto& entry : section->Entries) {
          auto offset =
            findEntry(oldUnitOffset + entry.DieOffset)->Offset - unit->Offset;
          if (offset > UINT32_MAX) {
            Fatal() << "DWARF pubnames DIE offset overflow";
          }
          entry.DieOffset = offset;
        }
        auto size =
          unit->Length.getLength() + (unit->Length.isDWARF64() ? 12 : 4);
        if (unit->Offset > UINT32_MAX || size > UINT32_MAX) {
          Fatal() << "DWARF pubnames CU offset overflow";
        }
        section->UnitOffset = unit->Offset;
        section->UnitSize = size;
      }
    }
  }
};

static auto relocateDWARFSections(Module& wasm,
                                  const BinaryLocations& newLocations) {
  BinaryenDWARFInfo info(wasm);

  // Relocation never changes the contents of the string table.
  // Leave a normal string table in place. Preserve the existing emitter's
  // normalization of unterminated and duplicate sections.
  bool includeStrings = false;
  bool sawStrings = false;
  for (const auto& section : wasm.customSections) {
    if (section.name == ".debug_str") {
      includeStrings =
        sawStrings || (!section.data.empty() && section.data.back() != '\0');
      sawStrings = true;
    }
  }
  llvm::DWARFYAML::Data data;
  if (auto error = dwarf2yaml(*info.context, data, includeStrings)) {
    Fatal() << llvm::toString(std::move(error));
  }

  LocationUpdater locationUpdater(wasm, newLocations);

  bool is64 = wasm.memories.size() > 0 ? wasm.memories[0]->is64() : false;
  updateDebugLines(data, locationUpdater, is64);
  updateCompileUnits(info, data, locationUpdater, is64);

  updateRanges(data, locationUpdater);

  updateLoc(data, locationUpdater);

  DebugInfoReferences references(data);
  references.relocate(wasm);

  return EmitDebugSections(data, false /* EmitFixups for debug_info */);
}

void writeDWARFSections(Module& wasm, const BinaryLocations& newLocations) {
  // Destroy the borrowing context and all StringRefs before replacing data.
  auto newSections = relocateDWARFSections(wasm, newLocations);
  for (auto& section : wasm.customSections) {
    if (Name(section.name).startsWith(".debug_")) {
      auto llvmName = section.name.substr(1);
      if (newSections.count(llvmName)) {
        auto llvmData = newSections[llvmName]->getBuffer();
        section.data.resize(llvmData.size());
        std::copy(llvmData.begin(), llvmData.end(), section.data.data());
      }
    }
  }
}

#else // BUILD_LLVM_DWARF

void dumpDWARF(const Module& wasm) {
  std::cerr << "warning: no DWARF dumping support present\n";
}

void writeDWARFSections(Module& wasm, const BinaryLocations& newLocations) {
  std::cerr << "warning: no DWARF updating support present\n";
}

bool shouldPreserveDWARF(PassOptions& options, Module& wasm) { return false; }

#endif // BUILD_LLVM_DWARF

} // namespace wasm::Debug
