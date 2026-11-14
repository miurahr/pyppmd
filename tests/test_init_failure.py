import os
import subprocess
import sys
import textwrap

import pytest

import pyppmd

# Largest memory size accepted by both the C extension and the CFFI implementation.
LARGE_MEM_SIZE = 0xFFFFFFFF - 12 * 3

# Run the constructor in a child process with a limited address space, so that the
# model allocation fails.  The limit is computed from the child's own address space
# after importing pyppmd, so it does not depend on the interpreter's footprint.
CHILD_TEMPLATE = """
    import resource
    import sys

    import pyppmd

    def vm_size():
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmSize:"):
                    return int(line.split()[1]) * 1024
        raise RuntimeError("VmSize not found")

    limit = vm_size() + (64 << 20)
    resource.setrlimit(resource.RLIMIT_AS, (limit, limit))

    {body}
    """

linux_only = pytest.mark.skipif(not sys.platform.startswith("linux"), reason="RLIMIT_AS is reliable only on Linux")
no_sanitizer = pytest.mark.skipif(
    "asan" in os.environ.get("LD_PRELOAD", ""), reason="AddressSanitizer reserves address space beyond RLIMIT_AS"
)
c_ext_only = pytest.mark.skipif(
    not pyppmd.Ppmd7Decoder.__module__.startswith("_ppmd"), reason="checks C extension object state"
)


def run_child(body: str) -> subprocess.CompletedProcess:
    code = textwrap.dedent(CHILD_TEMPLATE).format(body=textwrap.dedent(body).strip())
    return subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, timeout=60)


def assert_failed_cleanly(proc: subprocess.CompletedProcess, expected=("MemoryError", "PpmdError")):
    # A negative return code means the child was killed by a signal (SIGABRT, SIGSEGV, SIGBUS).
    assert proc.returncode >= 0, "child killed by signal {}: {}".format(-proc.returncode, proc.stderr)
    assert proc.returncode == 1, proc.stderr
    last_line = proc.stderr.strip().splitlines()[-1]
    assert any(name in last_line for name in expected), proc.stderr


@linux_only
@no_sanitizer
@pytest.mark.parametrize("cls_name", ["Ppmd7Decoder", "Ppmd7Encoder", "Ppmd8Decoder", "Ppmd8Encoder"])
def test_init_failure_large_mem_size(cls_name):
    proc = run_child("pyppmd.{}(6, {})".format(cls_name, LARGE_MEM_SIZE))
    assert_failed_cleanly(proc)


@linux_only
@no_sanitizer
@pytest.mark.parametrize("cls_name", ["Ppmd7Decoder", "Ppmd7Encoder", "Ppmd8Decoder", "Ppmd8Encoder"])
def test_init_failure_repeated(cls_name):
    # Repeated failures followed by a garbage collection must not touch freed memory.
    body = """
    import gc
    for _ in range(20):
        try:
            pyppmd.{0}(6, {1})
        except MemoryError:
            pass
        else:
            sys.exit(2)
    gc.collect()
    raise MemoryError("done")
    """.format(cls_name, LARGE_MEM_SIZE)
    proc = run_child(body)
    assert_failed_cleanly(proc, expected=("MemoryError: done",))


@linux_only
@no_sanitizer
@c_ext_only
@pytest.mark.parametrize("cls_name", ["Ppmd7Decoder", "Ppmd8Decoder"])
def test_decode_after_init_failure(cls_name):
    # A subclass may swallow the error from __init__ and keep the object alive.
    body = """
    class Keep(pyppmd.{0}):
        def __init__(self, *args):
            try:
                super().__init__(*args)
            except MemoryError:
                pass

    obj = Keep(6, {1})
    try:
        obj.decode(b"\\x00" * 16, 10)
    except RuntimeError:
        pass
    else:
        sys.exit(2)
    del obj
    raise MemoryError("done")
    """.format(cls_name, LARGE_MEM_SIZE)
    proc = run_child(body)
    assert_failed_cleanly(proc, expected=("MemoryError: done",))


@c_ext_only
@pytest.mark.parametrize("cls_name", ["Ppmd7Decoder", "Ppmd7Encoder", "Ppmd8Decoder", "Ppmd8Encoder"])
def test_uninitialized_object(cls_name):
    # Objects created without __init__ must neither crash on use nor on deallocation.
    # Run in a child process so that a crash is reported as a test failure.
    if cls_name.endswith("Decoder"):
        calls = ["obj.decode(b'\\x00' * 16, 10)"]
    else:
        calls = ["obj.encode(b'abc')", "obj.flush()"]
    lines = ["import pyppmd", "obj = pyppmd.{0}.__new__(pyppmd.{0})".format(cls_name)]
    for call in calls:
        lines += ["try:", "    " + call, "except RuntimeError:", "    pass", "else:", "    raise SystemExit(2)"]
    lines += ["del obj"]
    proc = subprocess.run([sys.executable, "-c", "\n".join(lines)], capture_output=True, text=True, timeout=60)
    assert proc.returncode == 0, "rc={}: {}".format(proc.returncode, proc.stderr)


def test_ppmd7_range_decoder_init_failure():
    # The first byte of a Ppmd7 (7z) stream must be zero.
    decoder = pyppmd.Ppmd7Decoder(6, 16 << 20)
    with pytest.raises(pyppmd.PpmdError):
        decoder.decode(b"\x01" + b"\x00" * 100, 10)


def test_ppmd8_range_decoder_init_failure():
    # An initial code value of 0xFFFFFFFF is rejected by the Ppmd8 range decoder.
    decoder = pyppmd.Ppmd8Decoder(6, 16 << 20)
    with pytest.raises(pyppmd.PpmdError):
        decoder.decode(b"\xff" * 100, 10)
