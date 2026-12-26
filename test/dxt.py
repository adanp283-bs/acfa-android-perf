"""Run the production DXT decoder against the original per-pixel path on a C++20 host.

python3 test/dxt.py [g++] [--sanitize]
"""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument("cxx", nargs="?", default=os.environ.get("CXX", "g++"))
p.add_argument("--sanitize", action="store_true")
args = p.parse_args()
with tempfile.TemporaryDirectory() as temp:
    binary = Path(temp) / "check"
    flags = ["-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer"] if args.sanitize else ["-O3"]
    subprocess.run([args.cxx, "-std=c++20", "-Isrc", *flags, "test/dxt.cpp",
                    "src/runtime/gpu/rsx_texture.cpp", "-o", binary], cwd=root, check=True)
    subprocess.run([binary, "check-only"] if args.sanitize else [binary], check=True)
