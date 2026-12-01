"""Exercise read-only DRM capture using fake kernel ioctls and a real TCP client."""
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from check_capture_api10 import validate


class DrmBinaryTests(unittest.TestCase):
    def test_architecture_and_read_only_dependencies(self):
        for arch, bits, machine in (("arm64", 64, 183), ("armv7", 32, 40)):
            with self.subTest(architecture=arch):
                path = ROOT / "resources/capture" / ("harmonycast_capture_drm_" + arch)
                self.assertEqual(validate(path, bits, machine, {"libc.so"}, set()), 0)


@unittest.skipIf(os.name == "nt", "Device capture is a POSIX service")
class DrmCaptureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("clang") or shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("C compiler unavailable")
        cls.temporary = tempfile.TemporaryDirectory(prefix="hc-drm-test-")
        cls.binary = Path(cls.temporary.name) / "capture"
        miniz = ROOT / "third_party/miniz"
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-DHC_CAPTURE_DRM_TEST",
                        "-DMINIZ_NO_STDIO", "-DMINIZ_NO_TIME", "-DMINIZ_NO_ZLIB_APIS", "-DMINIZ_NO_INFLATE_APIS",
                        "-I" + str(ROOT / "tests/fixtures"), "-I" + str(miniz), str(ROOT / "native/capture_server_drm.c"),
                        str(ROOT / "tests/fixtures/capture_drm_stubs.c"), str(miniz / "miniz.c"), str(miniz / "miniz_tdef.c"),
                        "-o", str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def capture(self, mode="rgba", rotation=0, max_size=1280):
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        width, height = (3, 2) if rotation % 2 else (2, 3)
        if mode == "compressible":
            width = height = 64
        process = subprocess.Popen([str(self.binary), "-p", str(port), "-w", str(width), "-h", str(height),
                                    "-r", str(rotation), "-m", str(max_size)], stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, env=dict(os.environ, HC_DRM_MODE=mode))
        try:
            deadline = time.monotonic() + 2
            connection = None
            while connection is None and process.poll() is None:
                try:
                    connection = socket.create_connection(("127.0.0.1", port), timeout=0.2)
                except OSError:
                    if time.monotonic() > deadline:
                        self.fail("DRM capture did not open a listener")
                    time.sleep(0.01)
            data = bytearray()
            if connection is not None:
                with connection:
                    connection.settimeout(1)
                    while len(data) < 32 or len(data) < 32 + struct.unpack("!8I", data[:32])[4]:
                        chunk = connection.recv(65536)
                        if not chunk:
                            break
                        data.extend(chunk)
                length = 32 + struct.unpack("!8I", data[:32])[4] if len(data) >= 32 else 0
                data = data[:length]
            _, log = process.communicate(timeout=2)
            return bytes(data), log.decode()
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate()

    def test_pixels_and_padded_stride(self):
        data, log = self.capture()
        self.assertEqual(struct.unpack("!8I", data[:32]), (0x48435232, 2, 3, 8, 24, 2, 3, 0))
        self.assertEqual(data[32:40], bytes((255, 0, 0, 255, 0, 255, 0, 255)))
        self.assertIn("DRM resources released", log)

    def test_rotated_pixels_keep_touch_coordinates(self):
        data, _ = self.capture(rotation=1)
        self.assertEqual(struct.unpack("!8I", data[:32]), (0x48435232, 3, 2, 12, 24, 3, 2, 0))
        self.assertEqual(data[32:44], bytes((0, 0, 0, 255, 0, 0, 255, 255, 255, 0, 0, 255)))

    def test_other_rotations(self):
        for rotation, color in ((2, (255, 255, 0, 255)), (3, (0, 255, 0, 255))):
            with self.subTest(rotation=rotation):
                data, _ = self.capture(rotation=rotation)
                self.assertEqual(data[32:36], bytes(color))

    def test_pixel_formats_offsets_and_optional_sync(self):
        for mode in ("bgra", "offset", "no-sync"):
            with self.subTest(mode=mode):
                data, log = self.capture(mode)
                self.assertEqual(data[32:36], bytes((0, 0, 255, 255)) if mode == "bgra" else bytes((255, 0, 0, 255)))
                self.assertIn("DRM resources released", log)

    def test_scaled_frame_keeps_source_dimensions(self):
        data, _ = self.capture(max_size=1)
        self.assertEqual(struct.unpack("!8I", data[:32]), (0x48435232, 1, 1, 4, 4, 2, 3, 0))

    def test_compressed_frame_preserves_every_pixel(self):
        data, _ = self.capture("compressible")
        magic, width, height, stride, length, source_width, source_height, rotation = struct.unpack("!8I", data[:32])
        self.assertEqual((magic, width, height, stride, source_width, source_height, rotation),
                         (0x48435233, 64, 64, 256, 64, 64, 0))
        self.assertEqual(len(data) - 32, length)
        self.assertLess(length, 64 * 64 * 4)
        self.assertEqual(zlib.decompress(data[32:]), b"\x00\x00\x00\xff" * (64 * 64))

    def test_unsupported_devices_fail_before_listening(self):
        for mode in ("denied", "no-screen", "multiple-planes", "too-many-planes", "bad-stride", "compressed",
                     "no-handle", "unsupported-format", "oversize", "short-buffer", "export-fail", "map-fail"):
            with self.subTest(mode=mode):
                data, log = self.capture(mode)
                self.assertEqual(data, b"")
                self.assertNotIn("DRM capture ready", log)
                self.assertIn("DRM resources released", log)


if __name__ == "__main__":
    unittest.main()
