# contract: run.py finds a Wine's libraries beside its bin directory when bin/wine is a link to an app bundle's
# executable elsewhere in the bundle (Contents/MacOS/wine), as a signed arm64 Wine's is: the architectures the Wine
# runs (machines) and the Wine files a test's result depends on (outside) come from that installation's lib/wine.
import importlib.util
import os
import sys
import tempfile
from pathlib import Path


def main():
    spec = importlib.util.spec_from_file_location('run', Path(sys.argv[1]).resolve())
    run = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(run)
    failures = []
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        os.chdir(root)
        contents = root / "wine.app/Contents"
        wine = contents / "SharedSupport/wine"
        for path in ["MacOS/wine", "SharedSupport/wine/lib/wine/aarch64-windows/xtajit64.dll",
                     "SharedSupport/wine/lib/wine/x86_64-windows/kernel32.dll"]:
            (contents / path).parent.mkdir(parents=True, exist_ok=True)
            (contents / path).write_bytes(b"wine")
        (wine / "bin").mkdir()
        (wine / "bin/wine").symlink_to("../../../MacOS/wine")
        binary = wine / "bin/wine"
        found = run.machines(binary)
        if found != {"aarch64", "x86_64"}:
            failures.append(f"machines of a linked bin/wine: {sorted(found)}, not aarch64 and x86_64")
        try:
            files = run.outside(binary, 1, set())[2]
        except ValueError as error:
            failures.append(f"outside of a linked bin/wine: {error}")
        else:
            names = sorted(name for name, _, _ in files)
            expected = ["lib/wine/aarch64-windows/xtajit64.dll", "lib/wine/x86_64-windows/kernel32.dll"]
            if names != expected:
                failures.append(f"outside of a linked bin/wine holds {names}, not {expected}")
    for failure in failures:
        print(failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
