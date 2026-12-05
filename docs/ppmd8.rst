.. _ppmd8:

Ppmd8 Objects
=============

Ppmd8Encoder and Ppmd8Decoder classes are intend to use
general purpose text compression.

.. py:class:: Ppmd8Encoder

   Encoder for PPMd Variant I version 2.

   .. py:method:: __init__(max_order: int, mem_size: int, restore_method: int)

      The ``max_order`` parameter is between 2 to 16.
      ``mem_size`` is a memory size in bytes which the encoder use.
      ``restore_method`` should be either ``PPMD8_RESTORE_METHOD_RESTART`` or
      ``PPMD8_RESTORE_METHOD_CUT_OFF``.

   .. py:method:: encode(data: Union[bytes, bytearray, memoryview])

      compress data, returning a bytes object containing compressed data.
      This data should be concatenated to the output produced by any
      preceding calls to the encode().
      Some input may be kept in internal buffer for later processing.

   .. py:method:: flush(endmark: boolean)

      All pending input is processed, and bytes object containing the remaining
      compressed output is returned. After calling flush(), the encode() method
      cannot be called again; the only realistic action is to delete the object.
      flush() method releases some resource the object used.

      When ``endmark`` is true (default), flush write endmark(-1) to end of archive,
      otherwise do not write anything and just flush.

.. py:class:: Ppmd8Decoder

   Decoder for PPMd Variant I version 2.

   .. py:method:: __init__(max_order: int, mem_size: int, restore_method)

      The ``max_order`` parameter is between 2 to 16.
      ``mem_size`` is a memory size in bytes which the encoder use.

      These parameters should as same as one when encode the data.

   .. py:method:: decode(data: Union[bytes, bytearray, memoryview], length: int = -1, *, final: bool = False)

      decode the given data and returns decoded data.
      When length is -1, maximum output data may be returned. The first call needs at least 4 bytes.

      When ``final`` is True, ``data`` is the last input of the stream: the decoder decodes
      until the input is exhausted, and treats a missing tail as zero bytes.
      When ``final`` is False, the decoder keeps a small unconsumed tail of the input
      internally, and ``needs_input`` becomes True when it needs more input.
      Pass ``final=True`` with the last input to get all of the output.

      The decoder may return data which size is smaller than specified length, that is
      because size of input data is not enough to decode.

   .. py:attribute:: eof

      ``True`` when the end mark has been reached. After that, decode() returns ``b''``.

   .. py:attribute:: needs_input

      ``True`` when the decoder stopped because it needs more input.

