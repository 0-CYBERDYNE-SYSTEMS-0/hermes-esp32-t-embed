from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TARGET = ROOT / "main/targets/esp32s3"


@unittest.skipUnless(shutil.which("cc"), "Host C compiler unavailable")
class TEmbedScenes(unittest.TestCase):
    def test_scene_renderers_draw_expected_pixels(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "scenes_test"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                 f"-I{TARGET}", f"-I{ROOT / 'main/common'}",
                 str(ROOT / "tests/t_embed_scenes_test.c"),
                 str(TARGET / "t_embed_scenes.c"), str(TARGET / "t_embed_viz.c"),
                 str(TARGET / "t_embed_font.c"),
                 "-lm", "-o", str(exe)],
                check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
