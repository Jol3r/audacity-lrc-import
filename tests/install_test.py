"""Offline Windows PowerShell 5.1 tests for a reviewed, unpacked release.

    python tests/install_test.py <unpacked-package-directory>

Only run this against a trusted installer. The preflight checks its test-mode
interface. They cannot sandbox arbitrary PowerShell code.
"""

import configparser
from datetime import datetime
import json
import ntpath
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET


DLL = "platform/windows/x86_64/lrc_import.dll"
PAYLOAD = ("manifest.json", "main.js", "lrc.js", DLL)
PACKAGE = PAYLOAD + ("Install.cmd", "Install.ps1", "SHA256SUMS.txt")
ACTION = "action://extensions/lrc-lyrics-import?action=import-lrc"
CHORD = "Ctrl+Alt+Shift+L"
MODULE_PATH = "AUDACITY_MODULES_PATH"
USER_ACTION = "action://test/keep?x=1&y=2"


def put(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode("utf-8"))


def normal(path):
    return ntpath.normcase(ntpath.normpath(str(path)))


def powershell(script, *args):
    exe = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    return subprocess.run(
        [str(exe), "-NoProfile", "-NonInteractive", "-File", str(script), *map(str, args)],
        cwd=script.parent, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, timeout=60, creationflags=subprocess.CREATE_NO_WINDOW,
    )


def preflight(package, scratch):
    for name in PACKAGE:
        if not (package / name).is_file():
            raise ValueError("Missing release file: " + name)
    source = (package / "Install.ps1").read_bytes()
    code = source.decode("utf-8-sig").lower()
    for marker in ("$testroot", "audacity4.running", "fail-after-config"):
        if marker not in code:
            raise ValueError("Refusing to run installer without test marker " + marker)
    # Parse, never invoke, the installer during the interface check. An ordinary
    # variable called $TestRoot inside a function is not a script parameter.
    probe = scratch / "check-parameter.ps1"
    put(probe, r"""
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSVersion.Major -ne 5 -or $PSVersionTable.PSVersion.Minor -ne 1) { exit 2 }
$tokens = $null
$errorsFound = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile(
    $args[0], [ref]$tokens, [ref]$errorsFound)
if ($errorsFound.Count -ne 0 -or !$ast.ParamBlock) { exit 3 }
$testParams = @($ast.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'TestRoot' })
if ($testParams.Count -ne 1) { exit 4 }
exit 0
""")
    result = powershell(probe, package / "Install.ps1")
    if result.returncode:
        raise ValueError("Cannot confirm PowerShell 5.1 and script-level -TestRoot, "
                         "refusing to run installer. Check exit %d: %r" %
                         (result.returncode, result.stdout[-1200:]))
    return source


class InstallTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="case-", dir=self.scratch)
        self.addCleanup(tmp.cleanup)
        base = Path(tmp.name)
        self.package = base / "安装 包 [LRC]!"
        for name in PACKAGE:
            dest = self.package / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(self.release / name, dest)
        self.root = base / "试 用"
        self.root.mkdir()
        local = self.root / "LocalAppData/Audacity/Audacity4"
        self.install = local / "extensions/lrc-lyrics-import"
        self.dll = self.install / DLL
        self.xml = local / "shortcuts.xml"
        self.ini = self.root / "AppData/Audacity/Audacity4.ini"
        self.envfile = self.root / (MODULE_PATH + ".txt")
        self.backups = local / "lrc-lyrics-import-backup"

    def launch(self, success=True):
        installer = self.package / "Install.ps1"
        if installer.read_bytes() != self.reviewed:
            self.fail("Install.ps1 changed since the test-mode preflight")
        result = powershell(installer, "-TestRoot", self.root)
        self.assertEqual(result.returncode == 0, success,
                         "Unexpected installer exit %d: %r" %
                         (result.returncode, result.stdout[-2400:]))

    def snapshot(self):
        # Backups and logs outside active installation files may remain.
        paths = [self.xml, self.ini, self.envfile] + [self.install / n for n in PAYLOAD]
        return {file: file.read_bytes() if file.is_file() else None for file in paths}

    def expect_failure(self):
        before = self.snapshot()
        self.launch(False)
        for file, old in before.items():
            new = file.read_bytes() if file.is_file() else None
            self.assertTrue(new == old, "Changed on failure: " + str(file))

    def check_installed(self):
        for name in PAYLOAD:
            self.assertTrue((self.install / name).read_bytes() == (self.package / name).read_bytes(),
                            "Missing or mismatched payload: " + name)
        raw = self.envfile.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"))
        paths = [normal(p) for p in raw.decode("utf-8").strip().split(";") if p]
        self.assertEqual(paths.count(normal(self.dll.parent)), 1, paths)

        ini = configparser.ConfigParser(interpolation=None)
        ini.read_string(self.ini.read_text(encoding="utf-8-sig"))
        self.assertEqual(ini["Module"]["lrc_import"], "1")
        self.assertEqual(normal(ini["ModulePath"]["lrc_import"]), normal(self.dll))
        stamp = datetime.fromtimestamp(self.dll.stat().st_mtime).isoformat(timespec="seconds")
        self.assertEqual(ini["ModuleDateTime"]["lrc_import"], stamp)

        xml = ET.parse(self.xml).getroot()
        self.assertEqual(xml.tag, "Shortcuts")
        entries = xml.findall("SC")
        self.assertEqual([e.findtext("seq") for e in entries if e.findtext("key") == ACTION],
                         [CHORD])
        self.assertEqual([e.findtext("key") for e in entries if e.findtext("seq") == CHORD],
                         [ACTION])
        return paths, ini, xml

    def seed(self, chord="Alt+F7"):
        put(self.xml, '<?xml version="1.0" encoding="UTF-8"?>\r\n'
            '<Shortcuts>\r\n  <!-- 用户设置 -->\r\n'
            '  <SC><key>action://test/keep?x=1&amp;y=2</key>'
            '<seq>' + chord + '</seq><autorepeat>1</autorepeat></SC>\r\n'
            '</Shortcuts>\r\n')
        put(self.ini, "[General]\r\n; 保留此注释\r\nlabel=自定义 %1\r\n"
            "[Module]\r\nother=3\r\nlrc_import=4\r\n"
            "[ModulePath]\r\nother=X:/old/module.dll\r\nlrc_import=X:/previous.dll\r\n"
            "[ModuleDateTime]\r\nother=2001-07-15T12:15:24\r\nlrc_import=2000-01-01T00:00:00\r\n"
            "[AudioIO]\r\nPlaybackVolume=0.65\r\n")
        put(self.envfile, r"X:\Keep;X:\Two Words")

    def test_fresh_and_reinstall(self):
        for attempt in (1, 2):
            with self.subTest(attempt=attempt):
                self.launch()
                paths, _, _ = self.check_installed()
                self.assertEqual(paths, [normal(self.dll.parent)])
                if attempt == 1:
                    state = {p: p.stat().st_mtime_ns for p in self.root.rglob('*') if p.is_file()}
                else:
                    self.assertEqual(state, {p: p.stat().st_mtime_ns for p in self.root.rglob('*') if p.is_file()})

    def test_cmd_entry(self):
        cmd = self.package / "Install.cmd"
        if cmd.read_bytes() != (self.release / "Install.cmd").read_bytes():
            self.fail("Batch entry changed")
        self.assertIn(b"-TestRoot", cmd.read_bytes())
        result = subprocess.run(
            [os.environ["COMSPEC"], "/d", "/c", "Install.cmd", "--test", str(self.root)],
            cwd=self.package, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
        self.assertEqual(result.returncode, 0, result.stdout[-800:])
        self.check_installed()

    def test_previous_version_and_backup(self):
        self.seed()
        previous = self.install / "main.js"
        put(previous, "// old")
        original = {f: f.read_bytes() for f in (self.xml, self.ini, previous)}
        self.launch()
        self.check_installed()
        backup, = self.backups.iterdir()
        for old, data in original.items():
            self.assertEqual((backup / old.name).read_bytes(), data)
        env = json.loads((backup / "env-AUDACITY_MODULES_PATH.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(env["value"], r"X:\Keep;X:\Two Words")

    def test_existing_bom_and_self_closing_xml(self):
        self.ini.parent.mkdir(parents=True)
        self.ini.write_bytes("[General]\nkey=测试\n".encode("utf-8-sig"))
        put(self.xml, "<Shortcuts />")
        self.launch()
        self.assertTrue(self.ini.read_bytes().startswith(b"\xef\xbb\xbf"))
        _, ini, _ = self.check_installed()
        self.assertEqual(ini["General"]["key"], "测试")

    def test_broken_xml_or_dtd(self):
        for bad in ("<Shortcuts>", "<Wrong/>", '<!DOCTYPE x><Shortcuts/>'):
            put(self.xml, bad)
            self.expect_failure()

    def test_conflict_second_sequence(self):
        put(self.xml, "<Shortcuts><SC><key>other</key><seq>F1</seq>"
            "<seq>Ctrl+Shift+Alt+L</seq></SC></Shortcuts>")
        self.expect_failure()

    def test_previously_failed_module(self):
        self.launch()
        put(self.ini, self.ini.read_text().replace("lrc_import=1\n", "lrc_import=3\n"))
        self.expect_failure()

    def test_unknown_dll(self):
        put(self.dll.parent / 'other.dll', 'unrelated')
        self.expect_failure()

    def test_preserve_existing_settings(self):
        self.seed()
        self.launch()
        paths, ini, xml = self.check_installed()
        self.assertEqual([p for p in paths if p != normal(self.dll.parent)],
                         [normal(r"X:\Keep"), normal(r"X:\Two Words")])
        self.assertEqual(ini["General"]["label"], "自定义 %1")
        self.assertIn("; 保留此注释", self.ini.read_text(encoding="utf-8-sig"))
        self.assertEqual(ini["AudioIO"]["PlaybackVolume"], "0.65")
        self.assertEqual(ini["Module"]["other"], "3")
        self.assertEqual(ini["ModulePath"]["other"], "X:/old/module.dll")
        self.assertEqual(ini["ModuleDateTime"]["other"], "2001-07-15T12:15:24")
        self.assertIn("<!-- 用户设置 -->", self.xml.read_text(encoding="utf-8-sig"))
        kept = [e for e in xml.findall("SC") if e.findtext("key") == USER_ACTION]
        self.assertEqual(len(kept), 1)
        self.assertEqual(kept[0].findtext("seq"), "Alt+F7")
        self.assertEqual(kept[0].findtext("autorepeat"), "1")

    def test_equivalent_path(self):
        put(self.envfile, "X:\\Keep;" + str(self.dll.parent).upper() + "\\")
        self.launch()
        paths, _, _ = self.check_installed()
        self.assertCountEqual(paths, [normal(r"X:\Keep"), normal(self.dll.parent)])

    def test_shortcut_conflict(self):
        self.seed(CHORD)
        self.expect_failure()

    def test_running(self):
        put(self.root / "Audacity4.running", "")
        self.expect_failure()

    def test_rollback_fresh(self):
        put(self.root / "fail-after-config", "")
        self.expect_failure()
        self.assertTrue(list(self.backups.glob("*/env-AUDACITY_MODULES_PATH.json")))

    def test_rollback_upgrade(self):
        self.seed()
        for name in PAYLOAD:
            dst = self.install / name
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(self.package / name, dst)
        manifest = self.install / "manifest.json"
        previous = json.loads(manifest.read_text(encoding="utf-8-sig"))
        previous["version"] = "0.0.1"
        put(manifest, json.dumps(previous))
        put(self.install / "main.js", "// previous version\n")
        put(self.install / "lrc.js", "// previous parser\n")
        old_stamp = int(datetime(2000, 1, 1).timestamp())
        os.utime(self.dll, (old_stamp, old_stamp))
        put(self.root / "fail-after-config", "")
        self.expect_failure()
        self.assertEqual(int(self.dll.stat().st_mtime), old_stamp)
        self.assertTrue(list(self.backups.glob("*/main.js")))

    def test_missing_dll(self):
        (self.package / DLL).unlink()
        self.expect_failure()

    def test_modified_payload(self):
        for name in PAYLOAD:
            with self.subTest(file=name):
                path = self.package / name
                old = path.read_bytes()
                try:
                    path.write_bytes(old + b" ")
                    self.expect_failure()
                finally:
                    path.write_bytes(old)

    def test_missing_checksums(self):
        (self.package / "SHA256SUMS.txt").unlink()
        self.expect_failure()


def main():
    if os.name != "nt" or len(sys.argv) != 2:
        sys.exit("Windows: python tests/install_test.py <trusted unpacked release directory>")
    InstallTests.release = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="lrc-") as scratch:
        InstallTests.scratch = Path(scratch)
        InstallTests.reviewed = preflight(InstallTests.release, InstallTests.scratch)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(InstallTests)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
        return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
