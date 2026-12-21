import re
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

    def test_line_rows_follow_surviving_instructions(self):
        # Vacuum removes the nop that each row started at. The calls that the
        # rows also described keep their lines.
        output = self.relocate(scoped_module(), ['--vacuum'])
        self.assertEqual(output.rows, [(3, 10), (7, 20), (10, 20, 'end_sequence')])

    def test_sequence_end_at_line_zero_bounds_the_last_row(self):
        # The end of the sequence follows a row for line 0, which is omitted.
        # The row before it must still extend to the end of the function.
        output = self.relocate(scoped_module(), ['--roundtrip'])
        self.assertEqual(output.rows, [(3, 10), (8, 20), (12, 20, 'end_sequence')])

    def test_scope_follows_surviving_instructions(self):
        # The inlined call held the second nop, removed, and the last call.
        output = self.relocate(scoped_module(), ['--vacuum'])
        self.assertEqual(output.dies[1], (7, 2))

    def test_line_row_keeps_its_line_where_its_instructions_moved(self):
        # local.get 3, i32.const 5, local.get 7, i32.add 9, i32.xor 10. The
        # optimizer exchanges the constant and the second local.get.
        module = Module([(UNARY, b'\x20\0\x41\x02\x20\0\x6a\x73')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(3, 10, PROLOGUE_END), (7, 20), (11, 20)]])
        output = self.relocate(module, ['-Os'])
        # The mark for one position is not repeated where the line resumes.
        self.assertEqual(output.rows, [
            (3, 10, 'prologue_end'), (5, 20), (7, 10), (9, 20),
            (11, 20, 'end_sequence')])

    def test_interleaved_sequences_keep_their_rows(self):
        # As above, but each line is a sequence of its own. Sequences cannot
        # overlap, so each part that ends up among the other's is ended.
        module = Module([(UNARY, b'\x20\0\x41\x02\x20\0\x6a\x73')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(3, 10), (7, 10)], [(7, 20), (11, 20)]])
        output = self.relocate(module, ['-Os'])
        self.assertEqual(output.rows, [
            (3, 10), (5, 10, 'end_sequence'),
            (5, 20), (7, 20, 'end_sequence'),
            (7, 10), (9, 10, 'end_sequence'),
            (9, 20), (11, 20, 'end_sequence')])

    def test_end_of_omitted_sequence_leaves_other_rows(self):
        # The second sequence is all line 0, so none of it is emitted. Its end
        # moves to 5, between the first sequence's row and end.
        module = Module([(UNARY, b'\x20\0\x41\x02\x20\0\x6a\x73')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(3, 10), (5, 10)], [(5, 0), (7, 0)]])
        output = self.relocate(module, ['-Os'])
        self.assertEqual(output.rows, [(3, 10), (7, 10, 'end_sequence')])

    def test_prologue_row_follows_its_instructions(self):
        # i32.const 3, nop 5, local.get 6, i32.add 8. The first row starts at
        # the locals, 2. The optimizer moves its constant after the local.get.
        module = Module([(UNARY, b'\x41\x02\x01\x20\0\x6a')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(2, 10), (5, 20), (10, 20)]])
        output = self.relocate(module, ['--optimize-instructions', '--vacuum'])
        self.assertEqual(output.rows, [
            (2, 10), (3, 20), (5, 10), (7, 20), (9, 20, 'end_sequence')])

    def test_unit_range_over_functions_keeps_them(self):
        # Two functions of one call each, at [3, 5) and [8, 10). The unit's
        # range starts at the first instruction and spans both.
        module = Module([(NULLARY, b'\x10\0'), (NULLARY, b'\x10\0')],
                        die(UNIT, [(LOW_PC, ADDR, 0), (RANGES, SEC_OFFSET, 0)], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 3), (HIGH_PC, DATA4, 3)]),
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 8), (HIGH_PC, DATA4, 3)])]),
                        ranges=[(3, 11), (0, 0)])
        output = self.relocate(module, ['--roundtrip'])
        self.assertEqual(output.ranges, [(3, 11), (0, 0)])

    def test_child_scope_stays_inside_its_parent(self):
        # i32.const 3, local.get 5, i32.add 7, i32.clz 8. The optimizer moves
        # the local.get, the child's only instruction, to 3. The parent keeps
        # the two instructions that stayed together.
        module = Module([(UNARY, b'\x41\x02\x20\0\x6a\x67')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 8)], [
                                die(INLINED, [(LOW_PC, ADDR, 5), (HIGH_PC, DATA4, 4)], [
                                    die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 5), (HIGH_PC, DATA4, 2)])])])]))
        output = self.relocate(module, ['--optimize-instructions'])
        self.assertEqual(output.dies[2:], [(7, 2), (0, 0)])

    def test_ranges_are_relative_to_their_unit(self):
        # The first function, from 2, has three nops and a call. The second
        # has a nop at 11 and calls at 12 and 14. The block's range holds the
        # calls, as offsets from the unit's base.
        module = Module([(NULLARY, b'\x01\x01\x01\x10\0'), (NULLARY, b'\x01\x10\0\x10\0')],
                        die(UNIT, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 15)], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 10), (HIGH_PC, DATA4, 7)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])])]),
                        ranges=[(10, 14), (0, 0)])
        output = self.relocate(module, ['--vacuum'])
        # The calls are now at 8 and 10.
        self.assertEqual(output.ranges, [(6, 10), (0, 0)])
        # A selected base is relocated with the entries that use it.
        module.ranges = [(0xffffffff, 12), (0, 4), (0, 0)]
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.ranges, [(0xffffffff, 7), (1, 5), (0, 0)])

    def test_emptied_range_is_not_a_range(self):
        # The block's range holds only the nop, which vacuum removes.
        module = Module([(NULLARY, b'\x01\x10\0')],
                        die(UNIT, [(LOW_PC, ADDR, 0)], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 5)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])])]),
                        ranges=[(3, 4), (0, 0)])
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.ranges, [(0xfffffffe, 0xfffffffe), (0, 0)])

    def test_scope_over_block_header_is_stable(self):
        # block 3, its type 4, nop 5, call 6, br 8. The scope holds the block's
        # header. It ends where the block's first instruction starts, and
        # relocating it again leaves it there.
        module = Module([(NULLARY, b'\x02\x40\x01\x10\0\x0c\0\x0b')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 10)], [
                                die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 3), (HIGH_PC, DATA4, 2)])])]))
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.dies[2], (3, 2))
        output = self.relocate(module, ['--vacuum', '--roundtrip'])
        self.assertEqual(output.dies[2], (3, 2))

    def test_superseded_row_gives_way_at_its_address(self):
        # i32.const 3, local.get 5, i32.add 7. Two rows start at 3, so the
        # first describes nothing. The optimizer exchanges the operands, and
        # the first row must not take the one that is now second.
        module = Module([(UNARY, b'\x41\x02\x20\0\x6a')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(3, 10), (3, 20), (7, 30), (9, 30)]])
        output = self.relocate(module, ['-Os'])
        self.assertEqual(output.rows, [(3, 20), (7, 30), (9, 30, 'end_sequence')])

    def test_prologue_row_of_a_later_function_follows_its_instructions(self):
        # The second function is the one above, from 6, where the first ends.
        module = Module([(NULLARY, b'\x10\0'), (UNARY, b'\x41\x02\x01\x20\0\x6a')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(3, 10), (6, 10)], [(6, 20), (10, 30), (15, 30)]])
        output = self.relocate(module, ['--optimize-instructions', '--vacuum'])
        self.assertEqual(output.rows, [
            (3, 10), (6, 10, 'end_sequence'),
            (6, 20), (8, 30), (10, 20), (12, 30), (14, 30, 'end_sequence')])

    def test_one_byte_range_at_its_base_is_a_range(self):
        # (0, 1) is what a dead range used to be written as, but under a
        # selected base it is also the i32.add at 7. It is written after a
        # base that does not leave that in doubt.
        module = Module([(UNARY, b'\x41\x02\x20\0\x6a')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 7)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])])]),
                        ranges=[(0xffffffff, 7), (0, 1), (0, 0)])
        output = self.relocate(module, ['-Os'])
        self.assertEqual(output.ranges, [(0xffffffff, 6), (1, 2), (0, 0)])
        # local.get 3, if 5, nop 7, else 8, nop 9, end 10. The else is not an
        # instruction, but a range can hold it.
        module = Module([(UNARY, b'\x20\0\x04\x40\x01\x05\x01\x0b\x20\0')], module.root,
                        ranges=[(0xffffffff, 8), (0, 1), (0, 0)])
        for passes in (1, 2):
            output = self.relocate(module, ['--roundtrip'], passes)
            self.assertEqual(output.ranges, [(0xffffffff, 7), (1, 2), (0, 0)])
        # nop 3, call 4, and the function's end at 6, which is at 5 without
        # the nop.
        module = Module([(NULLARY, b'\x01\x10\0')], module.root,
                        ranges=[(0xffffffff, 6), (0, 1), (0, 0)])
        for passes in (1, 2):
            output = self.relocate(module, ['--vacuum'], passes)
            self.assertEqual(output.ranges, [(0xffffffff, 4), (1, 2), (0, 0)])
        # No range holds the first byte of a function, its size.
        module.ranges = [(0xffffffff, 1), (0, 1), (0, 0)]
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.ranges, [(0xffffffff, 0), (0, 1), (0, 0)])

    def test_dead_range_under_a_base_is_not_a_range(self):
        # call 3, nop 5, call 6, and the function ends at 9. The unit's second
        # range holds the nop, which vacuum removes. The base is selected, so
        # (0, 1) would be the first byte of the first call.
        module = Module([(NULLARY, b'\x10\0\x01\x10\0')],
                        die(UNIT, [(RANGES, SEC_OFFSET, 0)]),
                        ranges=[(0xffffffff, 0), (3, 5), (5, 6), (6, 9), (0, 0)])
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.ranges, [
            (0xffffffff, 2), (1, 3), (0xfffffffe, 0xfffffffe), (3, 6), (0, 0)])

    def test_range_over_the_end_of_a_function_stays_there(self):
        # nop 3, call 4, and the function's end at 6.
        module = Module([(NULLARY, b'\x01\x10\0')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 5)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])])]),
                        ranges=[(6, 7), (0, 0)])
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.ranges, [(5, 6), (0, 0)])

    def test_unit_without_low_pc_has_its_entry_pc_as_base(self):
        # As in test_ranges_are_relative_to_their_unit, but the base is the
        # start of the second function.
        module = Module([(NULLARY, b'\x01\x01\x01\x10\0'), (NULLARY, b'\x01\x10\0\x10\0')],
                        die(UNIT, [(ENTRY_PC, ADDR, 10)], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 10), (HIGH_PC, DATA4, 7)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])])]),
                        ranges=[(2, 6), (0, 0)])
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.dies[0], (7,))
        self.assertEqual(output.ranges, [(1, 5), (0, 0)])

    def test_child_scope_over_two_parts_of_its_parent_stays_in_one(self):
        # i32.const 3, local.get 5, i32.clz 7, i32.add 8, i32.popcnt 9. The
        # optimizer moves the constant to 6, after the clz. The first part of
        # the inlined call keeps the two instructions before it, so the add at
        # 8 is no longer in the call, and the block cannot start there.
        module = Module([(UNARY, MOVED_CONSTANT)],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 10)], [
                                die(INLINED, [(RANGES, SEC_OFFSET, 0)], [
                                    die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 8), (HIGH_PC, DATA4, 2)])])])]),
                        ranges=[(5, 9), (9, 10), (0, 0)])
        output = self.relocate(module, ['--optimize-instructions'])
        self.assertEqual(output.ranges, [(3, 6), (9, 10), (0, 0)])
        self.assertEqual(output.dies[3], (9, 1))
        # Parts that are still together bound it as one.
        output = self.relocate(module, ['--roundtrip'])
        self.assertEqual(output.dies[3], (8, 2))

    def test_scopes_sharing_range_list_entries_keep_their_own(self):
        # The same function. The second block's list is the end of the first's,
        # the add at 8. It is inside an inlined call that no longer holds the
        # add, so it needs a list of its own to say that it is empty.
        module = Module([(UNARY, MOVED_CONSTANT)],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 10)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)]),
                                die(INLINED, [(LOW_PC, ADDR, 5), (HIGH_PC, DATA4, 4)], [
                                    die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 8)])])])]),
                        ranges=[(5, 7), (8, 9), (0, 0)])
        output = self.relocate(module, ['--optimize-instructions'])
        self.assertEqual(output.dies[2:], [(0,), (3, 3), (24,)])
        self.assertEqual(output.ranges, [
            (3, 5), (8, 9), (0, 0), (0xfffffffe, 0xfffffffe), (0, 0)])

    def test_units_sharing_a_range_list_keep_their_own(self):
        # nop 3, nop 4, call 5 in the first function, and call 10, call 12 in
        # the second. Each has a unit with its start as base and a block over
        # its last call, which is at (3, 5) from either base. Without the
        # nops it no longer is in the first function.
        def unit(base, size):
            return die(UNIT, [(LOW_PC, ADDR, base)], [
                die(SUBPROGRAM, [(LOW_PC, ADDR, base), (HIGH_PC, DATA4, size)], [
                    die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])])])

        module = Module([(NULLARY, b'\x01\x01\x10\0'), (NULLARY, b'\x10\0\x10\0')],
                        [unit(2, 6), unit(9, 6)],
                        ranges=[(3, 5), (0, 0)])
        output = self.relocate(module, ['--vacuum'])
        self.assertEqual(output.dies, [(2,), (2, 4), (0,), (7,), (7, 6), (16,)])
        self.assertEqual(output.ranges, [(1, 3), (0, 0), (3, 5), (0, 0)])

    def test_scope_without_instructions_does_not_take_any(self):
        # loop 3, nop 5, the loop's end 6, i32.const 7, local.get 9, i32.add
        # 11. The block holds the end. The optimizer exchanges the constant
        # that followed it and the local.get, which the block must not reach.
        module = Module([(UNARY, b'\x03\x40\x01\x0b\x41\x02\x20\0\x6a')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 11)], [
                                die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 6), (HIGH_PC, DATA4, 1)])])]))
        output = self.relocate(module, ['--optimize-instructions'])
        self.assertEqual(output.dies[2], (6, 1))

    def test_row_on_its_instructions_is_not_replaced_by_a_boundary(self):
        # block 3, i32.const 5, local.set 7, i32.const 9, call 11, drop 13,
        # the block's end 14, local.get 15. The first constant ends up at 9,
        # in place of the local.get. That is also where the row for the end,
        # which has no instruction, has its boundary.
        module = Module([(UNARY, b'\x02\x40\x41\x05\x21\0\x41\x06\x10\0\x1a\x0b\x20\0')],
                        die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)]),
                        lines=[[(3, 10), (9, 20), (14, 30), (15, 40), (18, 40)]])
        output = self.relocate(module, ['--simplify-locals'])
        self.assertIn((9, 10), output.rows)

    def test_scope_before_an_else_does_not_take_it(self):
        # local.get 3, if 5, else 7, nop 8, end 9, local.get 10. Each of the
        # if's parts has a block.
        module = Module([(UNARY, b'\x20\0\x04\x40\x05\x01\x0b\x20\0')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 11)], [
                                die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 5), (HIGH_PC, DATA4, 2)]),
                                die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 7), (HIGH_PC, DATA4, 1)]),
                                die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 8), (HIGH_PC, DATA4, 1)])])]))
        output = self.relocate(module, ['--roundtrip'])
        self.assertEqual(output.dies[2:], [(5, 2), (7, 1), (8, 1)])

    def test_tuple_made_for_a_block_result_has_no_location(self):
        # local.get 3, local.get 5, block 7, end 9. The block passes its two
        # parameters through, and the reader makes a tuple of them where it
        # ends. The end is the block's, and no two instructions share one.
        module = Module([(b'\x60\x02\x7f\x7f\x02\x7f\x7f', b'\x20\0\x20\x01\x02\0\x0b')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 9)])]))
        output = self.relocate(module, ['-all', '--roundtrip'])
        self.assertEqual(output.dies[1], (2, 18))

    def test_dead_die_keeps_its_addresses(self):
        # The linker marks what it removed with -1 or -2 as its low_pc.
        for mark in (0xffffffff, 0xfffffffe):
            module = Module([(NULLARY, b'\x01')],
                            die(UNIT, [], [
                                die(SUBPROGRAM, [(LOW_PC, ADDR, mark), (HIGH_PC, ADDR, mark)]),
                                die(SUBPROGRAM, [(LOW_PC, ADDR, mark), (HIGH_PC, DATA4, 3)])]))
            output = self.relocate(module, ['--roundtrip'], passes=2)
            self.assertEqual(output.dies[1:], [(mark, mark), (mark, 3)])

    def test_dead_unit_keeps_its_range_lists(self):
        # nop 3, call 4. The range is an offset from the unit's low_pc, which
        # the linker marked. With that added it would wrap onto the call.
        for mark in (0xffffffff, 0xfffffffe):
            module = Module([(NULLARY, b'\x01\x10\0')],
                            die(UNIT, [(LOW_PC, ADDR, mark)], [
                                die(LEXICAL_BLOCK, [(RANGES, SEC_OFFSET, 0)])]),
                            ranges=[(5, 7), (6, 8), (0, 0)])
            output = self.relocate(module, ['--roundtrip'], passes=2)
            self.assertEqual(output.dies[0], (mark,))
            self.assertEqual(output.ranges, [(5, 7), (6, 8), (0, 0)])

    def test_scope_on_a_branch_follows_the_drop_that_replaces_it(self):
        # block 3, local.get 5, br_if 7, end 9, local.get 10. The branch goes
        # where the block ends anyway, so only its condition is kept.
        module = Module([(UNARY, b'\x02\x40\x20\0\x0d\0\x0b\x20\0')],
                        die(UNIT, [], [
                            die(SUBPROGRAM, [(LOW_PC, ADDR, 2), (HIGH_PC, DATA4, 11)], [
                                die(LEXICAL_BLOCK, [(LOW_PC, ADDR, 7), (HIGH_PC, DATA4, 2)])])]))
        output = self.relocate(module, ['--remove-unused-brs'])
        self.assertEqual(output.dies[2], (7, 1))

    def relocate(self, module, options, passes=1):
        with open('output.wasm', 'wb') as stream:
            stream.write(module.encode())
        for _ in range(passes):
            shared.run_process(shared.WASM_OPT + [
                'output.wasm', '-g', *options, '-o', 'output.wasm'])
        with open('output.wasm', 'rb') as stream:
            data = sections(stream.read())
        dump = shared.run_process(
            shared.WASM_OPT + ['output.wasm', '--dwarfdump'] + [
                option for option in options if option == '-all'],
            capture_output=True).stdout
        return Relocated(data, module, dump)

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


UNIT, SUBPROGRAM, LEXICAL_BLOCK, INLINED = 0x11, 0x2e, 0x0b, 0x1d
LOW_PC, HIGH_PC, RANGES, STMT_LIST, ENTRY_PC = 0x11, 0x12, 0x55, 0x10, 0x52
ADDR, DATA4, SEC_OFFSET = 0x01, 0x06, 0x17
PROLOGUE_END = 0x0a
NULLARY = b'\x60\0\0'
UNARY = b'\x60\x01\x7f\x01\x7f'
# i32.const, local.get and i32.clz, i32.add, i32.popcnt.
MOVED_CONSTANT = b'\x41\x02\x20\0\x67\x6a\x69'


def die(tag, attributes=(), children=()):
    # Every attribute is four bytes wide, so a DIE's values can be read back
    # from the same description.
    return tag, attributes, children


class Module:
    # Functions are (type, instructions) with no locals. The first one's
    # instructions start at 3 in the code section, after the function count,
    # the body's size and its local count. Lines are sequences of
    # (address, line, flags...) rows, the last of which ends its sequence. The
    # root is a unit's DIE, or a list of them for several units.
    def __init__(self, functions, root, lines=None, ranges=None):
        self.functions = functions
        self.root = root
        self.lines = lines
        self.ranges = ranges

    def units(self):
        return self.root if isinstance(self.root, list) else [self.root]

    def encode(self):
        count = uleb(len(self.functions))
        code = b''.join(uleb(len(body) + 2) + b'\0' + body + b'\x0b'
                        for _, body in self.functions)
        abbrev = bytearray()
        units = b''
        codes = 0

        def visit(node):
            nonlocal codes
            tag, attributes, children = node
            codes += 1
            # Codes and tags are written as single bytes.
            assert codes < 128 and tag < 128
            abbrev.extend([codes, tag, 1 if children else 0])
            info.append(codes)
            for attribute, form, value in attributes:
                abbrev.extend([attribute, form])
                info.extend(struct.pack('<I', value))
            abbrev.extend([0, 0])
            for child in children:
                visit(child)
            if children:
                info.append(0)

        for root in self.units():
            info = bytearray()
            visit(root)
            unit = struct.pack('<HIB', 4, 0, 4) + info
            units += struct.pack('<I', len(unit)) + unit
        # Function indexes, and the digit in each export's name.
        assert len(self.functions) <= 10
        result = (b'\0asm\x01\0\0\0'
                  + section(1, count + b''.join(kind for kind, _ in self.functions))
                  + section(3, count + bytes(range(len(self.functions))))
                  + section(7, count + b''.join(
                      b'\x02f' + bytes([48 + i, 0, i])
                      for i in range(len(self.functions))))
                  + section(10, count + code)
                  + custom('.debug_abbrev', bytes(abbrev) + b'\0')
                  + custom('.debug_info', units))
        if self.lines is not None:
            result += custom('.debug_line', line_table(self.lines))
        if self.ranges is not None:
            result += custom('.debug_ranges', b''.join(
                struct.pack('<II', *range) for range in self.ranges))
        return result


class Relocated:
    def __init__(self, data, module, dump):
        info = data['.debug_info']
        # One tuple of attribute values for each DIE, in order.
        self.dies = []
        offset = 0

        def visit(node):
            nonlocal offset
            _, attributes, children = node
            offset += 1
            self.dies.append(tuple(
                number(info, offset + 4 * i) for i in range(len(attributes))))
            offset += 4 * len(attributes)
            for child in children:
                visit(child)
            if children:
                offset += 1

        for root in module.units():
            # The unit's header.
            offset += 11
            visit(root)
        ranges = data.get('.debug_ranges', b'')
        self.ranges = [struct.unpack_from('<II', ranges, offset)
                       for offset in range(0, len(ranges), 8)]
        # (address, line, flags...) for each row, without is_stmt.
        self.rows = [
            (int(address, 16), int(line),
             *(flag for flag in flags.split() if flag != 'is_stmt'))
            for address, line, flags in re.findall(
                r'^ *0x([0-9a-f]{16}) +(\d+) +\d+ +\d+ +\d+ +\d+ *(.*)$',
                dump, re.MULTILINE)]


def line_table(sequences):
    header = (bytes([1, 1, 1, 0xfb, 14, 13])
              + bytes([0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1])
              + b'\0' + b'a.c\0\0\0\0' + b'\0')
    program = bytearray()
    for rows in sequences:
        line = 1
        for index, (address, new_line, *flags) in enumerate(rows):
            program += b'\0\x05\x02' + struct.pack('<I', address)
            # DW_LNS_advance_line takes a signed LEB, written as one byte.
            assert -64 <= new_line - line < 64
            program += b'\x03' + bytes([(new_line - line) & 0x7f])
            line = new_line
            program += bytes(flags)
            program += b'\0\x01\x01' if index == len(rows) - 1 else b'\x01'
    data = struct.pack('<HI', 4, len(header)) + header + bytes(program)
    return struct.pack('<I', len(data)) + data


def scoped_module():
    # nop 3, call 4, call 6, nop 8, call 9, and the function ends at 12. An
    # inlined call is over [8, 11).
    return Module([(NULLARY, b'\x01\x10\0\x10\0\x01\x10\0')],
                  die(UNIT, [(STMT_LIST, SEC_OFFSET, 0)], [
                      die(INLINED, [(LOW_PC, ADDR, 8), (HIGH_PC, DATA4, 3)])]),
                  lines=[[(3, 10), (8, 20), (11, 0), (12, 0)]])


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
