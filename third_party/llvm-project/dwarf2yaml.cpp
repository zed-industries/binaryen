//===------ dwarf2yaml.cpp - obj2yaml conversion tool -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Error.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/DebugInfo/DWARF/DWARFDebugArangeSet.h"
#include "llvm/DebugInfo/DWARF/DWARFFormValue.h"
#include "llvm/ObjectYAML/DWARFYAML.h"

#include <algorithm>
#include <utility>

using namespace llvm;

void dumpInitialLength(DataExtractor &Data, uint64_t &Offset,
                       DWARFYAML::InitialLength &InitialLength) {
  InitialLength.TotalLength = Data.getU32(&Offset);
  if (InitialLength.isDWARF64())
    InitialLength.TotalLength64 = Data.getU64(&Offset);
}

void dumpDebugAbbrev(DWARFContext &DCtx, DWARFYAML::Data &Y) {
  auto AbbrevSetPtr = DCtx.getDebugAbbrev();
  if (AbbrevSetPtr) {
    for (auto AbbrvDeclSet : *AbbrevSetPtr) {
      auto ListOffset = AbbrvDeclSet.second.getOffset();
      for (auto AbbrvDecl : AbbrvDeclSet.second) {
        DWARFYAML::Abbrev Abbrv;
        Abbrv.Code = AbbrvDecl.getCode();
        Abbrv.Tag = AbbrvDecl.getTag();
        Abbrv.Children = AbbrvDecl.hasChildren() ? dwarf::DW_CHILDREN_yes
                                                 : dwarf::DW_CHILDREN_no;
        for (auto Attribute : AbbrvDecl.attributes()) {
          DWARFYAML::AttributeAbbrev AttAbrv;
          AttAbrv.Attribute = Attribute.Attr;
          AttAbrv.Form = Attribute.Form;
          if (AttAbrv.Form == dwarf::DW_FORM_implicit_const)
            AttAbrv.Value = Attribute.getImplicitConstValue();
          Abbrv.Attributes.push_back(AttAbrv);
        }
        Abbrv.ListOffset = ListOffset;
        Y.AbbrevDecls.push_back(Abbrv);
      }
      // XXX BINARYEN: null-terminate the DeclSet. This is needed to separate
      // DeclSets from each other, and to null-terminate the entire list
      // (LLVM works with or without this, but other decoders may error, see
      //  https://bugs.llvm.org/show_bug.cgi?id=44511).
      DWARFYAML::Abbrev Abbrv{};
      Abbrv.Code = 0;
      Abbrv.Tag = dwarf::Tag(0);
      Abbrv.ListOffset = ListOffset;
      Y.AbbrevDecls.push_back(Abbrv);
    }
  }
}

void dumpDebugStrings(DWARFContext &DCtx, DWARFYAML::Data &Y) {
  StringRef RemainingTable = DCtx.getDWARFObj().getStrSection();
  while (RemainingTable.size() > 0) {
    auto SymbolPair = RemainingTable.split('\0');
    RemainingTable = SymbolPair.second;
    Y.DebugStrings.push_back(SymbolPair.first);
  }
}

void dumpDebugARanges(DWARFContext &DCtx, DWARFYAML::Data &Y) {
  DataExtractor ArangesData(DCtx.getDWARFObj().getArangesSection(),
                            DCtx.isLittleEndian(), 0);
  uint64_t Offset = 0;
  DWARFDebugArangeSet Set;

  while (ArangesData.isValidOffset(Offset)) {
    uint64_t Start = Offset;
    // extract() returns false for a valid empty contribution too.
    Set.extract(ArangesData, &Offset);
    const auto &Header = Set.getHeader();
    if (Header.Version != 2 || Header.SegSize != 0 ||
        (Header.AddrSize != 4 && Header.AddrSize != 8) ||
        Offset <= Start || Offset != Start + Header.Length + 4)
      report_fatal_error("invalid DWARF aranges contribution");
    uint64_t Terminator = Offset - Header.AddrSize * 2;
    if (ArangesData.getUnsigned(&Terminator, Header.AddrSize) != 0 ||
        ArangesData.getUnsigned(&Terminator, Header.AddrSize) != 0)
      report_fatal_error("unterminated DWARF aranges contribution");
    DWARFYAML::ARange Range;
    Range.Length.setLength(Set.getHeader().Length);
    Range.Version = Set.getHeader().Version;
    Range.CuOffset = Set.getHeader().CuOffset;
    Range.AddrSize = Set.getHeader().AddrSize;
    Range.SegSize = Set.getHeader().SegSize;
    for (auto Descriptor : Set.descriptors()) {
      DWARFYAML::ARangeDescriptor Desc;
      Desc.Address = Descriptor.Address;
      Desc.Length = Descriptor.Length;
      Range.Descriptors.push_back(Desc);
    }
    Y.ARanges.push_back(Range);
  }
}

void dumpDebugRanges(DWARFContext &DCtx, DWARFYAML::Data &Y) { // XXX BINARYEN
  uint8_t savedAddressByteSize = 4;
  DWARFDataExtractor rangesData(DCtx.getDWARFObj(), DCtx.getDWARFObj().getRangesSection(),
                                DCtx.isLittleEndian(), savedAddressByteSize);
  uint64_t offset = 0;
  DWARFDebugRangeList rangeList;
  while (rangesData.isValidOffset(offset)) {
    if (Error E = rangeList.extract(rangesData, &offset)) {
      errs() << toString(std::move(E)) << '\n';
      break;
    }
    for (auto& entry : rangeList.getEntries()) {
      DWARFYAML::Range range;
      range.Start = entry.StartAddress;
      range.End = entry.EndAddress;
      range.SectionIndex = entry.SectionIndex;
      Y.Ranges.push_back(range);
    }
    DWARFYAML::Range range;
    range.Start = 0;
    range.End = 0;
    range.SectionIndex = -1;
    Y.Ranges.push_back(range);
  }
}

void dumpDebugLoc(DWARFContext &DCtx, DWARFYAML::Data &Y) { // XXX BINARYEN
  // This blindly grabs the first CU, which should be ok since they all have
  // the same address size?
  auto CUS = DCtx.normal_units();
  if (CUS.empty()) {
    return;
  }
  auto CU = CUS.begin()->get();
  uint8_t savedAddressByteSize = CU->getFormParams().AddrSize;  // XXX BINARYEN
  DWARFDataExtractor locsData(DCtx.getDWARFObj(), DCtx.getDWARFObj().getLocSection(),
                              DCtx.isLittleEndian(), savedAddressByteSize);
  uint64_t offset = 0;
  DWARFDebugLoc locList;
  while (locsData.isValidOffset(offset)) {
    uint64_t locListOffset = offset; // XXX BINARYEN
    auto list = locList.parseOneLocationList(locsData, &offset);
    if (!list) {
      errs() << "debug_loc error\n";
      exit(1);
    }
    for (auto& entry : list.get().Entries) {
      DWARFYAML::Loc loc;
      loc.Start = entry.Begin;
      loc.End = entry.End;
      for (auto x : entry.Loc) {
        loc.Location.push_back(x);
      }
      loc.CompileUnitOffset = locListOffset; // XXX BINARYEN
      Y.Locs.push_back(loc);
    }
    DWARFYAML::Loc loc;
    loc.Start = 0;
    loc.End = 0;
    loc.CompileUnitOffset = locListOffset; // XXX BINARYEN
    Y.Locs.push_back(loc);
  }
}

void dumpPubSection(DWARFContext &DCtx,
                    std::vector<DWARFYAML::PubSection> &Contributions,
                    DWARFSection Section, bool IsGNUStyle = false) {
  DWARFDataExtractor PubSectionData(DCtx.getDWARFObj(), Section,
                                    DCtx.isLittleEndian(), 0);
  uint64_t Offset = 0;
  while (Offset < Section.Data.size()) {
    DWARFYAML::PubSection Y{};
    Y.IsGNUStyle = IsGNUStyle;
    if (Section.Data.size() - Offset < 4)
      report_fatal_error("truncated DWARF public index length");
    dumpInitialLength(PubSectionData, Offset, Y.Length);
    if (Y.Length.isDWARF64())
      report_fatal_error("DWARF64 public indexes are not supported");
    if (Y.Length.getLength() < 14 ||
        Y.Length.getLength() > Section.Data.size() - Offset)
      report_fatal_error("invalid DWARF public index length");
    uint64_t End = Offset + Y.Length.getLength();
    Y.Version = PubSectionData.getU16(&Offset);
    if (Y.Version != 2)
      report_fatal_error("unsupported DWARF public index version");
    Y.UnitOffset = PubSectionData.getU32(&Offset);
    Y.UnitSize = PubSectionData.getU32(&Offset);
    bool Terminated = false;
    while (Offset + 4 <= End) {
      DWARFYAML::PubEntry NewEntry{};
      NewEntry.DieOffset = PubSectionData.getU32(&Offset);
      if (uint32_t(NewEntry.DieOffset) == 0) {
        Terminated = true;
        break;
      }
      if (Y.IsGNUStyle)
        NewEntry.Descriptor = PubSectionData.getU8(&Offset);
      NewEntry.Name = PubSectionData.getCStr(&Offset);
      if (Offset > End)
        report_fatal_error("DWARF public index entry crosses its contribution");
      Y.Entries.push_back(NewEntry);
    }
    if (!Terminated)
      report_fatal_error("unterminated DWARF public index contribution");
    Contributions.push_back(std::move(Y));
    Offset = End;
  }
}

void dumpDebugPubSections(DWARFContext &DCtx, DWARFYAML::Data &Y) {
  const DWARFObject &D = DCtx.getDWARFObj();
  dumpPubSection(DCtx, Y.PubNames, D.getPubnamesSection());
  dumpPubSection(DCtx, Y.PubTypes, D.getPubtypesSection());
  dumpPubSection(DCtx, Y.GNUPubNames, D.getGnuPubnamesSection(), true);
  dumpPubSection(DCtx, Y.GNUPubTypes, D.getGnuPubtypesSection(), true);
}

void dumpDebugInfo(DWARFContext &DCtx, DWARFYAML::Data &Y) {
  for (const auto &CU : DCtx.compile_units()) {
    DWARFYAML::Unit NewUnit;
    NewUnit.Offset = CU->getOffset();
    NewUnit.Length.setLength(CU->getLength());
    NewUnit.Version = CU->getVersion();
    if(NewUnit.Version >= 5)
      NewUnit.Type = (dwarf::UnitType)CU->getUnitType();
    if (auto* Abbreviations = CU->getAbbreviations()) { // XXX BINARYEN
      NewUnit.AbbrOffset = Abbreviations->getOffset();
    }
    NewUnit.AddrSize = CU->getAddressByteSize();
    auto EntryData = CU->getDebugInfoExtractor();
    auto DIEs = CU->dies();
    NewUnit.Entries.reserve(DIEs.end() - DIEs.begin());
    for (const auto &DIE : DIEs) {
      DWARFYAML::Entry NewEntry;
      NewEntry.Offset = DIE.getOffset();
      uint64_t offset = DIE.getOffset();

      assert(EntryData.isValidOffset(offset) && "Invalid DIE Offset");
      if (!EntryData.isValidOffset(offset))
        continue;

      NewEntry.AbbrCode = EntryData.getULEB128(&offset);

      auto AbbrevDecl = DIE.getAbbreviationDeclarationPtr();
      if (AbbrevDecl) {
        NewEntry.Values.reserve(AbbrevDecl->getNumAttributes());
        for (const auto &AttrSpec : AbbrevDecl->attributes()) {
          DWARFYAML::FormValue NewValue;
          NewValue.Value = 0xDEADBEEFDEADBEEF;
          // We visit every attribute in abbreviation order. Looking up each
          // by name would repeatedly decode the preceding variable-size forms.
          DWARFFormValue FormValue(AttrSpec.Form);
          if (AttrSpec.isImplicitConst())
            FormValue = DWARFFormValue::createFromSValue(
                AttrSpec.Form, AttrSpec.getImplicitConstValue());
          else if (!FormValue.extractValue(EntryData, &offset,
                                           CU->getFormParams(), CU.get()))
            return;
          auto Form = FormValue.getForm();
          bool indirect = false;
          do {
            indirect = false;
            switch (Form) {
            case dwarf::DW_FORM_addr:
            case dwarf::DW_FORM_GNU_addr_index:
              if (auto Val = FormValue.getAsAddress())
                NewValue.Value = Val.getValue();
              break;
            case dwarf::DW_FORM_ref_addr:
            case dwarf::DW_FORM_ref1:
            case dwarf::DW_FORM_ref2:
            case dwarf::DW_FORM_ref4:
            case dwarf::DW_FORM_ref8:
            case dwarf::DW_FORM_ref_udata:
            case dwarf::DW_FORM_ref_sig8:
              if (auto Val = FormValue.getAsReferenceUVal())
                NewValue.Value = Val.getValue();
              break;
            case dwarf::DW_FORM_exprloc:
            case dwarf::DW_FORM_block:
            case dwarf::DW_FORM_block1:
            case dwarf::DW_FORM_block2:
            case dwarf::DW_FORM_block4:
              if (auto Val = FormValue.getAsBlock()) {
                auto BlockData = Val.getValue();
                std::copy(BlockData.begin(), BlockData.end(),
                          std::back_inserter(NewValue.BlockData));
              }
              NewValue.Value = NewValue.BlockData.size();
              break;
            case dwarf::DW_FORM_data1:
            case dwarf::DW_FORM_flag:
            case dwarf::DW_FORM_data2:
            case dwarf::DW_FORM_data4:
            case dwarf::DW_FORM_data8:
            case dwarf::DW_FORM_udata:
            case dwarf::DW_FORM_ref_sup4:
            case dwarf::DW_FORM_ref_sup8:
              if (auto Val = FormValue.getAsUnsignedConstant())
                NewValue.Value = Val.getValue();
              break;
            // XXX BINARYEN: sdata is signed, and FormValue won't return it as
            //               unsigned (it returns an empty value).
            case dwarf::DW_FORM_sdata:
              if (auto Val = FormValue.getAsSignedConstant())
                NewValue.Value = Val.getValue();
              break;
            case dwarf::DW_FORM_string:
              if (auto Val = FormValue.getAsCString())
                NewValue.CStr = Val.getValue();
              break;
            case dwarf::DW_FORM_indirect:
              indirect = true;
              if (auto Val = FormValue.getAsUnsignedConstant()) {
                NewValue.Value = Val.getValue();
                NewEntry.Values.push_back(NewValue);
                Form = static_cast<dwarf::Form>(Val.getValue());
              }
              break;
            case dwarf::DW_FORM_strp:
            case dwarf::DW_FORM_sec_offset:
            case dwarf::DW_FORM_GNU_ref_alt:
            case dwarf::DW_FORM_GNU_strp_alt:
            case dwarf::DW_FORM_line_strp:
            case dwarf::DW_FORM_strp_sup:
            case dwarf::DW_FORM_GNU_str_index:
            case dwarf::DW_FORM_strx:
              if (auto Val = FormValue.getAsCStringOffset())
                NewValue.Value = Val.getValue();
              break;
            case dwarf::DW_FORM_flag_present:
              NewValue.Value = 1;
              break;
            default:
              break;
            }
          } while (indirect);
          // Use the value we will relocate, not a second CUDIE.find() that
          // assumes identical abbreviation-code ULEB widths in both sections.
          if (NewUnit.Entries.empty() && AttrSpec.Attr == dwarf::DW_AT_stmt_list) {
            Y.DebugLines.emplace_back();
            Y.DebugLines.back().Position = NewValue.Value;
            Y.DebugLines.back().InputAddrSize = NewUnit.AddrSize;
          }
          NewEntry.Values.push_back(std::move(NewValue));
        }
      }

      NewUnit.Entries.push_back(std::move(NewEntry));
    }
    Y.CompileUnits.push_back(std::move(NewUnit));
  }
}

bool dumpFileEntry(DataExtractor &Data, uint64_t &Offset,
                   DWARFYAML::File &File) {
  File.Name = Data.getCStrRef(&Offset);
  if (File.Name.empty())
    return false;
  File.DirIdx = Data.getULEB128(&Offset);
  File.ModTime = Data.getULEB128(&Offset);
  // A failed ULEB read leaves the cursor in place, so a failure in any of
  // the three adjacent ULEBs also prevents the last one from advancing.
  auto Start = Offset;
  File.Length = Data.getULEB128(&Offset);
  return Offset != Start;
}

static bool dumpDebugLines(DWARFContext &DCtx, DWARFYAML::Data &Y) {
  auto Section = DCtx.getDWARFObj().getLineSection().Data;
  for (auto &DebugLines : Y.DebugLines) {
    DataExtractor LineData(Section, DCtx.isLittleEndian(),
                           DebugLines.InputAddrSize);
    uint64_t Offset = DebugLines.Position;
    if (Offset > Section.size() || Section.size() - Offset < 4)
      return false;
    dumpInitialLength(LineData, Offset, DebugLines.Length);
    uint64_t LineTableLength = DebugLines.Length.getLength();
    uint64_t SizeOfPrologueLength = DebugLines.Length.isDWARF64() ? 8 : 4;
    // The initial length occupies 4 or 12 bytes. Offset is already past it.
    if (LineTableLength > Section.size() - Offset ||
        LineTableLength < 2 + SizeOfPrologueLength)
      return false;
    const uint64_t LineEnd = Offset + LineTableLength;
    DebugLines.Version = LineData.getU16(&Offset);
    DebugLines.PrologueLength =
        LineData.getUnsigned(&Offset, SizeOfPrologueLength);
    uint64_t FixedSize = DebugLines.Version >= 4 ? 6 : 5;
    if (DebugLines.PrologueLength > LineEnd - Offset ||
        DebugLines.PrologueLength < FixedSize)
      return false;
    const uint64_t EndPrologue = DebugLines.PrologueLength + Offset;
    LineData = DataExtractor(Section.take_front(EndPrologue),
                             DCtx.isLittleEndian(), DebugLines.InputAddrSize);

    DebugLines.MinInstLength = LineData.getU8(&Offset);
    if (DebugLines.Version >= 4)
      DebugLines.MaxOpsPerInst = LineData.getU8(&Offset);
    DebugLines.DefaultIsStmt = LineData.getU8(&Offset);
    DebugLines.LineBase = LineData.getU8(&Offset);
    DebugLines.LineRange = LineData.getU8(&Offset);
    DebugLines.OpcodeBase = LineData.getU8(&Offset);

    if (!DebugLines.LineRange || !DebugLines.OpcodeBase ||
        DebugLines.OpcodeBase - 1u > EndPrologue - Offset)
      return false;
    DebugLines.StandardOpcodeLengths.reserve(DebugLines.OpcodeBase - 1);
    for (uint8_t i = 1; i < DebugLines.OpcodeBase; ++i)
      DebugLines.StandardOpcodeLengths.push_back(LineData.getU8(&Offset));

    while (true) {
      auto Start = Offset;
      StringRef Dir = LineData.getCStrRef(&Offset);
      if (Offset == Start)
        return false;
      if (Dir.empty())
        break;
      DebugLines.IncludeDirs.push_back(Dir);
    }

    while (Offset < EndPrologue && Section[Offset]) {
      DWARFYAML::File TmpFile;
      if (!dumpFileEntry(LineData, Offset, TmpFile))
        return false;
      DebugLines.Files.push_back(TmpFile);
    }
    if (Offset == EndPrologue)
      return false;
    DebugLines.InputProgram = Section.slice(EndPrologue, LineEnd);
  }
  return true;
}

bool DWARFYAML::ReadLineOpcodes(const LineTable &DebugLines,
                                function_ref<void(LineTableOpcode &)> Visit) {
  DataExtractor LineData(DebugLines.InputProgram, /*IsLittleEndian=*/true,
                         DebugLines.InputAddrSize);
  uint64_t Offset = 0;
  while (Offset < DebugLines.InputProgram.size()) {
    DWARFYAML::LineTableOpcode NewOp = {};
    NewOp.Opcode = (dwarf::LineNumberOps)LineData.getU8(&Offset);
    if (NewOp.Opcode == 0) {
      NewOp.ExtLen = LineData.getULEB128(&Offset);
      // The length counts the subopcode and its operands, not the ULEB.
      if (!NewOp.ExtLen ||
          NewOp.ExtLen > DebugLines.InputProgram.size() - Offset)
        return false;
      const uint64_t End = Offset + NewOp.ExtLen;
      NewOp.SubOpcode = (dwarf::LineNumberExtendedOps)LineData.getU8(&Offset);
      switch (NewOp.SubOpcode) {
      case dwarf::DW_LNE_set_address:
        if (End - Offset != DebugLines.InputAddrSize)
          return false;
        NewOp.Data = LineData.getAddress(&Offset);
        break;
      case dwarf::DW_LNE_set_discriminator:
        if (End == Offset)
          return false;
        NewOp.Data = LineData.getULEB128(&Offset);
        break;
      case dwarf::DW_LNE_define_file:
        if (!dumpFileEntry(LineData, Offset, NewOp.FileEntry))
          return false;
        break;
      case dwarf::DW_LNE_end_sequence:
        break;
      default:
        // Binaryen ignores vendor extensions. Do not expand their payload.
        Offset = End;
      }
      if (Offset != End)
        return false;
    } else if (NewOp.Opcode < DebugLines.OpcodeBase) {
      const auto Operand = Offset;
      switch (NewOp.Opcode) {
      case dwarf::DW_LNS_copy:
      case dwarf::DW_LNS_negate_stmt:
      case dwarf::DW_LNS_set_basic_block:
      case dwarf::DW_LNS_const_add_pc:
      case dwarf::DW_LNS_set_prologue_end:
      case dwarf::DW_LNS_set_epilogue_begin:
        break;

      case dwarf::DW_LNS_advance_pc:
      case dwarf::DW_LNS_set_file:
      case dwarf::DW_LNS_set_column:
      case dwarf::DW_LNS_set_isa:
        NewOp.Data = LineData.getULEB128(&Offset);
        if (Offset == Operand)
          return false;
        break;

      case dwarf::DW_LNS_advance_line:
        NewOp.SData = LineData.getSLEB128(&Offset);
        if (Offset == Operand)
          return false;
        break;

      case dwarf::DW_LNS_fixed_advance_pc:
        NewOp.Data = LineData.getU16(&Offset);
        if (Offset == Operand)
          return false;
        break;

      default:
        for (uint8_t i = 0;
             i < DebugLines.StandardOpcodeLengths[NewOp.Opcode - 1]; ++i) {
          auto Start = Offset;
          NewOp.StandardOpcodeData.push_back(LineData.getULEB128(&Offset));
          if (Offset == Start)
            return false;
        }
      }
    }
    Visit(NewOp);
  }
  return true;
}

Error dwarf2yaml(DWARFContext &DCtx, DWARFYAML::Data &Y, bool IncludeStrings) {
  Y.IsLittleEndian = true; // XXX BINARYEN
  dumpDebugAbbrev(DCtx, Y);
  if (IncludeStrings)
    dumpDebugStrings(DCtx, Y);
  dumpDebugARanges(DCtx, Y);
  dumpDebugRanges(DCtx, Y); // XXX BINARYEN
  dumpDebugPubSections(DCtx, Y);
  dumpDebugInfo(DCtx, Y);
  // dumpDebugLoc relies on the address size being known from dumpDebugInfo.
  dumpDebugLoc(DCtx, Y); // XXX BINARYEN
  if (!dumpDebugLines(DCtx, Y))
    return make_error<Obj2YamlError>("invalid DWARF line table");
  return Error::success();
}
