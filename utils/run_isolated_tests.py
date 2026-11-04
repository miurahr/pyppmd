"""Run pytest items in isolated processes with individual timeouts.

Use ``python utils/run_isolated_tests.py tests/test_decode_after_end.py`` for
the decoder tests that can hang in native code.
"""

import argparse
import concurrent.futures
import json
import os
import signal
import subprocess
import sys
import tempfile
import time

DEFAULT_TIMEOUT = 240
DEFAULT_COLLECTION_TIMEOUT = 60
DEFAULT_WORKERS = 4
NODE_IDS_MARKER = "__ISOLATED_TEST_NODE_IDS__="
OUTCOMES_MARKER = "__ISOLATED_TEST_OUTCOMES__="

COLLECT_SCRIPT = f"""
import json
import sys
import pytest

class Collector:
    nodeids = None

    def pytest_collection_finish(self, session):
        self.nodeids = []
        for item in session.items:
            suffix = item.nodeid.partition("::")[2]
            path = getattr(item, "path", None)
            nodeid = str(path if path is not None else item.fspath)
            self.nodeids.append(nodeid + "::" + suffix if suffix else nodeid)

collector = Collector()
status = pytest.main(["--collect-only", "-q", "--benchmark-disable", *sys.argv[1:]], plugins=[collector])
print({NODE_IDS_MARKER!r} + json.dumps(collector.nodeids))
sys.exit(int(status))
"""

RUN_TEST_SCRIPT = f"""
import json
import sys
import pytest

class ResultCollector:
    outcomes = []

    def pytest_runtest_logreport(self, report):
        if report.when == "call" or (report.when == "setup" and report.skipped):
            self.outcomes.append({{
                "outcome": report.outcome,
                "wasxfail": getattr(report, "wasxfail", None),
            }})

collector = ResultCollector()
status = pytest.main(["-q", "--benchmark-disable", *sys.argv[1:]], plugins=[collector])
print({OUTCOMES_MARKER!r} + json.dumps(collector.outcomes))
sys.exit(int(status))
"""


class ProcessResult:
    def __init__(self, returncode: int, output: str, timed_out: bool = False) -> None:
        self.returncode = returncode
        self.output = output
        self.timed_out = timed_out


def _kill_process_tree(process):
    if os.name == "nt":
        try:
            subprocess.run(
                ["taskkill", "/F", "/T", "/PID", str(process.pid)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=5,
                check=False,
            )
        except (OSError, subprocess.TimeoutExpired):
            process.kill()
    else:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        except OSError:
            process.kill()


def _run_script(script, arguments, timeout):
    with tempfile.TemporaryFile() as output_file:
        options = {}
        if os.name == "nt":
            options["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
        else:
            options["start_new_session"] = True
        process = subprocess.Popen(
            [sys.executable, "-c", script, *arguments],
            stdout=output_file,
            stderr=subprocess.STDOUT,
            **options,
        )
        timed_out = False
        try:
            process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            _kill_process_tree(process)
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        output_file.seek(0)
        output = output_file.read().decode("utf-8", errors="replace")
    return ProcessResult(process.returncode, output, timed_out)


def _read_marker(output, marker):
    for line in reversed(output.splitlines()):
        if line.startswith(marker):
            return json.loads(line[len(marker):])
    return None


def _collect(pytest_args, timeout) -> tuple[ProcessResult, list[str] | None]:
    result = _run_script(COLLECT_SCRIPT, pytest_args, timeout)
    nodeids = _read_marker(result.output, NODE_IDS_MARKER)
    if nodeids is None:
        return result, None
    if not isinstance(nodeids, list) or not all(isinstance(nodeid, str) for nodeid in nodeids):
        return result, None
    return result, nodeids


def _classify(result):
    if result.timed_out:
        return "TIMEOUT"
    outcomes = _read_marker(result.output, OUTCOMES_MARKER)
    if result.returncode == 0 and isinstance(outcomes, list) and outcomes:
        outcome = outcomes[-1]
        if outcome["wasxfail"]:
            return "XFAIL" if outcome["outcome"] == "skipped" else "XPASS"
        if outcome["outcome"] == "skipped":
            return "SKIP"
        return "PASS"
    if result.returncode:
        return "FAIL" if isinstance(outcomes, list) and outcomes else "CRASH"
    return "CRASH"


def _visible_output(output, marker):
    return "\n".join(line for line in output.splitlines() if not line.startswith(marker)).strip()


def _run_test(nodeid, timeout):
    result = _run_script(RUN_TEST_SCRIPT, [nodeid], timeout)
    return nodeid, _classify(result), _visible_output(result.output, OUTCOMES_MARKER)


def _positive_float(value):
    parsed = float(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be greater than zero")
    return parsed


def _positive_int(value):
    parsed = int(value)
    if parsed < 1:
        raise argparse.ArgumentTypeError("must be at least one")
    return parsed


def main(argv=None):
    started = time.monotonic()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=_positive_float, default=DEFAULT_TIMEOUT, help="per-test timeout in seconds")
    parser.add_argument(
        "--collection-timeout",
        type=_positive_float,
        default=DEFAULT_COLLECTION_TIMEOUT,
        help="collection timeout in seconds",
    )
    parser.add_argument("--workers", type=_positive_int, default=DEFAULT_WORKERS,
                        help="maximum concurrent test processes")
    options, pytest_args = parser.parse_known_args(argv)
    if not pytest_args:
        pytest_args = ["tests"]

    import pyppmd

    print("backend:", pyppmd.Ppmd7Decoder.__module__, flush=True)
    collection, nodeids = _collect(pytest_args, options.collection_timeout)
    if collection.timed_out:
        print(f"Collection timed out after {options.collection_timeout:g}s\n{collection.output}", flush=True)
        return 1
    if collection.returncode and not (collection.returncode == 5 and nodeids == []):
        print(f"Collection failed with exit code {collection.returncode}\n{collection.output}", flush=True)
        return 1
    if nodeids is None:
        print(f"Collection did not report test IDs\n{collection.output}", flush=True)
        return 1
    if not nodeids:
        print(f"No tests collected\n{collection.output}", flush=True)
        return 1

    counts = {name: 0 for name in ("PASS", "SKIP", "XFAIL", "XPASS", "FAIL", "CRASH", "TIMEOUT")}
    with concurrent.futures.ThreadPoolExecutor(max_workers=options.workers) as pool:
        futures = [pool.submit(_run_test, nodeid, options.timeout) for nodeid in nodeids]
        failed = False
        for future in concurrent.futures.as_completed(futures):
            nodeid, status, output = future.result()
            counts[status] += 1
            print(f"{status} {nodeid}", flush=True)
            if status in ("FAIL", "CRASH", "TIMEOUT"):
                failed = True
                if output:
                    print(output, flush=True)

    summary = ", ".join(f"{count} {name.lower()}" for name, count in counts.items() if count)
    print(f"{summary or '0 tests'} in {time.monotonic() - started:.2f}s", flush=True)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
