"""Tests for the SRSEII package installation hook."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class TestPackageServices(unittest.TestCase):
    def test_srseii_package_does_not_install_can2lan_as_a_conffile(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "include").mkdir()
            (root / "rules.mk").touch()
            (root / "include" / "package.mk").touch()
            makefile = root / "test.mk"
            makefile.write_text(
                f"TOPDIR := {root}\nINCLUDE_DIR := {root}/include\n"
                "CONFIG_TARGET_SUBTARGET := mt76x8\n"
                "INSTALL_DIR := install -d\nINSTALL_BIN := install\nCP := cp -a\n"
                f"include {ROOT / 'Makefile'}\n"
                "define test_install_rule\n.PHONY: package-test\npackage-test:\n"
                "$(call Package/can2udp/install,/package)\nendef\n"
                "$(eval $(test_install_rule))\n"
                "conffiles:\n\t$(info $(Package/can2udp/conffiles))\n\t@:\n"
            )
            result = subprocess.run(["make", "-n", "-f", str(makefile), "package-test", "conffiles"],
                                    check=True, capture_output=True, text=True)
            self.assertNotIn("/package/etc/init.d/can2lan", result.stdout)
            self.assertNotIn("/etc/init.d/can2lan", result.stdout.splitlines())
            self.assertIn("/package/usr/share/can2udp/can2lan.init", result.stdout)

    def run_postinst(self, old_can2lan):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "include").mkdir()
            (root / "rules.mk").touch()
            (root / "include" / "package.mk").touch()
            for directory in ("etc/init.d", "etc/rc.d", "usr/bin", "www/betatest", "betatest"):
                (root / directory).mkdir(parents=True, exist_ok=True)
            old_script = root / "etc/init.d/can2lan"
            if old_can2lan:
                old_script.write_text("existing custom service\n")
            rc = root / "etc/rc.common"
            rc.write_text('#!/bin/sh\nprintf "%s %s\\n" "$(basename "$1")" "$2" >> "$CALLS"\n')
            hook = root / "postinst-pkg"
            makefile = root / "test.mk"
            makefile.write_text(
                f"TOPDIR := {root}\nINCLUDE_DIR := {root}/include\n"
                "CONFIG_TARGET_SUBTARGET := mt76x8\n"
                f"include {ROOT / 'Makefile'}\n"
                "emit:\n\t$(info $(Package/can2udp/postinst))\n\t@:\n"
            )
            generated = subprocess.run(["make", "-s", "-f", str(makefile), "emit"], check=True,
                                       capture_output=True, text=True)
            hook.write_text(generated.stdout)
            calls = root / "calls"
            env = dict(os.environ, IPKG_INSTROOT=str(root), CALLS=str(calls))
            result = subprocess.run(["sh", str(hook)], env=env, capture_output=True, text=True)
            if old_can2lan:
                self.assertEqual(old_script.read_text(), "existing custom service\n")
            return result, calls.read_text().splitlines() if calls.exists() else []

    def test_existing_can2lan_is_disabled_before_cs2_core_is_enabled(self):
        result, calls = self.run_postinst(old_can2lan=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["can2lan disable", "cs2-core enable"])

    def test_cs2_core_is_enabled_without_an_existing_can2lan_service(self):
        result, calls = self.run_postinst(old_can2lan=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["cs2-core enable"])
