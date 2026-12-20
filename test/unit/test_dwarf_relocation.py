import struct

from scripts.test import shared
from . import utils


class DWARFRelocationTest(utils.BinaryenTestCase):
    def test_string_table_roundtrip(self):
        # Empty strings count towards DW_FORM_strp offsets. The old emitter
        # also terminated a missing final NUL and used the last table when
        # multiple sections had the same name.
        strings = b'\0first\0\0second\0'
        for tables in ([strings], [strings[:-1]], [b'other\0', strings]):
            with self.subTest(tables=tables):
                module = make_module(False)
                for table in tables:
                    module += custom('.debug_str', table)
                with open('strings.wasm', 'wb') as stream:
                    stream.write(module)
                shared.run_process(shared.WASM_OPT + [
                    'strings.wasm', '-g', '-Os', '-o', 'strings-out.wasm'])
                with open('strings-out.wasm', 'rb') as stream:
                    output = stream.read()
                self.assertEqual(output.count(custom('.debug_str', strings)), len(tables))

    def test_removed_aranges_shrink_without_losing_later_contributions(self):
        module = make_module(False)
        data = sections(module)
        code = data['CODE']
        _, offset = read_uleb(code, 0)
        size, body = read_uleb(code, offset)
        dead_body = len(code) + 1
        module = replace_section(module, 3, b'\x02\0\0')
        module = replace_section(module, 10, b'\x02' + code[1:] + b'\x04\0\x41\0\x0b')
        second_cu = number(data['.debug_info'], 0) + 4

        def aranges(cu, descriptors):
            contents = struct.pack('<HI', 2, cu) + b'\x04\0' + b'\0' * 4
            for start, length in descriptors:
                contents += struct.pack('<II', start, length)
            contents += b'\0' * 8
            return struct.pack('<I', len(contents)) + contents

        module = replace_section(
            module, '.debug_aranges',
            aranges(0, [(dead_body, 4)]) +
            aranges(second_cu, [(body, size), (dead_body, 4)]))
        for options in (['-Os'], ['--roundtrip']):
            with open('aranges.wasm', 'wb') as stream:
                stream.write(module)
            shared.run_process(shared.WASM_OPT + [
                'aranges.wasm', '-g', *options, '-o', 'aranges-out.wasm'])
            with open('aranges-out.wasm', 'rb') as stream:
                module = stream.read()
            data = sections(module)
            index = data['.debug_aranges']
            self.assertEqual(number(index, 0) + 4, 24)
            self.assertEqual(index[16:24], b'\0' * 8)
            self.assertEqual(number(index, 24) + 4, 32)
            self.assertEqual(len(index), 24 + 32)
            self.assertEqual(number(index, 24 + 6), number(data['.debug_info'], 0) + 4)

    def test_high_pc_and_references_survive_size_changes(self):
        for grow, public_section in (
                (grow, name) for grow in (False, True)
                for name in ('.debug_pubnames', '.debug_pubtypes',
                             '.debug_gnu_pubnames', '.debug_gnu_pubtypes')):
            with self.subTest(grow=grow, public_section=public_section):
                original = make_module(grow, public_section)
                with open('relocation.wasm', 'wb') as stream:
                    stream.write(original)
                options = ['--instrument-locals'] if grow else ['-Os']
                result = shared.run_process(
                    shared.WASM_OPT + ['relocation.wasm', '-g', *options,
                                       '-o', 'relocated.wasm'],
                    capture_output=True)
                self.assertEqual(result.stderr, '')
                with open('relocated.wasm', 'rb') as stream:
                    relocated = stream.read()
                old_info = sections(original)['.debug_info']
                new_info = sections(relocated)['.debug_info']
                old_length = number(old_info, 0)
                new_length = number(new_info, 0)
                if grow:
                    self.assertGreater(new_length, old_length)
                else:
                    self.assertLess(new_length, old_length)
                self.check_references(relocated, public_section)
                # A second writer pass must use the newly relocated identities,
                # not reinterpret new references as offsets in the original input.
                result = shared.run_process(
                    shared.WASM_OPT + ['relocated.wasm', '-g', '--roundtrip',
                                       '-o', 'relocated-again.wasm'],
                    capture_output=True)
                self.assertEqual(result.stderr, '')
                with open('relocated-again.wasm', 'rb') as stream:
                    self.check_references(stream.read(), public_section)

    def check_references(self, module, public_section):
        data = sections(module)
        info = data['.debug_info']
        first_unit_end = number(info, 0) + 4
        integer = info.index(b'\x03integer\0')
        alias = info.index(b'\x04alias\0')
        function = info.index(b'\x02', 11 + len(b'\x01first\0'))
        low = number(info, function + 1)
        high, offset = read_uleb(info, function + 5)
        self.assertEqual(info[offset:offset + 2], b'f\0')
        self.assertEqual(number(info, offset + 2), integer)
        sibling, _ = read_uleb(info, offset + 6)
        self.assertEqual(sibling, integer)
        self.assertEqual(number(info, alias + len(b'\x04alias\0')), integer)

        # The range describes the actual emitted function body, including locals.
        code = data['CODE']
        count, offset = read_uleb(code, 0)
        self.assertEqual(count, 1)
        size, body = read_uleb(code, offset)
        self.assertEqual((low, high), (body, size))

        aranges = data['.debug_aranges']
        self.assertEqual(number(aranges, 6), first_unit_end)
        self.assertEqual(number(aranges, 16), body)
        self.assertEqual(number(aranges, 20), size)
        index = data[public_section]
        offset = 0
        for unit, size, die, name in (
                (0, first_unit_end, integer, b'integer'),
                (first_unit_end, len(info) - first_unit_end,
                 alias - first_unit_end, b'alias')):
            end = offset + 4 + number(index, offset)
            self.assertLessEqual(end, len(index))
            self.assertEqual(index[end - 4:end], b'\0' * 4)
            self.assertEqual(number(index, offset + 6), unit)
            self.assertEqual(number(index, offset + 10), size)
            self.assertEqual(number(index, offset + 14), die)
            name_offset = offset + 18
            if '_gnu_' in public_section:
                self.assertEqual(index[name_offset], 0x90)
                name_offset += 1
            self.assertEqual(index[name_offset:end - 4], name + b'\0')
            offset = end
        self.assertEqual(offset, len(index))


def number(data, offset):
    return struct.unpack_from('<I', data, offset)[0]

def replace_section(module, target, contents):
    result = bytearray(module[:8])
    offset = 8
    while offset < len(module):
        start = offset
        kind = module[offset]
        size, payload = read_uleb(module, offset + 1)
        offset = payload + size
        name = kind
        if kind == 0:
            length, text = read_uleb(module, payload)
            name = module[text:text + length].decode()
        if name == target:
            result.extend(custom(name, contents) if kind == 0 else section(kind, contents))
        else:
            result.extend(module[start:offset])
    return bytes(result)


def uleb(value):
    result = bytearray()
    while value >= 128:
        result.append((value & 127) | 128)
        value >>= 7
    result.append(value)
    return bytes(result)


def read_uleb(data, offset):
    result = shift = 0
    while True:
        byte = data[offset]
        offset += 1
        result |= (byte & 127) << shift
        if byte < 128:
            return result, offset
        shift += 7


def section(kind, contents):
    return bytes([kind]) + uleb(len(contents)) + contents


def custom(name, contents):
    name = name.encode()
    return section(0, uleb(len(name)) + name + contents)


def sections(module):
    result = {}
    offset = 8
    while offset < len(module):
        kind = module[offset]
        size, start = read_uleb(module, offset + 1)
        offset = start + size
        if kind == 0:
            length, start = read_uleb(module, start)
            name = module[start:start + length].decode()
            result[name] = module[start + length:offset]
        elif kind == 10:
            result['CODE'] = module[start:offset]
    return result


def make_module(grow, public_section='.debug_pubnames'):
    # Instrumentation grows the short body; -Os removes the long body's nops.
    body = (b'\0' + (b'\x20\0\x1a' * 30 if grow else b'\x01' * 130)
            + b'\x20\0\x0b')
    low = 1 + len(uleb(len(body)))
    header = struct.pack('<HIB', 4, 0, 4)
    root = b'\x01first\0'
    integer = 0
    while True:
        function = (b'\x02' + struct.pack('<I', low) + uleb(len(body))
                    + b'f\0' + struct.pack('<I', integer) + uleb(integer))
        target = 4 + len(header) + len(root) + len(function)
        if target == integer:
            break
        integer = target
    first = header + root + function + b'\x03integer\0\x04\x05\0'
    first = struct.pack('<I', len(first)) + first
    second_root = b'\x01second\0'
    alias = 4 + len(header) + len(second_root)
    second = header + second_root + b'\x04alias\0' + struct.pack('<I', integer) + b'\0'
    second = struct.pack('<I', len(second)) + second
    # CU, function (relative ref4 and ref_udata), base type, typedef (ref_addr).
    abbrev = bytes([
        1, 0x11, 1, 3, 8, 0, 0,
        2, 0x2e, 0, 0x11, 1, 0x12, 0x0f, 3, 8, 0x49, 0x13, 1, 0x15, 0, 0,
        3, 0x24, 0, 3, 8, 0x0b, 0x0b, 0x3e, 0x0b, 0, 0,
        4, 0x16, 0, 3, 8, 0x49, 0x10, 0, 0, 0,
    ])
    aranges = (struct.pack('<HI', 2, len(first)) + b'\x04\0' + b'\0' * 4
               + struct.pack('<II', low, len(body)) + b'\0' * 8)
    def contribution(unit, size, die, name):
        contents = struct.pack('<HIII', 2, unit, size, die)
        if '_gnu_' in public_section:
            contents += b'\x90'
        contents += name + b'\0' + b'\0' * 4
        return struct.pack('<I', len(contents)) + contents

    pubnames = (contribution(0, len(first), integer, b'integer')
                + contribution(len(first), len(second), alias, b'alias'))
    return (b'\0asm\x01\0\0\0'
            + section(1, b'\x01\x60\x01\x7f\x01\x7f')
            + section(3, b'\x01\0')
            + section(7, b'\x01\x01f\0\0')
            + section(10, b'\x01' + uleb(len(body)) + body)
            + custom('.debug_abbrev', abbrev)
            + custom('.debug_info', first + second)
            + custom('.debug_aranges', struct.pack('<I', len(aranges)) + aranges)
            + custom(public_section, pubnames))
