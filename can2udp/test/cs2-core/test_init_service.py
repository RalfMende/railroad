"""Tests for the SRSEII cs2-core init script."""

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
