"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeMissingConfig(LocoStateFixture, LibTestCase):
    def test_missing_files_are_created_without_replacing_existing_files(self):
        names = ("lokomotive.cs2", "magnetartikel.cs2")
        original = (b"[lokomotive]\nsession\n .id=7\n"
                    b"lokomotive\n .name=Existing\n .uid=0x4001\n")
        magnet = b"[magnetartikel]\nartikel\n .id=1\n .name=Existing\n"
        empty = (b"[lokomotive]\nversion\n .major=0\n .minor=3\nsession\n .id=1\n",
                 b"[magnetartikel]\nversion\n .major=0\n .minor=1\n")
        for slave in (0, 1):
            for missing in ((0,), (1,), (0, 1)):
                with self.subTest(slave=slave, missing=missing):
                    for index, content in enumerate((original, magnet)):
                        path = os.path.join(self.dir, names[index])
                        with open(path, "wb") as fp:
                            fp.write(content)
                        if index in missing:
                            os.unlink(path)
                    for _ in range(2):
                        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), slave)
                        self.assertTrue(core)
                        try:
                            self.assertEqual(native_support.LIB.test_loco_count(core),
                                             0 if 0 in missing else 1)
                            if not slave:
                                self.assertEqual(native_support.LIB.test_magnet_count(core),
                                                 0 if 1 in missing else 1)
                        finally:
                            native_support.LIB.test_loco_destroy(core)
                        for index, content in enumerate((original, magnet)):
                            with open(os.path.join(self.dir, names[index]), "rb") as fp:
                                self.assertEqual(fp.read(), empty[index] if index in missing else content)

    def test_unreadable_existing_file_is_not_replaced(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        os.unlink(path)
        os.mkdir(path)
        magnet = os.path.join(self.dir, "magnetartikel.cs2")
        with open(magnet, "rb") as fp:
            original = fp.read()
        with quiet_stderr():
            self.assertFalse(native_support.LIB.test_loco_create(os.fsencode(self.dir), 0))
        with open(magnet, "rb") as fp:
            self.assertEqual(fp.read(), original)
        self.assertTrue(os.path.isdir(path))

    def test_missing_directory_fails_startup(self):
        with quiet_stderr():
            self.assertFalse(native_support.LIB.test_loco_create(
                os.fsencode(os.path.join(self.dir, "missing")), 0))

@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeMfxSession(LocoStateFixture, LibTestCase):
    def set_config(self, content):
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "wb") as fp:
            fp.write(content)
        return path

    def create_core(self, slave=0):
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), slave)
        self.assertTrue(core)
        self.addCleanup(native_support.LIB.test_loco_destroy, core)
        return core

    def test_loads_existing_values_and_handles_overflow(self):
        for value, expected in ((b"0", 0), (b"32", 32), (b"65535", 65535),
                                (b"65536", 1), (b"99999999999999999999999", 1)):
            with self.subTest(value=value):
                content = b"[lokomotive]\nsession\n .id=" + value + b"\nlokomotive\n .name=Test\n"
                path = self.set_config(content)
                core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 0)
                self.assertTrue(core)
                try:
                    self.assertEqual(native_support.LIB.test_loco_session(core), expected)
                    with open(path, "rb") as fp:
                        saved = content if int(value) <= 65535 else content.replace(b".id=" + value, b".id=1")
                        self.assertEqual(fp.read(), saved)
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_missing_session_or_id_is_created_without_changing_other_data(self):
        for original, expected in (
                (b"[lokomotive]\nlokomotive\n .name=Test\n",
                 b"[lokomotive]\nsession\n .id=1\nlokomotive\n .name=Test\n"),
                (b"[lokomotive]\nsession\n .other=keep\nlokomotive\n .name=Test\n",
                 b"[lokomotive]\nsession\n .other=keep\n .id=1\nlokomotive\n .name=Test\n"),
                (b"[lokomotive]\nsession",
                 b"[lokomotive]\nsession\n .id=1\n")):
            with self.subTest(original=original):
                path = self.set_config(original)
                core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 0)
                self.assertTrue(core)
                try:
                    self.assertEqual(native_support.LIB.test_loco_session(core), 1)
                    with open(path, "rb") as fp:
                        self.assertEqual(fp.read(), expected)
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_invalid_or_duplicate_session_fails_startup_without_writing(self):
        for section in (b"session\n .id=abc\n", b"session\n .id=-1\n",
                        b"session\n .id=1\n .id=2\n",
                        b"session\n .id=1\nsession\n .id=2\n"):
            with self.subTest(section=section):
                original = b"[lokomotive]\n" + section + b"lokomotive\n .name=Test\n"
                path = self.set_config(original)
                with quiet_stderr():
                    self.assertFalse(native_support.LIB.test_loco_create(os.fsencode(self.dir), 0))
                with open(path, "rb") as fp:
                    self.assertEqual(fp.read(), original)

    def test_network_and_can_requests_update_file_and_survive_restart(self):
        original = (b"[lokomotive]\r\nsession\r\n .id=32  \r\n .other=keep\r\n"
                    b"lokomotive\r\n .name=Test\r\n .id=99\r\n")
        path = self.set_config(original)
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 0)
        self.assertTrue(core)
        try:
            request = bytes.fromhex("00000300074353320809123400")
            for frame in (bytes.fromhex("00010300074353320809123400"),
                          bytes.fromhex("00000300064353320809123400"),
                          bytes.fromhex("00000300074353320808123400")):
                native_support.LIB.test_loco_handle_can(core, frame)
            native_support.LIB.test_loco_handle_udp(core, request)
            self.assertEqual(native_support.LIB.test_loco_session(core), 0x1234)
            with open(path, "rb") as fp:
                self.assertEqual(fp.read(), original.replace(b".id=32  ", b".id=4660  "))
            native_support.LIB.test_loco_handle_can(core, request)
            self.assertEqual(native_support.LIB.test_loco_session(core), 0x1234)
            with open(path, "rb") as fp:
                self.assertEqual(fp.read(), original.replace(b".id=32  ", b".id=4660  "))
            native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00000300074353320809ffff00"))
            self.assertEqual(native_support.LIB.test_loco_session(core), 65535)
            native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00000300074353320809000000"))
            self.assertEqual(native_support.LIB.test_loco_session(core), 0)
            native_support.LIB.test_loco_handle_can(core, request)
        finally:
            native_support.LIB.test_loco_destroy(core)
        restarted = self.create_core()
        self.assertEqual(native_support.LIB.test_loco_session(restarted), 0x1234)

    def test_external_change_is_not_overwritten(self):
        path = self.set_config(b"[lokomotive]\nsession\n .id=5\nlokomotive\n .name=Test\n")
        core = self.create_core()
        with open(path, "ab") as fp:
            fp.write(b" .external=keep\n")
        native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00000300074353320809000600"))
        self.assertEqual(native_support.LIB.test_loco_session(core), 5)
        with open(path, "rb") as fp:
            self.assertEqual(fp.read(), b"[lokomotive]\nsession\n .id=5\n"
                             b"lokomotive\n .name=Test\n .external=keep\n")

    def test_slave_does_not_change_session(self):
        original = b"[lokomotive]\nsession\n .id=5\nlokomotive\n .name=Test\n"
        path = self.set_config(original)
        core = self.create_core(slave=1)
        native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00000300074353320809000600"))
        with open(path, "rb") as fp:
            self.assertEqual(fp.read(), original)

@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeLocoState(LocoStateFixture, LibTestCase):
    def create_core(self, slave=0):
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), slave)
        self.assertTrue(core)
        self.addCleanup(native_support.LIB.test_loco_destroy, core)
        return core

    def test_status_fields_accept_limits_and_reject_out_of_range_values(self):
        path = os.path.join(self.dir, "lokomotive.sr2")
        with open(path, "w") as fp:
            fp.write("[lokstatus]\nlokomotive\n .name=Zug B\n"
                     " .velocity=1023\n .richtung=3\n"
                     "funktionen\n ..nr=31\n ..wert=31\n")
        core = self.create_core()
        self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 1023)
        self.assertEqual(native_support.LIB.test_loco_direction(core, 0), 3)
        self.assertEqual(native_support.LIB.test_loco_function_value(core, 0, 31), 31)

        invalid_records = (
            " .velocity=1024\n",
            " .velocity=-1\n",
            " .velocity=4294967296\n",
            " .richtung=4\n",
            "funktionen\n ..nr=32\n ..wert=1\n",
            "funktionen\n ..nr=31\n ..wert=32\n",
        )
        for record in invalid_records:
            with self.subTest(record=record):
                with open(path, "w") as fp:
                    fp.write("[lokstatus]\nlokomotive\n .name=Zug B\n" + record)
                with quiet_stderr():
                    self.assertFalse(native_support.LIB.test_loco_create(os.fsencode(self.dir), 0))

    def test_mfx_block_list_limits_and_malformed_values(self):
        path = os.path.join(self.dir, "lokomotive.cs2")

        def create_with_blocks(blocks):
            with open(path, "w") as fp:
                fp.write("[lokomotive]\nlokomotive\n .name=Blocks\n .uid=0x4001\n"
                         " .blocks=" + blocks + "\n")
            return native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)

        valid = create_with_blocks(" ".join(str(i) for i in range(64)))
        self.assertTrue(valid)
        try:
            self.assertEqual(native_support.LIB.test_loco_mfx_block_count(valid, 0), 64)
            self.assertEqual(native_support.LIB.test_loco_mfx_block(valid, 0, 63), 63)
        finally:
            native_support.LIB.test_loco_destroy(valid)

        maximum = create_with_blocks("1023")
        self.assertTrue(maximum)
        try:
            self.assertEqual(native_support.LIB.test_loco_mfx_block_count(maximum, 0), 1)
            self.assertEqual(native_support.LIB.test_loco_mfx_block(maximum, 0, 0), 1023)
        finally:
            native_support.LIB.test_loco_destroy(maximum)

        invalid = ("1024", "0 0 12 16 64 176 124 312 65535 0",
                   "-1", "1x", " ".join(str(i) for i in range(65)))
        for blocks in invalid:
            with self.subTest(blocks=blocks[:32]):
                core = create_with_blocks(blocks)
                self.assertTrue(core)
                try:
                    self.assertEqual(native_support.LIB.test_loco_mfx_block_count(core, 0), 0)
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_track_page_id_bounds(self):
        path = os.path.join(self.dir, "gleisbild.cs2")
        cases = (("63", b"LastPage.cs2"),
                 ("64", None),
                 ("not-a-number", None),
                 (None, None))
        for page_id, expected in cases:
            with self.subTest(page_id=page_id):
                with open(path, "w") as fp:
                    fp.write("[gleisbild]\nseite\n")
                    if page_id is not None:
                        fp.write(" .id=" + page_id + "\n")
                    fp.write(" .name=LastPage\n")
                core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 0)
                self.assertTrue(core)
                try:
                    self.assertEqual(
                        native_support.LIB.test_core_track_page_name(63),
                        expected,
                    )
                    self.assertIsNone(native_support.LIB.test_core_track_page_name(0))
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_initial_state_and_confirmed_can_updates(self):
        for slave in (0, 1):
            with self.subTest(slave=slave):
                core = native_support.LIB.test_loco_create(os.fsencode(self.dir), slave)
                self.assertTrue(core)
                try:
                    self.assertEqual(native_support.LIB.test_loco_count(core), 2)
                    self.assertEqual([native_support.LIB.test_loco_name(core, i) for i in range(2)], [b"Zug B", b"Zug A"])
                    self.assertEqual([native_support.LIB.test_loco_velocity(core, i) for i in range(2)], [0, 0])
                    self.assertEqual([native_support.LIB.test_loco_direction(core, i) for i in range(2)], [1, 1])
                    # Requests do not update state; only the confirmed response does.
                    native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00080300060000400103200000"))
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 0)
                    native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00090300060000400103200000"))
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 800)
                    for invalid in ("00090300050000400101000000",
                                    "00090300060000409901000000",
                                    "00090300060000400104000000",
                                    "000b0300050000400104000000"):
                        native_support.LIB.test_loco_handle_can(core, bytes.fromhex(invalid))
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 800)
                    self.assertEqual(native_support.LIB.test_loco_direction(core, 0), 1)
                    native_support.LIB.test_loco_handle_can(core, bytes.fromhex("000b0300050000400102000000"))
                    self.assertEqual(native_support.LIB.test_loco_direction(core, 0), 2)
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 0)
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 1), 0)
                    self.assertEqual(native_support.LIB.test_loco_direction(core, 1), 1)
                    native_support.LIB.test_loco_handle_can(core, bytes.fromhex("00090300060000400103200000"))
                    native_support.LIB.test_loco_handle_can(core, bytes.fromhex("000b0300050000400100000000"))
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 800)
                    self.assertEqual(native_support.LIB.test_loco_direction(core, 0), 2)
                    native_support.LIB.test_loco_handle_can(core, bytes.fromhex("000b0300050000400103000000"))
                    self.assertEqual(native_support.LIB.test_loco_velocity(core, 0), 0)
                    self.assertEqual(native_support.LIB.test_loco_direction(core, 0), 1)
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_duplicate_names_and_independent_core_lifetimes(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "a") as fp:
            fp.write("lokomotive\n .name=Zug B\n .uid=0x4003\n")
        first = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(first)
        try:
            second = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
            self.assertTrue(second)
            try:
                self.assertEqual(native_support.LIB.test_loco_count(first), 3)
                self.assertEqual([native_support.LIB.test_loco_name(first, i) for i in range(3)],
                                 [b"Zug B", b"Zug A", b"Zug B"])
                native_support.LIB.test_loco_handle_can(first, bytes.fromhex("00090300060000400303200000"))
                self.assertEqual(native_support.LIB.test_loco_velocity(first, 0), 0)
                self.assertEqual(native_support.LIB.test_loco_velocity(first, 2), 800)
            finally:
                native_support.LIB.test_loco_destroy(second)
            self.assertEqual(native_support.LIB.test_loco_name(first, 2), b"Zug B")
        finally:
            native_support.LIB.test_loco_destroy(first)

    def test_missing_loco_name_fails_initialization(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .uid=0x4001\n")
        with quiet_stderr():
            self.assertFalse(native_support.LIB.test_loco_create(os.fsencode(self.dir), 1))

    def test_complete_known_config_survives_parser_and_reallocation(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Existing\n .uid=0x4005\n"
                     " .typ=mfx\n .dv=46481\n .icon=mSD3_Logo\n"
                     " .funktionen\n ..nr=0\n ..typ=43\n"
                     " .mfxAdr\n ..target=12\n"
                     "lokomotive\n .name=Other\n .uid=0x4006\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 0)
        self.assertTrue(core)
        try:
            self.assertEqual(native_support.LIB.test_loco_count(core), 2)
            self.assertTrue(native_support.LIB.test_loco_config_matches(core, 0, 46481, b"mSD3_Logo", 43, 12))
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_mfx_functions_without_numbers_reset_for_each_locomotive(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=First\n .uid=0x4005\n"
                     " .adresse=0x3c\n .typ=mfx\n"
                     " .funktionen\n ..typ=1\n .funktionen\n ..typ=5\n"
                     " .funktionen_2\n ..typ2=18\n .mfxAdr\n ..name=3\n"
                     "lokomotive\n .name=Second\n .uid=0x4006\n .typ=mfx\n"
                     " .funktionen\n ..typ=8\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            fields = (ctypes.c_uint * 9)()
            native_support.LIB.test_loco_standard_fields(core, 0, fields)
            self.assertEqual(list(fields)[:2], [5, 5])
            self.assertEqual([native_support.LIB.test_loco_function_type(core, 0, n)
                              for n in (0, 1, 16)], [1, 5, 18])
            self.assertEqual(native_support.LIB.test_loco_function_type(core, 1, 0), 8)
            self.assertEqual(native_support.LIB.test_loco_mfx_name_address(core, 0), 3)
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_mfx_address_and_sid_use_only_valid_mfx_uid(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=First\n .uid=0x4005\n"
                     " .adresse=0x3c\n .typ=mfx\n"
                     "lokomotive\n .name=Second\n .uid=0x4006\n .typ=mfx\n .sid=0x9\n"
                     "lokomotive\n .name=Third\n .uid=0xc006\n .typ=mfx\n"
                     " .adresse=0x3c\n .sid=0x9\n"
                     "lokomotive\n .name=Fourth\n .uid=0x7fff\n .typ=mfx\n"
                     " .adresse=0x1\n .sid=0x1\n"
                     "lokomotive\n .name=Fifth\n .uid=0xc006\n .typ=dcc\n"
                     " .adresse=0x3c\n .sid=0x9\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            fields = (ctypes.c_uint * 9)()
            values = []
            for i in range(5):
                native_support.LIB.test_loco_standard_fields(core, i, fields)
                values.append(list(fields)[:2])
            self.assertEqual(values, [[5, 5], [6, 6], [0x3c, 9],
                                      [0x3fff, 0x3fff], [0x3c, 9]])
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_invalid_mfx_uid_is_not_normalized_on_load(self):
        for uid in ("0x100004005", "0x", "0x4005\n .uid=0x4006"):
            with self.subTest(uid=uid):
                with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
                    fp.write("[lokomotive]\nlokomotive\n .name=Test\n .uid=%s\n"
                             " .typ=mfx\n .adresse=0x3c\n" % uid)
                with quiet_stderr():
                    self.assertFalse(native_support.LIB.test_loco_create(os.fsencode(self.dir), 1))

    def test_explicit_extended_function_number_is_respected(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=First\n .uid=0x4005\n"
                     " .typ=mfx\n .funktionen_2\n ..nr2=31\n ..typ2=18\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            self.assertEqual(native_support.LIB.test_loco_function_type(core, 0, 31), 18)
            self.assertEqual(native_support.LIB.test_loco_function_type(core, 0, 16), 0)
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_leading_whitespace_before_sections_and_fields_is_ignored(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n\t .name=First\n\t .uid=0x4001\n"
                     "   lokomotive\n  .name=Second\n\t\t.uid=0x4002\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            self.assertEqual(native_support.LIB.test_loco_count(core), 2)
            self.assertEqual([native_support.LIB.test_loco_name(core, i) for i in range(2)],
                             [b"First", b"Second"])
            self.assertEqual([native_support.LIB.test_loco_uid(core, i) for i in range(2)],
                             [0x4001, 0x4002])
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_invalid_function_duration_is_rejected(self):
        for duration in ("-2", "not-a-number", "2147483648"):
            with self.subTest(duration=duration):
                with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
                    fp.write("[lokomotive]\nlokomotive\n .name=Test\n .uid=0x4001\n"
                             " .typ=mfx\n .funktionen\n ..nr=0\n ..dauer=%s\n" % duration)
                self.assertFalse(native_support.LIB.test_loco_create(os.fsencode(self.dir), 1))

    def test_specification_fields_and_first_and_last_functions(self):
        # CS2 CAN protocol 2.0, chapter 8: locomotive fields and functions 0..15.
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nversion\n .major=0\n .minor=3\n"
                     "lokomotive\n .uid=0xc002\n .name=Dcc-2\n"
                     " .adresse=0x3e8\n .typ=dcc\n .sid=0xcdcd\n"
                     " .mfxuid=0xffffffff\n .symbol=3\n"
                     " .funktionen\n ..nr=0\n ..typ=1\n ..dauer=0\n"
                     " .funktionen\n ..nr=15\n ..typ=2\n ..dauer=17\n ..wert=1\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            self.assertEqual(native_support.LIB.test_loco_count(core), 1)
            self.assertEqual(native_support.LIB.test_loco_name(core, 0), b"Dcc-2")
            self.assertEqual(native_support.LIB.test_loco_uid(core, 0), 0xc002)
            fields = (ctypes.c_uint * 9)()
            native_support.LIB.test_loco_standard_fields(core, 0, fields)
            self.assertEqual(list(fields), [0x3e8, 0xcdcd, 0xffffffff, 3, 1, 0, 2, 17, 1])
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_unknown_fields_do_not_discard_known_fields_or_next_locomotive(self):
        # Chapter 8 explicitly allows extensions unknown to older readers.
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=First\n .uid=0x4001\n"
                     " .futurefield=123\nlokomotive\n .name=Second\n .uid=0x4002\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            self.assertEqual(native_support.LIB.test_loco_count(core), 2)
            self.assertEqual([native_support.LIB.test_loco_name(core, i) for i in range(2)],
                             [b"First", b"Second"])
            self.assertEqual([native_support.LIB.test_loco_uid(core, i) for i in range(2)],
                             [0x4001, 0x4002])
        finally:
            native_support.LIB.test_loco_destroy(core)


    def test_blank_lines_and_final_line_without_newline(self):
        prefix = ("\n \t\n[lokomotive]\n\nlokomotive\n .name=Zug B\n \t\n"
                  " .uid=0x4001\n\nlokomotive\n .name=Zug A\n .uid=0x4002")
        for slave in (0, 1):
            for suffix in ("", "\n", "\n ", "\n" * 128 + " \t\n \n"):
                with self.subTest(slave=slave, suffix=repr(suffix)):
                    with open(os.path.join(self.dir, "lokomotive.cs2"), "wb") as fp:
                        fp.write((prefix + suffix).encode())
                    libc = ctypes.CDLL(None)
                    libc.fflush(None)
                    saved_stdout = os.dup(1)
                    with tempfile.TemporaryFile() as output:
                        try:
                            os.dup2(output.fileno(), 1)
                            core = native_support.LIB.test_loco_create(os.fsencode(self.dir), slave)
                            libc.fflush(None)
                        finally:
                            os.dup2(saved_stdout, 1)
                            os.close(saved_stdout)
                        output.seek(0)
                        captured = output.read()
                    self.assertTrue(core)
                    try:
                        self.assertEqual(captured, b"")
                        self.assertEqual(native_support.LIB.test_loco_count(core), 2)
                        self.assertEqual([native_support.LIB.test_loco_name(core, i) for i in range(2)],
                                         [b"Zug B", b"Zug A"])
                        self.assertEqual([native_support.LIB.test_loco_uid(core, i) for i in range(2)],
                                         [0x4001, 0x4002])
                    finally:
                        native_support.LIB.test_loco_destroy(core)


