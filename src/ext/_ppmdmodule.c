/* pyppmd module for Python 3.6+
   ---
   Borrows BlocksOutputBuffer, unused data buffer functions
   from pyzstd module - BSD-3 licensed by Ma Lin.
   https://github.com/animalize/pyzstd
 */

#define PY_SSIZE_T_CLEAN
#include "Python.h"
#include "pythread.h"   /* For Python 3.6 */
#include "structmember.h"

#if defined(_WIN32) && defined(timezone)
#undef timezone
#endif

#include "Ppmd7.h"
#include "Ppmd8.h"

#include "Buffer.h"
#include "ThreadDecoder.h"

#ifndef Py_UNREACHABLE
    #define Py_UNREACHABLE() assert(0)
#endif

#include "blockoutput.h"

/* Grow callback for BufferWriter. Calls Python C API, so the GIL must be held
   while the encoder runs. */
static int
BufferWriter_Grow(void *p) {
    BufferWriter *writer = (BufferWriter *)p;
    return OutputBuffer_Grow((BlocksOutputBuffer *)writer->growArg, writer->outBuffer);
}

static inline void
BufferWriter_Setup(BufferWriter *writer, OutBuffer *out, BlocksOutputBuffer *buffer) {
    writer->Write = (void (*)(void *, Byte)) Writer;
    writer->outBuffer = out;
    writer->t = NULL;
    writer->Grow = BufferWriter_Grow;
    writer->growArg = buffer;
    writer->error = 0;
}

static IAlloc allocator = {
        PyMem_Malloc,
        PyMem_Free
};

typedef struct {
    PyObject_HEAD

    /* Thread lock for compressing */
    PyThread_type_lock lock;

    /* Ppmd7 context */
    CPpmd7 *cPpmd7;

    /* RangeEncoder */
    CPpmd7z_RangeEnc *rangeEnc;

    /* __init__ has been called, 0 or 1. */
    char inited;
    /* flush() has been called, 0 or 1. */
    char flushed;
    /* Output was lost after native state advanced, 0 or 1. */
    char failed;
} Ppmd7Encoder;

typedef struct {
    PyObject_HEAD

    /* Unconsumed input data */
    char *input_buffer;
    size_t input_buffer_size;
    size_t in_begin, in_end;

    /* Thread lock for decompressing */
    PyThread_type_lock lock;

    /* Ppmd7 context */
    CPpmd7 *cPpmd7;

    /* Range Decoder */
    CPpmd7z_RangeDec *rangeDec;

    /* Output Buffer */
    BlocksOutputBuffer *blocksOutputBuffer;

    /* Unused data */
    PyObject *unused_data;

    /* 0 if decompressor has (or may has) unconsumed input data, 0 or 1. */
    char needs_input;

    /* 1 when end mark observed */
    char eof;

    /* 1 when the model returned end mark or error; no further decoding is possible */
    char finished;

    OutBuffer *out;

    /* __init__ has been called, 0 or 1. */
    char inited;
    /* decode has been called with some data*/
    char inited2;
} Ppmd7Decoder;

typedef struct {
    PyObject_HEAD

    /* Thread lock for compress */
    PyThread_type_lock lock;

    /* Ppmd8 context */
    CPpmd8 *cPpmd8;

    /* __init__ has been called, 0 or 1. */
    char inited;
    /* flush() has been called, 0 or 1. */
    char flushed;
    /* Output was lost after native state advanced, 0 or 1. */
    char failed;
} Ppmd8Encoder;

typedef struct {
    PyObject_HEAD

    /* Unconsumed input data */
    char *input_buffer;
    size_t input_buffer_size;
    size_t in_begin, in_end;

    /* Thread lock for decompressing */
    PyThread_type_lock lock;

    /* Ppmd7 context */
    CPpmd8 *cPpmd8;

    /* Unused data */
    PyObject *unused_data;

    /* 0 if decompressor has (or may has) unconsumed input data, 0 or 1. */
    char needs_input;

    /* 1 when end mark observed */
    char eof;

    /* 1 when the model returned end mark or error; no further decoding is possible */
    char finished;

    /* Output Buffer */
    BlocksOutputBuffer *blocksOutputBuffer;

    /* __init__ has been called, 0 or 1. */
    char inited;
    /* decode has been called with some data*/
    char inited2;
} Ppmd8Decoder;

typedef struct {
    PyTypeObject *Ppmd7Encoder_type;
    PyTypeObject *Ppmd7Decoder_type;
    PyTypeObject *Ppmd8Encoder_type;
    PyTypeObject *Ppmd8Decoder_type;
    PyObject *PpmdError;
} _ppmd_state;

static _ppmd_state static_state;

#define ACQUIRE_LOCK(obj) do {                    \
    if (!PyThread_acquire_lock((obj)->lock, 0)) { \
        Py_BEGIN_ALLOW_THREADS                    \
        PyThread_acquire_lock((obj)->lock, 1);    \
        Py_END_ALLOW_THREADS                      \
    } } while (0)
#define RELEASE_LOCK(obj) PyThread_release_lock((obj)->lock)

static const char init_twice_msg[] = "__init__ method is called twice.";
static const char flush_twice_msg[] = "flush method is called twice.";
static const char failed_msg[] = "Encoder is in failed state after a previous output error.";
static const char not_initialized_msg[] = "object is not initialized.";

static inline void
clamp_max_order(unsigned long *max_order, unsigned long max) {
    assert(PPMD7_MIN_ORDER == PPMD8_MIN_ORDER);
    if (*max_order < PPMD7_MIN_ORDER) {
        *max_order = PPMD7_MIN_ORDER;
    } else if (*max_order > max) {
        *max_order = max;
    }
}

static inline void
clamp_memory_size(unsigned long *memorySize) {
    if (*memorySize < PPMD7_MIN_MEM_SIZE) {
        *memorySize = PPMD7_MIN_MEM_SIZE;
    } else if (*memorySize > PPMD7_MAX_MEM_SIZE) {
        *memorySize = PPMD7_MAX_MEM_SIZE;
    }
}

/* -----------------------
     Ppmd7Decoder code
   ------------------------ */
static PyObject *
Ppmd7Decoder_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    Ppmd7Decoder *self;
    self = (Ppmd7Decoder*)type->tp_alloc(type, 0);
    if (self == NULL) {
        return NULL;
    }
    assert(self->inited == 0);
    assert(self->inited2 == 0);

    /* Thread lock */
    self->lock = PyThread_allocate_lock();
    if (self->lock == NULL) {
        goto error;
    }
    return (PyObject*)self;

error:
    Py_XDECREF(self);
    return PyErr_NoMemory();
}

static void
Ppmd7Decoder_dealloc(Ppmd7Decoder *self)
{
    if (self->lock) {
        PyThread_free_lock(self->lock);
        self->lock = NULL;
    }
    /* Members are set only after __init__ succeeded; free whatever is non-NULL.
       The decoder thread is stopped before the model memory is released. */
    if (self->rangeDec != NULL) {
        BufferReader *bufferReader = (BufferReader *) self->rangeDec->Stream;
        if (bufferReader != NULL) {
            ppmd_info *threadInfo = bufferReader->t;
            if (threadInfo != NULL) {
                Ppmd7T_Free(self->cPpmd7, threadInfo, &allocator);
                PyMem_Free(threadInfo->out);
                PyMem_Free(threadInfo);
            }
            PyMem_Free(bufferReader->inBuffer);
            PyMem_Free(bufferReader);
        }
        PyMem_Free(self->rangeDec);
        self->rangeDec = NULL;
    }
    if (self->cPpmd7 != NULL) {
        Ppmd7_Free(self->cPpmd7, &allocator);
        PyMem_Free(self->cPpmd7);
        self->cPpmd7 = NULL;
    }
    PyMem_Free(self->blocksOutputBuffer);
    self->blocksOutputBuffer = NULL;
    PyMem_Free(self->input_buffer);
    self->input_buffer = NULL;
    Py_CLEAR(self->unused_data);
    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

PyDoc_STRVAR(Ppmd7Decoder_doc, "A PPMd compression algorithm decoder.\n\n"
                                 "Ppmd7Decoder.__init__(self, max_order, mem_size)\n"
                                 "----\n"
                                 "Initialize a Ppmd7Decoder object.\n\n"
                                 "Arguments\n"
                                 "max_order: max order for the PPM modelling ranging from 2 to 64,\n"
                                 "           higher values produce better compression ratios but are slower.\n"
                                 "           Default is 6.\n"
                                 "mem_size:  max memory size in bytes the compressor is able to use, bigger values improve compression,\n"
                                 "           raging from 10kB to physical memory size.\n"
                                 "           Default size is 16MB.\n"
                                 );

static int
Ppmd7Decoder_init(Ppmd7Decoder *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"max_order", "mem_size", NULL};
    PyObject *max_order = Py_None;
    PyObject *mem_size = Py_None;
    /* Allocated here and owned by this function until they are handed over
       to self on success. */
    CPpmd7 *cPpmd7 = NULL;
    CPpmd7z_RangeDec *rangeDec = NULL;
    BlocksOutputBuffer *blocksOutputBuffer = NULL;
    BufferReader *bufferReader = NULL;
    InBuffer *in = NULL;
    OutBuffer *out = NULL;
    ppmd_info *threadInfo = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "OO:Ppmd7Decoder.__init__", kwlist,
                                     &max_order, &mem_size)) {
        return -1;
    }

    /* Only called once */
    if (self->inited) {
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
        goto error;
    }
    self->inited = 1;

    unsigned long maximum_order = 6;
    unsigned long memory_size = 16 << 20;

    if (max_order != Py_None) {
        if (PyLong_Check(max_order)) {
            maximum_order = PyLong_AsUnsignedLong(max_order);
            if (maximum_order == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Max_order should be signed int value ranging from 2 to 16.");
                goto error;
            }
        }
        clamp_max_order(&maximum_order, PPMD7_MAX_ORDER);
    }

    if (mem_size != Py_None) {
        if (PyLong_Check(mem_size)) {
            memory_size = PyLong_AsUnsignedLong(mem_size);
            if (memory_size == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Memory size should be unsigned long value.");
                goto error;
            }
        }
        clamp_memory_size(&memory_size);
    }

    bufferReader = PyMem_Malloc(sizeof(BufferReader));
    blocksOutputBuffer = PyMem_Malloc(sizeof(BlocksOutputBuffer));
    in = PyMem_Malloc(sizeof(InBuffer));
    out = PyMem_Malloc(sizeof(OutBuffer));
    threadInfo = PyMem_Malloc(sizeof(ppmd_info));
    rangeDec = PyMem_Malloc(sizeof(CPpmd7z_RangeDec));
    cPpmd7 = PyMem_Malloc(sizeof(CPpmd7));
    if (cPpmd7 != NULL) {
        /* Construct right away so that Ppmd7_Free() is valid on cleanup. */
        Ppmd7_Construct(cPpmd7);
    }
    if (bufferReader == NULL || blocksOutputBuffer == NULL || in == NULL ||
        out == NULL || threadInfo == NULL || rangeDec == NULL || cPpmd7 == NULL) {
        goto nomem;
    }
    if (!Ppmd7_Alloc(cPpmd7, (UInt32)memory_size, &allocator)) {
        goto nomem;
    }
    /* Last step that can fail: nothing to undo for it on failure. */
    if (!Ppmd_thread_decode_init(threadInfo, &allocator)) {
        goto nomem;
    }
    Ppmd7_Init(cPpmd7, (unsigned int) maximum_order);
    bufferReader->Read = (Byte (*)(void *)) Ppmd_thread_Reader;
    bufferReader->inBuffer = in;
    bufferReader->t = threadInfo;
    rangeDec->Stream = (IByteIn *) bufferReader;
    threadInfo->in = in;
    threadInfo->out = out;

    /* Hand over ownership to self. */
    self->cPpmd7 = cPpmd7;
    self->rangeDec = rangeDec;
    self->blocksOutputBuffer = blocksOutputBuffer;
    self->eof = False;
    self->finished = False;
    self->needs_input = True;
    return 0;

nomem:
    /* Clean up only what this function allocated; self is left untouched
       so that dealloc does not see these pointers. */
    if (cPpmd7 != NULL) {
        Ppmd7_Free(cPpmd7, &allocator);
        PyMem_Free(cPpmd7);
    }
    PyMem_Free(rangeDec);
    PyMem_Free(threadInfo);
    PyMem_Free(out);
    PyMem_Free(in);
    PyMem_Free(blocksOutputBuffer);
    PyMem_Free(bufferReader);
    PyErr_NoMemory();

error:
    return -1;
}

static PyObject *
Ppmd7_unused_data_get(Ppmd7Decoder *self, void *Py_UNUSED(ignored))
{
    PyObject *ret;

    /* Thread-safe code */
    ACQUIRE_LOCK(self);

    if (!self->eof) {
        ret = PyBytes_FromStringAndSize(NULL, 0);
    } else {
        if (self->unused_data == NULL) {
            self->unused_data = PyBytes_FromStringAndSize(
                    self->input_buffer + self->in_begin,
                    self->in_end - self->in_begin);
            ret = self->unused_data;
            Py_XINCREF(ret);
        } else {
            ret = self->unused_data;
            Py_INCREF(ret);
        }
    }

    RELEASE_LOCK(self);
    return ret;
}

PyDoc_STRVAR(Ppmd7Decoder_decode_doc, "decode()\n"
             "----\n"
             "A PPMd compression decode.");

static PyObject *
Ppmd7Decoder_decode(Ppmd7Decoder *self,  PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"data", "length", NULL};
    Py_buffer data;
    int length;
    PyObject *ret = NULL;
    int output_owned = 0;
    char use_input_buffer;
    ppmd_info *threadInfo;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "y*i:Ppmd7Decoder.decode", kwlist,
                                     &data, &length)) {
        return NULL;
    }

    if (self->rangeDec == NULL) {
        PyErr_SetString(PyExc_RuntimeError, not_initialized_msg);
        PyBuffer_Release(&data);
        return NULL;
    }

    ACQUIRE_LOCK(self);

    if (self->finished) {
        /* The model already returned end mark or error; it must not be touched again. */
        ret = PyBytes_FromStringAndSize(NULL, 0);
        goto success;
    }

    if (self->inited2 == 0 && data.len < 5) {
       PyErr_SetString(PyExc_ValueError,
                       "Not enough data for starting decompression.");
       goto success;
    }

    BufferReader *reader = (BufferReader *) self->rangeDec->Stream;
    InBuffer *in = reader->inBuffer;
    threadInfo = reader->t;
    OutBuffer *out = threadInfo->out;

    /* Prepare input buffer w/wo unconsumed data */
    if (self->in_begin == self->in_end) {
        /* No unconsumed data */
        use_input_buffer = 0;

        in->src = data.buf;
        in->size = data.len;
        in->pos = 0;
    } else if (data.len == 0) {
        /* Has unconsumed data, fast path for b'' */
        assert(self->in_begin < self->in_end);

        use_input_buffer = 1;

        in->src = self->input_buffer + self->in_begin;
        in->size = self->in_end - self->in_begin;
        in->pos = 0;
    } else {
        /* Has unconsumed data */
        use_input_buffer = 1;

        /* Unconsumed data size in input_buffer */
        const size_t used_now = self->in_end - self->in_begin;
        assert(self->in_end > self->in_begin);

        /* Number of bytes we can append to input buffer */
        const size_t avail_now = self->input_buffer_size - self->in_end;
        assert(self->input_buffer_size >= self->in_end);

        /* Number of bytes we can append if we move existing contents to
           beginning of buffer */
        const size_t avail_total = self->input_buffer_size - used_now;
        assert(self->input_buffer_size >= used_now);

        if (avail_total < (size_t) data.len) {
            char *tmp;
            const size_t new_size = used_now + data.len;

            /* Allocate with new size */
            tmp = PyMem_Malloc(new_size);
            if (tmp == NULL) {
                PyErr_NoMemory();
                RELEASE_LOCK(self);
                PyBuffer_Release(&data);
                return NULL;
            }

            /* Copy unconsumed data to the beginning of new buffer */
            memcpy(tmp,
                   self->input_buffer + self->in_begin,
                   used_now);

            /* Switch to new buffer */
            PyMem_Free(self->input_buffer);
            self->input_buffer = tmp;
            self->input_buffer_size = new_size;

            /* Set begin & end position */
            self->in_begin = 0;
            self->in_end = used_now;
        } else if (avail_now < (size_t) data.len) {
            /* Move unconsumed data to the beginning.
               The ranges may overlap, so memmove() is required. */
            memmove(self->input_buffer,
                   self->input_buffer + self->in_begin,
                   used_now);

            /* Set begin & end position */
            self->in_begin = 0;
            self->in_end = used_now;
        }

        /* Copy data to input buffer */
        memcpy(self->input_buffer + self->in_end, data.buf, data.len);
        self->in_end += data.len;
        in->src = self->input_buffer + self->in_begin;
        in->size = used_now + data.len;
        in->pos = 0;
    }
    assert(in->pos == 0);

    if (OutputBuffer_InitAndGrow(self->blocksOutputBuffer, out, length) < 0) {
        PyErr_SetString(PyExc_ValueError, "No Memory.");
        RELEASE_LOCK(self);
        PyBuffer_Release(&data);
        return NULL;
    }
    output_owned = 1;

    if (self->inited2 == 0) {
        // first time initialized.
        assert(use_input_buffer == 0);
        if (!Ppmd7z_RangeDec_Init(self->rangeDec)) {
            PyErr_SetString(static_state.PpmdError, "Failed to initialize range decoder.");
            goto error;
        }
        self->inited2++;
    }

    int result;
    int remains = length >= 0 ? length : INT_MAX;
    while (True) {
        Py_BEGIN_ALLOW_THREADS
        result = Ppmd7T_decode(self->cPpmd7, self->rangeDec, out, remains, threadInfo);
        Py_END_ALLOW_THREADS
        if (result < 0) {
            break; // error or eof
        }
        remains -= result;
        if (result == 0 || remains == 0) {
            break;
        }
        if (out->pos == out->size) {
            /* Already reached max_length for this call; stop instead of
               growing (avoids rest<=0 assert in OutputBuffer_Grow) */
            if (self->blocksOutputBuffer->max_length >= 0 &&
                self->blocksOutputBuffer->allocated >= self->blocksOutputBuffer->max_length) {
                break;
            }
            if (OutputBuffer_Grow(self->blocksOutputBuffer, out) < 0) {
                PyErr_SetString(PyExc_ValueError, "No Memory.");
                goto error;
            }
        }
    }
    if (result > 0) {
        /* Stopped at the output limit: more output may follow without new input. */
        self->needs_input = False;
    }
    if (result == 0) {
        self->needs_input = True;
    }
    if (result == -1) {
        self->eof = True;
        self->finished = True;
        self->needs_input = False;
    }
    if (result == -2) {
        PyErr_SetString(PyExc_ValueError, "L1595: Corrupted input data.");
        goto error;
    }

    ret = OutputBuffer_Finish(self->blocksOutputBuffer, out);
    /* The output blocks are released by OutputBuffer_Finish(); do not keep
       dangling pointers to them while a worker is parked between calls. */
    out->dst = NULL;
    out->size = 0;
    out->pos = 0;
    if (ret == NULL)
        goto error;
    output_owned = 0;

    /* Unconsumed input data */
    if (in->pos == in->size) {
        if (use_input_buffer) {
            /* Clear input_buffer */
            self->in_begin = 0;
            self->in_end = 0;
        }
    } else {
        const size_t data_size = in->size - in->pos;
        self->needs_input = False;
        if (!use_input_buffer) {
            /* Discard buffer if it's too small
               (resizing it may needlessly copy the current contents) */
            if (self->input_buffer != NULL &&
                self->input_buffer_size < data_size) {
                PyMem_Free(self->input_buffer);
                self->input_buffer = NULL;
                self->input_buffer_size = 0;
            }

            /* Allocate if necessary */
            if (self->input_buffer == NULL) {
                self->input_buffer = PyMem_Malloc(data_size);
                if (self->input_buffer == NULL) {
                    PyErr_NoMemory();
                    goto error;
                }
                self->input_buffer_size = data_size;
            }

            /* Copy unconsumed data */
            memcpy(self->input_buffer, (char*)in->src + in->pos, data_size);
            self->in_begin = 0;
            self->in_end = data_size;
        } else {
            /* Use input buffer */
            self->in_begin += in->pos;
        }
    }
    goto success;

error:
    /* Reset variables */
    if (output_owned)
        OutputBuffer_OnError(self->blocksOutputBuffer);
    self->finished = True;
    self->needs_input = False;
    self->in_begin = 0;
    self->in_end = 0;
    Py_CLEAR(ret);

success:
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);
    return ret;
}

PyDoc_STRVAR(reduce_cannot_pickle_doc,
"Intentionally not supporting pickle.");

static PyObject *
reduce_cannot_pickle(PyObject *self)
{
    PyErr_Format(PyExc_TypeError,
                 "Cannot pickle %s object.",
                 Py_TYPE(self)->tp_name);
    return NULL;
}

static PyMethodDef Ppmd7Decoder_methods[] = {
        {"decode", (PyCFunction)Ppmd7Decoder_decode,
                     METH_VARARGS|METH_KEYWORDS, Ppmd7Decoder_decode_doc},
        {"__reduce__", (PyCFunction)reduce_cannot_pickle,
                     METH_NOARGS, reduce_cannot_pickle_doc},
        {NULL, NULL, 0, NULL}
};

PyDoc_STRVAR(Ppmd7Decoder_eof__doc, "True if the end-of-stream marker has been reached.");
PyDoc_STRVAR(Ppmd7Decoder_unused_data__doc, "Data found after the end of the compressed stream.");
PyDoc_STRVAR(Ppmd7Decoder_needs_input_doc, "True if more input is needed before more decompressed data can be produced.");

static PyMemberDef Ppmd7Decoder_members[] = {
        {"eof", T_BOOL, offsetof(Ppmd7Decoder, eof),
                READONLY, Ppmd7Decoder_eof__doc},

        {"needs_input", T_BOOL, offsetof(Ppmd7Decoder, needs_input),
                READONLY, Ppmd7Decoder_needs_input_doc},

        {NULL}
};

static PyGetSetDef Ppmd7Decoder_getset[] = {
        {"unused_data", (getter)Ppmd7_unused_data_get, NULL,
                Ppmd7Decoder_unused_data__doc},
        {NULL},
};

static PyType_Slot Ppmd7Decoder_slots[] = {
    {Py_tp_new, Ppmd7Decoder_new},
    {Py_tp_dealloc, Ppmd7Decoder_dealloc},
    {Py_tp_init, Ppmd7Decoder_init},
    {Py_tp_methods, Ppmd7Decoder_methods},
    {Py_tp_members, Ppmd7Decoder_members},
    {Py_tp_getset, Ppmd7Decoder_getset},
    {Py_tp_doc, (char *)Ppmd7Decoder_doc},
    {0, 0}
};

static PyType_Spec Ppmd7Decoder_type_spec = {
        .name = "_ppmd.Ppmd7Decoder",
        .basicsize = sizeof(Ppmd7Decoder),
        .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
        .slots = Ppmd7Decoder_slots,
};

/* -----------------------
     Ppmd7Encoder code
   ----------------------- */
static PyObject *
Ppmd7Encoder_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    Ppmd7Encoder *self;
    self = (Ppmd7Encoder*)type->tp_alloc(type, 0);
    if (self == NULL) {
        return NULL;
    }
    assert(self->inited == 0);
    /* Thread lock */
    if ((self->lock = PyThread_allocate_lock()) == NULL) {
        goto error;
    }
    return (PyObject*)self;

error:
    Py_XDECREF(self);
    return PyErr_NoMemory();
}

static void
Ppmd7Encoder_dealloc(Ppmd7Encoder *self)
{
    /* Members are set only after __init__ succeeded; free whatever is non-NULL. */
    if (self->cPpmd7 != NULL) {
        Ppmd7_Free(self->cPpmd7, &allocator);
        PyMem_Free(self->cPpmd7);
        self->cPpmd7 = NULL;
    }
    PyMem_Free(self->rangeEnc);
    self->rangeEnc = NULL;
    if (self->lock) {
        PyThread_free_lock(self->lock);
        self->lock = NULL;
    }
    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

PyDoc_STRVAR(Ppmd7Encoder_doc, "A PPMd compression algorithm.\n\n"
                                 "Ppmd7Encoder.__init__(self, max_order, mem_size)\n"
                                 "----\n"
                                 "Initialize a Ppmd7Encoder object.\n\n"
                                 "Arguments\n"
                                 "max_order: max order for the PPM modelling ranging from 2 to 64, higher values produce better compression ratios but are slower.\n"
                                 "           Default is 6.\n"
                                 "mem_size:  max memory size in bytes the compressor is able to use, bigger values improve compression,\n"
                                 "           raging from 10kB to physical memory size.\n"
                                 "           Default size is 16MB.\n"
                                 );

static int
Ppmd7Encoder_init(Ppmd7Encoder *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"max_order", "mem_size", NULL};
    PyObject *max_order = Py_None;
    PyObject *mem_size = Py_None;
    CPpmd7 *cPpmd7 = NULL;
    CPpmd7z_RangeEnc *rangeEnc = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "OO:Ppmd7Encoder.__init__", kwlist,
                                     &max_order, &mem_size)) {
        goto error;
    }

    /* Only called once */
    if (self->inited) {
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
        goto error;
    }
    self->inited = 1;

    unsigned long maximum_order = 6;
    unsigned long memory_size = 16 << 20;

    if (max_order != Py_None) {
        if (PyLong_Check(max_order)) {
            maximum_order = PyLong_AsUnsignedLong(max_order);
            if (maximum_order == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Max_order should be signed int value ranging from 2 to 16.");
                goto error;
            }
        }
        clamp_max_order(&maximum_order, PPMD7_MAX_ORDER);
    }

    if (mem_size != Py_None) {
        if (PyLong_Check(mem_size)) {
            memory_size = PyLong_AsUnsignedLong(mem_size);
            if (memory_size == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Memory size should be unsigned long value.");
                goto error;
            }
        }
        clamp_memory_size(&memory_size);
    }

    cPpmd7 = PyMem_Malloc(sizeof(CPpmd7));
    if (cPpmd7 == NULL) {
        goto nomem;
    }
    Ppmd7_Construct(cPpmd7);
    if (!Ppmd7_Alloc(cPpmd7, (UInt32)memory_size, &allocator)) {
        goto nomem;
    }
    rangeEnc = PyMem_Malloc(sizeof(CPpmd7z_RangeEnc));
    if (rangeEnc == NULL) {
        goto nomem;
    }
    Ppmd7_Init(cPpmd7, (unsigned int)maximum_order);
    Ppmd7z_RangeEnc_Init(rangeEnc);

    /* Hand over ownership to self. */
    self->cPpmd7 = cPpmd7;
    self->rangeEnc = rangeEnc;
    return 0;

nomem:
    /* Clean up only what this function allocated; self is left untouched. */
    if (cPpmd7 != NULL) {
        Ppmd7_Free(cPpmd7, &allocator);
        PyMem_Free(cPpmd7);
    }
    PyErr_NoMemory();

error:
    return -1;
}

PyDoc_STRVAR(Ppmd7Encoder_encode_doc, "encode()\n"
             "----\n"
             "A PPMd compression encode.");

static PyObject *
Ppmd7Encoder_encode(Ppmd7Encoder *self,  PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"data", NULL};
    BlocksOutputBuffer buffer;
    Py_buffer data;
    PyObject *ret;
    OutBuffer out;
    BufferWriter writer;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "y*:Ppmd7Encoder.encode", kwlist,
                                     &data)) {
        return NULL;
    }

    if (self->rangeEnc == NULL) {
        PyErr_SetString(PyExc_RuntimeError, not_initialized_msg);
        PyBuffer_Release(&data);
        return NULL;
    }

    ACQUIRE_LOCK(self);
    if (self->failed) {
        PyErr_SetString(PyExc_RuntimeError, failed_msg);
        RELEASE_LOCK(self);
        PyBuffer_Release(&data);
        return NULL;
    }
    if (OutputBuffer_InitAndGrow(&buffer, &out, -1) < 0) {
        PyErr_SetString(PyExc_ValueError, "No memory.");
        goto error;
    }

    BufferWriter_Setup(&writer, &out, &buffer);
    self->rangeEnc->Stream = (IByteOut *) &writer;

    /* The GIL is held for the whole loop: Writer() may grow the output
       buffer, which calls the Python C API. */
    for (Py_ssize_t i = 0; i < data.len; i++) {
        Ppmd7_EncodeSymbol(self->cPpmd7, self->rangeEnc, *((Byte *)data.buf + i));
        if (writer.error) {
            self->failed = 1;
            goto error;
        }
    }

    ret = OutputBuffer_Finish(&buffer, &out);
    if (ret == NULL) {
        self->failed = 1;
    }
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);
    return ret;

error:
    if (!PyErr_Occurred()) {
        PyErr_SetString(PyExc_MemoryError, unable_allocate_msg);
    }
    OutputBuffer_OnError(&buffer);
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);
    return NULL;
}

PyDoc_STRVAR(Ppmd7Encoder_flush_doc, "flush()\n"
"----\n"
"Flush any remaining data in internal buffer.");

static PyObject *
Ppmd7Encoder_flush(Ppmd7Encoder *self, PyObject *args, PyObject *kwargs)
{
    PyObject *ret;
    CPpmd7z_RangeEnc *rc = self->rangeEnc;
    OutBuffer out;
    BlocksOutputBuffer buffer = { 0 };
    BufferWriter writer;
    static char *kwlist[] = {"endmark", NULL};
    Bool endmark = False;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "|p:Ppmd7Encoder.flush", kwlist,
                                     &endmark)) {
        goto error;
    }

    if (self->rangeEnc == NULL) {
        PyErr_SetString(PyExc_RuntimeError, not_initialized_msg);
        return NULL;
    }

    ACQUIRE_LOCK(self);
    if (self->failed) {
        PyErr_SetString(PyExc_RuntimeError, failed_msg);
        goto error;
    }
    if (self->flushed) {
        PyErr_SetString(PyExc_ValueError, flush_twice_msg);
        goto error;
    }

    if (OutputBuffer_InitAndGrow(&buffer, &out, -1) < 0) {
        PyErr_SetString(PyExc_ValueError, "No memory.");
        goto error;
    }

    BufferWriter_Setup(&writer, &out, &buffer);
    rc->Stream = (IByteOut *) &writer;

    if (endmark) {
        Ppmd7_EncodeSymbol(self->cPpmd7, rc, -1);
    }
    Ppmd7z_RangeEnc_FlushData(rc);
    if (writer.error) {
        self->failed = 1;
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_MemoryError, unable_allocate_msg);
        }
        goto error;
    }

    ret = OutputBuffer_Finish(&buffer, &out);
    if (ret == NULL) {
        self->failed = 1;
    }

    RELEASE_LOCK(self);
    return ret;

error:
    OutputBuffer_OnError(&buffer);
    RELEASE_LOCK(self);
    return NULL;
}

static PyMethodDef Ppmd7Encoder_methods[] = {
        {"encode", (PyCFunction)Ppmd7Encoder_encode,
                     METH_VARARGS|METH_KEYWORDS, Ppmd7Encoder_encode_doc},
        {"flush", (PyCFunction)Ppmd7Encoder_flush,
                     METH_VARARGS|METH_KEYWORDS, Ppmd7Encoder_flush_doc},
        {"__reduce__", (PyCFunction)reduce_cannot_pickle,
                     METH_NOARGS, reduce_cannot_pickle_doc},
        {NULL, NULL, 0, NULL}
};

static PyType_Slot Ppmd7Encoder_slots[] = {
        {Py_tp_new, Ppmd7Encoder_new},
        {Py_tp_dealloc, Ppmd7Encoder_dealloc},
        {Py_tp_init, Ppmd7Encoder_init},
        {Py_tp_methods, Ppmd7Encoder_methods},
        {Py_tp_doc, (char *)Ppmd7Encoder_doc},
        {0, 0}
};

static PyType_Spec Ppmd7Encoder_type_spec = {
        .name = "_ppmd.Ppmd7Encoder",
        .basicsize = sizeof(Ppmd7Encoder),
        .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
        .slots = Ppmd7Encoder_slots,
};

/* -----------------------
     Ppmd8Decoder code
   ------------------------ */
static PyObject *
Ppmd8Decoder_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    Ppmd8Decoder *self;
    self = (Ppmd8Decoder*)type->tp_alloc(type, 0);
    if (self == NULL) {
        return NULL;
    }
    assert(self->inited == 0);
    assert(self->inited2 == 0);

    /* Thread lock */
    self->lock = PyThread_allocate_lock();
    if (self->lock == NULL) {
        goto error;
    }
    return (PyObject*)self;

error:
    Py_XDECREF(self);
    return PyErr_NoMemory();
}

static void
Ppmd8Decoder_dealloc(Ppmd8Decoder *self) {
    if (self->lock) {
        PyThread_free_lock(self->lock);
        self->lock = NULL;
    }
    /* Members are set only after __init__ succeeded; free whatever is non-NULL.
       The decoder thread is stopped before the model memory is released. */
    if (self->cPpmd8 != NULL) {
        BufferReader *bufferReader = (BufferReader *) self->cPpmd8->Stream.In;
        if (bufferReader != NULL) {
            ppmd_info *threadInfo = bufferReader->t;
            if (threadInfo != NULL) {
                Ppmd8T_Free(self->cPpmd8, threadInfo, &allocator);
                PyMem_Free(threadInfo->out);
                PyMem_Free(threadInfo);
            }
            PyMem_Free(bufferReader->inBuffer);
            PyMem_Free(bufferReader);
            self->cPpmd8->Stream.In = NULL;
        }
        Ppmd8_Free(self->cPpmd8, &allocator);
        PyMem_Free(self->cPpmd8);
        self->cPpmd8 = NULL;
    }
    PyMem_Free(self->blocksOutputBuffer);
    self->blocksOutputBuffer = NULL;
    PyMem_Free(self->input_buffer);
    self->input_buffer = NULL;
    Py_CLEAR(self->unused_data);
    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

PyDoc_STRVAR(Ppmd8Decoder_doc, "A PPMd compression algorithm decoder.\n\n"
                                 "Ppmd8Decoder.__init__(self, max_order, mem_size, restore_method=0)\n"
                                 "----\n"
                                 "Initialize a Ppmd8Decoder object.\n\n"
                                 "Arguments\n"
                                 "max_order: max order for the PPM modelling ranging from 2 to 64,\n"
                                 "           higher values produce better compression ratios but are slower.\n"
                                 "           Default is 6.\n"
                                 "mem_size:  max memory size in bytes the compressor is able to use, bigger values improve compression,\n"
                                 "           raging from 10kB to physical memory size.\n"
                                 "           Default size is 16MB.\n"
                                 "restore_method: restore method, 0=restart, 1=cutoff.\n"
                                 );

static int
Ppmd8Decoder_init(Ppmd8Decoder *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"max_order", "mem_size", "restore_method", NULL};
    PyObject *max_order = Py_None;
    PyObject *mem_size = Py_None;
    int restore_method = PPMD8_RESTORE_METHOD_RESTART;
    /* Allocated here and owned by this function until they are handed over
       to self on success. */
    CPpmd8 *cPpmd8 = NULL;
    BlocksOutputBuffer *blocksOutputBuffer = NULL;
    BufferReader *bufferReader = NULL;
    InBuffer *in = NULL;
    OutBuffer *out = NULL;
    ppmd_info *threadInfo = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "OO|i:Ppmd8Decoder.__init__", kwlist,
                                     &max_order, &mem_size, &restore_method)) {
        return -1;
    }

    if (restore_method != PPMD8_RESTORE_METHOD_RESTART &&
        restore_method != PPMD8_RESTORE_METHOD_CUT_OFF) {
        PyErr_SetString(PyExc_ValueError,
                        "restore_method should be 0 (restart) or 1 (cut off).");
        return -1;
    }

    /* Only called once */
    if (self->inited) {
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
        goto error;
    }
    self->inited = 1;
    self->needs_input = 1;

    unsigned long maximum_order = 6;
    unsigned long memory_size = 16 << 20;

    if (max_order != Py_None) {
        if (PyLong_Check(max_order)) {
            maximum_order = PyLong_AsUnsignedLong(max_order);
            if (maximum_order == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Max_order should be signed int value ranging from 2 to 16.");
                goto error;
            }
        }
        clamp_max_order(&maximum_order, PPMD8_MAX_ORDER);
    }

    if (mem_size != Py_None) {
        if (PyLong_Check(mem_size)) {
            memory_size = PyLong_AsUnsignedLong(mem_size);
            if (memory_size == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Memory size should be unsigned long value.");
                goto error;
            }
        }
        clamp_memory_size(&memory_size);
    }

    bufferReader = PyMem_Malloc(sizeof(BufferReader));
    blocksOutputBuffer = PyMem_Malloc(sizeof(BlocksOutputBuffer));
    in = PyMem_Malloc(sizeof(InBuffer));
    out = PyMem_Malloc(sizeof(OutBuffer));
    threadInfo = PyMem_Malloc(sizeof(ppmd_info));
    cPpmd8 = PyMem_Malloc(sizeof(CPpmd8));
    if (cPpmd8 != NULL) {
        /* Construct right away so that Ppmd8_Free() is valid on cleanup. */
        Ppmd8_Construct(cPpmd8);
    }
    if (bufferReader == NULL || blocksOutputBuffer == NULL || in == NULL ||
        out == NULL || threadInfo == NULL || cPpmd8 == NULL) {
        goto nomem;
    }
    if (!Ppmd8_Alloc(cPpmd8, (UInt32)memory_size, &allocator)) {
        goto nomem;
    }
    /* Last step that can fail: nothing to undo for it on failure. */
    if (!Ppmd_thread_decode_init(threadInfo, &allocator)) {
        goto nomem;
    }
    Ppmd8_Init(cPpmd8, (unsigned int)maximum_order, restore_method);
    bufferReader->Read = (Byte (*)(void *)) Ppmd_thread_Reader;
    bufferReader->inBuffer = in;
    bufferReader->t = threadInfo;
    cPpmd8->Stream.In = (IByteIn *) bufferReader;
    threadInfo->cPpmd = (void *) cPpmd8;
    threadInfo->in = in;
    threadInfo->out = out;

    /* Hand over ownership to self. */
    self->cPpmd8 = cPpmd8;
    self->eof = False;
    self->finished = False;
    self->blocksOutputBuffer = blocksOutputBuffer;
    return 0;

nomem:
    /* Clean up only what this function allocated; self is left untouched
       so that dealloc does not see these pointers. */
    if (cPpmd8 != NULL) {
        Ppmd8_Free(cPpmd8, &allocator);
        PyMem_Free(cPpmd8);
    }
    PyMem_Free(threadInfo);
    PyMem_Free(out);
    PyMem_Free(in);
    PyMem_Free(blocksOutputBuffer);
    PyMem_Free(bufferReader);
    PyErr_NoMemory();

error:
    return -1;
}

static PyObject *
unused_data_get(Ppmd8Decoder *self, void *Py_UNUSED(ignored))
{
    PyObject *ret;

    /* Thread-safe code */
    ACQUIRE_LOCK(self);

    if (!self->eof) {
        ret = PyBytes_FromStringAndSize(NULL, 0);
    } else {
        if (self->unused_data == NULL) {
            self->unused_data = PyBytes_FromStringAndSize(
                                    self->input_buffer + self->in_begin,
                                    self->in_end - self->in_begin);
            ret = self->unused_data;
            Py_XINCREF(ret);
        } else {
            ret = self->unused_data;
            Py_INCREF(ret);
        }
    }

    RELEASE_LOCK(self);
    return ret;
}

PyDoc_STRVAR(Ppmd8Decoder_decode_doc, "decode()\n"
             "----\n"
             "A PPMd compression decode.");

static PyObject *
Ppmd8Decoder_decode(Ppmd8Decoder *self,  PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"data", "length", NULL};
    Py_buffer data;
    int length = -1;
    PyObject *ret = NULL;
    int output_owned = 0;
    char use_input_buffer;
    ppmd_info *threadInfo;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "y*|i:Ppmd8Decoder.decode", kwlist,
                                     &data, &length)) {
        return NULL;
    }

    if (self->cPpmd8 == NULL) {
        PyErr_SetString(PyExc_RuntimeError, not_initialized_msg);
        PyBuffer_Release(&data);
        return NULL;
    }

    ACQUIRE_LOCK(self);

    if (self->finished) {
        /* The model already returned end mark or error; it must not be touched again. */
        ret = PyBytes_FromStringAndSize(NULL, 0);
        goto success;
    }

    if (self->inited2 == 0 && data.len < 5) {
       PyErr_SetString(PyExc_ValueError,
                       "Not enough data for starting decompression.");
       goto success;
    }

    BufferReader *bufferReader = (BufferReader *) self->cPpmd8->Stream.In;
    InBuffer *in = bufferReader->inBuffer;
    threadInfo = bufferReader->t;
    OutBuffer *out = threadInfo->out;

    /* Prepare input buffer w/wo unconsumed data */
    if (self->in_begin == self->in_end) {
        /* No unconsumed data */
        use_input_buffer = 0;

        in->src = data.buf;
        in->size = data.len;
        in->pos = 0;
    } else if (data.len == 0) {
        /* Has unconsumed data, fast path for b'' */
        assert(self->in_begin < self->in_end);

        use_input_buffer = 1;

        in->src = self->input_buffer + self->in_begin;
        in->size = self->in_end - self->in_begin;
        in->pos = 0;
    } else {
        /* Has unconsumed data */
        use_input_buffer = 1;

        /* Unconsumed data size in input_buffer */
        const size_t used_now = self->in_end - self->in_begin;
        assert(self->in_end > self->in_begin);

        /* Number of bytes we can append to input buffer */
        const size_t avail_now = self->input_buffer_size - self->in_end;
        assert(self->input_buffer_size >= self->in_end);

        /* Number of bytes we can append if we move existing contents to
           beginning of buffer */
        const size_t avail_total = self->input_buffer_size - used_now;
        assert(self->input_buffer_size >= used_now);

        if (avail_total < (size_t) data.len) {
            char *tmp;
            const size_t new_size = used_now + data.len;

            /* Allocate with new size */
            tmp = PyMem_Malloc(new_size);
            if (tmp == NULL) {
                PyErr_NoMemory();
                RELEASE_LOCK(self);
                PyBuffer_Release(&data);
                return NULL;
            }

            /* Copy unconsumed data to the beginning of new buffer */
            memcpy(tmp,
                   self->input_buffer + self->in_begin,
                   used_now);

            /* Switch to new buffer */
            PyMem_Free(self->input_buffer);
            self->input_buffer = tmp;
            self->input_buffer_size = new_size;

            /* Set begin & end position */
            self->in_begin = 0;
            self->in_end = used_now;
        } else if (avail_now < (size_t) data.len) {
            /* Move unconsumed data to the beginning.
               The ranges may overlap, so memmove() is required. */
            memmove(self->input_buffer,
                   self->input_buffer + self->in_begin,
                   used_now);

            /* Set begin & end position */
            self->in_begin = 0;
            self->in_end = used_now;
        }

        /* Copy data to input buffer */
        memcpy(self->input_buffer + self->in_end, data.buf, data.len);
        self->in_end += data.len;
        in->src = self->input_buffer + self->in_begin;
        in->size = used_now + data.len;
        in->pos = 0;
    }
    assert(in->pos == 0);

    if (OutputBuffer_InitAndGrow(self->blocksOutputBuffer, out, length) < 0) {
        PyErr_SetString(PyExc_ValueError, "L1551: No Memory.");
        RELEASE_LOCK(self);
        PyBuffer_Release(&data);
        return NULL;
    }
    output_owned = 1;

    if (self->inited2 == 0) {
        // first time initialized.
        assert(use_input_buffer == 0);
        if (!Ppmd8_RangeDec_Init(self->cPpmd8)) {
            PyErr_SetString(static_state.PpmdError, "Failed to initialize range decoder.");
            goto error;
        }
        self->inited2++;
    }

    int result;
    int remains = length >= 0 ? length : INT_MAX;
    while (True) {
        Py_BEGIN_ALLOW_THREADS
        result = Ppmd8T_decode(self->cPpmd8, out, remains, threadInfo);
        Py_END_ALLOW_THREADS
        if (result < 0) {
            break; // error or eof
        }
        if (result == 0) {
            break;  // no output data
        }
        if ((remains -= result) == 0) {
             break;  // filled expected
        }
        if (out->pos == out->size) {
            /* Same guard as for Ppmd7Decoder_decode() above */
            if (self->blocksOutputBuffer->max_length >= 0 &&
                self->blocksOutputBuffer->allocated >= self->blocksOutputBuffer->max_length) {
                break;
            }
            if (OutputBuffer_Grow(self->blocksOutputBuffer, out) < 0) {
                PyErr_SetString(PyExc_ValueError, "L1586: Unknown status");
                goto error;
            }
        }
    }
    if (result > 0) {
        /* Stopped at the output limit: more output may follow without new input. */
        self->needs_input = False;
    }
    if (result == 0) {
        self->needs_input = True;
    }
    if (result == -1) {
        self->eof = True;
        self->finished = True;
        self->needs_input = False;
    }
    if (result == -2) {
        PyErr_SetString(PyExc_ValueError, "L1595: Corrupted input data.");
        goto error;
    }

    ret = OutputBuffer_Finish(self->blocksOutputBuffer, out);
    if (ret == NULL)
        goto error;
    output_owned = 0;
    /* The output blocks are released by OutputBuffer_Finish(); do not keep
       dangling pointers to them while a worker is parked between calls. */
    out->dst = NULL;
    out->size = 0;
    out->pos = 0;

    /* Unconsumed input data */
    if (in->pos == in->size) {
        if (use_input_buffer) {
            /* Clear input_buffer */
            self->in_begin = 0;
            self->in_end = 0;
        }
    } else {
        const size_t data_size = in->size - in->pos;
        self->needs_input = False;
        if (!use_input_buffer) {
            /* Discard buffer if it's too small
               (resizing it may needlessly copy the current contents) */
            if (self->input_buffer != NULL &&
                self->input_buffer_size < data_size) {
                PyMem_Free(self->input_buffer);
                self->input_buffer = NULL;
                self->input_buffer_size = 0;
            }

            /* Allocate if necessary */
            if (self->input_buffer == NULL) {
                self->input_buffer = PyMem_Malloc(data_size);
                if (self->input_buffer == NULL) {
                    PyErr_NoMemory();
                    goto error;
                }
                self->input_buffer_size = data_size;
            }

            /* Copy unconsumed data */
            memcpy(self->input_buffer, (char*)in->src + in->pos, data_size);
            self->in_begin = 0;
            self->in_end = data_size;
        } else {
            /* Use input buffer */
            self->in_begin += in->pos;
        }
    }
    goto success;

error:
    /* Reset variables */
    if (output_owned)
        OutputBuffer_OnError(self->blocksOutputBuffer);
    self->finished = True;
    self->needs_input = False;
    self->in_begin = 0;
    self->in_end = 0;
    Py_CLEAR(ret);

success:
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);
    return ret;
}

static PyMethodDef Ppmd8Decoder_methods[] = {
        {"decode", (PyCFunction)Ppmd8Decoder_decode,
                     METH_VARARGS|METH_KEYWORDS, Ppmd8Decoder_decode_doc},
        {"__reduce__", (PyCFunction)reduce_cannot_pickle,
                     METH_NOARGS, reduce_cannot_pickle_doc},
        {NULL, NULL, 0, NULL}
};

PyDoc_STRVAR(Ppmd8Decoder_eof__doc, "True if the end-of-stream marker has been reached.");
PyDoc_STRVAR(Ppmd8Decoder_unused_data__doc, "Data found after the end of the compressed stream.");
PyDoc_STRVAR(Ppmd8Decoder_needs_input_doc, "True if more input is needed before more decompressed data can be produced.");

static PyMemberDef Ppmd8Decoder_members[] = {
    {"eof", T_BOOL, offsetof(Ppmd8Decoder, eof),
     READONLY, Ppmd8Decoder_eof__doc},

    {"needs_input", T_BOOL, offsetof(Ppmd8Decoder, needs_input),
     READONLY, Ppmd8Decoder_needs_input_doc},

    {NULL}
};

static PyGetSetDef Ppmd8Decoder_getset[] = {
    {"unused_data", (getter)unused_data_get, NULL,
      Ppmd8Decoder_unused_data__doc},
    {NULL},
};

static PyType_Slot Ppmd8Decoder_slots[] = {
    {Py_tp_new, Ppmd8Decoder_new},
    {Py_tp_dealloc, Ppmd8Decoder_dealloc},
    {Py_tp_init, Ppmd8Decoder_init},
    {Py_tp_methods, Ppmd8Decoder_methods},
    {Py_tp_members, Ppmd8Decoder_members},
    {Py_tp_getset, Ppmd8Decoder_getset},
    {Py_tp_doc, (char *)Ppmd8Decoder_doc},
    {0, 0}
};

static PyType_Spec Ppmd8Decoder_type_spec = {
        .name = "_ppmd.Ppmd8Decoder",
        .basicsize = sizeof(Ppmd8Decoder),
        .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
        .slots = Ppmd8Decoder_slots,
};

/* -----------------------
     Ppmd8Encoder code
   ----------------------- */
static PyObject *
Ppmd8Encoder_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    Ppmd8Encoder *self;
    self = (Ppmd8Encoder*)type->tp_alloc(type, 0);
     if (self == NULL) {
        return NULL;
     }
    assert(self->inited == 0);
    /* Thread lock */
    if ((self->lock = PyThread_allocate_lock()) == NULL) {
        goto error;
    }
    return (PyObject*)self;

error:
    Py_XDECREF(self);
    return PyErr_NoMemory();
}

static void
Ppmd8Encoder_dealloc(Ppmd8Encoder *self)
{
    /* Member is set only after __init__ succeeded. */
    if (self->cPpmd8 != NULL) {
        Ppmd8_Free(self->cPpmd8, &allocator);
        PyMem_Free(self->cPpmd8);
        self->cPpmd8 = NULL;
    }
    if (self->lock) {
        PyThread_free_lock(self->lock);
        self->lock = NULL;
    }
    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

PyDoc_STRVAR(Ppmd8Encoder_doc, "A PPMd compression algorithm.\n\n"
                                 "Ppmd8Encoder.__init__(self, max_order, mem_size, restore_method=0)\n"
                                 "----\n"
                                 "Initialize a Ppmd8Encoder object.\n\n"
                                 "Arguments\n"
                                 "max_order: max order for the PPM modelling ranging from 2 to 64, higher values produce better compression ratios but are slower.\n"
                                 "           Default is 6.\n"
                                 "mem_size:  max memory size in bytes the compressor is able to use, bigger values improve compression,\n"
                                 "           raging from 10kB to physical memory size.\n"
                                 "           Default size is 16MB.\n"
                                 "restore_method: restore method, 0=restart, 1=cutoff.\n"
                                 );

static int
Ppmd8Encoder_init(Ppmd8Encoder *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"max_order", "mem_size", "restore_method", NULL};
    PyObject *max_order = Py_None;
    PyObject *mem_size = Py_None;
    int restore_method = PPMD8_RESTORE_METHOD_RESTART;
    CPpmd8 *cPpmd8 = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "OO|i:Ppmd8Encoder.__init__", kwlist,
                                     &max_order, &mem_size, &restore_method)) {
        goto error;
    }

    if (restore_method != PPMD8_RESTORE_METHOD_RESTART &&
        restore_method != PPMD8_RESTORE_METHOD_CUT_OFF) {
        PyErr_SetString(PyExc_ValueError,
                        "restore_method should be 0 (restart) or 1 (cut off).");
        goto error;
    }

    /* Only called once */
    if (self->inited) {
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
        goto error;
    }
    self->inited = 1;

    unsigned long maximum_order = 6;
    unsigned long memory_size = 16 << 20;

    if (max_order != Py_None) {
        if (PyLong_Check(max_order)) {
            maximum_order = PyLong_AsUnsignedLong(max_order);
            if (maximum_order == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Max_order should be signed int value ranging from 2 to 16.");
                goto error;
            }
        }
        clamp_max_order(&maximum_order, PPMD8_MAX_ORDER);
    }

    if (mem_size != Py_None) {
        if (PyLong_Check(mem_size)) {
            memory_size = PyLong_AsUnsignedLong(mem_size);
            if (memory_size == (unsigned long)-1 && PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError,
                                "Memory size should be unsigned long value.");
                goto error;
            }
        }
        clamp_memory_size(&memory_size);
    }

    cPpmd8 = PyMem_Malloc(sizeof(CPpmd8));
    if (cPpmd8 == NULL) {
        goto nomem;
    }
    Ppmd8_Construct(cPpmd8);
    if (!Ppmd8_Alloc(cPpmd8, (UInt32)memory_size, &allocator)) {
        goto nomem;
    }
    Ppmd8_RangeEnc_Init(cPpmd8);
    Ppmd8_Init(cPpmd8, (unsigned int)maximum_order, restore_method);

    /* Hand over ownership to self. */
    self->cPpmd8 = cPpmd8;
    return 0;

nomem:
    /* Clean up only what this function allocated; self is left untouched. */
    if (cPpmd8 != NULL) {
        Ppmd8_Free(cPpmd8, &allocator);
        PyMem_Free(cPpmd8);
    }
    PyErr_NoMemory();

error:
    return -1;
}

PyDoc_STRVAR(Ppmd8Encoder_encode_doc, "encode()\n"
             "----\n"
             "A PPMd compression encode.");

static PyObject *
Ppmd8Encoder_encode(Ppmd8Encoder *self,  PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"data", NULL};
    BlocksOutputBuffer buffer;
    Py_buffer data;
    PyObject *ret;
    OutBuffer out;
    BufferWriter writer;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "y*:Ppmd8Encoder.encode", kwlist,
                                     &data)) {
        return NULL;
    }

    if (self->cPpmd8 == NULL) {
        PyErr_SetString(PyExc_RuntimeError, not_initialized_msg);
        PyBuffer_Release(&data);
        return NULL;
    }

    ACQUIRE_LOCK(self);
    if (self->failed) {
        PyErr_SetString(PyExc_RuntimeError, failed_msg);
        RELEASE_LOCK(self);
        PyBuffer_Release(&data);
        return NULL;
    }
    if (OutputBuffer_InitAndGrow(&buffer, &out, -1) < 0) {
        PyErr_SetString(PyExc_ValueError, "No memory.");
        goto error;
    }

    BufferWriter_Setup(&writer, &out, &buffer);
    self->cPpmd8->Stream.Out = (IByteOut *) &writer;

    /* The GIL is held for the whole loop: Writer() may grow the output
       buffer, which calls the Python C API. */
    for (Py_ssize_t i = 0; i < data.len; i++) {
        Ppmd8_EncodeSymbol(self->cPpmd8, *((Byte *)data.buf + i));
        if (writer.error) {
            self->failed = 1;
            goto error;
        }
    }

    ret = OutputBuffer_Finish(&buffer, &out);
    if (ret == NULL) {
        self->failed = 1;
    }
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);
    return ret;

error:
    if (!PyErr_Occurred()) {
        PyErr_SetString(PyExc_MemoryError, unable_allocate_msg);
    }
    OutputBuffer_OnError(&buffer);
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);
    return NULL;
}

PyDoc_STRVAR(Ppmd8Encoder_flush_doc, "flush()\n"
"----\n"
"Flush any remaining data in internal buffer.");

static PyObject *
Ppmd8Encoder_flush(Ppmd8Encoder *self, PyObject *args, PyObject *kwargs)
{
    PyObject *ret;
    OutBuffer out;
    BlocksOutputBuffer buffer = { 0 };
    BufferWriter writer;
    static char *kwlist[] = {"endmark", NULL};
    Bool endmark = True;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "|p:Ppmd8Encoder.flush", kwlist,
                                     &endmark)) {
        goto error;
    }

    if (self->cPpmd8 == NULL) {
        PyErr_SetString(PyExc_RuntimeError, not_initialized_msg);
        return NULL;
    }

    ACQUIRE_LOCK(self);
    if (self->failed) {
        PyErr_SetString(PyExc_RuntimeError, failed_msg);
        goto error;
    }
    if (self->flushed) {
        PyErr_SetString(PyExc_ValueError, flush_twice_msg);
        goto error;
    }

    if (OutputBuffer_InitAndGrow(&buffer, &out, -1) < 0) {
        PyErr_SetString(PyExc_ValueError, "No memory.");
        goto error;
    }

    BufferWriter_Setup(&writer, &out, &buffer);
    self->cPpmd8->Stream.Out = (IByteOut *) &writer;
    if (endmark) {
        Ppmd8_EncodeSymbol(self->cPpmd8, -1);
    }
    Ppmd8_RangeEnc_FlushData(self->cPpmd8);
    if (writer.error) {
        self->failed = 1;
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_MemoryError, unable_allocate_msg);
        }
        goto error;
    }
    ret = OutputBuffer_Finish(&buffer, &out);
    if (ret == NULL) {
        self->failed = 1;
    }

    RELEASE_LOCK(self);
    return ret;

error:
    OutputBuffer_OnError(&buffer);
    RELEASE_LOCK(self);
    return NULL;
}

static PyMethodDef Ppmd8Encoder_methods[] = {
        {"encode", (PyCFunction)Ppmd8Encoder_encode,
                     METH_VARARGS|METH_KEYWORDS, Ppmd8Encoder_encode_doc},
        {"flush", (PyCFunction)Ppmd8Encoder_flush,
                     METH_VARARGS|METH_KEYWORDS, Ppmd8Encoder_flush_doc},
        {"__reduce__", (PyCFunction)reduce_cannot_pickle,
                     METH_NOARGS, reduce_cannot_pickle_doc},
        {NULL, NULL, 0, NULL}
};

static PyType_Slot Ppmd8Encoder_slots[] = {
        {Py_tp_new, Ppmd8Encoder_new},
        {Py_tp_dealloc, Ppmd8Encoder_dealloc},
        {Py_tp_init, Ppmd8Encoder_init},
        {Py_tp_methods, Ppmd8Encoder_methods},
        {Py_tp_doc, (char *)Ppmd8Encoder_doc},
        {0, 0}
};

static PyType_Spec Ppmd8Encoder_type_spec = {
        .name = "_ppmd.Ppmd8Encoder",
        .basicsize = sizeof(Ppmd8Encoder),
        .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
        .slots = Ppmd8Encoder_slots,
};

/* --------------------
     Initialize code
   -------------------- */

static PyMethodDef _ppmd_methods[] = {
    {NULL}
};

static int
_ppmd_traverse(PyObject *module, visitproc visit, void *arg)
{
    Py_VISIT(static_state.PpmdError);
    Py_VISIT(static_state.Ppmd7Encoder_type);
    Py_VISIT(static_state.Ppmd7Decoder_type);
    Py_VISIT(static_state.Ppmd8Encoder_type);
    Py_VISIT(static_state.Ppmd8Decoder_type);
    return 0;
}

static int
_ppmd_clear(PyObject *module)
{
    Py_CLEAR(static_state.PpmdError);
    Py_CLEAR(static_state.Ppmd7Encoder_type);
    Py_CLEAR(static_state.Ppmd7Decoder_type);
    Py_CLEAR(static_state.Ppmd8Encoder_type);
    Py_CLEAR(static_state.Ppmd8Decoder_type);
    return 0;
}

static void
_ppmd_free(void *module) {
    _ppmd_clear((PyObject *)module);
}

static PyModuleDef _ppmdmodule = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_ppmd",
    .m_size = -1,
    .m_methods = _ppmd_methods,
    .m_traverse = _ppmd_traverse,
    .m_clear = _ppmd_clear,
    .m_free = _ppmd_free
};


static inline int
add_type_to_module(PyObject *module, const char *name,
                   PyType_Spec *type_spec, PyTypeObject **dest)
{
    PyObject *temp;

    temp = PyType_FromSpec(type_spec);
    if (PyModule_AddObject(module, name, temp) < 0) {
        Py_XDECREF(temp);
        return -1;
    }

    Py_INCREF(temp);
    *dest = (PyTypeObject*) temp;

    return 0;
}

PyMODINIT_FUNC
PyInit__ppmd(void) {
    PyObject *module;

    module = PyModule_Create(&_ppmdmodule);
    if (!module) {
        goto error;
    }
    PyModule_AddIntConstant(module, "PPMD8_RESTORE_METHOD_RESTART", 0);
    PyModule_AddIntConstant(module, "PPMD8_RESTORE_METHOD_CUT_OFF", 1);

    static_state.PpmdError = PyErr_NewExceptionWithDoc(
        "pyppmd.PpmdError", "Call to the underlying PPMd library failed.", NULL, NULL);
    if (static_state.PpmdError == NULL) {
        goto error;
    }
    Py_INCREF(static_state.PpmdError);
    if (PyModule_AddObject(module, "PpmdError", static_state.PpmdError) < 0) {
        Py_DECREF(static_state.PpmdError);
        goto error;
    }
    // #ifdef PPMD8_FREEZE_SUPPORT
    // PyModule_AddIntConstant(module, "PPMD8_RESTORE_METHOD_FREEZE", 2);
    // #endif

    if (add_type_to_module(module,
                           "Ppmd7Encoder",
                           &Ppmd7Encoder_type_spec,
                           &static_state.Ppmd7Encoder_type) < 0) {
        goto error;
    }
    if (add_type_to_module(module,
                           "Ppmd7Decoder",
                           &Ppmd7Decoder_type_spec,
                           &static_state.Ppmd7Decoder_type) < 0) {
        goto error;
    }
    if (add_type_to_module(module,
                           "Ppmd8Encoder",
                           &Ppmd8Encoder_type_spec,
                           &static_state.Ppmd8Encoder_type) < 0) {
        goto error;
    }
    if (add_type_to_module(module,
                           "Ppmd8Decoder",
                           &Ppmd8Decoder_type_spec,
                           &static_state.Ppmd8Decoder_type) < 0) {
        goto error;
    }
    return module;

error:
     _ppmd_clear(NULL);
     Py_XDECREF(module);

     return NULL;
}
