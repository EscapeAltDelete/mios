"""Fast, dependency-free regression contracts for the native Windows shell.

These source contracts catch accidental reintroduction of opt-out flags and
UI regressions. Windows compilation and audio/transport runtime tests remain
separate CI checks; this suite is not a replacement for a real-device test.
"""
from pathlib import Path
import re
import unittest


SOURCE = (Path(__file__).resolve().parents[1] / "windows" / "mios.cpp").read_text(encoding="utf-8")


def section(source, start, end):
    begin = source.index(start)
    finish = source.index(end, begin + len(start))
    return source[begin:finish]


def stream_start_contract(source):
    handler = section(source, "        case StreamStartedMessage:", "        case GeometryMessage:")
    if not re.search(r"app->startControl\(\);\s*app->startAudio\(\);", handler):
        raise AssertionError("Every authenticated stream must start control and audio")
    for required in ("app->controlSuppressed = false", "app->controlRetries = 0",
                     "app->audioRetries = 0"):
        if required not in handler:
            raise AssertionError("Connection startup must reset " + required)


class NativeWindowsUIContracts(unittest.TestCase):
    def test_audio_has_no_saved_enable_or_disable_flag(self):
        prefs = section(SOURCE, "struct Preferences {", "static std::wstring widen(")
        self.assertNotRegex(prefs, r"\bbool\s+audio\b")
        load = section(SOURCE, "static Preferences load() {", "static void save(")
        save = section(SOURCE, "static void save(", "static HFONT windowFont(")
        self.assertNotIn('number(L"audio"', load)
        self.assertNotIn('put(L"audio"', save)
        self.assertIn("bool mute = false;", prefs)
        self.assertIn("unsigned volume = 100;", prefs)
        start = section(SOURCE, "void App::startAudio() {", "void App::stopAudio(")
        self.assertIn("if (audioRunning || !streaming.load()) return;", start)
        self.assertNotIn("preferences.audio", start)
        self.assertNotIn("AudioField", SOURCE)

    def test_authorized_stream_always_initializes_both_services(self):
        stream_start_contract(SOURCE)
        self.assertIn("if (!streaming.load() || controlSuppressed) return;",
                      section(SOURCE, "void App::startControl() {", "void App::stopControl("))
        self.assertNotIn("ControlButton", SOURCE)

    def test_emergency_input_release_is_preserved(self):
        self.assertIn("app.controlSuppressed = true; app.stopControl(true);", SOURCE)
        self.assertIn("app->controlSuppressed = false;", SOURCE)
        stop = section(SOURCE, "void App::stopControl(", "void App::releaseInput(")
        self.assertIn("releaseInput(false)", stop)
        self.assertIn("input->stop(abort)", stop)
        release = section(SOURCE, "void App::releaseInput(", "RECT App::touchRect(")
        self.assertIn("touching = false; homePressed = false;", release)
        self.assertIn("endGesture(false)", release)
        self.assertIn("if (GetCapture() == videoWindow) ReleaseCapture();", release)
        self.assertIn("app->streaming.load() && !app->disconnect.load() && !app->controlSuppressed",
                      section(SOURCE, "case InputFinishedMessage:", "case AudioStatusMessage:"))

    def test_audio_and_control_failures_remain_isolated_and_bounded(self):
        control = section(SOURCE, "case InputFinishedMessage:", "case AudioStatusMessage:")
        audio = section(SOURCE, "case AudioFinishedMessage:", "case WM_SIZE:")
        self.assertIn("app->controlRetries++ == 0", control)
        self.assertIn("app->audioRetries++ == 0", audio)
        self.assertIn("app->audioStopRequested.load()", audio)
        self.assertNotIn("app->stopAudio(", control)
        self.assertNotIn("app->stopControl(", audio)
        self.assertIn("stream.setTimeout(0)", section(SOURCE, "void App::audioStream(", "void App::connect()"))

    def test_ip_field_is_compact_and_wifi_only(self):
        layout = section(SOURCE, "void App::layout() {", "void App::theme() {")
        self.assertRegex(layout, r"GetDlgItem\(window, QuickHost\),[^\n]*scale\(184\), scale\(210\), !fullscreen && !usb")
        self.assertRegex(layout, r"GetDlgItem\(window, QuickUsb\),[^\n]*!fullscreen && usb")
        self.assertIn("EndDeferWindowPos(layout)", layout)
        self.assertIn("if (LOWORD(w) == QuickTransport && HIWORD(w) == CBN_SELCHANGE)", SOURCE)
        self.assertNotIn("control(settings, HostField,", SOURCE)
        self.assertIn("CBS_DROPDOWN | WS_VSCROLL", SOURCE)
        self.assertIn("void rememberHost(", SOURCE)
        self.assertIn("void refreshHosts(", SOURCE)
        self.assertIn("QuickHost && HIWORD(w) == CBN_SELCHANGE", SOURCE)
        self.assertIn("app->reconnect = true;", SOURCE)

    def test_dark_and_light_colors_apply_to_real_controls(self):
        theme = section(SOURCE, "void App::theme() {", "static HBRUSH controlColors(")
        color = section(SOURCE, "static HBRUSH controlColors(", "static HWND control(")
        for part in ("DWMWA_USE_IMMERSIVE_DARK_MODE", "DWMWA_WINDOW_CORNER_PREFERENCE",
                     "ColorValuesChanged"):
            if part == "ColorValuesChanged":
                self.assertIn(part, SOURCE)
            else:
                self.assertIn(part, theme)
        self.assertIn("RGB(29,30,34) : RGB(247,248,250)", theme)
        self.assertIn("RGB(44,46,52) : RGB(255,255,255)", theme)
        self.assertIn('L"DarkMode_CFD"', theme)
        self.assertIn("FillRect(dc, &rect, app.background)", section(SOURCE, "static LRESULT CALLBACK settingsTabs(", "static LRESULT CALLBACK auxiliaryProc("))
        self.assertIn("draw.dwItemSpec == TBCD_THUMB || draw.dwItemSpec == TBCD_CHANNEL", SOURCE)
        self.assertIn("WM_CTLCOLOREDIT || message == WM_CTLCOLORLISTBOX", color)
        for msg in ("WM_CTLCOLORSTATIC", "WM_CTLCOLOREDIT", "WM_CTLCOLORLISTBOX", "WM_CTLCOLORBTN"):
            self.assertGreaterEqual(SOURCE.count(msg), 2)
        self.assertIn("PostThreadMessageW(guiThread, ThemeChangedMessage, 0, 0)", SOURCE)
        self.assertIn("PostMessageW(session->window, ThemeChangedMessage, 0, 0)", SOURCE)
        self.assertIn("case ThemeChangedMessage: app->theme(); return 0;", SOURCE)

    def test_each_window_owns_a_session_and_its_workers(self):
        create = section(SOURCE, "static void openSession(Sessions &sessions", "int WINAPI wWinMain(")
        self.assertIn("std::make_unique<App>", create)
        self.assertIn("sessions.push_back(std::move(owner))", create)
        self.assertIn("if (sessions.empty()) { result = 0; break; }", SOURCE)
        self.assertIn("GetAncestor(message.hwnd, GA_ROOTOWNER)", SOURCE)
        self.assertIn("std::make_unique<RemoteInput>(window, sessionConnection, sessionUSB)", SOURCE)
        self.assertIn("prefs.connection = sessionConnection; prefs.usb = sessionUSB;", SOURCE)
        self.assertIn("sessionConnection = preferences.connection; sessionUSB = preferences.usb;", SOURCE)
        transport = (Path(__file__).resolve().parents[1] / "windows" / "transport.cpp").read_text(encoding="utf-8")
        self.assertIn("connectUSB(connection.usbDevice, stop)", transport)

    def test_performance_window_gets_live_samples_instead_of_footer(self):
        layout = section(SOURCE, "void App::layout() {", "void App::theme() {")
        stream = section(SOURCE, "void App::stream(Preferences prefs)", "void App::startControl()")
        self.assertIn("static_cast<int>(rect.bottom) - videoTop", layout)
        self.assertIn("videoTop = fullscreen ? 0 : row + rowHeight", layout)
        self.assertIn("post(stats, StreamStatsMessage)", stream)
        self.assertIn("nextResources = now + 1000", stream)
        self.assertIn("if (!showResources) nextResources = 0", stream)
        self.assertIn("for (HWND surface : {window, settings, performance})", SOURCE)
        self.assertNotIn("MessageBoxW(window, details->c_str()", SOURCE)

    def test_compact_toolbar_and_fullscreen(self):
        for removed in ("ReconnectButton", "UsbRefreshButton", "NewSessionButton",
                        "FullscreenButton", "titleFont", "Choose a USB device and connect."):
            self.assertNotIn(removed, SOURCE)
        fullscreen = section(SOURCE, "void App::toggleFullscreen() {", "void App::layout() {")
        self.assertIn("monitor.rcMonitor.bottom - monitor.rcMonitor.top", fullscreen)
        self.assertIn("WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN", fullscreen)
        self.assertIn("DWMWCP_DONOTROUND", fullscreen)
        self.assertIn("SetWindowPlacement(window, &placement)", fullscreen)
        self.assertIn("message.wParam == VK_F11", SOURCE)
        self.assertIn("message.wParam == VK_ESCAPE && app.fullscreen", SOURCE)
        self.assertIn("SetWindowTextW(window, (sessionTitle()", SOURCE)

    def test_native_pinch_and_wheel_use_touch_contacts(self):
        controls = section(SOURCE, "static LRESULT CALLBACK videoProc(", "static uint16_t keyUsage(")
        gesture = section(SOURCE, "bool App::gestureInput(", "void App::startAudio()")
        for event in ("WM_GESTURE", "GID_ZOOM", "WM_MOUSEWHEEL", "WM_MOUSEHWHEEL", "WheelReleaseTimer"):
            self.assertIn(event, controls)
        self.assertIn("packet.active = radius ? 3 : 1", gesture)
        self.assertIn("displayPoint(rect, rotation, point.x + radius", gesture)
        self.assertNotIn("VK_CONTROL", controls.split("WM_LBUTTONDOWN", 1)[1].split("WM_MOUSEMOVE", 1)[0])

    def test_regression_fixture_catches_removed_audio_or_emergency_lock(self):
        altered = SOURCE.replace("app->startControl(); app->startAudio(); return 0;",
                                 "app->startControl(); return 0;", 1)
        with self.assertRaisesRegex(AssertionError, "must start control and audio"):
            stream_start_contract(altered)
        altered = SOURCE.replace("app->controlSuppressed = false;", "", 1)
        with self.assertRaisesRegex(AssertionError, "Connection startup must reset"):
            stream_start_contract(altered)


if __name__ == "__main__":
    unittest.main()
