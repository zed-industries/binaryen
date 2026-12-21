import os
import re
import struct

from scripts.test import shared

from . import utils
from .test_dwarf_relocation import (
    custom,
    number,
    read_uleb,
    replace_section,
    section,
    sections,
    uleb,
)


class DWARFLocationTest(utils.BinaryenTestCase):
    def relocate_lines(self, module, *args, error=None):
        with open('lines.wasm', 'wb') as stream:
            stream.write(module)
        result = shared.run_process(
            shared.WASM_OPT + ['lines.wasm', '-g', *args, '-o', 'lines-out.wasm'],
            env=dict(os.environ, BINARYEN_CORES='4'), timeout=15,
            capture_output=True, check=error is None)
        if error:
            self.assertEqual(result.returncode, 1)
            self.assertEqual(result.stdout, '')
            # Windows writes the line ending as two characters.
            self.assertEqual(result.stderr.splitlines(), [f'Fatal: {error}'])
            return
        with open('lines-out.wasm', 'rb') as stream:
            return sections(stream.read())

    def test_padded_die_uses_decoded_statement_list(self):
        # The first DIE's padded abbreviation is one byte wider than in
        # .debug_abbrev. Starting its producer string one byte early misreads
        # '(' as stmt_list 40, the offset of the *second* line table.
        output = self.relocate_lines(line_module(padded=True), '-Os')
        self.assertEqual(output['.debug_info'], sections(line_module())['.debug_info'])
        self.assertEqual(output['.debug_line'], sections(line_module())['.debug_line'])

    def test_padded_declaration_preserves_next_abbreviation_list(self):
        module = line_module()
        data = sections(module)
        abbrev = data['.debug_abbrev']
        first = b'\x81\0' + abbrev[1:]
        module = replace_section(module, '.debug_abbrev', first + abbrev)
        info = bytearray(data['.debug_info'])
        second = 4 + number(info, 0)
        struct.pack_into('<I', info, second + 6, len(first))
        module = replace_section(module, '.debug_info', info)
        output = self.relocate_lines(module, '-Os')
        offset = number(output['.debug_info'], second + 6)
        self.assertEqual(output['.debug_abbrev'][offset:], abbrev)

    def test_unknown_extension_skips_exactly_its_payload(self):
        start = b'\0\x05\x02\x03\0\0\0\x01'
        end = b'\x09\x80\0\0\x01\x01'  # fixed_advance_pc 128, end_sequence
        expected = self.relocate_lines(line_module(program=start + end), '-Os')
        for length in (1, 127):
            # A leftover NUL would misinterpret fixed_advance_pc as a length.
            vendor = b'\0' + uleb(1 + length) + b'\x80' + bytes(length)
            module = line_module(program=start + vendor + end)
            self.assertEqual(self.relocate_lines(module, '-Os'), expected)

    def test_truncated_operands_fail_without_reading_the_next_table(self):
        for program in (b'\0\x02\x80', b'\0\x05\x02\x03', b'\0\x01\x02',
                        b'\x09\x01', b'\x02\x80', b'\x03\x80'):
            with self.subTest(program=program):
                self.relocate_lines(line_module(program=program), '-Os',
                                    error='invalid DWARF line opcode')

    def test_line_table_length_is_bounded_before_addition(self):
        module = line_module()
        for header in (b'\xff' * 12, struct.pack('<I', 4096)):
            broken = replace_section(module, '.debug_line', header)
            self.relocate_lines(broken, '-Os', error='invalid DWARF line table')

    def test_line_offsets_use_emitted_widths(self):
        # stmt_list in the second CU must point just past the first *output*
        # table. Also check the payload length byte of DW_LNE_set_address.
        for module, flags, width in (
                (line_module(addr_size=8), ['-all', '--roundtrip'], 8),
                (line_module(addr_size=8), ['-all', '--memory64-lowering'], 4),
                (line_module(dwarf64=True), ['-Os'], 4)):
            with self.subTest(flags=flags):
                output = self.relocate_lines(module, *flags)
                expected = sections(line_module(addr_size=width))
                self.assertEqual(output['.debug_line'], expected['.debug_line'])
                self.assertEqual(output['.debug_info'], expected['.debug_info'])

    def test_line_prologue_uses_emitted_file_entry_widths(self):
        # The directory index shrinks by one byte when re-encoded.
        module = line_module(file_entry=b'a\0\x80\0\0\0')
        output = self.relocate_lines(module, '--roundtrip')
        expected = sections(line_module(file_entry=b'a\0\0\0\0'))
        self.assertEqual(output['.debug_line'], expected['.debug_line'])
        self.assertEqual(output['.debug_info'], expected['.debug_info'])

    def test_adjacent_sequences_keep_their_shared_end_and_start(self):
        module = source_module(False, 0)
        data = sections(module)
        old_lines = data['.debug_line']
        call = data['CODE'].index(b'\x10\x00')
        header_end = 10 + number(old_lines, 6)
        program = b'\0\x05\x02' + struct.pack('<I', 3)
        program += b'\x03\x29\x05\x07\x01'  # line 42, column 7
        program += b'\0\x05\x02' + struct.pack('<I', call) + b'\0\x01\x01'
        program += b'\0\x05\x02' + struct.pack('<I', call)
        program += b'\x03\x3e\x05\x04\x01'  # fresh state: line 63, column 4
        program += b'\0\x05\x02' + struct.pack('<I', call + 2) + b'\0\x01\x01'
        lines = old_lines[4:header_end] + program
        old_section = custom('.debug_line', old_lines)
        self.assertTrue(module.endswith(old_section))
        module = module[:-len(old_section)] + custom(
            '.debug_line', struct.pack('<I', len(lines)) + lines)
        with open('adjacent.wasm', 'wb') as stream:
            stream.write(module)
        result = shared.run_process(
            shared.WASM_OPT + ['adjacent.wasm', '-g', '--roundtrip',
                               '--dwarfdump', '-o', 'adjacent-out.wasm'],
            capture_output=True)
        self.assertEqual(result.stderr, '')
        with open('adjacent-out.wasm', 'rb') as stream:
            call = sections(stream.read())['CODE'].index(b'\x10\x00')
        rows = re.findall(
            r'^\s+(0x[0-9a-f]+)\s+(\d+)\s+(\d+)\s+\d+\s+\d+\s+\d+\s+([^\r\n]+)',
            result.stdout, re.MULTILINE)
        shared_rows = [row for row in rows if int(row[0], 16) == call]
        self.assertEqual(len(shared_rows), 2)
        self.assertIn('end_sequence', shared_rows[0][3])
        self.assertNotIn('end_sequence', shared_rows[1][3])
        self.assertEqual(shared_rows[1][1:3], ('63', '4'))
        self.assertEqual(sum('end_sequence' in row[3] for row in rows), 2)

    def test_optimized_call_retains_its_inline_source_location(self):
        for cold in (False, True):
            for padding in (0, 130):
                with self.subTest(cold=cold, padding=padding):
                    original = source_module(cold, padding)
                    with open('source.wasm', 'wb') as stream:
                        stream.write(original)
                    result = shared.run_process(
                        shared.WASM_OPT + ['source.wasm', '-Os', '-g',
                                           '-o', 'source-out.wasm'],
                        capture_output=True)
                    self.assertEqual(result.stderr, '')
                    with open('source-out.wasm', 'rb') as stream:
                        module = stream.read()
                    data = sections(module)
                    code = data['CODE']
                    call_pc = code.index(b'\x10\x00')
                    info = data['.debug_info']
                    inline = info.index(b'run\0') + len(b'run\0')
                    self.assertEqual(info[inline], 3)
                    low = number(info, inline + 1)
                    high, offset = read_uleb(info, inline + 5)
                    self.assertLessEqual(low, call_pc)
                    self.assertGreater(low + high, call_pc)
                    abstract = number(info, offset)
                    self.assertEqual(info[abstract:abstract + 8], b'\x04unwrap\0')
                    self.assertEqual(info[offset + 4:offset + 7], b'\x01\x2a\x07')

                    result = shared.run_process(
                        shared.WASM_OPT + ['source-out.wasm', '-g', '--dwarfdump'],
                        capture_output=True)
                    rows = re.findall(
                        r'^\s+(0x[0-9a-f]+)\s+(\d+)\s+(\d+)\s+\d+\s+\d+\s+\d+\s+([^\r\n]+)',
                        result.stdout, re.MULTILINE)
                    location = None
                    for address, line, column, flags in rows:
                        address = int(address, 16)
                        if address > call_pc:
                            break
                        location = None if 'end_sequence' in flags else (int(line), int(column))
                    self.assertEqual(location, (42, 7))


def line_module(*, padded=False, program=None, addr_size=4, dwarf64=False, file_entry=b''):
    # Two compilation units ensure the line programs can run on workers.
    prologue = bytes([1, 1, 1, 251, 14, 13, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0])
    prologue += file_entry + b'\0'
    address = bytes([0, 1 + addr_size, 2]) + (3).to_bytes(addr_size, 'little')
    end = b'\0\x01\x01'
    if program is None:
        program = address + end

    def table(opcodes):
        if dwarf64:
            data = struct.pack('<HQ', 4, len(prologue)) + prologue + opcodes
            return struct.pack('<IQ', 0xffffffff, len(data)) + data
        data = struct.pack('<HI', 4, len(prologue)) + prologue + opcodes
        return struct.pack('<I', len(data)) + data

    first = table(program)
    lines = first + table(address + b'\x03\x09' + end)

    def unit(code, offset):
        data = struct.pack('<HIB', 4, 0, addr_size) + code + b'(\0' + struct.pack('<I', offset)
        return struct.pack('<I', len(data)) + data

    info = unit(b'\x81\0' if padded else b'\x01', 0) + unit(b'\x01', len(first))
    abbrev = bytes([1, 0x11, 0, 0x25, 8, 0x10, 0x17, 0, 0, 0])
    return (b'\0asm\x01\0\0\0'
            + section(1, b'\x01\x60\x01\x7f\x01\x7f')
            + section(3, b'\x01\0')
            + (section(5, b'\x01\x04\0') if addr_size == 8 else b'')
            + section(7, b'\x01\x01f\0\0')
            + section(10, b'\x01\x04\0\x20\0\x0b')
            + custom('.debug_abbrev', abbrev)
            + custom('.debug_info', info)
            + custom('.debug_line', lines))


def source_module(cold, padding):
    # The import plays the role of a panic hook. The source interval starts
    # either inside br_if's operand, or on a preceding structured `end`.
    if cold:
        instructions = b'\x02\x40\x20\x00\x0d\x00\x00\x0b\x10\x00\x00'
    else:
        instructions = b'\x02\x40\x20\x00\x0d\x00\x10\x00\x00\x0b'
    body = b'\0' + b'\x01' * padding + instructions + b'\x0b'
    declarations = 1 + len(uleb(len(body)))
    instructions_start = declarations + 1 + padding
    scope_start = instructions_start + (7 if cold else 5)
    scope_end = instructions_start + (10 if cold else 8)
    # The large variant's low_pc is inside the multi-byte body-size LEB.
    low = 2 if padding else declarations
    high = declarations + len(body) - low
    header = struct.pack('<HIB', 4, 0, 4)
    root = b'\x01' + struct.pack('<I', low) + uleb(high) + struct.pack('<I', 0)
    root += b'source.c\0'
    function = b'\x02' + struct.pack('<I', low) + uleb(high) + b'run\0'
    inline_prefix = b'\x03' + struct.pack('<I', scope_start) + uleb(scope_end - scope_start)
    abstract = 4 + len(header + root + function + inline_prefix) + 4 + 3 + 1
    inline = inline_prefix + struct.pack('<I', abstract) + b'\x01\x2a\x07'
    unit = header + root + function + inline + b'\0' + b'\x04unwrap\0\x01\0'
    abbrev = bytes([
        1, 0x11, 1, 0x11, 1, 0x12, 0x0f, 0x10, 0x17, 3, 8, 0, 0,
        2, 0x2e, 1, 0x11, 1, 0x12, 0x0f, 3, 8, 0, 0,
        3, 0x1d, 0, 0x11, 1, 0x12, 0x0f, 0x31, 0x13,
        0x58, 0x0b, 0x59, 0x0b, 0x57, 0x0b, 0, 0,
        4, 0x2e, 0, 3, 8, 0x20, 0x0b, 0, 0, 0,
    ])
    prologue = bytes([1, 1, 1, 251, 14, 13,
                      0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1])
    prologue += b'\0source.c\0\0\0\0\0'
    # Two rows at the same address: the later row is the effective location.
    program = b'\0\x05\x02' + struct.pack('<I', scope_start)
    program += b'\x03\x09\x01\x03\x20\x05\x07\x01'
    program += b'\0\x05\x02' + struct.pack('<I', scope_end) + b'\0\x01\x01'
    lines = struct.pack('<HI', 4, len(prologue)) + prologue + program
    return (b'\0asm\x01\0\0\0'
            + section(1, b'\x02\x60\0\0\x60\x01\x7f\0')
            + section(2, b'\x01\x03env\x05panic\0\0')
            + section(3, b'\x01\x01')
            + section(7, b'\x01\x03run\0\x01')
            + section(10, b'\x01' + uleb(len(body)) + body)
            + custom('.debug_abbrev', abbrev)
            + custom('.debug_info', struct.pack('<I', len(unit)) + unit)
            + custom('.debug_line', struct.pack('<I', len(lines)) + lines))
