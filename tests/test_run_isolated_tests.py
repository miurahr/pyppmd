import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RUNNER = ROOT / "utils" / "run_isolated_tests.py"


def run_runner(*arguments, timeout=30, test_timeout=4):
    return subprocess.run(
        [
            sys.executable,
            str(RUNNER),
            "--timeout",
            str(test_timeout),
            "--collection-timeout",
            "30",
            *map(str, arguments),
        ],
        cwd=ROOT,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def test_collects_parametrized_items_and_reports_outcomes(tmp_path):
    test_file = tmp_path / "test_cases.py"
    test_file.write_text(
        "import pytest\n"
        "@pytest.mark.parametrize('value', [1, 2])\n"
        "def test_pass(value): assert value > 0\n"
        "def test_skip(): pytest.skip('not applicable')\n"
        "@pytest.mark.xfail(reason='expected')\n"
        "def test_xfail(): assert False\n"
        "def test_fail(): assert False\n"
        "def test_crash():\n"
        "    import os\n"
        "    os._exit(17)\n"
    )

    result = run_runner(test_file, "--workers", "2")

    assert result.returncode == 1
    assert f"PASS {test_file}::test_pass[1]" in result.stdout
    assert f"PASS {test_file}::test_pass[2]" in result.stdout
    assert f"SKIP {test_file}::test_skip" in result.stdout
    assert f"XFAIL {test_file}::test_xfail" in result.stdout
    assert f"FAIL {test_file}::test_fail" in result.stdout
    assert f"CRASH {test_file}::test_crash" in result.stdout


def test_reports_collection_failure_and_empty_selection(tmp_path):
    broken = tmp_path / "test_broken.py"
    broken.write_text("def test_broken(:\n")

    result = run_runner(broken)

    assert result.returncode == 1
    assert "Collection failed" in result.stdout

    valid = tmp_path / "test_valid.py"
    valid.write_text("def test_present(): pass\n")
    result = run_runner(valid, "-k", "not_present")

    assert result.returncode == 1
    assert "No tests collected" in result.stdout


def test_timeout_kills_test_process_tree(tmp_path):
    child_started = tmp_path / "child-started"
    child_finished = tmp_path / "child-finished"
    test_file = tmp_path / "test_hang.py"
    child_code = (
        "import time\n"
        "from pathlib import Path\n"
        f"Path({str(child_started)!r}).write_text('started')\n"
        "time.sleep(7)\n"
        f"Path({str(child_finished)!r}).write_text('finished')\n"
    )
    test_file.write_text(
        "import subprocess, sys, time\n"
        "def test_hang():\n"
        f"    subprocess.Popen([sys.executable, '-c', {child_code!r}])\n"
        "    time.sleep(30)\n"
    )

    result = run_runner("--workers", "1", test_file, timeout=30, test_timeout=5)

    assert result.returncode == 1
    assert f"TIMEOUT {test_file}::test_hang" in result.stdout
    assert child_started.exists()
    time.sleep(7.5)
    assert not child_finished.exists(), "timed-out test left its child process running"
