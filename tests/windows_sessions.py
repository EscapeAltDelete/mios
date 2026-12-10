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


deadline = time.monotonic() + 14
with socketserver.TCPServer(("127.0.0.1", 27015), Mux) as mux:
    mux.selected = None
    thread = threading.Thread(target=mux.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
    thread.start()
    try:
        with subprocess.Popen([sys.argv[1]]) as process:
            try:
                first = wait_for(lambda: user.FindWindowExW(None, None, "mios", "mios — Session 1"))
                usb = wait_for(lambda: user.GetDlgItem(first, 152))
                wait_for(lambda: send(usb, 0x146) == 2)  # CB_GETCOUNT, excludes the network record.
                assert send(usb, 0x150, 0) == 9 and send(usb, 0x150, 1) == 42  # CB_GETITEMDATA
                assert user.PostMessageW(first, 0x111, 105, 0)  # New session
                second = wait_for(lambda: user.FindWindowExW(None, None, "mios", "mios — Session 2"))
                wait_for(lambda: user.IsWindowVisible(user.GetDlgItem(second, 151)))
                assert not user.IsWindowVisible(user.GetDlgItem(second, 152))
                assert user.PostMessageW(second, 0x111, 105, 0)
                third = wait_for(lambda: user.FindWindowExW(None, None, "mios", "mios — Session 3"))
                wait_for(lambda: user.IsWindowVisible(user.GetDlgItem(third, 152)))
                send(usb, 0x14E, 1)  # CB_SETCURSEL
                assert user.PostMessageW(first, 0x111, 100, 0)  # Connect
                wait_for(lambda: mux.selected == 42)
                assert user.PostMessageW(first, 0x10, 0, 0)  # WM_CLOSE
                wait_for(lambda: not user.IsWindowVisible(first))
                assert user.IsWindowVisible(second) and user.IsWindowVisible(third)
                assert user.PostMessageW(second, 0x10, 0, 0) and user.PostMessageW(third, 0x10, 0, 0)
                assert process.wait(timeout=max(0.1, deadline - time.monotonic())) == 0
                print("Independent windows, USB discovery and selected-device routing passed")
            finally:
                if process.poll() is None:
                    process.kill()
    finally:
        mux.shutdown()
        thread.join()
