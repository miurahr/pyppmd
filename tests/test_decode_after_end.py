import random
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
    r = subprocess.run([sys.executable, "-c", CHILD, name], capture_output=True)
    assert r.returncode == 0, r.stderr.decode(errors="replace")


def test_ppmd7_decode_after_random_end():
    random_data = random.Random(3011).randbytes(256 * 1024)
    dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
    remaining = 1 << 19
    out = dec.decode(random_data[:65536], remaining)
    assert dec.eof
    for k in range(1, 4):
        assert dec.decode(random_data[k * 65536 : (k + 1) * 65536], remaining - len(out)) == b""
        assert dec.eof


def test_ppmd7_decode_after_endmark():
    enc = pyppmd.Ppmd7Encoder(6, 16 << 20)
    packed = enc.encode(data) + enc.flush(endmark=True)
    dec = pyppmd.Ppmd7Decoder(6, 16 << 20)
    assert dec.decode(packed, len(data) + 10) == data
    assert dec.eof
    assert not dec.needs_input
    assert dec.decode(b"\0" * 16, 10) == b""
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
    assert dec.decode(b"", -1) == b""
    assert dec.eof


@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
def test_decode_after_error(name):
    cls = pyppmd.Ppmd7Decoder if name == "ppmd7" else pyppmd.Ppmd8Decoder
    for seed in range(3000, 3100):
        random_data = random.Random(seed).randbytes(4096)
        dec = cls(6, 16 << 20)
        try:
            dec.decode(random_data, 1 << 16)
        except Exception:  # C raises ValueError, cffi raises PpmdError
            assert dec.decode(random_data, 1 << 16) == b""
            return
    pytest.skip("no corrupted-data error found")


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
