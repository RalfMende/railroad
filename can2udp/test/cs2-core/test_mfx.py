"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeMfxRegistration(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-mfx-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Existing\n .uid=0x4001\n"
                     " .typ=mfx\n .adresse=1\n .sid=1\n .mfxuid=0xabcdef01\n"
                     " .dv=46481\n .blocks=0 0 12 16 24\n .futureField=retained\n"
                     " .prg\n ..unknown=retained\n")

    @staticmethod
    def net_frame(canid, dlc, data):
        return canid.to_bytes(4, "big") + bytes([dlc]) + data.ljust(8, b"\0")

    def start_gateway(self, slave=False, args=()):
        self.gw = Gateway(self, args=(("-S",) if slave else ()) + args, config_dir=self.dir)
        if not slave:
            self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))

    def inject_can_frame(self, frame, expected_command=None):
        canid = int.from_bytes(frame[:4], "big")
        self.gw.bus_send(canid, frame[5:], frame[4])
        if expected_command is not None:
            self.assertEqual(self.gw.bus_recv(5), frame_to_can(expected_command))
            self.assertEqual(self.gw.udp_recv(5), expected_command)
        self.assertEqual(self.gw.udp_recv(5), frame)

    def read_request(self, cv, index):
        loc_id = 0x4002
        cv_index = (index << 10) | cv
        data = loc_id.to_bytes(4, "big") + cv_index.to_bytes(2, "big") + b"\x04"
        return self.net_frame(0x000E4B0F, 7, data)

    def send_cv_batch(self, cv, index, values, next_request=None):
        for offset, value in enumerate(values):
            current_index = index + offset
            cv_index = (current_index << 10) | cv
            data = (0x4002).to_bytes(4, "big") + cv_index.to_bytes(2, "big") + bytes([value])
            response = self.net_frame(0x000F434D, 7, data)
            expected = next_request if offset == len(values) - 1 else None
            self.inject_can_frame(response, expected)

    def import_decoder(self, before_finish=None, full_blocks=False, last_block_type=8,
                       function_symbol=(0x87, 0x25, 0x00), function_symbols=None):
        if function_symbols is None:
            function_symbols = [function_symbol]
        uid = 0x12345678
        sid = 2
        uid_bytes = uid.to_bytes(4, "big")
        sid_bytes = sid.to_bytes(2, "big")
        loc_id = (0x4000 + sid).to_bytes(4, "big")

        discovery = self.net_frame(0x00030300, 5, uid_bytes + b"\x20")
        bind = self.net_frame(0x00044B0F, 6, uid_bytes + sid_bytes)
        self.inject_can_frame(discovery, bind)

        bind_response = self.net_frame(0x0005434D, 6, uid_bytes + sid_bytes)
        verify = self.net_frame(0x00064B0F, 6, uid_bytes + sid_bytes)
        self.inject_can_frame(bind_response, verify)

        verify_response = self.net_frame(0x0007434D, 7, uid_bytes + sid_bytes + b"\xd1")
        write = self.net_frame(0x00104B0F, 8, loc_id + b"\0\0\x03\x80")
        self.inject_can_frame(verify_response, write)

        unrelated_write = self.net_frame(0x0011434D, 8, b"\0\0\x40\x01\0\0\x03\x80")
        self.inject_can_frame(unrelated_write)
        self.assertIsNone(self.gw.bus_recv(0.2))
        write_response = self.net_frame(0x0011434D, 8, loc_id + b"\0\0\x03\x80")
        self.inject_can_frame(write_response)
        initial_read = self.read_request(0, 0)
        self.assertEqual(self.gw.bus_recv(3), frame_to_can(initial_read))
        self.assertEqual(self.gw.udp_recv(3), initial_read)

        unrelated_read = self.net_frame(0x000F434D, 7, loc_id + b"\0\x01\x01")
        self.inject_can_frame(unrelated_read)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.send_cv_batch(0, 0, [1, 1, 1, 0], self.read_request(0, 4))
        self.send_cv_batch(0, 4, [1, 2, 0, 0], self.read_request(1, 0))
        if full_blocks:
            self.send_cv_batch(1, 0, [0x17, 16, 44, 78], self.read_request(1, 4))
            self.send_cv_batch(1, 4, [75, 0, 0, 0], self.read_request(2, 0))
        else:
            self.send_cv_batch(1, 0, [0x17, 1, 0, 0], self.read_request(2, 0))
        self.send_cv_batch(2, 0, [0x18, ord("E"), ord("n"), ord("g")],
                           self.read_request(2, 4))
        function_block = 64 if full_blocks else 4
        self.send_cv_batch(2, 4, [ord("i"), ord("n"), ord("e"), 0],
                           self.read_request(function_block, 0))
        self.send_cv_batch(function_block, 0, [1, 4, 2, 0],
                           self.read_request(function_block, 4))
        self.send_cv_batch(function_block, 4, [len(function_symbols), 1, 0, 0],
                           self.read_request(function_block + 1, 0))
        if before_finish:
            before_finish()
        for i, symbol in enumerate(function_symbols):
            if i + 1 < len(function_symbols):
                next_request = self.read_request(function_block + 2 + i, 0)
            else:
                next_request = self.read_request(176, 0) if full_blocks else None
            self.send_cv_batch(function_block + 1 + i, 0, [0x10, *symbol], next_request)
        if full_blocks:
            for cv, block_type, next_cv in ((176, 5, 312), (312, 7, 300),
                                            (300, last_block_type, None)):
                self.send_cv_batch(cv, 0, [1, block_type, 1, 0], self.read_request(cv, 4))
                self.send_cv_batch(cv, 4, [1, 1, 0, 0],
                                   self.read_request(next_cv, 0) if next_cv is not None else None)
        return discovery, verify, verify_response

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

    def test_new_decoder_is_bound_read_and_persisted(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        os.chmod(path, 0o640)
        with open(path) as fp:
            original = fp.read()
        original_inode = os.stat(path).st_ino
        self.start_gateway()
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

    def test_cs2_symbol_table_preserves_legacy_momentary_icon(self):
        self.start_gateway(args=("-F", "cs2"))
        self.import_decoder()
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn("..typ=187", fp.read())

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
        self.start_gateway()
        self.import_decoder(function_symbols=symbols)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            new_loco = fp.read().split("lokomotive\n")[-1]
        functions = new_loco.split(" .funktionen\n")[1:]
        actual = []
        for function in functions:
            types = [line for line in function.splitlines() if line.startswith(" ..typ=")]
            actual.append(int(types[0].split("=")[1]) if types else 0)
        self.assertEqual(actual, expected)

    def test_explicit_cs3_symbol_table_and_unrepresentable_icon(self):
        self.start_gateway(args=("-F", "cs3"))
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path) as fp:
            original = fp.read()
        self.import_decoder(function_symbol=(0x07, 0x07, 0x12))
        time.sleep(0.2)
        with open(path) as fp:
            self.assertEqual(fp.read(), original)
        self.assertTrue(self.gw.alive())

    def test_cs3_icon_below_limit_preserves_momentary_bit(self):
        self.start_gateway(args=("-F", "cs3"))
        self.import_decoder(function_symbol=(0x84, 0x04, 0x02))
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn("..typ=254", fp.read())

    def test_cs3_icon_above_byte_range_is_not_truncated(self):
        self.start_gateway()
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path) as fp:
            original = fp.read()
        self.import_decoder(function_symbol=(0x00, 0x30, 0x00))
        time.sleep(0.2)
        with open(path) as fp:
            self.assertEqual(fp.read(), original)

    def test_invalid_symbol_table_option(self):
        for args in (("-F", "other"), ("-F",)):
            with self.subTest(args=args):
                result = subprocess.run([os.path.join(native_support.BUILD, "can2lan"), *args],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"-F", result.stderr)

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


