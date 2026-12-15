"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

class TestFrameToNet(unittest.TestCase):
    """Single frame conversion CAN -> UDP/TCP (frame_to_net in gio.c)."""

    def test_exact_wire_format(self):
        # CS2 system status request style frame, DLC 5
        can_id = 0x00473211 | CAN_EFF_FLAG
        data = bytes([0x43, 0x53, 0x32, 0x08, 0x0B])
        packet = frame_to_net(can_id, data)
        self.assertEqual(
            packet,
            bytes([0x00, 0x47, 0x32, 0x11, 0x05,
                   0x43, 0x53, 0x32, 0x08, 0x0B, 0x00, 0x00, 0x00]))

    def test_can_id_big_endian(self):
        packet = frame_to_net(0x12345678 | CAN_EFF_FLAG, b"", dlc=0)
        self.assertEqual(packet[0:4], bytes([0x12, 0x34, 0x56, 0x78]))
        self.assertEqual(packet[4], 0)

    def test_eff_flag_masked_off(self):
        with_flag = frame_to_net(0x00000123 | CAN_EFF_FLAG, b"\x01", 1)
        without_flag = frame_to_net(0x00000123, b"\x01", 1)
        self.assertEqual(with_flag, without_flag)
        self.assertEqual(with_flag[0:4], bytes([0x00, 0x00, 0x01, 0x23]))

    def test_data_zero_padded_when_dlc_below_8(self):
        packet = frame_to_net(1 | CAN_EFF_FLAG, b"\xAA\xBB", dlc=2)
        self.assertEqual(packet[5:7], b"\xAA\xBB")
        self.assertEqual(packet[7:13], b"\x00" * 6)

    def test_full_dlc_8(self):
        packet = frame_to_net(1 | CAN_EFF_FLAG, bytes(range(8)), dlc=8)
        self.assertEqual(packet[5:13], bytes(range(8)))
        self.assertEqual(len(packet), CAN_ENCAP_SIZE)

class TestFrameToCan(unittest.TestCase):
    """Single frame conversion UDP/TCP -> CAN (frame_to_can in gio.c)."""

    def test_exact_conversion(self):
        packet = bytes([0x00, 0x47, 0x32, 0x11, 0x05,
                        0x43, 0x53, 0x32, 0x08, 0x0B, 0x00, 0x00, 0x00])
        can_id, dlc, data = frame_to_can(packet)
        self.assertEqual(can_id, 0x00473211 | CAN_EFF_FLAG)
        self.assertEqual(dlc, 5)
        self.assertEqual(data, bytes([0x43, 0x53, 0x32, 0x08, 0x0B, 0, 0, 0]))

    def test_can_id_big_endian(self):
        packet = bytes([0x12, 0x34, 0x56, 0x78, 0x00]) + bytes(8)
        can_id, dlc, _ = frame_to_can(packet)
        self.assertEqual(can_id, 0x12345678 | CAN_EFF_FLAG)
        self.assertEqual(dlc, 0)

    def test_eff_flag_always_set(self):
        packet = bytes([0x00, 0x00, 0x01, 0x23, 0x00]) + bytes(8)
        can_id, _, _ = frame_to_can(packet)
        self.assertTrue(can_id & CAN_EFF_FLAG)

    def test_can_id_masked_to_29_bit(self):
        packet = bytes([0xFF, 0xFF, 0xFF, 0xFF, 0x00]) + bytes(8)
        can_id, _, _ = frame_to_can(packet)
        self.assertEqual(can_id, CAN_EFF_MASK | CAN_EFF_FLAG)

    def test_data_always_8_bytes(self):
        packet = bytes([0, 0, 0, 1, 0x02, 0xAA, 0xBB]) + bytes(6)
        _, dlc, data = frame_to_can(packet)
        self.assertEqual(dlc, 2)
        self.assertEqual(len(data), 8)
        self.assertEqual(data[:2], b"\xAA\xBB")

    def test_roundtrip_with_frame_to_net(self):
        can_id = 0x00473211 | CAN_EFF_FLAG
        data = bytes([0x43, 0x53, 0x32, 0x08, 0x0B])
        packet = frame_to_net(can_id, data)
        back_id, back_dlc, back_data = frame_to_can(packet)
        self.assertEqual(back_id, can_id)
        self.assertEqual(back_dlc, 5)
        self.assertEqual(back_data[:5], data)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeGenerateHash(LibTestCase):
    def test_hash_boundaries_and_uid_halves(self):
        cases = ((0x00000000, 0x0300),
                 (0xFFFFFFFF, 0x0300),
                 (0x0000FFFF, 0xFF7F),
                 (0xFFFF0000, 0xFF7F),
                 (0x12345678, 0x234C))
        for uid, expected in cases:
            with self.subTest(uid=hex(uid)):
                self.assertEqual(native_support.LIB.generateHash(uid), expected)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeTcpSendQueue(LibTestCase):
    """Per client send queue in gio.c (net_to_net, tcp_tx_*)."""

    def test_frame_is_queued_until_flush(self):
        c = Client(self)
        frame = bytes(range(13))
        self.assertEqual(native_support.LIB.net_to_net(c.fd, None, frame, 13), 0)
        self.assertEqual(native_support.LIB.tcp_tx_pending(c.fd), 13)
        c.read_available()
        self.assertEqual(bytes(c.received), b"")
        native_support.LIB.tcp_tx_flush_all()
        c.read_available()
        self.assertEqual(bytes(c.received), frame)
        self.assertEqual(native_support.LIB.tcp_tx_pending(c.fd), 0)

    def test_many_frames_keep_order(self):
        c = Client(self)
        frames = [seq_frame(i) for i in range(500)]
        for frame in frames:
            self.assertEqual(native_support.LIB.net_to_net(c.fd, None, frame, 13), 0)
        pump([c], 500 * 13)
        self.assertEqual(split_frames(bytes(c.received)), frames)

    def test_slow_client_never_blocks_and_loses_nothing(self):
        c = Client(self, sndbuf=4096)
        frames = [seq_frame(i) for i in range(3000)]  # 39 KB, far more than the socket takes
        start = time.monotonic()
        for frame in frames:
            self.assertEqual(native_support.LIB.net_to_net(c.fd, None, frame, 13), 0)
        native_support.LIB.tcp_tx_flush_all()
        self.assertLess(time.monotonic() - start, 1.0, "queueing must not block")
        self.assertGreater(native_support.LIB.tcp_tx_pending(c.fd), 0)
        self.assertTrue(fd_in_wfds(c.fd), "pending data must be reported to select()")
        pump([c], 3000 * 13)
        self.assertEqual(split_frames(bytes(c.received)), frames)
        self.assertEqual(native_support.LIB.tcp_tx_pending(c.fd), 0)
        self.assertFalse(fd_in_wfds(c.fd))

    def test_stuck_client_is_dropped_without_affecting_others(self):
        stuck = Client(self, sndbuf=4096)
        good = Client(self)
        frames = [seq_frame(i & 0xFFFF) for i in range(20000)]
        start = time.monotonic()
        failed_at = None
        max_pending = 0
        for n, frame in enumerate(frames):
            native_support.LIB.net_to_net(good.fd, None, frame, 13)
            if native_support.LIB.net_to_net(stuck.fd, None, frame, 13) != 0:
                failed_at = n
                break
            max_pending = max(max_pending, native_support.LIB.tcp_tx_pending(stuck.fd))
            if n % 100 == 0:
                native_support.LIB.tcp_tx_flush_all()
                good.read_available()
        self.assertIsNotNone(failed_at, "queue growth must be bounded")
        self.assertLess(time.monotonic() - start, 5.0)
        self.assertLessEqual(max_pending, TCP_TX_QUEUE_MAX, "memory per client is bounded")
        self.assertGreater(max_pending, TCP_TX_QUEUE_MAX - 13, "the whole queue was used before giving up")
        self.assertTrue(native_support.LIB.tcp_tx_dead(stuck.fd))
        self.assertEqual(native_support.LIB.tcp_tx_pending(stuck.fd), 0, "memory of a dead client is released")
        self.assertEqual(native_support.LIB.net_to_net(stuck.fd, None, frames[0], 13), -1)
        self.assertFalse(native_support.LIB.tcp_tx_dead(good.fd))
        pump([good], (failed_at + 1) * 13)
        self.assertEqual(split_frames(bytes(good.received)), frames[:failed_at + 1])

    def test_disconnected_client_is_marked_dead_without_sigpipe(self):
        c = Client(self)
        c.peer.close()
        old = signal.signal(signal.SIGPIPE, signal.SIG_DFL)  # would kill the test run on a plain write()
        try:
            native_support.LIB.net_to_net(c.fd, None, bytes(13), 13)
            native_support.LIB.tcp_tx_flush_all()
        finally:
            signal.signal(signal.SIGPIPE, old)
        self.assertTrue(native_support.LIB.tcp_tx_dead(c.fd))

    def test_client_table_is_bounded_and_slots_are_reused(self):
        clients = [Client(self) for _ in range(MAX_TCP_CONN)]
        self.assertTrue(all(c.registered for c in clients))
        with quiet_stderr():
            extra = Client(self)
        self.assertFalse(extra.registered, "table is full")
        # an unregistered TCP socket still gets its data, sent directly
        frame = bytes(range(13))
        self.assertEqual(native_support.LIB.net_to_net(extra.fd, None, frame, 13), 0)
        extra.read_available()
        self.assertEqual(bytes(extra.received), frame)
        native_support.LIB.tcp_tx_unregister(clients[0].fd)
        self.assertEqual(native_support.LIB.tcp_tx_register(extra.fd), 0)

    def test_datagram_sender_does_not_block_on_full_socket(self):
        # UDP broadcast and the CAN side use unregistered sockets: never block
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        results = []
        start = time.monotonic()
        with quiet_stderr():
            for i in range(20000):                # until the socket is full
                results.append(native_support.LIB.net_to_net(a.fileno(), None, seq_frame(i & 0xFFFF), 13))
                if results[-1] != 0:
                    break
        self.assertLess(time.monotonic() - start, 2.0, "a full socket must not block the sender")
        self.assertEqual(results[-1], -1, "a full socket drops the datagram instead of blocking")
        self.assertEqual(results[0], 0)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeFrameToNet(LibTestCase):
    """frame_to_net() of gio.c against the specification model."""

    def setUp(self):
        self.a, self.b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(self.a.close)
        self.addCleanup(self.b.close)

    def _send(self, can_id, data, dlc):
        frame = CanFrame(can_id=can_id | CAN_EFF_FLAG, can_dlc=dlc)
        frame.data[:len(data)] = list(data)
        return native_support.LIB.frame_to_net(self.a.fileno(), None, ctypes.byref(frame))

    def test_matches_model(self):
        cases = [(0x00473211, b"\x43\x53\x32\x08\x0b", 5), (0x1FFFFFFF, bytes(range(8)), 8),
                 (0x00000001, b"", 0), (0x00230000, b"\xaa", 1), (0x00420300, bytes(range(8, 16)), 8)]
        for can_id, data, dlc in cases:
            self.assertEqual(self._send(can_id, data, dlc), 0)
            self.assertEqual(self.b.recv(100), frame_to_net(can_id | CAN_EFF_FLAG, data, dlc))

    def test_dlc_above_eight_is_rejected_without_sending(self):
        for dlc in (9, 0xFF):
            with self.subTest(dlc=dlc):
                frame = CanFrame(can_id=0x00473211 | CAN_EFF_FLAG, can_dlc=dlc)
                self.assertEqual(native_support.LIB.frame_to_net(
                    self.a.fileno(), None, ctypes.byref(frame)), -1)
                self.b.setblocking(False)
                with self.assertRaises(BlockingIOError):
                    self.b.recv(100)

    def test_tcp_client_gets_frame_through_its_queue(self):
        c = Client(self)
        frame = CanFrame(can_id=0x00473211 | CAN_EFF_FLAG, can_dlc=1)
        frame.data[0] = 0x42
        self.assertEqual(native_support.LIB.frame_to_net(c.fd, None, ctypes.byref(frame)), 0)
        self.assertEqual(native_support.LIB.tcp_tx_pending(c.fd), 13)
        pump([c], 13)
        self.assertEqual(bytes(c.received), frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x42", 1))


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeCanQueue(LibTestCase):
    """CAN transmit queue with pacing (can_tx_*)."""

    def setUp(self):
        self.can, self.bus = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.can.setblocking(False)
        self.bus.setblocking(False)
        self.addCleanup(self.can.close)
        self.addCleanup(self.bus.close)
        self.fd = self.can.fileno()
        self.drain()

    def drain(self):
        """Service until the queue is empty (leftovers of an earlier failed test)."""
        sink = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        try:
            while True:
                wait = native_support.LIB.can_tx_service(sink[0].fileno())
                if wait < 0:
                    return
                sink[1].setblocking(False)
                try:
                    sink[1].recv(100)
                except BlockingIOError:
                    pass
                time.sleep(wait / 1e6)
        finally:
            sink[0].close()
            sink[1].close()

    def read_bus(self):
        frames = []
        try:
            while True:
                frames.append(CAN_FRAME.unpack(self.bus.recv(100)))
        except BlockingIOError:
            return frames

    def run_until_empty(self, timeout=10.0):
        """Run the service like the main loop does, return the frames seen on the bus."""
        seen = []
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            wait = native_support.LIB.can_tx_service(self.fd)
            seen += self.read_bus()
            if wait < 0:
                return seen
            time.sleep(wait / 1e6)
        self.fail("CAN queue did not drain")

    def test_conversion_matches_model(self):
        packets = [frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x43\x53\x32\x08\x0b", 5),
                   frame_to_net(0x1FFFFFFF, bytes(range(8)), 8), frame_to_net(0x1, b"", 0)]
        for packet in packets:
            self.assertEqual(native_support.LIB.can_tx_enqueue(packet), 0)
        for packet, frame in zip(packets, self.run_until_empty()):
            can_id, dlc, data = frame_to_can(packet)
            self.assertEqual(frame, (can_id, dlc, data))

    def test_empty_queue_reports_nothing_to_do(self):
        self.assertEqual(native_support.LIB.can_tx_service(self.fd), -1)
        self.assertEqual(native_support.LIB.can_tx_free(), CAN_TX_QUEUE_LEN)

    def test_pacing_without_blocking(self):
        normal = [seq_frame(i) for i in range(5)]
        update = [frame_to_net(0x00420300 | CAN_EFF_FLAG, b"", 0)] * 4  # command 0x42: shorter break
        for packet in normal + update:
            self.assertEqual(native_support.LIB.can_tx_enqueue(packet), 0)
        sent_at = []
        free = native_support.LIB.can_tx_free()
        while native_support.LIB.can_tx_free() < CAN_TX_QUEUE_LEN:
            start = time.monotonic()
            wait = native_support.LIB.can_tx_service(self.fd)
            now = time.monotonic()
            self.assertLess(now - start, 0.005, "can_tx_service must never sleep")
            if native_support.LIB.can_tx_free() > free:
                sent_at.append(now)
                free = native_support.LIB.can_tx_free()
            self.read_bus()
            if wait > 0:
                time.sleep(wait / 1e6)
        self.assertEqual(len(sent_at), 9)
        gaps = [b - a for a, b in zip(sent_at, sent_at[1:])]
        for gap in gaps[:4]:                  # between normal frames: 10 ms
            self.assertGreaterEqual(gap, 0.0095)
        for gap in gaps[5:]:                  # between 0x42 frames: 2 ms
            self.assertGreaterEqual(gap, 0.0019)
            self.assertLess(gap, 0.0095)

    def test_queue_is_bounded_and_keeps_order(self):
        for i in range(CAN_TX_QUEUE_LEN):
            self.assertEqual(native_support.LIB.can_tx_enqueue(frame_to_net(0x00420300 | CAN_EFF_FLAG, struct.pack(">H", i), 2)), 0)
        self.assertEqual(native_support.LIB.can_tx_free(), 0)
        self.assertEqual(native_support.LIB.can_tx_enqueue(seq_frame(0)), -1, "full queue must refuse, not overwrite")
        seen = self.run_until_empty()
        self.assertEqual([struct.unpack(">H", f[2][:2])[0] for f in seen], list(range(CAN_TX_QUEUE_LEN)))

    def test_invalid_dlc_is_rejected_without_consuming_queue_slots(self):
        for dlc in (9, 0xFF):
            packet = bytearray(seq_frame(dlc))
            packet[4] = dlc
            with self.subTest(dlc=dlc):
                self.assertEqual(native_support.LIB.can_tx_enqueue(bytes(packet)), -1)
                self.assertEqual(native_support.LIB.can_tx_free(), CAN_TX_QUEUE_LEN)

    def test_full_interface_queue_keeps_the_frame_and_retries(self):
        filler = 0
        try:
            while True:
                self.can.send(bytes(16))
                filler += 1
        except BlockingIOError:
            pass
        self.assertGreater(filler, 0)
        self.assertEqual(native_support.LIB.can_tx_enqueue(seq_frame(7)), 0)
        wait = native_support.LIB.can_tx_service(self.fd)
        while wait != CAN_TX_RETRY_US:       # first the pacing time, then the failed write
            self.assertGreater(wait, 0)
            time.sleep(wait / 1e6)
            wait = native_support.LIB.can_tx_service(self.fd)
        self.assertEqual(native_support.LIB.can_tx_free(), CAN_TX_QUEUE_LEN - 1, "frame must stay queued")
        self.assertEqual(len(self.read_bus()), filler, "bus got only the filler")
        time.sleep(CAN_TX_RETRY_US / 1e6)
        self.assertEqual(native_support.LIB.can_tx_service(self.fd), -1)
        self.assertEqual(native_support.LIB.can_tx_free(), CAN_TX_QUEUE_LEN)
        frames = self.read_bus()
        self.assertEqual(len(frames), 1, "frame is sent exactly once")
        self.assertEqual(frames[0][2][:2], struct.pack(">H", 7))

    def test_hard_error_drops_the_frame_instead_of_blocking(self):
        self.assertEqual(native_support.LIB.can_tx_enqueue(seq_frame(1)), 0)
        self.assertEqual(native_support.LIB.can_tx_enqueue(seq_frame(2)), 0)
        wait = native_support.LIB.can_tx_service(-1)
        while wait > 0 and native_support.LIB.can_tx_free() < CAN_TX_QUEUE_LEN - 1:
            time.sleep(wait / 1e6)
            wait = native_support.LIB.can_tx_service(-1)
        self.assertEqual(native_support.LIB.can_tx_free(), CAN_TX_QUEUE_LEN - 1, "bad frame dropped, next one still queued")
        # the next frame is delivered normally
        frames = self.run_until_empty()
        self.assertEqual([f[2][:2] for f in frames], [struct.pack(">H", 2)])


