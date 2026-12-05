.. _api_guide:


Application programming interface
=================================

Exception
---------

.. py:exception:: PpmdError

    This exception is raised when an error occurs.



Simple compression/decompression
--------------------------------

    This section contains:

        * function :py:func:`compress`
        * function :py:func:`decompress`


.. py:function:: compress(data_or_str: Union[bytes, bytearray, memoryview, str], *, max_order: int, mem_size: int, variant: str)

    Compress *data_or_str*, return the compressed data.

    :param data_or_str: Data to be compressed. When it is type of str, encoded with "UTF-8" encoding before compress.
    :type data_or_str: bytes-like object or str
    :param max_order: maximum order of PPMd algorithm
    :type max_order: int
    :param mem_size: memory size used for building PPMd model
    :type mem_size: int
    :param variant: PPMd variant name, only accept "H" or "I"
    :type variant: str
    :return: Compressed data
    :rtype: bytes

.. sourcecode:: python

    compressed_data = compress(data)

.. py:function:: decompress_str(data: Union[bytes, memoryview], *, max_order: int, mem_size: int, encoding: str, variant: str)

    Decompress *data*, return the decompressed text.

    When encoding specified, return the decoded data as str type by specified encoding.
    Otherwise it returns data decoding by default "UTF-8".

    :param data: Data to be decompressed.
    :type data: bytes-like object
    :param max_order: maximum order of PPMd algorithm
    :type max_order: int
    :param mem_size: memory size used for building PPMd model
    :type mem_size: int
    :param encoding: Encoding name to use when decoding raw decompressed data
    :type encoding: str
    :param variant: PPMd variant name, only accept "H" or "I"
    :type variant: str
    :return: Decompressed text
    :rtype: str
    :raises ValueError: If the compressed data is corrupted.

.. sourcecode:: python

    decompressed_text = decompress_str(data)


.. py:function:: decompress(data: Union[bytes, memoryview], *, max_order: int, mem_size: int, variant: str)

    Decompress *data*, return the decompressed data.

    :param data: Data to be decompressed
    :type data: bytes-like object
    :param max_order: maximum order of PPMd algorithm
    :type max_order: int
    :param mem_size: memory size used for building PPMd model
    :type mem_size: int
    :param variant: PPMd variant name, only accept "H" or "I"
    :type variant: str
    :return: Decompressed data
    :rtype: bytes
    :raises ValueError: If the compressed data is corrupted.

.. sourcecode:: python

    decompressed_data = decompress(data)


.. _stream_compression:

Streaming compression
---------------------

.. py:class:: PpmdCompressor

    A streaming compressor. It's thread-safe at method level.

    .. py:method:: __init__(self, max_order: int, mem_size: int, *, variant: str, restore_method: int)

        Initialize a PpmdCompressor object. restore_method param is affected only when variant is "I".

        :param max_order: maximum order of PPMd algorithm
        :type max_order: int
        :param mem_size: memory size used for building PPMd model
        :type mem_size: int
        :param variant: PPMd variant name, only accept "H" or "I"
        :type variant: str
        :param restore_method: PPMD8_RESTORE_METHOD_RESTART(0) or PPMD8_RESTORE_METHOD_CUT_OFF(1)
        :type restore_method: int

    .. py:method:: compress(self, data)

        Provide data to the compressor object.

        :param data: Data to be compressed.
        :type data: bytes-like object
        :return: A chunk of compressed data if possible, or ``b''`` otherwise.
        :rtype: bytes

    .. py:method:: flush(self)

        Flush any remaining data in internal buffer, and write an end mark.

        The compressor object can not be used after this method is called.

        :return: Flushed data.
        :rtype: bytes

    .. sourcecode:: python

        c = PpmdCompressor()

        dat1 = c.compress(b'123456')
        dat2 = c.compress(b'abcdef')
        dat3 = c.flush()

Streaming decompression
-----------------------

.. py:class:: PpmdDecompressor

    A streaming decompressor. Thread-safe at method level. A restore_method param is affected only when variant is "I".

    .. py:method:: __init__(self, max_order: int, mem_size: int, *, variant: str, restore_method: int)

        Initialize a PpmdDecompressor object.

        :param max_order: maximum order of PPMd algorithm
        :type max_order: int
        :param mem_size: memory size used for building PPMd model
        :type mem_size: int
        :param variant: PPMd variant name, only accept "H" or "I"
        :type variant: str
        :param restore_method: PPMD8_RESTORE_METHOD_RESTART(0) or PPMD8_RESTORE_METHOD_CUT_OFF(1)
        :type restore_method: int

    .. py:method:: decompress(self, data, *, final=False)

        Decompress *data*, returning decompressed data as a ``bytes`` object.

        :param data: Data to be decompressed.
        :type data: bytes-like object
        :param bool final: ``True`` when *data* is the last input of the stream. Until then, the decompressor keeps a small unconsumed tail of the input internally; pass ``final=True`` with the last input (it may be ``b''``) to get all of the output.

    .. py:attribute:: eof

        ``True`` when the end mark has been reached. After that, :py:meth:`~PpmdDecompressor.decompress` returns ``b''``.

    .. sourcecode:: python

        d1 = PpmdDecompressor()

        decompressed_dat = d1.decompress(dat1)
        decompressed_dat += d1.decompress(dat2)
        decompressed_dat += d1.decompress(dat3, final=True)

