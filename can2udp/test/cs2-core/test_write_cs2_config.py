"""Tests for writing CS2 configuration files."""

import resource

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeConfigStreamWriting(StreamReceptionFixture, LibTestCase):
    def test_valid_stream_writes_config(self):
        self.feed(self.frames())
        self.assertEqual(self.content(), self.CONTENT)
        self.assertFalse(self.cfg.start or self.cfg.stream)

    def test_empty_config_stream_writes_empty_file(self):
        self.feed(model_config_stream(b"", 0x00424B0F))
        self.assertEqual(self.content(), b"")
        self.assertFalse(self.cfg.start or self.cfg.stream)

    def test_valid_streams_with_varied_lengths_and_padding(self):
        for size in (1, 7, 8, 9, 256, 4096):
            with self.subTest(size=size):
                content = bytes(i % 251 for i in range(size))
                self.feed(model_config_stream(content, 0x00424B0F))
                self.assertEqual(self.content(), content)

    def test_crc_error_does_not_replace_config_and_receiver_recovers(self):
        frames = self.frames()
        bad = bytearray(frames[-1])
        bad[-1] ^= 1
        self.feed(frames[:-1] + [bytes(bad)])
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames)
        self.assertEqual(self.content(), self.CONTENT)

    def test_copy_skips_crc_error_and_accepts_next_file(self):
        peer = self.start_copy()
        frames = self.frames()
        bad = bytearray(frames[-1])
        bad[-1] ^= 1
        self.assert_copy_skipped(peer, frames[:-1] + [bytes(bad)])
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(self.frames())
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), self.CONTENT)
        self.assertEqual(recv_exact(peer, 13), bytes.fromhex("00404b0f08") + b"fs\0\0\0\0\0\0")

    def test_copy_skips_decompression_error(self):
        peer = self.start_copy()
        frames = [bytearray(frame) for frame in self.frames()]
        frames[1][9] = 0xFF
        crc = crc_ccitt(b"".join(frame[5:13] for frame in frames[1:]))
        frames[0][9:11] = crc.to_bytes(2, "big")
        self.assert_copy_skipped(peer, [bytes(frame) for frame in frames])
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_rejects_incomplete_or_wrong_length_zlib_streams(self):
        compressed = zlib.compress(self.CONTENT)
        cases = (("truncated", compressed[:-1], len(self.CONTENT)),
                 ("length_too_large", compressed, len(self.CONTENT) + 1),
                 ("length_too_small", compressed, len(self.CONTENT) - 1),
                 ("zero_length", compressed, 0),
                 ("trailing_bytes", compressed + b"\x01", len(self.CONTENT)))
        for label, data, inflated_size in cases:
            with self.subTest(case=label):
                with open(self.path, "wb") as fp:
                    fp.write(self.ORIGINAL)
                peer = self.start_copy()
                self.assert_copy_skipped(peer, self.compressed_frames(data, inflated_size))
                self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_skips_when_config_file_cannot_be_opened(self):
        peer = self.start_copy()
        self.cfg.name = b"missing/lokomotive.cs2"
        self.assert_copy_skipped(peer, self.frames())
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_skips_when_config_name_is_missing(self):
        peer = self.start_copy()
        self.cfg.name = None
        self.assert_copy_skipped(peer, self.frames())
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_skips_non_regular_target(self):
        peer = self.start_copy()
        os.unlink(self.path)
        os.symlink("/dev/full", self.path)
        self.assert_copy_skipped(peer, self.frames())

    def test_write_failure_preserves_existing_file(self):
        peer = self.start_copy()
        pid = os.fork()
        if pid == 0:
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (4, 4))
            os._exit(0 if self.feed(self.frames())[-1] == 0 else 1)
        _, status = os.waitpid(pid, 0)
        self.assertTrue(os.WIFEXITED(status))
        self.assertEqual(os.WEXITSTATUS(status), 0)
        self.assertEqual(self.content(), self.ORIGINAL)
        self.assertEqual(os.listdir(self.dir), ["lokomotive.cs2"])
        self.assertEqual(recv_exact(peer, 13),
                         bytes.fromhex("00404b0f08") + b"mags\0\0\0\0")

    def test_oversized_header_skips_only_current_file(self):
        peer = self.start_copy()
        header = bytearray(self.frames()[0])
        header[5:9] = (0x50000000).to_bytes(4, "big")
        self.assert_copy_skipped(peer, [bytes(header)])
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(self.frames())
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), self.CONTENT)

    def test_oversized_decoded_length_skips_only_current_file(self):
        peer = self.start_copy()
        frames = [bytearray(f) for f in self.frames()]
        frames[1][5:9] = b"[lok"
        self.assert_copy_skipped(peer, [bytes(f) for f in frames[:2]])
        self.feed([bytes(f) for f in frames[2:]])
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(self.frames())
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), self.CONTENT)

    def test_foreign_uncompressed_broadcast_does_not_interrupt_copy(self):
        peer = self.start_copy()
        content = b"[lokliste]\n" + b"x" * 50
        padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("0042030007") + len(content).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        frames = [header] + [bytes.fromhex("0042030008") + padded[i:i + 8]
                             for i in range(0, len(padded), 8)]
        response = self.frames()
        for frame in response[:2] + frames + response[2:]:
            native_support.LIB.test_core_handle_config_frame(ctypes.byref(self.cfg), frame)
        self.assertEqual(self.content(), self.CONTENT)
        self.assertEqual(self.cfg.state, 1)
        self.assertEqual(recv_exact(peer, 13),
                         bytes.fromhex("00404b0f08") + b"mags\0\0\0\0")
        self.assertEqual(os.listdir(self.dir), ["lokomotive.cs2"])

    def test_atomic_write_preserves_symlink_and_permissions(self):
        target = os.path.join(self.dir, "target.cs2")
        os.rename(self.path, target)
        os.chmod(target, 0o640)
        os.symlink("target.cs2", self.path)
        self.feed(self.frames())
        self.assertTrue(os.path.islink(self.path))
        self.assertEqual(self.content(), self.CONTENT)
        self.assertEqual(os.stat(target).st_mode & 0o777, 0o640)

    def test_new_file_respects_umask(self):
        self.cfg.name = b"new.cs2"
        previous = os.umask(0o027)
        try:
            self.feed(self.frames())
        finally:
            os.umask(previous)
        path = os.path.join(self.dir, "new.cs2")
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o640)
        with open(path, "rb") as fp:
            self.assertEqual(fp.read(), self.CONTENT)

    def test_dangling_symlink_is_preserved(self):
        os.unlink(self.path)
        os.symlink("missing.cs2", self.path)
        self.assertEqual(self.feed(self.frames())[-1], 0)
        self.assertTrue(os.path.islink(self.path))
        self.assertFalse(os.path.exists(os.path.join(self.dir, "missing.cs2")))

    def test_failed_track_page_requests_next_page(self):
        peer = self.start_copy()
        pages = (ctypes.c_char_p * 3)(b"first.cs2", b"second.cs2", None)
        self.cfg.page_name = ctypes.cast(pages, ctypes.c_void_p).value
        self.cfg.state = 3  # CS2_STATE_GET_TRACKS
        self.cfg.track_index = 1
        header = bytearray(self.frames()[0])
        header[5:9] = (0x50000000).to_bytes(4, "big")
        self.assertEqual(self.feed([bytes(header)]), [0])
        self.assertEqual(recv_exact(peer, 13),
                         bytes.fromhex("00404b0f08") + b"gbs-1\0\0\0")
        self.assertEqual(self.cfg.state, 3)
        self.assertEqual(self.cfg.track_index, 2)
        self.feed(self.frames())
        with open(os.path.join(self.dir, "second.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), self.CONTENT)

    def test_copy_stops_if_request_after_bad_stream_fails(self):
        peer = self.start_copy()
        peer.close()
        header = bytearray(self.frames()[0])
        header[5:9] = (0x50000000).to_bytes(4, "big")
        self.assertEqual(self.feed([bytes(header)]), [0])
        self.assertEqual(self.cfg.state, 0)
        self.assertEqual(self.cfg.next, 1)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeLocoPersistence(MfxRegistrationFixture, unittest.TestCase):
    def test_session_request_is_acknowledged_and_in_file_and_config_stream(self):
        self.start_gateway()
        client = self.gw.connect()
        request = self.net_frame(0x00000300, 7, bytes.fromhex("4353320809002a"))
        response = self.net_frame(0x00010300, 7, bytes.fromhex("4353320809002a"))
        self.inject_can_frame(request, response)
        self.assertEqual(recv_exact(client, 26), response + request)
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "rb") as fp:
            saved = fp.read()
        self.assertIn(b"session\n .id=42\n", saved)
        request = bytes.fromhex("0040123408") + b"loks\0\0\0\0"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0041123408") + request[5:])
        expected = model_config_stream(saved, 0x00401234)
        self.assertEqual(split_frames(recv_exact(client, len(expected) * 13, timeout=10)), expected)

    def test_session_request_is_not_acknowledged_if_persistence_fails(self):
        self.start_gateway()
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "ab") as fp:
            fp.write(b" .external=keep\n")
        request = self.net_frame(0x00000300, 7, bytes.fromhex("4353320809002a"))
        self.inject_can_frame(request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        with open(path, "rb") as fp:
            self.assertIn(b"session\n .id=1\n", fp.read())

    def test_new_decoder_is_bound_read_and_persisted(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        os.chmod(path, 0o640)
        with open(path) as fp:
            original = fp.read()
        original_inode = os.stat(path).st_ino
        self.start_gateway(args=("-x", "cs3"))
        discovery, verify, verify_response = self.import_decoder()

        with open(path) as fp:
            saved = fp.read()
        self.assertTrue(saved.startswith(original + "lokomotive\n"))
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o640)
        self.assertNotEqual(os.stat(path).st_ino, original_inode)
        self.assertIn(".name=Engine", saved)
        self.assertIn(".uid=0x4002", saved)
        self.assertIn(".sid=0x2", saved)
        self.assertIn(".mfxuid=0x12345678", saved)
        self.assertIn("..typ=138", saved)
        self.assertIn(" .blocks=0 0 0 0 4 0 0 0 0 0 0 0 0 0 0 0\n", saved)
        imported = saved[len(original):]
        self.assertIn(" .adresse=0x2\n", imported)
        self.assertIn(" .funktionen\n ..nr=0\n", imported)
        self.assertEqual(imported.count(" .funktionen\n"), 16)
        for index in range(16):
            self.assertIn(" .funktionen\n ..nr=%d\n" % index, imported)
        self.assertGreater(imported.index(" .blocks="), imported.rindex(" .funktionen"))

        self.inject_can_frame(discovery, verify)
        self.inject_can_frame(verify_response)
        self.assertIsNone(self.gw.bus_recv(0.2))
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertEqual(fp.read(), saved)

        client = self.gw.connect()
        request = bytes.fromhex("0040123408") + b"loks\0\0\0\0"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0041123408") + request[5:])
        expected = model_config_stream(saved.encode(), 0x00401234)
        self.assertEqual(split_frames(recv_exact(client, len(expected) * 13, timeout=10)), expected)

    def test_import_adds_separator_when_original_has_no_final_newline(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "rb") as fp:
            original = fp.read().rstrip(b"\n")
        with open(path, "wb") as fp:
            fp.write(original)
        self.start_gateway()
        self.import_decoder()
        with open(path, "rb") as fp:
            self.assertTrue(fp.read().startswith(original + b"\nlokomotive\n"))

    def test_import_removes_trailing_empty_lines_before_new_loco(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "rb") as fp:
            original = fp.read()
        with open(path, "ab") as fp:
            fp.write(b"\n \t\r\n ")
        self.start_gateway()
        self.import_decoder()
        with open(path, "rb") as fp:
            self.assertTrue(fp.read().startswith(original + b"lokomotive\n"))

    def test_import_preserves_config_symlink(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        target = os.path.join(self.dir, "real-lokomotive.cs2")
        os.rename(path, target)
        os.symlink("real-lokomotive.cs2", path)
        self.start_gateway()
        self.import_decoder()
        self.assertTrue(os.path.islink(path))
        with open(target) as fp:
            self.assertIn(".mfxuid=0x12345678\n", fp.read())

    def test_external_config_change_aborts_import(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        self.start_gateway()

        def external_change():
            with open(path, "a") as fp:
                fp.write(" .external=keep\n")

        discovery, _, _ = self.import_decoder(external_change)
        with open(path) as fp:
            saved = fp.read()
        self.assertIn(" .external=keep\n", saved)
        self.assertNotIn(".mfxuid=0x12345678", saved)
        self.assertFalse(any(name.startswith("lokomotive.cs2.tmp.") for name in os.listdir(self.dir)))
        bind = self.net_frame(0x00044B0F, 6, bytes.fromhex("123456780002"))
        self.inject_can_frame(discovery, bind)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeLocoWriting(LocoStateFixture, LibTestCase):
    def test_observed_negative_direction_survives_roundtrip(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Test\n .uid=0x4005\n"
                     " .typ=mfx\n .richtung=-1\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            path = os.path.join(self.dir, "roundtrip.cs2")
            self.assertEqual(native_support.LIB.test_loco_print(core, 0, os.fsencode(path)), 0)
            with open(path) as fp:
                self.assertIn(" .richtung=-1\n", fp.read())
        finally:
            native_support.LIB.test_loco_destroy(core)

    def test_mfx_export_uses_loc_id_for_address_and_sid(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Test\n .uid=0x4123\n"
                     " .adresse=0x3c\n .sid=0x9\n .typ=mfx\n")
        for slave in (0, 1):
            with self.subTest(slave=slave):
                core = native_support.LIB.test_loco_create(os.fsencode(self.dir), slave)
                self.assertTrue(core)
                try:
                    path = os.path.join(self.dir, "roundtrip.cs2")
                    self.assertEqual(native_support.LIB.test_loco_print(core, 0, os.fsencode(path)), 0)
                    with open(path) as fp:
                        output = fp.read()
                    self.assertIn(" .adresse=0x123\n", output)
                    self.assertIn(" .sid=0x123\n", output)
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_blocks_follow_all_functions_when_serializing(self):
        for extended, sound_block in ((False, 0), (True, 300)):
            with self.subTest(extended=extended, sound_block=sound_block):
                blocks = " .blocks=0 0 12 16 64 176 124 312 %d 0 0 0 0 0 0 0\n" % sound_block
                functions = " .funktionen\n ..nr=0\n ..typ=1\n"
                if extended:
                    functions += " .funktionen_2\n ..nr=31\n ..typ=2\n"
                with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
                    fp.write("[lokomotive]\nlokomotive\n .name=Test\n .uid=0x4001\n"
                             " .typ=mfx\n" + blocks + functions)
                core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
                self.assertTrue(core)
                try:
                    path = os.path.join(self.dir, "roundtrip.cs2")
                    self.assertEqual(native_support.LIB.test_loco_print(core, 0, os.fsencode(path)), 0)
                    with open(path) as fp:
                        output = fp.read()
                    self.assertIn(blocks, output)
                    self.assertGreater(output.index(blocks), output.rindex(" .funktionen"))
                finally:
                    native_support.LIB.test_loco_destroy(core)

    def test_momentary_function_duration_survives_roundtrip(self):
        # Chapter 8 specifies -1 for a momentary function.
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Moment\n .uid=0x4001\n"
                     " .typ=dcc\n .funktionen\n ..nr=0\n ..typ=1\n ..dauer=-1\n"
                     " .funktionen\n ..nr=1\n ..typ=2\n ..dauer=65535\n"
                     " .funktionen_2\n ..nr2=31\n ..typ2=2\n ..dauer2=-1\n")
        core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(core)
        try:
            path = os.path.join(self.dir, "roundtrip.cs2")
            self.assertEqual(native_support.LIB.test_loco_print(core, 0, os.fsencode(path)), 0)
            with open(path) as fp:
                output = fp.read()
            self.assertIn(" ..dauer=-1\n", output)
            self.assertIn(" ..dauer=65535\n", output)
            self.assertIn(" .funktionen_2\n ..nr=31\n ..typ=2\n ..dauer=-1\n", output)
        finally:
            native_support.LIB.test_loco_destroy(core)
