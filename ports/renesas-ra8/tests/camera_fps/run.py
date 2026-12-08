"""Compile the production FPS function with a fake SCCB/clock backend."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
source = root / "ports/renesas-ra8/boards/CPKCOR_RA8P1/e2studio_gcc_freertos/src/camera/ov5640.c"
text = source.read_text(encoding="utf-8")
function = text[text.index("uint32_t OV5640_SetFPS("):text.index("uint32_t OV5640_SetMIPIChannel(")]
out = Path(tempfile.gettempdir()) / "codex-artifacts/camera-fps-tests"
out.mkdir(parents=True, exist_ok=True)
stub = Path(__file__).with_name("test_fps.c").read_text(encoding="utf-8")
(out / "test.c").write_text(stub.replace("/* PRODUCTION_FUNCTION */", function), encoding="utf-8")
subprocess.run([os.environ.get("CC", "gcc"), "-std=c99", str(out / "test.c"), "-lm", "-o", str(out / "test.exe")], check=True)
subprocess.run([str(out / "test.exe")], check=True)
