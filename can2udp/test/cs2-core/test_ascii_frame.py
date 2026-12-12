"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestAsciiFrame(unittest.TestCase):
    def setUp(self):
        self.gw = Gateway(self)
        start = self.gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00000301)

    def test_secondary_tcp_ascii_command_is_handled(self):
        client = self.gw.connect_ascii()
        client.sendall(b"get loco list;")
        client.settimeout(3)
        response = bytearray()
        while not response.endswith(b"\n"):
            chunk = client.recv(4096)
            self.assertTrue(chunk, "connection closed before the response was complete")
            response.extend(chunk)
        self.assertTrue(response.startswith(b"get loco listok;"))
        self.assertIn(b"111 088-1 DB AG;", response)

    def test_icon_name_for_known_and_unknown_locomotives(self):
        client = self.gw.connect_ascii()
        client.settimeout(3)
        for name, icon in ((b"111 088-1 DB AG", b"BR 111;"),
                           (b"unknown locomotive", b"")):
            with self.subTest(name=name):
                client.sendall(b"get loco icon name;" + name + b";")
                response = bytearray()
                while not response.endswith(b"\n"):
                    chunk = client.recv(4096)
                    self.assertTrue(chunk, "connection closed before the response was complete")
                    response.extend(chunk)
                self.assertEqual(response, b"get loco icon name;" + name + b"ok;" + icon + b"\n")
