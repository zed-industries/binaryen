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
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>

#include "support/small_vector.h"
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

  bool needToEmit() const {
    // Zero values imply we can ignore this line.
    // https://github.com/WebAssembly/debugging/issues/9#issuecomment-567720872
    return line != 0 && addr != 0;
  }

  // Given an old state, emit the diff from it to this state into a new line
  // table entry (that will be emitted in the updated DWARF debug line section).
  void emitDiff(const LineState& old,
                std::vector<llvm::DWARFYAML::LineTableOpcode>& newOpcodes,
                uint8_t addressSize,
                bool endSequence) const {
    bool useSpecial = false;
    if (addr != old.addr || line != old.line) {
      // Try to use a special opcode TODO
    }
    if (addr != old.addr && !useSpecial) {
      auto item = makeItem(llvm::dwarf::DW_LNE_set_address, 1 + addressSize);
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

// Represents a mapping of addresses to expressions. We track beginnings and
// endings of expressions separately, since the end of one (which is one past
// the end in DWARF notation) overlaps with the beginning of the next, and also
// to let us use contextual information (we may know we are looking up the end
// of an instruction).
struct AddrExprMap {
  struct Instruction {
    BinaryLocation start, end;
    // Where the instruction is in the new binary. Zero if it was removed.
    BinaryLocation nowStart, nowEnd;
    // Consecutive for instructions that are adjacent in the new binary. An
    // instruction is ranked if it is still in the function it came from.
    uint32_t rank;
  };
  struct End {
    BinaryLocation end, nowEnd;
  };
  // We need sorted instruction boundaries for rounding DWARF addresses
  // anyway. Use the same indexes for exact lookups, without allocating two
  // additional hash table nodes per instruction.
  std::vector<Instruction> starts;
  std::vector<End> ends;
  // The index in starts of the instruction with each rank.
  static constexpr uint32_t Unranked = -1;
  std::vector<uint32_t> ranked;
  // The ranks among each BlockSize consecutive entries of starts. A range
  // over many instructions that are all still together is the common case,
  // and need not visit each of them to find that out.
  struct Ranks {
    uint32_t min = Unranked, max = 0, count = 0;

    void add(uint32_t rank) {
      if (rank != Unranked) {
        min = std::min(min, rank);
        max = std::max(max, rank);
        count++;
      }
    }
    void add(const Ranks& other) {
      if (other.count) {
        min = std::min(min, other.min);
        max = std::max(max, other.max);
        count += other.count;
      }
    }
  };
  static constexpr size_t BlockSize = 64;
  std::vector<Ranks> blocks;

  // Instructions that were in one range and are still consecutive.
  struct Run {
    const Instruction* first;
    const Instruction* last;
    size_t size;
  };

  // Some instructions have delimiter binary locations, like the else and end in
  // and if. Track those separately, including their expression and their id
  // ("else", "end", etc.), as they are rare, and we don't want to
  // bloat the common case which is represented in the earlier maps.
  struct DelimiterInfo {
    Expression* expr;
    size_t id;
  };
  std::map<BinaryLocation, DelimiterInfo> delimiterMap;

  // Construct the map from the binaryLocations loaded from the wasm. Resolve
  // each instruction's new location once: range updates scan them in bulk.
  AddrExprMap(const Module& wasm, const BinaryLocations& newLocations) {
    std::vector<size_t> offsets;
    offsets.reserve(wasm.functions.size());
    size_t count = 0;
    for (auto& func : wasm.functions) {
      offsets.push_back(count);
      count += func->expressionLocations.size();
    }
    if (count > UINT32_MAX) {
      Fatal() << "too many instructions to update DWARF";
    }
    starts.resize(count);
    ends.resize(count);
    ranked.resize(count, Unranked);
    parallelFor(
      wasm.functions.size(),
      [&](size_t i) {
        auto* instruction = starts.data() + offsets[i];
        auto* end = ends.data() + offsets[i];
        auto* func = wasm.functions[i].get();
        BinaryLocations::Span extent{};
        if (auto now = newLocations.functions.find(func);
            now != newLocations.functions.end()) {
          extent = {now->second.start, now->second.end};
        }
        std::vector<Instruction*> survivors;
        for (auto& [expr, span] : func->expressionLocations) {
          auto now = BinaryLocations::Span{};
          if (auto* found = newLocations.findExpression(expr)) {
            now = *found;
            // Passes can move instructions between functions.
            if (now.start >= extent.start && now.start < extent.end) {
              survivors.push_back(instruction);
            }
          }
          *instruction++ = {span.start, span.end, now.start, now.end, Unranked};
          *end++ = {span.end, now.end};
        }
        // The writer can give several instructions one position: some emit
        // nothing of their own. The map they came from has no order to keep.
        std::ranges::sort(survivors, [](auto* left, auto* right) {
          return std::tie(left->nowStart, left->nowEnd, left->start) <
                 std::tie(right->nowStart, right->nowEnd, right->start);
        });
        for (size_t rank = 0; rank < survivors.size(); rank++) {
          survivors[rank]->rank = offsets[i] + rank;
        }
      },
      64);
    for (auto& func : wasm.functions) {
      for (auto& [expr, delim] : func->delimiterLocations) {
        add(expr, delim);
      }
    }
    std::ranges::sort(starts, {}, &Instruction::start);
    std::ranges::sort(ends, {}, &End::end);
    blocks.resize((count + BlockSize - 1) / BlockSize);
    for (size_t i = 0; i < count; i++) {
      if (starts[i].rank != Unranked) {
        ranked[starts[i].rank] = i;
        blocks[i / BlockSize].add(starts[i].rank);
      }
    }
    assert(std::ranges::adjacent_find(starts, {}, &Instruction::start) ==
           starts.end());
    assert(std::ranges::adjacent_find(ends, {}, &End::end) == ends.end());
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
    auto boundary = std::ranges::lower_bound(ends, address, {}, &End::end)->end;
    if (next != starts.end()) {
      boundary = std::min(boundary, next->start);
    }
    auto delimiter = delimiterMap.lower_bound(address);
    if (delimiter != delimiterMap.end()) {
      boundary = std::min(boundary, delimiter->first);
    }
    return boundary;
  }

  const Instruction* getStart(BinaryLocation addr) const {
    auto it = std::ranges::lower_bound(starts, addr, {}, &Instruction::start);
    return it != starts.end() && it->start == addr ? &*it : nullptr;
  }

  const End* getEnd(BinaryLocation addr) const {
    auto it = std::ranges::lower_bound(ends, addr, {}, &End::end);
    return it != ends.end() && it->end == addr ? &*it : nullptr;
  }

  bool hasStartIn(BinaryLocation start, BinaryLocation end) const {
    auto it = std::ranges::lower_bound(starts, start, {}, &Instruction::start);
    return it != starts.end() && it->start < end;
  }

  // The instructions that started in [start, end) and are now inside bounds,
  // as the runs they form in the new binary. An optimizer can remove any of
  // them, and can move some of them elsewhere in their function. The run that
  // holds the earliest of them comes first.
  SmallVector<Run, 1> getRuns(BinaryLocation start,
                              BinaryLocation end,
                              BinaryLocations::Span bounds) const {
    SmallVector<Run, 1> runs;
    if (bounds.end <= bounds.start) {
      return runs;
    }
    auto begin =
      std::ranges::lower_bound(starts, start, {}, &Instruction::start);
    auto it = std::ranges::lower_bound(
      begin, starts.end(), std::max(start, end), {}, &Instruction::start);
    Ranks ranks;
    for (size_t i = begin - starts.begin(), last = it - starts.begin();
         i < last;) {
      if (i % BlockSize == 0 && i + BlockSize <= last) {
        ranks.add(blocks[i / BlockSize]);
        i += BlockSize;
      } else {
        ranks.add(starts[i++].rank);
      }
    }
    if (!ranks.count) {
      return runs;
    }
    if (ranks.max - ranks.min + 1 == ranks.count) {
      // They are consecutive, so the ends being inside puts all of them there.
      auto* first = &starts[ranked[ranks.min]];
      auto* last = &starts[ranked[ranks.max]];
      if (isInside(*first, bounds) && isInside(*last, bounds)) {
        runs.push_back({first, last, ranks.count});
        return runs;
      }
    }
    size_t count = 0;
    for (auto member = begin; member != it; ++member) {
      count += isInside(*member, bounds);
    }
    if (!count) {
      return runs;
    }
    std::vector<const Instruction*> members;
    members.reserve(count);
    for (auto member = begin; member != it; ++member) {
      if (isInside(*member, bounds)) {
        members.push_back(&*member);
      }
    }
    auto earliest = members[0]->rank;
    std::ranges::sort(members, {}, &Instruction::rank);
    size_t runStart = 0;
    size_t lead = 0;
    for (size_t i = 1; i <= count; i++) {
      if (i == count || members[i]->rank != members[i - 1]->rank + 1) {
        if (earliest >= members[runStart]->rank) {
          lead = runs.size();
        }
        runs.push_back({members[runStart], members[i - 1], i - runStart});
        runStart = i;
      }
    }
    for (; lead > 0; lead--) {
      std::swap(runs[lead], runs[lead - 1]);
    }
    return runs;
  }

  // The positions that can precede an instruction without reaching another:
  // from the returned one to its start. Only delimiters lie between them.
  BinaryLocation getGapBefore(const Instruction& instruction,
                              BinaryLocations::Span bounds) const {
    auto* previous = getRanked(instruction.rank - 1, bounds);
    if (!previous) {
      return bounds.start;
    }
    // The instruction may be nested in the previous one. A delimiter such as
    // an else can lie between that one's header and it.
    return previous->nowEnd > instruction.nowStart ? previous->nowStart + 1
                                                   : previous->nowEnd;
  }

  struct Gap {
    // The positions that can follow an instruction without passing another.
    BinaryLocation first, last;
    // Where the instruction's own part ends, as far as that is known.
    BinaryLocation end;
  };
  Gap getGapAfter(const Instruction& instruction,
                  BinaryLocations::Span bounds) const {
    auto* next = getRanked(instruction.rank + 1, bounds);
    if (!next) {
      return {instruction.nowEnd,
              std::max(instruction.nowEnd, bounds.end),
              instruction.nowEnd};
    }
    if (next->nowStart < instruction.nowEnd) {
      // The next instruction is nested in this one, whose own part is its
      // header. Where that ends is not recorded: at the next instruction, or
      // at a delimiter before it.
      return {instruction.nowStart + 1, next->nowStart, next->nowStart};
    }
    return {instruction.nowEnd, next->nowStart, instruction.nowEnd};
  }

  DelimiterInfo getDelimiter(BinaryLocation addr) const {
    auto iter = delimiterMap.find(addr);
    if (iter != delimiterMap.end()) {
      return iter->second;
    }
    return DelimiterInfo{nullptr, BinaryLocations::Invalid};
  }

private:
  static bool isInside(const Instruction& instruction,
                       BinaryLocations::Span bounds) {
    return instruction.rank != Unranked &&
           instruction.nowStart >= bounds.start &&
           instruction.nowStart < bounds.end;
  }

  const Instruction* getRanked(uint32_t rank,
                               BinaryLocations::Span bounds) const {
    if (rank >= ranked.size() || ranked[rank] == Unranked) {
      return nullptr;
    }
    auto* instruction = &starts[ranked[rank]];
    return isInside(*instruction, bounds) ? instruction : nullptr;
  }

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

  struct Extent {
    BinaryLocation start, instructions, end;
    // The function's span in the new binary. Empty if it was removed.
    BinaryLocations::Span now;
  };
  std::vector<Extent> extents;

  // Construct the map from the binaryLocations loaded from the wasm.
  FuncAddrMap(const Module& wasm, const BinaryLocations& newLocations) {
    for (auto& func : wasm.functions) {
      auto now = newLocations.functions.find(func.get());
      extents.push_back(
        {func->funcLocation.start,
         func->funcLocation.instructions,
         func->funcLocation.end,
         now == newLocations.functions.end()
           ? BinaryLocations::Span{}
           : BinaryLocations::Span{now->second.start, now->second.end}});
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
    std::ranges::sort(extents, {}, &Extent::start);
  }

  // The function whose old body contains addr.
  const Extent* getExtent(BinaryLocation addr) const {
    auto next = std::ranges::upper_bound(extents, addr, {}, &Extent::start);
    if (next == extents.begin() || addr >= std::prev(next)->end) {
      return nullptr;
    }
    return &*std::prev(next);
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

  // The .debug_ranges entries that were updated along with the DIE they
  // belong to, which says what they are relative to and what they describe.
  std::vector<bool> updatedRanges;

  // TODO: for memory efficiency, we may want to do this in a streaming manner,
  //       binary to binary, without YAML IR.

  LocationUpdater(Module& wasm, const BinaryLocations& newLocations)
    : wasm(wasm), newLocations(newLocations),
      oldExprAddrMap(wasm, newLocations), oldFuncAddrMap(wasm, newLocations) {}

  // Updates an expression's address. If there was never an instruction at that
  // address, or if there was but if that instruction no longer exists, return
  // 0. Otherwise, return the new updated location.
  BinaryLocation getNewExprStart(BinaryLocation oldAddr) const {
    auto* instruction = oldExprAddrMap.getStart(oldAddr);
    return instruction ? instruction->nowStart : 0;
  }

  bool hasOldExprStart(BinaryLocation oldAddr) const {
    return oldExprAddrMap.getStart(oldAddr);
  }

  BinaryLocation getNewExprEnd(BinaryLocation oldAddr) const {
    auto* instruction = oldExprAddrMap.getEnd(oldAddr);
    return instruction ? instruction->nowEnd : 0;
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

  // Whether an instruction, a delimiter or an end opcode was at an address.
  bool hasOldCodeAt(BinaryLocation oldAddr) const {
    return hasOldExprStart(oldAddr) || hasOldDelimiter(oldAddr) ||
           hasOldExprEnd(oldAddr + 1) || hasOldFuncEndOpcode(oldAddr);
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

  // Where a line row at an address that may not start an instruction is now.
  BinaryLocation getNewLineBoundary(BinaryLocation oldAddr) const {
    if (hasOldExprStart(oldAddr)) {
      return getNewExprStart(oldAddr);
    }
    // Test for a function's end address first, as LLVM output appears to
    // use 1-past-the-end-of-the-function as a location in that function,
    // and not the next (but the first byte of the next function, which is
    // ambiguously identical to that value, is used at least in low_pc).
    if (hasOldFuncEnd(oldAddr)) {
      return getNewFuncEnd(oldAddr);
    } else if (hasOldFuncStart(oldAddr)) {
      return getNewFuncStart(oldAddr);
    } else if (hasOldDelimiter(oldAddr)) {
      return getNewDelimiter(oldAddr);
    } else if (hasOldExprEnd(oldAddr)) {
      return getNewExprEnd(oldAddr);
    }
    return getNewStart(oldAddr);
  }

  // An optimizer can remove or move the one instruction at a boundary while
  // the rest of what the boundary delimited survives. So a line row or a
  // scope follows its surviving instructions, within their function: passes
  // can move instructions between functions. Its old boundary still decides
  // which of the delimiters around those instructions it takes in.

  // Where the line row that covered [oldAddr, nextOldAddr) is needed now: at
  // the start of each run of the instructions it described. Each span ends
  // where its run does, or at 0 for a row that is placed by its boundary
  // alone. The first span is the one the row's own address maps to best.
  SmallVector<BinaryLocations::Span, 1>
  getNewLineSpans(BinaryLocation oldAddr, BinaryLocation nextOldAddr) const {
    SmallVector<BinaryLocations::Span, 1> spans;
    bool isInstruction = hasOldExprStart(oldAddr);
    // A function can start where the one before it ended. LLVM uses that
    // address as a location in the earlier function, but a row there that
    // another follows describes the start of the later one.
    bool startsFunction =
      !isInstruction && hasOldFuncStart(oldAddr) && nextOldAddr > oldAddr;
    auto boundary =
      startsFunction ? getNewFuncStart(oldAddr) : getNewLineBoundary(oldAddr);
    bool keepsBoundary = false;
    if (isInstruction || startsFunction || !hasOldFuncEnd(oldAddr)) {
      if (auto* function = oldFuncAddrMap.getExtent(oldAddr)) {
        auto bounds = function->now;
        for (auto& run : oldExprAddrMap.getRuns(oldAddr, nextOldAddr, bounds)) {
          auto start = run.first->nowStart;
          if (boundary >= oldExprAddrMap.getGapBefore(*run.first, bounds) &&
              boundary <= start) {
            start = boundary;
            keepsBoundary = true;
          }
          spans.push_back(
            {start, oldExprAddrMap.getGapAfter(*run.last, bounds).end});
        }
      }
    }
    // A row with no instruction left has only its boundary. A row for the
    // start of a function also stays there when its instructions moved.
    if (!keepsBoundary && (spans.empty() || startsFunction)) {
      spans.push_back({boundary, 0});
      for (size_t i = spans.size() - 1; i > 0; i--) {
        std::swap(spans[i], spans[i - 1]);
      }
    }
    return spans;
  }

  // Where the scope [oldStart, oldEnd) is now, inside the part of its parent
  // scope that held it if there is one. One range can describe only one run,
  // so instructions that moved away from the largest run leave the scope. A
  // scope whose instructions are all gone is empty, rather than left with
  // whatever replaced them. If held is given, it is set to how many
  // instructions the scope still holds.
  BinaryLocations::Span getNewScope(BinaryLocation oldStart,
                                    BinaryLocation oldEnd,
                                    const BinaryLocations::Span* within,
                                    size_t* held = nullptr) const {
    if (held) {
      *held = 0;
    }
    auto start = normalizeAddress(oldStart);
    auto end = normalizeAddress(oldEnd);
    // getNewStart does not know a function's final end opcode.
    BinaryLocations::Span boundaries{hasOldFuncEndOpcode(oldStart)
                                       ? getNewFuncEnd(oldStart)
                                       : getNewStart(oldStart),
                                     getNewEnd(oldEnd)};
    auto* function = oldFuncAddrMap.getExtent(start);
    // A scope over a whole function body is still over all of it, whatever
    // became of the instructions. One that is not inside a single function
    // has no instructions to follow.
    if (!function || end > function->end ||
        (start <= function->instructions && end + 1 >= function->end)) {
      return boundaries;
    }
    auto bounds = within ? *within : function->now;
    auto runs = oldExprAddrMap.getRuns(start, end, bounds);
    if (runs.empty()) {
      // A scope that never held an instruction has only its boundaries.
      if (oldExprAddrMap.hasStartIn(start, end)) {
        return {};
      }
      // It held delimiters, which do not grow. If its boundaries are further
      // apart now, instructions from elsewhere were moved in between them.
      if (boundaries.start && end >= start &&
          boundaries.end > boundaries.start + (end - start)) {
        boundaries.end = boundaries.start + (end - start);
      }
      if (within &&
          (boundaries.start < within->start || boundaries.end > within->end)) {
        return {};
      }
      return boundaries;
    }
    auto* largest = &runs[0];
    for (auto& run : runs) {
      if (run.size > largest->size) {
        largest = &run;
      }
    }
    if (held) {
      *held = largest->size;
    }
    BinaryLocations::Span span{largest->first->nowStart, 0};
    if (boundaries.start >=
          oldExprAddrMap.getGapBefore(*largest->first, bounds) &&
        boundaries.start <= span.start) {
      span.start = boundaries.start;
    }
    auto after = oldExprAddrMap.getGapAfter(*largest->last, bounds);
    span.end = boundaries.end >= after.first && boundaries.end <= after.last
                 ? boundaries.end
                 : after.end;
    // The last instruction can reach past a parent that ends inside it.
    span.end = std::min(span.end, bounds.end);
    return span;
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

// The linker's marks for the address of something it removed. Unlike zero,
// they are never an address or an offset. What has one, or is relative to
// one, describes no code and is left as it was read.
static bool isDeadAddress(BinaryLocation x) {
  return x == BinaryLocation(-1) || x == BinaryLocation(-2);
}

// Update debug lines, and update the locationUpdater with debug line offset
// changes so we can update offsets into the debug line section.
static void updateDebugLines(llvm::DWARFYAML::Data& data,
                             LocationUpdater& locationUpdater) {
  parallelFor(data.DebugLines.size(), [&](size_t index) {
    auto& table = data.DebugLines[index];
    uint32_t sequenceId = 0;
    // Parse the original opcodes and emit new ones.
    LineState state(table, sequenceId);
    // All the addresses we need to write out.
    struct Row {
      LineState state;
      // Where the instructions the row is placed for end. Zero if unknown.
      BinaryLocation end;
    };
    std::vector<Row> newRows;
    std::unordered_map<uint64_t, size_t> rowIndices;
    // If the address was zeroed out, we must omit the entire range (we could
    // also leave it unchanged, so that the debugger ignores it based on the
    // initial zero; but it's easier and better to just not emit it at all).
    bool omittingRange = false;
    auto addRow = [&](const LineState& row, BinaryLocations::Span now) {
      // The end of a sequence bounds the row before it whatever its own line.
      if (now.start && (row.needToEmit() || row.endSequence)) {
        // Deduplicate within a sequence, not across an adjacent end/start.
        uint64_t key = (uint64_t(row.sequenceId) << 32) | now.start;
        auto [entry, inserted] = rowIndices.emplace(key, newRows.size());
        if (inserted) {
          newRows.push_back({row, now.end});
        } else if (now.end || !newRows[entry->second].end) {
          newRows[entry->second] = {row, now.end};
        } else {
          // The row there was placed on its instructions. One that only has
          // a boundary there describes none of them.
          return;
        }
        newRows[entry->second].state.addr = now.start;
      }
    };
    // A row describes the instructions up to the next row of its sequence, so
    // it cannot be placed until that row is read.
    struct PendingRow {
      LineState state;
      BinaryLocation oldAddr;
    };
    std::optional<PendingRow> pending;
    auto placePending = [&](BinaryLocation nextOldAddr) {
      // A row that the next one replaces at its own address describes
      // nothing. Placed by its boundary, it could land among the instructions
      // of the row that replaced it.
      if (pending && pending->oldAddr != nextOldAddr) {
        for (auto now :
             locationUpdater.getNewLineSpans(pending->oldAddr, nextOldAddr)) {
          addRow(pending->state, now);
          // These mark one position, not every place the line ended up.
          pending->state.basicBlock = false;
          pending->state.prologueEnd = false;
          pending->state.epilogueBegin = false;
        }
      }
      pending.reset();
    };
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
          placePending(0);
          if (state.endSequence)
            sequenceId++;
          state = LineState(table, sequenceId);
          return;
        }
        BinaryLocation oldAddr = locationUpdater.normalizeAddress(state.addr);
        placePending(oldAddr);
        if (state.endSequence) {
          addRow(state, {locationUpdater.getNewLineBoundary(oldAddr), 0});
        } else {
          pending = PendingRow{state, oldAddr};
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
      // Leave the output empty. Diagnose on the caller after all workers
      // have released the pool locks.
      return;
    }
    placePending(0);
    // Sort the new addresses (which may be substantially different from the
    // original layout after optimization).
    std::ranges::sort(newRows, [](const Row& left, const Row& right) {
      if (left.state.addr != right.state.addr)
        return left.state.addr < right.state.addr;
      if (left.state.endSequence != right.state.endSequence)
        return left.state.endSequence;
      return left.state.sequenceId < right.state.sequenceId;
    });
    // Sequences cannot overlap, so the rows of one that end up among those of
    // another are emitted as sequences of their own. Each must still end, or
    // its last row describes nothing.
    std::vector<LineState> emitted;
    emitted.reserve(newRows.size());
    BinaryLocation openEnd = 0;
    auto isOpen = [&] {
      return !emitted.empty() && !emitted.back().endSequence;
    };
    auto endAt = [&](LineState state, BinaryLocation addr) {
      state.addr = addr;
      state.endSequence = true;
      state.resetAfterLine();
      emitted.push_back(state);
    };
    // Ends rows that their own sequence's end no longer follows.
    auto close = [&](std::optional<BinaryLocation> nextAddr) {
      auto& last = emitted.back();
      auto end = nextAddr ? std::min(openEnd, *nextAddr) : openEnd;
      if (end > last.addr) {
        endAt(last, end);
      } else if (emitted.size() > 1 &&
                 !emitted[emitted.size() - 2].endSequence) {
        // Where the row describes is unknown, or nothing. It can still end
        // the rows before it.
        last.endSequence = true;
      } else {
        emitted.pop_back();
      }
    };
    for (auto& [row, end] : newRows) {
      assert(row.endSequence || row.needToEmit());
      bool continues = isOpen() && emitted.back().sequenceId == row.sequenceId;
      if (row.endSequence) {
        if (!continues) {
          // None of the rows this end bounded precede it. Among the rows of
          // another sequence it would only cut that one short.
          if (!isOpen() && row.needToEmit()) {
            emitted.push_back(row);
          }
          continue;
        }
        if (row.needToEmit()) {
          emitted.push_back(row);
        } else {
          // Only the address of an end is used. Repeat the previous row
          // rather than encoding a change to line 0.
          endAt(emitted.back(), row.addr);
        }
        continue;
      }
      if (isOpen() && !continues) {
        close(row.addr);
      }
      emitted.push_back(row);
      openEnd = end;
    }
    if (isOpen()) {
      close({});
    }
    // Emit a new line table.
    for (size_t i = 0; i < emitted.size(); i++) {
      auto& state = emitted[i];
      // If the last line ended a sequence there is nothing to diff to.
      LineState lastState = i == 0 || emitted[i - 1].endSequence
                              ? LineState(table, -1)
                              : emitted[i - 1];
      lastState.resetAfterLine();
      state.emitDiff(lastState,
                     table.Opcodes,
                     data.CompileUnits.front().AddrSize,
                     state.endSequence);
    }
    table.Encoded = llvm::DWARFYAML::EncodeLineTable(table, data);
    std::vector<llvm::DWARFYAML::LineTableOpcode>().swap(table.Opcodes);
  });
  uint64_t newLocation = 0;
  for (auto& table : data.DebugLines) {
    if (table.Encoded.empty()) {
      Fatal() << "invalid DWARF line opcode";
    }
    if (newLocation > UINT32_MAX) {
      Fatal() << "DWARF line table offset overflow";
    }
    locationUpdater.debugLineMap[table.Position] = newLocation;
    table.Position = newLocation;
    table.Length.setLength(table.Encoded.size());
    newLocation += sizeof(uint32_t) + table.Encoded.size();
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

// A dead range that is neither the end of its list nor relative to a base.
static const BinaryLocation RangeTombstone = -2;

static const size_t RangeEntrySize = 2 * AddressSize;

// What updating a unit's DIEs leaves for later passes, and the scopes that
// enclose the DIE being updated.
struct UnitUpdate {
  LocationUpdater::OldToNew bases{};
  // References to .debug_loc.
  std::vector<BinaryLocation> offsets;

  struct Range {
    uint32_t index;
    BinaryLocation start, end;

    bool operator==(const Range& other) const = default;
  };
  // New contents for entries of .debug_ranges, list by list.
  std::vector<Range> ranges;

  // A contiguous part of a scope or function, and where that part is now.
  struct Piece {
    BinaryLocation start, end;
    BinaryLocations::Span now;

    bool operator==(const Piece& other) const {
      return start == other.start && end == other.end &&
             now.start == other.now.start && now.end == other.now.end;
    }
  };
  using Pieces = std::vector<Piece>;

  // A range list as the DIEs that refer to it need it to be.
  struct RangeList {
    SmallVector<llvm::DWARFYAML::FormValue*, 1> references;
    // Its entries in ranges, in order.
    size_t first, count;
  };
  std::vector<RangeList> lists;

  // What a list is to one kind of DIE inside one scope. Any other such DIE
  // gets the same without working it out again.
  struct Known {
    size_t list;
    std::shared_ptr<const Pieces> pieces;
    // Identifies the pieces as what bounds the scopes inside. Zero if they
    // bound nothing.
    uint32_t id;
  };
  using Context = std::tuple<uint64_t, llvm::dwarf::Tag, uint32_t>;
  std::map<Context, Known> known;

  struct Scope {
    uint32_t depth;
    // Zero for a DIE that does not bound what is inside it. Scopes with the
    // same parts have the same one.
    uint32_t id;
    // What a DIE with a low and a high PC covers.
    std::optional<Piece> piece;
    // What one with a range list covers, sorted.
    std::shared_ptr<const Pieces> pieces;
  };
  std::vector<Scope> open;
  uint32_t scopes = 0;

  uint32_t getEnclosingId() const { return open.empty() ? 0 : open.back().id; }

  // The parts of the enclosing scope that held some of [start, end). None if
  // only the function bounds it.
  SmallVector<const Piece*, 1> getEnclosing(BinaryLocation start,
                                            BinaryLocation end) const {
    SmallVector<const Piece*, 1> parts;
    if (open.empty() || !open.back().id) {
      return parts;
    }
    auto& scope = open.back();
    if (scope.piece) {
      if (scope.piece->start < end && start < scope.piece->end) {
        parts.push_back(&*scope.piece);
      }
    } else if (scope.pieces) {
      // The parts of a valid list do not overlap, so those that reach into
      // the range are together, before the first one that starts after it.
      auto& pieces = *scope.pieces;
      auto last = std::ranges::lower_bound(pieces, end, {}, &Piece::start);
      auto first = last;
      while (first != pieces.begin() && std::prev(first)->end > start) {
        --first;
      }
      for (; first != last; ++first) {
        parts.push_back(&*first);
      }
    }
    return parts;
  }
};

static bool isScope(llvm::dwarf::Tag tag) {
  return tag == llvm::dwarf::DW_TAG_inlined_subroutine ||
         tag == llvm::dwarf::DW_TAG_lexical_block;
}

// Whether a DIE's ranges bound the scopes inside it.
static bool isEnclosing(llvm::dwarf::Tag tag) {
  return isScope(tag) || tag == llvm::dwarf::DW_TAG_subprogram;
}

// Where [oldStart, oldEnd) of a DIE is now. A scope follows its surviving
// instructions inside its parent. A unit or function covers whole functions,
// which its boundaries still delimit.
static BinaryLocations::Span
getNewDIERange(llvm::dwarf::Tag tag,
               BinaryLocation oldStart,
               BinaryLocation oldEnd,
               const LocationUpdater& locationUpdater,
               const UnitUpdate& unit) {
  if (!isScope(tag)) {
    return {locationUpdater.hasOldFuncEndOpcode(oldStart)
              ? locationUpdater.getNewFuncEnd(oldStart)
              : locationUpdater.getNewStart(oldStart),
            locationUpdater.getNewEnd(oldEnd)};
  }
  auto valid = [](BinaryLocations::Span now) {
    if (!now.start) {
      return BinaryLocations::Span{};
    }
    // Its end is gone or precedes it. It is empty where it starts.
    now.end = std::max(now.start, now.end);
    return now;
  };
  auto start = locationUpdater.normalizeAddress(oldStart);
  auto end = locationUpdater.normalizeAddress(oldEnd);
  auto parts = unit.getEnclosing(start, end);
  if (parts.empty()) {
    return valid(locationUpdater.getNewScope(oldStart, oldEnd, nullptr));
  }
  // Parts of the parent that are still next to each other bound the scope as
  // one. It can also cross parts that are no longer together, and then keeps
  // the most that is left of it in one of them.
  SmallVector<UnitUpdate::Piece, 1> together;
  for (auto* part : parts) {
    if (!together.empty() && together.back().end == part->start &&
        together.back().now.start &&
        together.back().now.end == part->now.start) {
      together.back().end = part->end;
      together.back().now.end = part->now.end;
    } else {
      together.push_back(*part);
    }
  }
  BinaryLocations::Span best{};
  size_t bestHeld = 0;
  for (auto& part : together) {
    size_t held;
    auto now = valid(locationUpdater.getNewScope(
      std::max(start, part.start), std::min(end, part.end), &part.now, &held));
    if (!best.start ||
        (now.start && std::pair(held, now.end - now.start) >
                        std::pair(bestHeld, best.end - best.start))) {
      best = now;
      bestHeld = held;
    }
  }
  return best;
}

// A new part for the scopes inside a DIE, if its range bounds them.
static std::optional<UnitUpdate::Piece>
makePiece(llvm::dwarf::Tag tag,
          BinaryLocation oldStart,
          BinaryLocation oldEnd,
          BinaryLocations::Span now,
          const LocationUpdater& locationUpdater) {
  if (isScope(tag)) {
    return UnitUpdate::Piece{locationUpdater.normalizeAddress(oldStart),
                             locationUpdater.normalizeAddress(oldEnd),
                             now};
  }
  // A function whose range could not be followed bounds nothing: its scopes
  // still have the function's instructions to follow.
  if (tag == llvm::dwarf::DW_TAG_subprogram && now.start &&
      now.end >= now.start) {
    return UnitUpdate::Piece{locationUpdater.normalizeAddress(oldStart),
                             locationUpdater.normalizeAddress(oldEnd),
                             now};
  }
  return {};
}

// Update the range list a DIE refers to. Entries are relative to the unit's
// base until a base selection entry replaces it. Returns what the list covers
// and bounds, if the offset is of a list.
static const UnitUpdate::Known*
updateRangeList(llvm::dwarf::Tag tag,
                const std::vector<llvm::DWARFYAML::Range>& ranges,
                llvm::DWARFYAML::FormValue& reference,
                const LocationUpdater& locationUpdater,
                UnitUpdate& unit) {
  uint64_t offset = reference.Value;
  if (offset % RangeEntrySize || offset / RangeEntrySize >= ranges.size()) {
    return nullptr;
  }
  UnitUpdate::Context context{offset, tag, unit.getEnclosingId()};
  if (auto known = unit.known.find(context); known != unit.known.end()) {
    unit.lists[known->second.list].references.push_back(&reference);
    return &known->second;
  }
  auto pieces = std::make_shared<UnitUpdate::Pieces>();
  auto [oldBase, newBase] = unit.bases;
  // Whether entries are offsets from a base, in the input or in the output.
  bool isRelative = oldBase || newBase;
  // The entries since the last base, as absolute addresses. A selected base
  // is chosen once they are known: it must not follow any of them.
  size_t selection = -1;
  size_t listStart = unit.ranges.size();
  size_t first = listStart;
  std::vector<UnitUpdate::Range> verbatim;
  auto encode = [&] {
    if (selection != size_t(-1)) {
      newBase = -1;
      for (size_t i = first; i < unit.ranges.size(); i++) {
        if (unit.ranges[i].start) {
          newBase = std::min(newBase, unit.ranges[i].start);
        }
      }
      // The base precedes every range. One that started at it could be
      // written as (0, 0), the end of the list, or as (0, 1), which this code
      // used to write for a dead range.
      newBase = newBase == BinaryLocation(-1) ? 0 : newBase - 1;
      unit.ranges[selection].end = newBase;
    }
    for (size_t i = first; i < unit.ranges.size(); i++) {
      auto& range = unit.ranges[i];
      if (range.start >= newBase && range.end >= newBase &&
          (range.start != newBase || range.end != newBase) && range.start) {
        range.start -= newBase;
        range.end -= newBase;
      } else if (isScope(tag) || isRelative) {
        range.start = range.end = RangeTombstone;
      } else {
        // Don't use (0, 0) as that would be an end marker; emit something
        // invalid for the debugger to ignore. With a base it would be valid.
        range.start = 0;
        range.end = 1;
      }
    }
    first = unit.ranges.size();
  };
  for (uint32_t i = offset / RangeEntrySize; i < ranges.size(); i++) {
    BinaryLocation start = ranges[i].Start, end = ranges[i].End;
    if (start == 0 && end == 0) {
      break;
    }
    if (start == BinaryLocation(-1)) {
      encode();
      oldBase = end;
      isRelative = true;
      selection = unit.ranges.size();
      unit.ranges.push_back({i, start, 0});
      first = unit.ranges.size();
    } else if (start == RangeTombstone || isDeadAddress(oldBase) ||
               (!oldBase && (isTombstone(start) || isTombstone(end))) ||
               (start == 0 && end == 1 &&
                !locationUpdater.hasOldCodeAt(oldBase))) {
      // An invalid entry stays as it is, and so does one under a dead base.
      // A zero is an offset when there is a base for it, but (0, 1) is also
      // what this code used to emit for a dead range. That is what it is
      // where there is no code for it to hold.
      verbatim.push_back({i, start, end});
    } else {
      auto now = getNewDIERange(
        tag, start + oldBase, end + oldBase, locationUpdater, unit);
      if (auto piece = makePiece(
            tag, start + oldBase, end + oldBase, now, locationUpdater)) {
        pieces->push_back(*piece);
      }
      if (isTombstone(now.start) || isTombstone(now.end)) {
        now = {};
      }
      unit.ranges.push_back({i, now.start, now.end});
    }
  }
  encode();
  unit.ranges.insert(unit.ranges.end(), verbatim.begin(), verbatim.end());
  auto begin = unit.ranges.begin() + listStart;
  std::ranges::sort(begin, unit.ranges.end(), {}, &UnitUpdate::Range::index);
  std::ranges::sort(*pieces, {}, &UnitUpdate::Piece::start);
  size_t count = unit.ranges.size() - listStart;
  // The same DIE in another scope often needs the same. Keep one copy of
  // what they agree on, so that a list many refer to is not repeated.
  auto same = unit.known.lower_bound({offset, tag, 0});
  if (same != unit.known.end() && std::get<0>(same->first) == offset &&
      std::get<1>(same->first) == tag) {
    auto& list = unit.lists[same->second.list];
    if (list.count == count &&
        std::equal(
          begin, unit.ranges.end(), unit.ranges.begin() + list.first) &&
        *same->second.pieces == *pieces) {
      unit.ranges.resize(listStart);
      list.references.push_back(&reference);
      return &unit.known.emplace(context, same->second).first->second;
    }
  }
  unit.lists.push_back({{&reference}, listStart, count});
  uint32_t id = isEnclosing(tag) && !pieces->empty() ? ++unit.scopes : 0;
  return &unit.known
            .emplace(context,
                     UnitUpdate::Known{unit.lists.size() - 1, pieces, id})
            .first->second;
}

// Update a YAML entry and collect what later passes need from this unit.
static void updateDIE(const llvm::DWARFDebugInfoEntry& DIE,
                      llvm::DWARFYAML::Entry& yamlEntry,
                      const llvm::DWARFAbbreviationDeclaration* abbrevDecl,
                      const llvm::DWARFYAML::Data& yaml,
                      bool hasRangeLists,
                      const LocationUpdater& locationUpdater,
                      UnitUpdate& unit) {
  auto tag = DIE.getTag();
  while (!unit.open.empty() && unit.open.back().depth >= DIE.getDepth()) {
    unit.open.pop_back();
  }
  // Pairs of low/high_pc require some special handling, as the high
  // may be an offset relative to the low. First, process everything but
  // the high pcs, so we see the low pcs first.
  BinaryLocation oldLowPC = 0, newLowPC = 0;
  // Whether the low_pc marks this DIE as dead.
  bool isDead = false;
  // An inlined call or lexical block follows the instructions that survive
  // from it, so both of its bounds are needed before either is updated.
  std::optional<BinaryLocations::Span> scope;
  std::optional<UnitUpdate::Piece> piece;
  if (isScope(tag)) {
    std::optional<BinaryLocation> low, high;
    bool isRelative = false;
    iterContextAndYAML(
      abbrevDecl->attributes(),
      yamlEntry.Values,
      [&](const llvm::DWARFAbbreviationDeclaration::AttributeSpec& attrSpec,
          llvm::DWARFYAML::FormValue& yamlValue) {
        if (attrSpec.Attr == llvm::dwarf::DW_AT_low_pc) {
          low = yamlValue.Value;
        } else if (attrSpec.Attr == llvm::dwarf::DW_AT_high_pc) {
          high = yamlValue.Value;
          isRelative = llvm::DWARFFormValue(attrSpec.Form)
                         .isFormClass(llvm::DWARFFormValue::FC_Constant);
        }
      });
    if (low && high && !isTombstone(*low)) {
      BinaryLocation end = isRelative ? *low + *high : *high;
      scope = getNewDIERange(tag, *low, end, locationUpdater, unit);
      piece = makePiece(tag, *low, end, *scope, locationUpdater);
    }
  }
  llvm::DWARFYAML::FormValue* rangeList = nullptr;
  llvm::DWARFYAML::FormValue* entryPC = nullptr;
  bool hasLowPC = false;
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
          newValue =
            scope ? scope->start : locationUpdater.getNewStart(oldValue);
        } else if (tag == llvm::dwarf::DW_TAG_compile_unit) {
          newValue = locationUpdater.getNewFuncStart(oldValue);
          // Per the DWARF spec, "The base address of a compile unit is
          // defined as the value of the DW_AT_low_pc attribute, if present."
          unit.bases = {oldValue,
                        isDeadAddress(oldValue) ? oldValue : newValue};
        } else if (tag == llvm::dwarf::DW_TAG_subprogram) {
          newValue = locationUpdater.getNewFuncStart(oldValue);
        } else {
          Fatal() << "unknown tag with low_pc "
                  << llvm::dwarf::TagString(tag).str();
        }
        oldLowPC = oldValue;
        newLowPC = newValue;
        hasLowPC = true;
        isDead = isDeadAddress(oldValue);
        if (!isDead) {
          yamlValue.Value = newValue;
        }
      } else if (attr == llvm::dwarf::DW_AT_stmt_list) {
        // This is an offset into the debug line section.
        yamlValue.Value =
          locationUpdater.getNewDebugLineLocation(yamlValue.Value);
      } else if (attr == llvm::dwarf::DW_AT_location &&
                 attrSpec.Form == llvm::dwarf::DW_FORM_sec_offset) {
        unit.offsets.push_back(yamlValue.Value);
      } else if (attr == llvm::dwarf::DW_AT_ranges && hasRangeLists) {
        rangeList = &yamlValue;
      } else if (attr == llvm::dwarf::DW_AT_entry_pc &&
                 tag == llvm::dwarf::DW_TAG_compile_unit &&
                 attrSpec.Form == llvm::dwarf::DW_FORM_addr) {
        entryPC = &yamlValue;
      }
    });
  if (entryPC && !hasLowPC) {
    // LLVM takes this as the unit's base when there is no low_pc.
    BinaryLocation oldValue = entryPC->Value;
    if (isDeadAddress(oldValue)) {
      unit.bases = {oldValue, oldValue};
    } else {
      BinaryLocation newValue = locationUpdater.hasOldFuncStart(oldValue)
                                  ? locationUpdater.getNewFuncStart(oldValue)
                                  : locationUpdater.getNewStart(oldValue);
      unit.bases = {oldValue, newValue};
      entryPC->Value = newValue;
    }
  }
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
      if (isDead) {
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
        newValue = scope ? scope->end : locationUpdater.getNewEnd(oldValue);
      } else if (tag == llvm::dwarf::DW_TAG_compile_unit ||
                 tag == llvm::dwarf::DW_TAG_subprogram) {
        newValue = locationUpdater.getNewEnd(oldValue);
        piece = makePiece(
          tag, oldLowPC, oldValue, {newLowPC, newValue}, locationUpdater);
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
  // The unit's base is its own low_pc, which is known by now.
  const UnitUpdate::Known* list = nullptr;
  if (rangeList) {
    list = updateRangeList(tag, yaml.Ranges, *rangeList, locationUpdater, unit);
  }
  if (isEnclosing(tag)) {
    // A function with no range of its own, or none that could be followed,
    // still ends the scope around it.
    if (list) {
      unit.open.push_back({DIE.getDepth(), list->id, {}, list->pieces});
    } else {
      unit.open.push_back(
        {DIE.getDepth(), piece ? ++unit.scopes : 0, piece, nullptr});
    }
  }
}

static void updateCompileUnits(const BinaryenDWARFInfo& info,
                               llvm::DWARFYAML::Data& yaml,
                               LocationUpdater& locationUpdater) {
  // Materialize the ranges on the caller: LLVM's dies() can parse lazily.
  using DIEs = decltype(std::declval<llvm::DWARFUnit&>().dies());
  std::vector<DIEs> dies;
  for (auto& unit : info.context->compile_units()) {
    dies.push_back(unit->dies());
  }
  assert(dies.size() == yaml.CompileUnits.size());
  std::vector<UnitUpdate> updates(dies.size());
  parallelFor(dies.size(), [&](size_t i) {
    auto& unit = yaml.CompileUnits[i];
    // Later versions keep their range lists in .debug_rnglists.
    bool hasRangeLists = unit.Version < 5;
    iterContextAndYAML(
      dies[i], unit.Entries, [&](const auto& die, auto& entry) {
        if (auto* abbrev = die.getAbbreviationDeclarationPtr()) {
          updateDIE(die,
                    entry,
                    abbrev,
                    yaml,
                    hasRangeLists,
                    locationUpdater,
                    updates[i]);
        }
      });
    updates[i].open.clear();
    updates[i].known.clear();
  });
  // Apply the units in order, so that the output does not depend on which
  // finished first. For a shared location list the last unit's base wins, as
  // it did in a serial traversal.
  auto& updated = locationUpdater.updatedRanges;
  updated.resize(yaml.Ranges.size());
  for (auto& unit : updates) {
    for (auto offset : unit.offsets) {
      locationUpdater.locBases[offset] = unit.bases;
    }
    for (auto& list : unit.lists) {
      auto entries = std::span(unit.ranges).subspan(list.first, list.count);
      // DIEs with other bases or in other scopes can refer to the same
      // entries and need other contents in them.
      bool isTaken = std::ranges::any_of(entries, [&](auto& range) {
        return updated[range.index] &&
               (yaml.Ranges[range.index].Start != range.start ||
                yaml.Ranges[range.index].End != range.end);
      });
      if (!isTaken) {
        for (auto& range : entries) {
          yaml.Ranges[range.index].Start = range.start;
          yaml.Ranges[range.index].End = range.end;
          updated[range.index] = true;
        }
        continue;
      }
      // Give these DIEs a list of their own.
      uint64_t offset = yaml.Ranges.size() * RangeEntrySize;
      if (offset > UINT32_MAX) {
        Fatal() << "DWARF range list offset overflow";
      }
      for (auto* reference : list.references) {
        reference->Value = offset;
      }
      for (auto& range : entries) {
        auto copy = yaml.Ranges[range.index];
        copy.Start = range.start;
        copy.End = range.end;
        yaml.Ranges.push_back(copy);
      }
      yaml.Ranges.push_back({0, 0, uint64_t(-1)});
      updated.resize(yaml.Ranges.size(), true);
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
  // What is left belongs to no DIE, so it is taken as absolute addresses.
  auto updateRange = [&](size_t i) {
    if (locationUpdater.updatedRanges[i]) {
      return;
    }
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
    } else if (isDeadAddress(oldBase)) {
      // An offset from the base of a dead unit stays as it is.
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

  // Memory64Lowering can change both low_pc and set_address. Establish the
  // output width before measuring line tables; the decoder kept the input
  // width in each table.
  uint8_t addressSize =
    !wasm.memories.empty() && wasm.memories[0]->is64() ? 8 : 4;
  for (auto& unit : data.CompileUnits) {
    unit.AddrSizeChanged = unit.AddrSize != addressSize;
    unit.AddrSize = addressSize;
  }
  updateDebugLines(data, locationUpdater);
  updateCompileUnits(info, data, locationUpdater);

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
