import subprocess
import sys

import pytest

import pyppmd

data = b"This file is located in a folder.This file is located in the root."

# Decoding again after the model returned end mark or error must not touch
# the finished model state (GHSA-rhhf-rggw-xcx8).
CHILD = r"""
import random
import sys
import pyppmd
name = sys.argv[1]
cls = pyppmd.Ppmd7Decoder if name == "ppmd7" else pyppmd.Ppmd8Decoder
for seed in range(3000, 3020):
    data = random.Random(seed).randbytes(256 * 1024)
    dec = cls(6, 16 << 20)
    remaining = 1 << 19
    for k in range(4):
        try:
            out = dec.decode(data[k * 65536 : (k + 1) * 65536], remaining)
        except Exception:  # C raises ValueError, cffi raises PpmdError
            continue
        remaining -= len(out)
"""


@pytest.mark.timeout(120)
@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
def test_decode_random_data_no_crash(name):
    r = subprocess.run([sys.executable, "-c", CHILD, name], capture_output=True, timeout=120)
    assert r.returncode == 0, r.stderr.decode(errors="replace")


RANDOM_END_CHILD = r"""
import random
import pyppmd

random_data = random.Random(3011).randbytes(256 * 1024)
dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
remaining = 1 << 19
out = dec.decode(random_data[:65536], remaining)
assert dec.eof
for k in range(1, 4):
    assert dec.decode(random_data[k * 65536 : (k + 1) * 65536], remaining - len(out)) == b""
    assert dec.eof
"""


def test_ppmd7_decode_after_random_end():
    result = subprocess.run([sys.executable, "-c", RANDOM_END_CHILD], capture_output=True, timeout=30)
    assert result.returncode == 0, result.stderr.decode(errors="replace")


def test_ppmd7_decode_after_endmark():
    enc = pyppmd.Ppmd7Encoder(6, 16 << 20)
    packed = enc.encode(data) + enc.flush(endmark=True)
    dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
    assert dec.decode(packed, len(data) + 10) == data
    assert dec.eof
    assert not dec.needs_input
    assert dec.decode(b"\0" * 16, 10) == b""
    assert dec.decode(b"\0", 10) == b""
    assert dec.decode(b"", 10) == b""
    assert dec.eof


def test_ppmd8_decode_after_endmark():
    enc = pyppmd.Ppmd8Encoder(6, 8 << 20)
    packed = enc.encode(data) + enc.flush(endmark=True)
    dec = pyppmd.Ppmd8Decoder(6, 8 << 20)
    assert dec.decode(packed, -1) == data
    assert dec.eof
    assert not dec.needs_input
    assert dec.decode(b"\0" * 16, 10) == b""
    assert dec.decode(b"\0", 10) == b""
    assert dec.decode(b"", -1) == b""
    assert dec.eof


MODEL_ERROR_CHILD = r"""
import random
import sys
import pyppmd

name, seed = sys.argv[1], int(sys.argv[2])
cls = pyppmd.Ppmd7Decoder if name == "ppmd7" else pyppmd.Ppmd8Decoder
if cls.__module__ != "_ppmd":
    from pyppmd.cffi.cffi_ppmd import _allocated
    allocations = len(_allocated)
data = (b"\0" if name == "ppmd7" else b"") + random.Random(seed).randbytes(4096)
initial_code = data[1:5] if name == "ppmd7" else data[:4]
assert initial_code != b"\xff" * 4
dec = cls(6, 16 << 20)
invalid = bytearray(data)
try:
    dec.decode(invalid, 1 << 16)
except Exception as exc:
    if cls.__module__ == "_ppmd":
        assert type(exc) is ValueError and str(exc) == "L1595: Corrupted input data."
    elif name == "ppmd7":
        assert isinstance(exc, pyppmd.PpmdError) and str(exc) == "DecodeError."
    else:
        assert type(exc) is ValueError and str(exc) == "Corrupted archive data."
else:
    raise AssertionError("expected model error")
if cls.__module__ != "_ppmd":
    assert len(_allocated) == allocations
invalid.extend(b"x")
assert not dec.needs_input
assert not dec.eof
for value in (bytearray(), bytearray(b"\0"), bytearray(data)):
    assert dec.decode(value, 10) == b""
    assert not dec.eof
    value.extend(b"x")
"""


@pytest.mark.parametrize("name,seed", [("ppmd7", 3016), ("ppmd8", 3000)])
def test_decode_after_model_error(name, seed):
    result = subprocess.run(
        [sys.executable, "-c", MODEL_ERROR_CHILD, name, str(seed)], capture_output=True, timeout=30
    )
    assert result.returncode == 0, result.stderr.decode(errors="replace")


INIT_ERROR_CHILD = r"""
import sys
import pyppmd

name = sys.argv[1]
cls = pyppmd.Ppmd7Decoder if name == "ppmd7" else pyppmd.Ppmd8Decoder
if cls.__module__ != "_ppmd":
    from pyppmd.cffi.cffi_ppmd import _allocated
    allocations = len(_allocated)
dec = cls(6, 16 << 20)
if sys.argv[2] == "short":
    short = bytearray(b"1234")
    try:
        dec.decode(short, 10)
    except ValueError as exc:
        assert str(exc) == "Not enough data for starting decompression."
    else:
        raise AssertionError("expected short initial input error")
    assert not dec.eof
    short.extend(b"5")
    encoder_cls = pyppmd.Ppmd7Encoder if name == "ppmd7" else pyppmd.Ppmd8Encoder
    enc = encoder_cls(6, 16 << 20)
    packed = bytearray(enc.encode(b"hello") + enc.flush(endmark=True))
    assert dec.decode(packed, 6) == b"hello"
    packed.extend(b"x")
    assert dec.eof
    for value in (bytearray(), bytearray(b"x"), bytearray(b"extra data")):
        assert dec.decode(value, 10) == b""
        value.extend(b"x")
    if cls.__module__ != "_ppmd":
        allocations = len(_allocated)
    dec = cls(6, 16 << 20)
invalid = bytearray(b"\1\0\0\0\0" if name == "ppmd7" else b"\xff" * 5)
try:
    dec.decode(invalid, 10)
except ValueError as exc:
    assert str(exc) == "Corrupted input data."
else:
    raise AssertionError("expected range initialization error")
if cls.__module__ != "_ppmd":
    assert len(_allocated) == allocations
invalid.extend(b"x")
assert not dec.needs_input
assert not dec.eof
for value in (bytearray(), bytearray(b"x"), bytearray(b"extra data")):
    assert dec.decode(value, 10) == b""
    assert not dec.eof
    value.extend(b"x")
if cls.__module__ != "_ppmd":
    try:
        with cls(6, 16 << 20) as context_dec:
            context_dec.decode(bytes(invalid[:5]), 10)
    except ValueError as exc:
        assert str(exc) == "Corrupted input data."
    else:
        raise AssertionError("expected range initialization error")
    assert len(_allocated) == allocations
"""


@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
@pytest.mark.parametrize("case", ["short", "initialization"])
def test_decode_after_initialization_error(name, case):
    result = subprocess.run([sys.executable, "-c", INIT_ERROR_CHILD, name, case], capture_output=True, timeout=30)
    assert result.returncode == 0, result.stderr.decode(errors="replace")


@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
def test_initial_buffer_size_is_in_bytes(name):
    child = r"""
import sys
import pyppmd
cls = pyppmd.Ppmd7Decoder if sys.argv[1] == "ppmd7" else pyppmd.Ppmd8Decoder
dec = cls(6, 16 << 20)
value = bytearray(16)
view = memoryview(value).cast("I")
assert dec.decode(view, 1) == b"\0"
assert not dec.eof
view.release()
value.extend(b"x")
"""
    result = subprocess.run([sys.executable, "-c", child, name], capture_output=True, timeout=30)
    assert result.returncode == 0, result.stderr.decode(errors="replace")


def test_ppmd7_eof_not_set_mid_stream():
    # A run of zero bytes leaves the range decoder Code at zero in the middle of the stream.
    src = bytes(4096) + data
    enc = pyppmd.Ppmd7Encoder(6, 16 << 20)
    packed = enc.encode(src) + enc.flush(endmark=True)
    dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
    result = b""
    for i in range(0, len(packed), 7):
        result += dec.decode(packed[i : i + 7], len(src) - len(result))
        if len(result) < len(src):
            assert not dec.eof
    while len(result) < len(src):
        result += dec.decode(b"\0", len(src) - len(result))
    assert result == src


def test_ppmd7_zero_range_code_is_not_eof():
    dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
    # Five zero bytes initialize Code to zero and the next zero leaves it there.
    assert dec.decode(b"\0" * 16, 1) == b"\0"
    assert not dec.eof


def test_ppmd7_marker_free_stream_is_not_eof():
    enc = pyppmd.Ppmd7Encoder(6, 16 << 20)
    packed = enc.encode(data) + enc.flush(endmark=False)
    dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
    assert dec.decode(packed, len(data) // 2) == data[: len(data) // 2]
    assert not dec.eof
    assert dec.decode(b"", len(data) - len(data) // 2) == data[len(data) // 2 :]
    assert not dec.eof
