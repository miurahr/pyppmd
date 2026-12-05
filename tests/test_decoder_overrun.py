import subprocess
import sys

import pytest

import pyppmd

ORDER, MEM = 6, 1 << 20
data = (b"alpha\n" * 100) + (bytes(range(64)) * 16)

# Decoding past the end of the stream parks the decoder worker in the middle of a symbol.
# The worker must not touch the released output/input buffers afterwards (GHSA-rhhf-rggw-xcx8).
CHILD = r"""
import sys
import pyppmd
ORDER, MEM = 6, 1 << 20
data = (b"alpha\n" * 100) + (bytes(range(64)) * 16)
name = sys.argv[1]
for _ in range(5):
    if name == "ppmd7":
        enc = pyppmd.Ppmd7Encoder(ORDER, MEM)
        packed = enc.encode(data) + enc.flush()
        dec = pyppmd.Ppmd7Decoder(ORDER, MEM)
    else:
        enc = pyppmd.Ppmd8Encoder(ORDER, MEM)
        packed = enc.encode(data) + enc.flush(endmark=False)
        dec = pyppmd.Ppmd8Decoder(ORDER, MEM)
    out = dec.decode(packed, len(data) + 65536)
    assert out[: len(data)] == data
    out = dec.decode(b"", 65536)
    out = dec.decode(b"\0" * 16, 0)
    # length=-1 (unlimited) is a trigger on the C backend; the CFFI Ppmd7Decoder
    # rejects negative lengths, so over-request with a large positive length there.
    unlimited = -1 if name == "ppmd8" or type(dec).__module__ == "_ppmd" else 1 << 20
    out = dec.decode(b"\0" * 16, unlimited)
    del dec
"""


def _packed(name):
    if name == "ppmd7":
        enc = pyppmd.Ppmd7Encoder(ORDER, MEM)
        return enc.encode(data) + enc.flush(), pyppmd.Ppmd7Decoder(ORDER, MEM)
    enc = pyppmd.Ppmd8Encoder(ORDER, MEM)
    return enc.encode(data) + enc.flush(endmark=False), pyppmd.Ppmd8Decoder(ORDER, MEM)


@pytest.mark.timeout(120)
@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
def test_decode_overrequest_no_heap_corruption(name):
    for _ in range(10):
        r = subprocess.run([sys.executable, "-c", CHILD, name], capture_output=True)
        assert r.returncode == 0, r.stderr.decode(errors="replace")


@pytest.mark.timeout(20)
@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
def test_decode_parked_worker_zero_length(name):
    packed, dec = _packed(name)
    half = len(packed) // 2
    result = dec.decode(packed[:half], len(data))
    # worker is parked waiting for input; a zero-length request must not resume it
    assert dec.decode(packed[half:], 0) == b""
    result += dec.decode(b"", len(data) - len(result))
    while len(result) < len(data):
        out = dec.decode(b"\0", len(data) - len(result))
        assert len(out) > 0
        result += out
    assert result == data


@pytest.mark.timeout(20)
@pytest.mark.parametrize("name", ["ppmd7", "ppmd8"])
def test_decode_one_byte_chunks(name):
    packed, dec = _packed(name)
    # the first call needs at least 5 bytes to initialize the range decoder
    result = dec.decode(packed[:5], len(data))
    for i in range(5, len(packed)):
        out = dec.decode(packed[i : i + 1], len(data) - len(result))
        assert len(result) + len(out) <= len(data)
        result += out
    while len(result) < len(data):
        out = dec.decode(b"\0", len(data) - len(result))
        assert len(out) > 0
        result += out
    assert result == data
