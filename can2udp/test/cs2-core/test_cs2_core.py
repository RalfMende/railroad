"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

class TestCrcCcitt(unittest.TestCase):
    """CRC model sanity checks (spec: poly 0x1021, seed 0xFFFF)."""

    def test_standard_check_value(self):
        # CRC-16/CCITT-FALSE check value for "123456789"
        self.assertEqual(crc_ccitt(b"123456789"), 0x29B1)

    def test_empty_input_returns_seed(self):
        self.assertEqual(crc_ccitt(b""), 0xFFFF)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeCoreStart(LibTestCase):
    def test_identity_is_used_for_ping_and_mfx_frames(self):
        can, peer = socket.socketpair()
        self.addCleanup(can.close)
        self.addCleanup(peer.close)
        self.assertEqual(native_support.LIB.test_core_identity_frames(
            0x12345678, can.fileno()), 0)
        expected = b"".join(bytes.fromhex(frame) for frame in (
            "0036234c000000000000000000",
            "0030234c000000000000000000",
            "0031234c08123456780206ffff",
            "0004234c068765432100010000",
        ))
        self.assertEqual(recv_exact(peer, len(expected)), expected)

    def test_start_frame_is_sent_only_to_can(self):
        can, peer = socket.socketpair()
        self.addCleanup(can.close)
        self.addCleanup(peer.close)
        self.assertEqual(native_support.LIB.test_core_send_start_frames(
            can.fileno(), 5), 0)
        self.assertEqual(recv_exact(peer, 13), bytes.fromhex("00004b0f060000000008050000"))

    def test_start_frame_reports_can_failure(self):
        with quiet_stderr():
            self.assertEqual(native_support.LIB.test_core_send_start_frames(-1, 0), -1)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeTrackProtocols(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-protocols-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)

    def test_protocol_selection_on_can_and_udp(self):
        cases = [
            ((), 7), (("-t", "0"), 7), (("-p", ""), 7), (("-p", "mm2"), 1),
            (("-p", "MFX"), 2), (("-p", "dcc"), 4),
            (("-p", "mm2,mfx"), 3), (("-p", "mfx,mm2"), 3),
            (("-p", "mm2,dcc"), 5), (("-p", "dcc,mm2"), 5),
            (("-p", "mfx,dcc"), 6), (("-p", "dcc,mfx"), 6),
            (("-p", "mm2,mfx,dcc"), 7), (("-p", "dcc,mfx,mm2"), 7),
            (("-p", "mfx", "-p", ""), 7),
        ]
        for args, mask in cases:
            with self.subTest(args=args):
                frame = bytearray(M_GLEISBOX_ALL_PROTO_ENABLE)
                frame[10] = mask
                gw = Gateway(self, args=args, config_dir=self.dir, start_frame=bytes(frame))
                self.assertEqual(gw.bus_recv(), frame_to_can(bytes(frame)))
                gw.stop()

    def test_invalid_lists_fail_before_startup(self):
        binary = os.path.join(native_support.BUILD, "can2lan")
        for value in ("unknown", "mm2,", ",mfx", "mm2,,dcc", "mm2,mfx2"):
            with self.subTest(value=value):
                result = subprocess.run([binary, "-p", value], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("invalid -p track protocols", result.stderr)
        result = subprocess.run([binary, "-p"], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)

    def test_slave_ignores_protocol_selection(self):
        gw = Gateway(self, args=("-s", "-p", "mm2"), config_dir=self.dir)
        self.assertIsNone(gw.bus_recv(0.3))
        self.assertIsNone(gw.udp_recv(0.2))
        self.assertIn("warning: -p has no effect in slave mode", gw.output())


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeGatewaySlave(unittest.TestCase):
    """The core in slave mode forwards pings without answering them."""

    def setUp(self):
        self.gw = Gateway(self, args=("-s",))
        # Slave mode does not send the 60113 start sequence.
        self.assertIsNone(self.gw.bus_recv(0.3), "slave must not send the 60113 start sequence")

    def test_slave_does_not_answer_can_ms2_version_request(self):
        client = self.gw.connect()
        request = bytes.fromhex("0040bf0b08") + b"langver\0"
        self.gw.bus_send(0x0040bf0b, b"langver\0")
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_slave_sends_no_periodic_ping(self):
        self.assertIsNone(self.gw.bus_recv(PING_TIME + 1.0),
                          "slave must not send the periodic CAN member ping")
        self.assertIsNone(self.gw.udp_recv(0.2), "slave must not broadcast the bootloader frame")

    def test_slave_ignores_ping_request_with_data(self):
        request = bytes.fromhex("00304711010100000000000000")
        self.gw.bus_send(0x00304711, b"\x01")
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_slave_udp_ping_answer_is_forwarded_unchanged(self):
        answer = bytes.fromhex("0031634a08010203040402eeee")
        self.gw.udp_send(answer)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(answer))
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("00304b0f000000000000000000"))
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0031634a08000000000402fff0"))
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0031634b080000000003440000"))

    def test_slave_does_not_answer_udp_config_requests(self):
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_slave_ping_reply_does_not_start_config_copy_without_option(self):
        client = self.gw.connect()
        client.sendall(M_MASTER_PING_ANSWER)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_MASTER_PING_ANSWER))
        fake_member = bytes.fromhex("0031634a08000000000402fff0")
        fake_gfp = bytes.fromhex("0031634b080000000003440000")
        self.assertEqual(self.gw.bus_recv_packet(), fake_member)
        self.assertEqual(self.gw.bus_recv_packet(), fake_gfp)
        self.assertEqual(self.gw.udp_recv(), fake_member)
        self.assertEqual(self.gw.udp_recv(), fake_gfp)
        self.assertEqual(recv_exact(client, 26), fake_member + fake_gfp)
        request = bytes.fromhex("0040af7e08") + b"loks\0\0\0\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_slave_does_not_answer_tcp_config_requests(self):
        client = self.gw.connect()
        requests = [
            bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0",
            bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"lokinfo\0",
            bytes([0x00, 0x40, 0xAF, 0x7E, 0x08]) + b"1234\0\0\0\0",
        ]
        client.sendall(b"".join(requests))
        self.assertEqual([self.gw.bus_recv() for _ in requests], [frame_to_can(r) for r in requests])
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_slave_forwards_can_ping_without_answer(self):
        client = self.gw.connect()
        self.gw.bus_send(0x00304711, b"", dlc=0)
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_slave_forwards_udp_ping_without_answer(self):
        client = self.gw.connect()
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_slave_forwards_tcp_ping_without_answer(self):
        client = self.gw.connect()
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        client.sendall(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeMS2LocoSync(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-ms2-sync-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)
        self.path = os.path.join(self.dir, "lokomotive.cs2")
        self.original = (b"[lokomotive]\nversion\n .major=0\n .minor=3\n"
                         b"lokomotive\n .name=Existing\n .uid=0x4001\n .typ=dcc\n"
                         b"lokomotive\n .name=Other\n .uid=0x4003\n .typ=dcc\n")
        with open(self.path, "wb") as file:
            file.write(self.original)
        self.gw = Gateway(self, args=("-s",), config_dir=self.dir)

    def start_ms2(self, major):
        self.gw.bus_send(0x0031634d, bytes([1, 2, 3, 4, major, 55, 0, 0x30]))
        self.assertEqual(self.gw.bus_recv_packet(), bytes.fromhex("0031634a08000000000402fff0"))
        self.assertEqual(self.gw.bus_recv_packet(), bytes.fromhex("0031634b080000000003440000"))

    def stream(self, text, canid=0x0042634d, dlc=7, corrupt=False, padded_lines=True):
        payload = (b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                            for line in text.splitlines(keepends=True))
                   if padded_lines else text)
        wire = payload.ljust((len(payload) + 7) // 8 * 8, b"\0")
        checksum = crc_ccitt(wire) ^ int(corrupt)
        self.gw.bus_send(canid, len(payload).to_bytes(4, "big") + checksum.to_bytes(2, "big")
                         + (b"\0" if dlc == 7 else b""), dlc=dlc)
        for i in range(0, len(wire), 8):
            self.gw.bus_send(canid, wire[i:i + 8], dlc=8)

    def passive_cv(self, cv, index, values, sid=1):
        loc_id = (0x4000 + sid).to_bytes(4, "big")
        encoded = ((index << 10) | cv).to_bytes(2, "big")
        self.gw.bus_send(0x000ebf0b, loc_id + encoded + bytes([len(values)]), dlc=7)
        for offset, value in enumerate(values):
            encoded = (((index + offset) << 10) | cv).to_bytes(2, "big")
            self.gw.bus_send(0x000f434d, loc_id + encoded + bytes([value]), dlc=7)

    def fail_passive_read(self, sid):
        loc_id = (0x4000 + sid).to_bytes(4, "big")
        self.gw.bus_send(0x000ebf0b, loc_id + b"\0\0\1", dlc=7)
        self.gw.bus_send(0x000f434d, loc_id + b"\0\0", dlc=6)

    def passive_decoder(self, sid=1):
        self.passive_cv(0, 0, [1, 1], sid)
        self.passive_cv(3, 0, [0x18, ord("B")], sid)
        self.passive_cv(4, 0, [0x17, 3], sid)
        self.passive_cv(4, 2, [5, 16, 44, 49, 78, 84, 90, 0], sid)
        for cv, block_type in ((12, 2), (20, 3), (64, 4), (176, 5),
                               (196, 6), (312, 7), (336, 9), (360, 13)):
            self.passive_cv(cv, 0, [1, block_type], sid)
        self.passive_cv(178, 0, [0x13, 20, 20], sid)
        self.passive_cv(179, 0, [0x17, 4, 180], sid)
        self.passive_cv(3, 1, b"BR 120 TeunHocks", sid)
        for n in range(32):
            symbol = (3, 3, 0) if n == 0 else (11, 11, 0) if n == 3 else (0, 0, 0)
            self.passive_cv(65 + n, 1, symbol, sid)

    def test_passive_mfx_capture_sid_collision_then_second_bind(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980001"), dlc=6)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.passive_decoder()
        self.assertIsNone(self.gw.bus_recv(0.2))
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), self.original)
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980006"), dlc=6)
        self.stream(b"[lokliste]\n .idx=0\n .name=BR 120 TeunHocks\n"
                    b" .uid=0x4006\n .mfxuid=0x73f6de98\n")
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .uid=0x4006\n" in data:
                break
            time.sleep(0.01)
        self.assertEqual(data.count(b" .mfxuid=0x73f6de98\n"), 1)
        self.assertIn(b" .adresse=0x6\n .sid=0x6\n", data)
        self.assertIn(b" .blocks=0 0 12 20 64 176 196 312 0 336 0 0 0 360 0 0\n", data)
        self.assertIn(b" .funktionen\n ..nr=0\n ..typ=2\n", data)
        self.assertIn(b" .av=20\n .bv=20\n .vmin=4\n .vmax=180\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))

    def test_passive_mfx_capture_needs_only_one_bind(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980006"), dlc=6)
        self.passive_decoder(sid=6)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .mfxuid=0x73f6de98\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .name=BR 120 TeunHocks\n", data)
        self.assertIn(b" .uid=0x4006\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))
        self.passive_cv(180, 0, [0x18, 120, 0], sid=6)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .tachomax=120\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .tachomax=120\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))

    def test_passive_mfx_capture_preserves_existing_fields(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4001\n"
                    b" .typ=mfx\n .mfxuid=0x73f6de98\n .icon=retained\n"
                    b" .future=retained\n .blocks=0 0 12 16 64 176 124 312 0\n"
                    b" .fkt\n ..nr=0\n ..typ=5\n"
                    b" ..dauer=-1\n ..future=retained\n"
                    b" .mfxAdr\n ..addr=1\n ..numfunc=0\n ..xcel=1\n ..speedtable=1\n"
                    b" ..volume=5\n ..func=1\n ..future=retained\n")
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980001"), dlc=6)
        self.passive_decoder()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .blocks=0 0 12 20 64" in data:
                break
            time.sleep(0.01)
        self.assertEqual(data.count(b" .mfxuid=0x73f6de98\n"), 1)
        self.assertIn(b" .name=Existing\n", data)
        self.assertIn(b" .icon=retained\n .future=retained\n", data)
        self.assertIn(b" ..nr=0\n ..typ=2\n ..dauer=0\n ..future=retained\n", data)
        self.assertIn(b" .mfxAdr\n ..addr=324\n ..numfunc=16\n ..xcel=178\n ..speedtable=179\n"
                      b" ..volume=0\n ..func=65\n ..future=retained\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4001\n"
                    b" .typ=mfx\n .mfxuid=0x73f6de98\n .av=30\n"
                    b" .blocks=0 0 12 16 64 176 124 312 0\n")
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .av=30\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .av=30\n", data)
        self.assertIn(b" .blocks=0 0 12 20 64 176 196 312 0 336 0 0 0 360 0 0\n", data)
        self.assertEqual(data.count(b" .blocks="), 1)
        self.assertIn(b" .icon=retained\n", data)
        self.assertIn(b" ..nr=0\n ..typ=2\n ..dauer=0\n", data)

    def test_failed_passive_read_does_not_request_lokinfo(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980001"), dlc=6)
        self.gw.bus_send(0x000ebf0b, bytes.fromhex("00004001000001"), dlc=7)
        self.gw.bus_send(0x000f434d, bytes.fromhex("000040010000"), dlc=6)
        self.assertIsNone(self.gw.bus_recv(0.3))
        self.stream(b"[lokliste]\n .idx=0\n .name=New\n .mfxuid=0x73f6de98\n")
        self.assertIsNone(self.gw.bus_recv(0.3))
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), self.original)

    def test_failed_capture_during_list_does_not_request_lokinfo(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        text = b"[lokliste]\n .idx=0\n .name=New\n .uid=0x4006\n .mfxuid=0x73f6de98\n"
        wire = text.ljust((len(text) + 7) // 8 * 8, b"\0")
        self.gw.bus_send(0x0042634d, len(text).to_bytes(4, "big")
                         + crc_ccitt(wire).to_bytes(2, "big") + b"\0", dlc=7)
        self.gw.bus_send(0x0042634d, wire[:8], dlc=8)
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980006"), dlc=6)
        self.fail_passive_read(6)
        for i in range(8, len(wire), 8):
            self.gw.bus_send(0x0042634d, wire[i:i + 8], dlc=8)
        self.assertIsNone(self.gw.bus_recv(0.3))
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), self.original)

    def test_modern_ms2_imports_and_replaces_by_name_even_after_stop(self):
        self.gw.bus_send(0x00000300, b"\0\0\0\0\0", dlc=5)
        self.start_ms2(5)
        self.assertEqual(self.gw.bus_recv_packet(), bytes.fromhex("00404b0f08") + b"lokliste")
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n .idx=1\n .name=New\n")
        expected = [bytes.fromhex("00404b0f08") + value for value in
                    (b"lokinfo\0", b"Existing", bytes(8))]
        self.assertEqual([self.gw.bus_recv_packet() for _ in expected], expected)
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n")
        expected = [bytes.fromhex("00404b0f08") + value for value in
                    (b"lokinfo\0", b"New\0\0\0\0\0", bytes(8))]
        self.assertEqual([self.gw.bus_recv_packet() for _ in expected], expected)
        self.stream(b"[lokomotive]\nlok\n .name=New\n .uid=0x4004\n .typ=dcc\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .name=New\n" in data:
                break
            time.sleep(0.01)
        self.assertEqual(data.count(b" .name=Existing\n"), 1)
        self.assertIn(b" .uid=0x4002\n", data)
        self.assertIn(b" .name=Other\n .uid=0x4003\n", data)
        self.assertIn(b" .name=New\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))

    def test_corrupt_lokinfo_does_not_replace_existing_file(self):
        self.start_ms2(5)
        self.assertEqual(self.gw.bus_recv_packet(), bytes.fromhex("00404b0f08") + b"lokliste")
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n",
                    corrupt=True)
        time.sleep(0.2)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), self.original)

    def test_legacy_ms2_queries_names_then_info(self):
        self.start_ms2(2)
        request = bytes.fromhex("00404b0f08")
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(2)],
                         [request + b"loknamen", request + b"0 0\0\0\0\0\0"])
        self.stream(b"[lokomotive]\nnumloks\n .wert=1\n", canid=0x00424b0f, dlc=6)
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(2)],
                         [request + b"loknamen", request + b"0 1\0\0\0\0\0"])
        self.stream(b"[lokomotive]\nlok\n .nr=0\n .name=Existing\nnumloks\n .wert=1\n",
                    canid=0x00424b0f, dlc=6)
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(3)],
                         [request + b"lokinfo\0", request + b"Existing", request + bytes(8)])
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n",
                    canid=0x00424b0f, dlc=6)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .uid=0x4002\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .uid=0x4002\n", data)
        self.assertIn(b" .name=Other\n", data)

    def test_unsolicited_lokinfo_updates_config_but_speed_does_not(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n"
                    b" .dv=3\n .fkt\n ..nr=0\n ..typ=1\n .mfxAdr\n ..target=2\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .uid=0x4002\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .dv=3\n", data)
        self.assertIn(b" .funktionen\n ..nr=0\n ..typ=1\n", data)
        self.assertIn(b" .mfxAdr\n ..target=2\n", data)
        self.gw.bus_send(0x0009634d, bytes.fromhex("000040020064"), dlc=6)
        time.sleep(0.2)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), data)

    def test_mismatched_loco_response_does_not_replace_other_loco(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Other\n .uid=0x4444\n .typ=dcc\n")
        time.sleep(0.2)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), self.original)

    def test_unpadded_text_and_hash_zero_are_accepted(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n",
                    canid=0x00420000, padded_lines=False)
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n",
                    canid=0x00420000, padded_lines=False)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .uid=0x4002\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .uid=0x4002\n", data)

    def test_duplicate_existing_names_are_not_overwritten(self):
        with open(self.path, "ab") as file:
            file.write(b"lokomotive\n .name=Existing\n .uid=0x4005\n .typ=dcc\n")
        # The core uses its startup snapshot; restart it to include the duplicate.
        self.gw.stop()
        self.gw = Gateway(self, args=("-s",), config_dir=self.dir)
        with open(self.path, "rb") as file:
            original = file.read()
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4444\n .typ=dcc\n")
        time.sleep(0.2)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), original)

    def test_unrelated_section_after_loco_is_preserved(self):
        with open(self.path, "ab") as file:
            file.write(b"future-section\n .value=keep\n")
        self.gw.stop()
        self.gw = Gateway(self, args=("-s",), config_dir=self.dir)
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=Other\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Other\n .uid=0x4444\n .typ=dcc\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .uid=0x4444\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .uid=0x4444\n", data)
        self.assertIn(b"future-section\n .value=keep\n", data)

    def test_overlapping_stream_skips_current_loco(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n .idx=1\n .name=New\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        header = (48).to_bytes(4, "big") + bytes(3)
        self.gw.bus_send(0x0042634d, header, dlc=7)
        self.gw.bus_send(0x0042634d, b"[lokomot", dlc=8)
        self.gw.bus_send(0x0042634d, header, dlc=7)
        request = bytes.fromhex("00404b0f08")
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(3)],
                         [request + b"lokinfo\0", request + b"New\0\0\0\0\0", request + bytes(8)])
        self.stream(b"[lokomotive]\nlok\n .name=New\n .uid=0x4004\n .typ=dcc\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .name=New\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .name=Existing\n .uid=0x4001\n", data)
        self.assertIn(b" .name=New\n", data)

    def test_unsolicited_loco_list_requests_all_loco_configs(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n"
                    b" .idx=1\n .name=BR 120 TeunHocks\n .uid=0x4006\n"
                    b" .mfxuid=0x73f6de98\n")
        request = bytes.fromhex("00404b0f08")
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(3)],
                         [request + b"lokinfo\0", request + b"Existing", request + bytes(8)])
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n")
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(3)],
                         [request + b"lokinfo\0", request + b"BR 120 T", request + b"eunHocks"])
        self.stream(b"[lokomotive]\nlok\n .name=BR 120 TeunHocks\n .uid=0x4006\n"
                    b" .mfxuid=0x73f6de98\n .typ=mfx\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .mfxuid=0x73f6de98\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .uid=0x4002\n", data)
        self.assertIn(b" .name=Other\n .uid=0x4003\n", data)
        self.assertIn(b" .name=BR 120 TeunHocks\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))

    def test_unsolicited_list_during_lokinfo_is_not_lost(self):
        self.start_ms2(5)
        request = bytes.fromhex("00404b0f08")
        self.assertEqual(self.gw.bus_recv_packet(), request + b"lokliste")
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n .idx=0\n .name=New\n")
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n")
        self.assertEqual(self.gw.bus_recv_packet(), request + b"lokliste")
        self.stream(b"[lokliste]\n .idx=0\n .name=New\n")
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(3)],
                         [request + b"lokinfo\0", request + b"New\0\0\0\0\0", request + bytes(8)])
        self.stream(b"[lokomotive]\nlok\n .name=New\n .uid=0x4006\n .typ=mfx\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .name=New\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .uid=0x4002\n", data)
        self.assertIn(b" .name=New\n", data)

    def test_recorded_ms2_list_and_interleaved_bind(self):
        self.gw.bus_send(0x0031bf0b, bytes.fromhex("4d559ade05060033"))
        for _ in range(2):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        request = bytes.fromhex("00404b0f08")
        self.assertEqual(self.gw.bus_recv_packet(), request + b"lokliste")
        self.stream(b"[lokliste]\n", canid=0x0042bf0b)
        self.assertIsNone(self.gw.bus_recv(0.2))
        payload = (
            b"[loklist" b"e]\n     " b" .dv=117" b"0\n      "
            b" .idx=0\n" b" .llinde" b"x=0\n    " b" .name=2"
            b"60 417-1" b" DB\n    " b" .crc=90" b"\n       "
            b" .uid=0x" b"4005\n   " b" .mfxuid" b"=0x73f48"
            b"65b\n    " b" .idx=1\n" b" .llinde" b"x=1\n    "
            b" .name=B" b"R 120 Te" b"unHocks\n" b" .crc=25"
            b"2\n      " b" .uid=0x" b"4006\n   " b" .mfxuid"
            b"=0x73f6d" b"e98\n    "
        )
        self.assertEqual(len(payload), 240)
        self.assertEqual(crc_ccitt(payload), 0x9af4)
        self.gw.bus_send(0x0042bf0b, bytes.fromhex("000000f09af43c"), dlc=7)
        for i in range(0, 23 * 8, 8):
            self.gw.bus_send(0x0042bf0b, payload[i:i + 8], dlc=8)
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980006"), dlc=6)
        self.fail_passive_read(6)
        for i in range(23 * 8, len(payload), 8):
            self.gw.bus_send(0x0042bf0b, payload[i:i + 8], dlc=8)
        self.assertEqual([self.gw.bus_recv_packet() for _ in range(3)],
                         [request + b"lokinfo\0", request + b"260 417-", request + b"1 DB\0\0\0\0"])
        self.stream(b"[lokomotive]\nlok\n .name=260 417-1 DB\n .uid=0x4005\n"
                    b" .mfxuid=0x73f4865b\n .typ=mfx\n", canid=0x0042bf0b)
        self.assertIsNone(self.gw.bus_recv(0.3))
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .mfxuid=0x73f4865b\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .name=260 417-1 DB\n", data)
        self.assertNotIn(b" .name=BR 120 TeunHocks\n", data)
        self.assertIn(b" .name=Other\n .uid=0x4003\n", data)
        self.assertIsNone(self.gw.bus_recv(0.3))

    def test_corrupt_unsolicited_list_does_not_trigger_queries(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.stream(b"[lokliste]\n .idx=0\n .name=New\n", corrupt=True)
        self.assertIsNone(self.gw.bus_recv(0.3))
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), self.original)

    def test_only_valid_bind_responses_schedule_a_refresh(self):
        self.start_ms2(5)
        self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokliste]\n")
        self.gw.bus_send(0x0004434d, bytes.fromhex("73f6de980006"), dlc=6)
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de9800"), dlc=5)
        self.gw.bus_send(0x0005434d, bytes.fromhex("73f6de980000"), dlc=6)
        self.assertIsNone(self.gw.bus_recv(0.3))

    def test_zero_mfx_uid_does_not_block_unrelated_loco(self):
        self.start_ms2(5)
        request = bytes.fromhex("00404b0f08")
        self.assertEqual(self.gw.bus_recv_packet(), request + b"lokliste")
        self.stream(b"[lokliste]\n")
        self.gw.bus_send(0x0005434d, bytes.fromhex("000000000006"), dlc=6)
        self.assertIsNone(self.gw.bus_recv(0.3))
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        for _ in range(3):
            self.assertIsNotNone(self.gw.bus_recv_packet())
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with open(self.path, "rb") as file:
                data = file.read()
            if b" .uid=0x4002\n" in data:
                break
            time.sleep(0.01)
        self.assertIn(b" .uid=0x4002\n", data)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeMS2LocoState(LibTestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-ms2-state-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)
        self.path = os.path.join(self.dir, "lokomotive.cs2")
        with open(self.path, "w") as file:
            file.write("[lokomotive]\nlokomotive\n .name=Existing\n .uid=0x4001\n"
                       " .typ=dcc\n .icon=old\n")
        self.core = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(self.core)
        self.addCleanup(native_support.LIB.test_loco_destroy, self.core)

    def handle(self, frame):
        native_support.LIB.test_loco_handle_can(self.core, frame)

    def stream(self, text, canid=0x0042634d):
        wire = text.ljust((len(text) + 7) // 8 * 8, b"\0")
        header = canid.to_bytes(4, "big")
        self.handle(header + b"\x07" + len(text).to_bytes(4, "big")
                    + crc_ccitt(wire).to_bytes(2, "big") + b"\0\0")
        for i in range(0, len(wire), 8):
            self.handle(header + b"\x08" + wire[i:i + 8])

    def start_info(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        native_support.LIB.test_loco_service(self.core)

    def passive_cv(self, cv, index, values, sid=6):
        loc_id = (0x4000 + sid).to_bytes(4, "big")
        encoded = ((index << 10) | cv).to_bytes(2, "big")
        self.handle(bytes.fromhex("000ebf0b07") + loc_id + encoded + bytes([len(values)]) + b"\0")
        for offset, value in enumerate(values):
            encoded = (((index + offset) << 10) | cv).to_bytes(2, "big")
            self.handle(bytes.fromhex("000f434d07") + loc_id + encoded + bytes([value]) + b"\0")

    def capture_engine(self, first_symbol=(3, 3, 0)):
        self.handle(bytes.fromhex("0005434d0673f6de9800060000"))
        self.passive_cv(3, 0, [0x18])
        self.passive_cv(3, 1, b"Engine\0")
        self.passive_cv(4, 0, [0x17, 16, 44, 78, 0, 0, 0, 0, 0, 0])
        for cv, block_type in ((64, 4), (176, 5), (312, 7)):
            self.passive_cv(cv, 0, [1, block_type])
        for n in range(32):
            self.passive_cv(65 + n, 1, first_symbol if n == 0 else (0, 0, 0))

    def test_passive_mfx_capture_updates_live_state_without_status_writes(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.capture_engine()
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        self.assertEqual(native_support.LIB.test_loco_name(self.core, 1), b"Engine")
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 1), 0x4006)
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 2)
        self.assertEqual(native_support.LIB.test_loco_mfx_block(self.core, 1, 4), 64)
        with open(self.path, "rb") as file:
            saved = file.read()
        self.handle(bytes.fromhex("0009634d060000400600640000"))
        self.assertEqual(native_support.LIB.test_loco_velocity(self.core, 1), 100)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), saved)

    def test_passive_mfx_blocks_follow_decoder_table_and_header_types(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.handle(bytes.fromhex("0005434d0673f6de9800060000"))
        self.passive_cv(3, 0, b"\x18Engine\0")
        self.passive_cv(4, 0, [0x17, 150, 10, 100, 48, 0])
        for cv, block_type in ((600, 3), (40, 4), (400, 7), (192, 5)):
            self.passive_cv(cv, 0, [1, block_type])
        for n in range(32):
            self.passive_cv(41 + n, 1, (0, 0, 0))

        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .blocks=0 0 0 600 40 192 0 400 0 0 0 0 0 0 0 0\n", data)
        for block_type, start in ((3, 600), (4, 40), (5, 192), (7, 400), (8, 0)):
            self.assertEqual(native_support.LIB.test_loco_mfx_block(self.core, 1, block_type),
                             start)

    def test_inflight_lokinfo_does_not_replace_passive_capture(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n .idx=0\n .name=Engine\n")
        native_support.LIB.test_loco_service(self.core)
        self.capture_engine()
        with open(self.path, "rb") as file:
            captured = file.read()
        text = (b"[lokomotive]\nlok\n .name=Engine\n .uid=0x4006\n"
                b" .typ=mfx\n .mfxuid=0x73f6de98\n .fkt\n ..typ=5\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 2)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), captured)

    def test_later_lokinfo_preserves_decoder_function_and_momentary_flag(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.capture_engine(first_symbol=(0x83, 3, 0))
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 130)
        text = (b"[lokomotive]\nlok\n .name=Engine\n .uid=0x4006\n"
                b" .typ=mfx\n .mfxuid=0x73f6de98\n .av=30\n"
                b" .fkt\n ..nr=0\n ..typ=5\n ..dauer=0\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 130)
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .av=30\n", data)
        self.assertIn(b" ..nr=0\n ..typ=130\n ..dauer=-1\n", data)
        text = (b"[lokomotive]\r\nlok\r\n .name=Engine\r\n .uid=0x4006\r\n"
                b" .av=40\r\n .fkt\r\n ..nr=0\r\n ..typ=5\r\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 130)
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .av=40\n", data)
        self.assertIn(b" .mfxuid=0x73f6de98\n", data)
        self.assertIn(b" ..nr=0\n ..typ=130\n ..dauer=-1\n", data)

    def test_list_refresh_after_capture_expires_does_not_replace_functions(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.capture_engine(first_symbol=(7, 7, 5))
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 25)
        self.assertEqual(native_support.LIB.test_loco_expire_capture(self.core), 0)
        self.stream(b"[lokliste]\n .idx=0\n .name=Engine\n"
                    b" .uid=0x4006\n .mfxuid=0x73f6de98\n")
        native_support.LIB.test_loco_service(self.core)
        text = (b"[lokomotive]\nlok\n .name=Engine\n .uid=0x4006\n"
                b" .typ=mfx\n .mfxuid=0x73f6de98\n"
                b" .fkt\n ..nr=0\n ..typ=5\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 1, 0), 25)
        with open(self.path, "rb") as file:
            self.assertIn(b" ..nr=0\n ..typ=25\n ..dauer=0\n", file.read())

    def test_observed_ms2_delete_removes_only_the_selected_loco(self):
        self.handle(bytes.fromhex("0031bf0b084d559ade05060033"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n", canid=0x0042bf0b)
        self.capture_engine()
        listed = (b"[lokliste]\n .idx=0\n .name=Engine\n"
                  b" .uid=0x4006\n .mfxuid=0x73f6de98\n")
        self.stream(listed, canid=0x0042bf0b)
        self.handle(bytes.fromhex("0006bf0b060000000000060000"))
        self.handle(bytes.fromhex("0000bf0b050000400604000000"))
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n .uid=0x4001\n",
                    canid=0x0042bf0b)
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 1)
        self.assertEqual(native_support.LIB.test_loco_name(self.core, 0), b"Existing")
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .name=Existing\n", data)
        self.assertNotIn(b" .name=Engine\n", data)
        restarted = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(restarted)
        try:
            self.assertEqual(native_support.LIB.test_loco_count(restarted), 1)
            self.assertEqual(native_support.LIB.test_loco_name(restarted, 0), b"Existing")
        finally:
            native_support.LIB.test_loco_destroy(restarted)

    def test_ms2_list_absence_or_cycle_stop_alone_does_not_delete(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.capture_engine()
        listed = (b"[lokliste]\n .idx=0\n .name=Engine\n"
                  b" .uid=0x4006\n .mfxuid=0x73f6de98\n")
        self.handle(bytes.fromhex("0006634d060000000000060000"))
        self.handle(bytes.fromhex("0000634d050000400604000000"))
        self.stream(b"[lokliste]\n")
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        self.stream(listed)
        self.handle(bytes.fromhex("0000634d050000400604000000"))
        self.stream(b"[lokliste]\n")
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        self.stream(listed)
        self.handle(bytes.fromhex("0006634d060000000000060000"))
        self.handle(bytes.fromhex("0000634d050000400604000000"))
        self.stream(b"[lokliste]\n .idx=0\n .name=Engine\n .uid=0x4006\n")
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)

    def test_corrupt_list_does_not_confirm_ms2_delete(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.capture_engine()
        self.stream(b"[lokliste]\n .idx=0\n .name=Engine\n"
                    b" .uid=0x4006\n .mfxuid=0x73f6de98\n")
        self.handle(bytes.fromhex("0006634d060000000000060000"))
        self.handle(bytes.fromhex("0000634d050000400604000000"))
        text = b"[lokliste]\n"
        wire = text.ljust(16, b"\0")
        self.handle(bytes.fromhex("0042634d07") + len(text).to_bytes(4, "big")
                    + (crc_ccitt(wire) ^ 1).to_bytes(2, "big") + b"\0\0")
        self.handle(bytes.fromhex("0042634d08") + wire[:8])
        self.handle(bytes.fromhex("0042634d08") + wire[8:])
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        with open(self.path, "rb") as file:
            self.assertIn(b" .name=Engine\n", file.read())

    def test_later_ms2_rename_keeps_captured_loco_and_blocks(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.capture_engine()
        text = (b"[lokomotive]\nlok\n .name=Renamed\n .uid=0x4006\n"
                b" .typ=mfx\n .mfxuid=0x73f6de98\n .av=30\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        self.assertEqual(native_support.LIB.test_loco_name(self.core, 1), b"Renamed")
        self.assertEqual(native_support.LIB.test_loco_mfx_block(self.core, 1, 4), 64)
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertNotIn(b" .name=Engine\n", data)
        self.assertIn(b" .name=Renamed\n", data)
        self.assertIn(b" .blocks=0 0 0 0 64 176 0 312", data)

    def test_internal_state_changes_and_live_status_does_not_write_file(self):
        self.start_info()
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=mfx\n"
                    b" .icon=new\n .dv=3\n .fkt\n ..nr=0\n ..typ=1\n"
                    b" .mfxAdr\n ..target=2\n")
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4002)
        self.assertEqual(native_support.LIB.test_loco_config_matches(
            self.core, 0, 3, b"new", 1, 2), 1)
        with open(self.path, "rb") as file:
            saved = file.read()
        self.handle(bytes.fromhex("0009634d060000400200640000"))
        self.assertEqual(native_support.LIB.test_loco_velocity(self.core, 0), 100)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), saved)

    def test_external_change_does_not_change_live_state_or_file(self):
        self.start_info()
        with open(self.path, "ab") as file:
            file.write(b"# external edit\n")
        with open(self.path, "rb") as file:
            external = file.read()
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n")
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4001)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), external)

    def test_timeout_skips_one_loco_and_continues(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n .idx=1\n .name=New\n")
        native_support.LIB.test_loco_service(self.core)
        self.assertEqual(native_support.LIB.test_loco_expire_ms2(self.core), 0)
        self.stream(b"[lokomotive]\nlok\n .name=New\n .uid=0x4004\n .typ=dcc\n")
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4001)
        self.assertEqual(native_support.LIB.test_loco_name(self.core, 1), b"New")

    def test_incomplete_passive_mfx_capture_times_out_without_lokinfo(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        requests = native_support.LIB.test_loco_config_requests(self.core)
        self.handle(bytes.fromhex("0005434d0673f6de9800060000"))
        self.handle(bytes.fromhex("000ebf0b070000400600000200"))
        self.handle(bytes.fromhex("000f434d070000400600000100"))
        native_support.LIB.test_loco_service(self.core)
        self.assertEqual(native_support.LIB.test_loco_config_requests(self.core), requests)
        with open(self.path, "rb") as file:
            original = file.read()
        self.assertEqual(native_support.LIB.test_loco_expire_capture(self.core), 0)
        self.assertEqual(native_support.LIB.test_loco_config_requests(self.core), requests)
        with open(self.path, "rb") as file:
            self.assertEqual(file.read(), original)

    def test_unterminated_block_table_does_not_replace_loco(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.handle(bytes.fromhex("0005434d0673f6de9800060000"))
        self.passive_cv(3, 0, [0x18])
        self.passive_cv(3, 1, b"Engine\0")
        self.passive_cv(4, 0, [0x17, 3, 5, 16, 44, 49, 78, 84, 90, 91])
        for cv, block_type in ((12, 2), (20, 3), (64, 4), (176, 5),
                               (196, 6), (312, 7), (336, 9), (360, 13), (364, 14)):
            self.passive_cv(cv, 0, [1, block_type])
        for n in range(32):
            self.passive_cv(65 + n, 1, (3, 3, 0) if n == 0 else (0, 0, 0))
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 1)
        requests = native_support.LIB.test_loco_config_requests(self.core)
        self.assertEqual(native_support.LIB.test_loco_expire_capture(self.core), 0)
        self.assertEqual(native_support.LIB.test_loco_config_requests(self.core), requests)

    def test_unknown_passive_function_symbol_does_not_request_lokinfo(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        requests = native_support.LIB.test_loco_config_requests(self.core)
        self.capture_engine(first_symbol=(3, 0xfe, 0xfe))
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 1)
        native_support.LIB.test_loco_service(self.core)
        self.assertEqual(native_support.LIB.test_loco_config_requests(self.core), requests)

    def test_single_bind_imports_loco_into_state_and_file(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.handle(bytes.fromhex("0005434d0673f6de9800060000"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n .idx=0\n .name=New\n .mfxuid=0x73f6de98\n")
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokomotive]\nlok\n .name=New\n .uid=0x4006\n"
                    b" .mfxuid=0x73f6de98\n .typ=mfx\n")
        self.assertEqual(native_support.LIB.test_loco_count(self.core), 2)
        self.assertEqual(native_support.LIB.test_loco_name(self.core, 1), b"New")
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 1), 0x4006)
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .name=Existing\n", data)
        self.assertIn(b"lokomotive\n .name=New\n .adresse=0x6\n .sid=0x6\n"
                      b" .uid=0x4006\n .mfxuid=0x73f6de98\n", data)

    def test_lokinfo_without_decoder_type_is_not_rejected(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n .idx=0\n .name=Existing\n")
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n")
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4002)

    def test_unnumbered_ms2_functions_survive_import_and_reload(self):
        self.start_info()
        text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4005\n"
                b" .adresse=0x3c\n .typ=mfx\n .mfxuid=0x73f4865b\n"
                b" .fkt\n ..typ=1\n .fkt\n ..typ=5\n"
                b" .fkt2\n ..typ2=18\n .mfxAdr\n ..name3\n ..func=65\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .mfxAdr\n ..name=3\n ..func=65\n", data)
        self.assertIn(b" .adresse=0x5\n", data)
        self.assertIn(b" .sid=0x5\n", data)
        self.assertNotIn(b" .adresse=0x3c\n", data)

        def verify(core):
            fields = (ctypes.c_uint * 9)()
            native_support.LIB.test_loco_standard_fields(core, 0, fields)
            self.assertEqual(list(fields)[:3], [5, 5, 0x73f4865b])
            self.assertEqual([native_support.LIB.test_loco_function_type(core, 0, n)
                              for n in (0, 1, 16)], [1, 5, 18])
            self.assertEqual(native_support.LIB.test_loco_mfx_name_address(core, 0), 3)
            self.assertEqual(native_support.LIB.test_loco_mfx_block_count(core, 0), 0)

        verify(self.core)
        restarted = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(restarted)
        try:
            verify(restarted)
        finally:
            native_support.LIB.test_loco_destroy(restarted)

    def test_missing_address_and_function_numbers_are_written_to_loco_file(self):
        self.start_info()
        text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4005\n .typ=mfx\n"
                b" .mfxuid=0x73f4865b\n .fkt\n ..typ=1\n"
                b" .fkt\n ..typ=5\n ..nr=7\n"
                b" .fkt2\n ..typ2=18\n ..nr2=17\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertIn(b" .adresse=0x5\n", data)
        self.assertIn(b" .sid=0x5\n", data)
        self.assertIn(b" .funktionen\n ..nr=0\n ..typ=1\n", data)
        self.assertIn(b" .funktionen\n ..nr=7\n ..typ=5\n", data)
        self.assertIn(b" .funktionen_2\n ..nr=17\n ..typ=18\n", data)
        self.assertNotIn(b" ..nr2=", data)
        fields = (ctypes.c_uint * 9)()
        native_support.LIB.test_loco_standard_fields(self.core, 0, fields)
        self.assertEqual(list(fields)[:2], [5, 5])
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 0, 7), 5)
        self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 0, 17), 18)
        restarted = native_support.LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(restarted)
        try:
            native_support.LIB.test_loco_standard_fields(restarted, 0, fields)
            self.assertEqual(list(fields)[:2], [5, 5])
            self.assertEqual(native_support.LIB.test_loco_function_type(restarted, 0, 7), 5)
            self.assertEqual(native_support.LIB.test_loco_function_type(restarted, 0, 17), 18)
        finally:
            native_support.LIB.test_loco_destroy(restarted)

    def test_missing_address_uses_loc_id_only_for_matching_loco_protocol(self):
        self.start_info()
        fields = (ctypes.c_uint * 9)()
        cases = [
            (b"0x4006", b"mfx", None, b"0x6", 6),
            (b"0x7fff", b"mfx", None, b"0x3fff", 0x3fff),
            (b"0x03ff", b"mm2_prg", None, b"0x3ff", 0x3ff),
            (b"0x0bff", b"sx1", None, b"0x3ff", 0x3ff),
            (b"0xffff", b"dcc", None, b"0x3fff", 0x3fff),
            (b"0x4006", b"mfx", b"0", b"0x6", 6),
            (b"0x4006", b"mfx", b"60", b"0x6", 6),
            (b"0xc006", b"dcc", b"60", b"0x3c", 60),
            (b"0x4006", b"dcc", None, None, 0),
            (b"0x3001", b"mm2_prg", None, None, 0),
        ]
        for uid, kind, supplied, expected, value in cases:
            with self.subTest(uid=uid, kind=kind, supplied=supplied):
                text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=" + uid +
                        b"\n .typ=" + kind + b"\n")
                if supplied is not None:
                    text += b" .adresse=" + supplied + b"\n"
                self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                                     for line in text.splitlines(keepends=True)))
                with open(self.path, "rb") as file:
                    data = file.read()
                if expected is None:
                    self.assertNotIn(b" .adresse=", data)
                else:
                    self.assertIn(b" .adresse=" + expected + b"\n", data)
                native_support.LIB.test_loco_standard_fields(self.core, 0, fields)
                self.assertEqual(fields[0], value)

    def test_import_replaces_explicit_mfx_sid_once(self):
        self.start_info()
        text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4123\n"
                b" .adresse=0x3c\n .sid=0x9\n .typ=mfx\n"
                b" .future=keep\n .mfxAdr\n ..addr=2\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        with open(self.path, "rb") as file:
            data = file.read()
        self.assertEqual(data.count(b" .adresse="), 1)
        self.assertEqual(data.count(b" .sid="), 1)
        self.assertIn(b" .adresse=0x123\n", data)
        self.assertIn(b" .sid=0x123\n", data)
        self.assertIn(b" .future=keep\n .mfxAdr\n ..addr=2\n", data)
        fields = (ctypes.c_uint * 9)()
        native_support.LIB.test_loco_standard_fields(self.core, 0, fields)
        self.assertEqual(list(fields)[:2], [0x123, 0x123])

    def test_complete_unnumbered_ms2_function_list_is_saved(self):
        self.start_info()
        text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4006\n .typ=mfx\n"
                + b" .fkt\n ..typ=1\n" * 16
                + b" .fkt2\n ..typ2=2\n" * 16
                + b" .future=keep\n .prg\n ..adresse=100\n")
        self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                             for line in text.splitlines(keepends=True)))
        with open(self.path, "rb") as file:
            data = file.read()
        for number in range(32):
            section = b".funktionen" if number < 16 else b".funktionen_2"
            self.assertIn(b" " + section + b"\n ..nr=" + str(number).encode() + b"\n", data)
            self.assertEqual(native_support.LIB.test_loco_function_type(self.core, 0, number),
                             1 if number < 16 else 2)
        self.assertIn(b" .adresse=0x6\n", data)
        self.assertIn(b" .future=keep\n .prg\n ..adresse=100\n", data)

    def test_invalid_function_number_does_not_replace_loco(self):
        self.start_info()
        with open(self.path, "rb") as file:
            original = file.read()
        for sections in (
                b" .fkt\n ..nr=32\n ..typ=1\n",
                b" .fkt\n ..nr=1\n ..nr=2\n ..typ=1\n",
                b" .fkt\n ..nr=0\n .fkt\n ..nr=0\n",
                b" .fkt\n ..typ=1\n" * 17):
            with self.subTest(sections=sections):
                self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4005\n"
                            b" .typ=mfx\n" + sections)
                with open(self.path, "rb") as file:
                    self.assertEqual(file.read(), original)
                self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4001)

    def test_invalid_address_does_not_replace_loco(self):
        self.start_info()
        with open(self.path, "rb") as file:
            original = file.read()
        for address in (b"0x", b"4294967296", b"1\n .adresse=2"):
            with self.subTest(address=address):
                text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4005\n"
                        b" .typ=mfx\n .adresse=" + address + b"\n")
                self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                                     for line in text.splitlines(keepends=True)))
                with open(self.path, "rb") as file:
                    self.assertEqual(file.read(), original)
                self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4001)

    def test_invalid_uid_is_not_used_to_derive_address(self):
        self.start_info()
        with open(self.path, "rb") as file:
            original = file.read()
        for uid in (b"0x100004005", b"0x", b"0x4005\n .uid=0x4006"):
            with self.subTest(uid=uid):
                text = (b"[lokomotive]\nlok\n .name=Existing\n .uid=" + uid +
                        b"\n .typ=mfx\n")
                self.stream(b"".join(line.ljust((len(line) + 7) // 8 * 8, b" ")
                                     for line in text.splitlines(keepends=True)))
                with open(self.path, "rb") as file:
                    self.assertEqual(file.read(), original)
                self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4001)

    def test_incomplete_unsolicited_stream_times_out_and_recovers(self):
        self.handle(bytes.fromhex("0031634d080102030405370030"))
        native_support.LIB.test_loco_service(self.core)
        self.stream(b"[lokliste]\n")
        self.handle(bytes.fromhex("0042634d070000003000000000"))
        self.handle(bytes.fromhex("0042634d085b6c6f6b6f6d6f74"))
        self.assertEqual(native_support.LIB.test_loco_expire_ms2(self.core), 0)
        self.stream(b"[lokomotive]\nlok\n .name=Existing\n .uid=0x4002\n .typ=dcc\n")
        self.assertEqual(native_support.LIB.test_loco_uid(self.core, 0), 0x4002)


