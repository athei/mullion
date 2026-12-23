# contract: what a test writes, to stdout or stderr, is in its log while the test runs (finish): who watches the log
# sees a test that only traces move, and has its traces when it ends the runner with SIGKILL.
import importlib.util
import sys
import tempfile
import threading
import time
from pathlib import Path

TEST = "import sys, time; print('step: one', flush=True); print('trace: two', file=sys.stderr, flush=True); time.sleep(3)"


def main():
    spec = importlib.util.spec_from_file_location('run', sys.argv[1])
    run = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(run)
    run.pressure = lambda: 1
    failures = []
    with tempfile.TemporaryDirectory() as temporary:
        run.PEAKS = Path(temporary, 'peaks.json')
        log = Path(temporary, 'log.txt')
        test = threading.Thread(target=run.finish, args=([sys.executable, '-c', TEST], {}, 30, log))
        test.start()
        seen = []
        while test.is_alive() and len(seen) < 2:
            seen = log.read_text().splitlines() if log.exists() else []
            time.sleep(0.05)
        if not test.is_alive() or seen != ['step: one', 'trace: two']:
            failures.append(f"the log of the running test held {seen}")
        test.join()
        if log.read_text().splitlines() != ['step: one', 'trace: two']:
            failures.append(f"the log of the ended test holds {log.read_text()!r}")
    for failure in failures:
        print(f"wrong: {failure}")
    print(f"{'failed' if failures else 'passed'}: {len(failures)} wrong results")
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
