"""Exercise the shipped Windows shell with a synthetic local USBMux service."""
import ctypes
from ctypes import wintypes
import plistlib
import socketserver
import struct
import subprocess
import sys
import threading
import time


class Mux(socketserver.StreamRequestHandler):
    def handle(self):
        self.request.settimeout(2)
        length, _, _, tag = struct.unpack("<4I", self.rfile.read(16))
        request = plistlib.loads(self.rfile.read(length - 16))
        if request["MessageType"] == "ListDevices":
            response = {"DeviceList": [
                {"DeviceID": 42, "Properties": {"ConnectionType": "USB", "DeviceID": 42}},
                {"DeviceID": 77, "Properties": {"ConnectionType": "Network"}},
                {"DeviceID": 9, "Properties": {"ConnectionType": "USB", "DeviceID": 9}},
            ]}
        else:
            assert request["MessageType"] == "Connect"
            self.server.selected = request["DeviceID"]
            response = {"Number": 3}
        payload = plistlib.dumps(response)
        self.wfile.write(struct.pack("<4I", len(payload) + 16, 1, 8, tag) + payload)


user = ctypes.WinDLL("user32", use_last_error=True)
handle = wintypes.HWND
user.FindWindowExW.argtypes = [handle, handle, wintypes.LPCWSTR, wintypes.LPCWSTR]
user.FindWindowExW.restype = handle
user.GetDlgItem.argtypes = [handle, ctypes.c_int]
user.GetDlgItem.restype = handle
user.IsWindowVisible.argtypes = [handle]
user.MoveWindow.argtypes = [handle, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.BOOL]
user.GetWindowRect.argtypes = [handle, ctypes.POINTER(wintypes.RECT)]
user.GetClientRect.argtypes = [handle, ctypes.POINTER(wintypes.RECT)]
user.MonitorFromWindow.argtypes = [handle, wintypes.DWORD]
user.MonitorFromWindow.restype = handle


class MonitorInfo(ctypes.Structure):
    _fields_ = [("size", wintypes.DWORD), ("monitor", wintypes.RECT),
                ("work", wintypes.RECT), ("flags", wintypes.DWORD)]


user.GetMonitorInfoW.argtypes = [handle, ctypes.POINTER(MonitorInfo)]
user.ClientToScreen.argtypes = [handle, ctypes.POINTER(wintypes.POINT)]
user.PostMessageW.argtypes = [handle, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user.SendMessageTimeoutW.argtypes = [handle, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
                                    wintypes.UINT, wintypes.UINT, ctypes.POINTER(ctypes.c_size_t)]
user.SendMessageTimeoutW.restype = wintypes.LPARAM


def wait_for(predicate):
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.02)
    raise TimeoutError("MIOS did not finish the expected window or USB operation")


def send(window, message, value=0):
    result = ctypes.c_size_t()
    if not user.SendMessageTimeoutW(window, message, value, 0, 2, 500, ctypes.byref(result)):
        raise ctypes.WinError(ctypes.get_last_error())
    return result.value


def bounds(window):
    rect = wintypes.RECT()
    assert user.GetWindowRect(window, ctypes.byref(rect))
    return rect


def check_layout(window):
    for width in (1140, 800, 1320, 800):
        assert user.MoveWindow(window, 10, 10, width, 640, True)
        frame = bounds(window)
        for ids in ((150, 152, 101, 104, 100),):
            controls = [bounds(user.GetDlgItem(window, id)) for id in ids]
            assert frame.left <= controls[0].left and controls[-1].right <= frame.right
            assert len({rect.top for rect in controls}) == 1
            assert all(a.right <= b.left for a, b in zip(controls, controls[1:]))
        video = user.FindWindowExW(window, None, "mios.video", None)
        assert bounds(video).top == bounds(user.GetDlgItem(window, 100)).bottom
        assert all(not user.GetDlgItem(window, id) for id in (102, 103, 105, 106))
    assert user.PostMessageW(window, 0x111, 101, 0)  # Settings
    settings = wait_for(lambda: user.FindWindowExW(None, None, "mios.settings", None))
    wait_for(lambda: user.IsWindowVisible(settings))
    assert bounds(user.GetDlgItem(settings, 219)).bottom < bounds(user.GetDlgItem(settings, 420)).top
    assert user.PostMessageW(settings, 0x10, 0, 0)


def check_fullscreen(window):
    video = user.FindWindowExW(window, None, "mios.video", None)
    original = bounds(window)
    monitor = MonitorInfo(ctypes.sizeof(MonitorInfo))
    assert user.GetMonitorInfoW(user.MonitorFromWindow(window, 2), ctypes.byref(monitor))
    assert user.PostMessageW(window, 0x100, 0x7A, 0)  # F11
    wait_for(lambda: not user.IsWindowVisible(user.GetDlgItem(window, 100)))
    assert bytes(bounds(window)) == bytes(monitor.monitor)
    assert bytes(bounds(video)) == bytes(monitor.monitor)
    assert all(not user.IsWindowVisible(user.GetDlgItem(window, id)) for id in (101, 104, 150, 152))
    assert user.PostMessageW(window, 0x100, 0x1B, 0)  # Escape
    wait_for(lambda: user.IsWindowVisible(user.GetDlgItem(window, 100)))
    assert bytes(bounds(window)) == bytes(original)


def check_performance_window(window):
    video = user.FindWindowExW(window, None, "mios.video", None)
    client = wintypes.RECT()
    assert user.GetClientRect(window, ctypes.byref(client))
    bottom = wintypes.POINT(0, client.bottom)
    assert user.ClientToScreen(window, ctypes.byref(bottom))
    assert bounds(video).bottom == bottom.y
    assert user.PostMessageW(window, 0x111, 104, 0)  # Performance
    performance = wait_for(lambda: user.FindWindowExW(None, None, "mios.performance", None))
    wait_for(lambda: user.IsWindowVisible(performance))
    assert all(user.IsWindowVisible(user.GetDlgItem(performance, id)) for id in (230, 231, 232))
    return performance


deadline = time.monotonic() + 14
with socketserver.TCPServer(("127.0.0.1", 27015), Mux) as mux:
    mux.selected = None
    thread = threading.Thread(target=mux.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
    thread.start()
    try:
        with subprocess.Popen([sys.argv[1]]) as process:
            try:
                first = wait_for(lambda: user.FindWindowExW(None, None, "mios", "Session 1"))
                usb = wait_for(lambda: user.GetDlgItem(first, 152))
                wait_for(lambda: send(usb, 0x146) == 2)  # CB_GETCOUNT, excludes the network record.
                assert send(usb, 0x150, 0) == 9 and send(usb, 0x150, 1) == 42  # CB_GETITEMDATA
                check_layout(first)
                check_fullscreen(first)
                performance = check_performance_window(first)
                assert user.PostMessageW(first, 0x112, 0x1FD0, 0)  # New session system menu
                second = wait_for(lambda: user.FindWindowExW(None, None, "mios", "Session 2"))
                wait_for(lambda: user.IsWindowVisible(user.GetDlgItem(second, 151)))
                assert user.IsWindowVisible(performance)
                assert user.PostMessageW(performance, 0x10, 0, 0)
                wait_for(lambda: not user.IsWindowVisible(performance))
                assert not user.IsWindowVisible(user.GetDlgItem(second, 152))
                assert user.PostMessageW(second, 0x112, 0x1FD0, 0)
                third = wait_for(lambda: user.FindWindowExW(None, None, "mios", "Session 3"))
                wait_for(lambda: user.IsWindowVisible(user.GetDlgItem(third, 152)))
                send(usb, 0x14E, 1)  # CB_SETCURSEL
                assert user.PostMessageW(first, 0x111, 100, 0)  # Connect
                wait_for(lambda: mux.selected == 42)
                assert user.PostMessageW(first, 0x10, 0, 0)  # WM_CLOSE
                wait_for(lambda: not user.IsWindowVisible(first))
                assert user.IsWindowVisible(second) and user.IsWindowVisible(third)
                assert user.PostMessageW(second, 0x10, 0, 0) and user.PostMessageW(third, 0x10, 0, 0)
                assert process.wait(timeout=max(0.1, deadline - time.monotonic())) == 0
                print("Independent windows, performance layout, settings, resizing, and selected-device routing passed")
            finally:
                if process.poll() is None:
                    process.kill()
    finally:
        mux.shutdown()
        thread.join()
