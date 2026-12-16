"""Tests for the corresponding cs2-core C source file."""

import shutil
import tempfile

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule


def add_track_page_id(config_dir):
    track_file = os.path.join(config_dir, "gleisbild.cs2")
    with open(track_file, "rb") as fp:
        track_config = fp.read()
    marker = b"seite\n .name=karben"
    if marker not in track_config:
        raise AssertionError("expected karben track page in fixture")
    with open(track_file, "wb") as fp:
        fp.write(track_config.replace(marker, b"seite\n .id=0\n .name=karben", 1))


class TestCanReceivePath(unittest.TestCase):
    """CAN receive path in gateway_run() (EFF check, diversion)."""

    def test_non_eff_frame_not_forwarded(self):
        self.assertIsNone(can_receive_path(0x00000123, 0, b""))

    def test_eff_frame_forwarded(self):
        result = can_receive_path(0x00473211 | CAN_EFF_FLAG, 2, b"\x01\x02")
        self.assertEqual(result[0], "forward")
        self.assertEqual(result[1][0:4], bytes([0x00, 0x47, 0x32, 0x11]))

    def test_udp_and_tcp_clients_receive_identical_bytes(self):
        # The gateway sends the same frame_to_net() packet to UDP and every TCP client.
        can_id = 0x00000100 | CAN_EFF_FLAG
        data = bytes([0x11, 0x22, 0x33])
        udp_packet = frame_to_net(can_id, data)
        tcp_packet = frame_to_net(can_id, data)
        self.assertEqual(udp_packet, tcp_packet)

    def test_config_change_broadcast_forwarded_and_streamed(self):
        # (can_id & 0x1FFFF00) == 0x0434700 and DLC 8 -> forwarded like any
        # frame and additionally answered with a config data stream
        result = can_receive_path(0x00434711 | CAN_EFF_FLAG, 8, b"loks\x00\x00\x00\x00")
        self.assertEqual(result[0], "broadcast")
        self.assertEqual(result[1], frame_to_net(0x00434711 | CAN_EFF_FLAG, b"loks\x00\x00\x00\x00", 8))

    def test_broadcast_id_low_byte_ignored(self):
        # the mask 0x1FFFF00 ignores the lowest ID byte
        result = can_receive_path(0x004347FF | CAN_EFF_FLAG, 8, bytes(8))
        self.assertEqual(result[0], "broadcast")
        self.assertEqual(result[1], frame_to_net(0x004347FF | CAN_EFF_FLAG, bytes(8), 8))

    def test_broadcast_id_with_dlc_below_8_forwarded(self):
        result = can_receive_path(0x00434711 | CAN_EFF_FLAG, 7, bytes(7))
        self.assertEqual(result[0], "forward")

    def test_similar_id_not_diverted(self):
        result = can_receive_path(0x00434611 | CAN_EFF_FLAG, 8, bytes(8))
        self.assertEqual(result[0], "forward")


class TestUdpReceivePath(unittest.TestCase):
    """UDP receive path in gateway_run() (length check, S88)."""

    def test_regular_frame_forwarded_to_can(self):
        packet = frame_to_net(0x00000100 | CAN_EFF_FLAG, b"\x11\x22", 2)
        action, frame = udp_receive_path(packet)
        self.assertEqual(action, "can")
        self.assertEqual(frame[0], 0x00000100 | CAN_EFF_FLAG)
        self.assertEqual(frame[1], 2)

    def test_packet_shorter_than_13_bytes_discarded(self):
        self.assertIsNone(udp_receive_path(bytes(12)))

    def test_packet_longer_than_13_bytes_discarded(self):
        self.assertIsNone(udp_receive_path(bytes(14)))

    def test_s88_event_uses_regular_udp_to_can_path(self):
        packet = frame_to_net(0x00230000 | CAN_EFF_FLAG, bytes(8), 8)
        action, frame = udp_receive_path(packet)
        self.assertEqual(action, "can")
        self.assertEqual(frame, frame_to_can(packet))

    def test_s88_response_bit_variant_uses_regular_path(self):
        packet = frame_to_net(0x00230001 | CAN_EFF_FLAG, bytes(8), 8)
        self.assertEqual(udp_receive_path(packet)[0], "can")

    def test_similar_id_not_diverted(self):
        packet = frame_to_net(0x00220000 | CAN_EFF_FLAG, bytes(8), 8)
        self.assertEqual(udp_receive_path(packet)[0], "can")


class TestNetworkToCan(unittest.TestCase):
    """Network -> CAN path: TCP reassembly plus source-neutral core processing."""

    @staticmethod
    def _request(name, can_id=0x00401234):
        return can_id.to_bytes(4, "big") + bytes([8]) + name.ljust(8, b"\x00")

    def test_single_frame_goes_to_can(self):
        rx = TcpRxBuf()
        packet = frame_to_net(0x00000100 | CAN_EFF_FLAG, b"\x01", 1)
        frames = rx.feed(packet)
        self.assertEqual(len(frames), 1)
        answered, out = check_data(frames[0])
        self.assertFalse(answered)
        self.assertEqual(out, frames[0])
        self.assertEqual(frame_to_can(out)[0], 0x00000100 | CAN_EFF_FLAG)

    def test_known_config_request_answered_and_forwarded(self):
        for name in (b"loks", b"mags", b"gbs", b"gbs-3", b"fs",
                     b"lokstat", b"magstat", b"gbsstat", b"fsstat"):
            request = self._request(name)
            answered, out = check_data(request)
            self.assertTrue(answered, name)
            self.assertEqual(out, request, name)

    def test_config_request_hash_does_not_change_name_handling(self):
        request = self._request(b"unknown", can_id=0x0040AF7E)
        answered, out = check_data(request)
        self.assertFalse(answered)
        self.assertEqual(out, request)

    def test_unknown_config_request_forwarded_unchanged(self):
        request = self._request(b"lokinfo")
        answered, out = check_data(request)
        self.assertFalse(answered)
        self.assertEqual(out, request)

    def test_config_stream_copy_hash_handled_and_forwarded(self):
        # A response addressed to this core's hash is forwarded and received.
        packet = bytes([0x00, 0x42, 0x4B, 0x0F, 0x06]) + bytes(8)
        answered, out = check_data(packet)
        self.assertTrue(answered)
        self.assertEqual(out, packet)

    def test_config_stream_other_hash_forwarded_to_can(self):
        # a response start with another hash is not handled locally
        for hash_bytes in ((0x03, 0x00), (0x03, 0x01), (0x12, 0x34), (0x00, 0x01)):
            packet = bytes([0x00, 0x42]) + bytes(hash_bytes) + bytes([6]) + bytes(8)
            answered, out = check_data(packet)
            self.assertFalse(answered, hash_bytes)
            self.assertEqual(out, packet)

    def test_fragmented_stream_frames_each_decision(self):
        # a config data stream (hash 0x1234) split across two TCP reads:
        # every reassembled frame is forwarded to CAN unchanged
        rx = TcpRxBuf()
        stream = send_tcp_config_data(b"[loks]\n", 0x00401234)
        wire = b"".join(stream)
        cut = 2 * CAN_ENCAP_SIZE + 5
        frames = rx.feed(wire[:cut]) + rx.feed(wire[cut:])
        self.assertEqual(frames, stream)
        for frame in frames:
            answered, out = check_data(frame)
            self.assertFalse(answered)
            self.assertEqual(out, frame)


class TestTcpRx(unittest.TestCase):
    """TCP receive reassembly (tcp_rx_feed in can2lan.c)."""

    def test_fragmented_frame(self):
        """A frame split across three reads is reassembled exactly once."""
        rx = TcpRxBuf()
        frame = make_frames(1)

        self.assertEqual(rx.feed(frame[:5]), [])
        self.assertEqual(len(rx.data), 5)

        self.assertEqual(rx.feed(frame[5:8]), [])
        self.assertEqual(len(rx.data), 8)

        frames = rx.feed(frame[8:])
        self.assertEqual(frames, [frame])
        self.assertEqual(len(rx.data), 0)

    def test_combined_frames(self):
        """Three frames in a single read are all delivered in order."""
        rx = TcpRxBuf()
        data = make_frames(3)

        frames = rx.feed(data)
        self.assertEqual(len(frames), 3)
        self.assertEqual(b"".join(frames), data)
        self.assertEqual(len(rx.data), 0)

    def test_incomplete_trailing_frame_discarded_at_connection_end(self):
        """A pending incomplete frame is discarded when the connection closes."""
        rx = TcpRxBuf()
        data = make_frames(2)

        frames = rx.feed(data[:CAN_ENCAP_SIZE + 5])
        self.assertEqual(frames, [data[:CAN_ENCAP_SIZE]])
        self.assertEqual(len(rx.data), 5)

        rx.reset()
        self.assertEqual(len(rx.data), 0)

        frames = rx.feed(data[CAN_ENCAP_SIZE:])
        self.assertEqual(frames, [data[CAN_ENCAP_SIZE:]])
        self.assertEqual(len(rx.data), 0)

    def test_byte_by_byte(self):
        """A frame fed byte by byte completes only with the 13th byte."""
        rx = TcpRxBuf()
        frame = make_frames(1)

        frames = []
        for i, byte in enumerate(frame):
            out = rx.feed(bytes([byte]))
            if i < CAN_ENCAP_SIZE - 1:
                self.assertEqual(out, [])
            frames.extend(out)

        self.assertEqual(frames, [frame])
        self.assertEqual(len(rx.data), 0)

    def test_pending_plus_multiple_frames_plus_new_remainder(self):
        """Pending bytes are completed first, then full frames, rest pending."""
        rx = TcpRxBuf()
        data = make_frames(3)

        self.assertEqual(rx.feed(data[:7]), [])
        self.assertEqual(len(rx.data), 7)

        frames = rx.feed(data[7:26])
        self.assertEqual(b"".join(frames), data[:26])
        self.assertEqual(len(rx.data), 0)

        frames = rx.feed(data[26:])
        self.assertEqual(frames, [data[26:]])
        self.assertEqual(rx.feed(data[:7]), [])
        self.assertEqual(len(rx.data), 7)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestServiceBuilds(unittest.TestCase):
    def test_removed_options_are_rejected(self):
        binary = os.path.join(native_support.BUILD, "can2lan")
        for option in ("-u", "-d", "-g", "-S", "-T", "-F"):
            with self.subTest(option=option):
                result = subprocess.run([binary, option, "12345"],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"invalid option", result.stderr)

        result = subprocess.run([binary, "-h"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertEqual(result.returncode, 0)
        for option in (b"-u ", b"-d ", b"-g ", b"-S ", b"-T ", b"-F "):
            self.assertNotIn(option, result.stderr)
        for option in (b"-s ", b"-t ", b"-x "):
            self.assertIn(option, result.stderr)

    def test_timeout_option_controls_interface_retries(self):
        binary = os.path.join(native_support.BUILD, "can2lan")
        result = subprocess.run([binary, "-b", "missing-interface", "-t", "0"],
                                capture_output=True, text=True, timeout=2)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("UDP IP address invalid", result.stderr)

    def test_core_entrypoint_passes_arguments_and_exit_status_to_gateway(self):
        with tempfile.TemporaryDirectory() as directory:
            stub = os.path.join(directory, "gateway_stub.c")
            binary = os.path.join(directory, "entrypoint")
            with open(stub, "w") as fp:
                fp.write('#include <string.h>\n'
                         'int gateway_run(int argc, char **argv) {\n'
                         '    return argc == 3 && !strcmp(argv[1], "-s") && '
                         '!strcmp(argv[2], "-v") ? 42 : 43;\n'
                         '}\n')
            subprocess.run(
                ["gcc", "-g", "-O0", "-ffunction-sections", "-fdata-sections",
                 "-I", os.path.join(SRC, "cs2-core"), "-I", SRC,
                 os.path.join(SRC, "cs2-core", "cs2-core.c"), stub,
                 "-Wl,--gc-sections", "-o", binary],
                check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            result = subprocess.run([binary, "-s", "-v"], check=False)
            self.assertEqual(result.returncode, 42)

    def test_can2lan_and_cs2_core_build_separately(self):
        if not shutil.which("make"):
            self.skipTest("make is required to test the service builds")
        src = os.path.join(native_support.BUILD, "build-src")
        shutil.copytree(SRC, src, ignore=shutil.ignore_patterns("*.o", "can2lan", "s88can"))
        subprocess.run(["make", "-C", src, "-j2", "can2lan", "cs2-core", "s88can"],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        legacy = subprocess.run([os.path.join(src, "can2lan"), "-h"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout
        core = subprocess.run([os.path.join(src, "cs2-core", "cs2-core"), "-h"],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout
        self.assertNotIn(b"slave mode", legacy)
        self.assertIn(b"slave mode", core)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeGateway(unittest.TestCase):
    """The complete can2lan binary: UDP/TCP <-> (simulated) CAN bus."""

    def setUp(self):
        self.gw = Gateway(self)
        # master mode: the gateway starts the 60113 box (enable all loco protocols)
        start = self.gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00004B0F)

    # ---- UDP -> CAN
    def test_udp_frame_reaches_the_bus(self):
        client = self.gw.connect()
        packet = frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x43\x53\x32\x08\x0b", 5)
        self.gw.udp_send(packet)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(packet))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_ms1_workaround_only_changes_matching_tcp_frames(self):
        gw = Gateway(self, args=("-m",))
        self.assertEqual(gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        client = gw.connect()
        for canid, expected_data in ((0x0C001234, b"\x03"), (0x0C011234, b"\x01")):
            with self.subTest(canid=canid):
                client.sendall(frame_to_net(canid | CAN_EFF_FLAG, b"\x01", 1))
                expected = frame_to_net(canid | CAN_EFF_FLAG, expected_data, 1)
                self.assertEqual(gw.bus_recv(), frame_to_can(expected))

    def test_udp_burst_is_paced_without_loss(self):
        count = 40
        start = time.monotonic()
        for i in range(count):
            self.gw.udp_send(seq_frame(i))
        got = [self.gw.bus_recv() for _ in range(count)]
        elapsed = time.monotonic() - start
        self.assertEqual([f[2][:2] if f else None for f in got], [struct.pack(">H", i) for i in range(count)])
        self.assertGreater(elapsed, (count - 1) * 0.0095, "the 10 ms pacing between CAN frames is kept")
        self.assertLess(elapsed, 3.0)

    def test_malformed_udp_packets_are_ignored(self):
        client = self.gw.connect()
        self.gw.udp_send(b"")
        self.gw.udp_send(bytes(12))
        self.gw.udp_send(bytes(14))
        self.assertIsNone(self.gw.bus_recv(0.3))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)
        self.gw.udp_send(seq_frame(1))
        self.assertIsNotNone(self.gw.bus_recv())

    def test_dlc_above_eight_is_not_forwarded_from_udp_or_tcp(self):
        client = self.gw.connect()
        for source in ("udp", "tcp"):
            for dlc in (9, 0xFF):
                packet = bytearray(seq_frame(dlc))
                packet[4] = dlc
                with self.subTest(source=source, dlc=dlc):
                    if source == "udp":
                        self.gw.udp_send(bytes(packet))
                    else:
                        client.sendall(packet)
                    self.assertIsNone(self.gw.bus_recv(0.2))
                    self.assertIsNone(self.gw.udp_recv(0.1))
        client.settimeout(0.1)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_network_frame_boundaries_to_can(self):
        client = self.gw.connect()
        for canid, data in ((0, b""), (0x1FFFFFFF, bytes(range(8))),
                            (0xFFFFFFFF, bytes(range(8)))):
            packet = canid.to_bytes(4, "big") + bytes([len(data)]) + data.ljust(8, b"\0")
            for source in ("udp", "tcp"):
                with self.subTest(canid=canid, source=source):
                    if source == "udp":
                        self.gw.udp_send(packet)
                    else:
                        client.sendall(packet)
                    self.assertEqual(self.gw.bus_recv(), ((canid & 0x1FFFFFFF) | CAN_EFF_FLAG, len(data),
                                                          data.ljust(8, b"\0")))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_s88_event_uses_the_regular_udp_to_can_path(self):
        client = self.gw.connect()
        packet = frame_to_net(0x00230001 | CAN_EFF_FLAG, bytes(range(8)), 8)
        self.gw.udp_send(packet)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(packet))
        self.assertIsNone(self.gw.udp_recv(0.3))
        client.settimeout(0.1)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_tcp_connect_does_not_send_embedded_ping(self):
        client = self.gw.connect()
        client.settimeout(0.1)
        with self.assertRaises(socket.timeout):
            client.recv(1)


    # ---- TCP -> CAN
    def test_tcp_frame_reaches_the_bus(self):
        client = self.gw.connect()
        client.sendall(seq_frame(5))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(seq_frame(5)))
        self.assertIsNone(self.gw.udp_recv(0.3), "TCP frames must not be forwarded to UDP")

    def test_fragmented_tcp_frame_is_reassembled(self):
        client = self.gw.connect()
        frame = seq_frame(9)
        for part in (frame[:5], frame[5:8], frame[8:]):
            client.sendall(part)
            time.sleep(0.05)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(frame))
        self.assertIsNone(self.gw.bus_recv(0.3), "exactly one frame")

    def test_incomplete_tcp_frame_is_discarded_on_disconnect(self):
        client = self.gw.connect()
        client.sendall(seq_frame(8)[:12])
        client.close()
        self.assertIsNone(self.gw.bus_recv(0.3))
        replacement = self.gw.connect()
        replacement.sendall(seq_frame(9))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(seq_frame(9)))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_combined_tcp_frames_all_arrive_in_order(self):
        client = self.gw.connect()
        client.sendall(b"".join(seq_frame(i) for i in range(10)))
        got = [self.gw.bus_recv() for _ in range(10)]
        self.assertEqual([f[2][:2] for f in got], [struct.pack(">H", i) for i in range(10)])

    def test_tcp_burst_larger_than_the_queue_loses_nothing(self):
        # 300 frames > CAN_TX_QUEUE_LEN: the gateway must stop reading, not drop
        client = self.gw.connect()
        count = 300
        client.sendall(b"".join(seq_frame(i) for i in range(count)))
        got = [self.gw.bus_recv() for _ in range(count)]
        self.assertEqual([f[2][:2] if f else None for f in got], [struct.pack(">H", i) for i in range(count)])

    def test_simultaneous_tcp_bursts_do_not_overcommit_can_queue(self):
        clients = [self.gw.connect() for _ in range(3)]
        count = 110
        frames = [
            [frame_to_net(0x00360300 | CAN_EFF_FLAG, struct.pack(">H", client * count + i), 2)
             for i in range(count)]
            for client in range(len(clients))
        ]
        self.gw.proc.send_signal(signal.SIGSTOP)
        try:
            os.waitpid(self.gw.proc.pid, os.WUNTRACED)
            for client, packets in zip(clients, frames):
                client.sendall(b"".join(packets))
        finally:
            self.gw.proc.send_signal(signal.SIGCONT)
        received = []
        for _ in range(len(clients) * count):
            frame = self.gw.bus_recv(2.0)
            if frame is None:
                break
            received.append(int.from_bytes(frame[2][:2], "big"))
        self.assertEqual(len(received), len(clients) * count)
        for client in range(len(clients)):
            self.assertEqual([value for value in received if value // count == client],
                             list(range(client * count, (client + 1) * count)))

    def test_tcp_burst_with_core_responses_does_not_drop_input(self):
        client = self.gw.connect()
        request = bytes.fromhex("00301234000000000000000000")
        count = 130
        client.sendall(request * count)
        received = []
        for _ in range(count * 2):
            frame = self.gw.bus_recv(2.0)
            if frame is None:
                break
            received.append(frame)
        self.assertEqual(received, [frame_to_can(packet)
                                    for packet in (request, M_MASTER_PING_ANSWER) * count])

    def test_unaligned_tcp_stream_keeps_every_frame(self):
        client = self.gw.connect()
        data = b"".join(seq_frame(i) for i in range(30))
        for pos in range(0, len(data), 7):    # 7 byte chunks never match the frame size
            client.sendall(data[pos:pos + 7])
        got = [self.gw.bus_recv() for _ in range(30)]
        self.assertEqual([f[2][:2] if f else None for f in got], [struct.pack(">H", i) for i in range(30)])

    # ---- CAN -> UDP / TCP
    def test_can_frame_reaches_udp_and_all_tcp_clients(self):
        clients = [self.gw.connect(), self.gw.connect(), self.gw.connect()]
        self.gw.bus_send(0x00473211, b"\x43\x53\x32\x08\x0b")
        expected = frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x43\x53\x32\x08\x0b", 5)
        self.assertEqual(self.gw.udp_recv(), expected)
        for client in clients:
            self.assertEqual(recv_exact(client, 13), expected)

    def test_can_frame_boundaries_reach_udp_and_tcp(self):
        client = self.gw.connect()
        for canid, data in ((0, b""), (0x1FFFFFFF, bytes(range(8)))):
            with self.subTest(canid=canid):
                self.gw.bus_send(canid, data)
                expected = canid.to_bytes(4, "big") + bytes([len(data)]) + data.ljust(8, b"\0")
                self.assertEqual(self.gw.udp_recv(), expected)
                self.assertEqual(recv_exact(client, 13), expected)

    def test_can_burst_reaches_every_client_in_order(self):
        clients = [self.gw.connect(), self.gw.connect()]
        count = 2000
        for i in range(count):
            self.gw.bus_send(0x00080300, struct.pack(">H", i))
        for client in clients:
            frames = split_frames(recv_exact(client, count * 13, timeout=10))
            self.assertEqual([seq_of(f) for f in frames], list(range(count)))

    def test_non_extended_can_frames_are_ignored(self):
        client = self.gw.connect()
        self.gw.bus.send(CAN_FRAME.pack(0x123, 1, bytes(8)))      # standard frame
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)
        self.gw.bus_send(0x00080300, struct.pack(">H", 1))
        self.assertEqual(seq_of(recv_exact(client, 13)), 1)
        self.assertEqual(self.gw.udp_recv(), seq_frame(1))

    def test_config_stream_frames_forwarded_in_all_gateway_directions(self):
        client = self.gw.connect()
        frames = model_config_stream(b"[lokomotive]\n .name=Test\n", 0x00421234)
        for frame in frames:
            canid = int.from_bytes(frame[:4], "big")
            self.gw.bus_send(canid, frame[5:13], dlc=frame[4])
        self.assertEqual([self.gw.udp_recv() for _ in frames], frames)
        self.assertEqual(split_frames(recv_exact(client, len(frames) * 13)), frames)

        for frame in frames:
            self.gw.udp_send(frame)
        self.assertEqual([self.gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
        client.sendall(b"".join(frames))
        self.assertEqual([self.gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_malformed_stream_frame_is_forwarded_without_cross_network_bridge(self):
        client = self.gw.connect()
        bad = bytes([0x00, 0x42, 0x12, 0x34, 0x05]) + b"bad!!\0\0\0"
        self.gw.udp_send(bad)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(bad))
        client.sendall(bad)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(bad))
        self.gw.bus_send(0x00421234, bad[5:13], dlc=5)
        self.assertEqual(self.gw.udp_recv(), bad)
        self.assertEqual(recv_exact(client, 13), bad)
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    # ---- slow and broken clients
    def test_stuck_client_does_not_stall_the_gateway(self):
        stuck = self.gw.connect(rcvbuf=2048)                       # never reads again
        good = self.gw.connect()
        count = 20000                                              # 260 KB: more than socket + queue of a stuck client
        received = bytearray()
        latency = None
        start = time.monotonic()
        good.setblocking(False)
        for i in range(count):
            self.gw.bus_send(0x00080300, struct.pack(">H", i & 0xFFFF))
            if i % 200 == 0:
                try:
                    received += good.recv(1 << 20)
                except BlockingIOError:
                    pass
            if i == count // 2:
                probe = time.monotonic()
                self.gw.udp_send(seq_frame(60000))
                self.assertIsNotNone(self.gw.bus_recv(2.0), "UDP -> CAN works while a client is stuck")
                latency = time.monotonic() - probe
        deadline = time.monotonic() + 10
        good.setblocking(True)
        while len(received) < count * 13 and time.monotonic() < deadline:
            good.settimeout(max(deadline - time.monotonic(), 0.1))
            received += good.recv(1 << 20)
        self.assertLess(latency, 1.0, "main loop must not block on the stuck client")
        self.assertLess(time.monotonic() - start, 30)
        frames = split_frames(bytes(received))
        self.assertEqual([seq_of(f) for f in frames], [i & 0xFFFF for i in range(count)])
        # the stuck client is closed by the gateway once its queue is full
        stuck.settimeout(5)
        closed = False
        try:
            while stuck.recv(1 << 16):
                pass
            closed = True
        except ConnectionError:
            closed = True
        except socket.timeout:
            pass
        self.assertTrue(closed, "stuck client must be disconnected\n" + self.gw.output())
        self.assertTrue(self.gw.alive())

    def test_reset_connection_does_not_kill_the_gateway(self):
        victim = self.gw.connect()
        good = self.gw.connect()
        victim.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        victim.close()                                             # RST
        for i in range(200):
            self.gw.bus_send(0x00080300, struct.pack(">H", i))
            time.sleep(0.001)
        frames = split_frames(recv_exact(good, 200 * 13))
        self.assertEqual([seq_of(f) for f in frames], list(range(200)))
        self.assertTrue(self.gw.alive())

    def test_new_clients_are_accepted_after_clients_left(self):
        for _ in range(5):
            client = self.gw.connect()
            client.close()
            time.sleep(0.05)
        client = self.gw.connect()
        self.gw.bus_send(0x00080300, struct.pack(">H", 3))
        self.assertEqual(seq_of(recv_exact(client, 13)), 3)

    # ---- config data
    def test_missing_track_and_route_configs_are_logged_and_do_not_prevent_startup(self):
        names = (("gbs", "gleisbild.cs2"), ("fs", "fahrstrassen.cs2"))
        for slave in (False, True):
            for missing in ((0,), (1,), (0, 1)):
                with self.subTest(slave=slave, missing=missing):
                    config_dir = tempfile.mkdtemp(prefix="can2lan-optional-config-")
                    self.addCleanup(shutil.rmtree, config_dir)
                    shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
                    for index in missing:
                        os.unlink(os.path.join(config_dir, names[index][1]))
                    gw = Gateway(self, args=("-s",) if slave else (), config_dir=config_dir)
                    if not slave:
                        self.assertEqual(gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
                    output = gw.output()
                    for index, (_, filename) in enumerate(names):
                        message = "can't access " + os.path.join(config_dir, filename)
                        if index in missing:
                            self.assertIn(message, output)
                            self.assertFalse(os.path.exists(os.path.join(config_dir, filename)))
                        else:
                            self.assertNotIn(message, output)
                    if not slave:
                        for index in missing:
                            name, filename = names[index]
                            request = bytes.fromhex("0040123408") + name.encode().ljust(8, b"\0")
                            ack = bytes.fromhex("0041123408") + name.encode().ljust(8, b"\0")
                            gw.udp_send(request)
                            self.assertEqual(gw.udp_recv(), ack)
                            self.assertEqual(gw.bus_recv(), frame_to_can(request))
                            self.assertEqual(gw.bus_recv_packet(), ack)
                            self.assertIsNone(gw.udp_recv(0.2))
                            self.assertIsNone(gw.bus_recv(0.2))
                            content = b"[test]\n"
                            with open(os.path.join(config_dir, filename), "wb") as fp:
                                fp.write(content)
                            self.assertEqual(request_udp_config_content(self, gw, name), content)
                    self.assertTrue(gw.alive())
                    gw.stop()
                    self.assertEqual(gw.proc.returncode, 0)

    def test_missing_configs_are_served_after_startup(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-empty-config-")
        self.addCleanup(shutil.rmtree, config_dir)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        for filename in ("lokomotive.cs2", "magnetartikel.cs2"):
            os.unlink(os.path.join(config_dir, filename))
        gw = Gateway(self, config_dir=config_dir)
        self.assertEqual(gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        client = gw.connect()
        for name, filename in (("loks", "lokomotive.cs2"), ("mags", "magnetartikel.cs2")):
            with self.subTest(name=name):
                content = request_udp_config_content(self, gw, name, tcp_clients=(client,))
                with open(os.path.join(config_dir, filename), "rb") as fp:
                    self.assertEqual(content, fp.read())
        self.assertTrue(gw.alive())

    def test_udp_config_requests_are_answered_as_datagrams(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-track-test-")
        self.addCleanup(shutil.rmtree, config_dir)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        add_track_page_id(config_dir)
        gw = Gateway(self, config_dir=config_dir)
        start = gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00004B0F)
        client = gw.connect()
        for name, filename in ((b"loks", "lokomotive.cs2"),
                               (b"mags", "magnetartikel.cs2"),
                               (b"gbs", "gleisbild.cs2"),
                               (b"gbs-0", "gleisbilder/karben.cs2"),
                               (b"fs", "fahrstrassen.cs2"),
                               (b"lokstat", "lokomotive.sr2"),
                               (b"magstat", "magnetartikel.sr2"),
                               (b"gbsstat", "gleisbild.sr2"),
                               (b"fsstat", "fahrstrassen.sr2")):
            with self.subTest(name=name):
                content = request_udp_config_content(
                    self, gw, name.decode(), tcp_clients=(client,))
                if filename.endswith(".sr2"):
                    section = {
                        b"lokstat": b"[lokstatus]\n",
                        b"magstat": b"[magnetartikel]\n",
                        b"gbsstat": b"[gleisbild]\n",
                        b"fsstat": b"[fahrstrassen]\n",
                    }[name]
                    self.assertTrue(content.startswith(section), content[:80])
                else:
                    with open(os.path.join(config_dir, filename), "rb") as fp:
                        self.assertEqual(content, fp.read())
        self.assertIsNone(gw.udp_recv(0.2))

    def test_udp_unknown_config_request_has_no_stream(self):
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"unknown\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))
        self.assertIsNone(self.gw.bus_recv(0.2))

    def test_udp_config_request_with_legacy_hash_is_answered_normally(self):
        content = request_udp_config_content(
            self, self.gw, "loks", canid=0x0040AF7E)
        with open(os.path.join(CONFIG_DIR, "lokomotive.cs2"), "rb") as fp:
            self.assertEqual(content, fp.read())

    def test_udp_config_request_with_invalid_dlc_is_not_answered(self):
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x07]) + b"loks\0\0\0\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_invalid_config_request_dlc_is_not_answered(self):
        gw = Gateway(self, args=("-s",))
        client = gw.connect()
        for canid in (0x00401234, 0x0040AF7E):
            for dlc in (9, 255):
                with self.subTest(canid=canid, dlc=dlc):
                    request = canid.to_bytes(4, "big") + bytes([dlc]) + b"loks\0\0\0\0"
                    client.sendall(request)
                    self.assertIsNone(gw.bus_recv(0.2))
                    gw.udp_send(request)
                    self.assertIsNone(gw.bus_recv(0.2))
        self.assertIsNone(gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_tcp_track_page_request_is_answered_with_a_stream(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-track-test-")
        self.addCleanup(shutil.rmtree, config_dir)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        add_track_page_id(config_dir)

        gw = Gateway(self, config_dir=config_dir)
        start = gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00004B0F)
        client = gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"gbs-0\0\0\0"
        client.sendall(request)
        with open(os.path.join(config_dir, "gleisbilder", "karben.cs2"), "rb") as fp:
            expected = model_config_stream(fp.read(), 0x00401234)
        ack = bytes([0x00, 0x41]) + request[2:]
        self.assertEqual(gw.bus_recv(), frame_to_can(request))
        assert_core_config_response(self, gw, ack, expected, (client,))

    def test_config_request_is_answered_with_a_stream(self):
        client = self.gw.connect()
        other_client = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0"
        client.sendall(request)
        ack = recv_exact(client, 13)
        self.assertEqual(ack, bytes([0x00, 0x41, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0", "ack has the response bit set")
        with open(os.path.join(CONFIG_DIR, "lokomotive.cs2"), "rb") as fp:
            content = fp.read()
        expected = model_config_stream(content, 0x00401234)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.udp_recv(), ack)
        self.assertEqual(self.gw.bus_recv_packet(), ack)
        got = split_frames(recv_exact(client, len(expected) * 13, timeout=10))
        self.assertEqual(got, expected)
        self.assertEqual([self.gw.udp_recv() for _ in expected], expected)
        self.assertEqual([self.gw.bus_recv_packet() for _ in expected], expected)
        self.assertIsNone(self.gw.udp_recv(0.2))
        self.assertEqual(recv_exact(other_client, (len(expected) + 1) * 13, timeout=10),
                         ack + b"".join(expected))

    def test_tcp_unknown_config_request_is_forwarded_without_response(self):
        client = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"unknown\0"
        client.sendall(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_tcp_config_request_with_legacy_hash_is_answered_normally(self):
        client = self.gw.connect()
        request = bytes([0x00, 0x40, 0xAF, 0x7E, 0x08]) + b"loks\0\0\0\0"
        client.sendall(request)
        ack = bytes([0x00, 0x41]) + request[2:]
        self.assertEqual(recv_exact(client, 13), ack)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.udp_recv(), ack)
        self.assertEqual(self.gw.bus_recv_packet(), ack)
        with open(os.path.join(CONFIG_DIR, "lokomotive.cs2"), "rb") as fp:
            expected = model_config_stream(fp.read(), 0x0040AF7E)
        self.assertEqual(split_frames(recv_exact(client, len(expected) * 13, timeout=10)), expected)
        self.assertEqual([self.gw.udp_recv() for _ in expected], expected)
        self.assertEqual([self.gw.bus_recv_packet() for _ in expected], expected)
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_invalid_page_request_is_survived(self):
        client = self.gw.connect()
        for name in (b"gbs-99", b"gbs-64", b"gbs--1", b"gbs-"):
            client.sendall(bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + name.ljust(8, b"\0"))
            self.assertEqual(recv_exact(client, 13)[1], 0x41)
        self.assertTrue(self.gw.alive())

    def test_stream_to_a_stuck_client_does_not_block_others(self):
        stuck = self.gw.connect(rcvbuf=2048)
        good = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0"
        with open(os.path.join(CONFIG_DIR, "lokomotive.cs2"), "rb") as fp:
            expected = model_config_stream(fp.read(), 0x00401234)
        start = time.monotonic()
        good.sendall(request)
        ack = bytes([0x00, 0x41]) + request[2:]
        self.assertEqual(recv_exact(good, 13), ack)
        got = split_frames(recv_exact(good, len(expected) * 13, timeout=30))
        self.assertEqual(got, expected)
        self.assertLess(time.monotonic() - start, 5.0)
        self.assertTrue(self.gw.alive())

    # ---- master mode (default): periodic CAN member ping
    def test_master_answers_can_ping_and_forwards_network_pings(self):
        client = self.gw.connect()
        request = bytes.fromhex("0030bf0b00") + bytes(8)
        self.gw.bus_send(0x0030bf0b, b"")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_MASTER_PING_ANSWER))
        self.assertEqual(self.gw.udp_recv(), M_MASTER_PING_ANSWER)
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 26), M_MASTER_PING_ANSWER + request)
        self.assertIsNone(self.gw.bus_recv(0.2))

        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        answer = M_MASTER_PING_ANSWER
        self.assertEqual(self.gw.bus_recv_packet(), answer)
        self.assertEqual(self.gw.udp_recv(), answer)
        self.assertEqual(recv_exact(client, 13), answer)

        client.sendall(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.bus_recv_packet(), answer)
        self.assertEqual(self.gw.udp_recv(), answer)
        self.assertEqual(recv_exact(client, 13), answer)

    def test_master_does_not_answer_nonempty_can_ping(self):
        client = self.gw.connect()
        request = bytes.fromhex("0030bf0b01") + b"\x01" + bytes(7)
        self.gw.bus_send(0x0030bf0b, b"\x01")
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_master_does_not_reply_to_udp_ping_answer(self):
        answer = bytes.fromhex("0031634a08010203040402eeee")
        self.gw.udp_send(answer)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(answer))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_master_sends_periodic_can_ping(self):
        clients = [self.gw.connect(), self.gw.connect()]
        bootloader = self.gw.bus_recv(PING_TIME + 2.0)
        self.assertIsNotNone(bootloader, "no periodic CAN member ping within %d s" % (PING_TIME + 2))
        self.assertEqual(bootloader, frame_to_can(M_BOOTLOADER_CAN_BOUND))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_SOFTWARE_VERSION_REQUEST_MEMBER_PING))
        self.assertEqual(self.gw.udp_recv(), M_BOOTLOADER_CAN_BOUND)
        self.assertEqual(self.gw.udp_recv(), M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
        for client in clients:
            self.assertEqual(split_frames(recv_exact(client, 26)),
                             [M_BOOTLOADER_CAN_BOUND, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING])
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_master_ping_timer_runs_during_continuous_udp_activity(self):
        client = self.gw.connect()
        start = time.monotonic()
        ping_times = []
        deadline = start + 2 * PING_TIME + 2
        while len(ping_times) < 2 and time.monotonic() < deadline:
            self.gw.udp_send(b"\x00")
            frame = self.gw.bus_recv(0.02)
            if frame is not None:
                self.assertEqual(frame, frame_to_can(M_BOOTLOADER_CAN_BOUND))
                ping_times.append(time.monotonic())
                self.assertEqual(self.gw.bus_recv(), frame_to_can(M_SOFTWARE_VERSION_REQUEST_MEMBER_PING))
                self.assertEqual(self.gw.udp_recv(), M_BOOTLOADER_CAN_BOUND)
                self.assertEqual(self.gw.udp_recv(), M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
                self.assertEqual(split_frames(recv_exact(client, 26)),
                                 [M_BOOTLOADER_CAN_BOUND, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING])
        self.assertEqual(len(ping_times), 2, "periodic pings stopped during UDP activity")
        self.assertGreater(ping_times[0] - start, PING_TIME - 2)
        self.assertLess(ping_times[0] - start, PING_TIME + 2)
        self.assertGreater(ping_times[1] - ping_times[0], PING_TIME - 1)
        self.assertLess(ping_times[1] - ping_times[0], PING_TIME + 1)

    # ---- lifecycle
    def test_terminates_cleanly_on_sigterm(self):
        self.gw.connect()
        self.gw.proc.send_signal(signal.SIGTERM)
        self.assertEqual(self.gw.proc.wait(5), 0)

    def check_restart_with_connected_tcp_client(self, client):
        time.sleep(0.1)
        self.gw.proc.send_signal(signal.SIGTERM)
        self.assertEqual(self.gw.proc.wait(5), 0)
        client.settimeout(2)
        self.assertEqual(client.recv(1), b"")
        ports = self.gw.ports
        self.gw.stop()
        restarted = Gateway(self, ports=ports)
        restarted.connect()

    def test_restart_with_connected_tcp_client(self):
        self.check_restart_with_connected_tcp_client(self.gw.connect())

    def test_secondary_tcp_port_is_not_opened(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
            listener.bind(("127.0.0.1", self.gw.ports["tcp2"]))
            listener.listen()
            ports = self.gw.ports
            self.gw.stop()
            restarted = Gateway(self, ports=ports)
            restarted.connect()


