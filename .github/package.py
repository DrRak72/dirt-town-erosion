"""Package the Windows mod for installation under the game's mods directory."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import tomllib
import zipfile


def package(cuda):
    manifest = Path("mod/mod.toml")
    version = tomllib.loads(manifest.read_text(encoding="utf-8"))["version"]
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise SystemExit("Expected a numeric major.minor.patch version in mod/mod.toml.")
    tag = f"v{version}"
    if os.getenv("GITHUB_REF_TYPE") == "tag" and os.getenv("GITHUB_REF_NAME") != tag:
        raise SystemExit(f"The release tag must match {tag} from mod/mod.toml.")

    dll = Path("mod/rak_erosion.dll")
    # build.bat can fall back to DirectCompute when nvcc is missing. Check
    # the compiled CUDA payload before advertising a CUDA download.
    image = dll.read_bytes()
    if b"d3d11.dll" not in image.lower() or (b".nv_fatb" in image) != cuda:
        raise SystemExit("The DLL lacks DirectCompute or has the wrong CUDA variant.")
    if b"cudart64_" in image.lower():
        raise SystemExit("Build the CUDA download with the static runtime.")
    out = Path("build/dist")
    out.mkdir(parents=True, exist_ok=True)
    variant = "-cuda" if cuda else ""
    archive = out / f"RakErosion-{tag}{variant}-win64.zip"
    files = {
        "rak_erosion/mod.toml": manifest,
        "rak_erosion/rak_erosion.dll": dll,
        "rak_erosion/LICENSE": Path("LICENSE"),
        "rak_erosion/LICENSE-veil-sdk": Path("third_party/veil-sdk/LICENSE"),
    }
    if cuda:
        files["rak_erosion/LICENSE-CUDA.txt"] = Path(os.environ["CUDA_PATH"]) / "LICENSE"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as bundle:
        for name, source in files.items():
            bundle.write(source, name)
    with zipfile.ZipFile(archive) as bundle:
        if set(bundle.namelist()) != set(files) or bundle.testzip() is not None:
            raise SystemExit("The release archive failed verification.")

    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    archive.with_suffix(".zip.sha256").write_text(
        f"{digest}  {archive.name}\n", encoding="utf-8", newline="\n"
    )
    print(f"Verified {archive} ({digest})")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cuda", action="store_true", help="Package the CUDA and DirectCompute build.")
    package(parser.parse_args().cuda)
