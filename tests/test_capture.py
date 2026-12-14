"""Regression contracts for dynamic iOS capture buffers.

These tests verify source invariants without a connected device. Native builds
and hardware tests independently validate the actual capture APIs.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
CAPTURE = (ROOT / "native/capture.m").read_text(encoding="utf-8")
PROBE = (ROOT / "native/capabilities.m").read_text(encoding="utf-8")
WINDOWS = (ROOT / "windows/mios.cpp").read_text(encoding="utf-8")


class CaptureContracts(unittest.TestCase):
    def test_capture_accepts_render_buffers_with_other_valid_dimensions(self):
        start = CAPTURE.index("void)screenCaptureController:")
        end = CAPTURE.index("if (inFlight >= settings->captureCap || submitting)", start)
        validation = CAPTURE[start:end]
        self.assertIn("CVPixelBufferGetWidth(image) < 2", validation)
        self.assertIn("CVPixelBufferGetHeight(image) < 2", validation)
        self.assertNotIn("CVPixelBufferGetWidth(image) != display->width", validation)
        self.assertNotIn("CVPixelBufferGetHeight(image) != display->height", validation)

    def test_source_pixel_format_readiness_and_timestamps_remain_checked(self):
        start = CAPTURE.index("void)screenCaptureController:")
        end = CAPTURE.index("if (inFlight >= settings->captureCap || submitting)", start)
        validation = CAPTURE[start:end]
        for required in (
            "CVPixelBufferGetIOSurface(image)",
            "CMSampleBufferDataIsReady(sample)",
            "CMTIME_IS_NUMERIC(pts)",
            "pts.epoch",
            "CVPixelBufferGetPixelFormatType(image) != sourceFormat",
            "IOSurfaceGetPixelFormat(surface) != sourceFormat",
        ):
            with self.subTest(required=required):
                self.assertIn(required, validation)

    def test_encoder_does_not_force_physical_dimensions_on_source_pool(self):
        for name, source in (("capture", CAPTURE), ("capabilities", PROBE)):
            with self.subTest(module=name):
                self.assertNotIn("kCVPixelBufferWidthKey", source)
                self.assertNotIn("kCVPixelBufferHeightKey", source)
                self.assertIn("createHardwareEncoder(", source)
        self.assertIn("kCVPixelBufferIOSurfacePropertiesKey", PROBE)
        self.assertIn("kCVPixelBufferPixelFormatTypeKey", PROBE)

    def test_output_geometry_remains_negotiated_not_source_dimensions(self):
        self.assertIn("MIOSScaledWidth(display->width, display->height, height)", CAPTURE)
        self.assertIn("MIOSCodedDimension(receiver->visibleWidth)", CAPTURE)
        self.assertIn("MIOSCodedDimension(height)", CAPTURE)
        self.assertRegex(CAPTURE, r"configuration\.size = receiver->visibleWidth == receiver->outputWidth && "
                         r"height == receiver->outputHeight \?\s*\(CGSize\)\{receiver->visibleWidth, height\} : "
                         r"\(CGSize\)\{display->width, display->height\};")

    def test_windows_preserves_specific_source_error_over_summary(self):
        self.assertIn('text.rfind("Encoder run failed:", 0) != 0 || lastError.empty()', WINDOWS)
        self.assertIn("Unexpected encoder source: %zux%zu", CAPTURE)
        self.assertIn("Encoder run failed: %d completed=", CAPTURE)

    def test_native_capability_probe_uses_display_geometry_at_runtime(self):
        self.assertIn("UIScreen", PROBE)
        self.assertIn("screen.nativeBounds", PROBE)
        self.assertIn("screen.maximumFramesPerSecond", PROBE)
        self.assertIn("MIOSScaledWidth(display->width, display->height, visibleHeight)", PROBE)


if __name__ == "__main__":
    unittest.main()
