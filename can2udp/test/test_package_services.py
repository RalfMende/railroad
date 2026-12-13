"""Tests for the SRSEII package installation hook."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class TestPackageServices(unittest.TestCase):
    def emit_hook(self, root, name, subtarget="mt76x8", profile=""):
        makefile = root / ("emit-" + name + ".mk")
        makefile.write_text(
            f"TOPDIR := {root}\nINCLUDE_DIR := {root}/include\n"
            f"CONFIG_TARGET_SUBTARGET := {subtarget}\n"
            f"CONFIG_TARGET_PROFILE := {profile}\n"
            f"include {ROOT / 'Makefile'}\n"
            f"emit:\n\t$(info $(Package/can2udp/{name}))\n\t@:\n"
        )
        return subprocess.run(["make", "-s", "-f", str(makefile), "emit"], check=True,
                              capture_output=True, text=True).stdout

    def test_srseii_package_does_not_install_legacy_services_as_init_scripts(self):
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
            self.assertNotIn("/package/etc/init.d/ms2-loco-list", result.stdout)
            self.assertNotIn("/package/etc/init.d/clone-ms2-loco", result.stdout)
            self.assertNotIn("/etc/init.d/can2lan", result.stdout.splitlines())
            self.assertNotIn("/etc/init.d/cs2-core", result.stdout.splitlines())
            self.assertNotIn("/www/config/lokomotive.cs2", result.stdout.splitlines())
            self.assertNotIn("./files/can2lan.init", result.stdout)
            self.assertIn("./files/cs2-core.init_srse2_openwrt /package/etc/init.d/cs2-core",
                          result.stdout)
            self.assertIn("/package/usr/share/can2udp/ms2-loco-list.init", result.stdout)
            self.assertIn("/package/usr/share/can2udp/clone-ms2-loco.init", result.stdout)
            self.assertIn("/package/usr/share/can2udp/config/", result.stdout)
            self.assertNotIn("./files/maerklin/* /package/www/", result.stdout)

    def test_profiles_do_not_install_can2lan_init(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "include").mkdir()
            (root / "rules.mk").touch()
            (root / "include" / "package.mk").touch()
            variants = (
                ("", "", "cs2-core.init"),
                ("banana", "", "cs2-core.init_bpi"),
                ("bananapro", "", "cs2-core.init_bpi"),
                ("a5-v11", "", "cs2-core.init_slcan_a5v11"),
                ("carambola", "", "cs2-core.init_carambola"),
                ("onion_omega2p", "", "cs2-core.init_srse2_openwrt"),
                ("", "mt76x8", "cs2-core.init_srse2_openwrt"),
                ("onion_omega2p", "mt76x8", "cs2-core.init_srse2_openwrt"),
                ("tplink_tl-wr902ac-v3", "", "cs2-core.init_wr902ac"),
                ("tplink_tl-wr902ac-v3", "mt76x8", "cs2-core.init_wr902ac"),
                ("wr841", "", "cs2-core.init_slcan"),
            )
            for profile, subtarget, variant in variants:
                with self.subTest(profile=profile, subtarget=subtarget):
                    makefile = root / "test.mk"
                    makefile.write_text(
                        f"TOPDIR := {root}\nINCLUDE_DIR := {root}/include\n"
                        f"CONFIG_TARGET_PROFILE := {profile}\n"
                        f"CONFIG_TARGET_SUBTARGET := {subtarget}\n"
                        "INSTALL_DIR := install -d\nINSTALL_BIN := install\nCP := cp -a\n"
                        f"include {ROOT / 'Makefile'}\n"
                        "define test_install_rule\n.PHONY: package-test\npackage-test:\n"
                        "$(call Package/can2udp/install,/package)\nendef\n"
                        "$(eval $(test_install_rule))\n"
                    )
                    result = subprocess.run(["make", "-n", "-f", str(makefile), "package-test"],
                                            check=True, capture_output=True, text=True)
                    self.assertNotIn("./files/can2lan.init", result.stdout)
                    self.assertNotIn("/package/etc/init.d/can2lan", result.stdout)
                    core_installs = [line for line in result.stdout.splitlines()
                                     if line.endswith("/package/etc/init.d/cs2-core")]
                    self.assertTrue(core_installs)
                    self.assertIn(f"./files/{variant} /package/etc/init.d/cs2-core",
                                  core_installs[-1])
                    self.assertIn("./files/cs2-core.init-common /package/usr/share/can2udp/",
                                  result.stdout)
                    self.assertNotIn("/package/etc/init.d/clone-ms2-loco", result.stdout)
                    if "banana" in profile or "mt76x8" in subtarget:
                        self.assertIn("/package/usr/share/can2udp/clone-ms2-loco.init", result.stdout)

    def run_postinst(self, old_can2lan=False, live=False, running=(), pidof_error=None,
                     stop_error=None, chmod_error=False, existing_links=False, nested=None,
                     conflict=False, repeat=1, verify=None, upgrade=False,
                     subtarget="mt76x8", profile="", can2lan_pids="123 456"):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "include").mkdir()
            (root / "rules.mk").touch()
            (root / "include" / "package.mk").touch()
            for directory in ("etc/init.d", "etc/rc.d", "usr/bin", "usr/share/can2udp/config",
                              "www/betatest", "www/config/gleisbilder", "betatest"):
                (root / directory).mkdir(parents=True, exist_ok=True)
            for name in ("lokomotive.cs2", "gleisbilder/seite mit leerzeichen.cs2", "status.sr2"):
                config = root / "www/config" / name
                config.write_text("existing configuration\n")
                config.chmod(0o600)
            (root / "www/config/gleisbilder").chmod(0o700)
            defaults = root / "usr/share/can2udp/config"
            (defaults.parent / "copy-config-if-missing.sh").write_text(
                (ROOT / "files/copy-config-if-missing.sh").read_text())
            (defaults / "lokomotive.cs2").write_text("new default\n")
            (defaults / "new.sr2").write_text("new default sr2\n")
            (defaults / "gleisbilder").mkdir()
            (defaults / "gleisbilder/new.cs2").write_text("new default page\n")
            if existing_links:
                for name in ("www/betatest/cs2", "betatest/cs2"):
                    (root / name).symlink_to(root / "www/config")
            if nested is not None:
                (root / "www/config/config").symlink_to(nested)
            if conflict:
                (root / "www/betatest/cs2").mkdir()
                (root / "www/betatest/cs2/custom").write_text("keep\n")
            old_script = root / "etc/init.d/can2lan"
            if old_can2lan:
                old_script.write_text("existing custom service\n")
            for service in ("can2lan", "ms2-loco-list", "clone-ms2-loco"):
                for prefix in ("S99", "K10"):
                    (root / "etc/rc.d" / (prefix + service)).symlink_to("../init.d/" + service)
            rc = root / "etc/rc.common"
            rc.write_text('#!/bin/sh\nprintf "%s %s\\n" "$(basename "$1")" "$2" >> "$CALLS"\n'
                          '[ "$2" != stop ] || [ "$(basename "$1")" != "$STOP_ERROR" ]\n')
            commands = root / "commands"
            commands.mkdir()
            pidof = commands / "pidof"
            pidof.write_text('#!/bin/sh\n'
                             '[ "$1" != "$PIDOF_ERROR" ] || exit 2\n'
                             'case " $RUNNING " in *" $1 "*)\n'
                             '  if [ "$1" = can2lan ]; then printf "%s\\n" "$CAN2LAN_PIDS"; fi\n'
                             '  exit 0;; *) exit 1;; esac\n')
            pidof.chmod(0o755)
            if chmod_error:
                chmod = commands / "chmod"
                chmod.write_text('#!/bin/sh\ncase "$2" in *lokomotive.cs2) exit 1;; esac\n'
                                 'exec /bin/chmod "$@"\n')
                chmod.chmod(0o755)
            hook = root / "postinst-pkg"
            script = self.emit_hook(root, "postinst", subtarget, profile)
            if live:
                script = script.replace("${IPKG_INSTROOT}", str(root))
                script = script.replace(f'[ -z "{root}" ]', '[ -z "${IPKG_INSTROOT}" ]')
                script = ('kill() { printf "kill %s\\n" "$1" >> "$CALLS"; '
                          '[ "$STOP_ERROR" != can2lan ]; }\n' + script)
            hook.write_text(script)
            calls = root / "calls"
            env = dict(os.environ, IPKG_INSTROOT="" if live else str(root), CALLS=str(calls),
                       PATH=str(commands) + os.pathsep + os.environ["PATH"],
                       STOP_ERROR=stop_error or "", PIDOF_ERROR=pidof_error or "",
                       RUNNING=" ".join(running), CAN2LAN_PIDS=can2lan_pids)
            if upgrade:
                self.assertFalse(live)
                info = root / "usr/lib/opkg/info"
                info.mkdir(parents=True)
                (info / "can2udp.list").write_text(
                    "/www/config/lokomotive.cs2\n/www/config/status.sr2\n"
                    "/www/config/gleisbilder/seite mit leerzeichen.cs2\n"
                    "/www/config/missing.cs2\n/etc/init.d/can2lan\n"
                    "/www/config-other/keep.cs2\n")
                preinst = root / "preinst"
                preinst.write_text(self.emit_hook(root, "preinst"))
                originals = {name: (root / "www/config" / name).stat().st_ino
                             for name in ("lokomotive.cs2", "status.sr2",
                                          "gleisbilder/seite mit leerzeichen.cs2")}
                result = subprocess.run(["sh", str(preinst), "upgrade", "2.62.2"],
                                        env=env, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual((info / "can2udp.list").read_text(),
                                 "/etc/init.d/can2lan\n/www/config-other/keep.cs2\n")
                for name, inode in originals.items():
                    self.assertEqual((root / "www/config" / name).stat().st_ino, inode)
            for attempt in range(repeat):
                result = subprocess.run(["sh", str(hook)], env=env, capture_output=True, text=True)
                if attempt < repeat - 1:
                    self.assertEqual(result.returncode, 0, result.stderr)
            if verify:
                verify(root)
            if old_can2lan:
                self.assertEqual(old_script.read_text(), "existing custom service\n")
            links = list((root / "etc/rc.d").iterdir())
            modes = {name: (root / "www/config" / name).stat().st_mode & 0o777
                     for name in ("lokomotive.cs2", "gleisbilder/seite mit leerzeichen.cs2",
                                  "gleisbilder", "status.sr2")}
            return result, calls.read_text().splitlines() if calls.exists() else [], links, modes

    def test_existing_services_are_disabled_and_config_is_readable(self):
        result, calls, links, modes = self.run_postinst(old_can2lan=True, pidof_error="can2lan")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["cs2-core enable"])
        self.assertEqual(links, [])
        self.assertEqual(modes, {"lokomotive.cs2": 0o644,
                                 "gleisbilder/seite mit leerzeichen.cs2": 0o644,
                                 "gleisbilder": 0o711, "status.sr2": 0o644})

    def test_existing_config_is_preserved_and_missing_defaults_are_installed(self):
        def verify(root):
            config = root / "www/config"
            self.assertEqual((config / "lokomotive.cs2").read_text(), "existing configuration\n")
            self.assertEqual((config / "new.sr2").read_text(), "new default sr2\n")
            self.assertEqual((config / "gleisbilder/new.cs2").read_text(), "new default page\n")

        result, _, _, _ = self.run_postinst(repeat=2, verify=verify)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_upgrade_retains_previous_package_files_before_installing_defaults(self):
        def verify(root):
            config = root / "www/config"
            for name in ("lokomotive.cs2", "status.sr2",
                         "gleisbilder/seite mit leerzeichen.cs2"):
                self.assertEqual((config / name).read_text(), "existing configuration\n")
            self.assertFalse((root / "var/lib/can2udp/config-upgrade").exists())

        result, _, _, _ = self.run_postinst(upgrade=True, verify=verify)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_preinst_refuses_to_overwrite_existing_opkg_backup(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "include").mkdir()
            (root / "rules.mk").touch()
            (root / "include/package.mk").touch()
            (root / "www/config").mkdir(parents=True)
            (root / "www/config/lokomotive.cs2").write_text("configuration\n")
            backup = root / "www/config/lokomotive.cs2-opkg.backup"
            backup.write_text("existing backup\n")
            info = root / "usr/lib/opkg/info"
            info.mkdir(parents=True)
            (info / "can2udp.list").write_text("/www/config/lokomotive.cs2\n")
            hook = root / "preinst"
            hook.write_text(self.emit_hook(root, "preinst"))
            env = dict(os.environ, IPKG_INSTROOT=str(root))
            result = subprocess.run(["sh", str(hook)], env=env, capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Existing opkg configuration backup", result.stderr)
            self.assertEqual(backup.read_text(), "existing backup\n")
            self.assertEqual((info / "can2udp.list").read_text(), "/www/config/lokomotive.cs2\n")
            self.assertEqual((root / "www/config/lokomotive.cs2").read_text(), "configuration\n")

    def test_preinst_uses_opkg_root_when_instroot_is_unset(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "include").mkdir()
            (root / "rules.mk").touch()
            (root / "include/package.mk").touch()
            info = root / "usr/lib/opkg/info"
            info.mkdir(parents=True)
            (info / "can2udp.list").write_text("/www/config/lokomotive.cs2\n/etc/init.d/cs2-core\n")
            hook = root / "preinst"
            hook.write_text(self.emit_hook(root, "preinst"))
            env = dict(os.environ, PKG_ROOT=str(root) + "/")
            env.pop("IPKG_INSTROOT", None)
            result = subprocess.run(["sh", str(hook)], env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((info / "can2udp.list").read_text(), "/etc/init.d/cs2-core\n")

    def test_copy_does_not_replace_a_broken_symlink(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "default.cs2"
            source.write_text("default\n")
            target = root / "lokomotive.cs2"
            target.symlink_to("missing.cs2")
            result = subprocess.run(
                ["sh", str(ROOT / "files/copy-config-if-missing.sh"), str(source), str(target)],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(os.readlink(target), "missing.cs2")

    def test_cs2_core_is_enabled_without_an_existing_can2lan_service(self):
        result, calls, links, _ = self.run_postinst()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["cs2-core enable"])
        self.assertEqual(links, [])

    def test_banana_install_removes_clone_and_can2lan_autostart(self):
        for profile in ("banana", "bananapro"):
            with self.subTest(profile=profile):
                result, calls, links, _ = self.run_postinst(subtarget="", profile=profile)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, ["cs2-core enable"])
                self.assertEqual({link.name for link in links},
                                 {"S99ms2-loco-list", "K10ms2-loco-list"})

    def test_generic_install_removes_can2lan_autostart(self):
        result, calls, links, _ = self.run_postinst(subtarget="", profile="")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["cs2-core enable"])
        self.assertEqual({link.name for link in links},
                         {"S99ms2-loco-list", "K10ms2-loco-list",
                          "S99clone-ms2-loco", "K10clone-ms2-loco"})

    def test_live_install_stops_running_services_before_enabling_core(self):
        result, calls, links, _ = self.run_postinst(
            live=True, running=("clone-ms2-loco", "can2lan", "ms2-loco-list"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["clone-ms2-loco.init stop", "kill 123", "kill 456",
                                 "ms2-loco-list.init stop", "cs2-core enable"])
        self.assertEqual(links, [])

    def test_live_banana_install_stops_clone_and_can2lan(self):
        for profile in ("banana", "bananapro"):
            with self.subTest(profile=profile):
                result, calls, links, _ = self.run_postinst(
                    live=True, subtarget="", profile=profile,
                    running=("clone-ms2-loco", "can2lan"))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, ["clone-ms2-loco.init stop", "kill 123", "kill 456",
                                         "cs2-core enable"])
                self.assertEqual({link.name for link in links},
                                 {"S99ms2-loco-list", "K10ms2-loco-list"})

    def test_live_install_succeeds_when_services_are_not_running(self):
        result, calls, links, _ = self.run_postinst(live=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ["cs2-core enable"])
        self.assertEqual(links, [])

    def test_live_install_reports_process_check_failure(self):
        for service in ("clone-ms2-loco", "can2lan", "ms2-loco-list"):
            with self.subTest(service=service):
                result, calls, _, _ = self.run_postinst(live=True, pidof_error=service)
                self.assertEqual(result.returncode, 2)
                self.assertIn(f"Could not check {service} process", result.stderr)
                self.assertEqual(calls, [])

    def test_live_install_reports_failure_to_stop_service(self):
        for service in ("clone-ms2-loco", "can2lan", "ms2-loco-list"):
            with self.subTest(service=service):
                result, calls, _, _ = self.run_postinst(live=True, running=(service,),
                                                        stop_error=("can2lan" if service == "can2lan"
                                                                    else service + ".init"))
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(calls, ["kill 123" if service == "can2lan"
                                         else service + ".init stop"])

    def test_invalid_can2lan_pids_do_not_signal_a_process(self):
        for pids in ("", "0", "invalid"):
            with self.subTest(pids=pids):
                result, calls, _, _ = self.run_postinst(
                    live=True, running=("can2lan",), can2lan_pids=pids)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(calls, [])

    def test_install_reports_failure_to_change_config_permissions(self):
        result, calls, _, _ = self.run_postinst(chmod_error=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Could not update configuration permissions:", result.stderr)
        self.assertIn("lokomotive.cs2", result.stderr)
        self.assertEqual(calls, [])

    def test_repeated_install_removes_self_link_without_recreating_it(self):
        def verify(root):
            for name in ("www/betatest/cs2", "betatest/cs2"):
                self.assertTrue((root / name).is_symlink())
                self.assertEqual(os.readlink(root / name), "/www/config")
            self.assertFalse(os.path.lexists(root / "www/config/config"))

        result, _, _, _ = self.run_postinst(existing_links=True, nested="/www/config",
                                             repeat=2, verify=verify)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_install_preserves_unrelated_config_link(self):
        def verify(root):
            self.assertEqual(os.readlink(root / "www/config/config"), "../custom")

        result, _, _, _ = self.run_postinst(nested="../custom", verify=verify)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_install_does_not_replace_existing_betatest_directory(self):
        def verify(root):
            self.assertEqual((root / "www/betatest/cs2/custom").read_text(), "keep\n")
            self.assertFalse(os.path.lexists(root / "www/betatest/cs2/config"))

        result, calls, _, _ = self.run_postinst(conflict=True, verify=verify)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Cannot replace directory with configuration link", result.stderr)
        self.assertEqual(calls, [])
