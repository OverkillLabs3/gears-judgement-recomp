"""Updates a stand-in package from a local server, on Linux an AppImage and on macOS an app: python3 updater_test.py"""

import hashlib
import http.server
import json
import os
import platform
import shutil
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

MAC = platform.system() == "Darwin"
HERE = Path(__file__).resolve().parent
NAME = "Game-0.5.1-macos.dmg" if MAC else f"Game-0.5.1-{platform.machine()}.AppImage"


class UpdaterTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = Path(tempfile.mkdtemp())
        cls.program = cls.folder / "updater_test"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", str(HERE / "updater_test.cpp"), "-o", str(cls.program)], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.folder)

    def setUp(self):
        self.work = Path(tempfile.mkdtemp(dir=self.folder))
        self.installed = self.package(self.work, "old")
        if MAC:
            self.package(self.work / "image", "new")
            subprocess.run(["hdiutil", "create", "-volname", "Game", "-srcfolder", self.work / "image", self.work / NAME], check=True, stdout=subprocess.DEVNULL)
            self.download = (self.work / NAME).read_bytes()
        else:
            self.download = b"new"
        self.release = {"tag_name": "game-v0.5.1", "assets": []}
        test = self

        class Server(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                body = json.dumps(test.release).encode() if self.path == "/repos/owner/game/releases/latest" else test.download
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *_):
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Server)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.address = f"http://127.0.0.1:{self.server.server_port}"
        self.offer(hashlib.sha256(self.download).hexdigest())

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()

    def package(self, folder, text):
        """An AppImage is one file here, an app a signed bundle; both say which version they are."""
        folder.mkdir(exist_ok=True)
        if not MAC:
            (folder / "Game.AppImage").write_text(text)
            return folder / "Game.AppImage"
        app = folder / "Game.app"
        (app / "Contents/MacOS").mkdir(parents=True)
        (app / "Contents/Resources/launcher").mkdir(parents=True)
        shutil.copy(self.program, app / "Contents/MacOS/Game")
        (app / "Contents/Resources/version").write_text(text)
        (app / "Contents/Info.plist").write_text(
            '<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>Game</string>'
            "<key>CFBundleIdentifier</key><string>test.game</string><key>CFBundlePackageType</key><string>APPL</string></dict></plist>")
        subprocess.run(["codesign", "--force", "--sign", "-", app], check=True, stderr=subprocess.DEVNULL)
        return app

    def offer(self, digest, name=NAME):
        url = f"{self.address}/owner/game/releases/download/game-v0.5.1/{name}"
        self.release["assets"] = [{"browser_download_url": url, "digest": "sha256:" + digest, "size": len(self.download)}]

    def update(self, version="0.5.0"):
        environment = dict(os.environ, APPIMAGE=str(self.installed), LAUNCHER_DATA=str(self.installed / "Contents/Resources/launcher"))
        return subprocess.run([self.program, version, self.address], env=environment, check=True, capture_output=True, text=True).stdout.strip()

    def content(self):
        return (self.installed / "Contents/Resources/version" if MAC else self.installed).read_text()

    def left(self):
        return sorted(p.name for p in self.work.iterdir() if p.name.startswith("Game.a") or p.name.startswith("Game.A"))

    def test_installs_a_newer_version(self):
        self.assertEqual(self.update(), "installed 0.5.1")
        self.assertEqual(self.content(), "new")
        self.assertEqual(self.left(), [self.installed.name])
        if MAC:
            subprocess.run(["codesign", "--verify", "--deep", "--strict", self.installed], check=True)
        else:
            self.assertTrue(os.access(self.installed, os.X_OK))

    def test_refuses_a_wrong_checksum(self):
        self.offer("0" * 64)
        self.assertIn("checksum", self.update())
        self.assertEqual(self.content(), "old")
        self.assertEqual(self.left(), [self.installed.name])

    def test_refuses_a_broken_package(self):
        if not MAC:
            self.skipTest("an AppImage is only checked by its checksum")
        self.download = b"no disk image"
        self.offer(hashlib.sha256(self.download).hexdigest())
        self.assertIn("Nothing was changed", self.update())
        self.assertEqual(self.content(), "old")

    def test_same_version(self):
        self.assertEqual(self.update("0.5.1"), "nothing newer")

    def test_release_without_a_package_for_this_system(self):
        self.offer("0" * 64, "Game-0.5.1-win64.zip")
        self.assertEqual(self.update(), "0.5.1 without a package")

    def test_folder_that_cannot_be_written(self):
        if not MAC:
            self.skipTest("covered by the failing rename")
        self.work.chmod(0o555)
        try:
            self.assertEqual(self.update(), "0.5.1 cannot replace this")
        finally:
            self.work.chmod(0o755)


if __name__ == "__main__":
    unittest.main()
