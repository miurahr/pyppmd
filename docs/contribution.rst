.. _contributor_guide:

:tocdepth: 2

*****************
Contributor guide
*****************

Development environment
=======================

If you’re reading this, you’re probably interested in contributing to pyppmd.
Thank you very much! The purpose of this guide is to get you to the point
where you can make improvements to the PyPPMd and share them with the rest of the team.


Setup Python and C compiler
---------------------------

The PyPPMd is written in the Python and C languages bound with both CFFI, C Foreign
Function Interface, and CPython C/C++ API.
CFFI is used for PyPy3 and CPython API is used for CPython.

Python installation for various platforms with various ways.
You need to install Python environment which support `pip` command.
Venv/Virtualenv is recommended for development.

The test suite runs with tox on CPython 3.10 to 3.15, the free-threaded CPython 3.15t,
and PyPy 3.11; see ``envlist`` in ``pyproject.toml``.
If you want to run all the tests with these versions on your local machine,
you should install these versions. You can also run the tests in the CI environment on
GitHub Actions.

You need a C compiler and the Python development headers. No thread library is needed:
see :ref:`portability`.


Get Early Feedback
------------------

If you are contributing, do not feel the need to sit on your contribution
until it is perfectly polished and complete. It helps everyone involved
for you to seek feedback as early as you possibly can.
Submitting an early, unfinished version of your contribution
for feedback in no way prejudices your chances of getting that contribution accepted,
and can save you from putting a lot of work into a contribution that is not suitable for the project.


Code Contribution
=================

Steps submitting code
---------------------

When contributing code, you’ll want to follow this checklist:

1. Fork the repository on GitHub.

2. Run the tox tests to confirm they all pass on your system. If they don’t, you’ll need
   to investigate why they fail. If you’re unable to diagnose this yourself,
   raise it as a bug report.

3. Write tests that demonstrate your bug or feature. Ensure that they fail.

4. Make your change.

5. Run the entire test suite again using tox, confirming that all tests pass
   including the ones you just added.

6. Send a GitHub Pull Request to the main repository’s main branch.
   GitHub Pull Requests are the expected method of code collaboration on this project.

Code review
-----------

Contribution will not be merged until they have been code reviewed. There are limited
reviewer in the team, reviews from other contributors are also welcome.
You should implemented a review feedback unless you strongly object to it.


Code style
----------

The pyppmd uses ruff for linting and formatting. In addition to the standard PEP8,
we have an extended guidelines.

* line length should not exceed 125 characters.
* ``ruff check`` and ``ruff format`` are enforced.

Run the checks with tox:

.. code-block:: console

    tox -e check


Test cases
----------

There are several types of tests and we measure coverage:

* Unit tests for encode and decode, single data, and multiple data.
* Integration test with CSV file which size is larger than buffer size.
* Golden tests: streams in ``tests/data/*_golden`` were verified with the former threaded
  decoders, and the decoders must reproduce them in one call, in chunks, and byte by byte.
  The fixtures cannot be regenerated, because the threaded decoders were removed.
* Tests with malformed, truncated and corrupted streams.
* Tests that share decoders between threads.
* Hypothesis fuzzing test. Run a longer fuzzing session with
  ``pytest --hypothesis-profile=fuzz tests/test_fuzzer.py``.

All tests should be passed before merging.

The C extension and the CFFI extension must behave the same.
On CPython, the tests use the C extension; run them on PyPy, for example with
``tox -e pypy-3.11``, to test the CFFI extension.

Memory errors in the C code are checked with AddressSanitizer and UndefinedBehaviorSanitizer.
The CI runs the decoder tests with them; on Linux with gcc, run the same check with:

.. code-block:: console

    utils/asan_test.sh


.. _portability:

Portability
-----------

pyppmd builds on any platform that has a C compiler and CPython, including platforms
without POSIX threads, or with an incomplete pthreads implementation, such as Android.
The decoders used a background thread until pyppmd 1.3; it was removed so that pyppmd
builds without a thread library (#124). Keep it that way:

* The C code in ``src/lib`` and ``src/ext`` uses only the C standard library and the CPython API.
  Do not include ``pthread.h``, ``windows.h``, ``unistd.h`` or other OS specific headers,
  and do not add ``-pthread`` or thread libraries to the build.
* Each object serializes its method calls with a lock: ``PyThread_type_lock`` from CPython
  in the C extension, ``threading.Lock`` in the CFFI extension.
* The C extension may release the GIL (``Py_BEGIN_ALLOW_THREADS``) only around pure C code
  that does not call the Python API.

On Linux, check that the extension does not need a thread library:

.. code-block:: console

    python setup.py build_ext --inplace
    nm -D --undefined-only src/pyppmd/c/_ppmd*.so | grep pthread   # should print nothing


C bindings development
======================

Debuggng bindings has always been itchy task for developers.
Even proprietary modern IDEs, such as PyCharm Professional/CLion, does not provide
a cross debugging feature.
Ref: https://youtrack.jetbrains.com/issue/CPP-5797

PyPpmd project source has a hacky way to do it.

CMake
-----

The project has a `CMakeLists.txt` file to run cross-debugging,
CMake is a cross-platform builder meta tool for C/C++ projects.
You can run PyPpmd project as a C project using the file.

Jetbrains CLion
---------------

CLion is an IDE tool for C/C++ development that support CMake for build configuration.
You can use CLion for PyPpmd development.

Dependency
----------

- Python 3.10 or later
- python development files (for example python3.12-dev package)
- venv
- GCC or CLang C/C++ compiler
- CMake 3.19 or later

``pytest_runner`` uses POSIX APIs (``unistd.h``, ``execl``), so the CMake debugging setup
works on Linux and macOS. It is a development helper only; building pyppmd itself does not need it.

When you want to change target python variation and version, please edit these lines in CMakeLists.txt

.. code-block:: cmake

    set(PY_VERSION 3.12)
    set(Python_FIND_IMPLEMENTATIONS CPython)


Manual build and run
--------------------

TL;DR

.. code-block:: console

    mkdir cmake-build
    cd cmake-build
    cmake ..
    make pytest_runner
    gdb ./pytest_runner ../tests


pytest_runner is a generated program that help you run pytest under C/C++ debugger.
You may want to run it on IDE environment.

You can also run pytest with tox

.. code-block:: console

    tox -e 3.12


Library build
-------------

.. code-block:: console

    cd cmake-build
    make pyppmd


CMake targets and files
-----------------------

There are several targets you can build.

pytest_runner:
    A C++ program that launch python and pytest. The source code is generated by CMake
    configuration onto cmake build directory (cmake-build in above example).

generate_ext:
    A virtual target to produce C extension for CPython.

generate_cffi:
    A virtual target to produce CFFI extension in place.

build_ext:
    Build the C extension with CMake and copy it into ``src/pyppmd/c``.

run_pytest:
    Build ``pytest_runner`` and run the test suite with it.

run_tox:
    Run tox in the virtualenv of the build directory.

pyppmd:
    compile C files into static library file. Just convenient target for compilation.

venv.stamp:
    interim target to produce virtualenv environment for pytest_runner
