# contract: tests/conformance.py builds vkd3d-proton's tests with its build's toolchain's compiler for x86_64: the
# build's own when it makes x86_64 programs, else the toolchain's x86_64 one, found beside the build's or on the PATH
# as the build's is, and else it ends naming the compiler it did not find.
import importlib.util
import os
import stat
import sys
import tempfile
from pathlib import Path


def main():
    sys.path.insert(0, str(Path(sys.argv[1]).parent))
    spec = importlib.util.spec_from_file_location('conformance', sys.argv[1])
    conformance = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(conformance)
    failures = []

    def expect(case, cc, want):
        try:
            got = conformance.x86_64_compiler(cc)
        except SystemExit as ended:
            got = f'ended: {ended.code}'
        if not (got == want if isinstance(want, list) else isinstance(got, str) and want in got):
            failures.append(f'{case}: {got!r}, want {want!r}')

    with tempfile.TemporaryDirectory() as temporary:
        toolchain, alone = Path(temporary, 'toolchain'), Path(temporary, 'alone')
        for directory, names in ((toolchain, ('arm64ec', 'x86_64', 'i686')), (alone, ('arm64ec',))):
            directory.mkdir()
            for name in names:
                path = directory / f'{name}-w64-mingw32-gcc'
                path.write_text('')
                path.chmod(path.stat().st_mode | stat.S_IXUSR)
        x86_64 = str(toolchain / 'x86_64-w64-mingw32-gcc')

        expect('an x86_64 build', [x86_64], [x86_64])
        expect('an x86_64 build by name', ['x86_64-w64-mingw32-gcc'], ['x86_64-w64-mingw32-gcc'])
        expect('an ARM64X build', [str(toolchain / 'arm64ec-w64-mingw32-gcc')], [x86_64])
        expect('a win32 build', [str(toolchain / 'i686-w64-mingw32-gcc')], [x86_64])
        os.environ['PATH'] = str(toolchain)
        expect('an ARM64X build by name', ['arm64ec-w64-mingw32-gcc'], [x86_64])
        os.environ['PATH'] = str(alone)
        expect('an ARM64X build by name, no x86_64 compiler', ['arm64ec-w64-mingw32-gcc'],
               'x86_64-w64-mingw32-gcc is not found')
        expect('an ARM64X build, no x86_64 compiler beside it', [str(alone / 'arm64ec-w64-mingw32-gcc')],
               f'{alone / "x86_64-w64-mingw32-gcc"} is not found')
    for failure in failures:
        print(f'wrong: {failure}')
    print(f'{"failed" if failures else "passed"}: {len(failures)} wrong results')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
