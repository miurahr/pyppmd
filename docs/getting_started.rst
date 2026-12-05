.. _getting_started:

Getting started
===============

Install
-------

The pyppmd is written in Python and C, bound with both the CPython C API and CFFI.
It can be installed from PyPI (the Python Package Index) with the standard ``pip`` command:

.. code-block:: console

    pip install pyppmd

pyppmd requires Python 3.10 or later.
On CPython, pip installs a wheel with the CPython C extension.
On PyPy, it installs a wheel with the CFFI extension.
Binary wheels are published for Windows, macOS and Linux (manylinux and musllinux);
see the `PyPI page <https://pypi.org/project/pyppmd/#files>`_ for the current list.

Build from source
-----------------

When no wheel matches your platform, pip builds pyppmd from the source distribution.
The build needs only:

* a C compiler,
* the Python development headers (for example the ``python3-dev`` package on Debian/Ubuntu).

pyppmd does not depend on any thread library. The C code uses only the C standard library and
the CPython API, so it builds on platforms without POSIX threads (pthreads), or with an
incomplete pthreads implementation. For example, Android (Termux) does not provide
``pthread_cancel``, which made the build of pyppmd 1.3.1 and earlier fail there (#124).

To build from a source checkout:

.. code-block:: console

    git clone https://github.com/miurahr/pyppmd.git
    cd pyppmd
    pip install .

Thread safety
-------------

Encoder, decoder, compressor and decompressor objects can be shared between threads:
each method call holds a lock of its object, so calls on one object run one at a time.
Using one object per stream is still recommended, because the order of calls from several
threads decides the output.
pyppmd does not start threads of its own.
The C extension releases the GIL while it decodes, so decoders in different threads can run in parallel.

Upgrading from pyppmd 1.3
-------------------------

Earlier versions decoded in a background thread. The decoders are now synchronous, and
``Ppmd7Decoder.decode()`` and ``Ppmd8Decoder.decode()`` take a keyword-only ``final`` argument.

Pass ``final=True`` with the last input of a stream. Until then, the decoder keeps a small
unconsumed tail of the input internally, so it may return less output than expected:

.. code-block:: python

    dec = pyppmd.Ppmd7Decoder(max_order=6, mem_size=16 << 20)
    result = dec.decode(compressed, length, final=True)

The workaround of feeding an extra ``b"\0"`` byte at the end of the input is no longer
needed: with ``final=True``, the decoder treats the missing tail as zero bytes.
In the same way, pass ``final=True`` to the last call of :py:meth:`PpmdDecompressor.decompress`.
