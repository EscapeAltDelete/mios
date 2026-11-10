"""Keyboard forwarding contracts: source checks complement native CI compilation, not hardware acceptance."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
WINDOWS = (ROOT / "windows/mios.cpp").read_text(encoding="utf-8")
CONTROL = (ROOT / "windows/control.cpp").read_text(encoding="utf-8")
NATIVE = (ROOT / "native/input.m").read_text(encoding="utf-8")
PROTOCOL = (ROOT / "common/protocol.h").read_text(encoding="utf-8")


class KeyboardContracts(unittest.TestCase):
    def test_home_report_is_a_single_consumer_menu_bit(self):
        match = re.search(r"homeDescriptor\[\] = \{([^}]*)\}", NATIVE)
        self.assertIsNotNone(match)
        data = bytes(int(value, 16) for value in re.findall(r"0x([0-9a-f]+)", match.group(1)))
        at = total = 0
        page = usage = size = count = None
        fields = []
        while at < len(data):
            prefix = data[at]
            length = (0, 1, 2, 4)[prefix & 3]
            value = int.from_bytes(data[at + 1:at + 1 + length], "little")
            at += 1 + length
            if prefix == 0x05: page = value
            elif prefix == 0x09: usage = value
            elif prefix == 0x75: size = value
            elif prefix == 0x95: count = value
            elif prefix == 0x85: self.fail("Home report unexpectedly requires a report ID")
            elif prefix == 0x81:
                total += size * count
                if not value & 1: fields.append((page, usage, size, count))
        self.assertEqual(fields, [(12, 64, 1, 1)])
        self.assertEqual(total, 8)
        home = WINDOWS.split("if (message == WM_RBUTTONDOWN", 1)[1].split("if (message == WM_LBUTTONDOWN", 1)[0]
        self.assertIn("WM_RBUTTONUP", home)
        self.assertIn("MIOS_INPUT_HOME", home)
        self.assertNotIn("MIOS_INPUT_KEY", home)

    def test_wire_packet_keeps_fixed_size_and_has_capability(self):
        self.assertIn("#define MIOS_INPUT_KEY UINT32_C(2)", PROTOCOL)
        self.assertIn("#define MIOS_INPUT_CAP_KEYBOARD UINT32_C(2)", PROTOCOL)
        self.assertIn("static_assert(sizeof(MIOSWireInput) == 32", PROTOCOL)
        self.assertIn("capabilities = format.capabilities;", CONTROL)

    def test_scan_code_mapping_and_modifiers(self):
        match = re.search(r"static constexpr uint8_t scanToHID\[\] = \{([^}]*)\}", WINDOWS)
        self.assertIsNotNone(match)
        values = [int(x, 0) for x in re.findall(r"0x[0-9a-f]+|\b0\b", match.group(1))]
        self.assertEqual(len(values), 0x59)
        for scan, hid in {0x01: 0x29, 0x1e: 0x04, 0x30: 0x05, 0x39: 0x2c,
                          0x0e: 0x2a, 0x1d: 0xe0, 0x2a: 0xe1,
                          0x36: 0xe5, 0x38: 0xe2, 0x57: 0x44}.items():
            self.assertEqual(values[scan], hid, hex(scan))
        for scan, hid in {0x1c: 0x58, 0x1d: 0xe4, 0x38: 0xe6,
                          0x48: 0x52, 0x4b: 0x50, 0x53: 0x4c, 0x5b: 0xe3}.items():
            self.assertIn(f"case 0x{scan:02x}: return 0x{hid:02x};", WINDOWS)

    def test_only_focused_video_receives_keys(self):
        self.assertIn("GetFocus() == app.videoWindow", WINDOWS)
        for token in ("WM_KEYDOWN", "WM_KEYUP", "WM_SYSKEYDOWN", "WM_SYSKEYUP",
                      "MIOS_INPUT_KEY", "message.lParam", "(1u << 30)"):
            self.assertIn(token, WINDOWS)
        self.assertIn("(message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) && message.wParam == VK_ESCAPE", WINDOWS)
        self.assertIn("app.controlSuppressed = true; app.stopControl(true);", WINDOWS)
        self.assertLess(WINDOWS.index("app.controlSuppressed = true; app.stopControl(true);"),
                        WINDOWS.index("uint16_t usage = keyUsage(message.lParam);"))

    def test_hid_reports_and_release_are_always_cleaned_up(self):
        self.assertIn('@"PrimaryUsagePage":@1, @"PrimaryUsage":@6', NATIVE)
        self.assertIn("uint8_t keys[8] = {};", NATIVE)
        self.assertIn("if (changed) result = report(keyboard, keys, sizeof keys);", NATIVE)
        self.assertIn("memset(keys, 0, sizeof keys);", NATIVE)
        self.assertIn("if (keyboard) CFRelease(keyboard);", NATIVE)
        self.assertIn("if (keyboard) {", NATIVE)
        self.assertIn("MIOS_INPUT_CAP_TOUCH | (keyboard ? MIOS_INPUT_CAP_KEYBOARD : 0)", NATIVE)
        self.assertIn("result = ENOSPC; break;", NATIVE)
        self.assertIn("MIOS_INPUT_RELEASE", NATIVE)


if __name__ == "__main__":
    unittest.main()
