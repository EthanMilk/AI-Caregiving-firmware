"""A resumed build must never silently inherit the camera-reference exception."""
import importlib.util
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[3]
spec = importlib.util.spec_from_file_location("s31_distribution_build", ROOT / "build.py")
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)


class StopAtBuild(Exception):
    pass


class S31ReferenceResumeTests(unittest.TestCase):
    def invoke(self, reference_config, requested):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "voice").mkdir()
            config = '\n'.join(['CONFIG_IDF_TARGET="esp32s31"',
                                'CONFIG_BOARD_TYPE_ESP_VOCAT_S31=y',
                                'CONFIG_USE_CUSTOM_WAKE_WORD=y',
                                'CONFIG_CUSTOM_WAKE_WORD_DISPLAY="元仔在吗"',
                                'CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH=y' if reference_config
                                else '# CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH is not set'])
            (root / "voice/sdkconfig").write_text(config, encoding="utf-8")
            with patch.object(builder, "ROOT", root), \
                 patch.object(builder, "environment", return_value=(Path(sys.executable), root / "sdk", {})), \
                 patch.object(builder, "run", side_effect=StopAtBuild) as run, \
                 patch.object(sys, "argv", ["build.py", "voice", "--resume", "--voice-variant", requested]):
                if reference_config == (requested.endswith("-sc101-reference")):
                    with self.assertRaises(StopAtBuild):
                        builder.main()
                    run.assert_called_once()
                else:
                    with self.assertRaisesRegex(SystemExit, "reference profile"):
                        builder.main()
                    run.assert_not_called()

    def test_normal_resume_rejects_reference_sdkconfig(self):
        self.invoke(True, "esp-vocat-s31-yuanzai")

    def test_reference_resume_rejects_normal_sdkconfig(self):
        self.invoke(False, "esp-vocat-s31-yuanzai-sc101-reference")

    def test_matching_reference_resume_reaches_build(self):
        self.invoke(True, "esp-vocat-s31-yuanzai-sc101-reference")
