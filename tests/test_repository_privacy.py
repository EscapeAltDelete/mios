"""Reject private device material in tracked source without printing matched values."""
from pathlib import Path
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]


class RepositoryPrivacy(unittest.TestCase):
    def test_tracked_files_contain_no_private_device_material(self):
        paths = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode().split("\0")
        patterns = {
            "private network address": r"(?<![\d.])(?:192\.168\.\d{1,3}\.\d{1,3}|10\.\d{1,3}\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})(?![\d.])",
            "personal host path": r"(?:[A-Za-z]:[\\/]+Users[\\/]+[^\\/\s]+|/Users/[A-Za-z0-9._-]+(?:/|$)|/home/[A-Za-z0-9._-]+(?:/|$))",
            "private key payload": r"-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----",
            "literal device identifier": r"\b(?:UDID|serial_number|SerialNumber)\s*[:=]\s*[\"'][A-Za-z0-9-]{12,}",
        }
        forbidden = {"credentials", "research", "diagnostics", "benchmarks", "results", "logs", "artifacts", "archive"}
        for name in filter(None, paths):
            path = ROOT / name
            with self.subTest(path=name):
                self.assertNotIn(Path(name).parts[0], forbidden)
                self.assertNotIn(path.suffix.lower(), {".raw", ".mios", ".etl", ".pcap", ".pcapng", ".dmp", ".pem", ".key", ".enc", ".yuv", ".h264", ".hevc", ".mp4", ".mov", ".p12", ".pfx", ".bin", ".der", ".crt"})
                if not path.is_file():
                    continue
                content = path.read_text(encoding="utf-8")
                for label, pattern in patterns.items():
                    if re.search(pattern, content):
                        self.fail(label + " in " + name)

    def test_workflows_use_only_hosted_runners_without_device_secrets(self):
        allowed = {"ubuntu-24.04", "macos-15", "windows-2025-vs2026"}
        for path in (ROOT / ".github/workflows").glob("*.yml"):
            content = path.read_text(encoding="utf-8")
            with self.subTest(path=path.name):
                for runner in re.findall(r"^\s*runs-on:\s*(.*?)\s*$", content, re.MULTILINE):
                    self.assertIn(runner, allowed)
                self.assertNotRegex(content, r"(?i)secrets\.(?:SSH|IPAD|IPHONE|DEVICE|MIOS_ACCEPTANCE)[A-Z0-9_]*")
                self.assertNotIn("ACCEPTANCE_SOURCE", content)


if __name__ == "__main__":
    unittest.main()
