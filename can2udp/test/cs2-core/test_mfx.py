"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeMfxRegistration(MfxRegistrationFixture, unittest.TestCase):
    def test_only_complete_discovery_response_starts_registration(self):
        # Chapter 3: range 32 completes discovery; range 96 is its main-track form.
        self.start_gateway()
        uid = bytes.fromhex("12345678")
        for canid, dlc, discovery_range in (
                (0x00030300, 5, 0), (0x00030300, 5, 31),
                (0x00030300, 5, 64), (0x00030300, 5, 95),
                (0x00020300, 5, 32), (0x00030300, 4, 32),
                (0x00030300, 6, 32)):
            with self.subTest(canid=canid, dlc=dlc, discovery_range=discovery_range):
                data = (uid + bytes([discovery_range]))[:dlc]
                self.inject_can_frame(self.net_frame(canid, dlc, data))
                self.assertIsNone(self.gw.bus_recv(0.2))
        discovery = self.net_frame(0x00030300, 5, uid + b"\x60")
        bind = self.net_frame(0x00044B0F, 6, uid + b"\x00\x02")
        self.inject_can_frame(discovery, bind)
        for canid, dlc, data in (
                (0x0005434D, 6, bytes.fromhex("876543210002")),
                (0x0005434D, 6, uid + b"\x00\x03"),
                (0x0004434D, 6, uid + b"\x00\x02"),
                (0x0005434D, 5, uid + b"\x00")):
            with self.subTest(canid=canid, dlc=dlc, data=data):
                self.inject_can_frame(self.net_frame(canid, dlc, data))
                self.assertIsNone(self.gw.bus_recv(0.2))
        response = self.net_frame(0x0005434D, 6, uid + b"\x00\x02")
        verify = self.net_frame(0x00064B0F, 6, uid + b"\x00\x02")
        self.inject_can_frame(response, verify)

    def test_cs2_symbol_table_preserves_legacy_momentary_icon(self):
        self.start_gateway(args=("-x", "cs2"))
        self.import_decoder()
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn("..typ=187", fp.read())

    def test_cs2_symbol_table_is_default(self):
        self.start_gateway()
        self.import_decoder(function_symbol=(0x03, 0x03, 0x00))
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn(" ..typ=2\n", fp.read())

    def test_cs3_icons_match_v260_recording(self):
        symbols = [
            (0x03, 0x03, 0x00), (0x07, 0x07, 0x05), (0x08, 0x08, 0x00),
            (0x07, 0x25, 0x00), (0x07, 0x07, 0x05), (0x0B, 0x0B, 0x00),
            (0x03, 0x03, 0x40), (0x87, 0x25, 0x00), (0x03, 0x03, 0x80),
            (0x07, 0x07, 0x01), (0x0A, 0x0A, 0x00), (0x07, 0x29, 0x03),
            (0x87, 0x07, 0x13), (0x89, 0x09, 0x04), (0, 0, 0),
            (0x07, 0x07, 0x2F),
        ]
        expected = [1, 43, 23, 10, 43, 18, 41, 138, 42, 20, 8, 116, 220, 231, 0, 112]
        self.start_gateway(args=("-x", "cs3"))
        self.import_decoder(function_symbols=symbols)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            new_loco = fp.read().split("lokomotive\n")[-1]
        functions = new_loco.split(" .funktionen\n")[1:]
        actual = []
        for function in functions:
            types = [line for line in function.splitlines() if line.startswith(" ..typ=")]
            actual.append(int(types[0].split("=")[1]) if types else 0)
        self.assertEqual(actual, expected)
        self.assertIn(" ..dauer=-1\n", functions[7])
        self.assertIn(" ..dauer=-1\n", functions[12])

    def test_function_count_is_bounded_at_supported_maximum(self):
        self.start_gateway()
        symbols = [(0x03, 0x03, 0x00)] * 33
        self.import_decoder(function_symbols=symbols)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            new_loco = fp.read().split("lokomotive\n")[-1]
        self.assertEqual(new_loco.count(" .funktionen\n"), 16)
        self.assertEqual(new_loco.count(" .funktionen_2\n"), 16)
        self.assertNotIn(" ..nr=32\n", new_loco)

    def test_explicit_cs3_symbol_table_and_unrepresentable_icon(self):
        self.start_gateway(args=("-x", "cs3"))
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path) as fp:
            original = fp.read()
        self.import_decoder(function_symbol=(0x07, 0x07, 0x12))
        time.sleep(0.2)
        with open(path) as fp:
            self.assertEqual(fp.read(), original)
        self.assertTrue(self.gw.alive())

    def test_cs3_icon_below_limit_preserves_momentary_bit(self):
        self.start_gateway(args=("-x", "cs3"))
        self.import_decoder(function_symbol=(0x84, 0x04, 0x02))
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn("..typ=254", fp.read())

    def test_cs3_icon_above_byte_range_is_not_truncated(self):
        self.start_gateway(args=("-x", "cs3"))
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path) as fp:
            original = fp.read()
        self.import_decoder(function_symbol=(0x00, 0x30, 0x00))
        time.sleep(0.2)
        with open(path) as fp:
            self.assertEqual(fp.read(), original)

    def test_invalid_symbol_table_option(self):
        for args in (("-x", "other"), ("-x",)):
            with self.subTest(args=args):
                result = subprocess.run([os.path.join(native_support.BUILD, "can2lan"), *args],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"-x", result.stderr)

    def test_imported_blocks_enable_lokinfo_before_and_after_restart(self):
        self.start_gateway()
        self.import_decoder(full_blocks=True)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn(" .blocks=0 0 0 0 64 176 0 312 300 0 0 0 0 0 0 0\n", fp.read())

        def check_lokinfo():
            for data in (b"lokinfo\0", b"Engine\0\0", bytes(8)):
                self.gw.bus_send(0x0040bf0b, data)
                if data == bytes(8):
                    ack = bytes.fromhex("00414b0f08") + data
                    self.assertEqual(self.gw.bus_recv(), frame_to_can(ack))
                    self.assertEqual(self.gw.udp_recv(), ack)
                self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0040bf0b08") + data)
            header = self.gw.udp_recv()
            self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
            length = int.from_bytes(header[5:9], "big")
            frames = [header] + [self.gw.udp_recv() for _ in range((length + 7) // 8)]
            self.assertEqual([self.gw.bus_recv(5) for _ in frames],
                             [frame_to_can(frame) for frame in frames])
            content = b"".join(frame[5:] for frame in frames[1:])[:length]
            self.assertIn(
                b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=324\n ..xcel=178\n"
                b" ..speedtable=179\n ..volume=301\n ..numfunc=16\n ..func=65\n",
                content)

        check_lokinfo()
        self.gw.stop()
        self.start_gateway()
        check_lokinfo()

    def test_ambiguous_block_types_are_not_persisted(self):
        self.start_gateway()
        self.import_decoder(full_blocks=True, last_block_type=7)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            imported = fp.read().split(" .name=Engine\n", 1)[1]
        self.assertNotIn(" .blocks=", imported)

    def test_existing_decoder_negative_verify_rebinds(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "a") as fp:
            fp.write("lokomotive\n .name=260 417-1 DB\n .uid=0x4005\n"
                     " .mfxuid=0x73f4865b\n .adresse=0x5\n .typ=mfx\n .sid=0x5\n")
        with open(os.path.join(self.dir, "lokomotive.cs2"), "rb") as fp:
            original_config = fp.read()
        self.start_gateway()
        uid = bytes.fromhex("73f4865b")
        sid = bytes.fromhex("0005")
        discovery = self.net_frame(0x00030300, 5, uid + b"\x20")
        verify = self.net_frame(0x00064B0F, 6, uid + sid)
        self.inject_can_frame(discovery, verify)

        for data, dlc in ((bytes.fromhex("73f4865c0000"), 6),
                          (uid + b"\0\x06\xd1", 7),
                          (uid + b"\0\0\xd1", 7)):
            self.inject_can_frame(self.net_frame(0x0007434D, dlc, data))
            self.assertIsNone(self.gw.bus_recv(0.2))

        negative = self.net_frame(0x0007434D, 6, uid + b"\0\0")
        bind = self.net_frame(0x00044B0F, 6, uid + sid)
        self.inject_can_frame(negative, bind)
        self.inject_can_frame(self.net_frame(0x0005434D, 6, uid + b"\0\x06"))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.inject_can_frame(self.net_frame(0x0005434D, 6, uid + sid), verify)
        self.inject_can_frame(self.net_frame(0x0007434D, 7, uid + sid + b"\xeb"))
        self.assertIsNone(self.gw.bus_recv(0.2))
        with open(os.path.join(self.dir, "lokomotive.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), original_config)

        self.inject_can_frame(discovery, verify)
        self.inject_can_frame(negative, bind)
        self.inject_can_frame(self.net_frame(0x0005434D, 6, uid + sid), verify)
        self.inject_can_frame(negative)
        self.assertIsNone(self.gw.bus_recv(0.2))

        next_uid = bytes.fromhex("12345678")
        next_bind = self.net_frame(0x00044B0F, 6, next_uid + b"\0\x02")
        self.inject_can_frame(self.net_frame(0x00030300, 5, next_uid + b"\x20"), next_bind)

    def test_slave_does_not_start_mfx_registration(self):
        self.start_gateway(slave=True)
        discovery = self.net_frame(0x00034711, 5, bytes.fromhex("12345678") + b"\x20")
        self.inject_can_frame(discovery)
        self.assertIsNone(self.gw.bus_recv(0.2))


