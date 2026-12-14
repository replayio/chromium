#!/usr/bin/env python3
"""Apply the replay software GL changes to Chromium's pinned dependencies."""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[3]
PATCHES = pathlib.Path(__file__).resolve().parent
DEPENDENCIES = (
    ("angle", "25078a7740fdebf86b5396ec971aaebf418ce01d", "angle.patch"),
    ("swiftshader", "0f87bb2d3742c2992fd1a7dcb2f051eebf79299c", "swiftshader.patch"),
)


def apply(revert=False):
    for name, revision, patch in DEPENDENCIES:
        checkout = ROOT / "third_party" / name
        head = subprocess.check_output(
            ["git", "-C", str(checkout), "rev-parse", "HEAD"], text=True
        ).strip()
        if head != revision:
            raise RuntimeError(f"Review {patch} for {name} revision {head}; expected {revision}")
        command = ["git", "-C", str(checkout), "apply"]
        patch_path = str(PATCHES / patch)
        patched = subprocess.run(command + ["--reverse", "--check", patch_path],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
        if revert:
            if patched:
                subprocess.run(command + ["--reverse", patch_path], check=True)
        elif not patched:
            subprocess.run(command + ["--check", patch_path], check=True)
            subprocess.run(command + [patch_path], check=True)


if __name__ == "__main__":
    apply(revert="--revert" in sys.argv)
