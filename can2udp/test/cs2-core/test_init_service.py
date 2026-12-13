"""Tests for the cs2-core init scripts."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
INIT = ROOT / "files" / "cs2-core.init_srse2_openwrt"


class TestCs2CoreInit(unittest.TestCase):
    def run_start(self, can_exists, config_exists=True):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            commands = root / "bin"
            commands.mkdir()
            config = root / "config"
            if config_exists:
                config.mkdir()
            init = root / "cs2-core"
            init.write_text(INIT.read_text().replace("/www/config/", str(config) + "/"))
            log = root / "calls"
            for name in ("ifconfig", "omega2-ctrl", "slcand", "sleep", "cs2-core"):
                command = commands / name
                command.write_text(
                    '#!/bin/sh\nprintf "%s\\n" "$(basename "$0") $*" >> "$CALLS"\n'
                    'if [ "$(basename "$0")" = ifconfig ] && [ "$#" = 1 ]; then\n'
                    '    exit "$CAN_MISSING"\nfi\n'
                )
                command.chmod(0o755)
            env = dict(os.environ, PATH=str(commands) + os.pathsep + os.environ["PATH"],
                       CALLS=str(log), CAN_MISSING="0" if can_exists else "1")
            result = subprocess.run(["sh", "-c", '. "$1"; start', "sh", str(init)],
                                    env=env, capture_output=True, text=True)
            return result, log.read_text().splitlines()

    def test_existing_can_interface_is_reused(self):
        result, calls = self.run_start(can_exists=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, [
            "ifconfig can0",
            "ifconfig can0 up",
            "cs2-core -t30 -mc /www/config -b wlan0,br-lan",
        ])

    def test_missing_can_interface_is_initialized(self):
        result, calls = self.run_start(can_exists=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, [
            "ifconfig can0",
            "omega2-ctrl gpiomux set uart1 uart",
            "slcand -S 500000 /dev/ttyS1 can0",
            "sleep 1",
            "ifconfig can0 up",
            "cs2-core -t30 -mc /www/config -b wlan0,br-lan",
        ])

    def test_missing_config_is_reported_without_starting_core(self):
        result, calls = self.run_start(can_exists=True, config_exists=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Missing configuration directory", result.stderr)
        self.assertFalse(any(call.startswith("cs2-core ") for call in calls))


class TestCs2CoreBoardInit(unittest.TestCase):
    def run_start(self, variant, config_exists=True, fail_command="", maecan_exists=False):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            commands = root / "bin"
            commands.mkdir()
            config = root / "config"
            if config_exists:
                config.mkdir()
            maecan = root / "maecan"
            if maecan_exists:
                maecan.mkdir()
            common = root / "common"
            common.write_text((ROOT / "files/cs2-core.init-common").read_text().replace(
                "/www/config/", str(config) + "/"))
            init = root / "init"
            init.write_text((ROOT / "files" / variant).read_text()
                            .replace("/usr/share/can2udp/cs2-core.init-common", str(common))
                            .replace("/usr/sbin/ip", str(commands / "ip"))
                            .replace("/sbin/ip", str(commands / "ip"))
                            .replace("/www/MaeCAN-Server/", str(maecan) + "/"))
            log = root / "calls"
            log.touch()
            for name in ("ip", "io", "insmod", "slcand", "sleep", "cs2-core", "can2udp"):
                command = commands / name
                command.write_text(
                    '#!/bin/sh\nprintf "%s\\n" "$(basename "$0") $*" >> "$CALLS"\n'
                    '[ "$(basename "$0")" != "$FAIL_COMMAND" ]\n'
                )
                command.chmod(0o755)
            env = dict(os.environ, PATH=str(commands) + os.pathsep + os.environ["PATH"],
                       CALLS=str(log), FAIL_COMMAND=fail_command)
            result = subprocess.run(["sh", "-c", '. "$1"; start', "sh", str(init)],
                                    env=env, capture_output=True, text=True)
            return result, log.read_text().splitlines()

    def test_board_variants_initialize_can_and_start_core(self):
        variants = {
            "cs2-core.init": [
                "ip link set can0 up type can bitrate 250000 restart-ms 10"],
            "cs2-core.init_bpi": [
                "ip link set can0 up type can bitrate 250000 restart-ms 10"],
            "cs2-core.init_carambola": [
                "insmod mcp2515-banged gpios=6,5,4,3,14",
                "ip link set can0 up type can bitrate 250000 restart-ms 10"],
            "cs2-core.init_slcan": [
                "io -4 -o 0x18040000 0x00000008", "io -4 -a 0x18040000 0xfffffffa",
                "io -4 0x18040068 0x00030000", "io -4 -o 0x1804002c 0x0000004f",
                "io -4 -o 0x18040008 0x00000004", "slcand -S 500000 /dev/ttyATH0 can0",
                "sleep 1", "ip link set can0 up type can"],
            "cs2-core.init_slcan_a5v11": [
                "slcand -S 500000 /dev/ttyUSB0 can0", "sleep 1",
                "ip link set can0 up type can"],
        }
        for variant, expected in variants.items():
            with self.subTest(variant=variant):
                result, calls = self.run_start(variant)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, expected + ["cs2-core -m -c /www/config -b br-lan"])

    def test_failed_setup_or_missing_config_does_not_start_core(self):
        for variant, failed_command in (
            ("cs2-core.init", "ip"),
            ("cs2-core.init_bpi", "ip"),
            ("cs2-core.init_carambola", "insmod"),
            ("cs2-core.init_slcan", "io"),
            ("cs2-core.init_slcan_a5v11", "slcand"),
        ):
            with self.subTest(variant=variant, failure="setup"):
                result, calls = self.run_start(variant, fail_command=failed_command)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(any(call.startswith("cs2-core ") for call in calls))
            with self.subTest(variant=variant, failure="config"):
                result, calls = self.run_start(variant, config_exists=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Missing configuration directory", result.stderr)
                self.assertFalse(any(call.startswith("cs2-core ") for call in calls))

    def test_wr902ac_keeps_core_disabled_and_optional_maecan_gateway(self):
        for installed in (False, True):
            with self.subTest(maecan_installed=installed):
                result, calls = self.run_start("cs2-core.init_wr902ac", maecan_exists=installed)
                expected = ["ip link add dev vcan0 type vcan", "ip link set up vcan0"]
                if installed:
                    expected.append("can2udp -l 15734 -d 15733 -b 127.0.0.1")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, expected)

    def test_stop_rejects_invalid_pid_without_signalling(self):
        for pid in ("", "0", "0001", "invalid"):
            with self.subTest(pid=pid), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                pidfile = root / "cs2-core.pid"
                pidfile.write_text(pid)
                common = root / "common"
                common.write_text((ROOT / "files/cs2-core.init-common").read_text().replace(
                    "/var/run/cs2-core.pid", str(pidfile)))
                result = subprocess.run(
                    ["sh", "-c", 'kill() { echo unexpected-signal; }; . "$1"; stop',
                     "sh", str(common)], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Invalid cs2-core PID", result.stderr)
                self.assertNotIn("unexpected-signal", result.stdout)
