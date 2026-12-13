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
    def test_config_ack_attempts_independent_routes(self):
        for tcp_request, failures, expected_calls, expected_sent in (
                (0, 0, 1, 1),
                (1, 0, 3, 3),
                (1, 1, 3, 2),
                (1, 2, 3, 1),
                (1, 3, 3, 0)):
            with self.subTest(tcp=tcp_request, failures=failures):
                calls = ctypes.c_int()
                sent = native_support.LIB.test_config_ack_routes(
                    tcp_request, failures, ctypes.byref(calls))
                self.assertEqual(calls.value, expected_calls)
                self.assertEqual(sent, expected_sent)

    def test_identity_is_used_for_ping_and_mfx_frames(self):
        pairs = [socket.socketpair() for _ in range(3)]
        for pair in pairs:
            for sock in pair:
                self.addCleanup(sock.close)
        self.assertEqual(native_support.LIB.test_core_identity_frames(
            0x12345678, *[pair[0].fileno() for pair in pairs]), 0)
        expected = b"".join(bytes.fromhex(frame) for frame in (
            "0036234c000000000000000000",
            "0030234c000000000000000000",
            "0031234c08123456780206ffff",
            "0004234c068765432100010000",
            "0031234c08123456780206ffff",
        ))
        for _, peer in pairs:
            self.assertEqual(recv_exact(peer, len(expected)), expected)

    def test_start_frame_sent_to_all_transports(self):
        pairs = [socket.socketpair() for _ in range(3)]
        for pair in pairs:
            for sock in pair:
                self.addCleanup(sock.close)
        self.assertEqual(native_support.LIB.test_core_send_start_frames(
            *[pair[0].fileno() for pair in pairs], 5), 0)
        for _, peer in pairs:
            self.assertEqual(recv_exact(peer, 13), bytes.fromhex("00004b0f060000000008050000"))

    def test_start_frame_reports_udp_failure_and_still_sends_tcp(self):
        can, can_peer = socket.socketpair()
        tcp, tcp_peer = socket.socketpair()
        for sock in (can, can_peer, tcp, tcp_peer):
            self.addCleanup(sock.close)
        with quiet_stderr():
            self.assertEqual(native_support.LIB.test_core_send_start_frames(can.fileno(), -1, tcp.fileno(), 0), -1)
        self.assertEqual(recv_exact(can_peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)
        self.assertEqual(recv_exact(tcp_peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)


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
    """The can2lan binary in slave mode (-s): no periodic ping, pings are answered."""

    def setUp(self):
        self.gw = Gateway(self, args=("-s",))
        # slave mode: no 60113 start sequence - the core only answers pings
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

    def test_slave_answers_can_ping_on_all_transports(self):
        client = self.gw.connect()
        self.gw.bus_send(0x00304711, b"", dlc=0)
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        # on the bus only the answer appears (the request came from the bus)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))
        # UDP and TCP: the answer is sent first, then the bridged request
        self.assertEqual(self.gw.udp_recv(), M_CAN_PING_ANSWER)
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), M_CAN_PING_ANSWER)
        self.assertEqual(recv_exact(client, 13), request)

    def test_slave_answers_udp_ping_on_all_transports(self):
        client = self.gw.connect()
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        self.gw.udp_send(request)
        # both frames go through the paced queue: the request first, then the answer
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))
        self.assertEqual(self.gw.udp_recv(), M_CAN_PING_ANSWER)
        # UDP frames are not bridged to TCP clients, they only get the answer
        self.assertEqual(recv_exact(client, 13), M_CAN_PING_ANSWER)

    def test_slave_answers_tcp_ping_on_all_transports(self):
        client = self.gw.connect()
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        client.sendall(request)
        # the core answers before the gateway queues the request, so the
        # answer leaves the paced queue first (harmless: response bit set)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        # UDP gets only the answer generated by the core, not the TCP request
        self.assertEqual(self.gw.udp_recv(), M_CAN_PING_ANSWER)
        self.assertIsNone(self.gw.udp_recv(0.3))
        # the sending TCP client only gets the answer
        self.assertEqual(recv_exact(client, 13), M_CAN_PING_ANSWER)


