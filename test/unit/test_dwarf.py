import os
import re
import struct
import subprocess
import tempfile

from scripts.test import shared

from . import utils


class DWARFTest(utils.BinaryenTestCase):
    def test_parallel_relocation_matches_serial_output(self):
        # zlib has 15 compilation units and line tables. Their relocated
        # offsets and references must not depend on worker completion order.
        path = self.input_path(os.path.join('dwarf', 'zlib.wasm'))

        def optimize(cores):
            shared.run_process(
                shared.WASM_OPT + [path, '-Os', '-g', '-o', 'relocated.wasm'],
                env=dict(os.environ, BINARYEN_CORES=str(cores)))
            with open('relocated.wasm', 'rb') as output:
                return output.read()

        self.assertEqual(optimize(1), optimize(4))

    def test_discriminator_encoding(self):
        # Discriminators use ULEB128, not the target's address width. Keep
        # following opcodes adjacent so an over-read corrupts observable rows.
        for discriminator, encoded in [(2, b'\x02'),
                                       (7, b'\x07'),
                                       (128, b'\x80\x01'),
                                       (16384, b'\x80\x80\x01')]:
            with self.subTest(discriminator=discriminator):
                prologue = bytes([
                    1, 1, 1, 251, 14, 13,
                    0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1,
                ]) + b'\0discriminator.c\0\0\0\0\0'
                discriminator_op = b'\0' + bytes([1 + len(encoded)]) + b'\x04' + encoded
                program = (
                    b'\0\x05\x02' + struct.pack('<I', 3)  # set_address
                    + b'\x03\x09'  # advance_line to 10
                    + discriminator_op + b'\x01'  # copy
                    + b'\x02\x02\x03\x01'  # advance_pc and advance_line
                    + b'\0\x02\x04\x07\x01'  # discriminator 7 and copy
                    + b'\x02\x01\0\x01\x01'  # advance_pc and end_sequence
                )
                lines = struct.pack('<HI', 4, len(prologue)) + prologue + program
                # A DWARF v4 CU associates this line table with the function.
                abbrev = bytes([
                    1, 0x11, 0,  # compile_unit, no children
                    0x10, 0x17,  # stmt_list: sec_offset
                    0x11, 1, 0x12, 1,  # low_pc and high_pc: addr
                    3, 8, 0, 0, 0,  # name: string, terminators
                ])
                unit = (struct.pack('<HIB', 4, 0, 4) + b'\x01'
                        + struct.pack('<III', 0, 2, 6) + b'discriminator.c\0')
                # (module (func (export "f") (param i32) (result i32)
                #   local.get 0)); instruction offsets in CODE are 3 and 5.
                module = (
                    b'\0asm\x01\0\0\0'
                    b'\x01\x06\x01\x60\x01\x7f\x01\x7f'
                    b'\x03\x02\x01\x00'
                    b'\x07\x05\x01\x01f\x00\x00'
                    b'\x0a\x06\x01\x04\x00\x20\x00\x0b'
                    + dwarf_section('.debug_abbrev', abbrev)
                    + dwarf_section('.debug_info', struct.pack('<I', len(unit)) + unit)
                    + dwarf_section('.debug_line', struct.pack('<I', len(lines)) + lines)
                )
                with open('discriminator.wasm', 'wb') as output:
                    output.write(module)
                result = shared.run_process(
                    shared.WASM_OPT + [
                        'discriminator.wasm', '-g', '--dwarfdump',
                        '--roundtrip', '--dwarfdump',
                        '--roundtrip', '--dwarfdump', '-o', 'roundtrip.wasm',
                    ], capture_output=True)
                self.assertEqual(result.stderr, '')
                rows = re.findall(
                    r'^\s+0x[0-9a-f]+\s+(\d+)\s+\d+\s+\d+\s+\d+\s+(\d+)\s+([^\r\n]+)',
                    result.stdout, re.MULTILINE)
                expected = [
                    ('10', str(discriminator), 'is_stmt'),
                    ('11', '7', 'is_stmt'),
                    ('11', '0', 'is_stmt end_sequence'),
                ]
                self.assertEqual(rows, expected * 3)
                with open('roundtrip.wasm', 'rb') as output:
                    self.assertIn(discriminator_op, output.read())

    def test_tombstone_roundtrip(self):
        def custom_section(name, contents):
            name = name.encode()
            payload = bytes([len(name)]) + name + contents
            self.assertLess(len(payload), 128)
            return bytes([0, len(payload)]) + payload

        # A minimal DWARF v4 unit whose compile unit and subprogram both use
        # the all-ones dead-address sentinel for DW_AT_low_pc.
        sections = {
            '.debug_abbrev': '011101030e110112060000022e0011011206030e000000',
            '.debug_info': ('22000000040000000000040100000000ffffffff'
                            '0300000002ffffffff030000000f00000000'),
            '.debug_str': '746573742d636c616e672e63707000666f6f00',
        }
        wasm = bytes.fromhex('0061736d01000000')
        for name, contents in sections.items():
            wasm += custom_section(name, bytes.fromhex(contents))

        with tempfile.TemporaryDirectory() as temp_dir:
            input_file = os.path.join(temp_dir, 'input.wasm')
            output_file = os.path.join(temp_dir, 'output.wasm')
            with open(input_file, 'wb') as f:
                f.write(wasm)
            shared.run_process(shared.WASM_OPT +
                               [input_file, '--roundtrip', '-g',
                                '-o', output_file])
            dump = shared.run_process(shared.WASM_OPT +
                                      [output_file, '--dwarfdump'],
                                      capture_output=True).stdout
            self.assertEqual(dump.count('0x00000000ffffffff'), 2)

    def test_missing_start_with_mapped_end(self):
        # The unused subprogram starts at zero (no location mapping). Point its
        # relative high_pc at the end of the preceding live subprogram. The
        # surviving end must not make the missing start look like a live scope.
        path = os.path.join(shared.options.binaryen_test, 'passes',
                            'ignore_missing_func_dwarf.wasm')
        with open(path, 'rb') as f:
            wasm = f.read()
        old_pair = bytes.fromhex('000000005a000000')
        self.assertEqual(wasm.count(old_pair), 1)
        wasm = wasm.replace(old_pair, bytes.fromhex('000000005f000000'))

        with tempfile.TemporaryDirectory() as temp_dir:
            input_file = os.path.join(temp_dir, 'input.wasm')
            output_file = os.path.join(temp_dir, 'output.wasm')
            with open(input_file, 'wb') as f:
                f.write(wasm)
            shared.run_process(shared.WASM_OPT +
                               [input_file, '--roundtrip', '-g',
                                '-o', output_file])
            dump = shared.run_process(shared.WASM_OPT +
                                      [output_file, '--dwarfdump'],
                                      capture_output=True).stdout
            unused = next(part for part in dump.split('DW_TAG_subprogram')
                          if '"unused"' in part)
            self.assertIn('DW_AT_low_pc [DW_FORM_addr]\t'
                          '(0x0000000000000000)', unused)
            self.assertIn('DW_AT_high_pc [DW_FORM_data4]\t(0x00000000)',
                          unused)

    def test_memory64_range_list_fallback(self):
        # This fixture is a two-function wasm64 module with a DWARF v4 CU and
        # .debug_ranges, compiled using clang --target=wasm64-unknown-unknown
        # -O1 -g. The vendored emitter still writes 4-byte range entries, so
        # the unit's range list must stay where its 8-byte-CU offset names it.
        input_file = self.input_path('dwarf/memory64_ranges.wasm')
        with tempfile.TemporaryDirectory() as temp_dir:
            output_file = os.path.join(temp_dir, 'output.wasm')
            shared.run_process(shared.WASM_OPT +
                               [input_file, '--roundtrip', '-g',
                                '-o', output_file])
            dump = shared.run_process(shared.WASM_OPT +
                                      [output_file, '--dwarfdump'],
                                      capture_output=True).stdout
            self.assertIn('DW_AT_ranges [DW_FORM_sec_offset]\t(0x00000000',
                          dump)

    def test_no_crash(self):
        # run dwarf processing on some interesting large files, too big to be
        # worth putting in passes where the text output would be massive. We
        # just check that no assertion are hit.
        path = self.input_path('dwarf')
        for name in os.listdir(path):
            if not name.endswith('.wasm'):
                continue
            args = [os.path.join(path, name)] + \
                   ['-g', '--dwarfdump', '--roundtrip', '--dwarfdump']
            shared.run_process(shared.WASM_OPT + args, capture_output=True)

    def test_dwarf_incompatibility(self):
        warning = 'not fully compatible with DWARF'
        path = self.input_path(os.path.join('dwarf', 'cubescript.wasm'))
        args = [path, '-g']
        # flatten warns
        err = shared.run_process(shared.WASM_OPT + args + ['--flatten'], stderr=subprocess.PIPE).stderr
        self.assertIn(warning, err)
        # safe passes do not
        err = shared.run_process(shared.WASM_OPT + args + ['--metrics'], stderr=subprocess.PIPE).stderr
        self.assertNotIn(warning, err)

    def test_strip_dwarf_and_opts(self):
        # some optimizations are disabled when DWARF is present (as they would
        # destroy it). we scan the wasm to see if there is any DWARF when
        # making the decision whether to run them. this test checks that we also
        # check if --strip* is being run, which would remove the DWARF anyhow
        path = self.input_path(os.path.join('dwarf', 'cubescript.wasm'))
        # strip the DWARF, then run all the opts to check as much as possible
        args = [path, '--strip-dwarf', '-Oz']
        # run it normally, without -g. in this case no DWARF will be preserved
        # in a trivial way
        shared.run_process(shared.WASM_OPT + args + ['-o', 'a.wasm'])
        # run it with -g. in this case we need to be clever as described above,
        # and see --strip-dwarf removes the need for DWARF
        shared.run_process(shared.WASM_OPT + args + ['-o', 'b.wasm', '-g'])
        # run again on the last output without -g, as we don't want the names
        # section to skew the results
        shared.run_process(shared.WASM_OPT + ['b.wasm', '-o', 'c.wasm'])
        # compare the sizes. there might be a tiny difference in size to to
        # minor roundtrip changes, so ignore up to a tiny %
        a_size = os.path.getsize('a.wasm')
        c_size = os.path.getsize('c.wasm')
        self.assertLess((100 * abs(a_size - c_size)) / c_size, 1)


def dwarf_section(name, contents):
    payload = bytes([len(name)]) + name.encode('ascii') + contents
    # These small fixture sections use single-byte ULEB128 lengths.
    assert len(payload) < 128
    return b'\0' + bytes([len(payload)]) + payload
